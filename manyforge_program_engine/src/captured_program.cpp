#include "manyforge_program_engine/captured_program.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <type_traits>
#include <cmath>
#include <set>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

/// The motion kinds the run owner treats as motion (a Retry first makes the
/// O5 attention check), and the two whose end is their result.
constexpr std::string_view kMotionKinds[] = {
    "motion.move_to_joint_target", "motion.move_to_pose", "motion.follow_cartesian_path",
    "motion.move_until_signal", "motion.probe_search"};
constexpr std::string_view kInterruptMotionKinds[] = {"motion.move_until_signal",
                                                      "motion.probe_search"};

/// Value writes and the parameter naming the key they write (spec 410 §4.11).
constexpr std::pair<std::string_view, std::string_view> kValueWrites[] = {
    {"logic.set_value", "key"}, {"geometry.offset_pose", "output_key"}};

/// The keys and the signals a condition names as operands
/// (interrupt_condition.py `condition_keys`: every compare's `operand.key`;
/// each `operand.signal` by component and name).
void ConditionOperands(const params::ComponentInterruptCondition &condition, std::set<std::string> &keys,
                       std::set<std::pair<std::string, std::string>> &signals) {
  for (const auto *list : {&condition.all, &condition.any})
    if (list->has_value())
      for (const auto &item : **list)
        ConditionOperands(item, keys, signals);
  if (condition.not_.has_value())
    ConditionOperands(*condition.not_, keys, signals);
  if (!condition.compare.has_value())
    return;
  const auto &operand = condition.compare->operand;
  if (operand.key.has_value())
    keys.insert(*operand.key);
  if (operand.signal.has_value())
    signals.emplace(operand.signal->component_id, operand.signal->signal_name);
}

[[nodiscard]] bool OneOf(const auto &value, const auto &set) {
  return std::find(std::begin(set), std::end(set), value) != std::end(set);
}

[[nodiscard]] TypedError Unresolved(const std::string &path, const ProblemKind kind) {
  link::ValidationProblemIn problem;
  problem.path = path;
  problem.problem = kind;
  link::ErrorDetailsProgramNodeIn details;
  details.problem = &problem;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::captured_program_unreadable,
                            details);
}

[[nodiscard]] std::string Text(const flatbuffers::String *text) {
  return text != nullptr ? text->str() : std::string();
}

void Unique(std::vector<std::string> &keys) {
  std::sort(keys.begin(), keys.end());
  keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
}

/// Include nested collision selectors and every mapped exchange output.
void LiteralKeys(const CatalogParameterRules &catalog, const CanonicalValue &schema,
                 const CanonicalValue &value, std::vector<std::string> &keys) {
  const auto *type = catalog.Resolve(schema);
  if (type == nullptr || !type->is_object()) return;
  if (value.is_string()) {
    const auto *semantic = type->find_object_member("semantic_type");
    if (semantic && semantic->is_string() && semantic->as_string() == "blackboard_key")
      keys.push_back(value.as_string());
  } else if (value.is_array()) {
    if (const auto *items = type->find_object_member("items"))
      for (const auto &item : value.as_array()) LiteralKeys(catalog, *items, item, keys);
  } else if (value.is_object()) {
    const auto *properties = type->find_object_member("properties");
    const auto *extra = type->find_object_member("additional_properties");
    for (const auto &[name, member] : value.as_object()) {
      const auto *field = properties && properties->is_object() ? properties->find_object_member(name) : nullptr;
      if (field == nullptr) field = extra;
      if (field && field->is_object()) LiteralKeys(catalog, *field, member, keys);
    }
  }
}

