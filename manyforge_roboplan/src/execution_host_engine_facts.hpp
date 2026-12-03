#pragma once

// The execution host's pushed facts on the engine link L1 (engine-receiver
// contract §4, D17; S1.6).
//
// Every fact the engine needs is pushed; the engine sends no read for its own
// bookkeeping. Facts are state at their source, latest per subject, read
// from memory (never from the journal or another disk read, OD-118) and sent
// once per change. A condition evaluated at its source keeps its edge: a met
// watch stays met until its request ends (D8, model §2.2 "Coalescing").
//
// One publisher thread is the link's single serializer for the host: every
// `accepted`, `result` and fact frame the host sends on L1 goes through its
// one FIFO, so frames leave in the order the deciding code handed them over
// (ordering R2).
//
// Facts are published by exception (OD-456). A change to a fact's source
// marks the kind it changed (`core::execution_fact_marks()`): a Kernel
// section at its unlock (`KernelStateMutex`), the I/O subsystem when a watch
// is met, the planning jobs, the component publication, a composition
// install. The thread wakes on a mark or a hand-off; no period drives it
// (E6), it has no timer and it does not wake on the process change signal.
//
// One iteration takes the marks and the hand-offs queued since the last one.
// Both carry a position from one sequence, drawn when the mark or hand-off
// was made, after the section that made the change visible; the iteration
// walks them in that order:
//   - a hand-off is sent as it is; a result first sends the changed facts of
//     its own request read again now (R1: every fact naming a request
//     precedes its result; R7: a release crossing a match), then the frame;
//     its request's watch and job are not pushed after it;
//   - a mark (and a bind, which marks its kind) reads and sends only its
//     kinds, and only at the last position any mark of that kind has in the
//     iteration: a kind is never sent ahead of a frame handed over before the
//     change it shows;
//   - within one mark the kinds go in the order F8, F19, F5, F3, F4, F6, the
//     F7 and F18 baselines, F9, F1, value_source_ready (the Stop record
//     before the scope that names it).
//   - at the iteration's last read, what was handed over while that read ran,
//     up to its first result or bind, was decided before what the read shows
//     and is sent before the read's facts (a commit decided before a Stop
//     precedes the Stop's facts, R4); that result or bind and everything
//     after it wait for the next iteration (a result decided after a change
//     the read showed follows it, R1, R3).
// Every kind is read at the first iteration, after a composition install
// (a mark of every kind), when the engine link is held (`Resync`: every
// subject is sent anew) and when marks were dropped (the queue's bound).
// F3, F4, F5 and results reach the engine in the Kernel's order (R3) at the
// granularity of one read: a value read shows the source as it is then, so
// a result decided before a change made visible after the iteration began
// can follow that change's facts. The within-read order above is the host's,
// not part of the contract (contract §4: the deciding order is).
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One mutex guards the hand-off queue only: a push or a swap, memory only,
//   no second lock, no call under it.
// - The sources are memory-only reads, each with its own short section, all
//   made on the publisher thread with no publisher lock held. The ones that
//   need the composition take its lock with try_lock only.
// - Sends are memory hand-offs to the link's writer (`EngineLinkReceiver`).
// - Bounded per iteration: the queue is bounded by the link capacities sized
//   at `open_run` (S1.5), the subjects by the bound requests, the installed
//   rules, the robots and the Kernel's stop ring; the marks by their queue's
//   bound (`core::ExecutionFactMarks::kCapacity`), whose overflow reads every
//   kind.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_facts {

using content_identity::CanonicalValue;

// ---------------------------------------------------------------------------
// Fact names and subjects (contract §4). A subject that names a request
// carries `request_id`; F14, F15 and an F16 of a trigger also `index`.
// ---------------------------------------------------------------------------

