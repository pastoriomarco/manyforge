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

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace manyforge::program_engine {

struct NodeSpec;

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
///   its reason names the causing node (`caused_by`). The tree's reaction
///   (the causing node fails in its place) is phase 5's (S5.1); until then the
///   tree treats it as interrupted.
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
