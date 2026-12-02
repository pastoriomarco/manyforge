// One run's tree and its turns; see run.hpp and tree.hpp.
//
// Structure. The captured nodes are flattened once into `nodes` (pre-order;
// a parent before its children) with one runtime record each in `state`.
// A branch is the tree's root or one child of an entered Parallel: a cursor
// that is about to enter a node, resume a leaf, carry a finished node's
// result up, wait (a leaf's wait or a loop's pacing), wait for its nested
// Parallel, or is parked by a hold. Branches are states of the tree, not
// threads (model §2.2). The run's ready queue holds the branches with work,
// in the order they became ready; each gets one node step per tick (D37).
//
// Recursion depth is bounded by the tree's depth; work per step is bounded
// by the node's own work plus a walk up its ancestors.

#include "manyforge_program_engine/run.hpp"

#include <algorithm>

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

std::string_view CompositeParameter(const NodeKind kind) noexcept {
  switch (kind) {
    case NodeKind::kParallel:
      return "success_policy";
    case NodeKind::kRepeat:
      return "num_cycles";
    case NodeKind::kRetry:
      return "num_attempts";
    default:
      return {};
  }
}

namespace {

namespace codes = core::error_codes;

using Index = std::uint32_t;
constexpr Index kNone = std::numeric_limits<Index>::max();

[[nodiscard]] bool IsLoop(const NodeKind kind) noexcept {
  return kind == NodeKind::kRepeat || kind == NodeKind::kRetry;
}

/// A loop count: -1 or 1 to 1,000,000 (control_flow.py `_validated_count`).
/// The cause of an invalid one, as the runner words it.
[[nodiscard]] std::variant<std::int64_t, std::string> LoopCount(
    const CanonicalValue &value, const std::string_view parameter) {
  const std::string name(parameter);
  if (!value.is_number())
    return name + " must be an integer";
  const double number = value.as_number();
  if (std::floor(number) != number || std::fabs(number) > 1e15)
    return name + " must be an integer";
  const auto count = static_cast<std::int64_t>(number);
  if (count != kIndefinitely && (count < 1 || count > kMaximumLoopCount))
    return name + " must be -1 or in [1, " + std::to_string(kMaximumLoopCount) +
           "]";
  return count;
}

/// The success policy: true for `one`, false for `all`.
[[nodiscard]] std::optional<bool> SuccessPolicyOne(const CanonicalValue &value) {
  if (!value.is_string())
    return std::nullopt;
  if (value.as_string() == "one")
    return true;
  if (value.as_string() == "all")
    return false;
  return std::nullopt;
}

constexpr std::string_view kPolicyCause =
    "parallel success_policy must be 'all' or 'one'";

/// `node_input_unavailable` for a resolved value the composite cannot use
/// (control_flow.py `_resolve_attempt`; orchestration_values.py
/// `input_failure_details`, `describe_input_failure`).
[[nodiscard]] NodeFailure InvalidInput(const std::string_view parameter,
                                       const std::string &source_kind,
                                       const std::optional<std::string> &reference,
                                       const std::string &cause) {
  std::string source = source_kind;
  if (reference.has_value())
    source += " '" + *reference + "'";
  NodeFailure failure;
  failure.code = std::string(codes::kNodeInputUnavailable);
  failure.message =
      "invalid input " + std::string(parameter) + " from " + source + ": " + cause;
  failure.details = {
      {"input_problem", CanonicalValue("invalid")},
      {"path", CanonicalValue(std::string(parameter))},
      {"source_kind", CanonicalValue(source_kind)},
      {"source_reference",
       reference.has_value() ? CanonicalValue(*reference) : CanonicalValue()},
  };
  return failure;
}

[[nodiscard]] TypedError CaptureRefused(const NodeSpec *node,
                                        const std::string_view problem,
                                        std::string message) {
  TypedError error;
  error.code = std::string(codes::kProgramCaptureResolutionFailed);
  error.message = std::move(message);
  error.details = {
      {"node_instance_id", node != nullptr && !node->node_instance_id.empty()
                               ? CanonicalValue(node->node_instance_id)
                               : CanonicalValue()},
      {"problem", CanonicalValue(std::string(problem))},
  };
  return error;
}

}  // namespace

struct Run::Impl {
  enum class At : std::uint8_t {
    kEnter,      // about to enter `node`
    kResume,     // the leaf `node` has events to take
    kPropagate,  // `node` finished with `result`; carry it up (after a hold)
    kWaiting,    // the leaf `node` waits
    kPacing,     // the loop `node` waits for its background cycle (D6)
    kSuspended,  // waits for its Parallel `node`
    kParked,     // held before `parked_at` (S2.4's hold gate)
    kEnded,      // its ended leaf finished during a Halt; it finishes at Execute (OD-439)
    kDone,
  };

  struct DeadlineKey {
    Nanoseconds at{};
    std::uint64_t token{};
    Index branch{kNone};
    friend auto operator<=>(const DeadlineKey &, const DeadlineKey &) = default;
  };

