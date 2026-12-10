#include "manyforge_program_engine/look_ahead.hpp"

#include "manyforge_program_engine/captured_program.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

/// A motion whose end position is its result (spec 400 §7.4.4 item 2).
[[nodiscard]] bool EndIsResult(const CapturedNode &node) {
  return node.later_motions_depend == "end_position" || node.active_contact_rule;
}

[[nodiscard]] bool SameRobot(const CapturedNode &node, const LookAheadEntry &entry) {
  return node.robot_component_id == entry.component_id &&
         node.robot_command_target_id == entry.command_target_id;
}

void StopAt(LookAheadEntry &entry, const CapturedNode &node, const LookAheadStop reason,
            std::string depends_on = {}) {
  entry.stops_at = node.instance_id;
  entry.reason = reason;
  entry.depends_on = std::move(depends_on);
}

/// Where the tree's structure ends the walk from a node: the branch root's
/// end (`end_of_branch`, or `parallel_boundary` at the Parallel above it), a
/// loop body's end (`end_of_branch` at the Repeat), a Parallel's entry.
struct Boundary {
  const CapturedNode *node{nullptr};
  LookAheadStop reason{LookAheadStop::kEndOfBranch};
};

/// The tree order from `start` (visited first) through its branch: each leaf
/// in turn goes to `visit`, which returns false to stop. Returns the boundary
/// reached, or nullopt when `visit` stopped.
template <class Visit>
[[nodiscard]] std::optional<Boundary> Traverse(const CapturedProgram &program, const CapturedNode &start,
                                               const std::string &branch, Visit visit) {
  const CapturedNode *node = &start;
  // false: `node` just ended (succeeded); true: the walk enters `node`.
  bool entering = true;
  for (;;) {
    if (!entering) {
      if (node->instance_id == branch) {
        const CapturedNode *parent = node->parent.empty() ? nullptr : program.Node(node->parent);
        return parent == nullptr ? Boundary{node, LookAheadStop::kEndOfBranch}
                                 : Boundary{parent, LookAheadStop::kParallelBoundary};
      }
      const CapturedNode &parent = *program.Node(node->parent);
      if (parent.node_id == "repeat")
        return Boundary{&parent, LookAheadStop::kEndOfBranch};
      if (parent.node_id == "sequence") {
        const auto at = std::find(parent.children.begin(), parent.children.end(), node->instance_id);
        if (at != parent.children.end() && std::next(at) != parent.children.end()) {
          node = program.Node(*std::next(at));
          entering = true;
          continue;
        }
      }
      // The Sequence's last child, or a Fallback, Inverter or Retry: the
      // composite ends with it.
      node = &parent;
      continue;
    }
    if (!node->leaf) {
      if (node->node_id == "parallel")
        return Boundary{node, LookAheadStop::kParallelBoundary};
      if (node->children.empty())
        entering = false;
      else
        node = program.Node(node->children.front());
      continue;
    }
    if (!visit(*node, node == &start))
      return std::nullopt;
    entering = false;
  }
}

/// One robot's walk from the branch's executing node (the model's §2.4
/// rules, in the order the header lists them). The executing node is the
/// first node the walk meets: blocking, or an automatic dependency, it stops
/// the walk at itself (D31 a: the motion after it is planned once it has
/// run). The robot's own executing motion is not counted and its parameters
/// are already resolved.
[[nodiscard]] LookAheadEntry Walk(const CapturedProgram &program, const CapturedNode &executing,
                                  const std::string &component_id, const std::string &command_target_id,
                                  const std::size_t window) {
  LookAheadEntry entry;
  entry.component_id = component_id;
  entry.command_target_id = command_target_id;
  entry.branch = LookAheadBranch(program, executing.instance_id);
  const auto boundary = Traverse(program, executing, entry.branch, [&](const CapturedNode &node, const bool first) {
    if (node.motion) {
      if (!SameRobot(node, entry))
        return true;  // another robot's motion: walked past, not counted
      if (first) {
        if (EndIsResult(node)) {
          StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "end_position");
          return false;
        }
        return true;
      }
      if (entry.window.size() >= window) {
        StopAt(entry, node, LookAheadStop::kWindowFull);
        return false;
      }
      if (!node.key_bound_parameters.empty()) {
        StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "value");
        return false;
      }
      entry.window.push_back(node.instance_id);
      if (EndIsResult(node)) {
        StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "end_position");
        return false;
      }
      return true;
    }
    if (node.later_motions_depend == "tool_or_scene") {
      StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "tool_or_scene");
      return false;
    }
    if (node.timing == "blocking" || node.timing == "stop_here") {
      StopAt(entry, node, LookAheadStop::kBlockingNode);
      entry.node_kind = node.node_id;
      for (const auto &timing : node.accepted_timings)
        if (timing != node.timing)
          entry.other_timings.push_back(timing);
      return false;
    }
    return true;
  });
  if (boundary.has_value())
    StopAt(entry, *boundary->node, boundary->reason);
  return entry;
}

