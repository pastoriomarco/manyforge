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
// its child, so the walk goes on after it. OD-626: a value the walk knows
// ahead (a decision taken ahead, a read held as failed, OD-627, a confirm
// item's current result; LookAheadRoute) gives the route instead: a failure
// ends its Sequence, a Fallback goes on with its next child, an Inverter
// turns it, a Retry enters its child again while tries are left (unknown:
// the walk stops at the Retry, `end_of_branch`), a Repeat ends with it. An
// Inverter over a success that is only assumed keeps the rule above, but
// nothing after it blends (the tree's own route there is not known); a known
// failure the tree holds for the operator stops the walk (`blocking_node`).
// It stops:
// - at a leaf of an automatic dependency, in either timing: a scene change
//   or Set TCP (`later_motion_depends`, `tool_or_scene`);
// - at a leaf whose effective timing is `blocking` or `stop_here`
//   (`blocking_node`, with its kind and the other timings it accepts);
//   `in_flow`, `decide_ahead` and `confirm_at_blend` are walked past;
// - at a motion of the robot with a pending writer of an input (`value`,
//   D38), not counted;
// - at the motion that would exceed the window (`window_full`), not counted;
// - at a motion of the robot whose end position is its result (Move until
//   signal, Probe search: `end_position`), counted; also at once when the
//   executing motion is one. A Move until signal with a zone whose end
//   without a trip continues to the next node is none (OD-659);
// - at a Parallel's entry, and at the end of a Parallel branch
//   (`parallel_boundary`, at the Parallel);
// - at the end of the root branch, and at the end of a loop body (Repeat:
//   whether the loop goes on is not known ahead), `end_of_branch` at that
//   node.
// Another robot's motion is walked past and not counted. Reaction scopes do
// not exist yet (§7.4.7), so `reaction_scope` has no case.
//
// The walk sends nothing. The run owner may prepare the window's immediate
// motion, arm its gap (`gap`) and take the decide-ahead values the walk
// reaches (DecideAheadOfLeaf). The window itself never enters results or History (E8).
// Pure functions; no lock, no I/O.

#include "manyforge_program_engine/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

struct CapturedProgram;
struct CapturedNode;

/// OD-626: what the walk knows ahead of the route (the run owner's answers).
struct LookAheadRoute {
  /// Called as each walk starts (the answers may depend on what the walk
  /// met before: values written on its way).
  std::function<void()> begin;
  /// A leaf's outcome when the tree reaches it, known ahead: true succeeds,
  /// false fails; nullopt: not known (the walk assumes it succeeds). Asked
  /// once per leaf and walk (a leaf met again runs again).
  std::function<std::optional<bool>(const CapturedNode &)> outcome;
  /// Whether a failure of a Retry's child enters the child again (a try is
  /// left); nullopt: not known (the walk stops at the Retry).
  std::function<std::optional<bool>(const CapturedNode &)> retry_reenters;
};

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
  /// `look_ahead_motions`). The first can be prepared. Status publishes the
  /// window's boundary separately from the prepared motion mark.
  std::vector<std::string> window;
  /// The first candidate is the next motion the tree reaches after the
  /// executing motion A on the walk's route (OD-626: through any composite
  /// but a Parallel or a loop's end), and every leaf between them is a gap
  /// leaf (model §2.5 "Eligibility": not a motion, timing `in_flow`,
  /// `decide_ahead` or `confirm_at_blend`; the walk already stopped at
  /// anything else). Not after an Inverter over an assumed success, and
  /// never a Probe search.
  bool immediate_blend_successor{false};
  /// S5.1/S5.2: with `immediate_blend_successor`, the leaves between A and
  /// `window.front()`, in tree order: the gap an arm carries (model §2.5).
  /// Empty for two motions with nothing between them, and when B is not an
  /// immediate successor.
  std::vector<std::string> gap;
  /// Model §2.5 "What is armed": the first confirm item or `in_flow` effect
  /// of `gap` that reads a key an earlier node of the same gap writes, when
  /// that writer's value cannot be computed at the arm (OD-631: its inputs
  /// can still change before the commit). Its value is fixed at the arm,
  /// before that node runs at the commit, so the gap cannot be armed
  /// (`tree_not_there_yet`, carrying this node). An engine-local node never
  /// is one. The run owner reads it before it arms; nullopt: no such node.
  std::optional<std::size_t> gap_not_there_yet;
  /// OD-631: the gap's value writers (indices into `gap`, in order) whose
  /// values the run owner computes at the arm, so that a later confirm item
  /// or effect is armed with them: inputs fixed (literals, keys no writer
  /// can still write before the commit, keys such a writer wrote), and
  /// values taken ahead (their answers).
  std::vector<std::size_t> gap_computed;
  /// OD-631: the gap's confirm items reading those computed values (indices
  /// into `gap`): decisions on Program values whose inputs are then all
  /// fixed, evaluated at the arm and run engine-local at the commit
  /// (nothing is left to confirm at B's send).
  std::vector<std::size_t> gap_evaluated;
  /// A store key read by what is computed or evaluated at the arm (a key an
  /// operator or the system can write; not written in the gap): confirmed
  /// at B's send, expecting its value at the arm (`reader`: index into `gap`).
  struct Guard {
    std::size_t reader{};
    std::string key;
    friend bool operator==(const Guard &, const Guard &) = default;
  };
  std::vector<Guard> gap_guards;
  /// The `confirm_at_blend` reads feeding a prepared-window motion (and the
  /// gap's confirm nodes): confirmed at B's send (OD-651); an I/O one is
  /// read once at B's preparation (RunOwner::ReadConfirmValues).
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
                                                          std::string_view leaf,
                                                          const LookAheadRoute *route = nullptr);

