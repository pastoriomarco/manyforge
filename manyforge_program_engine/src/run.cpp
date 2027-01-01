// One run's tree and its rounds; see run.hpp and tree.hpp.
//
// Structure. The captured nodes are flattened once into the run image
// (run_image.hpp: pre-order, a parent before its children) with one runtime
// record each in `state`. A branch is the tree's root or one child of an
// entered Parallel: a cursor that is about to enter a node, act on what its
// leaf judged, carry a finished node's result up, wait (a leaf's wait or a
// loop's pacing), wait for its nested Parallel, or is parked by a hold.
// Branches are states of the tree, not threads (model §2.2). The run's ready
// line holds the branches with work, in the order they became ready; each
// gets one node step per round (D37).
//
// Arrival (OD-470 (aw), N3). An event is judged at once by each leaf that
// waits for it: by request id (the run's request index), by attempt (a
// command), by value watch, by link (a lost link: every leaf waiting for a
// request on it, in index order), by the run's `run_scope` (its watch list)
// or, for an engine-wide subject, by the loop through the subject's watch
// list (JudgeWatched). Nothing is kept for the leaves but what each action
// judged; a leaf with something to act on puts its branch on the ready line,
// at most once.
//
// Recursion depth is bounded by the tree's depth; work per step is bounded
// by the node's own work plus a walk up its ancestors.

#include "manyforge_program_engine/run.hpp"

#include "manyforge_program_engine/bounded_tables.hpp"
#include "manyforge_program_engine/node_actions.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

using Index = std::uint32_t;
constexpr Index kNone = kNoNode;

[[nodiscard]] bool IsLoop(const NodeKind kind) noexcept {
  return kind == NodeKind::kRepeat || kind == NodeKind::kRetry;
}

/// `node_input_unavailable` for a resolved value the composite cannot use
/// (control_flow.py `_resolve_attempt`): the field, its source and the typed
/// problem the value breaks.
[[nodiscard]] NodeFailure InvalidInput(const std::string_view parameter,
                                       const std::string &source_kind,
                                       const std::optional<std::string> &reference,
                                       const ProblemKind problem) {
  link::HistNullableStringTextIn path_in;
  path_in.value = parameter;
  link::HistNullableStringIdentityIn reference_in;
  if (reference.has_value())
    reference_in.value = *reference;
  link::ValidationProblemIn finding;
  finding.path = parameter;
  finding.problem = problem;
  link::ErrorDetailsProgramNodeIn details;
  details.input_problem = link::ErrorDetailsProgramNodeInputProblem::invalid;
  details.path = &path_in;
  details.source_kind = source_kind;
  details.source_reference = &reference_in;
  details.problem = &finding;
  return TypedError::Encode(codes::kNodeInputUnavailable, details);
}

/// A run the image cannot build: the code this open has always reported,
/// with the reason the check names.
[[nodiscard]] TypedError CaptureRefused(const ErrorReason reason) {
  return TypedError::Make(codes::kProgramCaptureResolutionFailed, reason);
}


struct RequestRefHash {
  [[nodiscard]] std::uint64_t operator()(const RequestRef &ref) const noexcept {
    return MixHash((ref.request_id << 2U) ^ static_cast<std::uint64_t>(ref.link));
  }
};

struct IdHash {
  [[nodiscard]] std::uint64_t operator()(const std::uint64_t id) const noexcept { return MixHash(id); }
};

/// A leaf fact watch linked to the run's own `run_scope` (FactWatch::slot).
constexpr std::uint32_t kRunScopeSlot = kNoSlot - 1U;

static_assert(kInlineWaitFacts == 1U, "a leaf has one fact watch entry");

/// A report of a wait's watch (OD-423): a pushed fact or a met value watch,
/// not an `accepted` or a `result`.
[[nodiscard]] bool WatchReport(const RunEvent &event) noexcept {
  if (std::holds_alternative<ValueMet>(event))
    return true;
  const auto *frame = std::get_if<LinkFrame>(&event);
  return frame != nullptr && frame->is_fact();
}

}  // namespace

struct Run::Impl {
  enum class At : std::uint8_t {
    kEnter,      // about to enter `node`
    kResume,     // the leaf `node` judged something to act on
    kPropagate,  // `node` finished with `result`; carry it up (after a hold)
    kWaiting,    // the leaf `node` waits
    kPacing,     // the loop `node` waits for its background cycle (D6)
    kSuspended,  // waits for its Parallel `node`
    kParked,     // held before `parked_at` (S2.4's hold gate)
    kEnded,      // its ended leaf finished during a Halt; it finishes at Execute (OD-439)
    kDone,
  };

  struct NodeState {
    // A composite's own status (run.hpp CompositeStatus).
    CompositeStatus status{CompositeStatus::kIdle};
    // When the tree last reached the node (`reached_count` then; 0 never).
    std::uint64_t reached{0U};
    // OD-458: reached before, and an enclosing composite was entered since.
    bool stale{false};
    // In `changed` (M5).
    bool marked{false};
    // Sequence and Fallback: the child they are at (memory, E2).
    std::size_t child{0U};
    // Repeat and Retry.
    std::int64_t count{0};
    std::int64_t completed{0};
    bool iteration_waited{false};
    Nanoseconds iteration_started{0};
    // Parallel (its branches: `parallel_branches` at its child offset).
    bool policy_one{false};
    std::size_t active{0U};
    std::size_t succeeded{0U};
    std::optional<bool> decided;
    Index owner_branch{kNone};
    bool ending_children{false};
    // Leaf.
    std::unique_ptr<LeafAction> action;
    NodeAttempt attempt;
    std::optional<Wait> wait;
    // N4: its fact wait's entry in the subject's watch list (one fact per
    // wait, kInlineWaitFacts).
    FactWatch fact_watch;
    // N3: its action judged something it has not acted on yet.
    bool judged{false};
    bool ending{false};
    Index branch{kNone};
    // Entered as a node of a committed gap (A's commit result passes it).
    bool passing_gap{false};
  };

  struct Branch {
    Index root{kNone};
    Index parallel{kNone};
    At at{At::kDone};
    Index node{kNone};
    bool result{false};
    At parked_at{At::kEnter};
    /// When it last joined the ready line (a round ends at the branches
    /// that joined during it, D37).
    std::uint64_t queue_token{0U};
    bool ending{false};
    /// D33, OD-621 (1): a late failure of `late_cause` (its attempt
    /// `late_attempt`) waits for what the branch runs to end (its cancel; an
    /// atomic action finishes with its real result); then the cause fails in
    /// its place (FailInPlace).
    Index late_cause{kNone};
    std::uint64_t late_attempt{0U};
    /// D33 for A's deferred trigger failure or a committed gap node
    /// failing where B's route expected it to pass. B is already sent, so
    /// the gap is passed to B and B is ended for that failure (FailLate)
    /// before the node fails in its place (Run::Arrive).
    Index gap_cause{kNone};
    std::uint64_t gap_cause_attempt{0U};
    /// OD-638: a committed gap node expected to fail succeeded (a defect,
    /// CommittedGapDisagrees): the branch reaches B on the route B was sent
    /// on and is then ended (Run::Arrive); no other branch is taken.
    bool gap_disagreed{false};
  };


  class Context final : public LeafContext {
   public:
    Context(Impl &run, const Index leaf) : run_(run), leaf_(leaf) {}
    const NodeAttempt &attempt() const override {
      return run_.state[leaf_].attempt;
    }
    const NodeSpec &spec() const override { return run_.image.spec(leaf_); }
    Nanoseconds ProgramNow() const override { return run_.clock.Now(); }
    std::variant<RequestRef, NodeFailure> Send(const OutgoingRequest &request) override {
      auto sent = run_.services.Send(run_.setup.program_run_id, attempt(), request);
      if (const auto *ref = std::get_if<RequestRef>(&sent); ref != nullptr && run_.setup.observer != nullptr)
        run_.setup.observer->OnRequestSent(attempt(), *ref, request);
      return sent;
    }
    CommittedMotion *AdoptCommittedMotion() override {
      return run_.setup.observer != nullptr
          ? run_.setup.observer->CommittedMotionFor(attempt().node_instance_id) : nullptr;
    }
    bool AllowMotionBlend() const override {
      return run_.setup.observer != nullptr && run_.setup.observer->AllowMotionBlend(attempt());
    }
    std::optional<std::uint64_t> ConsumeMotionPreparation(
        const TargetBinding &target, const intent::MotionPayload &payload,
        const bool allow_consume) override {
      if (run_.setup.observer == nullptr)
        return std::nullopt;
      return run_.setup.observer->ConsumeMotionPreparation(attempt(), target, payload, allow_consume);
    }
    const KeptFact *LatestFact(const FactKey &key) const override {
      if (const auto *fact = run_.LatestRunFact(key))
        return fact;
      return run_.services.LatestGlobalFact(key);
    }
    void ReleaseRequest(const RequestRef request) override {
      run_.services.ReleaseRequest(run_.setup.program_run_id, request);
    }
    void OnAutomaticRetry(const NodeFailure &failure, std::uint64_t number, std::uint64_t limit,
                          const link::RejectedPose *pose) override {
      if (run_.setup.observer != nullptr)
        run_.setup.observer->OnAutomaticRetry(attempt(), failure, number, limit, pose);
    }