void CaptureKeys(const CatalogParameterRules &catalog, const params::Parameters &parameters,
                 const link::ProgramNode &node, CapturedNode &row) {
  const auto &kind = *catalog.Kind(row.kind);
  const auto declared = params::ParametersOf(row.kind);
  for (std::size_t index = 0U; index < declared.size(); ++index) {
    if (!params::Present(parameters, index)) continue;
    const bool output = OneOf(index, kind.write_parameters);
    const bool input = OneOf(index, kind.read_parameters);
    if (const auto *key = params::MemberText(parameters, index)) {
      if (output) row.writes.push_back(*key);
      if (input) row.reads.push_back(*key);
      if (output || input) continue;
    }
    // Grasp loss is an asynchronous system input, not a read at attach.
    if (declared[index].id == "on_grasp_lost") continue;
    const auto *schema = catalog.Resolve(kind.schemas[index]);
    if (schema == nullptr || !schema->is_object() ||
        !(schema->find_object_member("semantic_type") || schema->find_object_member("properties") ||
          schema->find_object_member("items") || schema->find_object_member("additional_properties")))
      continue;
    if (const auto value = params::MemberValue(parameters, index))
      LiteralKeys(catalog, *schema, *value, output ? row.writes : row.reads);
  }
  if (auto key = DerivedActiveTcpKey(parameters)) row.reads.push_back(std::move(*key));
  if (row.motion) row.writes.push_back(NodeOutcomeKey(row.instance_id));
  if (const auto *sources = node.value_sources()) {
    for (const auto *source : *sources) {
      if (const auto *key = source->source_as_blackboard_key())
        row.reads.push_back(Text(key->reference()));
      else if (const auto *field = source->source_as_blackboard_field())
        row.reads.push_back(Text(field->reference()));
      else if (source->source_as_expression())
        row.expression_paths.push_back(Text(source->path()));
    }
  }
  Unique(row.reads);
  Unique(row.writes);
}

/// Whether a value source supplies the parameter at `path`.
[[nodiscard]] bool ValueSourced(const link::ProgramNode &node, const std::string_view path) {
  if (const auto *sources = node.value_sources())
    for (const auto *source : *sources)
      if (Text(source->path()) == path) return true;
  return false;
}

/// A Move until signal whose end without a trip continues to the next node
/// and writes no stop pose, with a zone: its end is a result only on a trip,
/// which stops the robot before the next move starts, so its end does not
/// hold back the next motion (spec 400 §7.4.4 item 2 amended by OD-659 (4)).
/// A value source on `on_no_signal` leaves the route unknown here.
[[nodiscard]] bool ContinuesWithoutTrip(const params::MotionMoveUntilSignalParameters &p,
                                        const link::ProgramNode &node) {
  return (ValueSourced(node, "blend_zone_m") || p.blend_zone_m.value_or(0.0) > 0.0) &&
         !ValueSourced(node, "on_no_signal") && p.on_no_signal != link::NodeResultChoice::failure &&
         !p.stop_pose_key.has_value();
}

/// Only motion inputs need live counts. In particular, declaring an outcome
/// for every motion does not multiply the stored graph by Parallel depth.
void IndexBranches(CapturedProgram &program) {
  std::set<std::string_view> needed;
  for (const auto &node : program.nodes)
    if (node.motion && !node.branches.empty()) needed.insert(node.reads.begin(), node.reads.end());
  if (needed.empty()) return;
  // Capture and RunImage use the same preorder. Index by branch root,
  // never by a scheduler branch number (those are recycled).
  std::vector<const CapturedNode *> preorder(program.nodes.size());
  for (const auto &node : program.nodes) preorder[node.order] = &node;
  program.slots_by_branch.resize(preorder.size());
  for (const auto key : needed) {
    const auto found = program.writers.find(key);
    if (found == program.writers.end()) continue;
    for (const auto writer : found->second) {
      for (const auto branch : preorder[writer]->branches) {
        const auto parent = program.Node(preorder[branch]->parent)->order;
        auto &slots = program.slots_by_branch[branch];
        const auto slot = program.writer_slots.try_emplace(std::pair{parent, found->first},
                                                           program.writer_slots.size()).first->second;
        if (slots.empty() || slots.back() != slot) slots.push_back(slot);
      }
    }
  }
}

/// The keys a rule reads: the node rules' and the Deployment's.
[[nodiscard]] std::set<std::string> RuleReads(const CapturedProgram &program,
                                              const std::vector<std::string> &deployment_rule_keys) {
  std::set<std::string> read(program.node_rule_keys.begin(), program.node_rule_keys.end());
  read.insert(deployment_rule_keys.begin(), deployment_rule_keys.end());
  return read;
}

/// Whether `read` changes a field Derive sets.
[[nodiscard]] bool RuleReadsChange(const CapturedProgram &program, const std::set<std::string> &read) {
  return std::any_of(program.nodes.begin(), program.nodes.end(), [&read](const CapturedNode &node) {
    return node.BlocksForRule(read) || (!node.publishes && read.contains(node.written_key));
  });
}

