// 0.4.2 rebuild, policy rule 3: characterization of 0.4.1's tree, turns,
// event routing and waits (run.cpp, wait.cpp), for the rows of
// BEHAVIOUR-INVENTORY-042-nodes.md marked GAP or partly covered. Ported from
// the 0.4.1 reference (worktrees/char-042, same file name) to the 0.4.2 run
// API (OD-470 (aw)); only the plumbing changed, except where a test names
// the decision that changes an expectation. These tests pin behaviour; they
// are not a specification. Each test names its inventory row(s) (N-nnn).
//
// The run is driven directly (Run::Open with a fake RunServices). Plumbing
// of the 0.4.2 API:
// - 0.4.1 Run::Deliver of a link frame, a lost link or a deadline is
//   Run::Arrive: the observer sees it and the waiting leaf judges it at its
//   arrival (B2). A command reaches a leaf only through Run::DeliverLocal
//   (the run owner's path).
// - 0.4.1 Run::Tick is Run::Advance, which makes rounds until the run is
//   quiescent (B1); each round is one 0.4.1 tick (OnTickStart, the round,
//   OnTickEnd). Two 0.4.1 ticks that only opened a Parallel and then stepped
//   its branches are one Advance (B1).
// - A probe leaf's 0.4.1 Resume is its Act taking each judged event in
//   order, as engine_test_support.hpp's ScriptedLeaf does: Judge keeps the
//   event, Act takes them one by one until a result and drops the rest.

#include "engine_test_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/program_values.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

constexpr RunId kRun = 7U;

// --- Rig: fake engine services, probe leaves, a recording observer. ---

class FakeServices final : public RunServices {
 public:
  std::variant<RequestRef, NodeFailure> Send(const RunId run, const NodeAttempt &attempt,
                                             const OutgoingRequest &request) override {
    static_cast<void>(run);
    if (refusal.has_value())
      return *refusal;
    const RequestRef ref{request.link(), next++};
    sent.push_back({attempt, Recorded(request, ref.request_id)});
    return ref;
  }
  void ReleaseRequest(RunId, RequestRef request) override { released.push_back(request); }
  std::variant<RequestRef, NodeFailure> Reserve(RunId, bool) override {
    return RequestRef{LinkId::kExecutionHost, next++};
  }
  const KeptFact *LatestGlobalFact(const FactKey &key) const override {
    const auto found = facts.find(key);
    return found == facts.end() ? nullptr : &found->second;
  }
  // No engine-wide subject is declared here: a watch stays unlinked.
  void LinkFact(FactWatch &, const FactKey &, bool) override {}
  void UnlinkFact(FactWatch &) noexcept override {}
  void WakeRun(RunId) override { ++wakes; }

  struct Sent {
    NodeAttempt attempt;
    SentRequest request;
  };
  std::optional<NodeFailure> refusal;
  std::uint64_t next{1U};
  std::vector<Sent> sent;
  std::vector<RequestRef> released;
  std::map<FactKey, KeptFact> facts;
  std::uint64_t wakes{0U};
};

[[nodiscard]] std::string EventName(const RunEvent &event) {
  if (const auto *frame = std::get_if<LinkFrame>(&event)) {
    if (frame->is_accepted())
      return "accepted";
    if (frame->is_result())
      return "result";
    return "fact";
  }
  if (std::holds_alternative<LinkLost>(event))
    return "link_lost";
  if (std::holds_alternative<Command>(event))
    return "command";
  if (std::holds_alternative<DeadlineReached>(event))
    return "deadline";
  return "value_met";
}

/// What one probe leaf does; every attempt of the node shares it.
struct Probe {
  std::function<LeafStep(LeafContext &)> enter;
  std::function<LeafStep(LeafContext &, const RunEvent &)> resume;
  std::function<EndResult(LeafContext &)> end;
  std::function<void()> destroyed;
  int entered{0};
  int resumed{0};
  int ended{0};
  std::vector<std::string> events;
  std::optional<RequestRef> request;
};

class ProbeLeaf final : public LeafAction {
 public:
  explicit ProbeLeaf(Probe &probe) : probe_(probe) {}
  ~ProbeLeaf() override {
    if (probe_.destroyed)
      probe_.destroyed();
  }
  LeafStep Enter(LeafContext &context) override {
    ++probe_.entered;
    return probe_.enter ? probe_.enter(context) : LeafStep::Succeeded();
  }
  // Judge keeps each event; Act takes them in order, one 0.4.1 resume each,
  // until a result (the events judged after it are dropped).
  bool Judge(LeafContext &, const RunEvent &event) override {
    judged_.push_back(event);
    return true;
  }
  LeafStep Act(LeafContext &context) override {
    std::optional<LeafStep> step;
    while (!judged_.empty()) {
      const RunEvent event = std::move(judged_.front());
      judged_.pop_front();
      ++probe_.resumed;
      probe_.events.push_back(EventName(event));
      step = probe_.resume ? probe_.resume(context, event) : LeafStep::Succeeded();
      if (!step->running()) {
        judged_.clear();
        break;
      }
    }
    return step.has_value() ? std::move(*step) : LeafStep::Running(Wait::ForCommand());
  }
  EndResult End(LeafContext &context) override {
    ++probe_.ended;
    return probe_.end ? probe_.end(context) : EndResult::Ended();
  }

 private:
  Probe &probe_;
  std::deque<RunEvent> judged_;
};

class ProbeLeaves final : public LeafFactory {
 public:
  std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(const NodeSpec &leaf,
                                                                    const NodeAttempt &) override {
    return std::unique_ptr<LeafAction>(std::make_unique<ProbeLeaf>(probes[leaf.node_instance_id]));
  }
  std::map<std::string, Probe> probes;
};

