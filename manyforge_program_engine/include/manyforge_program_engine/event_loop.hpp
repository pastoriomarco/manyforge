#pragma once

// The engine's one event loop (model §2.2, "One event loop"; D5, D19, D37;
// contract §1): it owns every run and every routing table. No period drives
// it and no high-rate data reaches it (E6): it moves on posted events, on
// deadlines and on run controls only.
//
// One turn: drain the inbox and route each item to its run, in post order
// (a routed run is woken: it joins the back of the ready line unless it is
// already in it, so several events before its tick give one tick); wake the
// runs whose earliest Program-clock deadline passed; then tick the run at the
// front of the ready line once. A run that is not quiescent after its tick
// goes to the back of the line (D19); a quiescent one leaves it and its
// wake-to-quiescence span is measured. With no run ready the loop waits on
// its waiter until a post or the earliest deadline of any scheduled run.
//
// Routing (contract §1 and §4):
// - `accepted` and `result` by request id to the run that sent it; a result
//   ends the route unless the request was sent with `facts_follow_result`;
// - a fact naming a request id to that request's run; a fact naming a
//   `program_run_id` to that run; any other fact is engine-wide: kept as the
//   latest per subject and routed to every run watching its subject;
// - a closed link to every run (OD-405: a component fault; S2.4 ends them);
// - a command to its run.
// A frame whose run is gone (closed) is dropped: a late result of an ended
// attempt changes nothing.
//
// Rules: the loop never waits on a peer, a disk or a lock held across such
// work (OD-213, OD-118): a send is EngineLink::Send's memory hand-off, a log
// line is the LogSink's hand-off (the RecordsWriter), and the inbox lock guards only an append
// or a swap. Work per turn is one tick of one run plus the routing of what
// was posted.

#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/late_series.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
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

/// A link's sending side (EngineLinkPort in production; a fake in tests).
class RequestSender {
 public:
  virtual ~RequestSender() = default;
  /// Memory only: hands the request to the link writer and returns the
  /// request id it assigned, or the link's typed refusal.
  [[nodiscard]] virtual std::variant<std::uint64_t, engine_link::LinkError>
  Send(engine_link::Request request) = 0;
};

/// Where the engine's log lines go: a hand-off that never blocks (the
/// RecordsWriter, OD-419, writes them on its ordinary thread).
class LogSink {
 public:
  virtual ~LogSink() = default;
  virtual void Line(core::LogSeverity severity, std::string_view code,
                    std::string text) noexcept = 0;
  void Warning(const std::string_view code, std::string text) noexcept {
    Line(core::LogSeverity::kWarning, code, std::move(text));
  }
};

/// The answers of a request that is no node's own action (S2.2: a value
/// publication frame of an operator edit, a system write, a baseline, a loss
/// declaration, or of the between-runs source). Called on the loop, in
/// arrival order; must not block.
class OwnerAnswerSink {
 public:
  virtual ~OwnerAnswerSink() = default;
  /// `accepted`, the facts naming the request, and its one `result`.
  virtual void OnAnswer(RequestRef request, const ReceiverAnswer &frame) = 0;
  /// Its link closed before the result (OD-405): the outcome is unknown.
  virtual void OnLinkLost(RequestRef request, const LinkLost &lost) = 0;
};

/// The engine-wide owner on the loop (S2.4's cycle owner): operator
/// commands, run facts of a run not open (yet), and its own deadline (the
/// status publication's 50 ms bound, NM-7). Every call is on the loop and
/// must not block.
class LoopClient {
 public:
  virtual ~LoopClient() = default;
  virtual void OnOperatorCommand(OperatorCommand command) = 0;
  /// F3 of a run the loop has no open run for (JR-40: a Stop during
  /// `starting`).
  virtual void OnUnroutedRunFact(RunId run, const engine_link::Fact &fact) {
    static_cast<void>(run);
    static_cast<void>(fact);
  }
  /// An engine-wide fact (F8 `cell`, F17 `scene_revision`, ...), as routed,
  /// whether or not a run watches it (S2.4: the scene preparation waits for
  /// a pushed change after `authoring_not_ready`).
  virtual void OnGlobalFact(const engine_link::Fact &fact) { static_cast<void>(fact); }
  /// At the end of every turn.
  virtual void OnTurnEnd() {}
  /// The monotonic time the loop must turn at even with no run ready.
  [[nodiscard]] virtual std::optional<Nanoseconds> Deadline() const { return std::nullopt; }
};

struct EngineConfig {
  Nanoseconds wake_to_quiescence_budget{kDefaultWakeToQuiescenceBudget};
  LateSeriesLimits late_lines{};
};

