// E12 Stop outcome table. One row per combination of
//
//   Stop kind x node state x moment
//
// with one expected recorded outcome each: the node's status, the run state,
// the Stop outcome the run owner recorded (E12: once, from pushed facts) and
// what Resume then does. The rig is the run-owner rig (owner_rig_support.hpp:
// a real run of two motion nodes in groups `arm` and `tools`, the real
// motion actions, the real RunOwner). Every L1 fact and result posted here
// is a real-producer sample (C13, OD-431: test/fixtures/real_producers/l1,
// produced by manyforge_roboplan's encoders) with only its identities and
// the members the cell varies changed; the P1 commands are the P1 samples.
// The few answers no sample exists for (the `cancel`, attention-check,
// release and release-halt answers) use the rig's existing answers; see
// kNoSampleAnswers below.
//
// Axes.
// - Stop kind: an operator Stop of a group; Stop all; a rule's Stop whose
//   policy holds (`after_stop: hold`); a rule's Stop whose policy fails the
//   node into the tree (`fail_node`); a Program Stop node
//   (`motion.stop_groups`); Halt; Program Stop (the run's Forced Program
//   End, F3 `program_end`); Reset (its first phase is that same Program Stop,
//   cycle_owner.cpp StartReset `stop_program_run`, so at the run owner it is
//   the same pushed fact; the cycle-level phases are test_cycle_owner's).
// - Node state: not entered; held before admission (the Kernel refused the
//   Start with `program_node_stop_fence_active`); a motion running; a
//   non-motion node running (the rig's operator question); a child its
//   parent already ended (D4: a Parallel `all` whose other child failed).
// - Moment: before the send (the node not entered, or its Start held at
//   admission); after the send (the element holds an operation for it, the
//   Stop's facts settle); during cleanup (the assessment says
//   `terminal_cleanup_pending` when the facts arrive; it settles later; a
//   Resume pressed then waits as the visible step, OD-396).
//
// The classification at the source (manyforge_core
// resource_addressed_kernel_status.cpp:735-741): only a Stop the Program's own
// configuration requested (attribution `program_own`: a `fail_node` rule,
// resource_addressed_kernel_global_io_rules.cpp:1040; a carried-object loss)
// is `ordinary_program_stop`; every other Stopped operation (operator Stop,
// Stop all, a `hold` rule, `kRule` attribution, a Program Stop node, which
// goes through the operator `stop` entry, resource_addressed_kernel_stop.cpp
// :222-225, Halt and Program end, kernel_stop.cpp:304) is
// `ordinary_operator_stop`. The engine waits for a decided assessment before
// ending an interrupted motion whose result names a resident operation
// (node_actions.cpp FinishInterruption).
//
// Cells that cannot occur are listed with the reason (kNotApplicable). A cell
// where the model is silent or ambiguous asserts today's engine behaviour and
// carries a TODO naming the question (none is left: OD-436, OD-438 and OD-439
// decided them). The two defects the table found (D1: a
// child its parent ended recorded as an operator hold; D2: a Program Stop
// recorded as one) are fixed; their minimal reproductions stay at the end.

#include "real_producer_fixtures.hpp"
#include "owner_rig_support.hpp"

#include "manyforge_program_engine/cycle_owner.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace fx = test_fixtures;

// ---------------------------------------------------------------------------
// Real-producer samples, with the cell's identities.
// ---------------------------------------------------------------------------

/// A copy of the object member `name` of `object` (it must exist in the
/// sample); written back with Set.
CanonicalValue::Object Sub(const CanonicalValue::Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name && value.is_object())
      return value.as_object();
  throw std::runtime_error("missing sample object member: " + std::string(name));
}

void Set(CanonicalValue::Object &object, const std::string_view name, CanonicalValue value) {
  fx::ReplaceFixtureMember(object, name, std::move(value));
}

/// Real-producer sample `name` (l1) as its frame's canonical JSON members,
/// its api version left out (FrameOf adds it).
CanonicalValue::Object Sample(const std::string_view name) {
  auto frame = fx::LoadFixtureValue("l1", name).as_object();
  std::erase_if(frame, [](const auto &member) { return member.first == "api_version"; });
  return frame;
}

/// The `value` member of sample `name`.
CanonicalValue::Object SampleValue(const std::string_view name) { return Sub(Sample(name), "value"); }

/// `frame` arrives on the execution host link; the loop settles.
void Post(OwnerRig &rig, CanonicalValue::Object frame, const link::json_view::Hints &hints = {}) {
  Deliver(rig.engine.loop, FrameOf(LinkId::kExecutionHost, std::move(frame), hints));
  rig.engine.Settle();
}

/// The rig's operation id per node (distinct, as the Kernel's are).
std::int64_t OperationOf(const std::string &node) {
  return node == "arm_move" ? 41 : node == "tool_move" ? 42 : 43;
}

/// The node indices of `nodes` in the rig's capture order.
CanonicalValue Indices(const OwnerRig &rig, const std::set<std::string> &nodes) {
  CanonicalValue::Array out;
  for (std::size_t i = 0U; i < rig.nodes.size(); ++i)
    if (nodes.contains(rig.nodes[i]))
      out.push_back(IntegerValue(static_cast<std::int64_t>(i)));
  return CanonicalValue(std::move(out));
}

std::int64_t IndexOf(const OwnerRig &rig, const std::string &node) {
  return static_cast<std::int64_t>(std::find(rig.nodes.begin(), rig.nodes.end(), node) - rig.nodes.begin());
}

/// F3 `run_scope` (sample `run_scope_settled`, EngineRunScopeValue): the
/// held and stopping nodes, the hold revision, the freeze, the rule that
/// stopped them (`stopped_by: rule`, execution_host_responses.cpp:845) and
/// the Program-node Stop attribution `[held, requester]`.
struct ScopeFact {
  std::set<std::string> held;
  std::set<std::string> stopping;
  std::uint64_t revision{2U};
  std::string frozen{"none"};
  std::optional<std::string> rule;
  std::vector<std::pair<std::string, std::string>> program_held;
};

void PostScope(OwnerRig &rig, const ScopeFact &fact) {
  auto frame = Sample("run_scope_settled");
  auto value = Sub(frame, "value");
  auto hold = Sub(value, "program_run_hold");
  Set(hold, "frozen", Text(fact.frozen));
  Set(hold, "hold_revision", IntegerValue(static_cast<std::int64_t>(fact.revision)));
  Set(hold, "held_by_rule", fact.rule ? Text(*fact.rule) : CanonicalValue());
  Set(value, "program_run_hold", CanonicalValue(std::move(hold)));
  auto scope = Sub(value, "scope");
  Set(scope, "hold_revision", IntegerValue(static_cast<std::int64_t>(fact.revision)));
  Set(scope, "frozen", Text(fact.frozen));
  Set(scope, "held_node_indices", Indices(rig, fact.held));
  Set(scope, "stopping_node_indices", Indices(rig, fact.stopping));
  Set(scope, "faulted_node_indices", CanonicalValue(CanonicalValue::Array{}));
  Set(scope, "ready_node_indices", CanonicalValue(CanonicalValue::Array{}));
  Set(scope, "rule_id", fact.rule ? Text(*fact.rule) : CanonicalValue());
  Set(scope, "stopped_by", fact.rule ? Text("rule") : CanonicalValue());
  CanonicalValue::Array pairs;
  for (const auto &[held, by] : fact.program_held)
    pairs.push_back(Arr({IntegerValue(IndexOf(rig, held)), IntegerValue(IndexOf(rig, by))}));
  Set(scope, "program_held_nodes", CanonicalValue(std::move(pairs)));
  Set(value, "scope", CanonicalValue(std::move(scope)));
  Set(frame, "value", CanonicalValue(std::move(value)));
  Post(rig, std::move(frame));
}