/// S5.2 (D24; model §2.4 "Decide ahead, exactly", §7 q6): the `decide_ahead`
/// leaves whose value is taken now that `leaf` executes: those the walk from
/// `leaf` reaches before the next motion (of any robot) or where the walk
/// stops, in tree order. A motion is the motion immediately before them, so
/// they are taken when it starts; a blocking node between keeps them out of
/// reach until it has finished and the tree has moved on. Empty when
/// `look_ahead_motions` is 0 (no look-ahead: each is evaluated at its entry)
/// or `leaf` is no leaf of the Program. Depends on the Program and the leaf
/// only (the run owner keeps it per leaf, as LookAheadOfLeaf).
[[nodiscard]] std::vector<std::string> DecideAheadOfLeaf(const CapturedProgram &program,
                                                         std::string_view leaf,
                                                         const LookAheadRoute *route = nullptr);

/// OD-626: every route the walk from a leaf can take, computed once at run
/// open (the run owner keeps it per leaf): a decision tree over the values
/// the walk would ask (LookAheadRoute), and the walk at each of its ends.
/// At run time the run owner only answers the questions on one path
/// (bounded, nothing allocated, nothing walked).
struct RoutedLookAhead {
  struct Question {
    /// A `decide_ahead` or `confirm_at_blend` leaf (its outcome), or a Retry
    /// (`retry`: whether a failure of its child enters it again).
    const CapturedNode *node{nullptr};
    bool retry{false};
    /// A confirm-at-blend check reading a key a writer met earlier on this
    /// route writes (`fed`): decided on those writers' values when all are
    /// fixed (`fed_fixed`, OD-631; `fed_by`: the fixed writers met before
    /// it, in walk order), else not known.
    bool fed{false};
    bool fed_fixed{true};
    std::vector<const CapturedNode *> fed_by;
    /// The next question, or the variant -(v + 1), per answer: 0 not known,
    /// 1 succeeds (enters again), 2 fails (does not).
    std::array<std::int32_t, 3> next{-1, -1, -1};
  };
  struct Variant {
    std::vector<LookAheadEntry> entries;
    std::vector<std::string> decide_ahead;
    /// Past the bound of variants: later answers are not looked at; nothing
    /// blends on it.
    bool truncated{false};
  };
  std::vector<Question> questions;
  std::vector<Variant> variants;
  /// The first question, or the variant -(v + 1).
  std::int32_t root{-1};
};
[[nodiscard]] RoutedLookAhead RoutedLookAheadOfLeaf(const CapturedProgram &program, std::string_view leaf,
                                                    std::size_t max_variants);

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
