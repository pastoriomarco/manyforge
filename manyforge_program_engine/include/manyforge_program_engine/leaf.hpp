#pragma once

// The leaf interface (model E3, E4, §2.3; slice S2.3 writes one action per
// catalog node kind against it). A leaf is one action with one result: on
// entry it sends its one request at once, through LeafContext::Send (a
// non-blocking send on the loop, never a wait), and returns RUNNING with
// what it waits for. Each event that matches its wait is judged at its
// arrival (Judge, without effects), and the leaf then acts on what it judged
// (Act: its effects and its step) when its branch is stepped (N3, OD-470
// (aw)). While the tree is scheduled the branch is stepped in the arrival's
// own turn, so Judge then Act is one resume; while it is not (a Halt, a
// failure pause) the judged outcome is kept in the action until Execute. It
// returns its result when the request's real result arrives. No leaf polls
// and no leaf blocks the event loop.
//
// Every call runs on the event loop thread, must not block and does only
// bounded work.

#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

struct CommittedMotion;

struct NodeSpec;
struct TargetBinding;
namespace intent { struct MotionPayload; }

/// What a leaf's entry or resume returns: its result, or RUNNING with its
/// wait. There is no RUNNING without a Wait.
///
/// Besides a success or a failure, a request can end in the two other ways
/// of E4 (S2.3):
/// - not started: the element held the Start before admission (a Stop's
///   fence, a simulator that is not playing) and nothing was done. The node
///   is as if it never ran: its branch re-enters it, as a fresh attempt,
///   once the holds change (Run::HoldsChanged).
/// - interrupted: the opened request was cancelled (a Stop at the element,
///   or the node's own cancel) and the cancel is confirmed. A held node is
///   re-entered as a fresh attempt once its hold is released; a node ended
///   by its parent is ended; otherwise the interruption is the node's
///   failure, with its typed reason.
/// - stopped by an earlier failure (A2, D33): the element stopped the motion
///   because an earlier node's late answer failed; not a failure of its own,
///   its reason names the causing node (`caused_by`), and its outcome key
///   says `stopped_by_earlier_failure`. The tree reacts as if the causing
///   node had been blocking: it fails in its place (run.cpp FailLate).
class LeafStep {
 public:
  [[nodiscard]] static LeafStep Succeeded() { return LeafStep(Kind::kSucceeded); }
  [[nodiscard]] static LeafStep Failed(NodeFailure failure);
  [[nodiscard]] static LeafStep Running(Wait wait);
  [[nodiscard]] static LeafStep NotStarted(NodeFailure reason);
  [[nodiscard]] static LeafStep Interrupted(NodeFailure reason);
  [[nodiscard]] static LeafStep StoppedByEarlierFailure(NodeFailure reason);

  [[nodiscard]] bool running() const noexcept { return kind_ == Kind::kRunning; }
  [[nodiscard]] bool succeeded() const noexcept {
    return kind_ == Kind::kSucceeded;
  }
  [[nodiscard]] bool failed() const noexcept { return kind_ == Kind::kFailed; }
  [[nodiscard]] bool not_started() const noexcept {
    return kind_ == Kind::kNotStarted;
  }
  [[nodiscard]] bool interrupted() const noexcept {
    return kind_ == Kind::kInterrupted;
  }
  [[nodiscard]] bool stopped_by_earlier_failure() const noexcept {
    return kind_ == Kind::kStoppedByEarlierFailure;
  }
  [[nodiscard]] const std::optional<Wait> &wait() const noexcept { return wait_; }
  [[nodiscard]] const std::optional<NodeFailure> &failure() const noexcept {
    return failure_;
  }

 private:
  enum class Kind {
    kSucceeded,
    kFailed,
    kRunning,
    kNotStarted,
    kInterrupted,
    kStoppedByEarlierFailure,
  };
  explicit LeafStep(Kind kind) : kind_(kind) {}
  [[nodiscard]] static LeafStep WithReason(Kind kind, NodeFailure reason);

  Kind kind_;
  std::optional<Wait> wait_;
  std::optional<NodeFailure> failure_;
};

/// What a leaf does when its parent ends it (a Parallel that finished, a
/// Program Stop or Reset ending the tree): per E4, ended at once (nothing
/// sent, a request that completed, no request), or ending (a cancel or
/// release was sent; the leaf waits for its confirmation and then returns its
/// recorded result from Act). The parent returns only when every child it
/// ended is ended (D4 b).
class EndResult {
 public:
  [[nodiscard]] static EndResult Ended() { return EndResult(std::nullopt); }
  [[nodiscard]] static EndResult Ending(Wait wait) {
    return EndResult(std::move(wait));
  }
  [[nodiscard]] bool ended() const noexcept { return !wait_.has_value(); }
  [[nodiscard]] const std::optional<Wait> &wait() const noexcept { return wait_; }

