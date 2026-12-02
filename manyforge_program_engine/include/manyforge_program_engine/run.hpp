#pragma once

// One Program run inside the engine: its tree, its Program clock, its inbox
// and its ready branches (model §2.2; D37). Owned by the EventLoop and used
// on the event loop thread only: no lock.
//
// A tick of a run: the observer's tick start (commands, RB-02); the events
// routed since the last tick go to the leaves that wait for them; the
// deadlines that passed on the Program clock make their branches ready; then
// each branch that was ready when the tick began gets one node step, in
// queue order. A step ends when the node returns, sends its request or
// starts waiting; the branch then goes to the back of the run's ready queue
// (D37). Branches start in child order, so the interleaving is the same for
// the same events, and nested Parallels use the same queue. A run is
// quiescent when no branch is ready and no event is waiting for it.

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <variant>

namespace manyforge::program_engine {

/// What a run needs from the engine (the EventLoop implements it).
class RunServices {
 public:
  virtual ~RunServices() = default;
  /// Sends one request of a node attempt on `link` and routes its answers
  /// and facts to this run.
  [[nodiscard]] virtual std::variant<RequestRef, NodeFailure> Send(
      RunId run, const NodeAttempt &attempt, LinkId link,
      OutgoingRequest request) = 0;
  virtual void ReleaseRequest(RunId run, RequestRef request) = 0;
  /// The latest engine-wide fact of a subject (rule states, system values,
  /// the cell, the scene revision); null before the first one.
  [[nodiscard]] virtual const CanonicalValue::Object *LatestGlobalFact(
      const FactKey &key) const = 0;
  /// Engine-wide facts of `key` are routed to `run` while it watches them.
  virtual void WatchGlobalFact(RunId run, const FactKey &key) = 0;
  virtual void UnwatchGlobalFact(RunId run, const FactKey &key) = 0;
  /// The run has work outside an event (opened, resumed, holds changed,
  /// ended): it joins the ready line.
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
/// (VisitNodes).
enum class CompositeStatus : std::uint8_t { kIdle, kRunning, kSucceeded, kFailed };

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
  /// Program clock stands still and no node advances; events are kept, in
  /// order, for the leaves, and the observer still sees each one at once.
  void SetTreeScheduled(bool scheduled);
  [[nodiscard]] bool tree_scheduled() const noexcept;
  /// OD-423: a Halt pauses the tree (SetTreeScheduled(false)) and its waits.
  /// While halted, what a wait's watch reports is disregarded: a report kept
  /// for a waiting leaf that PausesWithHalt is dropped at the resume, before
  /// the leaf is evaluated again on the current value
  /// (LeafAction::ResumeAfterHalt) in the first tick after it. Timeouts stay
  /// frozen with the Program clock. Results and accepted frames are kept,
  /// except those for a leaf its parent ended (D4): it takes them at once, its
  /// result is recorded and its operation closed; its parent returns at Execute
  /// (OD-439).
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
  /// Ends the routing of a node request sent with `facts_follow_result`
  /// (S2.4: once the bookkeeping after its result ended).
  void ReleaseRequest(RequestRef request);
  /// Engine-wide facts of `key` reach the observer while watched.
  void WatchFact(const FactKey &key);
  void UnwatchFact(const FactKey &key);

  // --- Reads. ---

  [[nodiscard]] const ProgramClock &program_clock() const noexcept;
  /// Ticks made so far (a run waiting on an edge makes none, gap 5).
  [[nodiscard]] std::uint64_t ticks() const noexcept;
  [[nodiscard]] std::optional<TreeEnd> tree_end() const noexcept;
  /// Each node (the root first, in tree order) with a composite's own
  /// status (kIdle for a leaf) and whether it is not reached yet in its
  /// enclosing composites' current pass (OD-458: an enclosing composite was
  /// entered since the node was last reached). One pass over the tree.
  void VisitNodes(
      const std::function<void(const NodeSpec &, CompositeStatus, bool not_reached)> &visit) const;
  /// Moves when what VisitNodes reports changes.
  [[nodiscard]] std::uint64_t composite_revision() const noexcept;
  /// The latest run-scoped fact of a subject (F3 `run_scope`).
  [[nodiscard]] const CanonicalValue::Object *LatestRunFact(
      const FactKey &key) const;

  // --- The event loop's side. ---

  /// An event routed to this run: the observer sees it now; the leaves at
  /// the next tick.
  void Deliver(RunEvent event);
  /// An engine-local event of this run (S2.2: a met value watch, ValueMet):
  /// delivered as Deliver does, and the run is woken. Memory only; may be
  /// called from the run's own tick.
  void DeliverLocal(RunEvent event);
  void Tick();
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
