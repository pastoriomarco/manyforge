#pragma once

// The captured Program, compiled for a run start (slice S2.7 part A: the
// Program-compile part of RunStarter::Describe).
//
// Input: the Applied Program artifact (the verified L2 ProgramDocument,
// format `manyforge.program.v5`, already validated and normalized by the
// Program validators at Apply) and the build's node catalog (OD-493:
// CatalogParameterRules::Build; the node environment carries only its
// identity). Node kinds are the generated parameter kinds (C6), and node
// parameters are read typed (link::params). Output: what the run owner and the tree need of each
// node, with every inherited setting resolved:
//
// - node order: the binding's execution-table order (the sorted instance ids,
//   program_contract.cpp capture_execution_table), so F3's node indices name
//   the same nodes;
// - `timing`: the authored value or the kind's default (spec 420 §9.2); a
//   value the kind does not accept is refused `node_timing_unsupported`. A
//   value write (`logic.set_value`, `geometry.offset_pose`) declares
//   `in_flow`, and is `blocking` where a node rule (a motion's interrupt
//   condition) or a Deployment rule reads the key it writes (spec 440 §4.6);
//   its authored `timing` always wins;
// - the operator Stop policy (spec 420 §7: root `inherit` is continue, a
//   composite/decorator follows its parent, a leaf `inherit` is hold) and the
//   hold scope (nearest self-or-ancestor whose effective policy is hold);
// - the recovery policy and the groups a failure pause stops (the selection
//   `all`, or the node's own named groups with `own_groups`);
// - motion-group membership (`execution_groups`, inherited, `all` = none);
// - the Program settings with their defaults.
//
// Run-start checks kept from the runner (runtime.py start_run): a
// `rules.set_active` naming a rule the Deployment lacks refuses the start
// with `rule_unknown`. The simulator check is the run starter's
// (run_starter.cpp, runtime.py `_simulation_context_requirement`).
//
// Pure functions of their inputs; no lock, no I/O.

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/l2_generated.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

class ProgramValues;

/// The one Program format the engine reads.
inline constexpr std::string_view kProgramApiVersion = "manyforge.program.v5";
/// spec 420 §9.2 defaults and ranges.
inline constexpr std::int64_t kLookAheadMotionsDefault = 2;
inline constexpr std::int64_t kLookAheadMotionsMaximum = 5;
inline constexpr double kMinBackgroundCycleSDefault = 0.01;

struct CapturedNode {
  std::string instance_id;
  /// The node kind (index identity, C6) and its catalog id.
  link::NodeParameters kind{link::NodeParameters::NONE};
  std::string node_id;
  /// The catalog entry's `execution.owner_api` (for failure origin).
  std::string owner_api;
  /// The parent's instance id; empty for the root.
  std::string parent;
  std::vector<std::string> children;
  /// The effective timing (authored or the kind's default); empty for a kind
  /// that accepts none (composites, decorators, motion nodes).
  std::string timing;
  /// Whether the Program spells `timing` out (else it is the default).
  bool timing_authored{false};
  /// The timing values the kind accepts (catalog `timing.accepted`): a
  /// look-ahead stop `blocking_node` names the others (model §2.4 Reasons).
  std::vector<std::string> accepted_timings;
  /// `tool_or_scene`, `end_position` or empty (the catalog's
  /// `later_motions_depend`); empty for a Move until signal whose zone may
  /// take effect (captured_program.cpp ContinuesWithoutTrip).
  std::string later_motions_depend;
  /// A value write's written key (`logic.set_value` `key`,
  /// `geometry.offset_pose` `output_key`); empty otherwise.
  std::string written_key;
  [[nodiscard]] bool BlocksForRule(const std::set<std::string> &keys) const {
    return !timing_authored && timing != "blocking" && !written_key.empty() && keys.contains(written_key);
  }
  /// O9: its write is published to the host (`written_key` is read by a
  /// host rule or a confirmed decision, CapturedProgram::confirm_keys): in a
  /// blend gap an arm effect, not an engine-local node.
  bool publishes{false};
  /// The reads a guard confirms at B's send (H2, D32) of a node
  /// the look-ahead can arm with guards: a `logic.set_value`, or a
  /// `confirm_at_blend` check (look_ahead.cpp GapNotThereYet). After
  /// BindExpressions its expanded reads (expression keys and the stored
  /// inputs of computed keys). Never `interrupt_state.<rule>`, and never a
  /// key declared with a type no value source carries (PublishedKeyType; its
  /// guard has no host comparison and keeps the gap unarmable, ArmGap).
  /// Published while the node is not `blocking`
  /// (CapturedProgram::confirm_keys).
  std::vector<std::string> guard_keys;
  /// A motion's robot: its `target` (component, command target); empty
  /// otherwise.
  std::string robot_component_id;
  std::string robot_command_target_id;
  /// The applied graph. Tree order is independent of the sorted execution
  /// table. Subtrees are half-open intervals. Branch slots are the children
  /// of every enclosing Parallel, outermost first.
  std::size_t order{};
  std::size_t subtree_end{};
  std::vector<std::size_t> branches;
  std::vector<std::string> reads;
  std::vector<std::string> writes;
  std::vector<std::string> expression_paths;
  bool leaf{false};
  /// OD-455: an instant kind (CountedInHistory of its catalog execution).
  bool counted_in_history{false};
  StopPolicy stop_policy{StopPolicy::kHold};
  std::string hold_scope;
  RecoveryPolicy recovery_policy{RecoveryPolicy::kFail};
  /// 0..255; 0 is Unlimited (spec 420 §9).
  std::int64_t max_retries{0};
  bool own_groups_only{false};
  /// The motion groups the node belongs to (sorted).
  std::vector<std::string> groups;
  bool motion{false};
  bool interrupt_motion{false};
  /// OD-511: an interrupt motion's condition: its distinct signals and
  /// Program keys (sorted), as the host compiles it (each distinct operand
  /// one input, program_io_condition_compiler.cpp).
  std::size_t interrupt_signals{0U};
  std::vector<std::string> interrupt_keys;
};

