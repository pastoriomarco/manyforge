#pragma once

// The look-ahead walk (slice S2.7 part B; spec 400 §7.4.3, §7.4.4; model E8,
// §2.4, §2.11; D12, D28, D31, D38; contract §6).
//
// Per robot and per branch (model §2.4: "walks from the node being executed
// through the branch in tree order, up to N motion nodes of the same robot";
// "one look-ahead per robot and per branch"), the walk goes from the
// branch's executing node, whatever its kind, up to the Program's
// `look_ahead_motions` motions of that robot (0 is off: no entry), and says
// where it stops and why. Each robot with a motion ahead in the branch, and
// the executing motion's robot, has its own entry. The executing node is the
// first node met: blocking, it stops each entry at itself (D31 a). A branch
// is the nearest enclosing Parallel child, or the root.
//
// Tree order is the path the tree takes when what runs succeeds: after a
// Sequence child its next sibling; a Fallback, Inverter or Retry ends with
// its child, so the walk goes on after it. It stops:
// - at a leaf of an automatic dependency, in either timing: a scene change
//   or Set TCP (`later_motion_depends`, `tool_or_scene`);
// - at a leaf whose effective timing is `blocking` or `stop_here`
//   (`blocking_node`, with its kind and the other timings it accepts);
//   `in_flow`, `decide_ahead` and `confirm_at_blend` are walked past;
// - at a motion of the robot with a pending writer of an input (`value`,
//   D38), not counted;
// - at the motion that would exceed the window (`window_full`), not counted;
// - at a motion of the robot whose end position is its result (Move until
//   signal, Probe search, an active contact rule: `end_position`), counted;
//   also at once when the executing motion is one;
// - at a Parallel's entry, and at the end of a Parallel branch
//   (`parallel_boundary`, at the Parallel);
// - at the end of the root branch, and at the end of a loop body (Repeat:
//   whether the loop goes on is not known ahead), `end_of_branch` at that
//   node.
// Another robot's motion is walked past and not counted. Reaction scopes do
// not exist yet (§7.4.7), so `reaction_scope` has no case.
//
// The walk prepares nothing and sends nothing (phase 2: until the Kernel's
// Prepare exists, plan S2.7 step 7); its result is display state only and
// never enters results or History (E8). Pure functions; no lock, no I/O.

#include "manyforge_program_engine/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

struct CapturedProgram;

/// Why a look-ahead stops (spec 400 §7.4.4, the first list).
enum class LookAheadStop : std::uint8_t {
  kBlockingNode,
  kLaterMotionDepends,
  kParallelBoundary,
  kWindowFull,
  kEndOfBranch,
};
[[nodiscard]] std::string_view LookAheadStopName(LookAheadStop stop) noexcept;

/// One look-ahead: one robot in one branch.
struct LookAheadEntry {
  std::string component_id;
  std::string command_target_id;
  /// The branch root's instance id.
  std::string branch;
  /// The node where the walk stops.
  std::string stops_at;
  LookAheadStop reason{LookAheadStop::kEndOfBranch};
  /// `blocking_node`: the node's kind and the other timings it accepts.
  std::string node_kind;
  std::vector<std::string> other_timings;
  /// `later_motion_depends`: `tool_or_scene`, `end_position` or `value`.
  std::string depends_on;
  /// The robot's motions the walk passed, in tree order (at most
  /// `look_ahead_motions`): what phase 4 prepares. Not published: nothing is
  /// prepared in phase 2, so no motion has a mark.
  std::vector<std::string> window;
  /// Followed reads and the prepared-window motion that consumes them.
  struct Follow {
    std::size_t reader{};
    std::size_t motion{};
    friend bool operator==(const Follow &, const Follow &) = default;
  };
  std::vector<Follow> follows;
  /// One alternative per motion that a concurrent writer can block, in
  /// window order. The executing branch's own writers never count twice.
  std::vector<LookAheadEntry> alternatives;
  struct WriterCount {
    std::size_t slot{};
    bool own{};
    friend bool operator==(const WriterCount &, const WriterCount &) = default;
  };
  std::vector<WriterCount> counts;
  [[nodiscard]] const LookAheadEntry &Visible(std::span<const std::size_t> active) const;
  [[nodiscard]] std::size_t StopNameBytes() const;
  friend bool operator==(const LookAheadEntry &, const LookAheadEntry &) = default;
};

/// The root of the branch a node belongs to: the nearest self-or-ancestor
/// whose parent is a Parallel, or the root.
[[nodiscard]] std::string LookAheadBranch(const CapturedProgram &program,
                                          std::string_view instance_id);

/// One executing leaf's look-ahead: one entry per robot (unsorted); empty
/// when `look_ahead_motions` is 0 or `leaf` is no leaf of the Program. It
/// depends on the Program and the leaf only (OD-470 (w): the run owner keeps
/// it per leaf).
[[nodiscard]] std::vector<LookAheadEntry> LookAheadOfLeaf(const CapturedProgram &program,
                                                          std::string_view leaf);

/// The look-ahead of each branch's executing leaf (instance ids of the
/// entered leaves): each leaf's LookAheadOfLeaf, sorted by robot and branch.
[[nodiscard]] std::vector<LookAheadEntry> WalkLookAhead(
    const CapturedProgram &program, const std::vector<std::string> &executing);
/// The same order for entries kept elsewhere.
void SortLookAhead(std::vector<const LookAheadEntry *> &entries);

/// The run status v9 `look_ahead` member (contract §6).
[[nodiscard]] CanonicalValue::Array LookAheadArray(const std::vector<LookAheadEntry> &entries);
[[nodiscard]] CanonicalValue::Array LookAheadArray(const std::vector<const LookAheadEntry *> &entries);

}  // namespace manyforge::program_engine
