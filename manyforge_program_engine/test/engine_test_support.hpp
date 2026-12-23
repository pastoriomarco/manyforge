#pragma once

// Test support for the Program engine: a fake monotonic clock (ADR-0004: no
// sleep, time is advanced by the test), a recording log, a fake link sender
// and scripted test leaves. Frames arrive at the loop on the test's thread
// (EventLoop::Admit then Arrive, as a link port's read step hands them on,
// OD-470 (aw)); deadlines are served turn by turn. Requests and frames are
// the typed link frames (link_frame_support.hpp).

#include <gtest/gtest.h>

#include "link_frame_support.hpp"

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {

inline constexpr Nanoseconds kMs = kMillisecond;

class FakeClock final : public MonotonicClock {
 public:
  [[nodiscard]] Nanoseconds Now() const noexcept override {
    return now_.load(std::memory_order_acquire);
  }
  void Advance(const Nanoseconds by) {
    now_.fetch_add(by, std::memory_order_acq_rel);
  }

 private:
  std::atomic<Nanoseconds> now_{1'000 * kSecond};
};

class RecordingLog final : public LogSink {
 public:
  void Line(core::LogSeverity, const std::string_view code,
            std::string text) noexcept override {
    lines.emplace_back(std::string(code), std::move(text));
  }
  std::vector<std::pair<std::string, std::string>> lines;
};

/// The execution host's two links from the engine (OD-541): L1 and the
/// urgent link. An engine Stop takes its L1 request id here
/// (ReserveL1RequestId, the same numbering as L1's frames) and is recorded
/// in `sent` like an L1 request when it leaves on the urgent link, with its
/// `urgent_seq`. The host's acceptance is the test's
/// (`loop.UrgentAccepted(seq)`); its L1 answers come under the request id,
/// as today.
class FakeSender final : public RequestSender, public UrgentSender {
 public:
  std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request, const std::optional<RunId> run,
                                               const link::NodeAddressIn *node) override {
    if (refusal.has_value())
      return *refusal;
    SentRequest recorded = Recorded(request, next++, run, node);
    if (on_send)
      on_send(recorded);
    sent.push_back(std::move(recorded));
    return sent.back().request_id;
  }
  std::variant<std::uint64_t, TypedError> ReserveL1RequestId() override {
    if (refusal.has_value())
      return *refusal;
    return next++;
  }
  std::variant<std::span<const std::uint8_t>, TypedError> EncodeStop(const OutgoingRequest &request,
                                                                     const std::uint64_t l1_request_id,
                                                                     const std::optional<RunId> run) override {
    // Recorded now, while the request's views live; the command's bytes are
    // a token the loop copies when it queues the Stop.
    encoded[l1_request_id] = Recorded(request, l1_request_id, run, nullptr);
    command = {static_cast<std::uint8_t>(l1_request_id)};
    return std::span<const std::uint8_t>(command);
  }
  std::variant<std::uint64_t, TypedError> SendStop(const std::span<const std::uint8_t>, const std::uint64_t l1_request_id,
                                                   const RunId) override {
    if (urgent_refusal.has_value())
      return *urgent_refusal;
    SentRequest recorded = std::move(encoded.at(l1_request_id));
    encoded.erase(l1_request_id);
    recorded.urgent_seq = next_seq++;
    if (on_send)
      on_send(recorded);
    sent.push_back(std::move(recorded));
    return *sent.back().urgent_seq;
  }
  void SendRunCapacity(const RunId run, const std::uint32_t routes, const bool closed) override {
    capacities.push_back(RunCapacity{run, routes, closed});
  }
  /// The request sent with `request_id`; null when none was.
  [[nodiscard]] const SentRequest *Find(const std::uint64_t request_id) const {
    for (const auto &request : sent)
      if (request.request_id == request_id)
        return &request;
    return nullptr;
  }
  /// Called as each request leaves the loop (what was published then).
  std::function<void(const SentRequest &)> on_send;
  std::uint64_t next{1U};
  std::vector<SentRequest> sent;
  std::optional<TypedError> refusal;
  /// OD-541: the urgent link refuses the send (closed, not reading).
  std::optional<TypedError> urgent_refusal;
  std::uint64_t next_seq{1U};
  std::map<std::uint64_t, SentRequest> encoded;
  std::vector<std::uint8_t> command;
  struct RunCapacity {
    RunId run{};
    std::uint32_t routes{};
    bool closed{false};
  };
  std::vector<RunCapacity> capacities;
};

/// What a test leaf does.
struct LeafScript {
  enum class Kind {
    kInstant,      // succeeds, or fails per `fail_first` / `always_fail`
    kWaitRequest,  // sends one request and waits for its result
    kWaitSubmit,   // sends one complete target_submit and waits for its result
    kWaitCommand,  // waits for a command addressed to its attempt
    kWaitDeadline, // waits `duration` of Program time
    kWaitFact,     // waits for the fact `fact`
  };
  Kind kind{Kind::kInstant};
  /// kInstant: the first `fail_first` attempts of this node fail.
  std::uint64_t fail_first{0U};
  bool always_fail{false};
  Nanoseconds duration{0};
  FactKey fact;
  /// kWaitCommand / kWaitFact: keep waiting after each event.
  bool keep_waiting{false};
  /// On End: send a cancel and wait for its result (E4, "opened
  /// something"); otherwise ended at once.
  bool cancel_on_end{false};
  /// kWaitRequest: a refused result fails as the owner's refusal (its
  /// code, message, details and producer, as node actions' RefusalOf);
  /// otherwise by its code alone.
  bool owner_refusal{false};
  /// kWaitSubmit: the bound target the submit names (component, command
  /// target).
  std::pair<std::string, std::string> submit_target{"arm", "tcp"};
  /// kWaitRequest: a refusal with one of these codes is not started (E4: a
  /// Start held before admission), with the refusal as its reason.
  std::set<std::string, std::less<>> not_started_codes;
  /// Fake time each entry / each resume takes (simulated slow work).
  Nanoseconds advance_on_enter{0};
  std::deque<Nanoseconds> advance_on_resume;
  /// Called at each entry.
  std::function<void(const NodeAttempt &)> on_enter;
};

using Journal = std::vector<std::string>;

/// The value member of a fact frame's fact, as text ("" when it has no
/// number `value`): the fact's JSON view.
inline std::string FactValueText(const LinkFrame &frame) {
  const auto json = content_identity::parse_canonical_json(
      link::json_view::MessageToJson(FrameRoot(frame.link()),
                                     reinterpret_cast<const std::uint8_t *>(frame.message().data())),
      {content_identity::kMaximumArtifactMessageBytes, 65U});
  const CanonicalValue *value = json.find_object_member("value");
  const CanonicalValue *member = value != nullptr && value->is_object() ? value->find_object_member("value") : nullptr;
  if (member == nullptr && value != nullptr && value->is_object())
    member = value->find_object_member("sequence");  // rule_state rows (no `value` member)
  if (member == nullptr || !member->is_number())
    return {};
  return std::to_string(static_cast<long long>(member->as_number()));
}

class ScriptedLeaf final : public LeafAction {
 public:
  ScriptedLeaf(LeafScript &script, Journal &journal, FakeClock &clock,
               const std::uint64_t node_attempt_number)
      : script_(script), journal_(journal), clock_(clock),
        number_(node_attempt_number) {}

  LeafStep Enter(LeafContext &context) override {
    const std::string &id = context.attempt().node_instance_id;
    journal_.push_back("enter:" + id);
    clock_.Advance(script_.advance_on_enter);
    if (script_.on_enter)
      script_.on_enter(context.attempt());
    switch (script_.kind) {
      case LeafScript::Kind::kInstant:
        if (script_.always_fail || number_ <= script_.fail_first)
          return LeafStep::Failed(TypedError::Make("test_leaf_failed"));
        return LeafStep::Succeeded();
      case LeafScript::Kind::kWaitRequest: {
        // One request with one result (an IO element's `clear_outside_change`).
        static const link::ClearOutsideChangeCommandIn kBody{"io", "test_signal", {}};
        OutgoingRequest request;
        request.frame = OutgoingRequest::L1{{}, {link::L1Request::io_clear_outside_change, &kBody}};
        auto sent = context.Send(request);
        if (auto *failure = std::get_if<NodeFailure>(&sent))
          return LeafStep::Failed(*failure);
        request_ = std::get<RequestRef>(sent);
        return LeafStep::Running(Wait::ForRequest(*request_));
      }
      case LeafScript::Kind::kWaitSubmit:
        return Submit(context);
      case LeafScript::Kind::kWaitCommand:
        return LeafStep::Running(Wait::ForCommand());
      case LeafScript::Kind::kWaitDeadline:
        return LeafStep::Running(
            Wait::Until(context.ProgramNow() + script_.duration));
      case LeafScript::Kind::kWaitFact:
        return LeafStep::Running(Wait::ForFact(script_.fact));
    }
    return LeafStep::Succeeded();
  }

  // Judge keeps what it needs of each event (a link frame's views live for
  // its arrival turn only); Act takes them in order, as 0.4.1's resume took
  // each.
  bool Judge(LeafContext &, const RunEvent &event) override {
    judged_.push_back(Judged::Of(event));
    return true;
  }

  LeafStep Act(LeafContext &context) override {
    std::optional<LeafStep> step;
    while (!judged_.empty()) {
      const Judged event = std::move(judged_.front());
      judged_.pop_front();
      step = Take(context, event);
      if (!step->running()) {
        judged_.clear();
        break;
      }
    }
    return step.has_value() ? std::move(*step) : LeafStep::Running(Wait::ForCommand());
  }

  EndResult End(LeafContext &context) override {
    const std::string &id = context.attempt().node_instance_id;
    journal_.push_back("end:" + id);
    if (!script_.cancel_on_end || !request_.has_value())
      return EndResult::Ended();
    const link::CancelMembersIn cancel{request_->request_id, nullptr, {}};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{{}, {link::L1Request::io_cancel, &cancel}};
    auto sent = context.Send(request);
    if (std::holds_alternative<NodeFailure>(sent))
      return EndResult::Ended();
    cancel_ = std::get<RequestRef>(sent);
    return EndResult::Ending(Wait::ForRequest(*cancel_));
  }

 private:
  /// What a judged event leaves for Act.
  struct Judged {
    enum class Kind { kResult, kAccepted, kFact, kRequestFact, kLost, kCommand, kOther };
    Kind kind{Kind::kOther};
    std::optional<std::uint64_t> request_id;
    std::optional<TypedError> refusal;
    std::string value;
    std::string lost_code;

    static Judged Of(const RunEvent &event) {
      Judged judged;
      if (const auto *frame = std::get_if<LinkFrame>(&event)) {
        judged.request_id = frame->request_id();
        if (frame->is_result()) {
          judged.kind = Kind::kResult;
          if (const link::LinkError *refusal = frame->refusal())
            judged.refusal = TypedError::Of(frame->message(), *refusal);
        } else if (frame->is_fact()) {
          judged.kind = judged.request_id.has_value() ? Kind::kRequestFact : Kind::kFact;
          judged.value = FactValueText(*frame);
        } else {
          judged.kind = Kind::kAccepted;
        }
      } else if (const auto *lost = std::get_if<LinkLost>(&event)) {
        judged.kind = Kind::kLost;
        judged.lost_code = lost->closed->code;
      } else if (std::holds_alternative<Command>(event)) {
        judged.kind = Kind::kCommand;
      }
      return judged;
    }
  };

  /// kWaitSubmit: one `target_submit` as a motion node sends it (C13,
  /// OD-499 (63) R1; node_actions.cpp MotionSetTcpAction::Begin): the
  /// attribution, the node's operation (its request context, one participant
  /// on the script's bound target with its action span and execution scope,
  /// a set_tcp payload), the target's element, and its F4 may follow the
  /// result. The host answers it accepted, then its facts, then its result.
  LeafStep Submit(LeafContext &context) {
    const NodeAttempt &attempt = context.attempt();
    const std::string attempt_id = std::to_string(attempt.node_attempt_id);
    const std::string request_key = "test:" + attempt.node_instance_id + ":" + attempt_id;
    const link::RequestContextIn request_context{request_key, "test", {}};
    const auto &[component, command_target] = script_.submit_target;
    const link::TargetReferenceIn target{component, command_target, {}};
    link::ActionSpanIn span;
    span.action_source = link::ActionSource::program_node;
    span.action_span_id = attempt_id;
    span.program_run_id = attempt.program_run_id;
    span.node_instance_id = std::string_view(attempt.node_instance_id);
    span.node_attempt_id = std::string_view(attempt_id);
    const link::NodeAddressIn scope{attempt.node_attempt_id, attempt.node_instance_id, {}};
    static const link::CurrentTcpIn kCurrentTcp{};
    link::SetTcpPayloadIn payload;
    payload.tcp = {link::TcpSelector::current, &kCurrentTcp};
    link::OperationIntentParticipantIn participant;
    participant.target = &target;
    participant.required_capability_id = "execution.trajectory.execute";
    participant.action_span = &span;
    participant.payload = {link::OperationPayload::set_tcp, &payload};
    participant.execution_scope = &scope;
    link::OperationIntentIn operation;
    operation.request_context = &request_context;
    operation.program_run_id = attempt.program_run_id;
    operation.participants = {&participant, 1U};
    link::SubmitCommandIn submit;
    submit.attribution = AttributionOf(link::L1Request::target_submit);
    submit.operation = &operation;
    // The L1 row's members (BATCH-050-ROWS-2 C7): the command, no Mock script.
    link::SubmitMembersIn members;
    members.submit = &submit;
    OutgoingRequest request;
    link::ElementIn element;
    element.component_id = std::string_view(component);
    element.command_target_id = std::string_view(command_target);
    request.frame = OutgoingRequest::L1{element, {link::L1Request::target_submit, &members}};
    request.facts_follow_result = true;
    auto sent = context.Send(request);
    if (auto *failure = std::get_if<NodeFailure>(&sent))
      return LeafStep::Failed(*failure);
    request_ = std::get<RequestRef>(sent);
    return LeafStep::Running(Wait::ForRequest(*request_));
  }

  LeafStep Take(LeafContext &context, const Judged &event) {
    const std::string &id = context.attempt().node_instance_id;
    journal_.push_back("resume:" + id);
    if (!script_.advance_on_resume.empty()) {
      clock_.Advance(script_.advance_on_resume.front());
      script_.advance_on_resume.pop_front();
    }
    switch (event.kind) {
      case Judged::Kind::kResult: {
        if (cancel_.has_value() && event.request_id == cancel_->request_id)
          journal_.push_back("cancelled:" + id);
        if (!event.refusal.has_value())
          return LeafStep::Succeeded();
        const std::string code(event.refusal->code());
        if (script_.not_started_codes.contains(code))
          return LeafStep::NotStarted(*event.refusal);
        if (script_.owner_refusal)
          return LeafStep::Failed(*event.refusal);
        return LeafStep::Failed(TypedError::Make(code));
      }
      case Judged::Kind::kRequestFact:
        // A fact naming its request (F4, the operation's assessment) reaches
        // the request's waiter: the request's leaf waits on for its result.
        if ((script_.kind == LeafScript::Kind::kWaitRequest || script_.kind == LeafScript::Kind::kWaitSubmit) &&
            request_.has_value())
          return LeafStep::Running(Wait::ForRequest(cancel_.value_or(*request_)));
        [[fallthrough]];
      case Judged::Kind::kFact:
        journal_.push_back("fact:" + id + ":" + event.value);
        if (script_.keep_waiting)
          return LeafStep::Running(Wait::ForFact(script_.fact));
        return LeafStep::Succeeded();
      case Judged::Kind::kAccepted:
        // Still waiting for the result.
        return LeafStep::Running(Wait::ForRequest(cancel_.value_or(*request_)));
      case Judged::Kind::kLost:
        return LeafStep::Failed(TypedError::Make(event.lost_code));
      case Judged::Kind::kCommand:
        if (script_.keep_waiting)
          return LeafStep::Running(Wait::ForCommand());
        return LeafStep::Succeeded();
      case Judged::Kind::kOther:
        break;
    }
    return LeafStep::Succeeded();  // DeadlineReached, ValueMet.
  }

  LeafScript &script_;
  Journal &journal_;
  FakeClock &clock_;
  std::uint64_t number_;
  std::optional<RequestRef> request_;
  std::optional<RequestRef> cancel_;
  std::deque<Judged> judged_;
};

/// One script per node_instance_id; unknown leaves succeed at once.
class ScriptedLeaves final : public LeafFactory {
 public:
  ScriptedLeaves(Journal &journal, FakeClock &clock)
      : journal_(journal), clock_(clock) {}

  std::variant<std::unique_ptr<LeafAction>, NodeFailure> NewAttempt(
      const NodeSpec &leaf, const NodeAttempt &) override {
    LeafScript &script = scripts[leaf.node_instance_id];
    const std::uint64_t number = ++attempts_[leaf.node_instance_id];
    return std::unique_ptr<LeafAction>(
        std::make_unique<ScriptedLeaf>(script, journal_, clock_, number));
  }

  std::map<std::string, LeafScript> scripts;

 private:
  Journal &journal_;
  FakeClock &clock_;
  std::map<std::string, std::uint64_t> attempts_;
};

class RecordingObserver final : public RunObserver {
 public:
  void OnEvent(const RunEvent &) override { ++events; }
  void OnTickStart() override { ++tick_starts; }
  void OnLeafEntered(const NodeAttempt &attempt) override {
    entered.push_back(attempt);
  }
  void OnLeafWaiting(const NodeAttempt &attempt) override { waiting.push_back(attempt); }
  void OnLeafHistoryFacts(const NodeAttempt &attempt, const LeafHistoryFacts &facts) override {
    if (facts.changed_values)
      changed_values.push_back(attempt);
    if (facts.matched_when_armed)
      matched_when_armed.push_back(attempt);
  }
  void OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end,
                      const bool ended_by_parent,
                      const NodeFailure *failure, AttemptInputs *) override {
    finished.push_back(Finished{attempt, end, ended_by_parent,
                                failure != nullptr ? std::string(failure->code()) : std::string()});
  }
  void OnCompositeFailed(const NodeSpec &node,
                         const NodeFailure &failure) override {
    composite_failures.emplace_back(node.node_instance_id, failure);
  }
  void OnTreeFinished(const TreeEnd end) override { tree_end = end; }

  struct Finished {
    NodeAttempt attempt;
    LeafEnd end;
    bool ended_by_parent;
    std::string code;
  };
  std::uint64_t events{0U};
  std::uint64_t tick_starts{0U};
  std::vector<NodeAttempt> entered;
  /// OD-673: each time an attempt was left waiting.
  std::vector<NodeAttempt> waiting;
  /// OD-673: each attempt whose own result write changed a stored value.
  std::vector<NodeAttempt> changed_values;
  /// OD-673: each attempt whose I/O watch matched when armed.
  std::vector<NodeAttempt> matched_when_armed;
  std::vector<Finished> finished;
  std::vector<std::pair<std::string, NodeFailure>> composite_failures;
  std::optional<TreeEnd> tree_end;
};