/// F4 `operation_assessment` of the node's latest submit (sample
/// `operation_assessment_settled`): its class and, during cleanup, the
/// Kernel's undecided assessment (status `waiting`, reason
/// `terminal_cleanup_pending`, execution_recovery_support.cpp:529-535).
void PostAssessment(OwnerRig &rig, const std::string &node, const std::string &recovery_class,
                    const bool pending, const std::optional<std::int64_t> retirement_revision = std::nullopt) {
  // The host's `accepted` of the submit comes before its F4 (EventLoop::Admit).
  rig.Accept(rig.Submit(node));
  auto frame = Sample("operation_assessment_settled");
  auto subject = Sub(frame, "subject");
  Set(subject, "request_id", IntegerValue(static_cast<std::int64_t>(rig.Submit(node))));
  Set(frame, "subject", CanonicalValue(std::move(subject)));
  auto value = Sub(frame, "value");
  const auto operation = IntegerValue(OperationOf(node));
  Set(value, "operation_id", operation);
  auto operation_value = Sub(value, "operation");
  Set(operation_value, "operation_id", operation);
  if (retirement_revision) {
    Set(operation_value, "operation_revision", IntegerValue(*retirement_revision));
    Set(value, "resident", CanonicalValue(false));
  }
  Set(value, "operation", CanonicalValue(std::move(operation_value)));
  auto assessment = Sub(value, "recovery_assessment");
  Set(assessment, "recovery_class", Text(recovery_class));
  if (pending) {
    Set(assessment, "status", Text("waiting"));
    Set(assessment, "reason_code", Text("terminal_cleanup_pending"));
    Set(assessment, "eligible_close", CanonicalValue(false));
  } else if (retirement_revision) {
    Set(assessment, "status", Text("retry_ready"));
  }
  Set(value, "recovery_assessment", CanonicalValue(std::move(assessment)));
  Set(frame, "value", CanonicalValue(std::move(value)));
  Post(rig, std::move(frame));
}

/// The motion's result (sample `motion_interrupted_resident`,
/// EngineMotionEndValue), with the Kernel's typed terminal error when the
/// Stop carries one (execution_host_responses.cpp:948-995).
void PostInterrupted(OwnerRig &rig, const std::string &node,
                     const std::optional<std::string> &terminal_error = std::nullopt) {
  auto value = SampleValue("motion_interrupted_resident");
  auto operation = Sub(value, "operation");
  Set(operation, "operation_id", IntegerValue(OperationOf(node)));
  Set(value, "operation", CanonicalValue(std::move(operation)));
  if (terminal_error.has_value())
    value.emplace_back("terminal_error", Obj({{"code", Text(*terminal_error)}, {"details", Obj({})}}));
  rig.Result(rig.Submit(node), std::move(value));
}

void PostSucceeded(OwnerRig &rig, const std::string &node) {
  auto value = SampleValue("motion_succeeded");
  auto operation = Sub(value, "operation");
  Set(operation, "operation_id", IntegerValue(OperationOf(node)));
  Set(value, "operation", CanonicalValue(std::move(operation)));
  rig.Result(rig.Submit(node), std::move(value));
}

/// The Kernel's refusal of a Start a Stop holds before admission (sample
/// `host_refusal`; code resource_addressed_kernel_operations.cpp:2824).
void PostFenceRefusal(OwnerRig &rig, const std::string &node) {
  auto result = Sample("host_refusal");
  Set(result, "request_id", IntegerValue(static_cast<std::int64_t>(rig.Submit(node))));
  auto error = Sub(result, "error");
  Set(error, "code", Text("program_node_stop_fence_active"));
  // The recorded refusal's reason (`operation_effect_in_flight`) is the
  // fence's.
  Set(error, "reason", Text("held_before_admission"));
  // The fence refusal's preemption arm: `by` nullable (null), nothing else.
  Set(error, "details", Obj({{"by", CanonicalValue()}}));
  Set(result, "error", CanonicalValue(std::move(error)));
  Post(rig, std::move(result));
}

/// The host's acceptance of an owner recovery (sample
/// `apply_operation_recovery_accepted`).
void AcceptRecovery(OwnerRig &rig, const std::uint64_t request) {
  rig.Result(request, SampleValue("apply_operation_recovery_accepted"));
}

/// The host's acceptance of a close (sample `close_operation_accepted`).
void AcceptClose(OwnerRig &rig, const std::uint64_t request) {
  rig.Result(request, SampleValue("close_operation_accepted"));
}

// No real-producer sample exists yet for these answers (fixtures/
// real_producers/l1/manifest.json has none); the rig's answers are used:
// `cancel` -> {"outcome": "cancelling"} (execution_host_engine_elements.cpp
// Cancel, CellOutcome("cancelling")), and the empty accepted answer of
// `check_program_node_motion_attention`, `release_program_selection` and
// `release_halt` (OwnerRig::AnswerAttention, Engine::Answer).
constexpr bool kNoSampleAnswers = true;

// ---------------------------------------------------------------------------
// The table.
// ---------------------------------------------------------------------------

enum class Kind : std::uint8_t {
  kGroupStop,
  kStopAll,
  kRuleHold,
  kRuleFail,
  kStopNode,
  kHalt,
  kProgramStop,
  kReset,
};
enum class State : std::uint8_t { kNotEntered, kHeldBeforeAdmission, kMotion, kNonMotion, kEndedChild };
enum class Moment : std::uint8_t { kBeforeSend, kAfterSend, kDuringCleanup };

std::string Name(const Kind kind) {
  switch (kind) {
    case Kind::kGroupStop: return "group_stop";
    case Kind::kStopAll: return "stop_all";
    case Kind::kRuleHold: return "rule_hold";
    case Kind::kRuleFail: return "rule_fail_node";
    case Kind::kStopNode: return "program_stop_node";
    case Kind::kHalt: return "halt";
    case Kind::kProgramStop: return "program_stop";
    case Kind::kReset: return "reset";
  }
  return "?";
}
std::string Name(const State state) {
  switch (state) {
    case State::kNotEntered: return "not_entered";
    case State::kHeldBeforeAdmission: return "held_before_admission";
    case State::kMotion: return "motion_running";
    case State::kNonMotion: return "non_motion_running";
    case State::kEndedChild: return "ended_child";
  }
  return "?";
}
std::string Name(const Moment moment) {
  switch (moment) {
    case Moment::kBeforeSend: return "before_send";
    case Moment::kAfterSend: return "after_send";
    case Moment::kDuringCleanup: return "during_cleanup";
  }
  return "?";
}

/// What a cell records. `resume` is what Resume then does to the node:
/// `attempts:N` (the node's submits once Resume released it: 1 entered for
/// the first time, 2 entered again and planned from the stopped state),
/// `waits+attempts:N` (pressed during cleanup: it waited as the visible step
/// `waiting_for_stop_to_settle`, then released), `refused:<code>`.
struct CellOutcome {
  std::string status;
  std::string run;
  std::string recorded;  // StopOutcomeKindName, "none" when nothing was recorded
  std::string resume;
  friend bool operator==(const CellOutcome &, const CellOutcome &) = default;
};

std::ostream &operator<<(std::ostream &out, const CellOutcome &o) {
  return out << "{status=" << o.status << ", run=" << o.run << ", recorded=" << o.recorded
             << ", resume=" << o.resume << "}";
}

struct Cell {
  Kind kind;
  State state;
  Moment moment;
  /// Empty: the cell cannot occur (`why` says why).
  std::optional<CellOutcome> expected;
  /// The model or spec line the expectation rests on, or why it is N/A.
  const char *why;
  /// A question the model leaves open (the cell asserts today's behaviour).
  const char *todo{nullptr};
};

bool HoldKind(const Kind kind) {
  return kind == Kind::kGroupStop || kind == Kind::kStopAll || kind == Kind::kRuleHold || kind == Kind::kStopNode;
}
bool EndKind(const Kind kind) { return kind == Kind::kProgramStop || kind == Kind::kReset; }
/// The kinds whose scope covers both robots (the other node's cleanup can
/// be the one pending).
bool WideKind(const Kind kind) { return kind == Kind::kStopAll || kind == Kind::kHalt || EndKind(kind); }

// ---------------------------------------------------------------------------
// One cell's run.
// ---------------------------------------------------------------------------

class CellRun {
 public:
  explicit CellRun(const Cell &cell) : cell_(cell) {
    OwnerRigOptions options;
    options.builtin_all = true;
    if (cell.state == State::kNotEntered)
      options.tree = OwnerRigOptions::Tree::kSequence;
    if (cell.state == State::kNonMotion)
      options.tool_asks = true;
    rig_ = std::make_unique<OwnerRig>(RecoveryPolicy::kFail, false, std::map<std::string, std::string, std::less<>>{},
                                      false, options);
    target_ = cell.state == State::kNotEntered || cell.state == State::kNonMotion ? "tool_move" : "arm_move";
    sibling_ = target_ == "arm_move" ? "tool_move" : "arm_move";
    if (cell.state == State::kNonMotion)
      AnswerSelectionStops();  // the question's own `hold_motion` Stop of `arm`
  }