/// F1, subject {request_id}: {trigger, matched_sample, observation}.
inline constexpr std::string_view kWatchMatched = engine_link::kFactWatchMatched;
/// F2, subject {request_id} (the follow request). Producer: S5.2.
inline constexpr std::string_view kFollowedChanged = engine_link::kFactFollowedChanged;
/// F3, subject {program_run_id}.
inline constexpr std::string_view kRunScope = engine_link::kFactRunScope;
/// F4, subject {request_id} (the request that opened the operation).
inline constexpr std::string_view kOperationAssessment = engine_link::kFactOperationAssessment;
/// F5, subject {event_id}: `execution_stop_status.v2`.
inline constexpr std::string_view kStopRecord = engine_link::kFactStopRecord;
/// F6, subject {rule_id}: {state, sequence, at_ns}.
inline constexpr std::string_view kRuleState = engine_link::kFactRuleState;
/// F7, subject {kind: active_tcp | grasp_lost, target}.
inline constexpr std::string_view kSystemValue = engine_link::kFactSystemValue;
/// F8, subject {}.
inline constexpr std::string_view kCell = engine_link::kFactCell;
/// F9, subject {request_id} (the plan request): {state}.
inline constexpr std::string_view kJob = engine_link::kFactJob;
/// F10 to F13, the blending facts. Producer: S4.3.
inline constexpr std::string_view kPreparationDiscarded = engine_link::kFactPreparationDiscarded;
inline constexpr std::string_view kBlendStatus = engine_link::kFactBlendStatus;
inline constexpr std::string_view kCommit = engine_link::kFactCommit;
inline constexpr std::string_view kBlendNotPossible = engine_link::kFactBlendNotPossible;
/// F14, F15 (triggers, producer S5.3) and F16 (late failure, producer S5.1).
inline constexpr std::string_view kTriggerFired = engine_link::kFactTriggerFired;
inline constexpr std::string_view kTriggerResult = engine_link::kFactTriggerResult;
inline constexpr std::string_view kLateFailure = engine_link::kFactLateFailure;
/// F17 on L2, the Manager's (S1.8): subject {}, value
/// engine_link::SceneRevisionValue.
inline constexpr std::string_view kSceneRevision = engine_link::kFactSceneRevision;
/// F18 (OD-422 (1)), subject {component_id, command_target_id}: {state,
/// revision, command_id, generation, grasp_confirmed|null}; every status
/// change of the gripper runtime, in order (`PushChange`).
inline constexpr std::string_view kGripperStatus = engine_link::kFactGripperStatus;
/// F19 (OD-415 NM-6).
inline constexpr std::string_view kResetPositionCapability = engine_link::kFactResetPositionCapability;
/// O20: a value-publication source the host refused `bb_source_not_ready`
/// is ready now; subject {program_run_id}.
inline constexpr std::string_view kValueSourceReady = engine_link::kFactValueSourceReady;

[[nodiscard]] CanonicalValue::Object RequestSubject(std::uint64_t request_id);
[[nodiscard]] CanonicalValue::Object RequestIndexSubject(std::uint64_t request_id,
                                                         std::uint32_t index);
/// F17's value is engine_link::SceneRevisionValue (the Manager's, S1.8).

// ---------------------------------------------------------------------------
// Sources: what one read takes, per kind. Each function is a bounded
// memory-only read that takes and releases its own lock and never waits for
// one held across slow work (composition reads use try_lock and return
// nullopt while busy: the subject keeps its last sent value until the kind's
// next mark).
// ---------------------------------------------------------------------------

struct RunScopeRead {
  /// The claimed run, if any.
  std::optional<std::uint64_t> program_run_id;
  /// F3's value: `program_execution_scope.v4` + program_run_hold +
  /// last_stop_event_id + stop_progress_sequence.
  CanonicalValue::Object value;
  /// The newest Stop event of this application start.
  std::optional<std::uint64_t> last_stop_event_id;
};

struct SubjectValue {
  CanonicalValue::Object subject;
  CanonicalValue::Object value;
};

