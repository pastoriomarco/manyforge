// OD-470 (aw), (au), (m); policy rule 9 (C2, C14): the engine's arrival path
// in steady state.
//
// - An arriving answer, a request-named fact, an engine-wide fact and a
//   run-scoped fact, routed, judged by the waiting leaf and acted on in the
//   arrival's turn, allocate nothing once the run is open and warm (the
//   global operator new is replaced in this binary and counted on the test's
//   thread; the frame is decoded before the count: decode is the link's).
// - Handling an engine-wide fact costs the same for 2, 202 and 2,002 nodes.
// - (au): during a Halt every row is judged at its arrival (nothing kept by
//   the engine, nothing grows) and acted on at Execute.
// - N4: only declared subjects are kept (B4); a row that says the subject is
//   gone makes it absent.
// - N5: owner requests beyond the fixed owner routes are refused, typed
//   (OD-470 (bo), C3); every sent one is answered.
// - (m) M5: the run reports the nodes whose view changed.

#include "node_action_test_support.hpp"
#include "owner_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;

}  // namespace

// Out of line as well (as test_od505_latch.cpp): inlined, GCC pairs this
// `new` with the caller's sized delete (-Wmismatched-new-delete).
[[gnu::noinline]] void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
void *operator new[](const std::size_t size) { return operator new(size); }
// Out of line: inlined into a caller, GCC pairs the free with the caller's
// `new` (-Wmismatched-new-delete).
[[gnu::noinline]] void operator delete(void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void *block, std::size_t) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block, std::size_t) noexcept { std::free(block); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
[[gnu::noinline]] void *operator new[](const std::size_t size, const std::nothrow_t &tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void *block, const std::nothrow_t &) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void *block, const std::nothrow_t &) noexcept { operator delete(block); }

namespace manyforge::program_engine {
namespace {

using test::HeldEvent;

/// Counts the allocations made on this thread while it lives.
class Counting {
 public:
  Counting() : start_(g_allocations.load()) { g_counting = true; }
  ~Counting() { g_counting = false; }
  [[nodiscard]] std::size_t made() const { return g_allocations.load() - start_; }

 private:
  std::size_t start_;
};

class StillClock final : public MonotonicClock {
 public:
  [[nodiscard]] Nanoseconds Now() const noexcept override { return now; }
  Nanoseconds now{1'000 * kSecond};
};

class NoLog final : public LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

/// Assigns ids and keeps nothing (a sender that allocates would be counted).
class IdSender final : public RequestSender {
 public:
  std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &, std::optional<RunId>,
                                               const link::NodeAddressIn *) override {
    return next++;
  }
  void SendRunCapacity(RunId, std::uint32_t, bool) override {}
  std::uint64_t next{1U};
};

/// The probe's request: one Manager read (its result an empty cell latch).
[[nodiscard]] OutgoingRequest ProbeRequest() {
  static const link::ManagerCellLatchCommandIn kBody{};
  OutgoingRequest request;
  request.frame = OutgoingRequest::L2{{}, {link::L2Request::manager_cell_latch, &kBody}};
  return request;
}

/// What a probe leaf waits for, again after each act.
struct Probe {
  enum class Mode { kFact, kRequests, kCommand, kCommandOnce };
  Mode mode{Mode::kFact};
  FactKey fact;
  /// kRequests: how many requests it sends and waits for at once; the next
  /// ones once each has its result.
  int requests{1};
  int judged{0};
  int acted{0};
  std::vector<double> values;  // reserved by the test
  std::vector<RequestRef> sent;  // reserved by the test
};

/// Judges without allocating: it counts and keeps the number a fact carries.
class ProbeLeaf final : public LeafAction {
 public:
  explicit ProbeLeaf(Probe &probe) : probe_(probe) {}
  LeafStep Enter(LeafContext &context) override { return Next(context); }
  bool Judge(LeafContext &, const RunEvent &event) override {
    ++probe_.judged;
    if (const auto *frame = std::get_if<LinkFrame>(&event)) {
      // The number the fact carries: a rule row's `sequence`, a run scope's
      // `stop_progress_sequence` (the typed fact, read in place).
      std::optional<double> value;
      if (const link::L1FactFrame *fact = frame->l1_fact()) {
        if (const auto *rule = fact->fact_as_rule_state(); rule != nullptr && rule->value()->sequence().has_value())
          value = static_cast<double>(*rule->value()->sequence());
        else if (const auto *scope = fact->fact_as_run_scope())
          value = static_cast<double>(scope->value()->stop_progress_sequence());
      }
      if (value.has_value() && probe_.values.size() < probe_.values.capacity())
        probe_.values.push_back(*value);
      if (frame->is_result())
        ++results_;
    }
    return true;
  }
  LeafStep Act(LeafContext &context) override {
    ++probe_.acted;
    switch (probe_.mode) {
      case Probe::Mode::kCommandOnce:
        return LeafStep::Succeeded();
      case Probe::Mode::kRequests:
        if (results_ >= outstanding_)
          return Next(context);
        return LeafStep::Running(*wait_);
      default:
        return Next(context);
    }
  }
  EndResult End(LeafContext &) override { return EndResult::Ended(); }