   private:
    Impl &run_;
    Index leaf_;
  };

  Impl(RunSetup selected, const MonotonicClock &monotonic,
       RunServices &selected_services)
      : setup(std::move(selected)), services(selected_services),
        clock(monotonic) {}

  // ---------------------------------------------------------------------
  // Building: every table sized from the run image (C2, C3, C6).
  // ---------------------------------------------------------------------

  std::optional<TypedError> Build() {
    if (setup.leaves == nullptr)
      return CaptureRefused(ErrorReason::leaf_factory_missing);
    if (setup.minimum_background_cycle < kMinimumBackgroundCycleLow ||
        setup.minimum_background_cycle > kMinimumBackgroundCycleHigh)
      return CaptureRefused(ErrorReason::minimum_background_cycle_invalid);
    auto built = RunImage::Build(setup.root, setup.parameters != nullptr);
    if (auto *refused = std::get_if<TypedError>(&built))
      return std::move(*refused);
    image = std::move(std::get<RunImage>(built));
    const std::size_t nodes = image.size();
    const std::size_t leaves = image.leaf_count();
    const std::size_t capacity = image.branch_capacity();
    state.resize(nodes);
    for (Index node = 0U; node < nodes; ++node)
      if (image.kind(node) == NodeKind::kLeaf) {
        state[node].attempt = NodeAttempt{setup.program_run_id, image.spec(node).node_instance_id, 0U, static_cast<std::uint32_t>(node)};
        state[node].fact_watch.run = setup.program_run_id;
        state[node].fact_watch.leaf = node;
      }
    branches.resize(capacity);
    free_branches.reserve(capacity);
    ready.Reset(capacity);
    deadlines.Reset(capacity);
    parallel_branches.assign(image.child_slots(), kNone);
    // Each leaf waits for its inline entries at most (wait.hpp).
    request_waiters.Reserve(std::max<std::size_t>(kInlineWaitRequests * leaves, 1U));
    value_waiters.Reserve(std::max<std::size_t>(kInlineWaitValues * leaves, 1U));
    command_waiters.Reserve(std::max<std::size_t>(leaves, 1U));
    changed.reserve(nodes);
    scratch.reserve(kInlineWaitRequests * leaves + 1U);
    // D33 (model §2.5): each leaf's Repeat and Retry ancestors, their
    // counters kept at its last finish (FinishLeaf, FailInPlace).
    loop_marks_at.assign(nodes + 1U, 0U);
    for (Index node = 0U; node < nodes; ++node) {
      loop_marks_at[node + 1U] = loop_marks_at[node];
      if (image.kind(node) == NodeKind::kLeaf)
        for (Index at = image.parent(node); at != kNone; at = image.parent(at))
          loop_marks_at[node + 1U] += IsLoop(image.kind(at)) ? 1U : 0U;
    }
    loop_marks.resize(loop_marks_at[nodes]);
    for (Index node = 0U; node < nodes; ++node) {
      std::uint32_t mark = loop_marks_at[node];
      if (image.kind(node) == NodeKind::kLeaf)
        for (Index at = image.parent(node); at != kNone; at = image.parent(at))
          if (IsLoop(image.kind(at)))
            loop_marks[mark++].node = at;
    }
    loop_marked_attempt.assign(nodes, 0U);
    // The run's one run-scoped subject (F3).
    run_scope_key = RunScopeFactKey(setup.program_run_id);
    return std::nullopt;
  }

  /// The run needs a round (a control, a command for the observer): the loop
  /// steps it in this turn.
  void Wake() {
    pending_wake = true;
    services.WakeRun(setup.program_run_id);
  }

  // ---------------------------------------------------------------------
  // M5: the nodes whose view changed.
  // ---------------------------------------------------------------------

  void Mark(const Index node) {
    if (state[node].marked)
      return;
    state[node].marked = true;
    changed.push_back(node);  // Within the reserved nodes.
  }

  /// The tree reaches `node` (OD-458): it is shown reached again; when it is
  /// a composite reached before, every node of its subtree reached before is
  /// now shown not reached (a first entry finds none).
  void Reach(const Index node) {
    NodeState &here = state[node];
    const bool before = here.reached != 0U;
    here.reached = ++reached_count;
    if (here.stale) {
      here.stale = false;
      Mark(node);
    }
    if (!before || image.kind(node) == NodeKind::kLeaf)
      return;
    for (Index below = node + 1U; below < image.subtree_end(node); ++below)
      if (state[below].reached != 0U && !state[below].stale) {
        state[below].stale = true;
        Mark(below);
      }
  }

  void SetStatus(const Index node, const CompositeStatus status) {
    if (state[node].status == status)
      return;
    state[node].status = status;
    Mark(node);
  }

  // ---------------------------------------------------------------------
  // The ready line, deadlines and waits.
  // ---------------------------------------------------------------------

  Index NewBranch(const Index root, const Index parallel) {
    Index id = kNone;
    if (!free_branches.empty()) {
      id = free_branches.back();
      free_branches.pop_back();
    } else {
      id = branch_count++;  // Within the image's branch capacity.
    }
    branches[id] = Branch{};
    branches[id].root = root;
    branches[id].parallel = parallel;
    branches[id].at = At::kEnter;
    branches[id].node = root;
    if (parallel != kNone && setup.observer != nullptr)
      setup.observer->OnParallelBranch(root, true);
    return id;
  }

  void Queue(const Index b) {
    if (ready.Contains(b))
      return;
    branches[b].queue_token = next_token++;
    ready.PushBack(b);
  }

  void Unqueue(const Index b) { ready.Remove(b); }

  /// Still queued, behind the branches that joined meanwhile.
  void Requeue(const Index b) {
    ready.Remove(b);
    branches[b].queue_token = next_token++;
    ready.PushBack(b);
  }

  /// Continues the branch at `node`, in its next step.
  void Continue(const Index b, const Index node) {
    branches[b].at = At::kEnter;
    branches[b].node = node;
    Queue(b);
  }

  /// Whether entering `node` reaches a leaf the observer already committed
  /// (a node of a committed gap, or the committed motion B): the first leaf
  /// down its first children.
  [[nodiscard]] bool CommittedAhead(Index node) const {
    while (image.kind(node) != NodeKind::kLeaf) {
      const auto children = image.children(node);
      if (image.kind(node) == NodeKind::kParallel || children.empty())
        return false;
      node = children.front();
    }
    return Committed(node);
  }

  void AddDeadline(const Index b, const Nanoseconds at) { deadlines.Set(b, at, next_token++); }
  void RemoveDeadline(const Index b) { deadlines.Remove(b); }


  // ---------------------------------------------------------------------
  // Waits: the run's indexes and the leaf's fact watch (N4).
  // ---------------------------------------------------------------------

  /// Links the leaf's fact watch to `key`: the run's own `run_scope`, or a
  /// declared engine-wide subject (through the loop), in leaf order.
  void LinkLeafFact(const Index leaf, const FactKey &key) {
    FactWatch &watch = state[leaf].fact_watch;
    if (key != run_scope_key) {
      services.LinkFact(watch, key, false);
      return;
    }
    FactWatch *before = nullptr;
    FactWatch *after = run_scope_waits;
    while (after != nullptr && after->leaf < leaf) {
      before = after;
      after = after->next;
    }
    watch.slot = kRunScopeSlot;
    watch.prev = before;
    watch.next = after;
    if (before == nullptr)
      run_scope_waits = &watch;
    else
      before->next = &watch;
    if (after != nullptr)
      after->prev = &watch;
  }

  void UnlinkLeafFact(const Index leaf) noexcept {
    FactWatch &watch = state[leaf].fact_watch;
    if (watch.slot == kNoSlot)
      return;
    if (watch.slot != kRunScopeSlot) {
      services.UnlinkFact(watch);
      return;
    }
    if (watch.prev == nullptr)
      run_scope_waits = watch.next;
    else
      watch.prev->next = watch.next;
    if (watch.next != nullptr)
      watch.next->prev = watch.prev;
    watch.prev = nullptr;
    watch.next = nullptr;
    watch.slot = kNoSlot;
  }

  void SetWait(const Index b, const Index leaf, Wait wait) {
    NodeState &node = state[leaf];
    const bool same_fact = node.wait.has_value() && std::equal(node.wait->facts().begin(), node.wait->facts().end(),
                                                               wait.facts().begin(), wait.facts().end());
    if (!same_fact) {
      UnlinkLeafFact(leaf);
      for (const auto &fact : wait.facts())
        LinkLeafFact(leaf, fact);
    }
    ClearOtherWaits(leaf);
    for (const auto &request : wait.requests())
      *request_waiters.Insert(request, leaf).first = leaf;
    if (wait.command())
      *command_waiters.Insert(node.attempt.node_attempt_id, leaf).first = leaf;
    for (const auto watch : wait.values())
      *value_waiters.Insert(watch, leaf).first = leaf;
    if (wait.deadline().has_value())
      AddDeadline(b, *wait.deadline());
    node.wait = std::move(wait);
    // An engine-local event for this leaf made during its own step, before
    // this wait named it (a value watch met at once when armed,
    // ValueStore::Watch; a command to its attempt): it reaches the leaf now.
    if (early_local.has_value() && stepping == leaf) {
      const auto *met = std::get_if<ValueMet>(&*early_local);
      if (met != nullptr ? node.wait->values().contains(met->watch_id) : node.wait->command()) {
        RunEvent local = std::move(*early_local);
        early_local.reset();
        JudgeAt(leaf, std::move(local));
      }
    }
  }

