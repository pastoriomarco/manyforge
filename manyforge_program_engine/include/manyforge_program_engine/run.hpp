#pragma once

// One Program run inside the engine: its tree, its Program clock and its
// ready branches (model §2.2; D37). Owned by the EventLoop and used on the
// event loop thread only: no lock.
//
// Arrival (OD-470 (aw), N3, N6): the loop hands the run each event routed to
// it at the event's arrival. The observer sees it first; then every leaf
// that waits for it judges it at once (LeafAction::Judge, without effects),
// in leaf index order, and a leaf with something to act on puts its branch on
// the run's ready line. Nothing is stored for the leaves between arrival and
// judgement: what was judged is the action's own state. The loop then steps
// the run (Advance) until it is quiescent, before it reads its next message.
//
// A round of Advance: the observer's round start (RB-02); the deadlines that
// passed on the Program clock are judged by their leaves; then each branch
// that was ready when the round began gets one node step, in queue order. A
// step ends when the node returns, sends its request or starts waiting; the
// branch then goes to the back of the run's ready queue (D37). Branches start
// in child order, so the interleaving is the same for the same events, and
// nested Parallels use the same queue. Rounds follow each other until no
// branch is ready (B1): the next request leaves in the arrival's turn. Loops
// stay paced (D6), so a run's work up to its next wait is bounded.
//
// State (C2, C3, C6): everything is sized at Open from the run image
// (run_image.hpp): branches, the ready line, deadlines, the waiter indexes
// (requests, value watches, commands: each leaf's wait holds at most its
// inline entries, wait.hpp), each leaf's one fact watch (N4), the run's
// `run_scope` slot and the changed-node marks. An arrival only judges,
// queues branches and links or unlinks entries that exist: nothing grows.

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/run_image.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace manyforge::program_engine {

/// What a run needs from the engine (the EventLoop implements it).
class RunServices {
 public:
  virtual ~RunServices() = default;
  /// Sends one request of a node attempt on `link` (a non-blocking send on
  /// the loop) and routes its answers and facts to this run.
  [[nodiscard]] virtual std::variant<RequestRef, NodeFailure> Send(RunId run, const NodeAttempt &attempt,
                                                                    const OutgoingRequest &request) = 0;
  virtual void ReleaseRequest(RunId run, RequestRef request) = 0;
  /// S5.1 (contract §3.4 `effects[]`, D35): reserves one L1 request id with
  /// its route to `run`, sending nothing: the element sends the request at
  /// a commit and answers on this id. Released as a sent request is.
  [[nodiscard]] virtual std::variant<RequestRef, NodeFailure> Reserve(RunId run, bool facts_follow_result) = 0;
  /// The current value of a declared engine-wide subject (rule states,
  /// system values, the cell, the scene revision); null when absent.
  [[nodiscard]] virtual const KeptFact *LatestGlobalFact(const FactKey &key) const = 0;
  /// Links `watch` (its run and leaf set) to the declared engine-wide subject
  /// `key`, in (run, leaf) order; it stays unlinked when no such subject is
  /// declared. `observer`: an observer's watch (sees every fact) rather than
  /// a leaf's wait (judges every fact). Memory only.
  virtual void LinkFact(FactWatch &watch, const FactKey &key, bool observer) = 0;
  virtual void UnlinkFact(FactWatch &watch) noexcept = 0;
  /// The run has work (opened, a branch became ready, resumed, holds
  /// changed, ended): the loop steps it in this turn.
  virtual void WakeRun(RunId run) = 0;
};

/// What a run is opened with (S2.4 at run start, from the captured Program).
struct RunSetup {
  RunId program_run_id{};
  NodeSpec root;
  /// Program v5 `min_background_cycle_s` (S2.7), 1 ms to 1 s.
  Nanoseconds minimum_background_cycle{kDefaultMinimumBackgroundCycle};
  /// Required.
  LeafFactory *leaves{nullptr};
  /// Required when a composite's parameter is resolved per attempt.
  ParameterResolver *parameters{nullptr};
  RunObserver *observer{nullptr};
  HoldGate *holds{nullptr};
};

/// S2.4, R4: how a branch parked behind a held node that finished goes on
/// once the hold is released (a failure hold's Retry, Continue, Acknowledge
/// or manual result; recovery.py RecoveryAwareNode: retry enters the node
/// again, manual success returns SUCCESS, every other resolution FAILURE).
enum class ParkedOutcome : std::uint8_t { kAsRecorded, kEnterAgain, kSucceeded, kFailed };

/// A composite's own status in the tree (the run status's `node_statuses`;
/// the runner's py_trees status of the node, program_runtime.py
/// `_presented_node_status`): idle before it is first entered and once its
/// parent or the tree's end ended it (py_trees `stop(INVALID)`); running
/// from each entry until it returns; then its result, kept until it is
/// entered again (as a leaf's). OD-458: once an enclosing composite is
/// entered again, a node not yet reached in that pass shows idle
/// (NodeView::not_reached).
enum class CompositeStatus : std::uint8_t { kIdle, kRunning, kSucceeded, kFailed };

/// What the tree shows of one node.
struct NodeView {
  /// A composite's own status; kIdle for a leaf.
  CompositeStatus status{CompositeStatus::kIdle};
  /// OD-458: an enclosing composite was entered since the node was last
  /// reached (also true for a node never reached under an entered root).
  bool not_reached{false};
};

class Run {
 public:
  /// Builds the tree; a captured Program the engine cannot run is refused
  /// with `program_capture_resolution_failed` and details naming the node
  /// and the problem. The Program clock starts running and the root is ready.
  [[nodiscard]] static std::variant<std::unique_ptr<Run>, TypedError> Open(
      RunSetup setup, const MonotonicClock &clock, RunServices &services);
  ~Run();
  Run(const Run &) = delete;
  Run &operator=(const Run &) = delete;

  [[nodiscard]] RunId id() const noexcept;

  // --- Controls for the run owner (S2.4). ---

  /// False: a Halt, or a failure pause that keeps the tree dormant. The
  /// Program clock stands still. In a failure pause each branch whose event
  /// was judged steps at once (OD-499 (61), E1, E11): a later failure joins
  /// the existing hold, and every other branch waits for Execute. Under a
  /// Halt no node advances (OD-439): events are judged at their arrival and
  /// acted on at Execute, in the order judged. The observer sees each event
  /// at once.
  void SetTreeScheduled(bool scheduled);
  [[nodiscard]] bool tree_scheduled() const noexcept;
  /// OD-423: a Halt pauses the tree (SetTreeScheduled(false)) and its waits.
  /// While halted, what a wait's watch reports (a fact, a met value watch) to
  /// a waiting leaf that PausesWithHalt is disregarded at its arrival (B3);
  /// the leaf is evaluated again on the current value
  /// (LeafAction::ResumeAfterHalt) in the first step after the Halt.
  /// Timeouts stay frozen with the Program clock. Results and accepted frames
  /// are judged at arrival and acted on at Execute, except those for a leaf
  /// its parent ended (D4): it acts on them at once, its result is recorded
  /// and its operation closed; its parent returns at Execute (OD-439).
  void SetHalted(bool halted);
  [[nodiscard]] bool halted() const noexcept;

  /// Ends every branch (Program Stop, Reset): each running leaf is ended as
  /// a parent ends it (E4) and the tree ends once each is ended (D4 b).
  void EndTree();
  /// The hold gate's answers changed: parked branches check it again.
  void HoldsChanged();
  /// How the branch parked at the leaf `node_instance_id` goes on at the
  /// next HoldsChanged. False when no branch is parked at that leaf.
  bool SetParkedOutcome(std::string_view node_instance_id, ParkedOutcome outcome);
  /// A reserved attempt is not entered until its predecessor's commit.
  [[nodiscard]] NodeAttempt ReserveAttempt(std::string_view node);
  [[nodiscard]] std::variant<RequestRef, NodeFailure> SendReserved(
      const NodeAttempt &attempt, const OutgoingRequest &request);
  /// An L1 request id routed to this run and sent by the element itself (a
  /// gap effect of an arm, RunServices::Reserve).
  [[nodiscard]] std::variant<RequestRef, NodeFailure> ReserveRequest(bool facts_follow_result);
  /// D33, OD-621 (1) and (2): node `cause` (attempt `attempt`) failed late
  /// and no running motion of its branch was stopped for it: the deepest
  /// running branch under which it lies ends what it runs (its cancel), then
  /// the cause fails in its place.
  void FailLate(std::string_view cause, std::uint64_t attempt);
  /// D33: a late failure of `cause` fails the cause itself (its own branch
  /// still runs), not a Parallel over it that has joined since (OD-621 (2));
  /// only then does the cause's recovery policy apply.
  [[nodiscard]] bool CauseFailsItself(std::string_view cause) const;
  /// OD-626: whether a failure of Retry `retry`'s child now enters the
  /// child again (a try is left); nullopt when `retry` is no running Retry
  /// (its count is resolved when it is entered).
  [[nodiscard]] std::optional<bool> FailureReenters(NodeIndex retry) const;
  /// Ends the routing of a node request sent with `facts_follow_result`
  /// (S2.4: once the bookkeeping after its result ended).
  void ReleaseRequest(RequestRef request);
  /// An owner answer freed a route used by this run.
  void RequestStep();
  /// Every fact of the declared engine-wide subject `key` reaches the
  /// observer (OnEvent) while watched. Run start only (configuration).
  void WatchFact(const FactKey &key);
  void UnwatchFact(const FactKey &key);

  // --- Reads. ---

  [[nodiscard]] const ProgramClock &program_clock() const noexcept;
  /// Rounds made so far (a run waiting on an edge makes none, gap 5).
  [[nodiscard]] std::uint64_t ticks() const noexcept;
  [[nodiscard]] std::optional<TreeEnd> tree_end() const noexcept;
  /// The flattened tree; node indices are its.
  [[nodiscard]] const RunImage &image() const noexcept;
  /// What the tree shows of `node` now.
  [[nodiscard]] NodeView View(NodeIndex node) const noexcept;
  /// OD-470 (m), M5: the nodes whose View may have changed since the last
  /// ClearChangedNodes, each once, in the order they were first marked: a
  /// composite's status, a reached node no longer shown not reached, every
  /// node of a re-entered composite's subtree that becomes not reached, a
  /// held leaf parked at its entry. Empty when nothing changed.
  [[nodiscard]] std::span<const NodeIndex> ChangedNodes() const noexcept;
  void ClearChangedNodes() noexcept;
  /// The run's current `run_scope` (F3) when `key` is its subject; null
  /// otherwise or before the first one.
  [[nodiscard]] const KeptFact *LatestFact(const FactKey &key) const;
  [[nodiscard]] const KeptFact *LatestRunFact(const FactKey &key) const;

  // --- The event loop's side. ---

  /// An event routed to this run at its arrival (an answer or a fact naming
  /// one of its requests or the run, a closed link): the observer sees it,
  /// then the leaves that wait for it judge it. The run keeps a `run_scope`
  /// fact's value as its current value (KeptFact).
  void Arrive(RunEvent event);
  /// OD-510 (2): a frame for one of the run's requests, before it arrives:
  /// the link rule it breaks (its observer's RunObserver::Admit), else nullopt.
  [[nodiscard]] std::optional<LinkBreach> Admit(const LinkFrame &frame);
  /// OD-541 (5): the run's request `request` (a leaf's Stop) is `unknown`,
  /// its urgent link lost before its acceptance: its one waiting leaf judges
  /// `lost` as the loss of its request's link (L1 itself stays; the
  /// observer is not told: it is no loss of the run's link).
  void RequestLost(RequestRef request, const LinkLost &lost);
  /// An engine-wide fact the run's observer watches: the observer sees it.
  void Observe(const RunEvent &event);
  /// An engine-wide fact the leaf `leaf` waits for: the leaf judges it.
  void JudgeWatched(NodeIndex leaf, const RunEvent &event);
  /// An engine-local event of this run (S2.2: a met value watch, ValueMet;
  /// an operator's answer to a node attempt, Command): judged as Arrive
  /// judges, and the run is woken. Memory only; may be called from the
  /// run's own step (a watch met at once when armed reaches its leaf once
  /// the leaf's wait is set). A Command naming no node only wakes the run.
  void DeliverLocal(RunEvent event);
  /// Steps the run until it is quiescent (rounds, see above).
  void Advance();
  [[nodiscard]] bool Quiescent() const noexcept;
  /// The earliest deadline a branch waits for, on the Program clock; nullopt
  /// when none, or while the tree is not scheduled.
  [[nodiscard]] std::optional<Nanoseconds> EarliestDeadline() const;

 private:
  struct Impl;
  explicit Run(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace manyforge::program_engine