 private:
  LeafStep Next(LeafContext &context) {
    switch (probe_.mode) {
      case Probe::Mode::kFact:
        return LeafStep::Running(Wait::ForFact(probe_.fact));
      case Probe::Mode::kCommand:
      case Probe::Mode::kCommandOnce:
        return LeafStep::Running(Wait::ForCommand());
      case Probe::Mode::kRequests:
        break;
    }
    wait_.reset();
    for (int i = 0; i < probe_.requests; ++i) {
      auto sent = context.Send(ProbeRequest());
      const RequestRef ref = std::get<RequestRef>(sent);
      if (probe_.sent.size() < probe_.sent.capacity())
        probe_.sent.push_back(ref);
      wait_ = wait_.has_value() ? wait_->Or(Wait::ForRequest(ref)) : Wait::ForRequest(ref);
    }
    outstanding_ = probe_.requests;
    results_ = 0;
    return LeafStep::Running(*wait_);
  }

  Probe &probe_;
  std::optional<Wait> wait_;
  int outstanding_{0};
  int results_{0};
};

class Probes final : public LeafFactory {
 public:
  std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(const NodeSpec &leaf,
                                                                    const NodeAttempt &) override {
    return std::unique_ptr<LeafAction>(std::make_unique<ProbeLeaf>(probes[leaf.node_instance_id]));
  }
  std::map<std::string, Probe> probes;
};

[[nodiscard]] NodeSpec Leaf(std::string id) {
  NodeSpec node;
  node.node_instance_id = std::move(id);
  node.node_id = "probe";
  return node;
}

[[nodiscard]] NodeSpec Composite(std::string id, const NodeKind kind, std::vector<NodeSpec> children,
                                 std::optional<CanonicalValue> parameter = std::nullopt) {
  NodeSpec node;
  node.node_instance_id = std::move(id);
  node.node_id = "composite";
  node.kind = kind;
  node.fixed_parameter = std::move(parameter);
  node.children = std::move(children);
  return node;
}

[[nodiscard]] FactKey RuleKey(const std::string &rule) { return RuleStateFactKey(rule); }

[[nodiscard]] SubjectDeclaration Rule(const std::string &rule) {
  SubjectDeclaration declaration;
  declaration.fact = link::L1Fact::rule_state;
  declaration.first = rule;
  return declaration;
}

/// F6 of `rule` with `sequence` (its number); `installed` false: the rule
/// is gone (the subject absent).
[[nodiscard]] HeldEvent RuleRow(const std::string &rule, const std::uint64_t sequence, const bool installed = true) {
  return test::FactFrameOf(LinkId::kExecutionHost, "rule_state", {{"rule_id", test::Text(rule)}},
                           {{"installed", test::Flag(installed)},
                            {"sequence", test::Int(static_cast<std::int64_t>(sequence))}});
}

/// The probe request's result (its empty cell latch).
[[nodiscard]] HeldEvent ResultOf(const RequestRef ref) {
  return test::ResultFrame(ref.link, ref.request_id, "manager_cell_latch",
                           {{"read", test::Text("cell_latch")},
                            {"value", test::Obj({{"causes", test::Arr({})}, {"latched", test::Flag(false)}})}});
}

/// `frame` through the link rules, then its arrival (a port's read step).
void Arrive(EventLoop &loop, const HeldEvent &frame) {
  if (const auto broken = loop.Admit(frame.frame()); broken.has_value()) {
    ADD_FAILURE() << broken->path << " " << link::EnumNameProblemKind(broken->problem);
    return;
  }
  loop.Arrive(frame.frame());
}

struct Rig {
  explicit Rig(std::vector<SubjectDeclaration> subjects = {}) : loop(clock, log) {
    loop.AttachLink(LinkId::kManager, sender);
    loop.DeclareSubjects(subjects);
  }

  Run &Open(NodeSpec root, const RunId id = 7U) {
    RunSetup setup;
    setup.program_run_id = id;
    setup.root = std::move(root);
    setup.leaves = &leaves;
    auto opened = loop.OpenRun(std::move(setup));
    if (std::holds_alternative<TypedError>(opened)) {
      ADD_FAILURE() << std::get<TypedError>(opened).code();
      std::abort();
    }
    return *std::get<Run *>(opened);
  }
  void Settle() {
    for (int turns = 0; loop.Turn(); ++turns)
      ASSERT_LT(turns, 1'000'000);
  }
  void PostRule(const std::string &rule, const std::uint64_t sequence, const bool installed = true) {
    Arrive(loop, RuleRow(rule, sequence, installed));
  }
  void Answer(const RequestRef ref) { Arrive(loop, ResultOf(ref)); }
  void Poke(const RunId run, const std::string &node, const std::uint64_t attempt) {
    loop.FindRun(run)->DeliverLocal(Command{run, NodeAddress{node, attempt}, "poke", {}});
    Settle();
  }