  struct TreeNode {
    const NodeSpec *spec{nullptr};
    Index parent{kNone};
    std::vector<Index> children;
  };

  struct NodeState {
    // A composite's own status (run.hpp CompositeStatus).
    CompositeStatus status{CompositeStatus::kIdle};
    // When the tree last reached the node (`entries` then; 0 never), OD-458.
    std::uint64_t reached{0U};
    // Sequence and Fallback: the child they are at (memory, E2).
    std::size_t child{0U};
    // Repeat and Retry.
    std::int64_t count{0};
    std::int64_t completed{0};
    bool iteration_waited{false};
    Nanoseconds iteration_started{0};
    // Parallel.
    bool policy_one{false};
    std::size_t active{0U};
    std::size_t succeeded{0U};
    std::optional<bool> decided;
    Index owner_branch{kNone};
    std::vector<Index> branches;
    bool ending_children{false};
    // Leaf.
    std::unique_ptr<LeafAction> action;
    NodeAttempt attempt;
    std::optional<Wait> wait;
    std::deque<RunEvent> pending;
    bool ending{false};
    Index branch{kNone};
  };

  struct Branch {
    Index root{kNone};
    Index parallel{kNone};
    At at{At::kDone};
    Index node{kNone};
    bool result{false};
    At parked_at{At::kEnter};
    bool queued{false};
    std::uint64_t queue_token{0U};
    bool ending{false};
    std::optional<DeadlineKey> deadline;
  };

