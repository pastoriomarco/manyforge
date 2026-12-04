#pragma once

// Test support for the Program engine: a fake monotonic clock (ADR-0004: no
// sleep, time is advanced by the test), a loop waiter that never waits, a
// recording log, a fake link sender and scripted test leaves. The loop is
// driven turn by turn on the test's thread.

#include <gtest/gtest.h>

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <manyforge_private_stream/engine_link.hpp>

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

namespace el = manyforge::engine_link;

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

class CountingWaiter final : public LoopWaiter {
 public:
  void Signal() noexcept override { signals.fetch_add(1U); }
  void Wait(std::optional<Nanoseconds>) override {}
  std::atomic<std::uint64_t> signals{0U};
};

class RecordingLog final : public LogSink {
 public:
  void Line(core::LogSeverity, const std::string_view code,
            std::string text) noexcept override {
    lines.emplace_back(std::string(code), std::move(text));
  }
  std::vector<std::pair<std::string, std::string>> lines;
};

class FakeSender final : public RequestSender {
 public:
  std::variant<std::uint64_t, el::LinkError> Send(el::Request request) override {
    if (refusal.has_value())
      return *refusal;
    request.request_id = next++;
    if (on_send)
      on_send(request);
    sent.push_back(request);
    return request.request_id;
  }
  /// Called as each request leaves the loop (what was published then).
  std::function<void(const el::Request &)> on_send;
  std::uint64_t next{1U};
  std::vector<el::Request> sent;
  std::optional<el::LinkError> refusal;
};

/// What a test leaf does.
struct LeafScript {
  enum class Kind {
    kInstant,      // succeeds, or fails per `fail_first` / `always_fail`
    kWaitRequest,  // sends one request and waits for its result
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
          return LeafStep::Failed(NodeFailure{"test_leaf_failed", "failed", {}, {}});
        return LeafStep::Succeeded();
      case LeafScript::Kind::kWaitRequest: {
        auto sent = context.Send(LinkId::kExecutionHost,
                                 OutgoingRequest{{{"kind", CanonicalValue("io")}},
                                                 "test_command",
                                                 {},
                                                 false});
        if (auto *failure = std::get_if<NodeFailure>(&sent))
          return LeafStep::Failed(*failure);
        request_ = std::get<RequestRef>(sent);
        return LeafStep::Running(Wait::ForRequest(*request_));
      }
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

  LeafStep Resume(LeafContext &context, const RunEvent &event) override {
    const std::string &id = context.attempt().node_instance_id;
    journal_.push_back("resume:" + id);
    if (!script_.advance_on_resume.empty()) {
      clock_.Advance(script_.advance_on_resume.front());
      script_.advance_on_resume.pop_front();
    }
    if (const auto *frame = std::get_if<LinkFrame>(&event)) {
      if (const auto *result = std::get_if<el::Result>(&frame->frame)) {
        if (cancel_.has_value() && result->request_id == cancel_->request_id)
          journal_.push_back("cancelled:" + id);
        if (result->ok())
          return LeafStep::Succeeded();
        const auto &error = std::get<el::LinkError>(result->outcome);
        if (script_.not_started_codes.contains(error.code))
          return LeafStep::NotStarted(NodeFailure{error.code, error.message, error.details, error.producer});
        if (script_.owner_refusal)
          return LeafStep::Failed(NodeFailure{error.code, error.message, error.details, error.producer});
        return LeafStep::Failed(NodeFailure{error.code, "", {}, {}});
      }
      if (const auto *fact = std::get_if<el::Fact>(&frame->frame)) {
        // A fact naming its request (F4, the operation's assessment) reaches
        // the request's waiter: the request's leaf waits on for its result.
        if (script_.kind == LeafScript::Kind::kWaitRequest && request_.has_value())
          return LeafStep::Running(Wait::ForRequest(cancel_.value_or(*request_)));
        std::string value;
        for (const auto &[key, member] : fact->value)
          if (key == "value" && member.is_number())
            value = std::to_string(static_cast<long long>(member.as_number()));
        journal_.push_back("fact:" + id + ":" + value);
        if (script_.keep_waiting)
          return LeafStep::Running(Wait::ForFact(script_.fact));
        return LeafStep::Succeeded();
      }
      // `accepted`: still waiting for the result.
      return LeafStep::Running(Wait::ForRequest(cancel_.value_or(*request_)));
    }
    if (const auto *lost = std::get_if<LinkLost>(&event))
      return LeafStep::Failed(NodeFailure{lost->closed->code, "", {}, {}});
    if (std::holds_alternative<Command>(event)) {
      if (script_.keep_waiting)
        return LeafStep::Running(Wait::ForCommand());
      return LeafStep::Succeeded();
    }
    return LeafStep::Succeeded();  // DeadlineReached.
  }