  void ClearWait(const Index leaf) {
    NodeState &node = state[leaf];
    if (!node.wait.has_value())
      return;
    UnlinkLeafFact(leaf);
    ClearOtherWaits(leaf);
    node.wait.reset();
  }

  /// The wait's requests, command, value watches and deadline.
  void ClearOtherWaits(const Index leaf) {
    NodeState &node = state[leaf];
    if (!node.wait.has_value())
      return;
    for (const auto &request : node.wait->requests())
      if (const Index *found = request_waiters.Find(request); found != nullptr && *found == leaf)
        request_waiters.Erase(request);
    if (node.wait->command())
      command_waiters.Erase(node.attempt.node_attempt_id);
    for (const auto watch : node.wait->values())
      if (const Index *found = value_waiters.Find(watch); found != nullptr && *found == leaf)
        value_waiters.Erase(watch);
    if (node.wait->deadline().has_value() && node.branch != kNone)
      RemoveDeadline(node.branch);
  }

  /// After a leaf's step left it waiting: it acts again at once when it
  /// judged something meanwhile (an event of its own step).
  void Waiting(const Index b, const Index leaf) {
    if (state[leaf].judged) {
      branches[b].at = At::kResume;
      Queue(b);
    } else {
      branches[b].at = At::kWaiting;
      LeafWaits(leaf);
    }
    branches[b].node = leaf;
  }

  /// OD-673: the attempt waits for something outside its own step (its
  /// result is not decided in the step it started).
  void LeafWaits(const Index leaf) {
    if (setup.observer != nullptr)
      setup.observer->OnLeafWaiting(state[leaf].attempt);
  }

  /// Around each call into a leaf action that may have effects.
  void BeginStep(const Index leaf) {
    stepping = leaf;
    early_local.reset();
  }
  void EndStep() {
    stepping = kNone;
    early_local.reset();
  }

  void MarkLoopsWaited(const Index node) {
    for (Index p = image.parent(node); p != kNone; p = image.parent(p))
      if (IsLoop(image.kind(p)))
        state[p].iteration_waited = true;
  }

  void StartIteration(const Index loop) {
    state[loop].iteration_waited = false;
    state[loop].iteration_started = clock.Now();
  }

  [[nodiscard]] bool Held(const Index node) const {
    return setup.holds != nullptr && setup.holds->Held(image.spec(node));
  }
  [[nodiscard]] bool HoldsResult(const Index node) const {
    return setup.holds != nullptr && setup.holds->HoldsResult(image.spec(node));
  }
  [[nodiscard]] bool NotStartedWaits(const Index node) const {
    return setup.holds == nullptr || setup.holds->NotStartedWaits(image.spec(node));
  }

  void Park(const Index b, const At resume_at, const Index node,
            const bool result) {
    Branch &branch = branches[b];
    branch.at = At::kParked;
    branch.parked_at = resume_at;
    branch.node = node;
    branch.result = result;
    MarkLoopsWaited(node);
  }


  // ---------------------------------------------------------------------
  // Arrival (N3): every interested wait judges the event at once.
  // ---------------------------------------------------------------------

  [[nodiscard]] const KeptFact *LatestRunFact(const FactKey &key) const {
    return key == run_scope_key && run_scope.present() ? &run_scope : nullptr;
  }

  /// The leaf judges `event` now; with something to act on, its branch joins
  /// the ready line (once) and the run is woken.
  void JudgeAt(const Index leaf, const RunEvent &event) {
    if (!MayJudge(leaf, event))
      return;
    Context context(*this, leaf);
    if (state[leaf].action->Judge(context, event))
      Judged(leaf);
  }
  /// The same for an event `leaf` alone receives: handed over (moved), so
  /// judging copies nothing (C2).
  void JudgeAt(const Index leaf, RunEvent &&event) {
    if (!MayJudge(leaf, event))
      return;
    Context context(*this, leaf);
    if (state[leaf].action->JudgeOwned(context, std::move(event)))
      Judged(leaf);
  }

  [[nodiscard]] bool MayJudge(const Index leaf, const RunEvent &event) const {
    const NodeState &node = state[leaf];
    if (node.action == nullptr || node.branch == kNone)
      return false;  // Its attempt ended: a late event changes nothing (E3).
    // OD-423 (B3): while halted, a paused wait's reports are disregarded at
    // their arrival.
    return !(halted && WatchReport(event) && PausedWait(leaf));
  }

  void Judged(const Index leaf) {
    NodeState &node = state[leaf];
    node.judged = true;
    Branch &branch = branches[node.branch];
    if (branch.at == At::kWaiting && branch.node == leaf) {
      branch.at = At::kResume;
      Queue(node.branch);
      services.WakeRun(setup.program_run_id);  // its branch is ready
    }
  }

  void Arrive(RunEvent event) {
    if (setup.observer != nullptr)
      setup.observer->OnEvent(event);
    if (end.has_value())
      return;
    if (const auto *frame = std::get_if<LinkFrame>(&event)) {
      const auto request = frame->request_id();
      if (request.has_value()) {
        if (const Index leaf = RequestWaiter(RequestRef{frame->link(), *request}); leaf != kNone)
          JudgeAt(leaf, std::move(event));  // its one waiter takes it
        return;
      }
      const auto *scope = frame->l1_fact() != nullptr ? frame->l1_fact()->fact_as_run_scope() : nullptr;
      if (scope == nullptr || RunScopeFactKey(scope->subject()->program_run_id()) != run_scope_key)
        return;  // Another fact naming the run is its observer's (S2.4).
      // Every leaf waiting for the run scope, in index order (judging changes
      // no list), then the current value.
      for (FactWatch *watch = run_scope_waits; watch != nullptr; watch = watch->next)
        JudgeAt(watch->leaf, event);
      run_scope.Keep(frame->message(), scope->value());
      return;
    }
    if (const auto *lost = std::get_if<LinkLost>(&event)) {
      LinkWaiters(lost->link);
      for (std::size_t i = 0U; i < scratch.size(); ++i)
        JudgeAt(scratch[i], event);
    }
  }

  void DeliverLocal(RunEvent event) {
    if (setup.observer != nullptr)
      setup.observer->OnEvent(event);
    if (end.has_value())
      return;
    if (const auto *met = std::get_if<ValueMet>(&event)) {
      if (const Index *leaf = value_waiters.Find(met->watch_id))
        JudgeAt(*leaf, std::move(event));
      else if (stepping != kNone)
        early_local = std::move(event);  // SetWait hands it on if the leaf waits for it
      // Else its attempt ended: nothing to change.
    } else if (const auto *command = std::get_if<Command>(&event); command != nullptr && command->node.has_value()) {
      const Index *leaf = command_waiters.Find(command->node->node_attempt_id);
      if (leaf != nullptr && state[*leaf].attempt.node_instance_id == command->node->node_instance_id)
        JudgeAt(*leaf, std::move(event));
      else if (leaf == nullptr && stepping != kNone &&
               state[stepping].attempt.node_attempt_id == command->node->node_attempt_id &&
               state[stepping].attempt.node_instance_id == command->node->node_instance_id)
        early_local = std::move(event);
    } else if (std::holds_alternative<Command>(event)) {
      // The run's own command is the observer's: one more round for it
      // (RB-02, OnTickStart).
      Wake();
    }
  }

  [[nodiscard]] Index RequestWaiter(const RequestRef request) const {
    const Index *found = request_waiters.Find(request);
    return found == nullptr ? kNone : *found;
  }

  /// The leaves waiting for a request of `link`, in index order (into
  /// `scratch`).
  void LinkWaiters(const LinkId link) {
    scratch.clear();
    for (const auto &entry : request_waiters.entries())
      if (entry.key.link == link)
        scratch.push_back(entry.value);
    std::sort(scratch.begin(), scratch.end());
    scratch.erase(std::unique(scratch.begin(), scratch.end()), scratch.end());
  }


  /// The deadlines that passed: a loop's pacing ends; a waiting leaf judges
  /// its deadline.
  void DeliverDueDeadlines() {
    const Nanoseconds now = clock.Now();
    while (!deadlines.empty() && deadlines.top_at() <= now) {
      const Index b = deadlines.top();
      const Nanoseconds at = deadlines.top_at();
      deadlines.Remove(b);
      Branch &branch = branches[b];
      if (branch.at == At::kPacing) {
        const Index loop = branch.node;
        StartIteration(loop);
        Continue(b, image.children(loop).front());
      } else if (branch.at == At::kWaiting || branch.at == At::kResume) {
        JudgeAt(branch.node, RunEvent(DeadlineReached{at}));
      }
    }
  }

  // ---------------------------------------------------------------------
  // Steps.
  // ---------------------------------------------------------------------