  class Context final : public LeafContext {
   public:
    Context(Impl &run, const Index leaf) : run_(run), leaf_(leaf) {}
    const NodeAttempt &attempt() const override {
      return run_.state[leaf_].attempt;
    }
    const NodeSpec &spec() const override { return *run_.nodes[leaf_].spec; }
    Nanoseconds ProgramNow() const override { return run_.clock.Now(); }
    std::variant<RequestRef, NodeFailure> Send(
        const LinkId link, OutgoingRequest request) override {
      std::string command = request.command;
      CanonicalValue::Object element = request.element;
      auto sent = run_.services.Send(run_.setup.program_run_id, attempt(),
                                     link, std::move(request));
      if (const auto *ref = std::get_if<RequestRef>(&sent);
          ref != nullptr && run_.setup.observer != nullptr)
        run_.setup.observer->OnRequestSent(attempt(), *ref, command, element);
      return sent;
    }
    const CanonicalValue::Object *LatestFact(const FactKey &key) const override {
      const auto found = run_.run_facts.find(key);
      if (found != run_.run_facts.end())
        return &found->second;
      return run_.services.LatestGlobalFact(key);
    }
    void ReleaseRequest(const RequestRef request) override {
      run_.services.ReleaseRequest(run_.setup.program_run_id, request);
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
  // Building.
  // ---------------------------------------------------------------------

  std::optional<TypedError> Build() {
    if (setup.leaves == nullptr)
      return CaptureRefused(nullptr, "leaf_factory_missing",
                            "the run has no leaf actions");
    if (setup.minimum_background_cycle < kMinimumBackgroundCycleLow ||
        setup.minimum_background_cycle > kMinimumBackgroundCycleHigh)
      return CaptureRefused(nullptr, "minimum_background_cycle_invalid",
                            "the minimum background cycle must be 1 ms to 1 s");
    std::set<std::string> ids;
    if (auto refused = Add(setup.root, kNone, ids))
      return refused;
    state.resize(nodes.size());
    reached_above.resize(nodes.size());
    return std::nullopt;
  }

  std::optional<TypedError> Add(const NodeSpec &spec, const Index parent,
                                std::set<std::string> &ids) {
    if (spec.node_instance_id.empty())
      return CaptureRefused(&spec, "node_instance_id_missing",
                            "a captured node has no node_instance_id");
    if (!ids.insert(spec.node_instance_id).second)
      return CaptureRefused(&spec, "node_instance_id_duplicate",
                            "two captured nodes share one node_instance_id");
    const std::size_t children = spec.children.size();
    switch (spec.kind) {
      case NodeKind::kLeaf:
        if (children != 0U)
          return CaptureRefused(&spec, "children_count",
                                "a leaf node has children");
        break;
      case NodeKind::kInverter:
      case NodeKind::kRepeat:
      case NodeKind::kRetry:
        if (children != 1U)
          return CaptureRefused(&spec, "children_count",
                                "a decorator needs exactly one child");
        break;
      case NodeKind::kSequence:
      case NodeKind::kFallback:
      case NodeKind::kParallel:
        if (children == 0U)
          return CaptureRefused(&spec, "children_count",
                                "a composite needs at least one child");
        break;
    }
    const std::string_view parameter = CompositeParameter(spec.kind);
    if (parameter.empty()) {
      if (spec.fixed_parameter.has_value())
        return CaptureRefused(&spec, "parameter_not_accepted",
                              "this node kind takes no composite parameter");
    } else if (spec.fixed_parameter.has_value()) {
      // A fixed value is checked once, here (control_flow.py constructors).
      if (spec.kind == NodeKind::kParallel) {
        if (!SuccessPolicyOne(*spec.fixed_parameter).has_value())
          return CaptureRefused(&spec, "parameter_invalid",
                                std::string(kPolicyCause));
      } else {
        const auto count = LoopCount(*spec.fixed_parameter, parameter);
        if (const auto *cause = std::get_if<std::string>(&count))
          return CaptureRefused(&spec, "parameter_invalid", *cause);
      }
    } else if (setup.parameters == nullptr) {
      // Fixed or resolved per attempt, never defaulted.
      return CaptureRefused(
          &spec, "parameter_resolver_missing",
          std::string(parameter) + " is either fixed or resolved per attempt");
    }
    const auto index = static_cast<Index>(nodes.size());
    nodes.push_back(TreeNode{&spec, parent, {}});
    for (const auto &child : spec.children) {
      const auto child_index = static_cast<Index>(nodes.size());
      if (auto refused = Add(child, index, ids))
        return refused;
      nodes[index].children.push_back(child_index);
    }
    return std::nullopt;
  }

  // ---------------------------------------------------------------------
  // The ready queue, deadlines and waits.
  // ---------------------------------------------------------------------

  Index NewBranch(const Index root, const Index parallel) {
    Index id = kNone;
    if (!free_branches.empty()) {
      id = free_branches.back();
      free_branches.pop_back();
    } else {
      id = static_cast<Index>(branches.size());
      branches.emplace_back();
    }
    branches[id] = Branch{};
    branches[id].root = root;
    branches[id].parallel = parallel;
    branches[id].at = At::kEnter;
    branches[id].node = root;
    return id;
  }

  void Queue(const Index b) {
    Branch &branch = branches[b];
    if (branch.queued)
      return;
    branch.queued = true;
    branch.queue_token = next_token++;
    ++queued_count;
    ready.emplace_back(b, branch.queue_token);
  }

  void Unqueue(const Index b) {
    Branch &branch = branches[b];
    if (!branch.queued)
      return;
    branch.queued = false;
    --queued_count;
  }

  /// Continues the branch at `node`, in its next step.
  void Continue(const Index b, const Index node) {
    branches[b].at = At::kEnter;
    branches[b].node = node;
    Queue(b);
  }

  void AddDeadline(const Index b, const Nanoseconds at) {
    RemoveDeadline(b);
    const DeadlineKey key{at, next_token++, b};
    deadlines.insert(key);
    branches[b].deadline = key;
  }

  void RemoveDeadline(const Index b) {
    auto &deadline = branches[b].deadline;
    if (deadline.has_value()) {
      deadlines.erase(*deadline);
      deadline.reset();
    }
  }

  void SetWait(const Index b, const Index leaf, Wait wait) {
    ClearWait(leaf);
    NodeState &node = state[leaf];
    for (const auto &request : wait.requests())
      request_waiters[request] = leaf;
    for (const auto &fact : wait.facts()) {
      fact_waiters[fact].insert(leaf);
      services.WatchGlobalFact(setup.program_run_id, fact);
    }
    if (wait.command())
      command_waiters[node.attempt.node_attempt_id] = leaf;
    for (const auto watch : wait.values())
      value_waiters[watch] = leaf;
    if (wait.deadline().has_value())
      AddDeadline(b, *wait.deadline());
    node.wait = std::move(wait);
  }

  void ClearWait(const Index leaf) {
    NodeState &node = state[leaf];
    if (!node.wait.has_value())
      return;
    for (const auto &request : node.wait->requests()) {
      const auto found = request_waiters.find(request);
      if (found != request_waiters.end() && found->second == leaf)
        request_waiters.erase(found);
    }
    for (const auto &fact : node.wait->facts()) {
      const auto found = fact_waiters.find(fact);
      if (found != fact_waiters.end()) {
        found->second.erase(leaf);
        if (found->second.empty())
          fact_waiters.erase(found);
      }
      services.UnwatchGlobalFact(setup.program_run_id, fact);
    }
    if (node.wait->command())
      command_waiters.erase(node.attempt.node_attempt_id);
    for (const auto watch : node.wait->values()) {
      const auto found = value_waiters.find(watch);
      if (found != value_waiters.end() && found->second == leaf)
        value_waiters.erase(found);
    }
    if (node.wait->deadline().has_value() && node.branch != kNone)
      RemoveDeadline(node.branch);
    node.wait.reset();
  }

  /// Every enclosing loop's current iteration waited for something (D6).
  void MarkLoopsWaited(const Index node) {
    for (Index p = nodes[node].parent; p != kNone; p = nodes[p].parent)
      if (IsLoop(nodes[p].spec->kind))
        state[p].iteration_waited = true;
  }

  void StartIteration(const Index loop) {
    state[loop].iteration_waited = false;
    state[loop].iteration_started = clock.Now();
  }

  void SetStatus(const Index node, const CompositeStatus status) {
    if (state[node].status == status)
      return;
    state[node].status = status;
    ++composite_revision;
  }

  [[nodiscard]] bool Held(const Index node) const {
    return setup.holds != nullptr && setup.holds->Held(*nodes[node].spec);
  }
  [[nodiscard]] bool HoldsResult(const Index node) const {
    return setup.holds != nullptr && setup.holds->HoldsResult(*nodes[node].spec);
  }
  [[nodiscard]] bool NotStartedWaits(const Index node) const {
    return setup.holds == nullptr || setup.holds->NotStartedWaits(*nodes[node].spec);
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
  // Events.
  // ---------------------------------------------------------------------

  void DeliverToLeaf(const Index leaf, RunEvent event) {
    NodeState &node = state[leaf];
    if (node.action == nullptr || node.branch == kNone)
      return;
    node.pending.push_back(std::move(event));
    Branch &branch = branches[node.branch];
    if (branch.at == At::kWaiting && branch.node == leaf) {
      branch.at = At::kResume;
      Queue(node.branch);
    }
  }

  void DeliverToRequest(const RequestRef request, RunEvent event) {
    const auto found = request_waiters.find(request);
    if (found != request_waiters.end())
      DeliverToLeaf(found->second, std::move(event));
    // Else the attempt that sent it has ended: a late answer changes no
    // other attempt (E3).
  }

  void Dispatch(RunEvent event) {
    if (auto *frame = std::get_if<LinkFrame>(&event)) {
      const auto request = NamedRequestId(frame->frame);
      const auto *fact = std::get_if<engine_link::Fact>(&frame->frame);
      if (fact == nullptr || request.has_value()) {
        if (request.has_value())
          DeliverToRequest(RequestRef{frame->link, *request}, std::move(event));
        return;
      }
      auto key = MakeFactKey(fact->fact, fact->subject);
      if (NamedRunId(*fact).has_value())
        run_facts[key] = fact->value;
      const auto waiters = fact_waiters.find(key);
      if (waiters == fact_waiters.end())
        return;
      const std::set<Index> leaves = waiters->second;
      for (const Index leaf : leaves)
        DeliverToLeaf(leaf, event);
      return;
    }
    if (const auto *lost = std::get_if<LinkLost>(&event)) {
      std::set<Index> leaves;
      for (const auto &[request, leaf] : request_waiters)
        if (request.link == lost->link)
          leaves.insert(leaf);
      for (const Index leaf : leaves)
        DeliverToLeaf(leaf, event);
      return;
    }
    if (const auto *met = std::get_if<ValueMet>(&event)) {
      const auto found = value_waiters.find(met->watch_id);
      if (found != value_waiters.end())
        DeliverToLeaf(found->second, std::move(event));
      return;  // Else its attempt ended: nothing to change.
    }
    if (const auto *command = std::get_if<Command>(&event)) {
      if (!command->node.has_value())
        return;  // The run's own command: the observer's (S2.4).
      const auto found = command_waiters.find(command->node->node_attempt_id);
      if (found != command_waiters.end() &&
          state[found->second].attempt.node_instance_id ==
              command->node->node_instance_id)
        DeliverToLeaf(found->second, std::move(event));
    }
  }

  void DeliverDueDeadlines() {
    const Nanoseconds now = clock.Now();
    while (!deadlines.empty() && deadlines.begin()->at <= now) {
      const DeadlineKey key = *deadlines.begin();
      deadlines.erase(deadlines.begin());
      Branch &branch = branches[key.branch];
      branch.deadline.reset();
      if (branch.at == At::kPacing) {
        const Index loop = branch.node;
        StartIteration(loop);
        Continue(key.branch, nodes[loop].children.front());
      } else if (branch.at == At::kWaiting || branch.at == At::kResume) {
        DeliverToLeaf(branch.node, DeadlineReached{key.at});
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
        ResumeLeaf(b);
        return;
      case At::kPropagate:
        // Unparked by a HoldsChanged while its leaf is still held (another
        // hold moved): it parks again (spec 400 §7.2; S2.4's failure holds).
        if (nodes[branches[b].node].spec->kind == NodeKind::kLeaf &&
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
      setup.observer->OnCompositeFailed(*nodes[node].spec, failure);
  }

  /// The composite's parameter for this attempt; nullopt after its failure
  /// was reported.
  std::optional<CanonicalValue> ResolveParameter(const Index node,
                                                 std::string &source_kind,
                                                 std::optional<std::string> &reference) {
    const NodeSpec &spec = *nodes[node].spec;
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
      const NodeSpec &spec = *nodes[node].spec;
      NodeState &here = state[node];
      here.reached = ++entries;
      if (spec.kind != NodeKind::kLeaf)
        SetStatus(node, CompositeStatus::kRunning);
      switch (spec.kind) {
        case NodeKind::kLeaf:
          if (Held(node)) {
            ++composite_revision;  // reached, not entered: no leaf callback
            Park(b, At::kEnter, node, false);
            return;
          }
          EnterLeaf(b, node);
          return;
        case NodeKind::kSequence:
        case NodeKind::kFallback:
          here.child = 0U;
          node = nodes[node].children.front();
          continue;
        case NodeKind::kInverter:
          node = nodes[node].children.front();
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
          const auto count = LoopCount(*value, CompositeParameter(spec.kind));
          if (const auto *cause = std::get_if<std::string>(&count)) {
            FailComposite(node, InvalidInput(CompositeParameter(spec.kind),
                                             source_kind, reference, *cause));
            Propagate(b, node, false);
            return;
          }
          here.count = std::get<std::int64_t>(count);
          here.completed = 0;
          StartIteration(node);
          node = nodes[node].children.front();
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
                          InvalidInput(CompositeParameter(spec.kind), source_kind,
                                       reference, std::string(kPolicyCause)));
            Propagate(b, node, false);
            return;
          }
          here.policy_one = *one;
          here.decided.reset();
          here.succeeded = 0U;
          here.owner_branch = b;
          here.ending_children = false;
          here.branches.clear();
          branches[b].at = At::kSuspended;
          branches[b].node = node;
          for (const Index child : nodes[node].children)
            here.branches.push_back(NewBranch(child, node));
          here.active = here.branches.size();
          // Child order: the interleaving is the same for the same events.
          for (const Index child_branch : here.branches)
            Queue(child_branch);
          return;
        }
      }
    }
  }

  void EnterLeaf(const Index b, const Index leaf) {
    NodeState &node = state[leaf];
    const NodeSpec &spec = *nodes[leaf].spec;
    node.attempt = NodeAttempt{setup.program_run_id, spec.node_instance_id,
                               ++attempts};
    node.ending = false;
    node.pending.clear();
    node.wait.reset();
    node.branch = b;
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
    Apply(b, leaf, node.action->Enter(context));
  }

  void Apply(const Index b, const Index leaf, const LeafStep &step) {
    if (step.running()) {
      SetWait(b, leaf, *step.wait());
      branches[b].at = At::kWaiting;
      branches[b].node = leaf;
      MarkLoopsWaited(leaf);
      return;
    }
    FinishLeaf(b, leaf, EndOf(step),
               step.failure().has_value() ? &*step.failure() : nullptr);
  }

  /// The tree's view of a leaf's final step.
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

  void ResumeLeaf(const Index b) {
    const Index leaf = branches[b].node;
    NodeState &node = state[leaf];
    branches[b].at = At::kWaiting;
    while (!node.pending.empty()) {
      RunEvent event = std::move(node.pending.front());
      node.pending.pop_front();
      Context context(*this, leaf);
      const LeafStep step = node.action->Resume(context, event);
      if (step.running()) {
        SetWait(b, leaf, *step.wait());
        continue;
      }
      FinishLeaf(b, leaf, EndOf(step),
                 step.failure().has_value() ? &*step.failure() : nullptr);
      return;
    }
    MarkLoopsWaited(leaf);
  }

  void FinishLeaf(const Index b, const Index leaf, const LeafEnd end,
                  const NodeFailure *failure) {
    NodeState &node = state[leaf];
    ClearWait(leaf);
    node.pending.clear();
    const bool ended = branches[b].ending;
    if (setup.observer != nullptr)
      setup.observer->OnLeafFinished(node.attempt, end, ended, failure);
    node.action.reset();
    node.branch = kNone;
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
    // E4 (S2.3): a node held before admission is not started, and a held
    // node whose request was cancelled is interrupted; either is entered
    // again, as a fresh attempt, when its holds change. A not-started node
    // always waits for that change (its element holds Starts until the hold
    // revision moves). An interruption that is no hold is the node's failure.
    // TODO(S5.1): `stopped_by_earlier_failure` fails the causing node in its
    // place (D33); until phase 5 sends in-flow effects it is an interruption.
    // The owner decides on the run scope it has when the result is taken:
    // a hold that already moved on enters the node again at once (Enter
    // parks it if another hold holds it).
    if (end == LeafEnd::kNotStarted && !NotStartedWaits(leaf)) {
      Continue(b, leaf);
      return;
    }
    if (end == LeafEnd::kNotStarted ||
        ((end == LeafEnd::kInterrupted ||
          end == LeafEnd::kStoppedByEarlierFailure) &&
         Held(leaf))) {
      Park(b, At::kEnter, leaf, false);
      return;
    }
    const bool succeeded = end == LeafEnd::kSucceeded;
    // A held branch does not carry up the result of a node whose result is
    // held (a failure hold); a completion under a Stop's hold goes up, and
    // the next node waits at its entry (S2.8, test_nodes.py).
    if (HoldsResult(leaf)) {
      Park(b, At::kPropagate, leaf, succeeded);
      return;
    }
    Propagate(b, leaf, succeeded);
  }

  /// Carries a finished node's result up its branch until the next node to
  /// enter is known (queued for the branch's next step), a loop yields, or
  /// the branch finishes.
  void Propagate(const Index b, Index node, bool ok) {
    for (;;) {
      if (nodes[node].spec->kind != NodeKind::kLeaf)
        SetStatus(node, ok ? CompositeStatus::kSucceeded : CompositeStatus::kFailed);
      if (node == branches[b].root) {
        BranchFinished(b, ok);
        return;
      }
      const Index parent = nodes[node].parent;
      NodeState &above = state[parent];
      const auto &children = nodes[parent].children;
      switch (nodes[parent].spec->kind) {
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
    const Index child = nodes[loop].children.front();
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
           node = node == branches[b].root ? kNone : nodes[node].parent)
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
    free_branches.push_back(b);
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
        if (here.policy_one || here.succeeded == nodes[parallel].children.size())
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
    const std::vector<Index> children = here.branches;
    for (const Index child : children) {
      const Branch &branch = branches[child];
      if (branch.at != At::kDone && branch.parallel == parallel &&
          branch.root != kNone && nodes[branch.root].parent == parallel)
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
    if (!here.decided.has_value())
      return;
    Propagate(owner, parallel, *here.decided);
  }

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
            nodes[branches[b].node].spec->kind == NodeKind::kLeaf &&
            HoldsResult(branches[b].node) && setup.observer != nullptr)
          setup.observer->OnHeldResultEnded(*nodes[branches[b].node].spec);
        BranchFinished(b, false);
        return;
      case At::kWaiting:
      case At::kResume: {
        const Index leaf = branches[b].node;
        NodeState &node = state[leaf];
        node.ending = true;
        Context context(*this, leaf);
        const EndResult result = node.action->End(context);
        if (result.ended()) {
          FinishLeaf(b, leaf, LeafEnd::kEnded, nullptr);
          return;
        }
        SetWait(b, leaf, *result.wait());
        if (node.pending.empty()) {
          branches[b].at = At::kWaiting;
        } else {
          branches[b].at = At::kResume;
          Queue(b);
        }
        return;
      }
      case At::kSuspended: {
        const Index parallel = branches[b].node;
        NodeState &here = state[parallel];
        here.ending_children = true;
        const std::vector<Index> children = here.branches;
        for (const Index child : children) {
          const Branch &branch = branches[child];
          if (branch.at != At::kDone && branch.parallel == parallel &&
              branch.root != kNone && nodes[branch.root].parent == parallel)
            EndBranch(child);
        }
        here.ending_children = false;
        CompleteIfDone(parallel);
        return;
      }
      case At::kEnded:  // already ending (OD-439)
      case At::kDone:
        return;
    }
  }