  CellOutcome Run() {
    OwnerRig &rig = *rig_;
    if (cell_.state == State::kEndedChild) {
      // D4: the Parallel `all` fails with `tool_move`; it ends `arm_move`,
      // whose motion gets its `cancel` (the host's Stop of its operation).
      rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
      AnswerCancels();
    }
    ApplyStop();
    // The rest of the tree goes on: a running sibling the Stop leaves alone
    // completes.
    if (!Affected().contains(sibling_) && SiblingRunningMotion())
      PostSucceeded(rig, sibling_);
    CellOutcome observed = observed_during_cleanup_.value_or(Observe());
    observed.resume = resume_during_cleanup_.empty() ? Resume() : resume_during_cleanup_;
    if (cell_.state == State::kNonMotion && !rig.owner->OpenQuestions().empty())
      observed.resume += "+question_open";
    return observed;
  }

  /// The node's status (with `+question_open` while the question is open),
  /// the run state (with its reason code once it has one) and the
  /// recorded Stop outcome after the deciding assessment (OD-570).
  CellOutcome Observe() const {
    const OwnerRig &rig = *rig_;
    CellOutcome observed;
    observed.status = rig.owner->NodeStatuses().at(target_);
    if (cell_.state == State::kNonMotion && !rig.owner->OpenQuestions().empty())
      observed.status += "+question_open";
    observed.run = std::string(RunStateName(rig.owner->state()));
    if (RunStateTerminal(rig.owner->state())) {
      // The run's code: its `error`'s, else `reason_code` (OD-520 (4):
      // `reason_code` is set only when the outcome has no error).
      const CanonicalValue::Object status = rig.owner->StatusObject();
      for (const auto &[name, value] : status) {
        const CanonicalValue *code = &value;
        if (name == "error" && value.is_object())
          code = value.find_object_member("code");
        else if (name != "reason_code")
          continue;
        if (code != nullptr && code->is_string() && !code->as_string().empty())
          observed.run += "(" + code->as_string() + ")";
      }
    }
    observed.recorded = Recorded();
    return observed;
  }

 private:
  /// The nodes the Stop's scope holds.
  [[nodiscard]] std::set<std::string> Affected() const {
    if (cell_.kind == Kind::kRuleFail)
      return {};  // a `fail_node` rule holds nothing: the tree handles the failure
    if (WideKind(cell_.kind))
      return {"arm_move", "tool_move"};
    return {target_};
  }
  /// The running motions the Stop stops (their operations end interrupted).
  [[nodiscard]] std::set<std::string> Stopped() const {
    std::set<std::string> stopped;
    const auto running = [this](const std::string &node) {
      return rig_->owner->NodeStatuses().at(node) == "running" && node_is_motion(node) && rig_->Submits(node) > 0U;
    };
    const std::set<std::string> scope =
        cell_.kind == Kind::kRuleFail ? std::set<std::string>{target_} : Affected();
    for (const auto &node : scope) {
      if (cell_.state == State::kHeldBeforeAdmission && node == target_)
        continue;  // its Start is refused at admission instead
      if (running(node) || (cell_.state == State::kEndedChild && node == "arm_move"))
        stopped.insert(node);
    }
    if (cell_.state == State::kEndedChild && cell_.kind == Kind::kRuleFail)
      stopped = {"arm_move"};
    return stopped;
  }
  [[nodiscard]] bool node_is_motion(const std::string &node) const {
    return !(cell_.state == State::kNonMotion && node == "tool_move");
  }
  [[nodiscard]] bool SiblingRunningMotion() const {
    return node_is_motion(sibling_) && rig_->owner->NodeStatuses().at(sibling_) == "running" &&
           rig_->Submits(sibling_) > 0U;
  }

  [[nodiscard]] std::string Class() const {
    return cell_.kind == Kind::kRuleFail ? "ordinary_program_stop" : "ordinary_operator_stop";
  }

  [[nodiscard]] ScopeFact Scope(const std::set<std::string> &stopping) const {
    ScopeFact fact;
    fact.held = Affected();
    fact.stopping = stopping;
    fact.revision = 2U;
    if (cell_.kind == Kind::kHalt)
      fact.frozen = "halt";
    if (EndKind(cell_.kind))
      fact.frozen = "program_end";
    if (cell_.kind == Kind::kRuleHold)
      fact.rule = "part_lost";
    if (cell_.kind == Kind::kStopNode)
      // The rig has no `motion.stop_groups` node of its own: the requester
      // the Kernel names is the other node (as test_ref_test_program_run_owner
      // AProgramStopAttributesTheHeldGroupUntilItIsReleased).
      fact.program_held = {{target_, sibling_}};
    return fact;
  }

  void ApplyStop() {
    OwnerRig &rig = *rig_;
    const auto stopped = Stopped();
    const bool cleanup = cell_.moment == Moment::kDuringCleanup;
    const std::optional<std::string> error =
        cell_.kind == Kind::kRuleFail ? std::optional<std::string>("interrupt_fault") : std::nullopt;
    // R3: the scope first; R1: a request's facts before its result.
    PostScope(rig, Scope(stopped));
    if (EndKind(cell_.kind))
      AnswerCancels();
    if (cell_.state == State::kHeldBeforeAdmission)
      PostFenceRefusal(rig, target_);
    for (const auto &node : stopped)
      PostAssessment(rig, node, Class(), cleanup);
    for (const auto &node : stopped)
      PostInterrupted(rig, node, error);
    PostScope(rig, Scope({}));
    if (cleanup) {
      if (cell_.state == State::kMotion && stopped.contains(target_)) {
        EXPECT_EQ(Recorded(), "none") << "OD-570: a pending assessment cannot decide the Stop";
      }
      // OD-396: a Resume pressed while the cleanup runs waits as the visible
      // step; the settled assessment continues it.
      if (!RunStateTerminal(rig.owner->state()) && cell_.kind != Kind::kHalt && cell_.kind != Kind::kRuleFail &&
          !EndKind(cell_.kind) && Affected().contains(target_))
        StartResume();
      for (const auto &node : stopped)
        PostAssessment(rig, node, Class(), false);
      AnswerCloses();
      AnswerCancels();
      AnswerCloses();
      if (!Affected().contains(sibling_) && SiblingRunningMotion())
        PostSucceeded(rig, sibling_);
      observed_during_cleanup_ = Observe();
      if (resume_row_.has_value())
        resume_during_cleanup_ = FinishResume(*resume_row_, true);
    }
    AnswerCloses();
    AnswerCancels();
    // A parent-ended or Program-ended motion's close (D4) answered: the
    // tree goes on.
    AnswerCloses();
  }

  /// The host's acceptance and contained result of each Program Stop of
  /// groups (`stop_program_selection`; samples
  /// `stop_program_selection_accepted`, `stop_result_contained`).
  void AnswerSelectionStops() {
    OwnerRig &rig = *rig_;
    for (const auto *stop : rig.Sent("stop_program_selection")) {
      if (!answered_.insert(stop->request_id).second)
        continue;
      const auto id = IntegerValue(static_cast<std::int64_t>(stop->request_id));
      auto accepted = Sample("stop_program_selection_accepted");
      Set(accepted, "request_id", id);
      Post(rig, std::move(accepted), {{"L1Accepted", "run_stop_program_selection"}});
      auto result = Sample("stop_result_contained");
      Set(result, "request_id", id);
      Post(rig, std::move(result), {{"L1Result", "run_stop_program_selection"}});
    }
  }

  void AnswerCancels() {
    OwnerRig &rig = *rig_;
    for (const auto *cancel : rig.Sent("cancel"))
      if (answered_.insert(cancel->request_id).second)
        rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  }
  void AnswerCloses() {
    OwnerRig &rig = *rig_;
    for (const auto *close : rig.Sent("close_operation"))
      if (answered_.insert(close->request_id).second)
        AcceptClose(rig, close->request_id);
  }
  /// The replans a Resume sends.
  void AnswerRecoveries() {
    OwnerRig &rig = *rig_;
    for (const auto *recovery : rig.Sent("apply_operation_recovery"))
      if (answered_.insert(recovery->request_id).second)
        AcceptRecovery(rig, recovery->request_id);
  }