 private:
  explicit EndResult(std::optional<Wait> wait) : wait_(std::move(wait)) {}
  std::optional<Wait> wait_;
};

/// One request of a node's action, typed (C5, OD-470 (b)): the generated
/// input views of its link's request frame, the element and the body (one
/// union value of L1Request / L2Request / L3Request), over the sender's own
/// storage. The engine encodes it inside Send, before Send returns (nothing
/// is kept), with the link's one encoder (OD-470 (ax)), and adds the request
/// id, the run (none for a cycle-scoped L1 row, catalog `cycle_scoped`,
/// OD-429) and the node address.
struct OutgoingRequest {
  struct L1 {
    link::ElementIn element;
    link::UnionIn<link::L1Request> body;
  };
  struct L2 {
    link::L2ElementIn element;
    link::UnionIn<link::L2Request> body;
  };
  struct L3 {
    link::L3ElementIn element;
    link::UnionIn<link::L3Request> body;
  };
  std::variant<L1, L2, L3> frame;
  /// Facts may follow the request's result (an operation's assessment F4
  /// after its result, R1 `after_sent`): the request stays routed to its run
  /// until the leaf calls LeafContext::ReleaseRequest.
  bool facts_follow_result{false};
  /// An owner request of the run's own (its Stops, its Program-dependent
  /// work; OD-495 (8) rule 2, OD-497 (29a)): it goes on its run's own
  /// routes, sized at the run's open (RunStopRoutes + RunWorkRoutes), never
  /// on the shared owner routes.
  bool run_work{false};
  /// Local bookkeeping of an L1 `target_submit`: its motion asked for a
  /// blend, including when the zone is omitted from the wire request.
  bool motion_blend_requested{false};

  /// The link it goes on (its frame's).
  [[nodiscard]] LinkId link() const noexcept {
    return frame.index() == 0U ? LinkId::kExecutionHost
                               : frame.index() == 1U ? LinkId::kManager : LinkId::kModelReceiver;
  }
};

/// The `attribution` member of an L1 request body (contract §1): the
/// internal attribution where the row's catalog column says `internal`
/// (catalog::L1Row::attribution, the one owner of that rule), else null. A
/// producer sets its body's `attribution` from it.
[[nodiscard]] const link::RequestAttributionIn *AttributionOf(link::L1Request body) noexcept;

/// What a leaf can do during its step. Valid only during that call.
class LeafContext {
 public:
  virtual ~LeafContext() = default;
  [[nodiscard]] virtual const NodeAttempt &attempt() const = 0;
  [[nodiscard]] virtual const NodeSpec &spec() const = 0;
  /// The run's Program time.
  [[nodiscard]] virtual Nanoseconds ProgramNow() const = 0;
  /// Encodes the request and hands it to its link (a non-blocking send on
  /// the loop, never a wait) and returns its reference to wait on; or the
  /// link's typed refusal (a request it cannot encode or over its bound, a
  /// closed link, a full route table), which is the node's result.
  [[nodiscard]] virtual std::variant<RequestRef, NodeFailure> Send(const OutgoingRequest &request) = 0;
  /// The current value of a kept subject (the run's `run_scope`, or an
  /// engine-wide declared subject, N4); null before the first value, after a
  /// fact that said it is gone, and for a subject that is not kept.
  [[nodiscard]] virtual const KeptFact *LatestFact(const FactKey &key) const = 0;
  /// Ends the routing of a request sent with `facts_follow_result`.
  virtual void ReleaseRequest(RequestRef request) = 0;
  /// Whether this motion has a blendable next edge in the live tree window.
  [[nodiscard]] virtual CommittedMotion *AdoptCommittedMotion() { return nullptr; }
  [[nodiscard]] virtual bool AllowMotionBlend() const { return false; }
  /// Before a robot Start, discard competing speculation or claim one
  /// compatible preparation when consumption is allowed.
  [[nodiscard]] virtual std::optional<std::uint64_t> ConsumeMotionPreparation(
      const TargetBinding &, const intent::MotionPayload &, bool) { return std::nullopt; }
};