/// A ParameterResolver answering from a queue per parameter name.
class QueuedParameters final : public ParameterResolver {
 public:
  std::variant<ResolvedParameter, NodeFailure> Resolve(
      const NodeSpec &, const std::string_view parameter) override {
    ++calls;
    auto &queue = answers[std::string(parameter)];
    if (queue.empty())
      return TypedError::Make("node_input_unavailable");
    auto answer = std::move(queue.front());
    queue.pop_front();
    return answer;
  }
  std::map<std::string, std::deque<std::variant<ResolvedParameter, NodeFailure>>>
      answers;
  std::uint64_t calls{0U};
};

// --- Tree builders. ---

inline NodeSpec Leaf(std::string id) {
  NodeSpec node;
  node.node_instance_id = std::move(id);
  node.node_id = "test.leaf";
  node.kind = NodeKind::kLeaf;
  return node;
}

inline NodeSpec Composite(std::string id, const NodeKind kind,
                          std::vector<NodeSpec> children,
                          std::optional<CanonicalValue> parameter = {}) {
  NodeSpec node;
  node.node_instance_id = std::move(id);
  node.kind = kind;
  switch (kind) {
    case NodeKind::kSequence:
      node.node_id = "sequence";
      break;
    case NodeKind::kFallback:
      node.node_id = "fallback";
      break;
    case NodeKind::kParallel:
      node.node_id = "parallel";
      break;
    case NodeKind::kInverter:
      node.node_id = "inverter";
      break;
    case NodeKind::kRepeat:
      node.node_id = "repeat";
      break;
    case NodeKind::kRetry:
      node.node_id = "retry";
      break;
    case NodeKind::kLeaf:
      node.node_id = "test.leaf";
      break;
  }
  node.fixed_parameter = std::move(parameter);
  node.children = std::move(children);
  return node;
}