[[nodiscard]] CanonicalValue OrNull(const std::string &text) {
  return text.empty() ? CanonicalValue() : CanonicalValue(text);
}

}  // namespace

std::string_view LookAheadStopName(const LookAheadStop stop) noexcept {
  switch (stop) {
    case LookAheadStop::kBlockingNode:
      return "blocking_node";
    case LookAheadStop::kLaterMotionDepends:
      return "later_motion_depends";
    case LookAheadStop::kParallelBoundary:
      return "parallel_boundary";
    case LookAheadStop::kWindowFull:
      return "window_full";
    case LookAheadStop::kEndOfBranch:
      return "end_of_branch";
  }
  return "end_of_branch";
}

std::string LookAheadBranch(const CapturedProgram &program, const std::string_view instance_id) {
  const CapturedNode *node = program.Node(instance_id);
  while (node != nullptr && !node->parent.empty()) {
    const CapturedNode *parent = program.Node(node->parent);
    if (parent == nullptr || parent->node_id == "parallel")
      break;
    node = parent;
  }
  return node != nullptr ? node->instance_id : std::string(instance_id);
}

std::vector<LookAheadEntry> LookAheadOfLeaf(const CapturedProgram &program, const std::string_view leaf) {
  std::vector<LookAheadEntry> entries;
  if (program.look_ahead_motions <= 0)
    return entries;
  const CapturedNode *node = program.Node(leaf);
  if (node == nullptr || !node->leaf)
    return entries;
  const auto window = static_cast<std::size_t>(program.look_ahead_motions);
  // One look-ahead per robot and per branch (model §2.4): the executing
  // motion's robot, and every robot with a motion ahead in the branch.
  std::set<std::pair<std::string, std::string>> robots;
  if (node->motion && !node->robot_component_id.empty())
    robots.emplace(node->robot_component_id, node->robot_command_target_id);
  const std::string branch = LookAheadBranch(program, node->instance_id);
  static_cast<void>(Traverse(program, *node, branch, [&robots](const CapturedNode &ahead, bool) {
    if (ahead.motion && !ahead.robot_component_id.empty())
      robots.emplace(ahead.robot_component_id, ahead.robot_command_target_id);
    return true;
  }));
  for (const auto &[component, target] : robots)
    entries.push_back(Walk(program, *node, component, target, window));
  return entries;
}

std::vector<LookAheadEntry> WalkLookAhead(const CapturedProgram &program,
                                          const std::vector<std::string> &executing) {
  std::vector<LookAheadEntry> entries;
  for (const auto &id : executing)
    for (auto &entry : LookAheadOfLeaf(program, id))
      entries.push_back(std::move(entry));
  std::sort(entries.begin(), entries.end(), [](const LookAheadEntry &left, const LookAheadEntry &right) {
    return std::tie(left.component_id, left.command_target_id, left.branch) <
           std::tie(right.component_id, right.command_target_id, right.branch);
  });
  return entries;
}

void SortLookAhead(std::vector<const LookAheadEntry *> &entries) {
  std::sort(entries.begin(), entries.end(), [](const LookAheadEntry *left, const LookAheadEntry *right) {
    return std::tie(left->component_id, left->command_target_id, left->branch) <
           std::tie(right->component_id, right->command_target_id, right->branch);
  });
}

CanonicalValue::Array LookAheadArray(const std::vector<LookAheadEntry> &entries) {
  std::vector<const LookAheadEntry *> pointers;
  pointers.reserve(entries.size());
  for (const auto &entry : entries)
    pointers.push_back(&entry);
  return LookAheadArray(pointers);
}

CanonicalValue::Array LookAheadArray(const std::vector<const LookAheadEntry *> &entries) {
  CanonicalValue::Array array;
  array.reserve(entries.size());
  for (const LookAheadEntry *entry_pointer : entries) {
    const LookAheadEntry &entry = *entry_pointer;
    const bool blocking = entry.reason == LookAheadStop::kBlockingNode;
    CanonicalValue other_timings;
    if (blocking) {
      CanonicalValue::Array timings;
      for (const auto &timing : entry.other_timings)
        timings.emplace_back(timing);
      other_timings = CanonicalValue(std::move(timings));
    }
    Object reason{{"code", CanonicalValue(std::string(LookAheadStopName(entry.reason)))},
                  {"node_kind", blocking ? CanonicalValue(entry.node_kind) : CanonicalValue()},
                  {"other_timings", std::move(other_timings)},
                  {"depends_on", OrNull(entry.depends_on)}};
    array.emplace_back(Object{
        {"robot", CanonicalValue(Object{{"component_id", CanonicalValue(entry.component_id)},
                                        {"command_target_id", CanonicalValue(entry.command_target_id)}})},
        {"branch", CanonicalValue(entry.branch)},
        {"stops_at", CanonicalValue(entry.stops_at)},
        {"reason", CanonicalValue(std::move(reason))}});
  }
  return array;
}

}  // namespace manyforge::program_engine