struct Source {
  /// F8.
  std::function<std::optional<CanonicalValue::Object>()> read_cell;
  /// F3, and the anchor of F5.
  std::function<RunScopeRead()> read_run_scope;
  /// F5: one Stop event's record; nullopt once it left the Kernel's ring.
  std::function<std::optional<CanonicalValue::Object>(std::uint64_t event_id)> read_stop;
  /// F4: the operations named, each with its value and `resident`; an
  /// operation the Kernel retired gets one last row with `resident: false`,
  /// after which it is no longer pushed; one that is gone is left out.
  std::function<std::vector<std::pair<std::uint64_t, CanonicalValue::Object>>(
      const std::vector<std::uint64_t> &operation_ids)>
      read_operations;
  /// F6: every installed rule, by rule id.
  std::function<std::vector<std::pair<std::string, CanonicalValue::Object>>()> read_rule_states;
  /// F7; nullopt while the composition is busy.
  std::function<std::optional<std::vector<SubjectValue>>()> read_system_values;
  /// F9: the planning jobs, by job id.
  std::function<std::vector<std::pair<std::string, CanonicalValue::Object>>()> read_jobs;
  /// F18 (OD-422 (1)): every gripper's current status, the baseline of a
  /// subject whose changes are pushed; nullopt while the composition is
  /// busy. Each gripper read under its own mutex, one at a time. Optional
  /// (empty: no grippers).
  std::function<std::optional<std::vector<SubjectValue>>()> read_gripper_statuses;
  /// F19 (OD-415 NM-6): the Reset-position capability, subject `{}`:
  /// `{available, reason, expected_deployment_identity}`; nullopt while the
  /// composition is busy (try_lock). Optional.
  std::function<std::optional<CanonicalValue::Object>()> read_reset_position_capability;
};

/// F1: reads one watch at its source (memory only); the F1 value once it is
/// met, else nullopt. A met watch stays met at its source until released.
using WatchRead = std::function<std::optional<CanonicalValue::Object>()>;
/// O20: the ready fact's value once the source is ready, else nullopt.
using ReadyProbe = std::function<std::optional<CanonicalValue::Object>()>;

/// The link's frames (EngineLinkReceiver::Send*), memory hand-offs.
struct Sink {
  std::function<bool(std::uint64_t, CanonicalValue::Object)> accepted;
  std::function<bool(std::uint64_t, CanonicalValue::Object)> result;
  std::function<bool(std::uint64_t, engine_link::LinkError)> refusal;
  std::function<bool(std::string, CanonicalValue::Object, CanonicalValue::Object)> fact;
};

class EngineFactPublisher {
 public:
  EngineFactPublisher(Source source, Sink sink);
  /// Stop().
  ~EngineFactPublisher();
  EngineFactPublisher(const EngineFactPublisher &) = delete;
  EngineFactPublisher &operator=(const EngineFactPublisher &) = delete;

  /// Starts the publisher thread (`mf_engine_facts`).
  void Start();
  /// Ends it; hand-offs not yet sent are dropped (the link closes with the
  /// host, OD-122).
  void Stop() noexcept;
  /// One iteration on the calling thread; for tests without the thread.
  void RunOnce();