  // ---------------------------------------------------------------------
  // OD-423: waits pause with a Halt.
  // ---------------------------------------------------------------------

  [[nodiscard]] bool PausedWait(const Index leaf) const {
    const NodeState &node = state[leaf];
    return node.action != nullptr && !node.ending && node.branch != kNone &&
           node.action->PausesWithHalt();
  }

  /// A report of a wait's watch kept during the Halt: a fact (not an
  /// `accepted` or a `result`) or a met value watch whose every waiting leaf
  /// pauses with the Halt. Such reports are disregarded (OD-423).
  [[nodiscard]] bool HaltReport(const RunEvent &event) const {
    if (const auto *met = std::get_if<ValueMet>(&event)) {
      const auto found = value_waiters.find(met->watch_id);
      return found != value_waiters.end() && PausedWait(found->second);
    }
    const auto *frame = std::get_if<LinkFrame>(&event);
    if (frame == nullptr)
      return false;
    const auto *fact = std::get_if<engine_link::Fact>(&frame->frame);
    if (fact == nullptr)
      return false;
    if (const auto request = NamedRequestId(frame->frame)) {
      const auto found = request_waiters.find(RequestRef{frame->link, *request});
      return found != request_waiters.end() && PausedWait(found->second);
    }
    if (NamedRunId(*fact).has_value())
      return false;  // Run facts (F3) are the owner's, never a wait's.
    const auto waiters = fact_waiters.find(MakeFactKey(fact->fact, fact->subject));
    if (waiters == fact_waiters.end() || waiters->second.empty())
      return false;
    return std::all_of(waiters->second.begin(), waiters->second.end(),
                       [this](const Index leaf) { return PausedWait(leaf); });
  }