inline NodeSpec Sequence(std::string id, std::vector<NodeSpec> children) {
  return Composite(std::move(id), NodeKind::kSequence, std::move(children));
}
inline NodeSpec Fallback(std::string id, std::vector<NodeSpec> children) {
  return Composite(std::move(id), NodeKind::kFallback, std::move(children));
}
inline NodeSpec Parallel(std::string id, const std::string &policy,
                         std::vector<NodeSpec> children) {
  return Composite(std::move(id), NodeKind::kParallel, std::move(children),
                   CanonicalValue(policy));
}
inline NodeSpec Inverter(std::string id, NodeSpec child) {
  std::vector<NodeSpec> children;
  children.push_back(std::move(child));
  return Composite(std::move(id), NodeKind::kInverter, std::move(children));
}
inline NodeSpec Repeat(std::string id, const std::int64_t count, NodeSpec child) {
  std::vector<NodeSpec> children;
  children.push_back(std::move(child));
  return Composite(std::move(id), NodeKind::kRepeat, std::move(children),
                   CanonicalValue(static_cast<double>(count)));
}
inline NodeSpec Retry(std::string id, const std::int64_t count, NodeSpec child) {
  std::vector<NodeSpec> children;
  children.push_back(std::move(child));
  return Composite(std::move(id), NodeKind::kRetry, std::move(children),
                   CanonicalValue(static_cast<double>(count)));
}