/// A node the look-ahead can arm with guard follows on its reads
/// (look_ahead.cpp GapNotThereYet): a value write computed at the arm, or a
/// `confirm_at_blend` value decision evaluated there.
[[nodiscard]] bool Guarded(const CapturedNode &node) {
  return node.node_id == "logic.set_value" ||
         (node.timing == "confirm_at_blend" &&
          (node.node_id == "logic.check_value" || node.node_id == "logic.check_condition"));
}

/// `node.guard_keys` from its reads: never `interrupt_state.<rule>`, never
/// a key `unpublished(key)` names (declared with a type no value source
/// carries; its guard has no host comparison and keeps the gap unarmable,
/// ArmGap). An undeclared key stays, for the store's `unknown_reference`.
template <class Unpublished>
void SetGuardKeys(CapturedNode &node, const Unpublished &unpublished) {
  node.guard_keys.clear();
  if (!Guarded(node))
    return;
  for (const auto &key : node.reads)
    if (!IsInterruptStateKey(key) && !unpublished(key))
      node.guard_keys.push_back(key);
}

/// `confirm_keys`: the decision keys and the guard keys of every guarded
/// node that is not `blocking`. Not a reason to publish the writes of the
/// guarded keys (`publishes`).
void SetConfirmKeys(CapturedProgram &program) {
  std::set<std::string> guarded(program.decision_keys.begin(), program.decision_keys.end());
  for (const auto &node : program.nodes)
    if (node.timing != "blocking")
      guarded.insert(node.guard_keys.begin(), node.guard_keys.end());
  program.confirm_keys.assign(guarded.begin(), guarded.end());
}

/// The rule-dependent fields, from the capture's rule-independent ones
/// (decision_keys, guard_keys, written_key, the authored timing).
void Derive(CapturedProgram &program, const std::vector<std::string> &deployment_rule_keys) {
  // A value write whose key a node rule or a Deployment rule reads runs
  // blocking unless its author chose otherwise (spec 440 §4.6).
  const std::set<std::string> read = RuleReads(program, deployment_rule_keys);
  for (auto &node : program.nodes)
    if (node.BlocksForRule(read))
      node.timing = "blocking";
  SetConfirmKeys(program);
  for (auto &node : program.nodes)
    node.publishes = !node.written_key.empty() &&
                     (read.contains(node.written_key) ||
                      std::binary_search(program.decision_keys.begin(), program.decision_keys.end(), node.written_key));
}

/// One node's resolved inheritance from its parent.
struct Inherited {
  std::string parent;
  /// The parent's effective Stop policy; nullopt at the root.
  std::optional<StopPolicy> stop_policy;
  std::string hold_scope;
  std::vector<std::string> groups;
};

class Compiler {
 public:
  Compiler(const CatalogParameterRules &catalog, const CapturePurpose purpose)
      : catalog_(catalog), purpose_(purpose) {}

