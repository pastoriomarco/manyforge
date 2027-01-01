#pragma once

// The Program tree a run executes (model E2, §2.2, §2.3; D4 b, D6, D37):
// the captured nodes, the composites and decorators with memory, and the
// ports a run is opened with. The captured Program is read into a NodeSpec
// tree by S2.7 (Program v5); leaves are S2.3's; parameters come from S2.2's
// value store; holds, the observer and run commands are S2.4's.
//
// Composites (runner map: manyforge_behavior/nodes/control_flow.py and
// executable_node_resolver.py; RB-14):
// - Sequence and Fallback keep their place across RUNNING (memory, E2).
// - Parallel: one branch per child, branches as states of the tree, not
//   threads; its success policy `all` or `one` is resolved per attempt; any
//   child's failure fails it; when it finishes it ends its running children
//   and returns once each ended child's result is recorded (D4 b).
// - Inverter swaps success and failure.
// - Repeat (`num_cycles`) and Retry (`num_attempts`): -1 for indefinitely or
//   1 to 1,000,000, fixed or resolved per attempt, never defaulted. An
//   iteration that waited for something continues at once; one that waited
//   for nothing yields and continues at the Program's minimum background
//   cycle (D6, E7).
// - A composite whose parameter cannot be resolved fails before any child
//   runs, with the input's typed reason.

#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

struct CommittedMotion;

enum class NodeKind : std::uint8_t {
  kSequence,
  kFallback,
  kParallel,
  kInverter,
  kRepeat,
  kRetry,
  kLeaf,
};

/// The bounds of a loop count (control_flow.py `_validated_count`).
inline constexpr std::int64_t kIndefinitely = -1;
inline constexpr std::int64_t kMaximumLoopCount = 1'000'000;

/// The Program's minimum background cycle: its accepted range and default
/// (OD-411 (5): 1 ms to 1 s, default 10 ms; Program v5 `min_background_cycle_s`,
/// S2.7).
inline constexpr Nanoseconds kMinimumBackgroundCycleLow = kMillisecond;
inline constexpr Nanoseconds kMinimumBackgroundCycleHigh = kSecond;
inline constexpr Nanoseconds kDefaultMinimumBackgroundCycle = 10 * kMillisecond;

/// One captured node.
struct NodeSpec {
  std::string node_instance_id;
  /// The catalog node id ("sequence", "parallel", "motion.move_to_pose", ...).
  std::string node_id;
  NodeKind kind{NodeKind::kLeaf};
  /// The composite's one parameter (Parallel `success_policy`, Repeat
  /// `num_cycles`, Retry `num_attempts`) when it is fixed; nullopt when it is
  /// resolved per attempt through the run's ParameterResolver.
  std::optional<CanonicalValue> fixed_parameter;
  std::vector<NodeSpec> children;
};

/// The parameter a composite reads, by kind ("success_policy", "num_cycles",
/// "num_attempts"); empty for the others.
[[nodiscard]] std::string_view CompositeParameter(NodeKind kind) noexcept;

/// A parameter value resolved from one attempt's snapshot, with where it came
/// from (the failure details name the source, orchestration_values.py
/// `input_failure_details`).
struct ResolvedParameter {
  CanonicalValue value;
  /// `parameter`, `program_parameter`, `blackboard_key`, `blackboard_field`
  /// or `expression`.
  std::string source_kind;
  std::optional<std::string> source_reference;
};

/// S2.2: resolves a composite's parameter at the start of each of its
/// attempts from that attempt's snapshot of the Program values. A failure
/// carries the input's typed reason (`node_input_unavailable`,
/// `expression_evaluation_failed`) and is the composite's result.
class ParameterResolver {
 public:
  virtual ~ParameterResolver() = default;
  [[nodiscard]] virtual std::variant<ResolvedParameter, NodeFailure> Resolve(
      const NodeSpec &node, std::string_view parameter) = 0;
};