  // ---------------------------------------------------------------------
  // OD-439: a Halt freezes the tree, not the bookkeeping of what it ended.
  // ---------------------------------------------------------------------

  /// The leaves an event goes to (Dispatch's routing).
  [[nodiscard]] std::vector<Index> Recipients(const RunEvent &event) const {
    std::vector<Index> leaves;
    if (const auto *frame = std::get_if<LinkFrame>(&event)) {
      if (const auto request = NamedRequestId(frame->frame)) {
        if (const auto found = request_waiters.find(RequestRef{frame->link, *request});
            found != request_waiters.end())
          leaves.push_back(found->second);
      } else if (const auto *fact = std::get_if<engine_link::Fact>(&frame->frame)) {
        if (const auto waiters = fact_waiters.find(MakeFactKey(fact->fact, fact->subject));
            waiters != fact_waiters.end())
          leaves.assign(waiters->second.begin(), waiters->second.end());
      }
    } else if (const auto *lost = std::get_if<LinkLost>(&event)) {
      for (const auto &[request, leaf] : request_waiters)
        if (request.link == lost->link)
          leaves.push_back(leaf);
    } else if (const auto *met = std::get_if<ValueMet>(&event)) {
      if (const auto found = value_waiters.find(met->watch_id); found != value_waiters.end())
        leaves.push_back(found->second);
    } else if (const auto *command = std::get_if<Command>(&event); command != nullptr && command->node.has_value()) {
      if (const auto found = command_waiters.find(command->node->node_attempt_id); found != command_waiters.end())
        leaves.push_back(found->second);
    }
    return leaves;
  }