  std::optional<TypedError> Visit(const link::ProgramNode &node, const Inherited &inherited,
                                  const CapturedNode *parent = nullptr) {
    // The verifier bounds the depth (l2.fbs ProgramNode nesting 256,
    // kMaximumProgramTreeDepth).
    CapturedNode row;
    row.order = next_order_++;
    if (parent && purpose_ == CapturePurpose::kRun) {
      row.branches = parent->branches;
      if (parent->node_id == "parallel") row.branches.push_back(row.order);
    }
    row.instance_id = Text(node.instance_id());
    row.kind = node.parameters_type();
    row.node_id = Text(node.node_id());
    row.parent = inherited.parent;
    const NodeKindExecution *execution = catalog_.Execution(row.kind);
    if (execution == nullptr)
      return Unresolved("program.tree." + row.instance_id, ProblemKind::unknown_reference);
    const auto &children = *node.children();
    row.leaf = children.size() == 0U && execution->owner_api != "orchestration.control_flow";
    row.owner_api = execution->owner_api;
    row.later_motions_depend = execution->later_motions_depend;
    row.accepted_timings = execution->accepted_timings;
    row.motion = OneOf(row.node_id, kMotionKinds);
    row.interrupt_motion = OneOf(row.node_id, kInterruptMotionKinds);
    if (execution->owner_api == "simulator.control")
      program_.simulator_nodes = true;

    // timing: the authored value or the kind's default (spec 420 §9.2).
    // A timing the kind does not accept is refused at Apply against the same
    // build's catalog (manyforge_deployment program_contract.cpp, OD-493;
    // OD-498 (a) C-4).
    if (const auto timing = node.timing(); timing.has_value()) {
      row.timing = std::string(link::EnumNameNodeTiming(*timing));
      row.timing_authored = true;
    } else if (execution->default_timing.has_value()) {
      row.timing = *execution->default_timing;
    }

    // operator_stop_policy (spec 420 §7).
    const auto stop = node.operator_stop_policy().value_or(link::OperatorStopPolicy::inherit);
    if (stop == link::OperatorStopPolicy::hold) {
      row.stop_policy = StopPolicy::kHold;
    } else if (stop == link::OperatorStopPolicy::continue_) {
      row.stop_policy = StopPolicy::kContinue;
    } else {
      row.stop_policy = !inherited.stop_policy.has_value() ? StopPolicy::kContinue
                        : row.leaf                         ? StopPolicy::kHold
                                                           : *inherited.stop_policy;
    }
    row.hold_scope = row.stop_policy == StopPolicy::kHold ? row.instance_id : inherited.hold_scope;

    // recovery_policy (spec 420 §9; the canonical form omits the default).
    if (const auto *recovery = node.recovery_policy()) {
      row.recovery_policy = recovery->allow_intervention() ? RecoveryPolicy::kPauseForOperator : RecoveryPolicy::kFail;
      row.max_retries = static_cast<std::int64_t>(recovery->max_retries());
      row.own_groups_only = recovery->intervention_stop_scope() == link::InterventionStopScope::own_groups;
    }

    // execution_groups: inherited, `all` (no named group) or a list.
    row.groups = inherited.groups;
    switch (node.execution_groups_type()) {
      case link::NodeExecutionGroups::all_groups:
        row.groups.clear();
        break;
      case link::NodeExecutionGroups::named_groups:
        row.groups.clear();
        for (const auto *group : *node.execution_groups_as_named_groups()->value())
          row.groups.push_back(group->str());
        std::sort(row.groups.begin(), row.groups.end());
        break;
      default:
        break;
    }
    for (const auto &group : row.groups)
      program_.groups[group].push_back(row.instance_id);
    // program.py `_resolve_execution_selections`: `all` is every node.
    program_.groups["all"].push_back(row.instance_id);

    // The few parameters the run owner reads (OD-493: typed, by field).
    const params::Parameters parameters = params::FromTable(row.kind, node.parameters());
    if (purpose_ == CapturePurpose::kRun) {
      CaptureKeys(catalog_, parameters, node, row);
      for (const auto &key : row.writes) program_.writers[key].push_back(row.order);
    }
    std::visit(
        [&](const auto &p) {
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, params::MotionMoveUntilSignalParameters>) {
            if (ContinuesWithoutTrip(p, node)) row.later_motions_depend.clear();
          } else if constexpr (std::is_same_v<T, params::LogicSetValueParameters>) {
            row.written_key = p.key.value_or(std::string());
          } else if constexpr (std::is_same_v<T, params::GeometryOffsetPoseParameters>) {
            row.written_key = p.output_key.value_or(std::string());
          } else if constexpr (std::is_same_v<T, params::RulesSetActiveParameters>) {
            if (p.rule_id.has_value() && !p.rule_id->empty())
              rules_.insert(*p.rule_id);
          }
          if constexpr (requires { p.target; p.collision_rules; }) {
            if (row.motion) {
              if (p.target.has_value()) {
                row.robot_component_id = p.target->component_id;
                row.robot_command_target_id = p.target->command_target_id;
              }
            }
          }
          if constexpr (requires { p.interrupt_condition; }) {
            if (row.interrupt_motion && p.interrupt_condition.has_value()) {
              std::set<std::string> keys;
              std::set<std::pair<std::string, std::string>> signals;
              ConditionOperands(*p.interrupt_condition, keys, signals);
              rule_keys_.insert(keys.begin(), keys.end());
              row.interrupt_signals = signals.size();
              row.interrupt_keys.assign(keys.begin(), keys.end());
            }
          }
        },
        parameters);