/// What a leaf's judged state will apply at its next Act while the tree is
/// not scheduled (a Halt, a failure pause): DESIGN-042-typed-judge.md §3,
/// decision 143. Memory only; `code` names a code of the error catalog (or
/// a latched refusal's, valid while the leaf's latch is unchanged).
enum class PendingEffectKind : std::uint8_t { kResultReady, kFailurePending, kInterruptTriggered };
enum class PendingOutcome : std::uint8_t {
  kSucceeded,
  kFailed,
  kInterrupted,
  kNotStarted,
  kStoppedByEarlierFailure,
};
enum class PendingTrip : std::uint8_t { kNone, kSignalTrip, kNoSignalTrip, kRuleFailed };
struct PendingEffect {
  std::uint64_t node_attempt_id{};
  PendingEffectKind kind{PendingEffectKind::kResultReady};
  PendingOutcome outcome{PendingOutcome::kSucceeded};
  std::string_view code;
  PendingTrip trip{PendingTrip::kNone};
  bool writes_keys{false};
  bool sends_close{false};
};

/// One node attempt's action. A new object per attempt.
struct AttemptInputs;

class LeafAction {
 public:
  virtual ~LeafAction() = default;
  /// Move from this view only at FinishLeaf, just before destroying the action.
  [[nodiscard]] virtual AttemptInputs *FinishedInputs() noexcept { return nullptr; }
  /// Entry: resolve inputs from one snapshot (S2.2), send the one request.
  [[nodiscard]] virtual LeafStep Enter(LeafContext &context) = 0;
  /// One event that matched the leaf's wait, at its arrival, in arrival
  /// order. Without effects (no Send, no release, no value write, no
  /// result): it updates the action's own judged state only, which keeps
  /// what Act needs (the event itself is not kept by the engine). True when
  /// Act has something to act on.
  [[nodiscard]] virtual bool Judge(LeafContext &context, const RunEvent &event) = 0;
  /// The same for an event this leaf alone receives (an answer or fact
  /// naming its request, a command to its attempt, its met value watch, its
  /// deadline): the leaf may keep it by moving from it, so judging copies
  /// nothing (C2, policy 9). Default: Judge.
  [[nodiscard]] virtual bool JudgeOwned(LeafContext &context, RunEvent &&event) {
    return Judge(context, event);
  }
  /// Acts on everything judged since the last Act, in the order judged, as
  /// a resume with each of those events would: its effects and its step.
  [[nodiscard]] virtual LeafStep Act(LeafContext &context) = 0;
  /// The parent ends the attempt before its result (E4 table, model §2.3).
  [[nodiscard]] virtual EndResult End(LeafContext &context) = 0;

  /// OD-423 (E4 as amended): a wait pauses with the tree during a Halt. True
  /// for the wait kinds (Wait for value, Wait for input, Wait for gripper
  /// status): what their watch reports during the Halt is disregarded at
  /// its arrival (never judged), and they are evaluated again at the resume.
  [[nodiscard]] virtual bool PausesWithHalt() const { return false; }
  /// What Act will apply while the tree is not scheduled (decision 143);
  /// nullopt when nothing judged decides the node. Default: none.
  [[nodiscard]] virtual std::optional<PendingEffect> Pending() const { return std::nullopt; }
  /// OD-423: the first step after a Halt ended. A wait is evaluated on the
  /// current value: a level wait completes if its condition holds now, an
  /// edge wait needs an edge after the resume. It returns its new step (a
  /// result, or RUNNING with its new wait). Called only when PausesWithHalt.
  /// A hold (Stop, Stop all) does not call it: a wait keeps watching then.
  [[nodiscard]] virtual LeafStep ResumeAfterHalt(LeafContext &context) {
    static_cast<void>(context);
    return LeafStep::Running(Wait::ForCommand());
  }
};

// ---------------------------------------------------------------------------
// Phase 5 seam (S5.1-S5.3): the engine-internal data that the run owner
// (P5-E1: run_owner, run, history records) and the node actions and
// look-ahead (P5-E2: node_actions, look_ahead, captured_program) share.
// Owner of this block: P5-E2. Every member is decided (model §2.4-§2.6, contract §3.2-§3.4,
// D24, D30, D32-D35, D39, OD-603, OD-607). None depends on the S5.0 figures:
// the commit instant and the trigger resolution act in the host and the
// Kernel, never in these structs.
//
// The split, in one line: E2 says what a node of the gap is and builds its
// request; E1 reserves its attempt at the arm, sends, keeps the routes and
// writes what the commit gave the node into its NodeCarry; the node's leaf
// reads that carry when the tree passes it.
// ---------------------------------------------------------------------------

