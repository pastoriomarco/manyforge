#pragma once

// The leaf interface (model E3, E4, §2.3; slice S2.3 writes one action per
// catalog node kind against it). A leaf is one action with one result: on
// entry it sends its one request at once, through LeafContext::Send (a
// memory hand-off to the link writer, never a wait), and returns RUNNING with
// what it waits for; it is resumed with each event that matches its wait and
// returns its result when the request's real result arrives. No leaf polls
// and no leaf blocks the event loop.
//
// Every call runs on the event loop thread, must not block and does only
// bounded work.

#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <memory>
#include <optional>
#include <string>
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
/// recorded result from Resume). The parent returns only when every child it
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

/// One request of a node's action: the element, the command and its members
/// (contract §1 envelope; the run and the node attempt are added by the
/// engine).
struct OutgoingRequest {
  CanonicalValue::Object element;
  std::string command;
  CanonicalValue::Object members;
  /// Facts may follow the request's result (a motion's trigger results F15,
  /// ordering R6): the request stays routed to its run until the leaf calls
  /// LeafContext::ReleaseRequest.
  bool facts_follow_result{false};
};

/// What a leaf can do during its step. Valid only during that call.
class LeafContext {
 public:
  virtual ~LeafContext() = default;
  [[nodiscard]] virtual const NodeAttempt &attempt() const = 0;
  [[nodiscard]] virtual const NodeSpec &spec() const = 0;
  /// The run's Program time.
  [[nodiscard]] virtual Nanoseconds ProgramNow() const = 0;
  /// Hands the request to `link`'s writer (memory only) and returns its
  /// reference to wait on; or the link's typed refusal (a request it cannot
  /// encode or over its bound, a closed link), which is the node's result.
  [[nodiscard]] virtual std::variant<RequestRef, NodeFailure> Send(
      LinkId link, OutgoingRequest request) = 0;
  /// The latest value of a pushed fact's subject (run-scoped or engine-wide);
  /// null before the first one.
  [[nodiscard]] virtual const CanonicalValue::Object *LatestFact(
      const FactKey &key) const = 0;
  /// Ends the routing of a request sent with `facts_follow_result`.
  virtual void ReleaseRequest(RequestRef request) = 0;
};

/// One node attempt's action. A new object per attempt.
class LeafAction {
 public:
  virtual ~LeafAction() = default;
  /// Entry: resolve inputs from one snapshot (S2.2), send the one request.
  [[nodiscard]] virtual LeafStep Enter(LeafContext &context) = 0;
  /// One event that matched the leaf's wait, in arrival order.
  [[nodiscard]] virtual LeafStep Resume(LeafContext &context,
                                        const RunEvent &event) = 0;
  /// The parent ends the attempt before its result (E4 table, model §2.3).
  [[nodiscard]] virtual EndResult End(LeafContext &context) = 0;

  /// OD-423 (E4 as amended): a wait pauses with the tree during a Halt. True
  /// for the wait kinds (Wait for value, Wait for input, Wait for gripper
  /// status): what their watch reports during the Halt is disregarded (the
  /// run drops it), and they are evaluated again at the resume.
  [[nodiscard]] virtual bool PausesWithHalt() const { return false; }
  /// OD-423: the first tick after a Halt ended. A wait is evaluated on the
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