  /// The target's recorded Stop outcome as the run owner shows it: its
  /// hold, or a FAIL (failed without a failure hold of its own).
  [[nodiscard]] std::string Recorded() const {
    if (const auto *hold = rig_->Hold(target_)) return std::string(StopOutcomeKindName(hold->outcome.kind));
    return rig_->owner->NodeStatuses().at(target_) == "failed" ? "fail" : "none";
  }

  // --- Resume. ---

  [[nodiscard]] std::string ResumeGroup() const {
    if (WideKind(cell_.kind))
      return "all";
    return target_ == "arm_move" ? "arm" : "tools";
  }

  void StartResume() {
    OwnerRig &rig = *rig_;
    const std::uint64_t row = next_row_++;
    CanonicalValue::Object members = fx::LoadP1Members("resume_motion");
    Set(members, "group_ids", Arr({Text(ResumeGroup())}));
    Set(members, "expected_hold_revision",
        rig.owner->scope().hold_revision ? IntegerValue(static_cast<std::int64_t>(*rig.owner->scope().hold_revision))
                                         : CanonicalValue());
    Set(members, "request_key", Text("e12000000000000000000000000000" + std::to_string(10 + row)));
    rig.Command(row, "resume_motion", std::move(members));
    resume_row_ = row;
  }

  /// Follows the Resume to its end: its checks, recoveries and release
  /// answered, the host's released scope pushed; the node's submits then.
  std::string FinishResume(const std::uint64_t row, const bool pressed_during_cleanup) {
    OwnerRig &rig = *rig_;
    std::string prefix;
    if (pressed_during_cleanup) {
      const auto &steps = rig.progress.steps[row];
      if (std::find(steps.begin(), steps.end(), std::string(kWaitingForStopToSettle)) != steps.end())
        prefix = "waits+";
    }
    if (rig.progress.ended.contains(row) && rig.progress.ended.at(row).has_value())
      return prefix + "refused:" + std::string(rig.progress.ended.at(row)->code());
    rig.AnswerAttention();
    AnswerCloses();
    AnswerRecoveries();
    for (const auto *release : rig.Sent("release_program_selection"))
      if (answered_.insert(release->request_id).second)
        rig.engine.Answer(release->request_id);
    rig.engine.Settle();
    if (rig.progress.ended.contains(row) && rig.progress.ended.at(row).has_value())
      return prefix + "refused:" + std::string(rig.progress.ended.at(row)->code());
    if (!rig.progress.ended.contains(row))
      return prefix + "pending";
    ScopeFact released;
    released.revision = 3U;
    PostScope(rig, released);
    // A not-entered node behind a sibling the Resume replanned: the sibling
    // completes, the Sequence reaches the node.
    if (cell_.state == State::kNotEntered && rig.Submits(target_) == 0U && SiblingRunningMotion())
      PostSucceeded(rig, sibling_);
    return prefix + "attempts:" + std::to_string(rig.Submits(target_));
  }

  std::string Resume() {
    OwnerRig &rig = *rig_;
    if (RunStateTerminal(rig.owner->state())) {
      StartResume();
      const auto row = *resume_row_;
      return rig.progress.ended.contains(row) && rig.progress.ended.at(row).has_value()
                 ? "refused:" + std::string(rig.progress.ended.at(row)->code())
                 : "accepted_after_end";
    }
    if (cell_.kind == Kind::kHalt) {
      // Execute (STOP_PROFILES.md "Stop and resume"; spec 400): the Halt is
      // released at its revision; the held motion then needs its Run.
      const std::uint64_t row = next_row_++;
      CanonicalValue::Object members = fx::LoadP1Members("resume_halt");
      Set(members, "expected_run_revision", IntegerValue(static_cast<std::int64_t>(rig.owner->revision())));
      rig.Command(row, "resume_halt", std::move(members));
      if (rig.progress.ended.contains(row) && rig.progress.ended.at(row).has_value())
        return "execute_refused:" + std::string(rig.progress.ended.at(row)->code());
      for (const auto *release : rig.Sent("release_halt"))
        if (answered_.insert(release->request_id).second)
          rig.engine.Answer(release->request_id);
      rig.engine.Settle();
      ScopeFact after = Scope({});
      after.frozen = "none";
      after.revision = 3U;
      // The operator holds survive the Halt's release; a Start the Halt
      // held before admission was never admitted and is not held.
      std::set<std::string> held;
      for (const auto &node : after.held) {
        // The node's own hold decides (not the run's last record).
        const auto *hold = rig.Hold(node);
        if (rig.owner->NodeStatuses().at(node) == "held" && hold != nullptr &&
            hold->outcome.kind != StopOutcomeKind::kHoldAdmission)
          held.insert(node);
      }
      after.held = held;
      PostScope(rig, after);
      const std::size_t submits = rig.Submits(target_);
      // OD-438: a Start the Halt held before admission is entered again on
      // Execute's own F3, before any other node's Run (no later F3 needed).
      if (held.empty() || cell_.state == State::kHeldBeforeAdmission)
        return "execute+attempts:" + std::to_string(submits);
      StartResume();
      return "execute+" + FinishResume(*resume_row_, false);
    }
    StartResume();
    return FinishResume(*resume_row_, false);
  }

  const Cell &cell_;
  std::unique_ptr<OwnerRig> rig_;
  std::string target_;
  std::string sibling_;
  std::set<std::uint64_t> answered_;
  std::uint64_t next_row_{1U};
  std::optional<std::uint64_t> resume_row_;
  std::string resume_during_cleanup_;
  std::optional<CellOutcome> observed_during_cleanup_;
};

// ---------------------------------------------------------------------------
// The expected outcomes.
// ---------------------------------------------------------------------------

using K = Kind;
using S = State;
using M = Moment;

CellOutcome O(std::string status, std::string run, std::string recorded, std::string resume) {
  return CellOutcome{std::move(status), std::move(run), std::move(recorded), std::move(resume)};
}

// The citations, once.
constexpr const char *kHoldCite =
    "E12 (model §1): recorded once from pushed facts; §2.8 classification `hold for intervention` for "
    "`ordinary_operator_stop` (stop_outcome.hpp); E12 + STOP_PROFILES.md: Resume replans from the stopped state "
    "(a new attempt)";
constexpr const char *kHoldCleanupCite =
    "E12: recorded on the decided assessment (OD-570); OD-396/§2.8: a Resume pressed during "
    "cleanup waits as the visible step, then replans";
constexpr const char *kRuleHoldCite =
    "§2.7 `after_stop: hold` is a recorded hold (rule's Stop keeps the row Stopped for Resume, "
    "resource_addressed_kernel_io_rules.cpp:895-898); otherwise as an operator Stop (E12)";
constexpr const char *kStopNodeCite =
    "INTERRUPTS.md 'Stop motion groups': stops groups the same way as the operator's Stop, they stay stopped until "
    "the operator's Run; the Kernel classes it an operator hold (kernel_status.cpp:735-741)";
constexpr const char *kRuleFailCite =
    "§2.7: `after_stop: fail_node` reaches the tree as the node's result; kernel_status.cpp:739: "
    "`ordinary_program_stop`; §2.8 classification `fail`; no hold, so nothing to Resume";
constexpr const char *kHaltCite =
    "STOP_PROFILES.md: every Stop level stops the robot (Halt included); §2.7 motion contained at once; "
    "E12 recorded once; Execute releases the Halt, the motion stays held until its Run, which replans "
    "(test_program_run_owner.py halt_then_execute_keeps_motion_stopped_until_resume)";
constexpr const char *kEndCite =
    "E4 + §2.3 table: a Program Stop or Reset cancels an opened request and records its result `interrupted` once "
    "the cancel is confirmed; D4: the tree returns when that result is recorded; the run ends `stopped`; "
    "new work is refused";
constexpr const char *kNotEnteredCite =
    "§2.8: a node not entered has nothing to record; E4: a node held before it was entered is not started, as if "
    "it never ran: the tree resumes before it and enters it once (one attempt)";
constexpr const char *kAdmissionCite =
    "E4 + §2.3 table row 1: the element held its Start before admission, nothing done; §2.8 `hold before "
    "admission`; the tree resumes before it and enters it again (a fresh request)";