/// Triggers per motion (spec 420 §9.2, contract §3.3: "at most 8 per motion";
/// the catalog's `triggers` max). The bound of TriggerProgress::fired.
inline constexpr std::size_t kMaxMotionTriggers = 8U;

/// How a node between two blended motions (the gap) is passed at A's commit
/// (model §2.5 "What the commit means in the tree"; contract §3.4, §3.5).
enum class GapMemberKind : std::uint8_t {
  /// An `in_flow` effect (output, gripper action, publication of a key a host
  /// rule reads): one `effects[]` item of the arm, sent by the element at the
  /// commit with its value fixed at the arm. Passed as sent; its record
  /// completes on the answer; nothing waits for it (D35). A failed answer is
  /// a late failure of this node (D26, D33).
  kEffect,
  /// Engine-only logic or value write: runs in the engine on A's commit
  /// result, in tree order (contract §3.4 "engine-local").
  kEngineLocal,
  /// `decide_ahead`: recorded with the value taken ahead (D24, AheadValue).
  kDecidedAhead,
  /// `confirm_at_blend`: one `confirm[]` item; recorded with the value the
  /// element confirmed when it sent B (OD-603 (4) extension, D39).
  kConfirmed,
};

/// A motion's own tolerances, which decide whether a followed read that feeds
/// it changed (D39: "planned again only when the change exceeds that motion's
/// own tolerances (translation, rotation, joint position)"; no new parameter).
/// Absent: that tolerance does not apply to the motion.
struct MotionTolerances {
  std::optional<double> translation_m;
  std::optional<double> rotation_rad;
  std::optional<double> joint_rad;
  friend bool operator==(const MotionTolerances &, const MotionTolerances &) = default;
};

/// What a `confirm[]` item expects (contract §3.4; D39): for a decision or a
/// wait the check's result (a wait: `true`, it passes only if already true when
/// B is sent, spec 420 §9.2), for a read that feeds a motion the value it was
/// prepared with plus that motion's tolerances. A stale or missing sample
/// counts as changed (the element's rule, not the engine's).
struct ConfirmExpectation {
  struct Read {
    CanonicalValue prepared;
    MotionTolerances tolerances;
  };
  std::variant<bool, Read> expected;
};

/// One node of the gap, in tree order, as the arm carries it (contract §3.4;
/// D35: ids resolved at the arm). Built by E1 at the arm from E2's answer for
/// the node (NodeActionFactory::GapMemberOf); kept with the arm until A's
/// commit result or the disarm.
struct GapMember {
  /// Reserved at the arm (RunOwner::ArmMotion, as B's own attempt). The tree
  /// enters the node with exactly this attempt when it passes it.
  NodeAttempt attempt;
  GapMemberKind kind{GapMemberKind::kEffect};
  /// kEffect: the engine-reserved request id of its `effects[]` item; the
  /// answer arrives on it. Otherwise none.
  std::optional<RequestRef> request;
  /// kConfirmed: the follow request whose value is confirmed (FollowedValue).
  std::optional<RequestRef> follow;
  /// kConfirmed: what the element confirms at B's send.
  std::optional<ConfirmExpectation> confirm;
};

/// The gap a blend arm carries (model §2.5 "What is armed"). Empty for two
/// motions with no node between them (phase 4's only case). A gap that needs
/// a value another node of the same gap produces from values that can still
/// change cannot be armed (`tree_not_there_yet`, unchanged).
struct ArmedGap {
  std::vector<GapMember> members;
  /// A store key read by what the arm computed or evaluated (an engine-local
  /// member, LookAheadEntry::gap_guards), confirmed at B's send expecting
  /// its value at the arm (decision `true` on its guard follow): a change
  /// means no commit (D32). `member`: index into `members`.
  struct Guard {
    std::size_t member{};
    RequestRef follow;
  };
  std::vector<Guard> guards;
};

/// One followed value (contract §3.2 `follow`/`unfollow`, F2; model §2.4
/// "Confirm at blend, exactly"). Opened when the look-ahead prepares with the
/// current value of a `confirm_at_blend` node (LookAheadEntry::Follow);
/// released with the arm or `close_run`. Kept by the run owner with the
/// preparation that used it.
struct FollowedValue {
  /// The `confirm_at_blend` node that reads the value.
  std::string reader;
  RequestRef request;
  /// Moves on each F2 whose check result (decision, wait) or value (read)
  /// differs from the last; a preparation records the revision it used and
  /// is prepared again when it moved (D39 decides what differs).
  std::uint64_t revision{0U};
  /// The latest F2: the check's result, or the value for a read.
  std::optional<std::variant<bool, CanonicalValue>> latest;
  /// A guard follow (ArmedGap::Guard): the store key `reader` reads and its
  /// value when followed (the follow's condition is `key == value`). Empty
  /// key: the reader's own follow.
  std::string guard_key{};
  CanonicalValue guard_value{};
};