  StillClock clock;
  NoLog log;
  EventLoop loop;
  IdSender sender;
  Probes leaves;
};

// ===========================================================================
// C2 / C14: no allocation per arrival in steady state (the whole reaction:
// routing, judging, acting, the next request).
// ===========================================================================

TEST(RunAllocations, AnEngineWideFactToAWaitingLeafAllocatesNothing) {
  Rig rig({Rule("door")});
  Probe &probe = rig.leaves.probes["w"];
  probe.fact = RuleKey("door");
  probe.values.reserve(2'000U);
  rig.Open(Composite("root", NodeKind::kSequence, {Leaf("w")}));
  rig.Settle();
  for (int warm = 0; warm < 8; ++warm)
    rig.PostRule("door", warm);
  std::size_t made = 0U;
  for (int n = 0; n < 1'000; ++n) {
    const HeldEvent row = RuleRow("door", static_cast<std::uint64_t>(n));  // decoded before the count
    const Counting counting;
    Arrive(rig.loop, row);
    made += counting.made();
  }
  EXPECT_EQ(made, 0U);
  EXPECT_EQ(probe.acted, 1'008);
}

TEST(RunAllocations, AnAnswerThatSendsTheNextRequestAllocatesNothing) {
  Rig rig;
  Probe &probe = rig.leaves.probes["s"];
  probe.mode = Probe::Mode::kRequests;
  probe.sent.reserve(2'000U);
  rig.Open(Composite("root", NodeKind::kSequence, {Leaf("s")}));
  rig.Settle();
  for (int warm = 0; warm < 8; ++warm)
    rig.Answer(probe.sent.back());
  std::size_t made = 0U;
  for (int n = 0; n < 1'000; ++n) {
    const HeldEvent answer = ResultOf(probe.sent.back());  // decoded before the count
    const Counting counting;
    Arrive(rig.loop, answer);
    made += counting.made();
  }
  EXPECT_EQ(made, 0U);
  EXPECT_EQ(probe.acted, 1'008);
  EXPECT_EQ(probe.sent.size(), 1'009U);  // each answer sent the next request at once
}

TEST(RunAllocations, AFactNamingTheRunToAWaitingLeafAllocatesNothing) {
  Rig rig;
  Probe &probe = rig.leaves.probes["w"];
  probe.fact = RunScopeFactKey(7U);
  rig.Open(Composite("root", NodeKind::kSequence, {Leaf("w")}));
  rig.Settle();
  // F3 of run 7 (its every member; the number it carries: its progress).
  const auto row = [](const int value) {
    using test::Arr;
    using test::Flag;
    using test::Int;
    using test::Obj;
    using test::Text;
    return test::FactFrameOf(
        LinkId::kExecutionHost, "run_scope", {{"program_run_id", Int(7)}},
        {{"last_stop_event_id", CanonicalValue(nullptr)},
         {"program_run_hold", CanonicalValue(nullptr)},
         {"scope", Obj({{"all_groups_held", Flag(false)}, {"claim_generation", Int(1)},
                        {"faulted_node_indices", Arr({})}, {"frozen", Text("none")},
                        {"frozen_by", CanonicalValue(nullptr)}, {"group_release_block_reasons", Arr({})},
                        {"held_node_indices", Arr({})}, {"hold_revision", Int(value)},
                        {"program_held_nodes", Arr({})}, {"program_run_id", Int(7)},
                        {"ready_node_indices", Arr({})}, {"rule_id", CanonicalValue(nullptr)},
                        {"schema_version", Text("manyforge.program_execution_scope.v4")},
                        {"selection_release_block_reason", CanonicalValue(nullptr)},
                        {"stopped_by", CanonicalValue(nullptr)}, {"stopping_node_indices", Arr({})}})},
         {"stop_progress_sequence", Int(value)}});
  };
  for (int warm = 0; warm < 8; ++warm)
    Arrive(rig.loop, row(warm));
  std::size_t made = 0U;
  for (int n = 0; n < 1'000; ++n) {
    const HeldEvent frame = row(n);  // decoded before the count
    const Counting counting;
    Arrive(rig.loop, frame);
    made += counting.made();
  }
  EXPECT_EQ(made, 0U);
  EXPECT_EQ(probe.acted, 1'008);
  ASSERT_NE(rig.loop.FindRun(7U)->LatestRunFact(probe.fact), nullptr);
}

// ===========================================================================
// Tree-size independence of an arrival (2, 202, 2,002 nodes).
// ===========================================================================

/// The median time to handle one fact of `door` (routed, judged, acted on),
/// in a Parallel of `nodes` - 1 leaves each waiting for its own rule.
[[nodiscard]] double MedianFactNanoseconds(const std::size_t nodes) {
  std::vector<SubjectDeclaration> rules;
  for (std::size_t i = 0U; i + 1U < nodes; ++i)
    rules.push_back(Rule(i == 0U ? std::string("door") : "rule" + std::to_string(i)));
  Rig rig(std::move(rules));
  std::vector<NodeSpec> children;
  for (std::size_t i = 0U; i + 1U < nodes; ++i) {
    const std::string id = "w" + std::to_string(i);
    rig.leaves.probes[id].fact = RuleKey(i == 0U ? std::string("door") : "rule" + std::to_string(i));
    children.push_back(Leaf(id));
  }
  rig.Open(Composite("p", NodeKind::kParallel, std::move(children), CanonicalValue("all")));
  rig.Settle();
  std::vector<double> samples;
  samples.reserve(2'000U);
  for (int n = 0; n < 2'100; ++n) {
    const HeldEvent row = RuleRow("door", static_cast<std::uint64_t>(n));
    const auto start = std::chrono::steady_clock::now();
    Arrive(rig.loop, row);
    const auto took = std::chrono::steady_clock::now() - start;
    if (n >= 100)
      samples.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count()));
  }
  EXPECT_EQ(rig.leaves.probes["w0"].acted, 2'100);
  EXPECT_EQ(rig.leaves.probes["w1"].acted, 0);
  std::nth_element(samples.begin(), samples.begin() + samples.size() / 2U, samples.end());
  return samples[samples.size() / 2U];
}

TEST(RunAllocations, AnArrivalCostsTheSameFor2And202And2002Nodes) {
  const double two = MedianFactNanoseconds(2U);
  const double small = MedianFactNanoseconds(202U);
  const double large = MedianFactNanoseconds(2'002U);
  // Policy rule 9 / N-INDEPENDENT-REACTION §4: p50(2,002) <= p50(2) + 1 us
  // (with a margin for a loaded machine; a walk over the tree per arrival
  // costs microseconds at 2,002 nodes).
  EXPECT_LE(small, 1.25 * two + 1'000.0) << "2: " << two << " ns, 202: " << small << " ns";
  EXPECT_LE(large, 1.25 * two + 1'000.0) << "2: " << two << " ns, 2002: " << large << " ns";
}

// ===========================================================================
// OD-470 (au): every row is judged at its arrival; nothing grows in a Halt.
// ===========================================================================

TEST(RunAllocations, AHaltJudgesEveryRowAtArrivalAndExecuteActsOnce_OD470au) {
  Rig rig({Rule("door")});
  Probe &probe = rig.leaves.probes["w"];
  probe.fact = RuleKey("door");
  probe.values.reserve(2'000U);
  program_engine::Run &run = rig.Open(Composite("root", NodeKind::kSequence, {Leaf("w")}));
  rig.Settle();
  rig.PostRule("door", 5'000U);  // (the sequence is unsigned: a value outside the counted ones)
  ASSERT_EQ(probe.acted, 1);
  run.SetHalted(true);
  std::size_t made = 0U;
  for (int n = 0; n < 1'000; ++n) {
    const HeldEvent row = RuleRow("door", static_cast<std::uint64_t>(n));
    const Counting counting;
    Arrive(rig.loop, row);
    made += counting.made();
  }
  EXPECT_EQ(made, 0U);  // nothing is stored or grows during the Halt
  EXPECT_EQ(probe.judged, 1'001);  // every row judged, none coalesced
  EXPECT_EQ(probe.acted, 1);       // no effect while halted
  ASSERT_EQ(probe.values.size(), 1'001U);
  EXPECT_EQ(probe.values[1], 0.0);
  EXPECT_EQ(probe.values.back(), 999.0);
  run.SetHalted(false);
  rig.Settle();
  EXPECT_EQ(probe.acted, 2);  // one act on what was judged
}

TEST(RunAllocations, EveryCommandJudgedDuringAHaltIsActedOnAtExecute_OD470au) {
  Rig rig;
  Probe &probe = rig.leaves.probes["c"];
  probe.mode = Probe::Mode::kCommand;
  program_engine::Run &run = rig.Open(Composite("root", NodeKind::kSequence, {Leaf("c")}));
  rig.Settle();
  run.SetHalted(true);
  for (int n = 0; n < 200; ++n)
    run.DeliverLocal(Command{7U, NodeAddress{"c", 1U}, "poke", {}});
  rig.Settle();
  EXPECT_EQ(probe.judged, 200);
  EXPECT_EQ(probe.acted, 0);
  run.SetHalted(false);
  rig.Settle();
  EXPECT_EQ(probe.acted, 1);
}

// ===========================================================================
// C2 / policy 9 through the real node kinds (ActionBase): judging a row, a
// result, a status or an answer while the tree is not scheduled allocates
// nothing (an event the leaf alone receives is moved in; a shared one is
// judged into the kind's own state). Acting is not counted here.
// ===========================================================================

[[nodiscard]] CanonicalValue::Object MotionParameters() {
  using test::Num;
  using test::Obj;
  using test::Target;
  using test::Text;
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", test::Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// The Kernel's recovery assessment (shared.fbs RecoveryAssessment), every
/// member spelled out (the strict typed view). The closed RecoveryClass has
/// no `planning_failed`: `failed_validation`, a class other than a Stop's,
/// stands for it.
[[nodiscard]] CanonicalValue RecoveryAssessmentOf(const std::string &recovery_class, const std::string &status,
                                                  const bool eligible_close, const std::string &execution_state) {
  using test::Arr;
  using test::Flag;
  using test::Int;
  using test::Obj;
  using test::Text;
  return Obj({{"allowed_actions", Arr({Text("close_operation")})}, {"assessed_at_ns", Int(0)},
              {"assessment_revision", Int(1)}, {"backend_stop_confirmed", Flag(false)},
              {"containing_stage_id", Text("")}, {"control_command_epoch", Int(1)},
              {"eligible_close", Flag(eligible_close)}, {"evidence_refs", Arr({})}, {"execution_id", Int(9)},
              {"execution_state", Text(execution_state)}, {"observed_state_at_rest", Flag(true)},
              {"observed_state_authority_profile", Text("")}, {"observed_state_available", Flag(true)},
              {"observed_state_fresh", Flag(true)}, {"observed_state_measured", Flag(true)},
              {"observed_state_sequence", Int(1)}, {"observed_state_source_id", Text("")},
              {"observed_state_valid_until_ns", Int(0)}, {"policy_id", Text("")},
              {"preemption_result", Text("none_required")}, {"reason_code", Text("")},
              {"recovery_class", Text(recovery_class)}, {"retry_admissible", Flag(true)},
              {"retry_eligibility", Obj({{"cause", Text("planning_no_effect")},
                                         {"effect", Text("known_no_effect")},
                                         {"eligible", Flag(true)},
                                         {"reason", Text("none")}})},
              {"schema_version", Text("manyforge.kernel_recovery_assessment.v2")}, {"source_id", Text("")},
              {"status", Text(status)}, {"stop_event_id", Int(0)}, {"stop_owner_active", Flag(false)},
              {"stop_phase", Text("")}, {"stronger_authority_active", Flag(false)}});
}

/// The operation (shared.fbs OperationState) in `state`.
[[nodiscard]] CanonicalValue OperationOf(const std::string &state) {
  using test::Arr;
  using test::Int;
  using test::Obj;
  using test::Text;
  return Obj({{"operation_id", Int(1)}, {"operation_revision", Int(2)}, {"participants", Arr({})},
              {"program_binding_id", Text("binding-1")}, {"program_run_id", CanonicalValue(nullptr)},
              {"runtime_scale_generation", CanonicalValue(nullptr)}, {"state", Text(state)},
              {"stop_event_id", CanonicalValue(nullptr)}});
}

/// F4's value (the host's row, its producer's fixture): the operation in
/// `state` and `recovery_assessment` (null: not assessed yet).
[[nodiscard]] CanonicalValue::Object AssessmentValue(const std::string &state, CanonicalValue recovery_assessment) {
  return test_fixtures::L1FixtureValue("operation_assessment_pending",
                                       {{"operation", OperationOf(state)},
                                        {"operation_id", test::Int(1)},
                                        {"recovery_assessment", std::move(recovery_assessment)},
                                        {"recovery_participants", test::Arr({})},
                                        {"resident", test::Flag(true)}});
}

[[nodiscard]] CanonicalValue::Object Assessment(const std::string &status, const bool eligible_close) {
  return AssessmentValue("failed", RecoveryAssessmentOf("failed_validation", status, eligible_close, "Failed"));
}

TEST(RunAllocations, JudgingAMotionsResultAndF4RowsAllocatesNothing_C2) {
  test::Rig rig({test::Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead,
                           test::Text(std::string(kNodeOutcomeNone)))});
  auto action = rig.Make("motion.move_to_pose", MotionParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  // Decoded before the count (decode is the link's); the events view these.
  const HeldEvent result_frame = test::ResultOf(
      context, submit,
      {{"ended_by", CanonicalValue(nullptr)},
       {"caused_by", CanonicalValue(nullptr)},
       {"outcome", test::Text("failed")},
       {"operation", OperationOf("failed")},
       {"terminal_error", test::Obj({{"code", test::Text("planning_failed")},
                                     {"external_text", test::Obj({{"text", test::Text("no path")}, {"cut", CanonicalValue(false)}})},
                                     {"details", test::Obj({})},
                                     {"producer", test::Text("kernel")}})}});
  const HeldEvent before_frame = test::FactOf(submit, "operation_assessment", Assessment("waiting", false));
  const HeldEvent decides_frame = test::FactOf(submit, "operation_assessment", Assessment("retry_ready", true));
  const HeldEvent after_frame = test::FactOf(submit, "operation_assessment", Assessment("waiting", false));
  RunEvent result = result_frame.event();
  RunEvent before = before_frame.event();
  RunEvent decides = decides_frame.event();
  RunEvent after = after_frame.event();
  std::size_t made = 0U;
  {
    const Counting counting;
    EXPECT_TRUE(action->JudgeOwned(context, std::move(before)));
    EXPECT_TRUE(action->JudgeOwned(context, std::move(result)));
    EXPECT_TRUE(action->JudgeOwned(context, std::move(decides)));
    EXPECT_TRUE(action->JudgeOwned(context, std::move(after)));
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);
  // Acted on: the decidable row decides the retry's close.
  ASSERT_TRUE(action->Act(context).running());
  EXPECT_EQ(context.Last().command, "apply_operation_recovery");
}

// OD-511, OD-510 (2): the run owner's arrival path. Its node's F4 row and
// result are copied once, at admission, into storage reserved at run open
// (RunOwner::ReserveRows) and swapped into the node's record when they
// arrive: admitting and keeping them allocates nothing.
TEST(RunAllocations, TheRunOwnerKeepsAMotionsRowAndResultFromTheirAdmissionAllocatingNothing_C2) {
  test::OwnerRig rig;
  const std::uint64_t submit = rig.Submit("arm_move");
  ASSERT_NE(submit, 0U);
  rig.Accept(submit);
  const RequestRef ref{LinkId::kExecutionHost, submit};
  const test::SentRequest *sent = rig.engine.host.Find(submit);
  ASSERT_NE(sent, nullptr);
  // Decoded before the count (decode is the link's).
  const HeldEvent warm = test::FactOf(ref, "operation_assessment", Assessment("waiting", false));
  const HeldEvent row = test::FactOf(ref, "operation_assessment", Assessment("retry_ready", true));
  const HeldEvent result = test::CompleteResultFrame(
      LinkId::kExecutionHost, submit, sent->arm,
      {{"outcome", test::Text("failed")},
       {"terminal_error", test::Obj({{"code", test::Text("planning_failed")},
                                     {"external_text", test::Obj({{"text", test::Text("no path")}, {"cut", CanonicalValue(false)}})},
                                     {"details", test::Obj({})},
                                     {"producer", test::Text("kernel")}})}});
  ASSERT_EQ(rig.owner->Admit(warm.frame()), std::nullopt);
  rig.owner->OnEvent(warm.event());  // warm: the owner's first row of the run
  std::size_t made = 0U;
  {
    const Counting counting;
    EXPECT_EQ(rig.owner->Admit(row.frame()), std::nullopt);
    rig.owner->OnEvent(row.event());
    EXPECT_EQ(rig.owner->Admit(result.frame()), std::nullopt);
    rig.owner->OnEvent(result.event());
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);
}

// The ordinary-stop wait (FinishInterruption): each F4 row is judged by
// residency (ResidentOf, no snapshot built) and the stopped assessment.
TEST(RunAllocations, JudgingTheOrdinaryStopWaitsRowsAllocatesNothing_C2) {
  test::Rig rig({test::Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead,
                           test::Text(std::string(kNodeOutcomeNone)))});
  auto action = rig.Make("motion.move_to_pose", MotionParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef submit = context.LastRef();
  // The interrupted result of a resident operation, acted on: the node
  // waits for an F4 row that decides its closure.
  ASSERT_TRUE(test::JudgeAct(*action, context,
                             test::ResultOf(context, submit,
                                            {{"ended_by", CanonicalValue(nullptr)},
                                             {"caused_by", CanonicalValue(nullptr)},
                                             {"outcome", test::Text("interrupted")},
                                             {"operation", OperationOf("stopped")}}))
                  .running());
  const HeldEvent undecided_frame =
      test::FactOf(submit, "operation_assessment", AssessmentValue("stopped", CanonicalValue(nullptr)));
  const HeldEvent decides_frame = test::FactOf(
      submit, "operation_assessment",
      AssessmentValue("stopped", RecoveryAssessmentOf("ordinary_program_stop", "reset_required", false, "Stopped")));
  RunEvent undecided = undecided_frame.event();
  RunEvent decides = decides_frame.event();
  std::size_t made = 0U;
  {
    const Counting counting;
    EXPECT_TRUE(action->JudgeOwned(context, std::move(undecided)));
    EXPECT_TRUE(action->JudgeOwned(context, std::move(decides)));
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);
  EXPECT_FALSE(action->Act(context).running());  // decided: the node's interrupted result
}

TEST(RunAllocations, JudgingGripperStatusesAllocatesNothing_C2) {
  test::Rig rig;
  auto action = rig.Make("gripper.wait_for_status", {{"target", test::Target("gripper", "jaw")},
                                                     {"expected_state", test::Text("reached")},
                                                     {"timeout_s", test::Num(5.0)}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const auto status = [](const std::string &state) {
    return test::FactFrameOf(LinkId::kExecutionHost, "gripper_status",
                             {{"component_id", test::Text("gripper")}, {"command_target_id", test::Text("jaw")}},
                             {{"active_control_configuration_generation", test::Int(1)},
                              {"active_control_configuration_id", test::Text("configuration-of-the-jaw")},
                              {"command_id", test::Int(1)},
                              {"generation", test::Int(1)},
                              {"grasp_confirmed", CanonicalValue(nullptr)},
                              {"revision", test::Int(1)},
                              {"source_epoch", test::Text("1")},
                              {"source_id", test::Text("jaw-source-with-a-long-identity")},
                              {"source_revision", test::Text("1")},
                              {"state", test::Text(state)}});
  };
  const HeldEvent executing = status("executing");
  const HeldEvent completed = status("completed");
  std::size_t made = 0U;
  {
    const Counting counting;
    for (int n = 0; n < 100; ++n)
      EXPECT_TRUE(action->Judge(context, executing.event()));  // shared: judged in place
    EXPECT_TRUE(action->Judge(context, completed.event()));
    EXPECT_TRUE(action->Judge(context, executing.event()));
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);
  EXPECT_TRUE(action->Act(context).succeeded());
}

// ===========================================================================
// N4: declared subjects only (B4); a row that says gone makes it absent.
// ===========================================================================

TEST(RunAllocations, OnlyADeclaredSubjectIsKept_B4) {
  Rig rig({Rule("door"), Rule("gate")});
  Probe &probe = rig.leaves.probes["w"];
  probe.fact = RuleKey("door");
  program_engine::Run &run = rig.Open(Composite("root", NodeKind::kSequence, {Leaf("w")}));
  rig.Settle();
  const std::uint64_t ticks = run.ticks();
  rig.PostRule("gate", 1);  // declared, nobody waits for it
  rig.PostRule("other", 1);  // not declared
  EXPECT_EQ(run.ticks(), ticks);  // no run stepped
  EXPECT_EQ(probe.judged, 0);
  EXPECT_NE(rig.loop.LatestFact(RuleKey("gate")), nullptr);
  EXPECT_EQ(rig.loop.LatestFact(RuleKey("other")), nullptr);
}

TEST(RunAllocations, ARowThatSaysGoneMakesTheSubjectAbsentAfterItsWaitsJudgedIt) {
  Rig rig({Rule("door"), Rule("gate")});
  Probe &probe = rig.leaves.probes["w"];
  probe.fact = RuleKey("door");
  probe.values.reserve(4U);
  rig.Open(Composite("root", NodeKind::kSequence, {Leaf("w")}));
  rig.Settle();
  rig.PostRule("gate", 1);
  ASSERT_NE(rig.loop.LatestFact(RuleKey("gate")), nullptr);
  rig.PostRule("gate", 2, false);
  EXPECT_EQ(rig.loop.LatestFact(RuleKey("gate")), nullptr);
  rig.PostRule("door", 3, false);  // the waiting leaf judges it
  EXPECT_EQ(probe.acted, 1);
  EXPECT_EQ(probe.values, (std::vector<double>{3.0}));
  EXPECT_EQ(rig.loop.LatestFact(RuleKey("door")), nullptr);
  rig.PostRule("door", 4);  // a new row: the current value again
  EXPECT_EQ(probe.acted, 2);
  EXPECT_NE(rig.loop.LatestFact(RuleKey("door")), nullptr);
}

// ===========================================================================
// N5: the routes.
// ===========================================================================

class Sink final : public OwnerAnswerSink {
 public:
  void OnAnswer(RequestRef, const LinkFrame &frame) override { results += frame.is_result() ? 1 : 0; }
  void OnLinkLost(RequestRef request, const LinkLost &) override { lost.push_back(request.request_id); }
  int results{0};
  std::vector<std::uint64_t> lost;
};

// OD-470 (bo) (C3): the engine's owner routes are fixed at kOwnerRoutes
// (every receiver sized its frame slots from the hello's `owner_routes`); one
// more is the typed refusal, never growth. Each sent one is answered, and an
// answered one frees its route. (0.4.1 grew the routes: 500 all sent.)
TEST(RunAllocations, MoreOwnerRequestsThanTheReservedRoutesAreRefusedAndEverySentOneAnswered) {
  Rig rig;
  Sink sink;
  std::vector<RequestRef> sent;
  for (std::uint32_t n = 0U; n < kOwnerRoutes; ++n) {
    auto made = rig.loop.SendOwnerRequest(std::nullopt, ProbeRequest(), sink);
    ASSERT_TRUE(std::holds_alternative<RequestRef>(made));
    sent.push_back(std::get<RequestRef>(made));
  }
  const auto full = rig.loop.SendOwnerRequest(std::nullopt, ProbeRequest(), sink);
  ASSERT_TRUE(std::holds_alternative<TypedError>(full));
  EXPECT_EQ(std::get<TypedError>(full).code(), core::error_codes::kEngineLinkCapacityExceeded);
  rig.Answer(sent.front());
  auto again = rig.loop.SendOwnerRequest(std::nullopt, ProbeRequest(), sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(again));
  sent.front() = std::get<RequestRef>(again);
  for (const RequestRef ref : sent)
    rig.Answer(ref);
  EXPECT_EQ(sink.results, static_cast<int>(kOwnerRoutes) + 1);
}

// OD-497 (29a): the run's own owner requests (`run_work`: its Stops and its
// Program-dependent work) go on its own routes, sized at its open
// (RunStopRoutes + RunWorkRoutes): the shared owner routes being full does
// not refuse them, one more than its room is the typed refusal, an answer
// frees a route, and a closed run's work takes an owner route.
TEST(RunAllocations, ARunsWorkGoesOnItsOwnRoutesSizedAtItsOpen_OD497_29a) {
  Rig rig;
  Sink sink;
  rig.Open(Composite("root", NodeKind::kSequence, {Leaf("a"), Leaf("b")}));
  std::vector<RequestRef> shared;
  for (std::uint32_t n = 0U; n < kOwnerRoutes; ++n) {
    auto made = rig.loop.SendOwnerRequest(std::nullopt, ProbeRequest(), sink);
    ASSERT_TRUE(std::holds_alternative<RequestRef>(made));
    shared.push_back(std::get<RequestRef>(made));
  }
  OutgoingRequest work = ProbeRequest();
  work.run_work = true;
  // Two leaves: Stops 2*2+2 = 6, work 9*2+5 = 23 (OD-510 (9): the run's
  // level frame, baseline, loss declaration and grasp-lost writes go on its
  // own routes; per leaf also two preparation routes, F10 and its discard,
  // and one reserved arm, A1).
  const std::size_t room = RunStopRoutes(2U) + RunWorkRoutes(2U);
  ASSERT_EQ(room, 29U);
  std::vector<RequestRef> held;
  for (std::size_t n = 0U; n < room; ++n) {
    auto made = rig.loop.SendOwnerRequest(RunId{7U}, work, sink);
    ASSERT_TRUE(std::holds_alternative<RequestRef>(made)) << n;
    held.push_back(std::get<RequestRef>(made));
  }
  const auto full = rig.loop.SendOwnerRequest(RunId{7U}, work, sink);
  ASSERT_TRUE(std::holds_alternative<TypedError>(full));
  EXPECT_EQ(std::get<TypedError>(full).code(), core::error_codes::kEngineLinkCapacityExceeded);
  EXPECT_EQ(std::get<TypedError>(full).reason(), std::optional<ErrorReason>(ErrorReason::run_routes_full));
  // Unmarked, the run's request is an ordinary owner request: refused while
  // the shared routes are full.
  const auto unmarked = rig.loop.SendOwnerRequest(RunId{7U}, ProbeRequest(), sink);
  ASSERT_TRUE(std::holds_alternative<TypedError>(unmarked));
  EXPECT_EQ(std::get<TypedError>(unmarked).reason(), std::optional<ErrorReason>(ErrorReason::owner_routes_full));
  rig.Answer(held.front());
  auto again = rig.loop.SendOwnerRequest(RunId{7U}, work, sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(again));
  held.front() = std::get<RequestRef>(again);
  for (const RequestRef ref : held)
    rig.Answer(ref);
  for (const RequestRef ref : shared)
    rig.Answer(ref);
  EXPECT_EQ(sink.results, static_cast<int>(kOwnerRoutes + room) + 1);
  // No open run: an owner route.
  rig.loop.CloseRun(7U);
  rig.Settle();
  auto closed = rig.loop.SendOwnerRequest(RunId{7U}, work, sink);
  ASSERT_TRUE(std::holds_alternative<RequestRef>(closed));
  rig.Answer(std::get<RequestRef>(closed));
  EXPECT_EQ(sink.results, static_cast<int>(kOwnerRoutes + room) + 2);
}

TEST(RunAllocations, ALeafWaitingForItsInlineRequestsGetsEveryAnswer) {
  Rig rig;
  Probe &probe = rig.leaves.probes["s"];
  probe.mode = Probe::Mode::kRequests;
  probe.requests = static_cast<int>(kInlineWaitRequests);
  probe.sent.reserve(16U);
  rig.Open(Composite("root", NodeKind::kSequence, {Leaf("s")}));
  rig.Settle();
  ASSERT_EQ(probe.sent.size(), kInlineWaitRequests);
  for (auto ref = probe.sent.rbegin(); ref != probe.sent.rend(); ++ref)
    rig.Answer(*ref);
  EXPECT_EQ(probe.judged, static_cast<int>(kInlineWaitRequests));
  EXPECT_EQ(probe.sent.size(), 2U * kInlineWaitRequests);  // the last answer sent the next ones
}

TEST(RunAllocations, AForgottenSinksLateResultIsDroppedAndItsRouteFreed) {
  Rig rig;
  Sink sink;
  auto made = rig.loop.SendOwnerRequest(std::nullopt, ProbeRequest(), sink);
  const RequestRef ref = std::get<RequestRef>(made);
  rig.loop.ForgetOwnerSink(sink);
  // The route stays until the result: the link's record of what is open.
  const HeldEvent late = ResultOf(ref);
  EXPECT_EQ(rig.loop.Admit(late.frame()), std::nullopt);
  rig.Answer(ref);
  EXPECT_EQ(sink.results, 0);
  EXPECT_NE(rig.loop.Admit(late.frame()), std::nullopt);
}

// ===========================================================================
// OD-470 (m), M5: the run reports which nodes changed.
// ===========================================================================

TEST(RunChangedNodes, ARepeatReentryShowsItsSubtreeNotReachedAndReportsIt_M5) {
  Rig rig;
  for (const char *id : {"a", "b"})
    rig.leaves.probes[id].mode = Probe::Mode::kCommandOnce;
  program_engine::Run &run = rig.Open(Composite(
      "root", NodeKind::kSequence,
      {Composite("r", NodeKind::kRepeat, {Composite("s", NodeKind::kSequence, {Leaf("a"), Leaf("b")})},
                 CanonicalValue(2.0))}));
  const RunImage &image = run.image();
  const NodeIndex root = image.Find("root");
  const NodeIndex r = image.Find("r");
  const NodeIndex s = image.Find("s");
  const NodeIndex a = image.Find("a");
  const NodeIndex b = image.Find("b");
  const auto changed = [&run]() {
    std::vector<NodeIndex> marked(run.ChangedNodes().begin(), run.ChangedNodes().end());
    std::sort(marked.begin(), marked.end());
    run.ClearChangedNodes();
    return marked;
  };
  EXPECT_TRUE(run.ChangedNodes().empty());
  EXPECT_FALSE(run.View(a).not_reached);  // nothing reached yet
  rig.Settle();
  // root, r and s entered, a waits; b never reached (shown not reached).
  EXPECT_EQ(changed(), (std::vector<NodeIndex>{root, r, s}));
  EXPECT_EQ(run.View(s).status, CompositeStatus::kRunning);
  EXPECT_FALSE(run.View(a).not_reached);
  EXPECT_TRUE(run.View(b).not_reached);
  rig.Poke(7U, "a", 1U);
  EXPECT_TRUE(changed().empty());  // a leaf's own status is the owner's
  EXPECT_FALSE(run.View(b).not_reached);
  rig.Poke(7U, "b", 2U);
  // s succeeded and was entered again: a reached again, b not yet.
  EXPECT_EQ(changed(), (std::vector<NodeIndex>{s, a, b}));
  EXPECT_EQ(run.View(s).status, CompositeStatus::kRunning);
  EXPECT_FALSE(run.View(a).not_reached);
  EXPECT_TRUE(run.View(b).not_reached);
  EXPECT_FALSE(run.View(r).not_reached);
}

TEST(RunChangedNodes, AViewIsTheStatusAndWhetherAnEnclosingCompositeWasEnteredSince_M5) {
  Rig rig;
  rig.leaves.probes["a"].mode = Probe::Mode::kCommand;
  program_engine::Run &run = rig.Open(Composite("root", NodeKind::kSequence, {Leaf("a")}));
  const NodeIndex root = run.image().Find("root");
  const NodeIndex a = run.image().Find("a");
  EXPECT_EQ(run.View(root).status, CompositeStatus::kIdle);
  rig.Settle();
  EXPECT_EQ(run.View(root).status, CompositeStatus::kRunning);
  EXPECT_FALSE(run.View(root).not_reached);
  EXPECT_EQ(run.View(a).status, CompositeStatus::kIdle);  // a leaf's own status is the owner's
  EXPECT_FALSE(run.View(a).not_reached);
  EXPECT_EQ(run.image().rank(root), 1U);  // "a" < "root"
  EXPECT_EQ(run.image().by_rank(0U), a);
}

}  // namespace
}  // namespace manyforge::program_engine