class TickObserver final : public RunObserver {
 public:
  void OnEvent(const RunEvent &) override { ++events; }
  void OnTickStart() override { ++tick_starts; }
  void OnTickEnd() override { ++tick_ends; }
  void OnRequestSent(const NodeAttempt &attempt, const RequestRef request, const OutgoingRequest &request_sent) override {
    SentRequest recorded = Recorded(request_sent, request.request_id);
    sent.push_back({attempt, request, std::move(recorded.command), std::move(recorded.element)});
  }
  void OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end, const bool ended_by_parent,
                      const NodeFailure *failure, AttemptInputs *) override {
    finished.push_back({attempt, end, ended_by_parent, failure != nullptr ? std::string(failure->code()) : std::string()});
    if (on_finished)
      on_finished(attempt, end);
  }
  void OnTreeFinished(const TreeEnd end) override { tree_end = end; }

  struct Sent {
    NodeAttempt attempt;
    RequestRef request;
    std::string command;
    CanonicalValue::Object element;
  };
  struct Finished {
    NodeAttempt attempt;
    LeafEnd end;
    bool ended_by_parent;
    std::string code;
  };
  std::uint64_t events{0U};
  std::uint64_t tick_starts{0U};
  std::uint64_t tick_ends{0U};
  std::vector<Sent> sent;
  std::vector<Finished> finished;
  std::optional<TreeEnd> tree_end;
  std::function<void(const NodeAttempt &, LeafEnd)> on_finished;
};

/// A gate whose leaves are never held but whose named leaves' results are
/// (a failure hold, S2.4).
class ResultHolds final : public HoldGate {
 public:
  bool Held(const NodeSpec &) const override { return false; }
  bool HoldsResult(const NodeSpec &node) const override { return held_results.contains(node.node_instance_id); }
  std::set<std::string, std::less<>> held_results;
};

struct TreeRig {
  RunSetup Setup(NodeSpec root) {
    RunSetup setup;
    setup.program_run_id = kRun;
    setup.root = std::move(root);
    setup.leaves = &leaves;
    setup.observer = &observer;
    setup.holds = holds;
    return setup;
  }
  Run &Open(NodeSpec root) {
    auto opened = Run::Open(Setup(std::move(root)), clock, services);
    if (auto *refused = std::get_if<TypedError>(&opened)) {
      ADD_FAILURE() << "refused: " << ErrorJson(*refused);
      std::abort();
    }
    run = std::get<std::unique_ptr<Run>>(std::move(opened));
    return *run;
  }
  /// The probe sends one request on L1 (an IO element's
  /// `clear_outside_change`, one request with one result) and waits for it.
  void SendsAndWaits(const std::string &id) {
    Probe &probe = leaves.probes[id];
    probe.enter = [&probe](LeafContext &context) {
      static const link::ClearOutsideChangeCommandIn kBody{"io", "probe_signal", {}};
      OutgoingRequest request;
      request.frame = OutgoingRequest::L1{{}, {link::L1Request::io_clear_outside_change, &kBody}};
      auto sent = context.Send(request);
      if (auto *failure = std::get_if<NodeFailure>(&sent))
        return LeafStep::Failed(*failure);
      probe.request = std::get<RequestRef>(sent);
      return LeafStep::Running(Wait::ForRequest(*probe.request));
    };
  }
  void WaitsForCommand(const std::string &id, const bool keep_waiting = false) {
    Probe &probe = leaves.probes[id];
    probe.enter = [](LeafContext &) { return LeafStep::Running(Wait::ForCommand()); };
    if (keep_waiting)
      probe.resume = [](LeafContext &, const RunEvent &) { return LeafStep::Running(Wait::ForCommand()); };
  }

  FakeClock clock;
  FakeServices services;
  ProbeLeaves leaves;
  TickObserver observer;
  HoldGate *holds{nullptr};
  std::unique_ptr<Run> run;
};

// The probe's frames (link_frame_support.hpp). A HeldEvent owns the bytes
// its event views: a test keeps it until the run's Advance has acted on the
// events its probe judged (the probe keeps the judged events).

/// The probe request's arm (SendsAndWaits).
constexpr std::string_view kProbeArm = "io_clear_outside_change";

[[nodiscard]] HeldEvent ProbeResult(const RequestRef ref, const bool ok = true) {
  if (ok)
    return ResultFrame(ref.link, ref.request_id, kProbeArm);
  return RefusalFrame(ref.link, ref.request_id, "probe_refused", {}, std::nullopt);
}

/// An `accepted` naming the probe's request. clear_outside_change has no
/// accepted arm; the run routes an `accepted` by its request id alone, so
/// the frame carries gripper_command's (its one member).
[[nodiscard]] HeldEvent AcceptedFrame(const RequestRef ref) {
  return AcceptedOf(ref, "target_gripper_command", {{"valves", Int(0)}});
}

/// A fact naming the probe's request (0.4.1's probe used an
/// operation_assessment; any request-naming fact routes the same: here F5
/// `job`, the host's pending job as its producer writes it).
[[nodiscard]] HeldEvent RequestFactFrame(const RequestRef ref) {
  return FactOf(ref, "job", test_fixtures::L1FixtureValue("job_pending"));
}

[[nodiscard]] Command NodeCommand(const std::string &node, const std::uint64_t attempt) {
  return Command{kRun, NodeAddress{node, attempt}, "poke", {}};
}

// ===========================================================================
// N-013 / N-014 / N-019: the observer's tick callbacks.
// ===========================================================================