    Inherited next{row.instance_id, row.stop_policy, row.hold_scope, row.groups};
    for (const auto *child : children) {
      row.children.push_back(Text(child->instance_id()));
      if (auto refused = Visit(*child, next, &row))
        return refused;
    }
    row.subtree_end = next_order_;
    if (!ids_.insert(row.instance_id).second)
      return Unresolved("program.tree." + row.instance_id, ProblemKind::duplicate);
    program_.nodes.push_back(std::move(row));
    return std::nullopt;
  }

  /// `unpublished`: the keys the Program declares with a type no value
  /// source carries.
  CapturedProgram Finish(const std::vector<std::string> &deployment_rule_keys,
                         const std::set<std::string, std::less<>> &unpublished) {
    program_.node_rule_keys.assign(rule_keys_.begin(), rule_keys_.end());
    // Model §2.5: the keys a confirmed decision reads are published to the
    // host, as the keys of a host rule are. A key no value source carries
    // is not: the decision then has no host comparison (ConfirmSourceOf)
    // and its gap is not armed.
    std::set<std::string> decided;
    for (const auto &node : program_.nodes)
      if (node.timing == "confirm_at_blend" && (node.node_id == "logic.check_value" ||
                                                node.node_id == "logic.check_condition" ||
                                                node.node_id == "logic.wait_for_value"))
        for (const auto &key : node.reads)
          if (!IsInterruptStateKey(key) && !unpublished.contains(key))
            decided.insert(key);
    program_.decision_keys.assign(decided.begin(), decided.end());
    // H2 (D32): the keys a guarded node reads, each confirmed at B's send
    // (run_owner.cpp ArmGap, OD-651); O1: only a key a value
    // source carries. BindExpressions adds the keys its expressions and
    // computed keys read.
    for (auto &node : program_.nodes)
      SetGuardKeys(node, [&unpublished](const std::string &key) { return unpublished.contains(key); });
    Derive(program_, deployment_rule_keys);
    std::sort(program_.nodes.begin(), program_.nodes.end(),
              [](const CapturedNode &left, const CapturedNode &right) {
                return left.instance_id < right.instance_id;
              });
    for (auto &[group, members] : program_.groups)
      std::sort(members.begin(), members.end());
    program_.activated_rules.assign(rules_.begin(), rules_.end());
    return std::move(program_);
  }

  CapturedProgram &program() { return program_; }

 private:
  const CatalogParameterRules &catalog_;
  CapturePurpose purpose_;
  std::size_t next_order_{};
  CapturedProgram program_;
  std::set<std::string> ids_;
  std::set<std::string> rules_;
  std::set<std::string> rule_keys_;
};

}  // namespace

void CapturedProgram::BindExpressions(const ProgramValues &values) {
  for (auto &node : nodes) {
    for (const auto &path : node.expression_paths) {
      const auto *checked = values.ValueSource(node.instance_id, path);
      if (checked == nullptr) continue;
      for (auto &key : ProgramValues::KeyReferences(*checked)) node.reads.push_back(std::move(key));
    }
    const auto direct = node.reads.size();
    for (std::size_t i = 0U; i < direct; ++i) {
      const auto &inputs = values.StoredInputs(node.reads[i]);
      node.reads.insert(node.reads.end(), inputs.begin(), inputs.end());
    }
    Unique(node.reads);
    // The look-ahead guards these expanded reads (look_ahead.cpp
    // GapNotThereYet): each is published (H2, item 5 of OD-650 round 3).
    SetGuardKeys(node, [&values](const std::string &key) {
      const KeyDeclaration *declaration = values.Find(key);
      return declaration != nullptr && !PublishedKeyType(declaration->type);
    });
  }
  SetConfirmKeys(*this);
  IndexBranches(*this);
}

const CapturedNode *CapturedProgram::Node(const std::string_view instance_id) const {
  const auto found = std::lower_bound(
      nodes.begin(), nodes.end(), instance_id,
      [](const CapturedNode &node, const std::string_view id) { return node.instance_id < id; });
  return found != nodes.end() && found->instance_id == instance_id ? &*found : nullptr;
}

