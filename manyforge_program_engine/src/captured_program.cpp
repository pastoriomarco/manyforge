#include "manyforge_program_engine/captured_program.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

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

/// The keys a condition names as operands (interrupt_condition.py
/// `condition_keys`: every compare's `operand.key`).
void ConditionKeys(const CanonicalValue &value, std::set<std::string> &keys) {
  if (value.is_array()) {
    for (const auto &item : value.as_array())
      ConditionKeys(item, keys);
  } else if (value.is_object()) {
    for (const auto &[name, member] : value.as_object()) {
      if (name == "operand" && member.is_object())
        if (const CanonicalValue *key = member.find_object_member("key"); key != nullptr && key->is_string())
          keys.insert(key->as_string());
      ConditionKeys(member, keys);
    }
  }
}

/// Whether a collision rule list holds a `contact` rule.
[[nodiscard]] bool HasContactRule(const CanonicalValue *rules) {
  if (rules == nullptr || !rules->is_array())
    return false;
  return std::any_of(rules->as_array().begin(), rules->as_array().end(),
                     [](const CanonicalValue &rule) { return rule.is_object() && rule.find_object_member("contact") != nullptr; });
}

[[nodiscard]] bool OneOf(const std::string_view value, const auto &set) {
  return std::find(std::begin(set), std::end(set), value) != std::end(set);
}

[[nodiscard]] TypedError Unresolved(const std::string &path, const std::string &problem) {
  return TypedError{std::string(codes::kProgramCaptureResolutionFailed),
                    "the captured Program cannot be read: " + path + ": " + problem,
                    {{"path", CanonicalValue(path)}},
                    {}};
}

[[nodiscard]] const CanonicalValue *Member(const CanonicalValue &object, const std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}