// N-013 (O-8): a tick after the tree ended counts, calls OnTickStart, and
// returns before OnTickEnd. N-021: an event delivered after the end is seen
// by the observer but not kept.
TEST(CharTreeTurns, ATickAfterTheTreeEndedStartsButNeverEnds_N013) {
  TreeRig rig;
  program_engine::Run &run = rig.Open(Leaf("a"));
  run.Advance();
  ASSERT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(rig.observer.tick_starts, 1U);
  EXPECT_EQ(rig.observer.tick_ends, 1U);  // N-019: the tick that ended the tree still ends
  run.Arrive(DeadlineReached{kMs});
  EXPECT_EQ(rig.observer.events, 1U);
  run.Advance();
  EXPECT_EQ(run.ticks(), 2U);
  EXPECT_EQ(rig.observer.tick_starts, 2U);
  EXPECT_EQ(rig.observer.tick_ends, 1U);
  EXPECT_TRUE(run.Quiescent());
  EXPECT_EQ(rig.leaves.probes["a"].resumed, 0);
}

// N-014 (O-8), changed by OD-499 (61) (E1, E11): a tick while the tree is
// not scheduled (a failure pause, not a Halt) steps only the branches already
// holding a judged result, and ends with OnTickEnd (the pause Stop of a
// failure held in it); a branch with nothing judged stays as it is. (Before:
// nothing stepped and no OnTickEnd until the tree was scheduled again.)
// Plumbing: a command reaches its leaf only through DeliverLocal, which wakes
// the run (as 0.4.1's DeliverLocal did); the wake count is read after it, so
// the assertion still pins the one wake of scheduling the tree again.
TEST(CharTreeTurns, AnUnscheduledTickStepsNothingAndNeverEnds_N014) {
  TreeRig rig;
  rig.WaitsForCommand("a");
  program_engine::Run &run = rig.Open(Leaf("a"));
  run.Advance();
  ASSERT_EQ(rig.leaves.probes["a"].entered, 1);
  run.SetTreeScheduled(false);
  run.Advance();  // nothing judged: nothing steps
  EXPECT_EQ(rig.observer.tick_starts, 2U);
  EXPECT_EQ(rig.observer.tick_ends, 2U);
  EXPECT_EQ(rig.leaves.probes["a"].resumed, 0);
  EXPECT_TRUE(run.Quiescent());  // N-020: unscheduled is quiescent
  EXPECT_FALSE(run.EarliestDeadline().has_value());
  EXPECT_FALSE(run.tree_end().has_value());
  run.DeliverLocal(NodeCommand("a", 1U));  // judged: its branch steps
  run.Advance();
  EXPECT_EQ(rig.observer.tick_starts, 3U);
  EXPECT_EQ(rig.observer.tick_ends, 3U);
  EXPECT_EQ(rig.leaves.probes["a"].resumed, 1);
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

// ===========================================================================
// N-017: a failure pause made during the round.
// ===========================================================================

// N-017: Parallel(all) of A (waits a request, fails on its result, its
// result is held), C (waits a request, succeeds) and B = Repeat(2, Bi
// instant). In one tick: A's result, C's result, and B's pacing deadline.
// The observer unschedules the tree when A fails (as the run owner's failure
// pause does). C, at kResume, still takes its result in that round; B, at
// kEnter, is re-queued and not stepped; it steps once the tree is scheduled
// again.
TEST(CharTreeTurns, AFailurePauseMidRoundStepsOnlyResumingBranches_N017) {
  TreeRig rig;
  ResultHolds holds;
  holds.held_results.insert("A");
  rig.holds = &holds;
  rig.SendsAndWaits("A");
  rig.leaves.probes["A"].resume = [](LeafContext &, const RunEvent &) {
    return LeafStep::Failed(TypedError::Make("probe_failed"));
  };
  rig.SendsAndWaits("C");
  program_engine::Run &run = rig.Open(Parallel("par", "all", {Leaf("A"), Leaf("C"), Repeat("B", 2, Leaf("Bi"))}));
  rig.observer.on_finished = [&run](const NodeAttempt &attempt, const LeafEnd end) {
    if (attempt.node_instance_id == "A" && end == LeafEnd::kFailed)
      run.SetTreeScheduled(false);
  };
  // B1: one Advance makes 0.4.1's two ticks (round 1 opens the Parallel's
  // branches; round 2: A and C send, Bi succeeds and B paces).
  run.Advance();
  ASSERT_EQ(rig.leaves.probes["Bi"].entered, 1);
  ASSERT_TRUE(rig.leaves.probes["A"].request.has_value());
  ASSERT_TRUE(rig.leaves.probes["C"].request.has_value());
  ASSERT_EQ(run.EarliestDeadline(), kDefaultMinimumBackgroundCycle);

  rig.clock.Advance(kDefaultMinimumBackgroundCycle);
  const HeldEvent a_result = ProbeResult(*rig.leaves.probes["A"].request);
  const HeldEvent c_result = ProbeResult(*rig.leaves.probes["C"].request);
  run.Arrive(a_result);
  run.Arrive(c_result);
  run.Advance();
  EXPECT_FALSE(run.tree_scheduled());
  EXPECT_EQ(rig.leaves.probes["A"].resumed, 1);
  EXPECT_EQ(rig.leaves.probes["C"].resumed, 1);  // kResume: still stepped
  EXPECT_EQ(rig.leaves.probes["Bi"].entered, 1);  // kEnter: re-queued, not stepped
  ASSERT_EQ(rig.observer.finished.size(), 3U);  // Bi, A, C
  EXPECT_EQ(rig.observer.finished[1].attempt.node_instance_id, "A");
  EXPECT_EQ(rig.observer.finished[1].end, LeafEnd::kFailed);
  EXPECT_EQ(rig.observer.finished[2].attempt.node_instance_id, "C");
  EXPECT_EQ(rig.observer.finished[2].end, LeafEnd::kSucceeded);
  EXPECT_EQ(rig.observer.tick_ends, 3U);  // the pause was made inside a scheduled tick

  run.SetTreeScheduled(true);
  run.Advance();
  EXPECT_EQ(rig.leaves.probes["Bi"].entered, 2);
  EXPECT_FALSE(run.tree_end().has_value());  // A's result is still held
}

// ===========================================================================
// N-018: the tree ending during a round.
// ===========================================================================

// N-018: Parallel(one) of A and B, both results in one tick. A's success
// decides the Parallel; it ends B (at kResume, with its result pending) and
// the tree ends in A's step. B is never resumed; its pending result is
// dropped; OnTickEnd still comes for that tick and the run is quiescent.
TEST(CharTreeTurns, TheTreeEndingMidRoundStopsFurtherSteps_N018) {
  TreeRig rig;
  rig.SendsAndWaits("A");
  rig.SendsAndWaits("B");
  program_engine::Run &run = rig.Open(Parallel("par", "one", {Leaf("A"), Leaf("B")}));
  run.Advance();  // B1: 0.4.1's two ticks (the Parallel opens; A and B send)
  const HeldEvent a_result = ProbeResult(*rig.leaves.probes["A"].request);
  const HeldEvent b_result = ProbeResult(*rig.leaves.probes["B"].request);
  run.Arrive(a_result);
  run.Arrive(b_result);
  run.Advance();
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
  EXPECT_EQ(rig.leaves.probes["A"].resumed, 1);
  EXPECT_EQ(rig.leaves.probes["B"].resumed, 0);
  EXPECT_EQ(rig.leaves.probes["B"].ended, 1);
  ASSERT_EQ(rig.observer.finished.size(), 2U);
  EXPECT_EQ(rig.observer.finished[1].attempt.node_instance_id, "B");
  EXPECT_EQ(rig.observer.finished[1].end, LeafEnd::kEnded);
  EXPECT_TRUE(rig.observer.finished[1].ended_by_parent);
  EXPECT_EQ(rig.observer.tick_ends, 3U);
  EXPECT_TRUE(run.Quiescent());
}

// ===========================================================================
// N-027 / N-029: routing of commands and pending events.
// ===========================================================================

// N-027: a node-addressed Command reaches the leaf only when BOTH its attempt
// id and its instance id match; a run-level command (no node) is never the
// tree's. The observer sees all of them.
TEST(CharTreeRouting, ANodeCommandNeedsTheAttemptAndTheInstanceId_N027) {
  TreeRig rig;
  rig.WaitsForCommand("a", true);
  program_engine::Run &run = rig.Open(Leaf("a"));
  run.Advance();
  run.DeliverLocal(NodeCommand("b", 1U));                     // instance id mismatch
  run.DeliverLocal(Command{kRun, std::nullopt, "poke", {}});  // the run's own
  run.DeliverLocal(NodeCommand("a", 2U));                     // attempt id mismatch
  run.Advance();
  EXPECT_EQ(rig.leaves.probes["a"].resumed, 0);
  EXPECT_EQ(rig.observer.events, 3U);
  EXPECT_TRUE(run.Quiescent());
  run.DeliverLocal(NodeCommand("a", 1U));
  run.Advance();
  EXPECT_EQ(rig.leaves.probes["a"].resumed, 1);
}

// N-029 (N-028): every event pending for a leaf is taken in one step, in
// arrival order; a RUNNING step takes the next one; a result finishes the
// leaf and drops the events still pending after it.
// Today_OD470k: OD-470 (k) decided events are kept as state (latest fact per
// subject), not as a per-leaf message queue; this pins today's queue.
// 0.4.2 (OD-470 (au), (aw) N3): the engine keeps no events; the leaf judges
// each at its arrival, in order, and keeps what it judged (here the probe's
// Judge keeps each event, as ScriptedLeaf does).
TEST(CharTreeRouting, EventsPendingAfterALeafsResultAreDropped_N029_Today_OD470k) {
  TreeRig rig;
  rig.SendsAndWaits("a");
  Probe &probe = rig.leaves.probes["a"];
  probe.resume = [&probe](LeafContext &, const RunEvent &event) {
    if (const auto *frame = std::get_if<LinkFrame>(&event);
        frame != nullptr && frame->is_accepted())
      return LeafStep::Running(Wait::ForRequest(*probe.request));
    return LeafStep::Succeeded();
  };
  program_engine::Run &run = rig.Open(Leaf("a"));
  run.Advance();
  ASSERT_TRUE(probe.request.has_value());
  const HeldEvent accepted = AcceptedFrame(*probe.request);
  const HeldEvent result = ProbeResult(*probe.request);
  const HeldEvent fact = RequestFactFrame(*probe.request);
  run.Arrive(accepted);
  run.Arrive(result);
  run.Arrive(fact);
  run.Advance();
  EXPECT_EQ(probe.events, (std::vector<std::string>{"accepted", "result"}));
  EXPECT_EQ(run.tree_end(), TreeEnd::kSucceeded);
}

// N-023: a frame naming no waiting request is dropped (the late answer of an
// ended attempt); a fact naming a request id that is not a safe integer is
// no request's (it routes by its subject, here to nobody).
TEST(CharTreeRouting, AFactWithAnUnsafeRequestIdIsNoRequestsFact_N035) {
  TreeRig rig;
  rig.SendsAndWaits("a");
  Probe &probe = rig.leaves.probes["a"];
  probe.resume = [&probe](LeafContext &, const RunEvent &) { return LeafStep::Running(Wait::ForRequest(*probe.request)); };
  program_engine::Run &run = rig.Open(Leaf("a"));
  run.Advance();
  // Typed link (C5, OD-470 (b)): RequestSubject.request_id is a ulong, so a
  // fact naming a request id that is not an integer cannot be sent: its
  // frame does not build (behaviour row, reported: 0.4.1 routed it to nobody).
  EXPECT_THROW(static_cast<void>(FactFrameOf(
                   LinkId::kExecutionHost, "job",
                   {{"request_id", CanonicalValue(static_cast<double>(probe.request->request_id) + 0.5)}},
                   {{"state", Text("planning")}})),
               link::json_view::ViewError);
  // Another link's result (a refusal: the L2 arm is not the probe's) with
  // the probe's id.
  const HeldEvent other_link = ProbeResult(RequestRef{LinkId::kManager, probe.request->request_id}, false);
  run.Arrive(other_link);
  run.Advance();
  EXPECT_EQ(probe.resumed, 0);
  const HeldEvent fact = RequestFactFrame(*probe.request);
  run.Arrive(fact);
  run.Advance();
  EXPECT_EQ(probe.resumed, 1);
}

// ===========================================================================
// N-033 / N-035: Wait::Or and the named ids.
// ===========================================================================

// OD-470 (aw) N9 (WaitList fixed inline: one fact and one value watch per
// wait, as every node kind makes; a longer list is a defect, asserted): the
// 0.4.1 rows that combined two different facts (f1, f2) and two different
// value watches (5, 3) cannot be made; the union without duplicates is
// pinned within the inline capacity. The request and deadline rows are
// unchanged.
TEST(CharWait, OrIsAUnionWithoutDuplicatesAndKeepsTheEarlierDeadline_N033) {
  const RequestRef r1{LinkId::kExecutionHost, 1U};
  const RequestRef r1_manager{LinkId::kManager, 1U};
  const FactKey f1 = RuleStateFactKey("door");
  const Wait both = Wait::ForRequest(r1)
                        .Or(Wait::ForRequest(r1))
                        .Or(Wait::ForRequest(r1_manager))
                        .Or(Wait::ForFact(f1))
                        .Or(Wait::ForFact(f1))
                        .Or(Wait::ForValue(5U))
                        .Or(Wait::ForValue(5U));
  EXPECT_EQ(both.requests(), (std::vector<RequestRef>{r1, r1_manager}));
  EXPECT_EQ(both.facts(), (std::vector<FactKey>{f1}));            // OD-470 (aw) N9: was {f1, f2}
  EXPECT_EQ(both.values(), (std::vector<std::uint64_t>{5U}));     // OD-470 (aw) N9: was {5, 3}
  EXPECT_FALSE(both.command());
  EXPECT_FALSE(both.deadline().has_value());

  EXPECT_TRUE(Wait::ForRequest(r1).Or(Wait::ForCommand()).command());
  EXPECT_TRUE(Wait::ForCommand().Or(Wait::ForRequest(r1)).command());
  // The earlier deadline is kept, from either side; one side's deadline is kept.
  EXPECT_EQ(Wait::Until(5 * kMs).Or(Wait::Until(3 * kMs)).deadline(), 3 * kMs);
  EXPECT_EQ(Wait::Until(3 * kMs).Or(Wait::Until(5 * kMs)).deadline(), 3 * kMs);
  EXPECT_EQ(Wait::ForCommand().Or(Wait::Until(5 * kMs)).deadline(), 5 * kMs);
  EXPECT_EQ(Wait::Until(5 * kMs).Or(Wait::ForCommand()).deadline(), 5 * kMs);
}

// 0.4.2 (OD-470 (b), C5): 0.4.1's NamedRequestId / NamedRunId over a JSON
// answer are LinkFrame::request_id() / run_id() over the verified frame. A
// subject member is typed (RequestSubject.request_id, RunScopeSubject.
// program_run_id: ulong), so the 0.4.1 inputs that are no unsigned integer
// (-1, 1.5, "3", another member) cannot be sent: their frame does not build
// (behaviour rows, reported). The representable inputs keep 0.4.1's
// expectations.

/// A request-naming fact (F5 `job`) whose subject is `{member: value}`.
[[nodiscard]] HeldEvent FactNaming(const std::string &member, CanonicalValue value) {
  return FactFrameOf(LinkId::kExecutionHost, "job", {{member, std::move(value)}}, {{"state", Text("planning")}});
}

/// F3 `run_scope` whose subject's program_run_id is `run` (a settled scope,
/// fixtures/real_producers/l1/run_scope_settled.json's shape).
[[nodiscard]] HeldEvent RunScopeNaming(CanonicalValue run) {
  const CanonicalValue scope = Obj({{"all_groups_held", Flag(false)},
                                    {"claim_generation", Int(1)},
                                    {"faulted_node_indices", Arr({})},
                                    {"frozen", Text("none")},
                                    {"frozen_by", CanonicalValue()},
                                    {"group_release_block_reasons", Arr({})},
                                    {"held_node_indices", Arr({})},
                                    {"hold_revision", Int(1)},
                                    {"program_held_nodes", Arr({})},
                                    {"program_run_id", Int(7)},
                                    {"ready_node_indices", Arr({})},
                                    {"rule_id", CanonicalValue()},
                                    {"schema_version", Text("manyforge.program_execution_scope.v4")},
                                    {"selection_release_block_reason", CanonicalValue()},
                                    {"stopped_by", CanonicalValue()},
                                    {"stopping_node_indices", Arr({})}});
  return FactFrameOf(LinkId::kExecutionHost, "run_scope", {{"program_run_id", std::move(run)}},
                     {{"last_stop_event_id", CanonicalValue()},
                      {"program_run_hold", CanonicalValue()},
                      {"scope", scope},
                      {"stop_progress_sequence", Int(0)}});
}

TEST(CharWait, NamedRequestIdIsTheAnswersIdOrASafeIntegerSubjectMember_N035) {
  const auto request_id = [](const HeldEvent &held) { return held.frame().request_id(); };
  const auto run_id = [](const HeldEvent &held) { return held.frame().run_id(); };
  // An answer's id is taken as it is.
  EXPECT_EQ(request_id(AcceptedFrame(RequestRef{LinkId::kExecutionHost, 0U})), 0U);
  EXPECT_EQ(request_id(ProbeResult(RequestRef{LinkId::kExecutionHost, 42U})), 42U);

  EXPECT_EQ(request_id(FactNaming("request_id", IntegerValue(3))), 3U);
  EXPECT_EQ(request_id(FactNaming("request_id", IntegerValue(9'007'199'254'740'991))),
            9'007'199'254'740'991ULL);
  // OD-505 (73) R6: the typed reading is kept: 0 and 2^53 are read as the
  // ids they are (0.4.1's zero and safe-integer checks were JSON-number
  // artifacts). The engine mints request ids from 1, so a fact naming 0 or
  // 2^53 matches no route: NoRouteForAnUnusedRequestOrRunId_N035.
  EXPECT_EQ(request_id(FactNaming("request_id", IntegerValue(0))), 0U);
  EXPECT_EQ(request_id(FactNaming("request_id", CanonicalValue(9'007'199'254'740'992.0))), 9'007'199'254'740'992ULL);
  // Not sendable on the typed link (behaviour rows).
  EXPECT_THROW(static_cast<void>(FactNaming("request_id", IntegerValue(-1))), link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(FactNaming("request_id", CanonicalValue(1.5))), link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(FactNaming("request_id", CanonicalValue(std::string("3")))),
               link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(FactNaming("operation_id", IntegerValue(3))), link::json_view::ViewError);

  EXPECT_EQ(run_id(RunScopeNaming(IntegerValue(7))), RunId{7});
  EXPECT_EQ(run_id(RunScopeNaming(IntegerValue(0))), RunId{0});  // OD-505 (73) R6: no run 0 is ever opened
  // Not sendable on the typed link (behaviour rows).
  EXPECT_THROW(static_cast<void>(RunScopeNaming(CanonicalValue(7.25))), link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(RunScopeNaming(CanonicalValue(std::string("7")))), link::json_view::ViewError);
  const HeldEvent other = FactFrameOf(LinkId::kExecutionHost, "rule_state",
                                      {{"rule_id", CanonicalValue(std::string("door"))}}, {{"installed", Flag(true)}});
  EXPECT_FALSE(run_id(other).has_value());
}

/// The loop's client: the run facts the loop routed to no open run.
class UnroutedRunFacts final : public LoopClient {
 public:
  void OnOperatorCommand(OperatorCommand) override {}
  void OnUnroutedRunFact(const RunId run, const LinkFrame &) override { runs.push_back(run); }
  std::vector<RunId> runs;
};

// OD-505 (73) R6: the no-route outcome. A fact naming request 0 or 2^53 (no
// request the engine minted) names no outstanding request: the link rules
// refuse it (EventLoop::Admit, so its port closes the link), and handed on
// regardless it reaches no waiter (event_loop.cpp Route: no route for the
// id). A run_scope naming run 0 reaches no run (only the loop's client, as
// any fact of a run not open).
TEST(CharTreeRouting, NoRouteForAnUnusedRequestOrRunId_N035) {
  Engine engine;
  UnroutedRunFacts client;
  engine.loop.SetClient(client);
  engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  engine.Open(1U, Leaf("a"));
  engine.Settle();
  ASSERT_EQ(engine.host.sent.size(), 1U);
  ASSERT_NE(engine.host.sent.front().request_id, 0U);
  const auto resumes = [&engine] {
    return std::count(engine.journal.begin(), engine.journal.end(), std::string("resume:a"));
  };
  for (const auto &id : {IntegerValue(0), CanonicalValue(9'007'199'254'740'992.0)}) {
    const HeldEvent fact = FactNaming("request_id", id);
    EXPECT_EQ(engine.loop.Admit(fact.frame()),
              std::optional<LinkBreach>(LinkBreach{"job", manyforge::link::ProblemKind::stale}));
    engine.loop.Arrive(fact.frame());
    engine.Settle();
  }
  EXPECT_EQ(resumes(), 0);
  Deliver(engine.loop, RunScopeNaming(IntegerValue(0)));
  engine.Settle();
  EXPECT_EQ(client.runs, (std::vector<RunId>{RunId{0}}));
  EXPECT_EQ(resumes(), 0);
  // The leaf's own request still reaches it.
  engine.Answer(engine.host.sent.front().request_id);
  engine.Settle();
  EXPECT_EQ(resumes(), 1);
}

// ===========================================================================
// N-036: OnRequestSent only for a request the link took.
// ===========================================================================

TEST(CharTreeRouting, OnRequestSentOnlyForARequestTheLinkTook_N036) {
  {
    TreeRig rig;
    rig.SendsAndWaits("a");
    rig.services.refusal = TypedError::Make("engine_link_capacity_exceeded");
    program_engine::Run &run = rig.Open(Leaf("a"));
    run.Advance();
    EXPECT_TRUE(rig.observer.sent.empty());
    ASSERT_EQ(rig.observer.finished.size(), 1U);
    EXPECT_EQ(rig.observer.finished[0].end, LeafEnd::kFailed);
    EXPECT_EQ(rig.observer.finished[0].code, "engine_link_capacity_exceeded");
    EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  }
  {
    TreeRig rig;
    rig.SendsAndWaits("a");
    program_engine::Run &run = rig.Open(Leaf("a"));
    run.Advance();
    ASSERT_EQ(rig.observer.sent.size(), 1U);
    EXPECT_EQ(rig.observer.sent[0].attempt, (NodeAttempt{kRun, "a", 1U}));
    EXPECT_EQ(rig.observer.sent[0].request, *rig.leaves.probes["a"].request);
    EXPECT_EQ(rig.observer.sent[0].command, "clear_outside_change");  // the probe's typed request (0.4.1: "probe_command")
    EXPECT_EQ(rig.observer.sent[0].element, (CanonicalValue::Object{{"kind", CanonicalValue("io")}}));
  }
}

// ===========================================================================
// N-038: the run's destructor resets the node actions first.
// ===========================================================================

// OD-470 (m) M5: 0.4.1's VisitNodes is replaced by image() and View (the run
// owner's walk); the action's end still reads every node of the whole run.
TEST(CharTreeLifetime, TheRunsDestructorEndsTheActionsWhileTheRunIsWhole_N038) {
  TreeRig rig;
  rig.WaitsForCommand("a");
  program_engine::Run &run = rig.Open(Sequence("root", {Leaf("a")}));
  run.Advance();  // B1: 0.4.1's two ticks
  ASSERT_EQ(rig.leaves.probes["a"].entered, 1);
  program_engine::Run *whole = rig.run.get();
  int visited = -1;
  rig.leaves.probes["a"].destroyed = [whole, &visited]() {
    visited = 0;
    const RunImage &image = whole->image();
    for (NodeIndex node = 0U; node < image.size(); ++node) {
      static_cast<void>(whole->View(node));
      ++visited;
    }
  };
  rig.run.reset();
  EXPECT_EQ(visited, 2);
}

// ===========================================================================
// N-067 / N-069: parked outcomes.
// ===========================================================================

// N-069: SetParkedOutcome is false when no branch is parked at that leaf;
// kAsRecorded keeps the recorded result. N-067: a branch unparked at
// kPropagate whose leaf's result is still held parks again at its step; once
// released it carries the recorded failure up.
TEST(CharTreeHolds, AsRecordedKeepsTheResultAndAStillHeldResultParksAgain_N067_N069) {
  TreeRig rig;
  ResultHolds holds;
  holds.held_results.insert("A");
  rig.holds = &holds;
  rig.leaves.probes["A"].enter = [](LeafContext &) {
    return LeafStep::Failed(TypedError::Make("probe_failed"));
  };
  program_engine::Run &run = rig.Open(Sequence("root", {Leaf("A")}));
  run.Advance();
  ASSERT_EQ(rig.observer.finished.size(), 1U);
  EXPECT_FALSE(run.tree_end().has_value());
  EXPECT_FALSE(run.SetParkedOutcome("nobody", ParkedOutcome::kFailed));
  EXPECT_FALSE(run.SetParkedOutcome("root", ParkedOutcome::kFailed));  // only a leaf parks
  EXPECT_TRUE(run.SetParkedOutcome("A", ParkedOutcome::kAsRecorded));
  run.HoldsChanged();
  EXPECT_FALSE(run.Quiescent());
  run.Advance();
  EXPECT_FALSE(run.tree_end().has_value());  // parked again
  EXPECT_TRUE(run.Quiescent());
  holds.held_results.clear();
  run.HoldsChanged();
  run.Advance();
  EXPECT_EQ(run.tree_end(), TreeEnd::kFailed);
  EXPECT_EQ(rig.leaves.probes["A"].entered, 1);
}

// ===========================================================================
// Tier 3: Run::Open refusals (N-001, N-003, N-005, N-006, N-008, N-009, N-010).
// ===========================================================================

[[nodiscard]] TypedError Refused(RunSetup setup) {
  FakeClock clock;
  FakeServices services;
  auto opened = Run::Open(std::move(setup), clock, services);
  if (!std::holds_alternative<TypedError>(opened)) {
    ADD_FAILURE() << "the run was opened";
    return {};
  }
  return std::get<TypedError>(std::move(opened));
}

[[nodiscard]] TypedError RefusedTree(NodeSpec root, ParameterResolver *parameters = nullptr) {
  TreeRig rig;
  RunSetup setup = rig.Setup(std::move(root));
  setup.parameters = parameters;
  return Refused(std::move(setup));
}

void ExpectCapture(const TypedError &error, const std::optional<std::string> &node, const ErrorReason reason,
                   const std::optional<std::pair<std::string_view, ProblemKind>> problem = std::nullopt) {
  EXPECT_EQ(error.code(), codes::kProgramCaptureResolutionFailed);
  EXPECT_EQ(error.reason(), std::optional<ErrorReason>(reason));
  // The whole details: {node_instance_id (null when none), problem}.
  const auto *details = error.error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  std::string_view node_instance_id;
  if (const auto *member = details->node_instance_id(); member != nullptr && member->value() != nullptr)
    node_instance_id = member->value()->string_view();
  EXPECT_EQ(node_instance_id, node.has_value() ? std::string_view(*node) : std::string_view());
  if (problem.has_value()) {
    ASSERT_NE(details->problem(), nullptr);
    EXPECT_EQ(details->problem()->path()->string_view(), problem->first);
    EXPECT_EQ(details->problem()->problem(), problem->second);
  } else {
    EXPECT_EQ(details->problem(), nullptr);
  }
}

TEST(CharRunOpen, ARunWithoutLeafActionsIsRefused_N001) {
  TreeRig rig;
  RunSetup setup = rig.Setup(Leaf("a"));
  setup.leaves = nullptr;
  ExpectCapture(Refused(std::move(setup)), std::nullopt, ErrorReason::leaf_factory_missing);
}

TEST(CharRunOpen, AMinimumBackgroundCycleOutsideOneMsToOneSIsRefused) {
  for (const Nanoseconds cycle : {kMillisecond - 1, kSecond + 1}) {
    TreeRig rig;
    RunSetup setup = rig.Setup(Leaf("a"));
    setup.minimum_background_cycle = cycle;
    ExpectCapture(Refused(std::move(setup)), std::nullopt, ErrorReason::minimum_background_cycle_invalid);
  }
}

TEST(CharRunOpen, ANodeWithoutAnInstanceIdIsRefused_N003) {
  ExpectCapture(RefusedTree(Sequence("root", {Leaf("")})), std::nullopt, ErrorReason::node_instance_id_missing);
  ExpectCapture(RefusedTree(Sequence("root", {Leaf("a"), Leaf("a")})), "a",
                ErrorReason::node_instance_id_duplicate);
}

TEST(CharRunOpen, ChildrenCountsAreChecked_N005_N006) {
  NodeSpec leaf = Leaf("a");
  leaf.children.push_back(Leaf("b"));
  ExpectCapture(RefusedTree(leaf), "a", ErrorReason::children_count,
                std::pair<std::string_view, ProblemKind>{"children", ProblemKind::cardinality});
  for (const NodeKind kind : {NodeKind::kInverter, NodeKind::kRepeat, NodeKind::kRetry}) {
    const std::optional<CanonicalValue> count =
        kind == NodeKind::kInverter ? std::nullopt : std::optional<CanonicalValue>(CanonicalValue(1.0));
    ExpectCapture(RefusedTree(Composite("d", kind, {Leaf("a"), Leaf("b")}, count)), "d",
                  ErrorReason::children_count,
                  std::pair<std::string_view, ProblemKind>{"children", ProblemKind::cardinality});
    ExpectCapture(RefusedTree(Composite("d", kind, {}, count)), "d", ErrorReason::children_count,
                  std::pair<std::string_view, ProblemKind>{"children", ProblemKind::cardinality});
  }
  for (const NodeKind kind : {NodeKind::kSequence, NodeKind::kFallback}) {
    ExpectCapture(RefusedTree(Composite("c", kind, {})), "c", ErrorReason::children_count,
                  std::pair<std::string_view, ProblemKind>{"children", ProblemKind::cardinality});
  }
  ExpectCapture(RefusedTree(Parallel("p", "all", {})), "p", ErrorReason::children_count,
                std::pair<std::string_view, ProblemKind>{"children", ProblemKind::cardinality});
}

TEST(CharRunOpen, AFixedParameterOnAKindWithoutOneIsRefused_N008) {
  const std::pair<std::string_view, ProblemKind> problem{"fixed_parameter", ProblemKind::not_allowed};
  ExpectCapture(RefusedTree(Composite("s", NodeKind::kSequence, {Leaf("a")}, CanonicalValue(1.0))), "s",
                ErrorReason::parameter_not_accepted, problem);
  ExpectCapture(RefusedTree(Composite("f", NodeKind::kFallback, {Leaf("a")}, CanonicalValue(1.0))), "f",
                ErrorReason::parameter_not_accepted, problem);
  ExpectCapture(RefusedTree(Composite("i", NodeKind::kInverter, {Leaf("a")}, CanonicalValue(1.0))), "i",
                ErrorReason::parameter_not_accepted, problem);
  NodeSpec leaf = Leaf("a");
  leaf.fixed_parameter = CanonicalValue(1.0);
  ExpectCapture(RefusedTree(leaf), "a", ErrorReason::parameter_not_accepted, problem);
}

TEST(CharRunOpen, AFixedParallelPolicyMustBeAllOrOne_N009) {
  for (const CanonicalValue &policy : {CanonicalValue(std::string("some")), CanonicalValue(1.0)}) {
    ExpectCapture(RefusedTree(Composite("p", NodeKind::kParallel, {Leaf("a")}, policy)), "p",
                  ErrorReason::parameter_invalid,
                  std::pair<std::string_view, ProblemKind>{"success_policy", ProblemKind::invalid_value});
  }
}

TEST(CharRunOpen, AFixedLoopCountMustBeAnInteger_N010) {
  ExpectCapture(RefusedTree(Composite("r", NodeKind::kRepeat, {Leaf("a")}, CanonicalValue(1.5))), "r",
                ErrorReason::parameter_invalid,
                std::pair<std::string_view, ProblemKind>{"num_cycles", ProblemKind::wrong_type});
  ExpectCapture(RefusedTree(Composite("r", NodeKind::kRetry, {Leaf("a")}, CanonicalValue(std::string("3")))), "r",
                ErrorReason::parameter_invalid,
                std::pair<std::string_view, ProblemKind>{"num_attempts", ProblemKind::wrong_type});
  ExpectCapture(RefusedTree(Composite("r", NodeKind::kRepeat, {Leaf("a")}, CanonicalValue(2e15))), "r",
                ErrorReason::parameter_invalid,
                std::pair<std::string_view, ProblemKind>{"num_cycles", ProblemKind::wrong_type});
  ExpectCapture(RefusedTree(Composite("r", NodeKind::kRepeat, {Leaf("a")}, CanonicalValue(-2.0))), "r",
                ErrorReason::parameter_invalid,
                std::pair<std::string_view, ProblemKind>{"num_cycles", ProblemKind::out_of_range});
}

TEST(CharRunOpen, AParameterResolvedPerAttemptNeedsAResolver) {
  ExpectCapture(RefusedTree(Composite("r", NodeKind::kRepeat, {Leaf("a")})), "r",
                ErrorReason::parameter_resolver_missing,
                std::pair<std::string_view, ProblemKind>{"num_cycles", ProblemKind::missing});
  ExpectCapture(RefusedTree(Composite("p", NodeKind::kParallel, {Leaf("a")})), "p",
                ErrorReason::parameter_resolver_missing,
                std::pair<std::string_view, ProblemKind>{"success_policy", ProblemKind::missing});
}

}  // namespace
}  // namespace manyforge::program_engine::test