/// S2.4: whether a node is held by an operator Stop (spec 400 §7.2: leaves
/// hold, the root continues). A held leaf is not entered, and a held branch
/// does not advance past a leaf that finished while held; the branch parks
/// until Run::HoldsChanged.
class HoldGate {
 public:
  virtual ~HoldGate() = default;
  [[nodiscard]] virtual bool Held(const NodeSpec &node) const = 0;
  /// Whether a held leaf's own result is held too (its branch parks before
  /// carrying it up). By default every hold keeps it; the run owner keeps it
  /// only for a failure hold: a completion under a Stop's hold is carried up
  /// and only the next start waits (test_nodes.py
  /// `held_transaction_completes_visibly_...`, `held_repeat_...`; S2.8).
  [[nodiscard]] virtual bool HoldsResult(const NodeSpec &node) const { return Held(node); }
  /// Whether a leaf held before admission (not started) waits for the next
  /// change of its holds before it is entered again. By default it does
  /// (its element holds Starts until the hold revision moves); the run
  /// owner answers on the current run scope: a refusal taken only after the
  /// hold revision it answered in has moved does not wait (E4, OD-438).
  [[nodiscard]] virtual bool NotStartedWaits(const NodeSpec &node) const {
    static_cast<void>(node);
    return true;
  }
};

/// How a run's tree ended.
enum class TreeEnd : std::uint8_t { kSucceeded, kFailed, kEnded };

/// A leaf attempt's end as the tree saw it.
enum class LeafEnd : std::uint8_t {
  kSucceeded,
  kFailed,
  /// Ended at once by its parent or by Run::EndTree (EndResult::Ended: not
  /// sent, completed, or no request; E4).
  kEnded,
  /// LeafStep::NotStarted: held before admission, nothing done (E4 row 1).
  kNotStarted,
  /// LeafStep::Interrupted: cancelled, the cancel confirmed (E4 row 3).
  kInterrupted,
  /// LeafStep::StoppedByEarlierFailure (A2, D33).
  kStoppedByEarlierFailure,
};