[[nodiscard]] std::string Text(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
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
  explicit Compiler(const CatalogParameterRules &catalog) : catalog_(catalog) {}

  std::optional<TypedError> Visit(const CanonicalValue &node, const std::string &path,
                                  const Inherited &inherited, std::size_t depth) {
    // The validators bound the depth (256); the engine reads only what they
    // accepted, so a deeper tree is a malformed capture.
    if (depth > 256U)
      return Unresolved(path, "the tree is deeper than 256");
    if (!node.is_object())
      return Unresolved(path, "a node is not an object");
    CapturedNode row;
    row.instance_id = Text(Member(node, "instance_id"));
    row.node_id = Text(Member(node, "node_id"));
    row.parent = inherited.parent;
    if (row.instance_id.empty() || row.node_id.empty())
      return Unresolved(path, "a node has no instance_id or node_id");
    const NodeKindExecution *execution = catalog_.Execution(row.node_id);
    if (execution == nullptr)
      return Unresolved(path, "node kind " + row.node_id + " is not in the catalog");
    const CanonicalValue *children = Member(node, "children");
    if (children == nullptr || !children->is_array())
      return Unresolved(path, "a node has no children list");
    row.leaf = children->as_array().empty() && execution->owner_api != "orchestration.control_flow";
    row.owner_api = execution->owner_api;
    row.counted_in_history = CountedInHistory(execution->owner_api, execution->awaits_result);
    row.later_motions_depend = execution->later_motions_depend;
    row.accepted_timings = execution->accepted_timings;
    row.motion = OneOf(row.node_id, kMotionKinds);
    row.interrupt_motion = OneOf(row.node_id, kInterruptMotionKinds);
    if (execution->owner_api == "simulator.control")
      program_.simulator_nodes = true;

    // timing: the authored value or the kind's default (spec 420 §9.2).
    if (const CanonicalValue *timing = Member(node, "timing")) {
      const std::string value = Text(timing);
      const auto &accepted = execution->accepted_timings;
      if (std::find(accepted.begin(), accepted.end(), value) == accepted.end()) {
        CanonicalValue::Array allowed;
        for (const auto &item : accepted)
          allowed.emplace_back(item);
        return TypedError{std::string(codes::kNodeTimingUnsupported),
                          row.node_id + " accepts no timing '" + value + "'",
                          {{"accepted", CanonicalValue(std::move(allowed))},
                           {"instance_id", CanonicalValue(row.instance_id)},
                           {"node_id", CanonicalValue(row.node_id)},
                           {"timing", *timing}},
                          {}};
      }
      row.timing = value;
      row.timing_authored = true;
    } else if (execution->default_timing.has_value()) {
      row.timing = *execution->default_timing;
    }

    // operator_stop_policy (spec 420 §7).
    const std::string stop = Text(Member(node, "operator_stop_policy"));
    if (stop == "hold") {
      row.stop_policy = StopPolicy::kHold;
    } else if (stop == "continue") {
      row.stop_policy = StopPolicy::kContinue;
    } else if (stop.empty() || stop == "inherit") {
      row.stop_policy = !inherited.stop_policy.has_value() ? StopPolicy::kContinue
                        : row.leaf                         ? StopPolicy::kHold
                                                           : *inherited.stop_policy;
    } else {
      return Unresolved(path + ".operator_stop_policy", "unknown value " + stop);
    }
    row.hold_scope = row.stop_policy == StopPolicy::kHold ? row.instance_id : inherited.hold_scope;

    // recovery_policy (spec 420 §9; the canonical form omits the default).
    if (const CanonicalValue *recovery = Member(node, "recovery_policy")) {
      const CanonicalValue *allow = Member(*recovery, "allow_intervention");
      const CanonicalValue *retries = Member(*recovery, "max_retries");
      if (allow == nullptr || !allow->is_bool() || retries == nullptr || !retries->is_number())
        return Unresolved(path + ".recovery_policy", "malformed");
      row.recovery_policy = allow->as_bool() ? RecoveryPolicy::kPauseForOperator : RecoveryPolicy::kFail;
      row.max_retries = static_cast<std::int64_t>(retries->as_number());
      row.own_groups_only = Text(Member(*recovery, "intervention_stop_scope")) == "own_groups";
    }

    // execution_groups: inherited, `all` (no named group) or a list.
    row.groups = inherited.groups;
    if (const CanonicalValue *groups = Member(node, "execution_groups")) {
      if (groups->is_string() && groups->as_string() == "all") {
        row.groups.clear();
      } else if (groups->is_array()) {
        row.groups.clear();
        for (const auto &group : groups->as_array())
          row.groups.push_back(Text(&group));
        std::sort(row.groups.begin(), row.groups.end());
      } else if (!(groups->is_string() && groups->as_string() == "inherit")) {
        return Unresolved(path + ".execution_groups", "malformed");
      }
    }
    for (const auto &group : row.groups)
      program_.groups[group].push_back(row.instance_id);
    // program.py `_resolve_execution_selections`: `all` is every node.
    program_.groups["all"].push_back(row.instance_id);

    const CanonicalValue *parameters = Member(node, "parameters");
    for (const auto &[kind, key_parameter] : kValueWrites)
      if (row.node_id == kind && parameters != nullptr)
        row.written_key = Text(Member(*parameters, key_parameter));
    if (row.motion && parameters != nullptr) {
      if (const CanonicalValue *target = Member(*parameters, "target")) {
        row.robot_component_id = Text(Member(*target, "component_id"));
        row.robot_command_target_id = Text(Member(*target, "command_target_id"));
      }
      row.active_contact_rule = HasContactRule(Member(*parameters, "collision_rules"));
      if (row.interrupt_motion)
        if (const CanonicalValue *condition = Member(*parameters, "interrupt_condition"))
          ConditionKeys(*condition, rule_keys_);
    }
    if (row.motion)
      if (const CanonicalValue *sources = Member(node, "value_sources"); sources != nullptr && sources->is_object()) {
        std::set<std::string> bound;
        for (const auto &[source_path, source] : sources->as_object()) {
          // A Program parameter is constant during a run, so it has no
          // writer; a key, a key's field or an expression (which reads keys)
          // can still be written.
          if (Text(Member(source, "kind")) == "program_parameter")
            continue;
          // A value path's first segment is the parameter (`a.b[0]` -> `a`).
          bound.insert(source_path.substr(0, source_path.find_first_of(".[")));
        }
        row.key_bound_parameters.assign(bound.begin(), bound.end());
      }

    if (row.node_id == "rules.set_active" && parameters != nullptr)
      if (const std::string rule = Text(Member(*parameters, "rule_id")); !rule.empty())
        rules_.insert(rule);

    Inherited next{row.instance_id, row.stop_policy, row.hold_scope, row.groups};
    std::size_t index = 0U;
    for (const auto &child : children->as_array()) {
      row.children.push_back(Text(Member(child, "instance_id")));
      if (auto refused = Visit(child, path + ".children[" + std::to_string(index++) + "]", next,
                               depth + 1U))
        return refused;
    }
    if (!ids_.insert(row.instance_id).second)
      return Unresolved(path, "instance_id " + row.instance_id + " is duplicated");
    program_.nodes.push_back(std::move(row));
    return std::nullopt;
  }

  CapturedProgram Finish(const std::vector<std::string> &deployment_rule_keys) {
    // A value write whose key a node rule or a Deployment rule reads runs
    // blocking unless its author chose otherwise (spec 440 §4.6).
    std::set<std::string> read(rule_keys_);
    read.insert(deployment_rule_keys.begin(), deployment_rule_keys.end());
    for (auto &node : program_.nodes)
      if (!node.timing_authored && !node.written_key.empty() && read.contains(node.written_key))
        node.timing = "blocking";
    program_.node_rule_keys.assign(rule_keys_.begin(), rule_keys_.end());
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
  CapturedProgram program_;
  std::set<std::string> ids_;
  std::set<std::string> rules_;
  std::set<std::string> rule_keys_;
};

}  // namespace