/// One engine on the test's thread, the execution host link faked.
struct Engine {
  explicit Engine(const EngineConfig config = {})
      : loop(clock, log, config) {
    loop.AttachLink(LinkId::kExecutionHost, host);
    loop.AttachUrgent(host);
  }

  /// The engine-wide subjects the test's facts name (N4: only declared
  /// subjects are kept and watched).
  void Declare(std::vector<SubjectDeclaration> subjects) { loop.DeclareSubjects(subjects); }

  Run &Open(const RunId id, NodeSpec root, RunObserver *observer = nullptr,
            ParameterResolver *parameters = nullptr,
            const Nanoseconds cycle = kDefaultMinimumBackgroundCycle) {
    RunSetup setup;
    setup.program_run_id = id;
    setup.root = std::move(root);
    setup.minimum_background_cycle = cycle;
    setup.leaves = &leaves;
    setup.parameters = parameters;
    setup.observer = observer;
    auto opened = loop.OpenRun(std::move(setup));
    if (auto *refused = std::get_if<TypedError>(&opened)) {
      ADD_FAILURE() << "the run was refused: " << refused->code() << " "
                    << ErrorJson(*refused);
      std::abort();
    }
    return *std::get<Run *>(opened);
  }

  /// Turns until no run is ready and the stood-in host has answered
  /// (`host_answers`); the number of ticks made.
  std::size_t Settle(const std::size_t maximum = 1'000'000U) {
    std::size_t turns = 0U;
    do {
      while (loop.Turn()) {
        if (++turns > maximum) {
          ADD_FAILURE() << "the loop did not settle";
          return turns;
        }
      }
    } while (host_answers && host_answers());
    return turns;
  }
  /// The requests a rig's host answers by itself: called with the loop idle,
  /// true when it answered one.
  std::function<bool()> host_answers;