/// S2.4 (the run owner) and S2.5 (History): what happens in a run. Every
/// call is on the event loop, in order, and must not block.
class RunObserver {
 public:
  virtual ~RunObserver() = default;
  /// OD-510 (2): a frame for one of the run's requests, before it is routed
  /// (EventLoop::Admit): the link rule it breaks (the link then closes, a
  /// peer violation), else nullopt.
  [[nodiscard]] virtual std::optional<LinkBreach> Admit(const LinkFrame &frame) {
    static_cast<void>(frame);
    return std::nullopt;
  }
  /// Every event routed to the run, in arrival order, when it is routed
  /// (also while the tree is dormant): the facts the owner records Stop
  /// outcomes from (E12, D17, ordering R3).
  virtual void OnEvent(const RunEvent &event) { static_cast<void>(event); }
  /// The start of each tick: commands are applied here (RB-02).
  virtual void OnTickStart() {}
  /// The end of a tick's round (S2.4: one failure-pause Stop over the holds
  /// the round made, as the runner's one Stop per pause).
  virtual void OnTickEnd() {}
  /// A Parallel child, by its root's image index. Its lifetime includes
  /// pacing, transitions between leaves and suspended nested Parallels.
  virtual void OnParallelBranch(std::uint32_t, bool) {}
  [[nodiscard]] virtual CommittedMotion *CommittedMotionFor(std::string_view) { return nullptr; }
  [[nodiscard]] virtual std::optional<std::uint32_t> CommittedSuccessor(const NodeAttempt &) const {
    return std::nullopt;
  }
  virtual void CommittedMotionEntered(const NodeAttempt &) {}
  /// S5.1 (model §2.5, D35): the attempt reserved at the arm for a node of a
  /// committed gap; the tree enters the node with exactly this attempt, also
  /// under a hold (after the commit the gap has run or been sent, E12).
  /// Null for any other node.
  [[nodiscard]] virtual const NodeAttempt *CommittedGapAttempt(std::string_view) const { return nullptr; }
  /// D33: whether the route B was committed on expects this committed gap
  /// node to fail (a decision taken ahead as false, OD-626); a failure it
  /// did not expect is taken as a late failure once B runs.
  [[nodiscard]] virtual bool CommittedGapFails(const NodeAttempt &) const { return false; }
  /// OD-638: a committed gap node the route B was committed on expects to
  /// fail succeeded at the commit: the host and the engine disagree about
  /// the same value, a defect. The observer raises the component fault; the
  /// tree takes no other branch (it reaches B, already sent, and ends it).
  virtual void CommittedGapDisagrees(const NodeAttempt &) {}
  /// OD-638: the branch that found the disagreement has passed the committed
  /// gap and entered B (Run::Arrive, after B's bookkeeping): the observer
  /// ends the run now, also while halted or while a Stop already ends it.
  virtual void CommittedGapDisagreementPassed() {}
  /// D24 (model §2.4): the attempt reserved for a `decide_ahead` node whose
  /// value was taken ahead under it (its read sent with it, O4); the tree
  /// enters the node with it. Null: the node takes a fresh attempt.
  [[nodiscard]] virtual const NodeAttempt *AheadAttempt(std::string_view) const { return nullptr; }
  [[nodiscard]] virtual bool AllowMotionBlend(const NodeAttempt &) const { return false; }
  [[nodiscard]] virtual std::optional<std::uint64_t> ConsumeMotionPreparation(
      const NodeAttempt &, const TargetBinding &, const intent::MotionPayload &, bool) {
    return std::nullopt;
  }
  virtual void OnLeafEntered(const NodeAttempt &attempt) {
    static_cast<void>(attempt);
  }
  /// The motion retries inside the same attempt. Its failed operation is
  /// already in History. The retry number starts at one.
  virtual void OnAutomaticRetry(const NodeAttempt &, const NodeFailure &, std::uint64_t, std::uint64_t,
                                const link::RejectedPose *) {}
  /// A node attempt sent a request (S2.4: the pushed F4 facts and the
  /// results name the request; the owner maps them to the node for its Stop
  /// recording, E12, D17). `sent` as encoded, valid for this call only.
  virtual void OnRequestSent(const NodeAttempt &attempt, RequestRef request, const OutgoingRequest &sent) {
    static_cast<void>(attempt);
    static_cast<void>(request);
    static_cast<void>(sent);
  }
  /// OD-673: the attempt was left waiting for something outside its own
  /// step (a request's answer, a fact, a deadline, a value that does not hold
  /// yet, a Halt); called each time. An attempt never named here completed
  /// in the step it started (a value wait met when armed included).
  virtual void OnLeafWaiting(const NodeAttempt &attempt) { static_cast<void>(attempt); }
  /// OD-673: the attempt's own action's History facts (LeafHistoryFacts),
  /// when any is set; called just before OnLeafFinished.
  virtual void OnLeafHistoryFacts(const NodeAttempt &attempt, const LeafHistoryFacts &facts) {
    static_cast<void>(attempt);
    static_cast<void>(facts);
  }
  /// `ended_by_parent`: its parent (or Run::EndTree) ended the attempt; `end`
  /// is then the result it recorded once its cancel was confirmed, or kEnded.
  virtual void OnLeafFinished(const NodeAttempt &attempt, LeafEnd end,
                              bool ended_by_parent,
                              const NodeFailure *failure, AttemptInputs *) {
    static_cast<void>(attempt);
    static_cast<void>(end);
    static_cast<void>(ended_by_parent);
    static_cast<void>(failure);
  }
  /// A trigger failure that arrived before the motion's verdict. The
  /// observer records the actual result first, then the tree takes the
  /// failure in its place, without ending the finished leaf a second time.
  [[nodiscard]] virtual bool TakeTriggerFailure(const NodeAttempt &) { return false; }
  /// OD-442: the tree ended the branch parked behind `node`'s held result
  /// (a failure hold): the result is not taken; the hold ends with it.
  virtual void OnHeldResultEnded(const NodeSpec &node) {
    static_cast<void>(node);
  }
  /// A composite failed with its own reason (its parameter).
  virtual void OnCompositeFailed(const NodeSpec &node,
                                 const NodeFailure &failure) {
    static_cast<void>(node);
    static_cast<void>(failure);
  }
  virtual void OnTreeFinished(TreeEnd end) { static_cast<void>(end); }
};

}  // namespace manyforge::program_engine