const CapturedNode *CapturedProgram::Node(const std::string_view instance_id) const {
  const auto found = std::lower_bound(
      nodes.begin(), nodes.end(), instance_id,
      [](const CapturedNode &node, const std::string_view id) { return node.instance_id < id; });
  return found != nodes.end() && found->instance_id == instance_id ? &*found : nullptr;
}

std::variant<CapturedProgram, TypedError> CompileCapturedProgram(
    const CanonicalValue &program, const CatalogParameterRules &catalog,
    const std::vector<std::string> &deployment_rule_keys) {
  if (!program.is_object())
    return Unresolved("program", "not an object");
  const std::string version = Text(Member(program, "api_version"));
  if (version != kProgramApiVersion)
    return TypedError{std::string(codes::kProgramFormatUnsupported),
                      "Program format '" + version + "' is unsupported; expected '" +
                          std::string(kProgramApiVersion) +
                          "'. A Scenario saved by an earlier version is converted by Upgrade and "
                          "load in the Composer's Load dialog.",
                      {{"actual_api_version", CanonicalValue(version)},
                       {"supported_api_version", CanonicalValue(std::string(kProgramApiVersion))}},
                      {}};
  const CanonicalValue *selector = Member(program, "catalog");
  if (selector == nullptr || Text(Member(*selector, "api_version")) != kNodeCatalogApiVersion)
    return Unresolved("program.catalog", "the catalog selector is not " +
                                             std::string(kNodeCatalogApiVersion));
  Compiler compiler(catalog);
  CapturedProgram &captured = compiler.program();
  captured.program_revision = Text(Member(program, "program_revision"));
  if (const CanonicalValue *look_ahead = Member(program, "look_ahead_motions")) {
    if (!look_ahead->is_number() || std::floor(look_ahead->as_number()) != look_ahead->as_number() ||
        look_ahead->as_number() < 0.0 ||
        look_ahead->as_number() > static_cast<double>(kLookAheadMotionsMaximum))
      return Unresolved("program.look_ahead_motions", "not an integer from 0 to 5");
    captured.look_ahead_motions = static_cast<std::int64_t>(look_ahead->as_number());
  }
  if (const CanonicalValue *cycle = Member(program, "min_background_cycle_s")) {
    if (!cycle->is_number() || cycle->as_number() < 0.001 || cycle->as_number() > 1.0)
      return Unresolved("program.min_background_cycle_s", "not from 0.001 to 1 s");
    captured.min_background_cycle_s = cycle->as_number();
  }
  const CanonicalValue *tree = Member(program, "tree");
  if (tree == nullptr)
    return Unresolved("program.tree", "missing");
  captured.root = Text(Member(*tree, "instance_id"));
  if (auto refused = compiler.Visit(*tree, "program.tree", Inherited{}, 0U))
    return std::move(*refused);
  return compiler.Finish(deployment_rule_keys);
}

std::optional<TypedError> RequireKnownRules(const CapturedProgram &program,
                                            const std::vector<std::string> &deployment_rule_ids) {
  for (const auto &rule : program.activated_rules)
    if (std::find(deployment_rule_ids.begin(), deployment_rule_ids.end(), rule) ==
        deployment_rule_ids.end())
      return TypedError{std::string(codes::kRuleUnknown),
                        "Rule " + rule + " is not in the Deployment",
                        {{"rule_id", CanonicalValue(rule)}},
                        {}};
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
    leaf.counted_in_history = node.counted_in_history;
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
    leaf.written_key = node.written_key;
    setup.leaves.emplace(node.instance_id, std::move(leaf));
  }
}

}  // namespace manyforge::program_engine