constexpr const char *kEndedChildCite =
    "D4 (model §4 / §2.3 'When a parent ends a child'): the ended child's request follows E4: cancelled, its "
    "result recorded (`interrupted`) once the cancel is confirmed; the parent then returns and the tree goes on "
    "(here it fails with the other child's failure)";


std::vector<Cell> Table() {
  std::vector<Cell> cells;
  const auto na = [&](K k, S s, M m, const char *why) { cells.push_back(Cell{k, s, m, std::nullopt, why}); };
  const auto row = [&](K k, S s, M m, CellOutcome o, const char *why, const char *todo = nullptr) {
    cells.push_back(Cell{k, s, m, std::move(o), why, todo});
  };
  constexpr const char *kRefusedEnded = "refused:program_selection_not_releasable";
  for (const K k : {K::kGroupStop, K::kStopAll, K::kRuleHold, K::kRuleFail, K::kStopNode, K::kHalt,
                    K::kProgramStop, K::kReset}) {
    // The run state while another node keeps its operator hold (Stop all
    // stops the sibling too: its hold is an intervention, E12).
    const std::string held_run = k == K::kStopAll ? "intervention_required" : "running";

    // --- Not entered (Sequence arm_move, tool_move; the node is tool_move,
    // arm_move runs). ---
    na(k, S::kNotEntered, M::kAfterSend, "a node not entered has sent nothing (E3: the request leaves at entry)");
    if (HoldKind(k)) {
      row(k, S::kNotEntered, M::kBeforeSend, O("idle", held_run, "none", "attempts:1"), kNotEnteredCite);
      if (k == K::kStopAll)
        row(k, S::kNotEntered, M::kDuringCleanup, O("idle", "intervention_required", "none", "waits+attempts:1"),
            "E12: also during cleanup and for nodes with nothing in flight (here nothing to record); OD-396: the "
            "Resume pressed during the sibling's cleanup waits as the visible step, then the tree enters the node "
            "once");
      else
        na(k, S::kNotEntered, M::kDuringCleanup,
           "the kind's scope covers only the node's own group: no other node's cleanup to fall into");
    } else if (k == K::kRuleFail) {
      row(k, S::kNotEntered, M::kBeforeSend, O("running", "running", "none", "refused:selection_not_held"),
          "§2.7: a `fail_node` rule acts on the motion it stops and holds nothing: the node not yet entered is "
          "entered when the tree reaches it (E2); nothing is held, so Resume has nothing to release");
      na(k, S::kNotEntered, M::kDuringCleanup, "a `fail_node` rule holds nothing: no Stop cleanup to fall into");
    } else if (k == K::kHalt) {
      row(k, S::kNotEntered, M::kBeforeSend, O("idle", "halted", "none", "execute+attempts:1"),
          "OD-423/E4: Halt pauses the tree, nothing is entered while halted; §2.8 nothing to record; Execute, then "
          "the stopped sibling's Run (it replans, kHaltCite), then the tree enters the node once");
      row(k, S::kNotEntered, M::kDuringCleanup, O("idle", "halted", "none", "execute+attempts:1"),
          "as before_send: the sibling's pending cleanup changes nothing for a node not entered (E12)");
    } else {
      row(k, S::kNotEntered, M::kBeforeSend, O("idle", "stopped", "none", kRefusedEnded),
          "E4: a Program Stop/Reset ends the run; a node never entered stays not started (§2.8 nothing to record); "
          "new work is refused (test_program_run_owner.py program_stop_refuses_new_work)");
      row(k, S::kNotEntered, M::kDuringCleanup, O("idle", "stopped", "none", kRefusedEnded),
          "as before_send; D4: the run's end waits for the ended sibling's decided assessment, then ends");
    }

    // --- Held before admission (Parallel; the node is arm_move; the Kernel
    // refused its Start `program_node_stop_fence_active`). The run status
    // shows such a node `waiting` (RunOwner::OnLeafFinished, kNotStarted),
    // or not started once the run ends (OD-438). ---
    na(k, S::kHeldBeforeAdmission, M::kAfterSend, "a Start admitted by the element is the running state");
    if (k == K::kRuleFail) {
      na(k, S::kHeldBeforeAdmission, M::kBeforeSend,
         "a `fail_node` rule's Stop is the Program's own and holds no node, so the element's Stop fence never holds "
         "a Start for it (kernel_global_io_rules.cpp:1040; kernel_operations.cpp:2818-2824)");
      na(k, S::kHeldBeforeAdmission, M::kDuringCleanup, "as before_send");
    } else if (HoldKind(k)) {
      row(k, S::kHeldBeforeAdmission, M::kBeforeSend, O("waiting", held_run, "hold_admission", "attempts:2"),
          kAdmissionCite);
      if (k == K::kStopAll)
        row(k, S::kHeldBeforeAdmission, M::kDuringCleanup,
            O("waiting", "intervention_required", "hold_admission", "waits+attempts:2"),
            "as before_send; E12: also during the sibling's cleanup; OD-396: the Resume pressed then waits");
      else
        na(k, S::kHeldBeforeAdmission, M::kDuringCleanup,
           "the kind's scope covers only the node's own group: no other node's cleanup to fall into");
    } else if (k == K::kHalt) {
      constexpr const char *kHaltAdmissionCite =
          "E4 + §2.3 table row 1, OD-438: Execute re-enters a Start the Halt held before admission once the "
          "released F3 no longer holds it (the cell posts that F3); no Run needed";
      row(k, S::kHeldBeforeAdmission, M::kBeforeSend, O("held", "halted", "hold_admission", "execute+attempts:2"),
          kHaltAdmissionCite);
      row(k, S::kHeldBeforeAdmission, M::kDuringCleanup, O("held", "halted", "hold_admission", "execute+attempts:2"),
          "as before_send; E12: also during the sibling's cleanup");
    } else {
      row(k, S::kHeldBeforeAdmission, M::kBeforeSend, O("idle", "stopped", "none", kRefusedEnded),
          "E4, OD-438: not started, as if it never ran: nothing recorded; the run ends stopped; new work refused");
      row(k, S::kHeldBeforeAdmission, M::kDuringCleanup, O("idle", "stopped", "none", kRefusedEnded),
          "as before_send");
    }

    // --- A motion running (Parallel; the node is arm_move). ---
    na(k, S::kMotion, M::kBeforeSend,
       "a running motion was sent; the Stop before its send is the not-entered or held-before-admission cell");
    if (HoldKind(k)) {
      const char *cite = k == K::kRuleHold ? kRuleHoldCite : k == K::kStopNode ? kStopNodeCite : kHoldCite;
      row(k, S::kMotion, M::kAfterSend, O("held", "intervention_required", "hold_intervention", "attempts:2"), cite);
      row(k, S::kMotion, M::kDuringCleanup,
          O("held", "intervention_required", "hold_intervention", "waits+attempts:2"), kHoldCleanupCite);
    } else if (k == K::kRuleFail) {
      // The node a `fail_node` rule failed shows `failed` (OnLeafFinished, a
      // recorded fail).
      row(k, S::kMotion, M::kAfterSend, O("failed", "failed(interrupt_fault)", "fail", kRefusedEnded),
          kRuleFailCite);
      row(k, S::kMotion, M::kDuringCleanup, O("failed", "failed(interrupt_fault)", "fail", kRefusedEnded),
          "as after_send; E12: recorded on the decided row (OD-570); node_actions.cpp FinishInterruption waits for the "
          "decided assessment before the node's result reaches the tree");
    } else if (k == K::kHalt) {
      row(k, S::kMotion, M::kAfterSend, O("held", "halted", "hold_intervention", "execute+attempts:2"), kHaltCite);
      row(k, S::kMotion, M::kDuringCleanup, O("held", "halted", "hold_intervention", "execute+attempts:2"),
          "as after_send; E12: recorded on the decided row; the run is halted once F3 shows no node stopping");
    } else {
      // The ended motion's own `interrupted` result is its record: the tree
      // ended it (its leaf sent the `cancel`), so the owner records no Stop
      // outcome for it (RunOwner::RecordStops skips a cancelled node).
      row(k, S::kMotion, M::kAfterSend, O("stopped", "stopped", "none", kRefusedEnded), kEndCite);
      row(k, S::kMotion, M::kDuringCleanup, O("stopped", "stopped", "none", kRefusedEnded),
          "as after_send; D4 + FinishInterruption: the ended motion waits for the decided assessment, its close is "
          "sent and answered, then the run ends");
    }

    // --- A non-motion node running (the rig's operator question, tool_move,
    // group `tools`; the run status shows an open question `waiting`). ---
    na(k, S::kNonMotion, M::kBeforeSend, "a running node was entered and sent; before_send is the not-entered cell");
    if (HoldKind(k)) {
      row(k, S::kNonMotion, M::kAfterSend, O("waiting+question_open", held_run, "none", "attempts:0+question_open"),
          "OD-436: an operator question stays open under a Stop (the operator can still answer; the tree acts on "
          "the answer after Resume); stop_outcome.hpp: the question has nothing to record");
      if (k == K::kStopAll)
        row(k, S::kNonMotion, M::kDuringCleanup,
            O("waiting+question_open", "intervention_required", "none", "waits+attempts:0+question_open"),
            "as after_send; the sibling motion's cleanup is the pending one; OD-396 the Resume waits");
      else
        na(k, S::kNonMotion, M::kDuringCleanup,
           "the kind's scope covers only the node's own group: no other node's cleanup to fall into");
    } else if (k == K::kRuleFail) {
      row(k, S::kNonMotion, M::kAfterSend,
          O("waiting+question_open", "running", "none", "refused:selection_not_held+question_open"),
          "§2.7: a `fail_node` rule acts on the motion it stops; a node that is no motion is not affected");
      na(k, S::kNonMotion, M::kDuringCleanup, "a `fail_node` rule holds nothing: no Stop cleanup to fall into");
    } else if (k == K::kHalt) {
      row(k, S::kNonMotion, M::kAfterSend,
          O("waiting+question_open", "halted", "none", "execute+attempts:0+question_open"),
          "OD-436: the question stays open under a Halt; Execute leaves it open and the tree acts on the answer "
          "then; OD-423/E4: a Halt pauses waits with the tree; nothing to record (§2.8)");
      row(k, S::kNonMotion, M::kDuringCleanup,
          O("waiting+question_open", "halted", "none", "execute+attempts:0+question_open"), "as after_send");
    } else {
      row(k, S::kNonMotion, M::kAfterSend, O("stopped", "stopped", "none", kRefusedEnded),
          "E4: 'Reset or a Program Stop ends it'; §2.3: the question is released; nothing held, the run ends "
          "stopped");
      row(k, S::kNonMotion, M::kDuringCleanup, O("stopped", "stopped", "none", kRefusedEnded),
          "as after_send; D4: the run ends once the ended motion's decided assessment arrived");
    }

    // --- A child its parent already ended (Parallel `all`: tool_move fails,
    // the Parallel ends arm_move; its cancel is sent). D4/E4: the child shows
    // only its own result; the owner records no Stop outcome for a node the
    // tree ended (RunOwner::RecordStops skips a cancelled node), whatever
    // Stop lands on it. ---
    na(k, S::kEndedChild, M::kBeforeSend, "an ended child whose request was never sent is the not-entered cell");
    if (k == K::kRuleFail) {
      row(k, S::kEndedChild, M::kAfterSend, O("stopped", "failed(owner_request_failed)", "none", kRefusedEnded),
          kEndedChildCite);
      row(k, S::kEndedChild, M::kDuringCleanup, O("stopped", "failed(owner_request_failed)", "none", kRefusedEnded),
          kEndedChildCite);
    } else if (EndKind(k)) {
      row(k, S::kEndedChild, M::kAfterSend, O("stopped", "stopped", "none", kRefusedEnded), kEndedChildCite);
      row(k, S::kEndedChild, M::kDuringCleanup, O("stopped", "stopped", "none", kRefusedEnded), kEndedChildCite);
    } else if (k == K::kHalt) {
      // OD-439: the Halt freezes what the Program does next, not its
      // bookkeeping: the child's confirmed cancel (decided F4, `interrupted`
      // result) is taken at once, its operation closed and its result
      // recorded (shown `stopped`); the Parallel returns only at Execute (the
      // run then fails).
      constexpr const char *kHaltEndedCite =
          "OD-439 (E4/D4): the ended child's result is recorded and its operation closed during the Halt; the "
          "parent returns at Execute";
      row(k, S::kEndedChild, M::kAfterSend, O("stopped", "halted", "none", "execute+attempts:1"), kHaltEndedCite);
      row(k, S::kEndedChild, M::kDuringCleanup, O("stopped", "halted", "none", "execute+attempts:1"),
          kHaltEndedCite);
    } else {
      row(k, S::kEndedChild, M::kAfterSend, O("stopped", "failed(owner_request_failed)", "none", kRefusedEnded),
          kEndedChildCite);
      row(k, S::kEndedChild, M::kDuringCleanup,
          O("stopped", "failed(owner_request_failed)", "none", "waits+attempts:1"),
          kEndedChildCite);
    }
  }
  return cells;
}