  void Step(const Index b) {
    switch (branches[b].at) {
      case At::kEnter:
        Enter(b, branches[b].node);
        return;
      case At::kResume:
        ActLeaf(b);
        return;
      case At::kPropagate:
        // Unparked by a HoldsChanged while its leaf is still held (another
        // hold moved): it parks again (spec 400 §7.2; S2.4's failure holds).
        if (image.kind(branches[b].node) == NodeKind::kLeaf &&
            HoldsResult(branches[b].node)) {
          Park(b, At::kPropagate, branches[b].node, branches[b].result);
          return;
        }
        Propagate(b, branches[b].node, branches[b].result);
        return;
      default:
        return;
    }
  }

  void FailComposite(const Index node, const NodeFailure &failure) {
    if (setup.observer != nullptr)
      setup.observer->OnCompositeFailed(image.spec(node), failure);
  }

  /// The composite's parameter for this attempt; nullopt after its failure
  /// was reported.
  std::optional<CanonicalValue> ResolveParameter(const Index node,
                                                 std::string &source_kind,
                                                 std::optional<std::string> &reference) {
    const NodeSpec &spec = image.spec(node);
    source_kind = "parameter";
    reference.reset();
    if (spec.fixed_parameter.has_value())
      return *spec.fixed_parameter;
    auto resolved =
        setup.parameters->Resolve(spec, CompositeParameter(spec.kind));
    if (auto *failure = std::get_if<NodeFailure>(&resolved)) {
      FailComposite(node, *failure);
      return std::nullopt;
    }
    auto &value = std::get<ResolvedParameter>(resolved);
    source_kind = value.source_kind;
    reference = value.source_reference;
    return std::move(value.value);
  }

  void Enter(const Index b, Index node) {
    for (;;) {
      const NodeKind kind = image.kind(node);
      NodeState &here = state[node];
      Reach(node);
      if (kind != NodeKind::kLeaf)
        SetStatus(node, CompositeStatus::kRunning);
      switch (kind) {
        case NodeKind::kLeaf:
          if (Held(node) && !Committed(node)) {
            Mark(node);  // reached, not entered: no leaf callback
            Park(b, At::kEnter, node, false);
            return;
          }
          EnterLeaf(b, node);
          return;
        case NodeKind::kSequence:
        case NodeKind::kFallback:
          here.child = 0U;
          node = image.children(node).front();
          continue;
        case NodeKind::kInverter:
          node = image.children(node).front();
          continue;
        case NodeKind::kRepeat:
        case NodeKind::kRetry: {
          std::string source_kind;
          std::optional<std::string> reference;
          const auto value = ResolveParameter(node, source_kind, reference);
          if (!value.has_value()) {
            Propagate(b, node, false);
            return;
          }
          const auto count = LoopCount(*value);
          if (const auto *problem = std::get_if<ProblemKind>(&count)) {
            FailComposite(node, InvalidInput(CompositeParameter(kind),
                                             source_kind, reference, *problem));
            Propagate(b, node, false);
            return;
          }
          here.count = std::get<std::int64_t>(count);
          here.completed = 0;
          StartIteration(node);
          node = image.children(node).front();
          continue;
        }
        case NodeKind::kParallel: {
          std::string source_kind;
          std::optional<std::string> reference;
          const auto value = ResolveParameter(node, source_kind, reference);
          if (!value.has_value()) {
            Propagate(b, node, false);
            return;
          }
          const auto one = SuccessPolicyOne(*value);
          if (!one.has_value()) {
            FailComposite(node,
                          InvalidInput(CompositeParameter(kind), source_kind,
                                       reference, ProblemKind::invalid_value));
            Propagate(b, node, false);
            return;
          }
          here.policy_one = *one;
          here.decided.reset();
          here.succeeded = 0U;
          here.owner_branch = b;
          here.ending_children = false;
          branches[b].at = At::kSuspended;
          branches[b].node = node;
          const auto children = image.children(node);
          const std::size_t offset = image.child_offset(node);
          for (std::size_t i = 0U; i < children.size(); ++i)
            parallel_branches[offset + i] = NewBranch(children[i], node);
          here.active = children.size();
          // Child order: the interleaving is the same for the same events.
          for (std::size_t i = 0U; i < children.size(); ++i)
            Queue(parallel_branches[offset + i]);
          return;
        }
      }
    }
  }


  /// After A's commit, B and the nodes of the gap are entered with the
  /// attempts reserved at the arm, also under a hold (model §2.5, E12).
  [[nodiscard]] bool Committed(const Index leaf) const {
    if (setup.observer == nullptr)
      return false;
    const std::string &id = image.spec(leaf).node_instance_id;
    return setup.observer->CommittedMotionFor(id) != nullptr || setup.observer->CommittedGapAttempt(id) != nullptr;
  }

  void EnterLeaf(const Index b, const Index leaf) {
    NodeState &node = state[leaf];
    const NodeSpec &spec = image.spec(leaf);
    ClearWait(leaf);
    const auto *committed = setup.observer != nullptr
        ? setup.observer->CommittedMotionFor(spec.node_instance_id) : nullptr;
    const NodeAttempt *gap = committed == nullptr && setup.observer != nullptr
        ? setup.observer->CommittedGapAttempt(spec.node_instance_id) : nullptr;
    const NodeAttempt *ahead = committed == nullptr && gap == nullptr && setup.observer != nullptr
        ? setup.observer->AheadAttempt(spec.node_instance_id) : nullptr;
    if (committed != nullptr)
      node.attempt = committed->attempt;
    else if (gap != nullptr)
      node.attempt = *gap;
    else if (ahead != nullptr)
      node.attempt = *ahead;
    else
      node.attempt.node_attempt_id = ++attempts;
    node.ending = false;
    node.judged = false;
    node.branch = b;
    node.passing_gap = gap != nullptr;
    branches[b].at = At::kWaiting;
    branches[b].node = leaf;
    if (setup.observer != nullptr)
      setup.observer->OnLeafEntered(node.attempt);
    auto made = setup.leaves->NewAttempt(spec, node.attempt);
    if (auto *failure = std::get_if<NodeFailure>(&made)) {
      FinishLeaf(b, leaf, LeafEnd::kFailed, failure);
      return;
    }
    node.action = std::move(std::get<std::unique_ptr<LeafAction>>(made));
    Context context(*this, leaf);
    BeginStep(leaf);
    const LeafStep step = node.action->Enter(context);
    if (committed != nullptr) setup.observer->CommittedMotionEntered(node.attempt);
    Apply(b, leaf, step);
    EndStep();
  }

  void Apply(const Index b, const Index leaf, const LeafStep &step) {
    if (step.running()) {
      SetWait(b, leaf, *step.wait());
      Waiting(b, leaf);
      MarkLoopsWaited(leaf);
      return;
    }
    FinishLeaf(b, leaf, EndOf(step),
               step.failure().has_value() ? &*step.failure() : nullptr);
  }
  [[nodiscard]] static LeafEnd EndOf(const LeafStep &step) noexcept {
    if (step.succeeded())
      return LeafEnd::kSucceeded;
    if (step.not_started())
      return LeafEnd::kNotStarted;
    if (step.interrupted())
      return LeafEnd::kInterrupted;
    if (step.stopped_by_earlier_failure())
      return LeafEnd::kStoppedByEarlierFailure;
    return LeafEnd::kFailed;
  }


  /// The leaf acts on what it judged (N3): its effects and its step.
  void ActLeaf(const Index b) {
    const Index leaf = branches[b].node;
    NodeState &node = state[leaf];
    branches[b].at = At::kWaiting;
    if (node.action == nullptr || !node.judged) {
      MarkLoopsWaited(leaf);
      LeafWaits(leaf);
      return;
    }
    node.judged = false;
    Context context(*this, leaf);
    BeginStep(leaf);
    const LeafStep step = node.action->Act(context);
    Apply(b, leaf, step);
    EndStep();
  }