  EndResult End(LeafContext &context) override {
    const std::string &id = context.attempt().node_instance_id;
    journal_.push_back("end:" + id);
    if (!script_.cancel_on_end || !request_.has_value())
      return EndResult::Ended();
    auto sent = context.Send(LinkId::kExecutionHost,
                             OutgoingRequest{{{"kind", CanonicalValue("io")}},
                                             "cancel",
                                             {},
                                             false});
    if (std::holds_alternative<NodeFailure>(sent))
      return EndResult::Ended();
    cancel_ = std::get<RequestRef>(sent);
    return EndResult::Ending(Wait::ForRequest(*cancel_));
  }

 private:
  LeafScript &script_;
  Journal &journal_;
  FakeClock &clock_;
  std::uint64_t number_;
  std::optional<RequestRef> request_;
  std::optional<RequestRef> cancel_;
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
  void OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end,
                      const bool ended_by_parent,
                      const NodeFailure *failure) override {
    finished.push_back(Finished{attempt, end, ended_by_parent,
                                failure != nullptr ? failure->code : ""});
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
      return NodeFailure{"node_input_unavailable", "missing input", {}, {}};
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
      : loop(clock, inbox, log, config) {
    loop.AttachLink(LinkId::kExecutionHost, host);
  }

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
      ADD_FAILURE() << "the run was refused: " << refused->code << " "
                    << refused->message;
      std::abort();
    }
    return *std::get<Run *>(opened);
  }

  /// Turns until no run is ready; the number of ticks made.
  std::size_t Settle(const std::size_t maximum = 1'000'000U) {
    std::size_t turns = 0U;
    while (loop.Turn()) {
      if (++turns > maximum) {
        ADD_FAILURE() << "the loop did not settle";
        break;
      }
    }
    return turns;
  }

  /// Advances the fake clock `steps` times by `step`, settling after each.
  void AdvanceAndSettle(const Nanoseconds step, const int steps = 1) {
    for (int i = 0; i < steps; ++i) {
      clock.Advance(step);
      Settle();
    }
  }

  void Answer(const std::uint64_t request_id, const bool ok = true) {
    el::Result result;
    result.seq = ++seq;
    result.request_id = request_id;
    if (ok)
      result.outcome = CanonicalValue::Object{};
    else
      result.outcome = el::LinkError{"test_refused", "refused", {}, "kernel"};
    inbox.PostFrame(LinkId::kExecutionHost, result);
  }

  void PostFact(const std::string &fact, CanonicalValue::Object subject,
                CanonicalValue::Object value) {
    el::Fact frame;
    frame.seq = ++seq;
    frame.fact = fact;
    frame.subject = std::move(subject);
    frame.value = std::move(value);
    inbox.PostFrame(LinkId::kExecutionHost, frame);
  }

  void Poke(const RunId run, const std::string &node,
            const std::uint64_t attempt) {
    inbox.PostCommand(Command{run, el::NodeAddress{node, attempt}, "poke", {}});
  }

  FakeClock clock;
  CountingWaiter waiter;
  EngineInbox inbox{clock, waiter};
  RecordingLog log;
  EventLoop loop;
  FakeSender host;
  Journal journal;
  ScriptedLeaves leaves{journal, clock};
  std::uint64_t seq{0U};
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

inline FactKey RuleFact(const std::string &rule) {
  return MakeFactKey("rule_state", {{"rule_id", CanonicalValue(rule)}});
}

}  // namespace manyforge::program_engine::test