std::string CellName(const Cell &cell) {
  return Name(cell.kind) + " x " + Name(cell.state) + " x " + Name(cell.moment);
}

// E12_TABLE_PRINT=1 prints every cell's observed outcome (calibration aid).
TEST(E12StopOutcomeTable, EveryCellRecordsItsOneExpectedOutcome) {
  static_cast<void>(kNoSampleAnswers);
  const bool print = std::getenv("E12_TABLE_PRINT") != nullptr;
  const auto cells = Table();
  std::size_t applicable = 0U;
  std::size_t todo = 0U;
  for (const auto &cell : cells) {
    if (!cell.expected.has_value())
      continue;
    ++applicable;
    todo += cell.todo != nullptr;
    SCOPED_TRACE(CellName(cell) + "  [" + cell.why + "]" + (cell.todo ? std::string("  ") + cell.todo : ""));
    CellRun run(cell);
    const CellOutcome observed = run.Run();
    if (print)
      std::cout << "E12CELL " << CellName(cell) << " observed=" << observed << " expected=" << *cell.expected
                << (cell.todo ? " TODO" : "") << "\n";
    EXPECT_EQ(observed, *cell.expected);
  }
  // 8 kinds x 5 states x 3 moments.
  EXPECT_EQ(cells.size(), 120U);
  EXPECT_EQ(applicable, 67U);
  if (print)
    std::cout << "E12CELLS applicable=" << applicable << " todo=" << todo
              << " na=" << cells.size() - applicable << "\n";
}

// E12: once. No cell records a node's Stop outcome twice (per attempt and
// Stop event).
TEST(E12StopOutcomeTable, NoCellRecordsANodesOutcomeTwice) {
  for (const auto &cell : Table()) {
    if (!cell.expected.has_value())
      continue;
    SCOPED_TRACE(CellName(cell));
    CellRun run(cell);
    const CellOutcome observed = run.Run();
    EXPECT_EQ(observed.recorded.find('*'), std::string::npos) << observed;
  }
}

TEST(E12StopOutcomeTable, RecordsOneOutcomeFromTheDecidedResetRetirement) {
  for (const bool stop_waiting_when_reset_begins : {false, true}) {
    SCOPED_TRACE(stop_waiting_when_reset_begins ? "existing Stop" : "Reset starts its own Stop");
    OwnerRig rig;
    const std::string node = "arm_move";
    rig.Accept(rig.Submit(node));
    if (stop_waiting_when_reset_begins)
      PostAssessment(rig, node, "ordinary_operator_stop", true);
    // The submit reports the interruption at revision 4. In the own-Stop
    // case the first assessment the engine sees for it is the retirement.
    PostInterrupted(rig, node);
    ASSERT_EQ(rig.Hold(node), nullptr);

    PostAssessment(rig, node, "ordinary_operator_stop", false, 5);
    const auto *hold = rig.Hold(node);
    ASSERT_NE(hold, nullptr);
    EXPECT_EQ(hold->outcome.kind, StopOutcomeKind::kHoldIntervention);
    EXPECT_EQ(hold->stop_event_id, std::optional<std::int64_t>(2));
    EXPECT_TRUE(hold->outcome.has_assessment);
    const auto revision = rig.owner->revision();

    PostAssessment(rig, node, "ordinary_operator_stop", false, 5);
    EXPECT_EQ(rig.owner->revision(), revision);
    EXPECT_EQ(rig.Hold(node), hold);
  }
}