/// The keys and values a node's result writes (judged, not yet written).
using ValueWrites = std::vector<std::pair<std::string, CanonicalValue>>;

/// A `decide_ahead` value (D24; model §2.4 "Decide ahead, exactly"): taken
/// once when the motion immediately before the node starts, or, with a
/// blocking node between, when the walk reaches it after that node finished
/// (model §7 q6; look_ahead.hpp DecideAheadOfLeaf); recorded when the tree
/// passes the node, at the commit or at the stop. A Stop before then
/// discards it; it is taken again on Resume.
///
/// Taken by the node's own request (contract O4: the timing changes when a
/// node sends, never which request; the Mock lane's input script rides with
/// it), sent under the attempt the tree later enters the node with
/// (NodeActionFactory::TakeAhead). A decision holds its result; a read holds
/// its answer, judged as on arrival when the tree passes the node (its key
/// written then, E3), and the values that answer gives (`writes`, judged on
/// its arrival: the look-ahead routes by them, OD-626, and the arm computes
/// with them, OD-631); a read that fails holds its failure (OD-627).
struct AheadValue {
  /// Program time at which it was taken.
  Nanoseconds taken_at{0};
  /// The node's read while its answer is not in.
  std::optional<RequestRef> read;
  /// The read's answer (a result with a value; the frame's verified bytes).
  std::string answer;
  LinkId answer_link{LinkId::kExecutionHost};
  /// A decision's result, recorded when the tree passes the node.
  std::optional<LeafStep> step;
  /// A read's answer judged: the values it writes when the tree passes it.
  ValueWrites writes;
};

/// What A's commit gave a node of the gap (model §2.5), written by E1 into
/// the node's NodeCarry on A's commit result and read once by the node's
/// leaf when the tree passes it (Enter); cleared then, and by a Stop before
/// the commit (nothing of the gap started, D32).
struct CommitPass {
  GapMemberKind kind{GapMemberKind::kEffect};
  /// kEffect: the request the element sent at the commit; the leaf passes the
  /// node as sent and the run owner keeps the route to the answer (D35).
  std::optional<RequestRef> sent;
  /// kConfirmed: the value confirmed at B's send, from A's commit result's
  /// confirmation evidence (P5-0 wire).
  std::optional<std::variant<bool, CanonicalValue>> confirmed;
};

/// A motion node's trigger progress within one execution of the node
/// (D30 b; spec 420 §9.2; contract §3.3 `fired`, `travelled`; model §2.6
/// "Resume and retries"). Kept in NodeCarry across the attempts a Stop and
/// Resume or an automatic retry make; sent with each Start (`submit`, `arm`).
///
/// OD-622: an execution runs from the node's entry until its parent receives
/// its result. A Stop and Resume, an automatic retry and an operator Retry
/// of a failure held for intervention stay in it; the motion leaf resets the
/// progress when its result goes to the parent (or the parent ends it), so a
/// loop or a Retry decorator entering the node again starts a new one.
struct TriggerProgress {
  /// Bit i: trigger i of the node's list fired in this execution (F14).
  std::uint8_t fired{0U};
  static_assert(kMaxMotionTriggers <= 8U, "fired holds one bit per trigger");
  /// Travelled so far in this execution (contract §3.3 `travelled`): the
  /// sum of each stopped Start's SubmitResult `travelled`. The element
  /// reduces a from-start point of a fresh plan by it, keeps a from-end
  /// point, and fires a point no longer on the trajectory at its start.
  double travelled_distance_m{0.0};
  double travelled_time_s{0.0};

  [[nodiscard]] bool Fired(std::size_t index) const noexcept {
    return index < kMaxMotionTriggers && ((fired >> index) & 1U) != 0U;
  }
  void Reset() noexcept { *this = TriggerProgress{}; }
};

/// Makes each leaf attempt's action from its captured node (S2.3: one entry
/// per catalog node kind; no plugin loader and no node host, OD-404). A
/// kind it cannot run is the attempt's typed failure.
class LeafFactory {
 public:
  virtual ~LeafFactory() = default;
  [[nodiscard]] virtual std::variant<std::unique_ptr<LeafAction>, NodeFailure>
  NewAttempt(const NodeSpec &leaf, const NodeAttempt &attempt) = 0;
};

}  // namespace manyforge::program_engine