  void FinishLeaf(const Index b, const Index leaf, const LeafEnd end_of_leaf,
                  const NodeFailure *failure) {
    NodeState &node = state[leaf];
    ClearWait(leaf);
    node.judged = false;
    // A leaf a late failure ends is ended by its parent (OD-621 (1)).
    const bool late = branches[b].late_cause != kNone && !branches[b].ending;
    const bool ended = branches[b].ending;
    // D33: the loop counters as they stand when this node ran, should a late
    // failure make it fail in its place later (FailInPlace). A node a late
    // failure ended did not run to its end: its marks stay its last run's.
    if (!late && end_of_leaf != LeafEnd::kStoppedByEarlierFailure) {
      for (std::uint32_t m = loop_marks_at[leaf]; m < loop_marks_at[leaf + 1U]; ++m) {
        loop_marks[m].count = state[loop_marks[m].node].count;
        loop_marks[m].completed = state[loop_marks[m].node].completed;
      }
      loop_marked_attempt[leaf] = node.attempt.node_attempt_id;
    }
    if (setup.observer != nullptr && node.action)
      if (const LeafHistoryFacts facts = node.action->HistoryFacts();
          facts.changed_values || facts.matched_when_armed || facts.timed_wait_completed ||
          facts.rejected_pose || facts.pick_evidence)
        setup.observer->OnLeafHistoryFacts(node.attempt, facts);
    if (setup.observer != nullptr)
      setup.observer->OnLeafFinished(node.attempt, end_of_leaf, ended || late, failure,
                                     node.action ? node.action->FinishedInputs() : nullptr);
    node.action.reset();
    node.branch = kNone;
    if (late) {
      TakeLateFailure(b, leaf);
      return;
    }
    const bool passing_gap = std::exchange(node.passing_gap, false);
    if (passing_gap && end_of_leaf == LeafEnd::kSucceeded && setup.observer != nullptr &&
        setup.observer->CommittedGapFails(node.attempt)) {
      // OD-638: recorded with its real result; a defect, not a route. The
      // route B was sent on is the only one followed (to B's bookkeeping),
      // then the branch ends.
      setup.observer->CommittedGapDisagrees(node.attempt);
      branches[b].gap_disagreed = true;
      Propagate(b, leaf, false);
      return;
    }
    const auto successor = end_of_leaf == LeafEnd::kSucceeded && setup.observer != nullptr
        ? setup.observer->CommittedSuccessor(node.attempt) : std::nullopt;
    const bool failed_gap = passing_gap && end_of_leaf != LeafEnd::kSucceeded &&
        setup.observer != nullptr && !setup.observer->CommittedGapFails(node.attempt);
    const bool failed_trigger = !ended && setup.observer != nullptr &&
        setup.observer->TakeTriggerFailure(node.attempt);
    if (failed_gap || successor) {
      // An earlier submit of this attempt may have fired a trigger whose
      // failure arrived during the retry. Keep the first cause while
      // traversing the committed route. Run::Arrive ends B for it.
      if ((failed_gap || failed_trigger) && branches[b].gap_cause == kNone) {
        branches[b].gap_cause = leaf;
        branches[b].gap_cause_attempt = node.attempt.node_attempt_id;
      }
      // The next motion is already sent. Advancing to its bookkeeping is
      // part of taking A's result, even if a Halt or end raced with commit:
      // the tree passes the committed gap in tree order (its route, OD-626)
      // to B (Run::Arrive enters them before the branch ends).
      Propagate(b, leaf, true);
      return;
    }
    if (ended) {
      // OD-439: a Halt freezes what the Program does next, not its
      // bookkeeping: the ended leaf's result is recorded now; its parent
      // returns at Execute.
      if (halted) {
        branches[b].at = At::kEnded;
        return;
      }
      BranchFinished(b, false);
      return;
    }
    if (failed_trigger) {
      FailInPlace(b, leaf, node.attempt.node_attempt_id, leaf);
      return;
    }
    // D33 (S5.1): a motion stopped by an earlier node's late failure is
    // ended by its parent, not failed: the causing node fails in its place,
    // as if it had been blocking, and the failure takes its parents' normal
    // path (a Sequence fails, a Fallback tries its next child). Effects that
    // later commits sent stay done. It is the run's answer to the motion's
    // result whatever holds it (the late failure is the earlier event).
    if (end_of_leaf == LeafEnd::kStoppedByEarlierFailure && failure != nullptr)
      if (const Index cause = CauseInBranch(b, *failure); cause != kNone) {
        FailInPlace(b, cause, CausingAttempt(*failure), leaf);
        return;
      }
    // E4 (S2.3): a node held before admission is not started, and a held
    // node whose request was cancelled is interrupted; either is entered
    // again, as a fresh attempt, when its holds change. A not-started node
    // always waits for that change (its element holds Starts until the hold
    // revision moves). An interruption that is no hold is the node's failure.
    // The owner decides on the run scope it has when the result is taken:
    // a hold that already moved on enters the node again at once (Enter
    // parks it if another hold holds it).
    if (end_of_leaf == LeafEnd::kNotStarted && !NotStartedWaits(leaf)) {
      Continue(b, leaf);
      return;
    }
    if (end_of_leaf == LeafEnd::kNotStarted ||
        ((end_of_leaf == LeafEnd::kInterrupted ||
          end_of_leaf == LeafEnd::kStoppedByEarlierFailure) &&
         Held(leaf))) {
      Park(b, At::kEnter, leaf, false);
      return;
    }
    const bool succeeded = end_of_leaf == LeafEnd::kSucceeded;
    // A held branch does not carry up the result of a node whose result is
    // held (a failure hold); a completion under a Stop's hold goes up, and
    // the next node waits at its entry (S2.8, test_nodes.py).
    if (HoldsResult(leaf)) {
      Park(b, At::kPropagate, leaf, succeeded);
      return;
    }
    Propagate(b, leaf, succeeded);
  }

  /// D33: the node a `stopped_by_earlier_failure` names (its reason's
  /// `caused_by`), when it is under this branch's root, also inside a
  /// Parallel that has joined since (OD-621 (2)); kNone otherwise: a cause
  /// outside the branch breaks the blend chain's rule (a chain never crosses
  /// a Parallel, model §2.4), and the node takes the interruption path.
  [[nodiscard]] Index CauseInBranch(const Index b, const NodeFailure &failure) const {
    const auto *details = failure.empty() ? nullptr : failure.error().details_as_execution_abort();
    const link::NodeAddress *by = details != nullptr ? details->caused_by() : nullptr;
    if (by == nullptr || by->node_instance_id() == nullptr)
      return kNone;
    const Index cause = image.Find(by->node_instance_id()->string_view());
    if (cause == kNone)
      return kNone;
    for (Index at = cause; at != kNone; at = image.parent(at))
      if (at == branches[b].root)
        return cause;
    return kNone;
  }

  /// D33, OD-621 (1) and (2): the cause `cause` (attempt `attempt`) failed
  /// late, with no motion of its branch stopped for it (it had stopped
  /// exactly, or none runs). The deepest branch still running under which
  /// the cause lies ends what it runs, as a parent ends a node (its cancel;
  /// an atomic action completes with its real result), then the cause fails
  /// in its place. A branch already ending is ended by its parent: that end
  /// wins.
  void FailLate(const Index cause, const std::uint64_t attempt) {
    if (end.has_value())
      return;
    const Index b = LiveBranchOver(cause);
    if (b == kNone || branches[b].ending || branches[b].late_cause != kNone)
      return;
    Branch &branch = branches[b];
    branch.late_cause = cause;
    branch.late_attempt = attempt;
    switch (branch.at) {
      case At::kWaiting:
      case At::kResume: {
        const Index leaf = branch.node;
        NodeState &node = state[leaf];
        node.ending = true;
        Context context(*this, leaf);
        BeginStep(leaf);
        const EndResult result = node.action->End(context);
        if (result.ended()) {
          FinishLeaf(b, leaf, LeafEnd::kEnded, nullptr);
          EndStep();
          return;
        }
        SetWait(b, leaf, *result.wait());
        EndStep();
        Waiting(b, leaf);
        return;
      }
      case At::kSuspended:
        // A nested Parallel ends its children first (CompleteIfDone).
        EndChildren(branch.node);
        CompleteIfDone(branch.node);
        return;
      case At::kEnter:
      case At::kPropagate:
      case At::kParked:
      case At::kPacing:
        // Nothing runs. A leaf whose result is held (a failure hold) is
        // ended: the observer drops its hold (OD-442), as EndBranch.
        // Keep the new failure hold on the cause itself when F16 arrived
        // while that same attempt was parked for an operator Stop.
        if (branch.at != At::kPacing && image.kind(branch.node) == NodeKind::kLeaf &&
            (branch.node != cause || state[cause].attempt.node_attempt_id != attempt) &&
            HoldsResult(branch.node) && setup.observer != nullptr)
          setup.observer->OnHeldResultEnded(image.spec(branch.node));
        RemoveDeadline(b);
        Unqueue(b);
        TakeLateFailure(b, branch.node);
        return;
      case At::kEnded:
      case At::kDone:
        branch.late_cause = kNone;
        return;
    }
  }

  /// The deepest branch still running whose root lies over `node` (kNone
  /// once the tree ended).
  [[nodiscard]] Index LiveBranchOver(const Index node) const {
    for (Index at = node; at != kNone; at = image.parent(at))
      for (Index i = 0U; i < branch_count; ++i)
        if (branches[i].at != At::kDone && branches[i].root == at)
          return i;
    return kNone;
  }

  /// The cause's own branch still runs: no joined Parallel lies between it
  /// and the branch its late failure is taken in (FailInPlace fails the
  /// cause itself, not a Parallel over it).
  [[nodiscard]] bool OwnBranchRuns(const Index cause) const {
    const Index b = LiveBranchOver(cause);
    if (b == kNone)
      return false;
    for (Index at = cause; at != branches[b].root; at = image.parent(at))
      if (image.kind(image.parent(at)) == NodeKind::kParallel)
        return false;
    return true;
  }

  /// What the branch ran has ended (`from`): its pending late failure fails
  /// the cause in its place.
  void TakeLateFailure(const Index b, const Index from) {
    const Index cause = branches[b].late_cause;
    const std::uint64_t attempt = branches[b].late_attempt;
    branches[b].late_cause = kNone;
    branches[b].late_attempt = 0U;
    FailInPlace(b, cause, attempt, from);
  }

  /// The causing attempt a `stopped_by_earlier_failure` names (0: none).
  [[nodiscard]] static std::uint64_t CausingAttempt(const NodeFailure &failure) {
    const auto *details = failure.error().details_as_execution_abort();
    const link::NodeAddress *by = details != nullptr ? details->caused_by() : nullptr;
    return by != nullptr ? by->node_attempt_id() : 0U;
  }