// OD-439: a Halt freezes what the Program does next, not its bookkeeping. A
// Parallel `all` whose `tool_move` is refused ends `arm_move` (D4); a Halt
// lands before its cancel is confirmed. The confirmed cancel's result is
// taken during the Halt: the operation's close is sent and the node shows
// `stopped`; the Parallel returns (the run fails) only after Execute.
TEST(E12StopOutcomeTable, AHaltRecordsAnEndedChildsResultAndReturnsTheParentAtExecute) {
  OwnerRig rig;
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.Sent("cancel").size(), 1U);
  ScopeFact halt;
  halt.held = {"arm_move", "tool_move"};
  halt.stopping = {"arm_move"};
  halt.frozen = "halt";
  halt.revision = 2U;
  PostScope(rig, halt);
  rig.Result(rig.Sent("cancel")[0]->request_id, {{"outcome", Text("cancelling")}});
  PostAssessment(rig, "arm_move", "ordinary_operator_stop", false);
  PostInterrupted(rig, "arm_move");
  halt.stopping = {};
  PostScope(rig, halt);
  ASSERT_EQ(rig.Sent("close_operation").size(), 1U);  // the close, during the Halt
  AcceptClose(rig, rig.Sent("close_operation")[0]->request_id);
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "stopped");
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  // Execute: the Halt released, the Parallel returns with tool_move's failure.
  CanonicalValue::Object members = fx::LoadP1Members("resume_halt");
  Set(members, "expected_run_revision", IntegerValue(static_cast<std::int64_t>(rig.owner->revision())));
  rig.Command(1U, "resume_halt", std::move(members));
  for (const auto *release : rig.Sent("release_halt"))
    rig.engine.Answer(release->request_id);
  rig.engine.Settle();
  ScopeFact released;
  released.revision = 3U;
  PostScope(rig, released);
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
}

// --- The two defects the table found (D1, D2), fixed; kept as regressions. ---

// D1, minimal reproduction: no Stop at all. A Parallel `all` whose
// `tool_move` is refused ends `arm_move` (D4); the host's cancel stops its
// operation as the Kernel's operator `stop`, so arm_move's last F4 is the
// real sample `operation_assessment_settled` (`ordinary_operator_stop`), then
// its `interrupted` result (`motion_interrupted_resident`); its close is
// accepted. Model (D4, E4): arm_move's result `interrupted` is recorded, no
// Stop outcome, no offer; the run fails with tool_move's failure.
TEST(E12StopOutcomeDefects, AChildItsParentEndedIsNotRecordedAsAnOperatorHold) {
  OwnerRig rig;
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");
  ASSERT_EQ(rig.Sent("cancel").size(), 1U);
  rig.Result(rig.Sent("cancel")[0]->request_id, {{"outcome", Text("cancelling")}});
  PostAssessment(rig, "arm_move", "ordinary_operator_stop", false);
  PostInterrupted(rig, "arm_move");
  for (const auto *close : rig.Sent("close_operation"))
    AcceptClose(rig, close->request_id);
  EXPECT_EQ(rig.owner->state(), RunState::kFailed);
  EXPECT_EQ(rig.Hold("arm_move"), nullptr);
  EXPECT_NE(rig.owner->NodeStatuses().at("arm_move"), "failed");
  EXPECT_TRUE(rig.owner->Offers().empty());
}

// D2, minimal reproduction: a Program Stop (F3 `program_end`, sample
// `run_scope_settled`) of a run whose two motions run; the ended motions'
// facts are the Kernel's (end_program_run is operator-attributed, so the
// class is `ordinary_operator_stop`). Model (E4, §2.3): each motion's result
// `interrupted` is recorded once its cancel is confirmed; no operator hold.
TEST(E12StopOutcomeDefects, AProgramStopRecordsNoOperatorHold) {
  OwnerRig rig;
  ScopeFact end;
  end.held = {"arm_move", "tool_move"};
  end.stopping = end.held;
  end.frozen = "program_end";
  PostScope(rig, end);
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  for (const auto *node : {"arm_move", "tool_move"})
    PostAssessment(rig, node, "ordinary_operator_stop", false);
  for (const auto *node : {"arm_move", "tool_move"})
    PostInterrupted(rig, node);
  for (const auto *close : rig.Sent("close_operation"))
    AcceptClose(rig, close->request_id);
  end.stopping = {};
  PostScope(rig, end);
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  for (const auto *node : {"arm_move", "tool_move"})
    EXPECT_EQ(rig.Hold(node), nullptr) << node;
  EXPECT_TRUE(rig.owner->Offers().empty());
}

/// OD-650 (4a): the run's value source, its baseline refused by the host as
/// a lane-free cell without a value source refuses it
/// (EnsureAppliedProgramBlackboardContext: `stale_generation`,
/// `program_bb_source_not_installed`): the publisher latches its fault
/// (ValuePublisher::OnResult) and hands it to the run owner.
void RefusedBaseline(OwnerRig &rig, ValuePublisher &publisher) {
  ASSERT_FALSE(rig.rig.store->Subscribe({NodeOutcomeKey("arm_move")}, publisher).has_value());
  ASSERT_FALSE(rig.rig.frames.frames.empty());
  const HeldEvent refusal = RefusalFrame(LinkId::kExecutionHost, 1U, "stale_generation", {},
                                         ErrorReason::program_bb_source_not_installed, "execution_host");
  std::vector<PublicationFrame> next;
  EXPECT_EQ(publisher.OnResult(rig.rig.frames.frames.front(), *refusal.frame().l1_result(), next),
            FrameOutcome::kLost);
  rig.engine.Settle();
}

/// The run's Forced Program End answered, then the host's `program_end`
/// scope (`posted`: already) settles every motion.
void ProgramEndSettles(OwnerRig &rig, const bool posted = false) {
  const auto stops = rig.Sent("stop_program_run");
  ASSERT_EQ(stops.size(), 1U);
  if (stops[0]->urgent_seq.has_value()) {
    ASSERT_TRUE(rig.engine.loop.UrgentAccepted(*stops[0]->urgent_seq));
  }
  rig.engine.Answer(stops[0]->request_id);
  rig.engine.Settle();
  ScopeFact end;
  end.held = {"arm_move", "tool_move"};
  end.stopping = end.held;
  end.frozen = "program_end";
  if (!posted)
    PostScope(rig, end);
  for (const auto *cancel : rig.Sent("cancel"))
    rig.Result(cancel->request_id, {{"outcome", Text("cancelling")}});
  for (const auto *node : {"arm_move", "tool_move"})
    PostAssessment(rig, node, "ordinary_operator_stop", false);
  for (const auto *node : {"arm_move", "tool_move"})
    PostInterrupted(rig, node);
  for (const auto *close : rig.Sent("close_operation"))
    AcceptClose(rig, close->request_id);
  end.stopping = {};
  PostScope(rig, end);
}

/// The History `program_run_finished` the cycle owner writes at the run's
/// end (CycleOwner::OnRunEnded).
[[nodiscard]] CanonicalValue RunFinished(OwnerRig &rig) {
  RecordRunFinished(*rig.history, *rig.owner, rig.owner->StatusObject(), 7U, rig.owner->state());
  return rig.records.events.back();
}

[[nodiscard]] OwnerRigOptions Recorded() {
  OwnerRigOptions options;
  options.history = true;
  return options;
}

// A run's late ticks are one count in its end, absent when none was late.
TEST(E12StopOutcomeDefects, TheRunsEndCountsItsLateTicks) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, Recorded());
  const auto facts = [&rig](const LateCounts &late) {
    RecordRunFinished(*rig.history, *rig.owner, rig.owner->StatusObject(), 7U, rig.owner->state(), late);
    return *rig.records.events.back().find_object_member("facts");
  };
  const CanonicalValue late = facts(LateCounts{3U, 12'500'000, 2U});
  ASSERT_NE(late.find_object_member("late_ticks"), nullptr);
  EXPECT_EQ(*late.find_object_member("late_ticks"), CanonicalValue(3.0));
  EXPECT_EQ(*late.find_object_member("longest_tick_ms"), CanonicalValue(12.5));
  const CanonicalValue none = facts({});
  EXPECT_EQ(none.find_object_member("late_ticks"), nullptr);
  EXPECT_EQ(none.find_object_member("longest_tick_ms"), nullptr);
}