std::variant<CapturedProgram, TypedError> CompileCapturedProgram(
    const link::ProgramDocument &program, const CatalogParameterRules &catalog,
    const std::vector<std::string> &deployment_rule_keys, const CapturePurpose purpose) {
  const std::string version = Text(program.api_version());
  if (version != kProgramApiVersion) {
    link::ErrorDetailsLinkVersionIn details;
    details.actual_api_version = version;
    details.supported_api_version = kProgramApiVersion;
    return TypedError::Encode(codes::kProgramFormatUnsupported, details);
  }
  Compiler compiler(catalog, purpose);
  CapturedProgram &captured = compiler.program();
  captured.program_revision = Text(program.program_revision());
  // The verifier and the Program validators bound both settings
  // (program_contract.cpp:38-40).
  if (const auto look_ahead = program.look_ahead_motions(); look_ahead.has_value())
    captured.look_ahead_motions = *look_ahead;
  if (const auto cycle = program.min_background_cycle_s(); cycle.has_value())
    captured.min_background_cycle_s = *cycle;
  captured.root = Text(program.tree()->instance_id());
  if (auto refused = compiler.Visit(*program.tree(), Inherited{}))
    return std::move(*refused);
  std::set<std::string, std::less<>> unpublished;
  if (const auto *blackboard = program.blackboard())
    for (const auto *key : *blackboard->keys()) {
      std::string_view type = link::EnumNameProgramValueType(key->type());
      if (type.ends_with('_'))
        type.remove_suffix(1U);  // the schema's keyword escape (`bool_`, `string_`)
      if (!PublishedKeyType(type))
        unpublished.insert(Text(key->key()));
    }
  return compiler.Finish(deployment_rule_keys, unpublished);
}

std::shared_ptr<const CapturedProgram> WithDeploymentRuleKeys(std::shared_ptr<const CapturedProgram> program,
                                                              const std::vector<std::string> &deployment_rule_keys) {
  if (!RuleReadsChange(*program, RuleReads(*program, deployment_rule_keys)))
    return program;
  auto adjusted = std::make_shared<CapturedProgram>(*program);
  Derive(*adjusted, deployment_rule_keys);
  return adjusted;
}

std::set<std::string, std::less<>> PublishedKeys(const CapturedProgram &program,
                                                 const std::vector<std::string> &deployment_rule_keys,
                                                 const ProgramValues &values) {
  std::set<std::string, std::less<>> keys;
  for (const auto &key : program.node_rule_keys)
    if (!IsInterruptStateKey(key))
      keys.insert(key);
  keys.insert(program.confirm_keys.begin(), program.confirm_keys.end());
  for (const auto &key : deployment_rule_keys)
    if (values.Find(key) != nullptr)
      keys.insert(key);
  return keys;
}

std::optional<TypedError> RequireKnownRules(const CapturedProgram &program,
                                            const std::vector<std::string> &deployment_rule_ids) {
  for (const auto &rule : program.activated_rules)
    if (std::find(deployment_rule_ids.begin(), deployment_rule_ids.end(), rule) ==
        deployment_rule_ids.end()) {
      link::ErrorDetailsIoSignalIn details;
      details.rule_id = rule;
      return TypedError::Encode(codes::kRuleUnknown, details);
    }
  return std::nullopt;
}

void FillOwnerSetup(const CapturedProgram &program, RunOwnerSetup &setup) {
  setup.node_ids.clear();
  setup.leaves.clear();
  setup.groups = program.groups;
  for (const auto &node : program.nodes) {
    setup.node_ids.push_back(node.instance_id);
    if (!node.leaf)
      continue;
    OwnedLeaf leaf;
    leaf.node_id = node.node_id;
    leaf.owner_api = node.owner_api;
    leaf.groups = node.groups;
    leaf.stop_policy = node.stop_policy;
    leaf.hold_scope = node.hold_scope;
    leaf.recovery_policy = node.recovery_policy;
    // A failure pause stops the selection `all`, or with `own_groups` the
    // node's own groups; a node in no named group owns `all`
    // (program_run_owner.py `_failure_pause_stop_groups`).
    leaf.intervention_stop_scope =
        node.own_groups_only && !node.groups.empty() ? node.groups : std::vector<std::string>{"all"};
    leaf.motion = node.motion;
    leaf.interrupt_motion = node.interrupt_motion;
    leaf.rule_signals = node.interrupt_signals;
    leaf.rule_keys = node.interrupt_keys;
    leaf.written_key = node.written_key;
    setup.leaves.emplace(node.instance_id, std::move(leaf));
  }
}

}  // namespace manyforge::program_engine