  /// D33: the causing node `cause` (already finished, as sent or with its
  /// own result) fails in its place; `from` is what the branch ran until now
  /// (ended: its running composites become idle, as an ended branch's).
  /// Each composite between the cause and the branch's root goes back to the
  /// child on the path to it (their memory, E2), and each Repeat or Retry to
  /// the counters it had when the cause ran (model §2.5: only effects sent
  /// and the robot's position differ), so its failure meets the parents it
  /// would have met as a blocking node. Inside a Parallel that has joined
  /// since, the failure is that Parallel's branch failing: the Parallel
  /// applies its own policy (any child's failure fails it, R9) and the
  /// failure goes on from the outermost such Parallel (OD-621 (2)). A
  /// failure hold the owner put on the cause (its recovery policy) parks the
  /// branch as any failure does.
  void FailInPlace(const Index b, const Index cause, const std::uint64_t attempt, const Index from) {
    const Index root = branches[b].root;
    for (Index node = from; node != kNone; node = node == root ? kNone : image.parent(node))
      if (image.kind(node) != NodeKind::kLeaf && state[node].status == CompositeStatus::kRunning)
        SetStatus(node, CompositeStatus::kIdle);
    if (attempt != 0U && loop_marked_attempt[cause] == attempt)
      for (std::uint32_t m = loop_marks_at[cause]; m < loop_marks_at[cause + 1U]; ++m) {
        state[loop_marks[m].node].count = loop_marks[m].count;
        state[loop_marks[m].node].completed = loop_marks[m].completed;
      }
    Index failed = cause;
    for (Index at = cause; at != root; at = image.parent(at))
      if (image.kind(image.parent(at)) == NodeKind::kParallel)
        failed = image.parent(at);
    for (Index at = failed; at != root;) {
      const Index parent = image.parent(at);
      const auto children = image.children(parent);
      state[parent].child =
          static_cast<std::size_t>(std::find(children.begin(), children.end(), at) - children.begin());
      SetStatus(parent, CompositeStatus::kRunning);
      at = parent;
    }
    if (failed == cause && HoldsResult(cause)) {
      Park(b, At::kPropagate, cause, false);
      return;
    }
    Propagate(b, failed, false);
  }

  /// Carries a finished node's result up its branch until the next node to
  /// enter is known (queued for the branch's next step), a loop yields, or
  /// the branch finishes.
  void Propagate(const Index b, Index node, bool ok) {
    for (;;) {
      if (image.kind(node) != NodeKind::kLeaf)
        SetStatus(node, ok ? CompositeStatus::kSucceeded : CompositeStatus::kFailed);
      if (node == branches[b].root) {
        BranchFinished(b, ok);
        return;
      }
      const Index parent = image.parent(node);
      NodeState &above = state[parent];
      const auto children = image.children(parent);
      switch (image.kind(parent)) {
        case NodeKind::kSequence:
          if (ok && above.child + 1U < children.size()) {
            ++above.child;
            Continue(b, children[above.child]);
            return;
          }
          break;
        case NodeKind::kFallback:
          if (!ok && above.child + 1U < children.size()) {
            ++above.child;
            Continue(b, children[above.child]);
            return;
          }
          break;
        case NodeKind::kInverter:
          ok = !ok;
          break;
        case NodeKind::kRepeat:
          // Success repeats; failure propagates at once. -1 keeps no count.
          if (ok && !(above.count != kIndefinitely &&
                      ++above.completed >= above.count)) {
            NextIteration(b, parent);
            return;
          }
          break;
        case NodeKind::kRetry:
          // Failure retries; success propagates at once.
          if (!ok && !(above.count != kIndefinitely &&
                       ++above.completed >= above.count)) {
            NextIteration(b, parent);
            return;
          }
          break;
        case NodeKind::kParallel:
        case NodeKind::kLeaf:
          // A Parallel's children are branch roots; a leaf has no children.
          break;
      }
      node = parent;
    }
  }

  /// D6, E7: an iteration that waited for something continues at once; one
  /// that waited for nothing yields and continues when the minimum
  /// background cycle has passed since it started.
  void NextIteration(const Index b, const Index loop) {
    const Index child = image.children(loop).front();
    if (state[loop].iteration_waited) {
      StartIteration(loop);
      Continue(b, child);
      return;
    }
    const Nanoseconds due =
        CheckedAdd(state[loop].iteration_started, setup.minimum_background_cycle)
            .value_or(std::numeric_limits<Nanoseconds>::max());
    branches[b].at = At::kPacing;
    branches[b].node = loop;
    AddDeadline(b, due);
    MarkLoopsWaited(loop);
  }

  void BranchFinished(const Index b, const bool ok) {
    const Index parallel = branches[b].parallel;
    const bool ended = branches[b].ending;
    RemoveDeadline(b);
    Unqueue(b);
    // An ended branch's composites have no result: idle (py_trees
    // `stop(INVALID)`). Those it had not entered keep theirs.
    if (ended)
      for (Index node = branches[b].node; node != kNone;
           node = node == branches[b].root ? kNone : image.parent(node))
        if (state[node].status == CompositeStatus::kRunning)
          SetStatus(node, CompositeStatus::kIdle);
    branches[b].at = At::kDone;
    if (parallel == kNone) {
      end = ended ? TreeEnd::kEnded : ok ? TreeEnd::kSucceeded : TreeEnd::kFailed;
      // Program time stands still once the run's tree ended (RB-03).
      clock.Freeze();
      if (setup.observer != nullptr)
        setup.observer->OnTreeFinished(*end);
      return;
    }
    if (setup.observer != nullptr)
      setup.observer->OnParallelBranch(branches[b].root, false);
    free_branches.push_back(b);  // Within the image's branch capacity.
    ParallelChildFinished(parallel, ok, ended);
  }

  void ParallelChildFinished(const Index parallel, const bool ok,
                             const bool ended) {
    NodeState &here = state[parallel];
    --here.active;
    if (here.ending_children)
      return;  // The loop that ends them checks completion afterwards.
    const bool owner_ending = branches[here.owner_branch].ending;
    if (!here.decided.has_value() && !ended && !owner_ending) {
      // Any child's failure fails it (R9); `all` succeeds when every child
      // did, `one` when one did.
      if (!ok) {
        here.decided = false;
      } else {
        ++here.succeeded;
        if (here.policy_one || here.succeeded == image.children(parallel).size())
          here.decided = true;
      }
      if (here.decided.has_value())
        EndChildren(parallel);
    }
    CompleteIfDone(parallel);
  }

  /// Ends the Parallel's children that still run (D4 b: it returns once
  /// each is ended).
  void EndChildren(const Index parallel) {
    NodeState &here = state[parallel];
    here.ending_children = true;
    const std::size_t offset = image.child_offset(parallel);
    const std::size_t count = image.children(parallel).size();
    for (std::size_t i = 0U; i < count; ++i) {
      const Index child = parallel_branches[offset + i];
      const Branch &branch = branches[child];
      if (branch.at != At::kDone && branch.parallel == parallel &&
          branch.root != kNone && image.parent(branch.root) == parallel)
        EndBranch(child);
    }
    here.ending_children = false;
  }

  void CompleteIfDone(const Index parallel) {
    NodeState &here = state[parallel];
    if (here.active != 0U)
      return;
    const Index owner = here.owner_branch;
    if (branches[owner].ending) {
      BranchFinished(owner, false);
      return;
    }
    if (branches[owner].late_cause != kNone) {
      TakeLateFailure(owner, parallel);  // OD-621 (1): its children ended for it
      return;
    }
    if (!here.decided.has_value())
      return;
    Propagate(owner, parallel, *here.decided);
  }

  /// Ends what runs in the branch (E4 for its leaf; nested Parallels end
  /// their children first). The branch finishes when that is ended.

  /// Ends what runs in the branch (E4 for its leaf; nested Parallels end
  /// their children first). The branch finishes when that is ended.
  void EndBranch(const Index b) {
    if (branches[b].at == At::kDone || branches[b].ending)
      return;
    branches[b].ending = true;
    switch (branches[b].at) {
      case At::kEnter:
      case At::kPropagate:
      case At::kParked:
      case At::kPacing:
        // Nothing runs: a node not entered is not started (E4). A leaf whose
        // result is held (a failure hold) is ended with its branch: the
        // observer drops its hold (OD-442).
        if (branches[b].at != At::kPacing &&
            image.kind(branches[b].node) == NodeKind::kLeaf &&
            HoldsResult(branches[b].node) && setup.observer != nullptr)
          setup.observer->OnHeldResultEnded(image.spec(branches[b].node));
        BranchFinished(b, false);
        return;
      case At::kWaiting:
      case At::kResume: {
        const Index leaf = branches[b].node;
        NodeState &node = state[leaf];
        node.ending = true;
        Context context(*this, leaf);
        BeginStep(leaf);
        const EndResult result = node.action->End(context);
        if (result.ended()) {
          FinishLeaf(b, leaf, LeafEnd::kEnded, nullptr);
          EndStep();
          return;
        }
        SetWait(b, leaf, *result.wait());
        EndStep();
        Waiting(b, leaf);
        return;
      }
      case At::kSuspended: {
        const Index parallel = branches[b].node;
        EndChildren(parallel);
        CompleteIfDone(parallel);
        return;
      }
      case At::kEnded:  // already ending (OD-439)
      case At::kDone:
        return;
    }
  }