struct CapturedProgram {
  std::string program_revision;
  std::int64_t look_ahead_motions{kLookAheadMotionsDefault};
  double min_background_cycle_s{kMinBackgroundCycleSDefault};
  /// Execution-table order (sorted instance ids).
  std::vector<CapturedNode> nodes;
  std::string root;
  /// Group id -> its nodes (sorted).
  std::map<std::string, std::vector<std::string>, std::less<>> groups;
  /// The rules `rules.set_active` names (sorted, unique).
  std::vector<std::string> activated_rules;
  /// Whether a node needs the simulator owner (`simulator.control`).
  bool simulator_nodes{false};
  /// The keys the Program's node rules (interrupt conditions) read.
  std::vector<std::string> node_rule_keys;
  /// Model §2.5: the Program keys a `confirm_at_blend` decision or wait
  /// reads (sorted, unique; never `interrupt_state.<rule>`).
  std::vector<std::string> decision_keys;
  /// Model §2.5: `decision_keys` and (H2) the `guard_keys` of each
  /// non-blocking value write, guarded at B's send when computed at the arm
  /// (sorted, unique). They are published to the host as rule keys are, so
  /// that the host can read them at B's send (OD-651); unlike rule keys
  /// they leave their writers' timing as it is. Rule-dependent
  /// (WithDeploymentRuleKeys).
  std::vector<std::string> confirm_keys;
  /// Per key, its tree-ordered writers' preorder indices. Operator edits
  /// and asynchronous inputs never appear here.
  std::map<std::string, std::vector<std::size_t>, std::less<>> writers;
  /// One active count per (Parallel, written key). Each child contributes
  /// once, even when several descendants write the same key.
  std::map<std::pair<std::size_t, std::string>, std::size_t> writer_slots;
  std::vector<std::vector<std::size_t>> slots_by_branch;
  /// Finish the applied graph with the store's checked expressions and
  /// computed-key closure before publishing the immutable capture; each
  /// guarded node's `guard_keys`, and `confirm_keys`, then cover the
  /// expanded reads.
  void BindExpressions(const ProgramValues &values);

  [[nodiscard]] const CapturedNode *Node(std::string_view instance_id) const;
};

/// Inspection reads the node metadata without building a look-ahead graph.
enum class CapturePurpose { kRun, kInspection };

/// Compiles the Applied Program artifact against the catalog rules. For a
/// run, finish the graph with BindExpressions after checking the formulas.
/// `deployment_rule_keys`: the keys the Applied Deployment's rules read (a
/// value write of one of them defaults to `blocking`). A format other than v5,
/// or a Program naming another catalog than the build's, is refused
/// `program_format_unsupported`.
[[nodiscard]] std::variant<CapturedProgram, TypedError> CompileCapturedProgram(
    const link::ProgramDocument &program, const CatalogParameterRules &catalog,
    const std::vector<std::string> &deployment_rule_keys = {},
    CapturePurpose purpose = CapturePurpose::kRun);

/// The capture `program` with the Applied Deployment's rule keys
/// (`deployment_rule_keys`, F6's catalog): each unqualified value write whose
/// key a node rule or a Deployment rule reads runs `blocking` (spec 440
/// §4.6), and `confirm_keys` and each write's `publishes` follow (O9, H2).
/// The one derivation of these fields for a fresh, a prepared and a
/// between-runs capture (CompileCapturedProgram runs it too), on a capture
/// compiled with no Deployment rule keys (a prepared one) or with these.
/// `program` itself when the keys change nothing, else a private copy: the
/// Applied graph is never altered.
[[nodiscard]] std::shared_ptr<const CapturedProgram> WithDeploymentRuleKeys(
    std::shared_ptr<const CapturedProgram> program, const std::vector<std::string> &deployment_rule_keys);

/// R15: the fixed key union a Program's value source publishes, a run's and
/// the between-runs source's alike (the host's Run/Reset handoff takes only
/// the same keys, io_signal_subsystem.cpp): the keys its node rules read,
/// its `confirm_keys`, and the Deployment's rule keys the Program declares
/// (a rule key the Program does not declare waits at the host); never
/// `interrupt_state.<rule>`, the host's own rule state (OD-510 (9)).
[[nodiscard]] std::set<std::string, std::less<>> PublishedKeys(const CapturedProgram &program,
                                                               const std::vector<std::string> &deployment_rule_keys,
                                                               const ProgramValues &values);

/// `rule_unknown` (details `rule_id`, the first in order) when the Program
/// activates a rule the Applied Deployment does not declare.
[[nodiscard]] std::optional<TypedError> RequireKnownRules(
    const CapturedProgram &program, const std::vector<std::string> &deployment_rule_ids);

/// The run owner's part of the setup: node ids, leaves and groups (the
/// evidence, store, capture and the other members stay the starter's).
void FillOwnerSetup(const CapturedProgram &program, RunOwnerSetup &setup);

}  // namespace manyforge::program_engine