// OD-650 (4a): a value publication fault is the engine's own Forced Program
// End (its `stop_program_run`, then the host's `program_end`). The engine
// ended the run: it ends failed with the fault as its typed cause, the
// host's refusal nested in it, never `stopped` by an operator.
TEST(E12StopOutcomeDefects, AValuePublicationFaultEndsTheRunFailedWithTheFaultAsItsCause) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, Recorded());
  ValuePublisher publisher(RunScope(), 1U, rig.owner.get());
  RefusedBaseline(rig, publisher);
  ProgramEndSettles(rig);
  ASSERT_EQ(rig.owner->state(), RunState::kFailed);
  ASSERT_TRUE(rig.owner->reason().has_value());
  EXPECT_EQ(rig.owner->reason()->code(), codes::kProgramBbkeyPublicationFailed);
  EXPECT_EQ(rig.owner->reason()->error().producer()->string_view(), kEngineProducer);
  const Object status = rig.owner->StatusObject();
  const CanonicalValue &run_end = Member(status, "run_end");
  ASSERT_TRUE(run_end.is_object());
  EXPECT_EQ(Member(run_end.as_object(), "end_reason"), Text("failed"));
  const CanonicalValue &details = Member(run_end.as_object(), "details");
  EXPECT_EQ(details.find_object_member("stopped_by"), nullptr);
  const CanonicalValue &error = Member(details.as_object(), "error");
  EXPECT_EQ(Member(error.as_object(), "code"), Text("program_bbkey_publication_failed"));
  const CanonicalValue &cause = Member(error.as_object(), "cause");
  ASSERT_TRUE(cause.is_object());
  EXPECT_EQ(Member(cause.as_object(), "code"), Text("stale_generation"));
  EXPECT_EQ(Member(cause.as_object(), "reason"), Text("program_bb_source_not_installed"));
  const CanonicalValue finished = RunFinished(rig);
  EXPECT_EQ(Member(finished.as_object(), "outcome"), Text("failed"));
  EXPECT_EQ(Member(Member(finished.as_object(), "error").as_object(), "code"),
            Text("program_bbkey_publication_failed"));
}

// OD-650 (4a) round 2, first cause wins: an operator Stop already ends the
// run when its publication faults. The run ends stopped by the operator;
// the fault, which came before the run's History end is written (once), is
// that end's error. (A fault after that write is latched only.)
TEST(E12StopOutcomeDefects, APublicationFaultAfterAnOperatorStopKeepsTheStopAndIsRecorded) {
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, Recorded());
  ScopeFact end;
  end.held = {"arm_move", "tool_move"};
  end.stopping = end.held;
  end.frozen = "program_end";
  PostScope(rig, end);
  ASSERT_EQ(rig.owner->state(), RunState::kStopping);
  ValuePublisher publisher(RunScope(), 1U, rig.owner.get());
  RefusedBaseline(rig, publisher);
  EXPECT_FALSE(rig.owner->reason().has_value());
  ASSERT_TRUE(rig.owner->fault_after_end().has_value());
  EXPECT_EQ(rig.owner->fault_after_end()->code(), codes::kProgramBbkeyPublicationFailed);
  ProgramEndSettles(rig, true);
  ASSERT_EQ(rig.owner->state(), RunState::kStopped);
  const Object status = rig.owner->StatusObject();
  const CanonicalValue &run_end = Member(status, "run_end");
  EXPECT_EQ(Member(run_end.as_object(), "end_reason"), Text("stopped"));
  EXPECT_EQ(Member(Member(run_end.as_object(), "details").as_object(), "stopped_by"), Text("operator"));
  const CanonicalValue finished = RunFinished(rig);
  EXPECT_EQ(Member(finished.as_object(), "outcome"), Text("stopped"));
  const CanonicalValue &error = Member(finished.as_object(), "error");
  ASSERT_TRUE(error.is_object());
  EXPECT_EQ(Member(error.as_object(), "code"), Text("program_bbkey_publication_failed"));
  EXPECT_EQ(Member(Member(error.as_object(), "cause").as_object(), "reason"),
            Text("program_bb_source_not_installed"));
}


// --- OD-464 (1) on the bin-picking template's shape (model §2.8). ---
//
// The rig is Fallback[arm_move (the pick), tool_move (Mark part failed of
// the part in key `part`)]. Today's rule, decided for bin picking: a Stop the
// Program's own configuration requested that does not hold the pick (a
// `fail_node` rule's Stop, `ordinary_program_stop`) fails the pick, so the
// Fallback runs Mark part failed; a holding Stop (an operator Stop) and a
// Halt record no failure and mark nothing. Nothing in the engine changed for
// this; the tests prove it.

[[nodiscard]] OwnerRigOptions BinPickShape() {
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kFallback;
  options.tool_marks_part = true;
  return options;
}

[[nodiscard]] std::unique_ptr<OwnerRig> BinPickRig() {
  return std::make_unique<OwnerRig>(RecoveryPolicy::kFail, false, std::map<std::string, std::string, std::less<>>{},
                                    false, BinPickShape());
}

void AnswerAllCloses(OwnerRig &rig, std::set<std::uint64_t> &answered) {
  for (const auto *close : rig.Sent("close_operation"))
    if (answered.insert(close->request_id).second)
      AcceptClose(rig, close->request_id);
}

TEST(BinPickTemplateStop, AProgramStopThatDoesNotHoldThePickFailsItAndMarkPartFailedRuns) {
  auto owned = BinPickRig();
  OwnerRig &rig = *owned;
  ASSERT_EQ(rig.Submits("arm_move"), 1U);
  ASSERT_TRUE(rig.Sent("mark_part").empty());
  // The `fail_node` rule's Stop of the pick's motion: nothing held.
  ScopeFact stopping;
  stopping.stopping = {"arm_move"};
  PostScope(rig, stopping);
  PostAssessment(rig, "arm_move", "ordinary_program_stop", false);
  PostInterrupted(rig, "arm_move", "interrupt_fault");
  PostScope(rig, ScopeFact{});
  std::set<std::uint64_t> answered;
  AnswerAllCloses(rig, answered);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "failed");
  const auto marks = rig.Sent("mark_part");
  ASSERT_EQ(marks.size(), 1U);
  ASSERT_TRUE(marks[0]->node.has_value());
  EXPECT_EQ(marks[0]->node->node_instance_id, "tool_move");
  EXPECT_EQ(marks[0]->element, (CanonicalValue::Object{{"component_id", Text("bin_camera")},
                                                       {"kind", Text("perception")}}));
  EXPECT_EQ(marks[0]->members, (CanonicalValue::Object{{"part_key", Text("bin_camera.part.1.0")}}));
  rig.Result(marks[0]->request_id, {});
  EXPECT_EQ(rig.owner->NodeStatuses().at("tool_move"), "succeeded");
  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
}

TEST(BinPickTemplateStop, AnOperatorStopHoldsThePickAndMarksNothing) {
  auto owned = BinPickRig();
  OwnerRig &rig = *owned;
  ScopeFact held;
  held.held = {"arm_move"};
  held.stopping = {"arm_move"};
  PostScope(rig, held);
  PostAssessment(rig, "arm_move", "ordinary_operator_stop", false);
  PostInterrupted(rig, "arm_move");
  held.stopping = {};
  PostScope(rig, held);
  std::set<std::uint64_t> answered;
  AnswerAllCloses(rig, answered);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  EXPECT_TRUE(rig.Sent("mark_part").empty());
}

TEST(BinPickTemplateStop, AHaltMarksNothing) {
  auto owned = BinPickRig();
  OwnerRig &rig = *owned;
  ScopeFact halt;
  halt.held = {"arm_move", "tool_move"};
  halt.stopping = {"arm_move"};
  halt.frozen = "halt";
  PostScope(rig, halt);
  PostAssessment(rig, "arm_move", "ordinary_operator_stop", false);
  PostInterrupted(rig, "arm_move");
  halt.stopping = {};
  PostScope(rig, halt);
  std::set<std::uint64_t> answered;
  AnswerAllCloses(rig, answered);
  EXPECT_EQ(rig.owner->state(), RunState::kHalted);
  EXPECT_EQ(rig.owner->NodeStatuses().at("arm_move"), "held");
  EXPECT_TRUE(rig.Sent("mark_part").empty());
}

}  // namespace
}  // namespace manyforge::program_engine::test