  /// During a Halt, the leaves their parent ended (D4) take their events: a
  /// confirmed cancel's result is recorded and its operation closed at once.
  /// Every other event stays, in order, for Execute.
  void TakeEndedLeavesEvents() {
    std::vector<RunEvent> kept;
    for (auto &event : inbox) {
      const std::vector<Index> leaves = Recipients(event);
      const bool ended = !leaves.empty() && std::all_of(leaves.begin(), leaves.end(), [this](const Index leaf) {
        return state[leaf].ending;
      });
      if (ended)
        Dispatch(std::move(event));
      else
        kept.push_back(std::move(event));
    }
    inbox.swap(kept);
    const std::size_t round = ready.size();
    for (std::size_t i = 0U; i < round && !ready.empty(); ++i) {
      const auto [b, token] = ready.front();
      ready.pop_front();
      if (!branches[b].queued || branches[b].queue_token != token)
        continue;
      if (!branches[b].ending || branches[b].at != At::kResume) {
        ready.emplace_back(b, token);  // still queued, for Execute
        continue;
      }
      Unqueue(b);
      Step(b);
    }
  }

  /// At Execute: the branches whose ended leaf finished during the Halt
  /// finish, and their parents return.
  void FinishEndedBranches() {
    for (Index b = 0U; b < branches.size(); ++b)
      if (branches[b].at == At::kEnded)
        BranchFinished(b, false);
  }