  // ---------------------------------------------------------------------
  // OD-423 and OD-439: a Halt pauses the waits and freezes the tree, not the
  // bookkeeping of what it ended.
  // ---------------------------------------------------------------------

  [[nodiscard]] bool PausedWait(const Index leaf) const {
    const NodeState &node = state[leaf];
    return node.action != nullptr && !node.ending && node.branch != kNone &&
           node.action->PausesWithHalt();
  }

  /// During a Halt, the leaves their parent ended (D4) act on what they
  /// judged at once: a confirmed cancel's result is recorded and its
  /// operation closed. Every other branch stays queued, in order, for
  /// Execute.
  void StepEndedLeaves() {
    const std::uint64_t round_end = next_token;
    while (!ready.empty()) {
      const Index b = ready.front();
      if (branches[b].queue_token >= round_end)
        break;
      if (!branches[b].ending || branches[b].at != At::kResume) {
        Requeue(b);  // still queued, for Execute
        continue;
      }
      Unqueue(b);
      Step(b);
    }
  }
  void FinishEndedBranches() {
    for (Index b = 0U; b < branch_count; ++b)
      if (branches[b].at == At::kEnded)
        BranchFinished(b, false);
  }


  /// Each paused wait is evaluated again on the current value; its new step
  /// replaces its wait (the old watch's later frames route nowhere).
  void ResumeWaitsAfterHalt() {
    scratch.clear();
    for (Index b = 0U; b < branch_count; ++b) {
      const Index leaf = branches[b].node;
      if ((branches[b].at == At::kWaiting || branches[b].at == At::kResume) && leaf != kNone &&
          image.kind(leaf) == NodeKind::kLeaf && state[leaf].branch == b && PausedWait(leaf))
        scratch.push_back(leaf);
    }
    std::sort(scratch.begin(), scratch.end());
    for (std::size_t i = 0U; i < scratch.size(); ++i) {
      const Index leaf = scratch[i];
      if (!PausedWait(leaf))
        continue;
      const Index b = state[leaf].branch;
      LeafWaits(leaf);  // a Halt held it
      Context context(*this, leaf);
      BeginStep(leaf);
      const LeafStep step = state[leaf].action->ResumeAfterHalt(context);
      if (step.running()) {
        SetWait(b, leaf, *step.wait());
        if (branches[b].at != At::kResume)
          Waiting(b, leaf);
      } else {
        Unqueue(b);
        FinishLeaf(b, leaf, EndOf(step),
                   step.failure().has_value() ? &*step.failure() : nullptr);
      }
      EndStep();
    }
  }

  // ---------------------------------------------------------------------
  // Advance: rounds until quiescent (N6, B1).
  // ---------------------------------------------------------------------

  /// One round: the deadlines that passed, then one node step for each
  /// branch that was ready when the round began; those that become ready
  /// during it are served in the next round. A failure pause made during the
  /// round (S2.4, R4) makes the tree dormant from that step on: the branches
  /// that act on what they judged still act, so that every failure the round
  /// produced is held as the runner held them (R4: the tree is dormant,
  /// nothing new is entered); the others wait, queued.
  void Round() {
    DeliverDueDeadlines();
    StepQueued();
  }

  /// One pass over the branches queued before it. While the tree is not
  /// scheduled only the branches whose leaf holds a judged result step (a
  /// failure is held at once, OD-499 (61)); every other branch stays queued,
  /// in order, for the next scheduled round.
  void StepQueued() {
    const std::uint64_t round_end = next_token;
    while (!ready.empty() && !end.has_value()) {
      const Index b = ready.front();
      if (branches[b].queue_token >= round_end)
        break;
      if (!scheduled && branches[b].at != At::kResume) {
        Requeue(b);  // still queued, for the next scheduled round
        continue;
      }
      Unqueue(b);
      Step(b);
    }
    if (end.has_value())
      ready.Clear();
  }

  void Advance() {
    pending_wake = true;
    while (pending_wake || (scheduled && !end.has_value() && !ready.empty())) {
      pending_wake = false;
      ++ticks;
      if (setup.observer != nullptr)
        setup.observer->OnTickStart();
      if (end.has_value()) {
        ready.Clear();
        return;
      }
      if (!scheduled) {
        if (halted) {
          StepEndedLeaves();
          return;  // Everything else waits, judged and queued, until Execute.
        }
        // OD-499 (61), E1, E11: while the tree is stopped (a failure hold),
        // the branches already holding a judged result still step, as they
        // would in the round that stopped it: every failure that arrived is
        // held at once, whatever frame it came in (its pause Stop at the
        // tick's end). Everything else waits, queued, until it is scheduled.
        StepQueued();
        if (setup.observer != nullptr)
          setup.observer->OnTickEnd();
        return;
      }
      if (resume_after_halt) {
        resume_after_halt = false;
        FinishEndedBranches();
        ResumeWaitsAfterHalt();
      }
      Round();
      if (setup.observer != nullptr)
        setup.observer->OnTickEnd();
    }
  }

  [[nodiscard]] bool Quiescent() const {
    if (end.has_value() || !scheduled)
      return true;
    return ready.empty();
  }

  RunSetup setup;
  RunServices &services;
  ProgramClock clock;
  RunImage image;
  /// Sized at Build and never resized: each leaf's FactWatch has a stable
  /// address while linked.
  std::vector<NodeState> state;
  /// D33: a loop ancestor's counters as they were when a leaf last finished.
  struct LoopMark {
    Index node{kNone};
    std::int64_t count{0};
    std::int64_t completed{0};
  };
  /// Each leaf's marks: [loop_marks_at[leaf], loop_marks_at[leaf + 1]).
  std::vector<std::uint32_t> loop_marks_at;
  std::vector<LoopMark> loop_marks;
  /// The attempt each leaf's marks were taken at (0: none yet).
  std::vector<std::uint64_t> loop_marked_attempt;
  std::vector<Branch> branches;
  Index branch_count{0U};
  std::vector<Index> free_branches;
  /// Each Parallel's branches, at its child offset (run_image.hpp).
  std::vector<Index> parallel_branches;
  FifoLine ready;
  std::uint64_t next_token{1U};
  DeadlineHeap deadlines;
  DenseMap<RequestRef, Index, RequestRefHash> request_waiters;
  DenseMap<std::uint64_t, Index, IdHash> command_waiters;
  DenseMap<std::uint64_t, Index, IdHash> value_waiters;
  /// The run's `run_scope` (F3): its subject, its current value and the
  /// leaves waiting for it, in index order.
  FactKey run_scope_key;
  KeptFact run_scope;
  FactWatch *run_scope_waits{nullptr};
  /// The observer's watches (WatchFact, made at run start; an unwatched one
  /// stays, unlinked, so the others keep their addresses).
  std::deque<std::pair<FactKey, FactWatch>> observer_watches;
  /// The leaf whose action is being called (BeginStep), and the one
  /// engine-local event made for it during that call before its wait named
  /// it (a met value watch, a command to its attempt).
  Index stepping{kNone};
  std::optional<RunEvent> early_local;
  /// M5: nodes whose view may have changed (each once).
  std::vector<Index> changed;
  /// Leaves (preallocated).
  std::vector<Index> scratch;
  std::uint64_t attempts{0U};
  std::uint64_t ticks{0U};
  std::uint64_t reached_count{0U};
  bool scheduled{true};
  bool halted{false};
  bool resume_after_halt{false};
  /// Woken since its last round started (a command for the observer, a
  /// hold change, ...): one more round.
  bool pending_wake{false};
  std::optional<TreeEnd> end;
  Index main_branch{kNone};
};

// ---------------------------------------------------------------------------
// Run.
// ---------------------------------------------------------------------------

std::variant<std::unique_ptr<Run>, TypedError> Run::Open(
    RunSetup setup, const MonotonicClock &clock, RunServices &services) {
  auto impl = std::make_unique<Impl>(std::move(setup), clock, services);
  if (auto refused = impl->Build())
    return std::move(*refused);
  impl->main_branch = impl->NewBranch(0U, kNone);
  impl->Queue(impl->main_branch);
  return std::unique_ptr<Run>(new Run(std::move(impl)));
}