  // Hand-offs: any thread, memory only, never blocking; sent in call order
  // (see the header comment for results).
  void Accepted(std::uint64_t request_id, CanonicalValue::Object value);
  void Result(std::uint64_t request_id, CanonicalValue::Object value);
  void Refusal(std::uint64_t request_id, engine_link::LinkError error);
  /// F4 for the operation the request opened (S1.7's submit handlers, after
  /// `Accepted`). Pushed until the operation is no longer resident, after
  /// the request's result too (a held node's assessment, OD-396).
  void BindOperation(std::uint64_t request_id, std::uint64_t operation_id);
  /// F1 for a watch request (`register_io_watch`, `watch_value`,
  /// `watch_gripper_status`; S1.7), after `Accepted`. Pushed once, when met,
  /// and never after the request's result.
  void BindWatch(std::uint64_t request_id, WatchRead read);
  /// F9 for a plan request's job (S1.7), after `Accepted`.
  void BindPlanningJob(std::uint64_t request_id, std::string job_id);
  /// O20: a baseline frame of the run was refused `bb_source_not_ready`
  /// (S1.7's values handler, before that refusal's hand-off). The ready fact
  /// is pushed once, on the first cut whose probe answers ready, with subject
  /// {program_run_id}; run 0 is the run-less source between runs, pushed
  /// with {program_run_id: null}.
  void NoteValueSourcePending(std::uint64_t program_run_id, ReadyProbe probe);
  /// An element's own fact, in its decision order: F2 (S5.2), F10 to F13
  /// (S4.3), F14, F15 (S5.3), F16 (S5.1); it follows every frame handed over
  /// before it (F16 after the effect's result, R5) and precedes the facts of
  /// a later Stop (F12, R4).
  void PushElementFact(std::string_view fact, CanonicalValue::Object subject,
                       CanonicalValue::Object value);
  /// A change pushed for every occurrence, in call order, never coalesced
  /// (OD-422 (2)): F7 `active_tcp` at each confirmed change, F7
  /// `grasp_lost` at each loss. The cut sends such a subject only as its
  /// first value (the baseline); a change equal to the value last sent for
  /// its subject is not sent twice.
  void PushChange(std::string_view fact, CanonicalValue::Object subject,
                  CanonicalValue::Object value);
  /// `close_run` (S1.7): the run's subjects are no longer pushed.
  void CloseRun(std::uint64_t program_run_id);
  /// The engine link is held (its hello was answered): every subject is
  /// read and sent anew, at this position (OD-456).
  void Resync();

 private:
  struct AcceptedEntry {
    std::uint64_t request_id;
    CanonicalValue::Object value;
  };
  struct ResultEntry {
    std::uint64_t request_id;
    std::variant<CanonicalValue::Object, engine_link::LinkError> outcome;
  };
  struct BindOperationEntry {
    std::uint64_t request_id;
    std::uint64_t operation_id;
  };
  struct BindWatchEntry {
    std::uint64_t request_id;
    WatchRead read;
  };
  struct BindJobEntry {
    std::uint64_t request_id;
    std::string job_id;
  };
  struct PendingSourceEntry {
    std::uint64_t program_run_id;
    ReadyProbe probe;
  };
  struct ElementFactEntry {
    std::string fact;
    CanonicalValue::Object subject;
    CanonicalValue::Object value;
  };
  struct CloseRunEntry {
    std::uint64_t program_run_id;
  };
  struct ChangeEntry {
    std::string fact;
    CanonicalValue::Object subject;
    CanonicalValue::Object value;
  };
  struct ResyncEntry {};
  using Entry = std::variant<AcceptedEntry, ResultEntry, BindOperationEntry, BindWatchEntry,
                             BindJobEntry, PendingSourceEntry, ElementFactEntry, CloseRunEntry,
                             ChangeEntry, ResyncEntry>;
  /// A hand-off and its position in the one sequence it shares with marks.
  struct Sequenced {
    std::uint64_t sequence{};
    Entry entry;
  };

  /// One read of the marked kinds.
  struct Cut {
    std::uint32_t kinds{};
    std::optional<CanonicalValue::Object> cell;
    RunScopeRead run_scope;
    std::vector<std::pair<std::uint64_t, CanonicalValue::Object>> stops;
    /// The request and operation IDs included in this cut's F4 read.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> queried_operations;
    std::vector<std::pair<std::uint64_t, CanonicalValue::Object>> operations;
    std::vector<std::pair<std::string, CanonicalValue::Object>> rules;
    std::optional<std::vector<SubjectValue>> system_values;
    std::vector<std::pair<std::string, CanonicalValue::Object>> jobs;
    std::optional<std::vector<SubjectValue>> gripper_statuses;
    std::optional<CanonicalValue::Object> reset_position_capability;
    std::vector<std::pair<std::uint64_t, CanonicalValue::Object>> watches;
    std::vector<std::pair<std::uint64_t, CanonicalValue::Object>> ready;
  };