  void DropHaltReports(std::vector<RunEvent> &events) const {
    std::erase_if(events, [this](const RunEvent &event) { return HaltReport(event); });
  }

  /// Each paused wait is evaluated again on the current value; its new step
  /// replaces its wait (the old watch's later frames route nowhere).
  void ResumeWaitsAfterHalt() {
    std::vector<Index> leaves;
    for (Index leaf = 0U; leaf < state.size(); ++leaf)
      if (PausedWait(leaf) && branches[state[leaf].branch].at == At::kWaiting &&
          branches[state[leaf].branch].node == leaf)
        leaves.push_back(leaf);
    for (const Index leaf : leaves) {
      if (!PausedWait(leaf))
        continue;
      const Index b = state[leaf].branch;
      Context context(*this, leaf);
      const LeafStep step = state[leaf].action->ResumeAfterHalt(context);
      if (step.running()) {
        SetWait(b, leaf, *step.wait());
        continue;
      }
      FinishLeaf(b, leaf, EndOf(step),
                 step.failure().has_value() ? &*step.failure() : nullptr);
    }
  }

  // ---------------------------------------------------------------------
  // The tick.
  // ---------------------------------------------------------------------

  void Tick() {
    ++ticks;
    if (setup.observer != nullptr)
      setup.observer->OnTickStart();
    if (end.has_value()) {
      inbox.clear();
      return;
    }
    if (!scheduled) {
      if (halted)
        TakeEndedLeavesEvents();
      return;  // Other events stay, in order, until the tree is scheduled again.
    }
    std::vector<RunEvent> events;
    events.swap(inbox);
    if (resume_after_halt) {
      resume_after_halt = false;
      DropHaltReports(events);
      FinishEndedBranches();
      ResumeWaitsAfterHalt();
    }
    for (auto &event : events)
      Dispatch(std::move(event));
    DeliverDueDeadlines();
    // One node step for each branch that was ready when the round began;
    // those that become ready during it are served at the next tick.
    const std::size_t round = ready.size();
    // A failure pause made during the round (S2.4, R4) makes the tree
    // dormant from that step on. The branches that take results still take them, so that every
    // failure this turn produced is held as the runner held them (R4: the
    // tree is dormant, nothing new is entered); the others wait, queued.
    for (std::size_t i = 0U; i < round && !ready.empty() && !end.has_value(); ++i) {
      const auto [b, token] = ready.front();
      ready.pop_front();
      if (!branches[b].queued || branches[b].queue_token != token)
        continue;
      if (!scheduled && branches[b].at != At::kResume) {
        ready.emplace_back(b, token);  // still queued, for the next scheduled tick
        continue;
      }
      Unqueue(b);
      Step(b);
    }
    if (end.has_value()) {
      ready.clear();
      queued_count = 0U;
    }
    if (setup.observer != nullptr)
      setup.observer->OnTickEnd();
  }