Run::Run(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Run::~Run() {
  // The node actions end first, while the run is whole: an action's end may
  // tell the observer (an open question closes), which reads the run's
  // statuses (RunOwner::NodeStatuses).
  for (auto &node : impl_->state)
    node.action.reset();
  // Out of every subject's watch list (N4).
  for (Index node = 0U; node < impl_->state.size(); ++node)
    impl_->UnlinkLeafFact(node);
  for (auto &[key, watch] : impl_->observer_watches)
    impl_->services.UnlinkFact(watch);
}

RunId Run::id() const noexcept { return impl_->setup.program_run_id; }

void Run::SetTreeScheduled(const bool scheduled) {
  if (impl_->scheduled == scheduled)
    return;
  impl_->scheduled = scheduled;
  if (!impl_->end.has_value())
    impl_->clock.SetRunning(scheduled);
  if (scheduled)
    impl_->Wake();
}

bool Run::tree_scheduled() const noexcept { return impl_->scheduled; }

void Run::SetHalted(const bool halted) {
  if (impl_->halted == halted)
    return;
  impl_->halted = halted;
  if (!halted)
    impl_->resume_after_halt = true;
  SetTreeScheduled(!halted);
}

bool Run::halted() const noexcept { return impl_->halted; }

void Run::EndTree() {
  if (impl_->end.has_value())
    return;
  impl_->EndBranch(impl_->main_branch);
  impl_->Wake();
}

std::optional<bool> Run::FailureReenters(const NodeIndex node) const {
  if (node == kNone || node >= impl_->image.size() || impl_->image.kind(node) != NodeKind::kRetry)
    return std::nullopt;
  const auto &here = impl_->state[node];
  if (here.status != CompositeStatus::kRunning)
    return std::nullopt;
  // As Propagate counts it: the failure is a try; another follows if any is left.
  return here.count == kIndefinitely || here.completed + 1 < here.count;
}

bool Run::CauseFailsItself(const std::string_view cause) const {
  const Index node = impl_->image.Find(cause);
  return node != kNone && impl_->OwnBranchRuns(node);
}

void Run::FailLate(const std::string_view cause, const std::uint64_t attempt) {
  const Index node = impl_->image.Find(cause);
  if (node == kNone)
    return;
  impl_->FailLate(node, attempt);
  impl_->Wake();
}

void Run::HoldsChanged() {
  bool any = false;
  for (Index b = 0U; b < impl_->branch_count; ++b) {
    auto &branch = impl_->branches[b];
    if (branch.at != Impl::At::kParked)
      continue;
    branch.at = branch.parked_at;
    impl_->Queue(b);
    any = true;
  }
  if (any)
    impl_->Wake();
}

bool Run::SetParkedOutcome(const std::string_view node_instance_id,
                           const ParkedOutcome outcome) {
  for (Index b = 0U; b < impl_->branch_count; ++b) {
    auto &branch = impl_->branches[b];
    // Parked, or unparked by a HoldsChanged and not stepped yet.
    const bool parked = branch.at == Impl::At::kParked;
    if ((!parked && branch.at != Impl::At::kPropagate && branch.at != Impl::At::kEnter) ||
        branch.node == kNone || impl_->image.kind(branch.node) != NodeKind::kLeaf ||
        impl_->image.spec(branch.node).node_instance_id != node_instance_id)
      continue;
    Impl::At &at = parked ? branch.parked_at : branch.at;
    switch (outcome) {
      case ParkedOutcome::kAsRecorded:
        break;
      case ParkedOutcome::kEnterAgain:
        at = Impl::At::kEnter;
        break;
      case ParkedOutcome::kSucceeded:
        at = Impl::At::kPropagate;
        branch.result = true;
        break;
      case ParkedOutcome::kFailed:
        at = Impl::At::kPropagate;
        branch.result = false;
        break;
    }
    return true;
  }
  return false;
}

void Run::RequestStep() {
  impl_->services.WakeRun(id());
}

void Run::ReleaseRequest(const RequestRef request) {
  impl_->services.ReleaseRequest(id(), request);
}

void Run::WatchFact(const FactKey &key) {
  for (auto &[watched, watch] : impl_->observer_watches)
    if (watched == key) {
      if (watch.slot == kNoSlot)
        impl_->services.LinkFact(watch, key, true);
      return;
    }
  auto &[watched, watch] = impl_->observer_watches.emplace_back(key, FactWatch{});
  watch.run = id();
  impl_->services.LinkFact(watch, watched, true);
}

void Run::UnwatchFact(const FactKey &key) {
  for (auto &[watched, watch] : impl_->observer_watches)
    if (watched == key)
      impl_->services.UnlinkFact(watch);
}

const ProgramClock &Run::program_clock() const noexcept { return impl_->clock; }
std::uint64_t Run::ticks() const noexcept { return impl_->ticks; }
std::optional<TreeEnd> Run::tree_end() const noexcept { return impl_->end; }

const RunImage &Run::image() const noexcept { return impl_->image; }

NodeView Run::View(const NodeIndex node) const noexcept {
  const auto &here = impl_->state[node];
  NodeView view;
  view.status = here.status;
  // A node never reached is not reached once the root was (the root has no
  // enclosing composite).
  view.not_reached = here.reached == 0U ? node != 0U && impl_->state[0].reached != 0U : here.stale;
  return view;
}

std::span<const NodeIndex> Run::ChangedNodes() const noexcept { return impl_->changed; }

void Run::ClearChangedNodes() noexcept {
  for (const Index node : impl_->changed)
    impl_->state[node].marked = false;
  impl_->changed.clear();
}


const KeptFact *Run::LatestFact(const FactKey &key) const {
  return impl_->services.LatestGlobalFact(key);
}

const KeptFact *Run::LatestRunFact(const FactKey &key) const {
  return impl_->LatestRunFact(key);
}

void Run::Arrive(RunEvent event) {
  // The host sends A's commit result before any B progress. Attach the
  // already-sent B before returning to the link, without stepping any
  // unrelated queued branch while a hold is in force.
  const auto *frame = std::get_if<LinkFrame>(&event);
  const auto request = frame != nullptr && frame->is_result() ? frame->request_id() : std::nullopt;
  const auto leaf = request ? impl_->RequestWaiter(RequestRef{frame->link(), *request}) : kNoNode;
  impl_->Arrive(std::move(event));
  if (leaf == kNoNode || impl_->setup.observer == nullptr) return;
  auto &node = impl_->state[leaf];
  if (!node.judged || node.branch == kNoNode ||
      !impl_->setup.observer->CommittedSuccessor(node.attempt))
    return;
  const auto branch_index = node.branch;
  auto &branch = impl_->branches[branch_index];
  impl_->Unqueue(branch_index);
  impl_->ActLeaf(branch_index);
  if (branch.at != Impl::At::kEnter) return;
  // The committed gap's nodes and B, in tree order, before anything else
  // (each gap node passes at once with what the commit gave it). A Stop or
  // Halt that raced with the commit ends the branch after them: their
  // bookkeeping is part of taking A's result.
  const bool ending = branch.ending;
  branch.ending = false;
  while (branch.at == Impl::At::kEnter && impl_->CommittedAhead(branch.node)) {
    impl_->Unqueue(branch_index);
    impl_->Enter(branch_index, branch.node);
  }
  // D33: A's trigger or a gap node failed. B, sent and
  // now running, is ended as a parent ends a node, then
  // the node fails in its place. A branch already ending is ended by its
  // parent: that end wins.
  const Index cause = std::exchange(branch.gap_cause, kNone);
  const std::uint64_t cause_attempt = std::exchange(branch.gap_cause_attempt, 0U);
  // OD-638: a gap result that disagrees with B's route ends the run once B
  // is entered (here, outside any round: also while halted); the observer
  // ends it through its one ending path, failed with the fault.
  const bool disagreed = std::exchange(branch.gap_disagreed, false);
  if (cause != kNone && !ending && !disagreed)
    impl_->FailLate(cause, cause_attempt);
  if (ending) impl_->EndBranch(branch_index);
  if (disagreed) impl_->setup.observer->CommittedGapDisagreementPassed();
}

NodeAttempt Run::ReserveAttempt(const std::string_view node) {
  const auto index = impl_->image.Find(node);
  return NodeAttempt{id(), std::string(node), ++impl_->attempts, index};
}

std::variant<RequestRef, NodeFailure> Run::SendReserved(
    const NodeAttempt &attempt, const OutgoingRequest &request) {
  return impl_->services.Send(id(), attempt, request);
}

std::variant<RequestRef, NodeFailure> Run::ReserveRequest(const bool facts_follow_result) {
  return impl_->services.Reserve(id(), facts_follow_result);
}

std::optional<LinkBreach> Run::Admit(const LinkFrame &frame) {
  return impl_->setup.observer != nullptr ? impl_->setup.observer->Admit(frame) : std::nullopt;
}

void Run::RequestLost(const RequestRef request, const LinkLost &lost) {
  if (impl_->end.has_value())
    return;
  if (const Index leaf = impl_->RequestWaiter(request); leaf != kNone)
    impl_->JudgeAt(leaf, RunEvent(lost));
}

void Run::Observe(const RunEvent &event) {
  if (impl_->setup.observer != nullptr)
    impl_->setup.observer->OnEvent(event);
}

void Run::JudgeWatched(const NodeIndex leaf, const RunEvent &event) {
  if (!impl_->end.has_value())
    impl_->JudgeAt(leaf, event);
}

void Run::DeliverLocal(RunEvent event) { impl_->DeliverLocal(std::move(event)); }

void Run::Advance() { impl_->Advance(); }
bool Run::Quiescent() const noexcept { return impl_->Quiescent(); }

std::optional<Nanoseconds> Run::EarliestDeadline() const {
  if (!impl_->scheduled || impl_->end.has_value() || impl_->deadlines.empty())
    return std::nullopt;
  return impl_->deadlines.top_at();
}

}  // namespace manyforge::program_engine