class EventLoop final : private RunServices {
 public:
  EventLoop(const MonotonicClock &clock, EngineInbox &inbox, LogSink &log,
            EngineConfig config = {});
  ~EventLoop() override;
  EventLoop(const EventLoop &) = delete;
  EventLoop &operator=(const EventLoop &) = delete;

  /// Before the first turn. A link without a sender refuses every request
  /// with its connection-lost code (L3 until S2.6).
  void AttachLink(LinkId link, RequestSender &sender);
  /// Before the first turn (S2.4's cycle owner).
  void SetClient(LoopClient &client) { client_ = &client; }

  /// S2.4, at run start. Refused with `program_capture_resolution_failed`
  /// when the tree cannot be built, or when the run id is already open.
  [[nodiscard]] std::variant<Run *, TypedError> OpenRun(RunSetup setup);
  /// S2.4, when the run ended: its open late series ends and its routes go.
  void CloseRun(RunId run);
  [[nodiscard]] Run *FindRun(RunId run);
  /// The latest engine-wide fact of a subject; null before the first one.
  [[nodiscard]] const CanonicalValue::Object *LatestFact(const FactKey &key) const {
    return LatestGlobalFact(key);
  }

  /// Sends a request that is no node's own action (no node address), for a
  /// run or outside any run, as the same memory hand-off as a node's. Its
  /// answers go to `sink`, also after the run closed (a source lives until
  /// it is retired), until its result. The link's typed refusal otherwise.
  [[nodiscard]] std::variant<RequestRef, TypedError> SendOwnerRequest(
      std::optional<RunId> run, LinkId link, OutgoingRequest request,
      OwnerAnswerSink &sink);
  /// `sink` is going away: its routes end and later answers are dropped.
  void ForgetOwnerSink(const OwnerAnswerSink &sink);

  /// One turn; false when no run was ready (the loop would wait).
  bool Turn();
  /// Read only: a run is ready for another turn (the loop does not go idle
  /// after this one).
  [[nodiscard]] bool RunReady() const { return !ready_line_.empty(); }
  /// The monotonic time the loop waits until with no run ready: the earliest
  /// deadline of the scheduled runs; nullopt when there is none.
  [[nodiscard]] std::optional<Nanoseconds> NextDeadline() const;
  /// Turns, waiting on `waiter` when no run is ready, until `stop`.
  void RunUntil(const std::atomic<bool> &stop, LoopWaiter &waiter);

  [[nodiscard]] LateCounts LateCountsOf(RunId run) const;

 private:
  struct RunRecord {
    std::unique_ptr<Run> run;
    LateSeries late;
    bool in_line{false};
    std::optional<Nanoseconds> wake_started;
    std::set<RequestRef> requests;
    std::map<FactKey, std::uint32_t> watched;
  };
  struct RequestRoute {
    RunId run{};
    bool facts_follow_result{false};
    /// Set for an owner request: its answers go here, not to a run.
    OwnerAnswerSink *sink{nullptr};
  };

  // RunServices.
  std::variant<RequestRef, NodeFailure> Send(RunId run,
                                             const NodeAttempt &attempt,
                                             LinkId link,
                                             OutgoingRequest request) override;
  void ReleaseRequest(RunId run, RequestRef request) override;
  const CanonicalValue::Object *LatestGlobalFact(
      const FactKey &key) const override;
  void WatchGlobalFact(RunId run, const FactKey &key) override;
  void UnwatchGlobalFact(RunId run, const FactKey &key) override;
  void WakeRun(RunId run) override;

  void RouteItem(InboxItem item);
  void RouteFrame(Nanoseconds posted, LinkFrame frame);
  void DeliverTo(RunId run, Nanoseconds posted, RunEvent event);
  void Wake(RunRecord &record, RunId run, Nanoseconds at);
  void WakeDueRuns();
  void Log(std::optional<std::string> line);

  const MonotonicClock &clock_;
  EngineInbox &inbox_;
  LogSink &log_;
  EngineConfig config_;
  std::array<RequestSender *, kLinkCount> senders_{};
  LoopClient *client_{nullptr};
  std::map<RunId, RunRecord> runs_;
  std::deque<RunId> ready_line_;
  std::map<RequestRef, RequestRoute> routes_;
  std::map<FactKey, CanonicalValue::Object> global_facts_;
  std::map<FactKey, std::set<RunId>> global_watchers_;
  /// The run being ticked: CloseRun from its own tick waits for its end.
  std::optional<RunId> ticking_;
  std::vector<RunId> deferred_closes_;
};

}  // namespace manyforge::program_engine