  void Push(Entry entry);
  [[nodiscard]] std::deque<Sequenced> Take();
  /// The kinds a hand-off marks: a bind its own, a resync every kind.
  [[nodiscard]] static std::uint32_t KindsOf(const Entry &entry) noexcept;
  void Process(Entry &entry);
  /// Reads `kinds` and sends what changed; `last`: the iteration's last
  /// step, whose read may meet hand-offs made meanwhile.
  void Publish(std::uint32_t kinds, bool last);
  [[nodiscard]] Cut ReadCut(std::uint32_t kinds);
  void SendCut(const Cut &cut);
  /// R1: the changed facts naming `request_id`, read now.
  void RefreshRequest(std::uint64_t request_id);
  /// For a value with a numeric `revision` (F18): false when a value of the
  /// same or a newer revision was already sent for `key` (so a baseline or a
  /// change never arrives after a newer one); else records it.
  [[nodiscard]] bool NewerRevision(const std::string &key, const CanonicalValue::Object &value);
  /// The baseline of a subject whose changes are pushed (OD-422): sent when
  /// nothing was sent for it yet, or, for a value with a `revision` (F18),
  /// when it is newer than the last one sent.
  void SendIfNew(std::string_view fact, CanonicalValue::Object subject,
                 CanonicalValue::Object value);
  /// Sends `fact` when its value changed since the last send for `subject`.
  void SendIfChanged(std::string_view fact, CanonicalValue::Object subject,
                     CanonicalValue::Object value);
  void Forget(std::string_view fact, const CanonicalValue::Object &subject);
  void Run(std::stop_token stop);

  Source source_;
  Sink sink_;

  std::mutex mutex_;  // guards queue_ only
  std::deque<Sequenced> queue_;

  // Publisher-thread state (no lock: only the publisher thread, or RunOnce's
  // caller in tests, touches it).
  /// The last sent value per subject: key = fact + canonical subject.
  std::map<std::string, std::string> last_sent_;
  /// The newest `revision` sent per subject (F18).
  std::map<std::string, double> last_revision_;
  /// F4: request id -> operation id.
  std::map<std::uint64_t, std::uint64_t> operations_;
  /// F1: request id -> reader; a watch is dropped once its F1 was sent.
  std::map<std::uint64_t, WatchRead> watches_;
  /// F9: job id -> request id.
  std::map<std::string, std::uint64_t> jobs_;
  /// O20: run -> probe.
  std::map<std::uint64_t, ReadyProbe> pending_sources_;
  /// F5: the newest event pushed, and those pushed while not complete.
  std::optional<std::uint64_t> newest_stop_pushed_;
  std::set<std::uint64_t> open_stops_;
  /// F6: the installed rules pushed so far; a rule the catalog no longer
  /// has gets one last row (`installed: false`) and is forgotten.
  std::set<std::string> rules_;
  /// F3: the run whose scope was pushed last.
  std::optional<std::uint64_t> scope_run_;
  /// The marks taken by the last iteration (capacity reserved once).
  std::vector<core::ExecutionFactMarks::Mark> marks_;
  /// The first iteration reads every kind.
  bool baseline_due_{true};

  std::jthread thread_;
};

/// The Stop ring's span the publisher reads back after a gap (several Stops
/// between two reads); older events left the ring.
inline constexpr std::uint64_t kMaximumStopRecordsPerCut = 64U;

}  // namespace manyforge::roboplan_backend::host_detail::engine_facts