  /// Advances the fake clock `steps` times by `step`, settling after each.
  void AdvanceAndSettle(const Nanoseconds step, const int steps = 1) {
    for (int i = 0; i < steps; ++i) {
      clock.Advance(step);
      Settle();
    }
  }

  /// The result of request `request_id` on the execution host link: a value
  /// (its arm's reply, completed to the schema's strict shape: a required
  /// `scope` neutral, a nullable one null) or the refusal `test_refused`.
  void Answer(const std::uint64_t request_id, const bool ok = true) {
    const SentRequest *sent = host.Find(request_id);
    if (sent == nullptr) {
      ADD_FAILURE() << "no request " << request_id << " was sent";
      return;
    }
    if (ok)
      Deliver(loop, CompleteResultFrame(LinkId::kExecutionHost, request_id, sent->arm));
    else
      Deliver(loop, RefusalFrame(LinkId::kExecutionHost, request_id, "test_refused"));
  }

  /// The `accepted` of request `request_id` on the execution host link (its
  /// arm's, completed): the host's order is accepted, then the operation's
  /// facts (F4), then its result (EventLoop::Admit refuses an F4 of an
  /// outstanding request before its accepted).
  void Accept(const std::uint64_t request_id) {
    const SentRequest *sent = host.Find(request_id);
    if (sent == nullptr) {
      ADD_FAILURE() << "no request " << request_id << " was sent";
      return;
    }
    Deliver(loop, CompleteAcceptedFrame(RequestRef{LinkId::kExecutionHost, request_id}, sent->arm));
  }

  /// A pushed fact on the execution host link.
  void PostFact(const std::string &fact, CanonicalValue::Object subject,
                CanonicalValue::Object value) {
    Deliver(loop, FactFrameOf(LinkId::kExecutionHost, fact, std::move(subject), std::move(value)));
  }

  /// An operator's command to a node attempt (the run owner's DeliverLocal).
  void Poke(const RunId run, const std::string &node,
            const std::uint64_t attempt) {
    if (Run *open = loop.FindRun(run))
      open->DeliverLocal(Command{run, NodeAddress{node, attempt}, "poke", {}});
  }

  FakeClock clock;
  RecordingLog log;
  EventLoop loop;
  FakeSender host;
  Journal journal;
  ScriptedLeaves leaves{journal, clock};
};

inline LeafScript Waits(const LeafScript::Kind kind) {
  LeafScript script;
  script.kind = kind;
  return script;
}

inline LeafScript Fails() {
  LeafScript script;
  script.always_fail = true;
  return script;
}

inline FactKey RuleFact(const std::string &rule) { return RuleStateFactKey(rule); }

}  // namespace manyforge::program_engine::test