  [[nodiscard]] bool Quiescent() const {
    if (end.has_value() || !scheduled)
      return true;
    return queued_count == 0U && inbox.empty();
  }

  RunSetup setup;
  RunServices &services;
  ProgramClock clock;
  std::vector<TreeNode> nodes;
  std::vector<NodeState> state;
  std::vector<Branch> branches;
  std::vector<Index> free_branches;
  std::deque<std::pair<Index, std::uint64_t>> ready;
  std::size_t queued_count{0U};
  std::uint64_t next_token{1U};
  std::set<DeadlineKey> deadlines;
  std::vector<RunEvent> inbox;
  std::map<RequestRef, Index> request_waiters;
  std::map<FactKey, std::set<Index>> fact_waiters;
  std::map<std::uint64_t, Index> command_waiters;
  std::map<std::uint64_t, Index> value_waiters;
  std::map<FactKey, CanonicalValue::Object> run_facts;
  std::uint64_t attempts{0U};
  std::uint64_t ticks{0U};
  std::uint64_t composite_revision{0U};
  std::uint64_t entries{0U};
  // VisitNodes' scratch: the latest `reached` of each node's ancestors.
  std::vector<std::uint64_t> reached_above;
  bool scheduled{true};
  bool halted{false};
  bool resume_after_halt{false};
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
}

RunId Run::id() const noexcept { return impl_->setup.program_run_id; }

void Run::SetTreeScheduled(const bool scheduled) {
  if (impl_->scheduled == scheduled)
    return;
  impl_->scheduled = scheduled;
  if (!impl_->end.has_value())
    impl_->clock.SetRunning(scheduled);
  if (scheduled)
    impl_->services.WakeRun(id());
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
  impl_->services.WakeRun(id());
}

void Run::HoldsChanged() {
  bool any = false;
  for (Index b = 0U; b < impl_->branches.size(); ++b) {
    auto &branch = impl_->branches[b];
    if (branch.at != Impl::At::kParked)
      continue;
    branch.at = branch.parked_at;
    impl_->Queue(b);
    any = true;
  }
  if (any)
    impl_->services.WakeRun(id());
}

bool Run::SetParkedOutcome(const std::string_view node_instance_id,
                           const ParkedOutcome outcome) {
  for (auto &branch : impl_->branches) {
    // Parked, or unparked by a HoldsChanged and not stepped yet.
    const bool parked = branch.at == Impl::At::kParked;
    if ((!parked && branch.at != Impl::At::kPropagate && branch.at != Impl::At::kEnter) ||
        branch.node == kNone || impl_->nodes[branch.node].spec->kind != NodeKind::kLeaf ||
        impl_->nodes[branch.node].spec->node_instance_id != node_instance_id)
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

void Run::ReleaseRequest(const RequestRef request) {
  impl_->services.ReleaseRequest(id(), request);
}

void Run::WatchFact(const FactKey &key) {
  impl_->services.WatchGlobalFact(id(), key);
}

void Run::UnwatchFact(const FactKey &key) {
  impl_->services.UnwatchGlobalFact(id(), key);
}

const ProgramClock &Run::program_clock() const noexcept { return impl_->clock; }
std::uint64_t Run::ticks() const noexcept { return impl_->ticks; }
std::optional<TreeEnd> Run::tree_end() const noexcept { return impl_->end; }

void Run::VisitNodes(
    const std::function<void(const NodeSpec &, CompositeStatus, bool)> &visit) const {
  // Pre-order: a parent before its children.
  auto &above = impl_->reached_above;
  for (Index node = 0U; node < impl_->nodes.size(); ++node) {
    const Index parent = impl_->nodes[node].parent;
    above[node] = parent == kNone ? 0U : std::max(above[parent], impl_->state[parent].reached);
    visit(*impl_->nodes[node].spec, impl_->state[node].status,
          above[node] > impl_->state[node].reached);
  }
}

std::uint64_t Run::composite_revision() const noexcept {
  return impl_->composite_revision;
}

const CanonicalValue::Object *Run::LatestRunFact(const FactKey &key) const {
  const auto found = impl_->run_facts.find(key);
  return found == impl_->run_facts.end() ? nullptr : &found->second;
}

void Run::Deliver(RunEvent event) {
  if (impl_->setup.observer != nullptr)
    impl_->setup.observer->OnEvent(event);
  if (impl_->end.has_value())
    return;
  impl_->inbox.push_back(std::move(event));
}

void Run::DeliverLocal(RunEvent event) {
  Deliver(std::move(event));
  if (!impl_->end.has_value())
    impl_->services.WakeRun(id());
}

void Run::Tick() { impl_->Tick(); }
bool Run::Quiescent() const noexcept { return impl_->Quiescent(); }

std::optional<Nanoseconds> Run::EarliestDeadline() const {
  if (!impl_->scheduled || impl_->end.has_value() || impl_->deadlines.empty())
    return std::nullopt;
  return impl_->deadlines.begin()->at;
}

}  // namespace manyforge::program_engine
