#include "manyforge_program_engine/look_ahead.hpp"

#include "manyforge_program_engine/captured_program.hpp"

#include <algorithm>
#include <deque>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

/// A motion whose end position is its result (spec 400 §7.4.4 item 2): one
/// that ends where its signal or contact stops it. A contact collision rule
/// does not make one: blended, the successor's rules take over at the
/// hand-over (OD-658). Nor does a Move until signal with a zone whose end
/// without a trip continues to the next node: a trip stops the robot before
/// the next move starts (OD-659 (4), captured_program.cpp).
[[nodiscard]] bool EndIsResult(const CapturedNode &node) {
  return node.later_motions_depend == "end_position";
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

/// What the walk met on its way (OD-626).
struct WalkState {
  /// An Inverter passed over a success that is only assumed: the tree's own
  /// route after it is not known, so nothing after it blends.
  bool assumed_inverter{false};
};

/// The tree order from `start` (visited first) through its branch: each leaf
/// in turn goes to `visit`, which returns false to stop. Returns the boundary
/// reached, or nullopt when `visit` stopped. A leaf succeeds unless `route`
/// knows it fails (OD-626); the composites then route as the tree does.
template <class Visit>
[[nodiscard]] std::optional<Boundary> Traverse(const CapturedProgram &program, const CapturedNode &start,
                                               const std::string &branch, Visit visit,
                                               const LookAheadRoute *route = nullptr, WalkState *state = nullptr) {
  enum class Phase : std::uint8_t { kEnter, kSucceeded, kFailed };
  const CapturedNode *node = &start;
  Phase phase = Phase::kEnter;
  // The phase follows from an outcome known ahead (not assumed).
  bool known = false;
  std::set<const CapturedNode *> asked;
  if (route != nullptr && route->begin)
    route->begin();
  for (;;) {
    if (phase == Phase::kEnter) {
      if (!node->leaf) {
        if (node->node_id == "parallel")
          return Boundary{node, LookAheadStop::kParallelBoundary};
        if (node->children.empty()) {
          phase = Phase::kSucceeded;
          known = false;
        } else {
          node = program.Node(node->children.front());
        }
        continue;
      }
      // A Retry entered again reaches the executing leaf again: its next
      // attempt is not prepared while this one runs; the walk ends there.
      if (node == &start && !asked.insert(nullptr).second)
        return Boundary{node, LookAheadStop::kEndOfBranch};
      if (!visit(*node, node == &start))
        return std::nullopt;
      std::optional<bool> outcome;
      if (route != nullptr && route->outcome && node != &start && asked.insert(node).second)
        outcome = route->outcome(*node);
      phase = outcome.value_or(true) ? Phase::kSucceeded : Phase::kFailed;
      known = outcome.has_value();
      // A known failure the tree holds for the operator: nothing after it
      // runs before the operator acts.
      if (phase == Phase::kFailed && node->recovery_policy == RecoveryPolicy::kPauseForOperator)
        return Boundary{node, LookAheadStop::kBlockingNode};
      continue;
    }
    const bool ok = phase == Phase::kSucceeded;
    if (node->instance_id == branch) {
      const CapturedNode *parent = node->parent.empty() ? nullptr : program.Node(node->parent);
      return parent == nullptr ? Boundary{node, LookAheadStop::kEndOfBranch}
                               : Boundary{parent, LookAheadStop::kParallelBoundary};
    }
    const CapturedNode &parent = *program.Node(node->parent);
    const auto sibling = [&]() -> const CapturedNode * {
      const auto at = std::find(parent.children.begin(), parent.children.end(), node->instance_id);
      return at != parent.children.end() && std::next(at) != parent.children.end() ? program.Node(*std::next(at))
                                                                                   : nullptr;
    };
    if (parent.node_id == "sequence") {
      if (const CapturedNode *next = ok ? sibling() : nullptr) {
        node = next;
        phase = Phase::kEnter;
        continue;
      }
    } else if (parent.node_id == "fallback") {
      if (const CapturedNode *next = ok ? nullptr : sibling()) {
        node = next;
        phase = Phase::kEnter;
        continue;
      }
    } else if (parent.node_id == "inverter") {
      if (known)
        phase = ok ? Phase::kFailed : Phase::kSucceeded;
      else if (state != nullptr)
        state->assumed_inverter = true;
    } else if (parent.node_id == "repeat") {
      // Whether the loop goes on is not known ahead; a failure ends it.
      if (ok)
        return Boundary{&parent, LookAheadStop::kEndOfBranch};
    } else if (parent.node_id == "retry" && !ok) {
      const std::optional<bool> again =
          route != nullptr && route->retry_reenters ? route->retry_reenters(parent) : std::nullopt;
      if (!again.has_value())
        return Boundary{&parent, LookAheadStop::kEndOfBranch};
      if (*again) {
        node = program.Node(parent.children.front());
        phase = Phase::kEnter;
        continue;
      }
    }
    // The composite ends with its child's outcome (as turned above).
    node = &parent;
  }
}

/// A leaf the tree can pass at a commit (model §2.5 "Eligibility"): not a
/// motion, and set to `in_flow`, `decide_ahead` or `confirm_at_blend`.
[[nodiscard]] bool GapLeaf(const CapturedNode &node) {
  return node.leaf && !node.motion &&
         (node.timing == "in_flow" || node.timing == "decide_ahead" || node.timing == "confirm_at_blend");
}

/// A gap node whose value is fixed when the arm is sent (model §2.5 "What
/// is armed"): a confirm item, or an `in_flow` effect the element sends at
/// the commit (an output, a Kernel call, a gripper command, a publication).
/// An engine-local node runs on A's commit result in tree order and sees
/// the gap's earlier writes.
[[nodiscard]] bool FixedAtArm(const CapturedNode &node) {
  if (node.timing == "confirm_at_blend")
    return true;
  return node.timing == "in_flow" &&
         (node.node_id == "io.set_output" || node.node_id == "io.set_outputs" ||
          node.node_id == "gripper.command_position" || node.node_id == "rules.set_active" ||
          node.node_id == "io.clear_outside_change" || (node.node_id == "logic.set_value" && node.publishes));
}

/// D38's writer scope: no writer of `key` can run before A's commit but A
/// itself (its outcome key is written at its result) and a writer in a
/// concurrent branch of a Parallel above `node`.
[[nodiscard]] bool KeyStable(const CapturedProgram &program, const std::string &key, const CapturedNode &node,
                             const CapturedNode &source) {
  if (std::find(source.writes.begin(), source.writes.end(), key) != source.writes.end())
    return false;
  const auto writers = program.writers.find(key);
  if (writers == program.writers.end())
    return true;
  for (const CapturedNode *at = &node; !at->parent.empty();) {
    const CapturedNode &parent = *program.Node(at->parent);
    if (parent.node_id == "parallel")
      for (const std::size_t order : writers->second)
        if (order >= parent.order && order < parent.subtree_end && (order < at->order || order >= at->subtree_end))
          return false;
    at = &parent;
  }
  return true;
}

/// Whether `node` is a decision on Program values alone, which the run owner
/// can evaluate at the arm from values it computed (OD-631).
[[nodiscard]] bool ValueDecision(const CapturedNode &node) {
  return node.node_id == "logic.check_value" || node.node_id == "logic.check_condition";
}

/// Model §2.5 "What is armed", OD-631: the gap's confirm items and effects
/// are fixed at the arm; a reader of a key an earlier gap node writes can be
/// armed only when that writer's value is computed at the arm: a value write
/// (`logic.set_value`) whose inputs cannot change before the commit
/// (literals, keys no writer can still write, KeyStable, or keys such a
/// writer wrote), or a value taken ahead (`decide_ahead`, D24: taken once).
/// An effect reading such keys is armed with the computed values
/// (`computed`: the writers, indices into `gap`, in order). A confirm item
/// reading them is a decision on Program values whose inputs are then all
/// fixed: its result is evaluated at the arm and it runs engine-local at the
/// commit, giving that result (`evaluated`); nothing is left to confirm at
/// B's send (the element would compare its source's value before the gap's
/// writes). The result is the first reader that cannot be armed (nullopt:
/// none). An engine-local node is never a reader here: it runs on A's
/// commit result in tree order. A key an operator or the system can write
/// is never taken as fixed: each store key a computed writer or an evaluated
/// check reads (not written in the gap) is confirmed at B's send, expecting
/// its value at the arm (`guards`: reader index into `gap`, key; a change
/// means no commit, D32).
[[nodiscard]] std::optional<std::size_t> GapNotThereYet(const CapturedProgram &program,
                                                        const std::vector<std::string> &gap,
                                                        const CapturedNode &source,
                                                        std::vector<std::size_t> &computed,
                                                        std::vector<std::size_t> &evaluated,
                                                        std::vector<LookAheadEntry::Guard> &guards) {
  computed.clear();
  evaluated.clear();
  guards.clear();
  std::vector<bool> fixed(gap.size(), false);
  // The last gap writer of `key` before `i`, or gap.size().
  const auto writer_before = [&](const std::size_t i, const std::string &key) {
    std::size_t found = gap.size();
    for (std::size_t j = 0U; j < i; ++j) {
      const auto &writes = program.Node(gap[j])->writes;
      if (std::find(writes.begin(), writes.end(), key) != writes.end())
        found = j;
    }
    return found;
  };
  // Every key `node` (at `i`) reads is fixed before the commit.
  const auto inputs_fixed = [&](const std::size_t i, const CapturedNode &node) {
    for (const auto &key : node.reads) {
      const std::size_t j = writer_before(i, key);
      if (j < gap.size() ? !fixed[j] : !KeyStable(program, key, node, source))
        return false;
    }
    return true;
  };
  std::vector<bool> reads_gap(gap.size(), false);
  for (std::size_t i = 0U; i < gap.size(); ++i) {
    const CapturedNode &node = *program.Node(gap[i]);
    if (FixedAtArm(node)) {
      bool gap_key = false;
      bool unfixed = false;
      for (const auto &key : node.reads)
        if (const std::size_t j = writer_before(i, key); j < gap.size()) {
          gap_key = true;
          unfixed = unfixed || !fixed[j];
        }
      reads_gap[i] = gap_key;
      if (gap_key && node.timing == "confirm_at_blend") {
        if (!ValueDecision(node) || !inputs_fixed(i, node))
          return i;
        evaluated.push_back(i);
      } else if (unfixed) {
        return i;
      }
    }
    if (node.node_id == "logic.set_value")
      fixed[i] = inputs_fixed(i, node);
    else if (node.timing == "decide_ahead" && !node.motion && !node.writes.empty())
      fixed[i] = true;  // its value taken ahead (the arm needs its answer)
  }
  // Only the writers a reader that reads the gap's writes (or a computed
  // writer it needs) reads are computed.
  std::vector<bool> needed(gap.size(), false);
  for (std::size_t i = gap.size(); i-- > 0U;) {
    const CapturedNode &node = *program.Node(gap[i]);
    if (!reads_gap[i] && !needed[i])
      continue;
    for (const auto &key : node.reads)
      if (const std::size_t j = writer_before(i, key); j < gap.size() && fixed[j])
        needed[j] = true;
  }
  for (std::size_t i = 0U; i < gap.size(); ++i)
    if (needed[i])
      computed.push_back(i);
  // The store keys what is computed or evaluated at the arm reads.
  const auto guard = [&](const std::size_t i) {
    for (const auto &key : program.Node(gap[i])->reads)
      if (writer_before(i, key) == gap.size()) {
        const LookAheadEntry::Guard entry{i, key};
        if (std::find(guards.begin(), guards.end(), entry) == guards.end())
          guards.push_back(entry);
      }
  };
  for (const std::size_t i : computed)
    if (program.Node(gap[i])->node_id == "logic.set_value")
      guard(i);
  for (const std::size_t i : evaluated)
    guard(i);
  return std::nullopt;
}

/// OD-631 along a walk: the writers met so far (each leaf in walk order),
/// whether each one's value is fixed before the commit (as GapNotThereYet
/// decides it), and the confirm-at-blend checks fed by them.
class PathWriters {
 public:
  PathWriters(const CapturedProgram &program, const CapturedNode &source) : program_(program), source_(source) {}
  void Clear() { writers_.clear(); }
  /// Whether `node` reads a key a writer met so far writes; `fixed` then
  /// tells whether every such writer's value is fixed.
  [[nodiscard]] bool Fed(const CapturedNode &node, bool &fixed) const {
    bool fed = false;
    fixed = true;
    for (const auto &key : node.reads)
      if (const Writer *writer = Last(key)) {
        fed = true;
        fixed = fixed && writer->fixed;
      }
    return fed;
  }
  /// The writers met so far, in walk order, whose values are fixed.
  [[nodiscard]] std::vector<const CapturedNode *> Fixed() const {
    std::vector<const CapturedNode *> out;
    for (const Writer &writer : writers_)
      if (writer.fixed)
        out.push_back(writer.node);
    return out;
  }
  void Met(const CapturedNode &node) {
    if (node.writes.empty() || node.motion)
      return;
    bool fixed = false;
    if (node.node_id == "logic.set_value") {
      fixed = true;
      for (const auto &key : node.reads) {
        const Writer *writer = Last(key);
        fixed = fixed && (writer != nullptr ? writer->fixed : KeyStable(program_, key, node, source_));
      }
    } else if (node.timing == "decide_ahead") {
      fixed = true;  // its value taken ahead (D24)
    }
    writers_.push_back(Writer{&node, fixed});
  }

 private:
  struct Writer {
    const CapturedNode *node;
    bool fixed;
  };
  [[nodiscard]] const Writer *Last(const std::string &key) const {
    for (auto at = writers_.rbegin(); at != writers_.rend(); ++at)
      if (std::find(at->node->writes.begin(), at->node->writes.end(), key) != at->node->writes.end())
        return &*at;
    return nullptr;
  }
  const CapturedProgram &program_;
  const CapturedNode &source_;
  std::vector<Writer> writers_;
};

/// The immutable writer index is in tree order. Check half-open subtrees,
/// including later nodes of an enclosing Repeat or Retry. Only a sibling
/// branch's activity can change after the walk has been compiled.
bool OtherWriters(const CapturedProgram &program, const CapturedNode &motion,
                  std::vector<LookAheadEntry::WriterCount> &counts) {
  const auto writes = [&](std::size_t begin, std::size_t end) {
    for (const auto &key : motion.reads) {
      const auto writers = program.writers.find(key);
      if (writers == program.writers.end()) continue;
      const auto &orders = writers->second;
      const auto at = std::lower_bound(orders.begin(), orders.end(), begin);
      if (at != orders.end() && *at < end) return true;
    }
    return false;
  };
  const auto *node = &motion;
  bool later = false;
  while (!node->parent.empty()) {
    const auto &parent = *program.Node(node->parent);
    if ((parent.node_id == "repeat" || parent.node_id == "retry") && later) return true;
    if (parent.node_id == "parallel") {
      // Parallel siblings have no before/after order, even inside a loop.
      for (const auto &key : motion.reads) {
        const auto slot = program.writer_slots.find({parent.order, key});
        if (slot == program.writer_slots.end()) continue;
        const auto &orders = program.writers.at(key);
        const auto begin = std::lower_bound(orders.begin(), orders.end(), parent.order);
        const auto own = std::lower_bound(begin, orders.end(), node->order);
        const auto after = std::lower_bound(own, orders.end(), node->subtree_end);
        if (begin != own || (after != orders.end() && *after < parent.subtree_end))
          counts.push_back({slot->second, own != after});
      }
    } else if (node->subtree_end < parent.subtree_end && writes(node->subtree_end, parent.subtree_end)) {
      later = true;
    }
    node = &parent;
  }
  return false;
}

/// One robot's walk from the branch's executing node (the model's §2.4
/// rules, in the order the header lists them). The executing node is the
/// first node the walk meets: blocking, or an automatic dependency, it stops
/// the walk at itself (D31 a: the motion after it is planned once it has
/// run). The robot's own executing motion is not counted and its parameters
/// are already resolved.
[[nodiscard]] LookAheadEntry Walk(const CapturedProgram &program, const CapturedNode &executing,
                                  const std::string &component_id, const std::string &command_target_id,
                                  const std::size_t window, const LookAheadRoute *route) {
  LookAheadEntry entry;
  entry.component_id = component_id;
  entry.command_target_id = command_target_id;
  entry.branch = LookAheadBranch(program, executing.instance_id);
  // OD-626: the gap is every leaf between A and the next motion on the
  // walk's route, while each is a gap leaf.
  std::vector<std::string> gap;
  bool gap_open = executing.motion && SameRobot(executing, entry);
  WalkState state;
  std::map<std::string_view, const CapturedNode *> pending;
  const auto record = [&](const CapturedNode &node) {
    for (const auto &key : node.writes) {
      const auto [at, inserted] = pending.try_emplace(key, &node);
      if (!inserted && (at->second->timing == "decide_ahead" || at->second->timing == "confirm_at_blend"))
        at->second = &node;
    }
  };
  const auto boundary = Traverse(program, executing, entry.branch, [&](const CapturedNode &node, const bool first) {
    bool immediate = false;
    if (!first && gap_open) {
      if (node.motion) {
        immediate = SameRobot(node, entry) && !state.assumed_inverter;
        gap_open = false;
      } else if (GapLeaf(node)) {
        gap.push_back(node.instance_id);
      } else {
        gap_open = false;
      }
    }
    if (node.motion) {
      if (!SameRobot(node, entry)) {
        record(node);
        return true;  // another robot's motion: walked past, not counted
      }
      if (first) {
        if (EndIsResult(node)) {
          StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "end_position");
          return false;
        }
        record(node);
        return true;
      }
      if (entry.window.size() >= window) {
        StopAt(entry, node, LookAheadStop::kWindowFull);
        return false;
      }
      std::vector<LookAheadEntry::WriterCount> counts;
      std::set<std::size_t> followed;
      for (const auto &key : node.reads) {
        const auto found = pending.find(key);
        if (found == pending.end()) continue;
        const auto &writer = *found->second;
        if (writer.timing == "decide_ahead") continue;
        if (writer.timing == "confirm_at_blend") {
          followed.insert(writer.order);
          continue;
        }
        StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "value");
        return false;
      }
      if (OtherWriters(program, node, counts)) {
        StopAt(entry, node, LookAheadStop::kLaterMotionDepends, "value");
        return false;
      }
      if (!counts.empty()) {
        auto &blocked = entry.alternatives.emplace_back();
        blocked.component_id = component_id;
        blocked.command_target_id = command_target_id;
        blocked.branch = entry.branch;
        blocked.window = entry.window;
        blocked.immediate_blend_successor = entry.immediate_blend_successor;
        blocked.gap = entry.gap;
        blocked.gap_not_there_yet = entry.gap_not_there_yet;
        blocked.gap_computed = entry.gap_computed;
        blocked.gap_evaluated = entry.gap_evaluated;
        blocked.gap_guards = entry.gap_guards;
        blocked.follows = entry.follows;
        blocked.counts = std::move(counts);
        StopAt(blocked, node, LookAheadStop::kLaterMotionDepends, "value");
      }
      for (const auto reader : followed) entry.follows.push_back({reader, node.order});
      if (entry.window.empty()) {
        // A Probe search never blends (OD-659 (3)); a move whose end is its
        // result is blended into, its own rule watching from the hand-over.
        entry.immediate_blend_successor = immediate && node.kind != link::NodeParameters::motion_probe_search;
        if (entry.immediate_blend_successor) {
          entry.gap = std::move(gap);
          entry.gap_not_there_yet = GapNotThereYet(program, entry.gap, executing, entry.gap_computed,
                                                   entry.gap_evaluated, entry.gap_guards);
          // Model §2.5 "What is armed": a `confirm_at_blend` node of the
          // gap is confirmed for B as a read feeding B is (OD-651).
          // One evaluated at the arm (OD-631) has nothing to confirm.
          for (std::size_t g = 0U; g < entry.gap.size(); ++g) {
            const CapturedNode &member = *program.Node(entry.gap[g]);
            const LookAheadEntry::Follow follow{member.order, node.order};
            if (member.timing == "confirm_at_blend" &&
                std::find(entry.gap_evaluated.begin(), entry.gap_evaluated.end(), g) == entry.gap_evaluated.end() &&
                std::find(entry.follows.begin(), entry.follows.end(), follow) == entry.follows.end())
              entry.follows.push_back(follow);
          }
        }
      }
      entry.window.push_back(node.instance_id);
      record(node);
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
    record(node);
    return true;
  }, route, &state);
  if (boundary.has_value()) {
    StopAt(entry, *boundary->node, boundary->reason);
    if (boundary->reason == LookAheadStop::kBlockingNode) {
      // A known failure the tree holds for the operator (contract §6: the
      // kind and its other timings).
      entry.node_kind = boundary->node->node_id;
      for (const auto &timing : boundary->node->accepted_timings)
        if (timing != boundary->node->timing)
          entry.other_timings.push_back(timing);
    }
  }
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

std::vector<LookAheadEntry> LookAheadOfLeaf(const CapturedProgram &program, const std::string_view leaf,
                                            const LookAheadRoute *route) {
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
  // The robots come from the walk on the assumed route (asks nothing).
  static_cast<void>(Traverse(program, *node, branch, [&robots](const CapturedNode &ahead, bool) {
    if (ahead.motion && !ahead.robot_component_id.empty())
      robots.emplace(ahead.robot_component_id, ahead.robot_command_target_id);
    return true;
  }));
  for (const auto &[component, target] : robots)
    entries.push_back(Walk(program, *node, component, target, window, route));
  return entries;
}

std::vector<std::string> DecideAheadOfLeaf(const CapturedProgram &program, const std::string_view leaf,
                                           const LookAheadRoute *route) {
  std::vector<std::string> ahead;
  if (program.look_ahead_motions <= 0)
    return ahead;
  const CapturedNode *node = program.Node(leaf);
  if (node == nullptr || !node->leaf)
    return ahead;
  const std::string branch = LookAheadBranch(program, node->instance_id);
  WalkState state;
  static_cast<void>(Traverse(program, *node, branch, [&ahead, &state](const CapturedNode &at, const bool first) {
    // The walk's own stops (Walk): an executing motion whose end is its
    // result, the next motion, a blocking node, an automatic dependency.
    // The executing leaf itself has started: only a motion whose end is
    // its result ends the walk there. Past an Inverter over an assumed
    // success the route is not known: nothing is taken there.
    if (first)
      return !at.motion || !EndIsResult(at);
    if (at.motion || at.later_motions_depend == "tool_or_scene" || at.timing == "blocking" ||
        at.timing == "stop_here" || state.assumed_inverter)
      return false;
    if (at.timing == "decide_ahead")
      ahead.push_back(at.instance_id);
    return true;
  }, route, &state));
  return ahead;
}

RoutedLookAhead RoutedLookAheadOfLeaf(const CapturedProgram &program, const std::string_view leaf,
                                      const std::size_t max_variants) {
  RoutedLookAhead routed;
  const CapturedNode *start = program.Node(leaf);
  // The answers of one walk: per question (a node's order, and whether it
  // asks a Retry for another try) 0 unknown, 1 succeeds or enters again,
  // 2 fails or does not.
  using Key = std::pair<std::size_t, bool>;
  using Answers = std::map<Key, std::uint8_t>;
  struct Asked {
    Key key;
    const CapturedNode *node;
    bool fed{false};
    bool fed_fixed{true};
    std::vector<const CapturedNode *> fed_by{};
  };
  const auto run = [&](const Answers &answers, std::vector<Asked> &asked, RoutedLookAhead::Variant &variant) {
    PathWriters path(program, *start);
    const auto ask = [&](const CapturedNode &node, const bool retry) -> std::optional<bool> {
      const Key key{node.order, retry};
      if (const auto found = answers.find(key); found != answers.end())
        return found->second == 0U ? std::nullopt : std::optional<bool>(found->second == 1U);
      if (std::none_of(asked.begin(), asked.end(), [&](const Asked &a) { return a.key == key; })) {
        Asked entry{key, &node};
        if (!retry && node.timing == "confirm_at_blend") {
          entry.fed = path.Fed(node, entry.fed_fixed);
          if (entry.fed && entry.fed_fixed)
            entry.fed_by = path.Fixed();
        }
        asked.push_back(std::move(entry));
      }
      return std::nullopt;
    };
    LookAheadRoute route;
    route.begin = [&path] { path.Clear(); };
    route.outcome = [&](const CapturedNode &node) -> std::optional<bool> {
      std::optional<bool> answer;
      if (!node.motion && (node.timing == "decide_ahead" || node.timing == "confirm_at_blend"))
        answer = ask(node, false);
      path.Met(node);
      return answer;
    };
    route.retry_reenters = [&](const CapturedNode &node) { return ask(node, true); };
    variant.entries = LookAheadOfLeaf(program, leaf, &route);
    variant.decide_ahead = DecideAheadOfLeaf(program, leaf, &route);
  };
  if (start == nullptr || !start->leaf || program.look_ahead_motions <= 0) {
    routed.root = -1;
    routed.variants.emplace_back();
    return routed;
  }
  // Breadth first: the questions met first on the walk branch first; past
  // `max_variants` walks the rest keeps its assumed answers (truncated: such
  // a route never blends, as its later answers are not looked at).
  struct Pending {
    Answers answers;
  };
  std::deque<Pending> queue;
  queue.push_back(Pending{});
  std::size_t walks = 0U;
  // Links into `questions` are by index (the vector grows): kept as indices.
  std::deque<std::pair<std::int32_t, std::uint8_t>> links;  // question, branch; -1: the root
  links.emplace_back(-1, 0U);
  while (!queue.empty()) {
    Pending pending = std::move(queue.front());
    queue.pop_front();
    const auto [owner, branch] = links.front();
    links.pop_front();
    ++walks;
    std::vector<Asked> asked;
    RoutedLookAhead::Variant variant;
    run(pending.answers, asked, variant);
    std::int32_t target = 0;
    if (!asked.empty() && walks + queue.size() + 3U <= max_variants) {
      const Asked &first = asked.front();
      RoutedLookAhead::Question question;
      question.node = first.node;
      question.retry = first.key.second;
      question.fed = first.fed;
      question.fed_fixed = first.fed_fixed;
      question.fed_by = first.fed_by;
      target = static_cast<std::int32_t>(routed.questions.size());
      routed.questions.push_back(std::move(question));
      for (std::uint8_t answer = 0U; answer < 3U; ++answer) {
        Answers next = pending.answers;
        next.emplace(first.key, answer);
        queue.push_back(Pending{std::move(next)});
        links.emplace_back(target, answer);
      }
    } else {
      if (!asked.empty()) {
        variant.truncated = true;
        for (auto &entry : variant.entries)
          entry.immediate_blend_successor = false;
      }
      target = -static_cast<std::int32_t>(routed.variants.size()) - 1;
      routed.variants.push_back(std::move(variant));
    }
    if (owner < 0)
      routed.root = target;
    else
      routed.questions[static_cast<std::size_t>(owner)].next[branch] = target;
  }
  return routed;
}

const LookAheadEntry &LookAheadEntry::Visible(const std::span<const std::size_t> active) const {
  for (const auto &candidate : alternatives)
    for (const auto count : candidate.counts)
      if (active[count.slot] > static_cast<std::size_t>(count.own)) return candidate;
  return *this;
}

std::size_t LookAheadEntry::StopNameBytes() const {
  auto result = stops_at.size();
  for (const auto &candidate : alternatives) result = std::max(result, candidate.stops_at.size());
  return result;
}

std::vector<LookAheadEntry> WalkLookAhead(const CapturedProgram &program,
                                          const std::vector<std::string> &executing) {
  std::vector<LookAheadEntry> entries;
  std::vector<std::size_t> active(program.writer_slots.size());
  if (!active.empty()) {
    std::vector<bool> entered(program.nodes.size());
    for (const auto &id : executing)
      if (const auto *node = program.Node(id))
        for (const auto branch : node->branches) {
          if (entered[branch]) continue;
          entered[branch] = true;
          for (const auto slot : program.slots_by_branch[branch]) ++active[slot];
        }
  }
  for (const auto &id : executing)
    for (auto &entry : LookAheadOfLeaf(program, id))
      entries.push_back(entry.Visible(active));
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
