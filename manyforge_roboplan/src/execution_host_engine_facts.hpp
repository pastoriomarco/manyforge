#pragma once

// The execution host's pushed facts on the engine link L1 (engine-receiver
// contract §4, D17; S1.6), typed (l1_values.fbs §3, OD-470 (ax), (bp) 145).
//
// Every fact the engine needs is pushed; the engine sends no read for its own
// bookkeeping. Facts are state at their source, read from memory (never from
// the journal or another disk read, OD-118) and published once per change. A
// condition evaluated at its source keeps its edge: a met watch stays met
// until its request ends (D8, model §2.2 "Coalescing").
//
// The link's one queue (EngineLinkReceiver, OD-470 (bo), (bp)) gives:
//   - send order = call order of Send / Publish (model §8.1; ordering R2);
//   - per declared subject the latest fact ("latest") or the latest with the
//     deciding members' edges in first-seen order ("ordered", 145 A); a
//     subject's fact moves to the tail, never ahead of a frame queued before
//     the change it shows;
//   - "queued" facts (F1, F5, F9, F10, F11, F13-F16) and, until decision 157 (iii) is built,
//     "pending" F4: each change its own frame.
// What the queue does not give, and this publisher keeps:
//   - R1: every fact naming a request precedes its result (read again at the
//     result's position; R7: a release crossing a match), and the request's
//     watch and job are not published after it;
//   - R3/R4: F3, F4, F5 and results in the Kernel's order at the granularity
//     of one read, and a result decided before a change precedes that
//     change's facts. So results and refusals (not `accepted`) are handed to
//     this thread and sequenced with the fact marks (one sequence, below);
//   - dedup: a subject is published only when its encoded value changed.
// The publisher's own coalescing (one send per subject per iteration) and its
// FIFO of `accepted` frames and element events are gone: `accepted` goes to
// EngineLinkReceiver::Send from its producer; F2 is not produced.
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
//   - a result first publishes the changed facts of its own request read
//     again now (R1, R7), then is sent; its request's watch and job are not
//     published after it;
//   - a mark (and a bind, which marks its kind) reads and publishes only its
//     kinds, and only at the last position any mark of that kind has in the
//     iteration: a kind is never published ahead of a result handed over
//     before the change it shows;
//   - within one mark the kinds go in the order F8, F19, F5, F3, F4, F6, the
//     F7 and F18 baselines, F9, F1, value_source_ready (the Stop record
//     before the scope that names it).
//   - at the iteration's last read, what was handed over while that read ran,
//     up to its first result or bind, was decided before what the read shows
//     and is handled before the read's facts (R4); that result or bind and
//     everything after it wait for the next iteration (R1, R3).
// Every kind is read at the first iteration, after a composition install
// (a mark of every kind), when the engine link is held (`Resync`: every
// subject is published anew) and when marks were dropped (the queue's bound).
//
// Subjects (C3, C16): one subject index per (fact, subject key) of a
// "latest" or "ordered" fact, declared (EngineLinkReceiver::DeclareSubject)
// before its first Publish: the cell, F19 and the run-less value source at
// construction; a run's F3 (ordered, catalog::FactEdgeCapacity(run_scope,
// captured nodes)) and value source at `OpenRun`; a rule's F6, a robot's or
// carrier's F7 and a gripper target's F18 at the first read of the installed
// Deployment that names them (every install marks every kind; the set is the
// Deployment's). An index is reused only when the link holds no fact of it
// (`SubjectPending`). "Queued" facts take frame slots: F5's are added at
// construction (FactEdgeCapacity(stop_record) per Stop-ring record), the
// per-request F1/F9/F10/F11/F13-F16 ones per route at a run's open
// (RunFrameSlots, added by the elements through FactHooks::add_frame_slots).
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One mutex guards the hand-off queue only: a push or a swap, memory only,
//   no second lock, no call under it.
// - The sources are memory-only reads, each with its own short section, all
//   made on the publisher thread with no publisher lock held. The ones that
//   need the composition take its lock with try_lock only.
// - Publish/Send are memory hand-offs to the link's writer.
// - Encoding (C2): the publisher thread's one FlatBufferBuilder, kept across
//   frames (it grows only to the largest frame published so far). Left per
//   frame: the frame's own std::string (EngineLinkReceiver takes ownership),
//   the held copy's growth to a larger value, and the sources' DTO reads
//   (the Kernel's read API returns values).

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_core/stop_state.hpp>
#include <manyforge_core/types/io_rule_state.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_core/types/operation_runtime.hpp>
#include <manyforge_core/types/program_execution_control.hpp>
#include <manyforge_core/types/tcp_entry.hpp>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <flatbuffers/flatbuffers.h>

#include <algorithm>
#include <cstddef>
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
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_facts {

using engine_link::LinkErrorIn;
using link::L1Fact;

/// Frame slots one route may need for its request's "queued" facts beyond
/// its `accepted` and `result`: a route carries a watch, a planning job,
/// a preparation, an arm, or an effect sent at a blend. An arm can announce
/// readiness and exact-stop disposition at most once each, and report a
/// terminal miss once. A motion, armed or not, has up to 8 triggers, each
/// fired once, answered once and failing late once; an effect can fail late
/// once.
inline constexpr std::size_t kQueuedFactFramesPerRoute = std::max({
    link::catalog::FactEdgeCapacity(L1Fact::watch_matched, 0U),
    link::catalog::FactEdgeCapacity(L1Fact::job, 0U),
    link::catalog::FactEdgeCapacity(L1Fact::preparation_discarded, 0U),
    link::catalog::FactEdgeCapacity(L1Fact::blend_status, 0U) +
        link::catalog::FactEdgeCapacity(L1Fact::blend_not_possible, 0U) +
        static_cast<std::uint32_t>(core::kExecutionMaxMotionTriggers) *
            (link::catalog::FactEdgeCapacity(L1Fact::trigger_fired, 0U) +
             link::catalog::FactEdgeCapacity(L1Fact::trigger_result, 0U) +
             link::catalog::FactEdgeCapacity(L1Fact::late_failure, 0U)),
    link::catalog::FactEdgeCapacity(L1Fact::late_failure, 0U),
});

/// The point a trigger fired at, as the link names it.
[[nodiscard]] constexpr link::TriggerPointUsed TriggerPointUsedOf(const core::ExecutionTriggerPointUsed used) noexcept {
  switch (used) {
    case core::ExecutionTriggerPointUsed::kPoint: break;
    case core::ExecutionTriggerPointUsed::kIfNotBlendedIn: return link::TriggerPointUsed::point_if_not_blended_in;
    case core::ExecutionTriggerPointUsed::kIfBlendingOut: return link::TriggerPointUsed::point_if_blending_out;
    case core::ExecutionTriggerPointUsed::kAtCommit: return link::TriggerPointUsed::at_commit;
    case core::ExecutionTriggerPointUsed::kAtStart: return link::TriggerPointUsed::at_start;
  }
  return link::TriggerPointUsed::point;
}

/// R4, C17: the link's frame slots of a run's routes (`open_run`
/// `route_capacity`: its leaves', its Stops' at their structural maximum and
/// its work's). Each route holds at most its `accepted`, its `result` and its
/// request's "queued" facts at once.
[[nodiscard]] constexpr std::size_t RunFrameSlots(const std::size_t route_capacity) noexcept {
  return (2U + kQueuedFactFramesPerRoute) * route_capacity;
}

// ---------------------------------------------------------------------------
// Sources: what one read takes, per kind, typed (DTOs). Each function is a
// bounded memory-only read that takes and releases its own lock and never
// waits for one held across slow work (composition reads use try_lock and
// return nullopt while busy: the subject keeps its last published value until
// the kind's next mark).
// ---------------------------------------------------------------------------

/// F3 and open_run's `run_scope`: the claimed run's scope and the Stop
/// stream facts.
struct RunScopeRead {
  /// The claimed run whose scope was read, if any.
  std::optional<std::uint64_t> program_run_id;
  core::ProgramExecutionScopeStateDTO scope{};
  /// `program_run_hold`, `last_stop_event_id` (the newest Stop event of this
  /// application start, also with no claim), `stop_progress_sequence`.
  core::StopStreamFactsDTO stop_facts{};
};

/// F3's value (RunScopeValue), also open_run's `run_scope` (worker E).
[[nodiscard]] flatbuffers::Offset<link::RunScopeValue> WriteRunScopeValue(
    flatbuffers::FlatBufferBuilder &fbb, const RunScopeRead &read);

/// F4: one operation named, with `resident`; an operation the Kernel retired
/// gets one last row with `resident: false`, after which it is no longer
/// published; one that is gone is left out of the read.
struct OperationRead {
  std::uint64_t operation_id{};
  core::OperationStateDTO operation;
  bool resident{};
  /// The full assessment (D17) and its participants; absent while none.
  std::optional<core::OperationRecoveryProjectionDTO> recovery;
};

/// F7 `active_tcp`, per robot.
struct ActiveTcpRead {
  std::string component_id;
  std::optional<core::TcpEntryReferenceDTO> entry;
  std::uint64_t registration_generation{};
  std::uint64_t sequence{};
};
/// F7 `grasp_lost`, per carrier target: the newest loss.
struct GraspLostRead {
  std::string component_id;
  std::string command_target_id;
  std::string object;
  std::string sequence;
};
/// F7 `io_anomaly`, per I/O device: its anomaly counters since the run opened.
struct IoAnomalyRead {
  std::string component_id;
  std::int64_t output_overwritten{};
  std::int64_t wrong_io_seq_number{};
  std::int64_t output_externally_set{};
};
struct SystemValuesRead {
  std::vector<ActiveTcpRead> active_tcp;
  std::vector<GraspLostRead> grasp_lost;
  std::vector<IoAnomalyRead> io_anomaly;
};

/// F18 (OD-422 (1)): one gripper target's status and its command scope.
struct GripperStatusRead {
  std::string component_id;
  std::string command_target_id;
  std::uint64_t active_control_configuration_generation{};
  std::string active_control_configuration_id;
  std::uint64_t command_id{};
  std::uint64_t generation{};
  std::optional<bool> grasp_confirmed;
  std::uint64_t revision{};
  std::string source_epoch;
  std::string source_id;
  std::string source_revision;
  link::GripperCommandState state{link::GripperCommandState::idle};
};

/// F19 (OD-415 NM-6).
struct DeploymentIdentityRead {
  std::uint64_t active_publication_generation{};
  std::string application_start_id;
  std::string graph_revision;
  std::string retained_bundle_id;
};
struct ResetCapabilityRead {
  bool available{};
  std::optional<std::string> reason;
  std::optional<DeploymentIdentityRead> expected_deployment_identity;
};

/// F9: a planning job's state, by job id.
struct JobRead {
  std::string job_id;
  link::PlanningJobState state{link::PlanningJobState::accepted};
};

/// F8: the cell's value written into the publisher's builder by its source
/// (its component, latch, fault and hold tables are shared with the replies'
/// writers); nullopt when no Kernel is installed (no cell: a value that does
/// not exist, never "busy").
using CellWrite =
    std::function<std::optional<flatbuffers::Offset<link::CellValue>>(flatbuffers::FlatBufferBuilder &)>;

struct Source {
  /// F8.
  CellWrite write_cell;
  /// F3, and the anchor of F5.
  std::function<RunScopeRead()> read_run_scope;
  /// F5: one Stop event's record; nullopt once it left the Kernel's ring.
  std::function<std::optional<core::StopEventStatusDTO>(std::uint64_t event_id)> read_stop;
  /// F4: the operations named.
  std::function<std::vector<OperationRead>(const std::vector<std::uint64_t> &operation_ids)> read_operations;
  /// F6: every installed rule.
  std::function<std::vector<core::IoRuleStateFactDTO>()> read_rule_states;
  /// F7; nullopt while the composition is busy.
  std::function<std::optional<SystemValuesRead>()> read_system_values;
  /// F9: the planning jobs.
  std::function<std::vector<JobRead>()> read_jobs;
  /// F18: every gripper's current status, the baseline of a subject whose
  /// changes are pushed; nullopt while the composition is busy. Optional
  /// (empty: no grippers).
  std::function<std::optional<std::vector<GripperStatusRead>>()> read_gripper_statuses;
  /// F19; nullopt while the composition is busy (try_lock). Optional.
  std::function<std::optional<ResetCapabilityRead>()> read_reset_position_capability;
};

/// F1: a met watch's value (the watch's own request chooses the arm:
/// register_io_watch -> io, rules watch_value -> rule).
using WatchMet = std::variant<core::IoWatchResultDTO, core::IoRuleStateFactDTO>;
/// F1: reads one watch at its source (memory only); its value once met, else
/// nullopt. A met watch stays met at its source until released.
using WatchRead = std::function<std::optional<WatchMet>()>;
/// O20: whether the source is ready now.
using ReadyProbe = std::function<bool()>;

/// F1's `rule` arm value (RuleWatchMatch), from the Kernel's match.
[[nodiscard]] flatbuffers::Offset<link::RuleWatchMatch> WriteRuleWatchMatch(
    flatbuffers::FlatBufferBuilder &fbb, const core::IoRuleStateFactDTO &match);

/// The link (EngineLinkReceiver), memory hand-offs.
struct Sink {
  /// Send: an encoded `accepted` / `result` frame.
  std::function<bool(std::string frame)> send;
  /// Publish: a fact frame of a declared subject (unused for "queued").
  std::function<bool(std::uint32_t subject, std::string frame)> publish;
  /// DeclareSubject (configuration).
  std::function<void(std::uint32_t subject, std::uint32_t edge_capacity)> declare;
  /// SubjectPending.
  std::function<bool(std::uint32_t subject)> pending;
  /// AddFrameSlots (configuration).
  std::function<void(std::size_t frames)> add_frame_slots;
  /// RemoveFrameSlots (a closed run's routes, after its last result).
  std::function<void(std::size_t frames)> remove_frame_slots;
};

/// Configuration the publisher sizes from.
struct Capacities {
  /// The Kernel's Stop-ring records (`R`, ResourceAddressedExecutionKernel
  /// config `request_replay_capacity`): F5 frame slots.
  std::size_t stop_ring_records{};
};

/// One subject a `current_facts` read names (OD-470 (bg) 111).
/// Why a blend ends in an exact stop; `node_instance_id` empty: no node.
struct BlendReason {
  link::P2BlendReasonCode code{};
  std::string node_instance_id;
};

struct SubjectKey {
  L1Fact fact{L1Fact::NONE};
  /// system_value: the subject's kind (SystemValueSubject); else unused.
  std::uint8_t kind{};
  /// rule_state: rule id; gripper_status / system_value: component id.
  std::string first;
  /// gripper_status / grasp_lost: command target id.
  std::string second;
};

class EngineFactPublisher {
 public:
  EngineFactPublisher(Source source, Sink sink, Capacities capacities);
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

  // Hand-offs: any thread, memory only, never blocking.

  /// The router's encoded answer frame (EngineRequestRouter::Sink::frame):
  /// an `accepted` goes to the link at once (its producer's order); a
  /// `result` is sequenced with the facts (R1, R3, R4). On the publisher
  /// thread itself (a `current_facts` answer) it is sent at once, in order.
  bool Answer(std::string frame);
  /// A refusal (EngineRequestRouter::Sink::refusal): encoded here (the view
  /// lives for the call only), then as a result.
  bool Refuse(std::uint64_t request_id, const LinkErrorIn &error);
  /// F4 for the operation the request opened, after its `accepted`.
  /// Published until the operation is no longer resident, after the
  /// request's result too (a held node's assessment, OD-396).
  void BindOperation(std::uint64_t request_id, std::uint64_t operation_id);
  /// F1 for a watch request, after its `accepted`. Published once, when met,
  /// and never after the request's result.
  void BindWatch(std::uint64_t request_id, WatchRead read);
  /// F9 for a plan request's job, after its `accepted`.
  void BindPlanningJob(std::uint64_t request_id, std::string job_id);
  /// F10: a one-time invalidation of the preparation owned by this request.
  /// The hand-off follows the caller's publication order and may follow
  /// the prepare result. Called after releasing the preparation owner's lock.
  void PreparationDiscarded(std::uint64_t request_id, link::PreparationDiscardReason reason);
  /// Before B's terminal result, in the same publisher sequence. These
  /// changes are edges of one arm; they are not replayed after reconnect.
  void BlendStatus(std::uint64_t request_id, link::P2BlendStatus status,
                   std::optional<BlendReason> reason);
  /// F13; `error_reason` (OD-652): the original typed refusal behind `reason`.
  void BlendNotPossible(std::uint64_t request_id, link::P2BlendReasonCode reason,
                        std::string node_instance_id,
                        std::optional<link::ErrorReason> error_reason = std::nullopt);
  /// F14: a trigger of the motion's request fired; before the motion's result.
  void TriggerFired(std::uint64_t request_id, const core::ExecutionTriggerDue &due, double lag_s);
  /// F15: the answer of a trigger's write that the motion's result does not
  /// list; after that result.
  void TriggerResult(std::uint64_t request_id, std::uint8_t index, link::TriggerOutcome outcome,
                     std::optional<core::ErrorDTO> error);
  /// F16: an effect (`index` null) or a motion's trigger failed after the
  /// motion went on; `stopped_request_id` is the motion stopped for it, 0 for
  /// none. Published in the hand-off order, so after the failed answer and
  /// before the stopped motion's result.
  void LateFailure(std::uint64_t request_id, std::optional<std::uint8_t> index, core::ErrorDTO error,
                   std::uint64_t stopped_request_id);
  /// O20: a baseline frame of the run was refused `bb_source_not_ready`
  /// (before that refusal's hand-off). The ready fact is published once, on
  /// the first read whose probe answers ready, with subject {program_run_id};
  /// run 0 is the run-less source between runs, subject {program_run_id: null}.
  void NoteValueSourcePending(std::uint64_t program_run_id, ReadyProbe probe);
  /// `open_run` (worker E, before its answer): the run's subjects (F3 with
  /// FactEdgeCapacity(run_scope, nodes) edge entries, its value source).
  void OpenRun(std::uint64_t program_run_id, std::uint32_t nodes);
  /// `close_run`: the run's subjects are no longer published.
  void CloseRun(std::uint64_t program_run_id);
  /// R4: a closed run's route frame slots, handed over after its `close_run`
  /// result; removed from the link (Sink::remove_frame_slots) once that
  /// result and every result handed over before it are on the link (C3, C17).
  void ReleaseFrameSlots(std::size_t frames);
  /// F7 `active_tcp` at each confirmed change, `grasp_lost` at each loss,
  /// F18 at each gripper status change (OD-422): published in call order;
  /// the link keeps the latest (F7) or the latest with its edges (F18).
  void PushActiveTcp(ActiveTcpRead change);
  void PushGraspLost(GraspLostRead loss);
  /// F7 `io_anomaly` at each change of an I/O device's counters. Handed over
  /// before the result of the write it belongs to, so the link carries the
  /// raised counter before that result (the hand-offs are sequenced).
  void PushIoAnomaly(IoAnomalyRead change);
  void PushGripperStatus(GripperStatusRead change);
  /// The engine link is held (its hello was answered): every subject is
  /// read and published anew, at this position (OD-456).
  void Resync();
  /// OD-470 (bg) 111: the engine's read of the current value of the subjects
  /// it declared. The subjects' kinds are read at the read's position and
  /// their changes published first; then `answer` gets the encoded
  /// `run_current_facts` result (CurrentFactsResult), on the publisher thread:
  /// `values` [{subject, value | null}], null when the host holds no value.
  /// `members`' subjects are copied before this returns.
  void CurrentFacts(std::uint64_t request_id, const link::CurrentFactsMembers &members,
                    std::function<bool(std::string result_frame)> answer);

  /// Subjects declared so far (tests, diagnostics).
  [[nodiscard]] std::uint32_t subjects_declared() const noexcept { return next_subject_; }

 private:
  struct ResultEntry {
    std::uint64_t request_id;
    std::string frame;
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
  struct PreparationDiscardedEntry {
    std::uint64_t request_id;
    link::PreparationDiscardReason reason;
  };
  struct BlendStatusEntry {
    std::uint64_t request_id;
    link::P2BlendStatus status;
    std::optional<BlendReason> reason;
  };
  struct BlendNotPossibleEntry {
    std::uint64_t request_id;
    link::P2BlendReasonCode reason;
    std::string node_instance_id;
    std::optional<link::ErrorReason> error_reason;
  };
  struct TriggerFiredEntry {
    std::uint64_t request_id;
    core::ExecutionTriggerDue due;
    double lag_s;
  };
  struct TriggerResultEntry {
    std::uint64_t request_id;
    std::uint8_t index;
    link::TriggerOutcome outcome;
    std::optional<core::ErrorDTO> error;
  };
  struct LateFailureEntry {
    std::uint64_t request_id;
    std::optional<std::uint8_t> index;
    core::ErrorDTO error;
    std::uint64_t stopped_request_id;
  };
  struct PendingSourceEntry {
    std::uint64_t program_run_id;
    ReadyProbe probe;
  };
  struct OpenRunEntry {
    std::uint64_t program_run_id;
    std::uint32_t nodes;
  };
  struct CloseRunEntry {
    std::uint64_t program_run_id;
  };
  struct ReleaseSlotsEntry {
    std::size_t frames;
  };
  using ChangeEntry = std::variant<ActiveTcpRead, GraspLostRead, IoAnomalyRead, GripperStatusRead>;
  struct ResyncEntry {};
  struct CurrentFactsEntry {
    std::uint64_t request_id;
    std::vector<SubjectKey> subjects;
    std::function<bool(std::string)> answer;
  };
  using Entry = std::variant<ResultEntry, BindOperationEntry, BindWatchEntry, BindJobEntry,
                             PreparationDiscardedEntry, BlendStatusEntry, BlendNotPossibleEntry, LateFailureEntry,
                             PendingSourceEntry, TriggerFiredEntry, TriggerResultEntry,
                             OpenRunEntry, CloseRunEntry, ReleaseSlotsEntry, ChangeEntry, ResyncEntry,
                             CurrentFactsEntry>;
  /// The mark kind whose read holds `fact`'s current value.
  [[nodiscard]] static std::uint32_t KindOfFact(L1Fact fact) noexcept;
  struct Sequenced {
    std::uint64_t sequence{};
    Entry entry;
  };

  /// One read of the marked kinds.
  struct Cut {
    std::uint32_t kinds{};
    /// F8, encoded at the read (its source writes it): the frame's bytes in
    /// `cell_frame_`; false: no cell.
    bool cell{};
    RunScopeRead run_scope;
    std::vector<core::StopEventStatusDTO> stops;
    /// The request and operation IDs included in this cut's F4 read.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> queried_operations;
    std::vector<OperationRead> operations;
    std::vector<core::IoRuleStateFactDTO> rules;
    std::optional<SystemValuesRead> system_values;
    std::vector<JobRead> jobs;
    std::optional<std::vector<GripperStatusRead>> gripper_statuses;
    std::optional<ResetCapabilityRead> reset_position_capability;
    std::vector<std::pair<std::uint64_t, WatchMet>> watches;
    std::vector<std::uint64_t> ready;
    /// A try_lock source (F7, F18, F19) answered busy: this cut did not see
    /// that kind's current value. (F8's "none" is "no cell", not busy.)
    bool busy{};
  };

  /// What the publisher holds per subject or per frame-subject key: the
  /// declared subject index (kNoSubject for a "queued"/"pending" fact) and
  /// the last published frame (dedup, `current_facts`).
  static constexpr std::uint32_t kNoSubject = ~std::uint32_t{0U};
  struct Held {
    std::uint32_t subject{kNoSubject};
    std::uint32_t edge_capacity{};
    std::string frame;
  };

  void Push(Entry entry);
  [[nodiscard]] std::deque<Sequenced> Take();
  [[nodiscard]] static std::uint32_t KindsOf(const Entry &entry) noexcept;
  void Process(Entry &entry);
  /// Reads `kinds` and publishes what changed; `last`: the iteration's last
  /// step, whose read may meet hand-offs made meanwhile. True when every
  /// source of `kinds` was read (none answered busy).
  bool Publish(std::uint32_t kinds, bool last);
  void AnswerCurrentFacts(CurrentFactsEntry &read);
  void AnswerHeldReads();
  [[nodiscard]] Cut ReadCut(std::uint32_t kinds);
  void SendCut(const Cut &cut);
  /// R1: the changed facts naming `request_id`, read now.
  void RefreshRequest(std::uint64_t request_id);
  void SendResult(std::uint64_t request_id, std::string frame);

  // --- subjects and encoding -------------------------------------------------
  /// The key text of (fact, kind/number, first, second) in `key_` (reused).
  const std::string &Key(L1Fact fact, std::uint64_t number, std::string_view first = {},
                         std::string_view second = {});
  /// The held entry of `key_`, declared as a subject of `edge_capacity`
  /// entries for a "latest"/"ordered" fact at its first use (configuration
  /// points: see the header comment).
  Held &Subject(L1Fact fact, std::uint32_t edge_capacity);
  /// Forgets `key_`'s subject (its index is reused once the link holds no
  /// fact of it).
  void Forget();
  /// Finishes the fact frame `fact` (of union type `type`) in `fbb_`; for an
  /// "ordered" fact with `edge_capacity` placeholder entries.
  void FinishFact(L1Fact type, flatbuffers::Offset<void> fact, std::uint32_t edge_capacity);
  /// Publishes `fbb_`'s finished frame for `key_` when it differs from the
  /// one last published there.
  void Emit(L1Fact type, std::uint32_t edge_capacity);
  /// As Emit; `only_first`: only when nothing was published for `key_` yet
  /// (a baseline of a subject whose changes are pushed).
  bool EmitIf(L1Fact type, std::uint32_t edge_capacity, bool only_first);

  void PublishRunScope(std::uint64_t run, const RunScopeRead &read);
  void PublishStop(const core::StopEventStatusDTO &stop);
  void PublishOperation(std::uint64_t request_id, const OperationRead &operation);
  void PublishRule(const core::IoRuleStateFactDTO &rule);
  void PublishRuleDropped(const std::string &rule_id);
  void PublishActiveTcp(const ActiveTcpRead &value);
  void PublishGraspLost(const GraspLostRead &value, bool baseline);
  void PublishIoAnomaly(const IoAnomalyRead &value, bool baseline);
  void PublishGripperStatus(const GripperStatusRead &value, bool baseline);
  void PublishResetCapability(const ResetCapabilityRead &value);
  void PublishJob(std::uint64_t request_id, link::PlanningJobState state);
  void PublishWatch(std::uint64_t request_id, const WatchMet &met);
  void PublishReady(std::uint64_t run);

  void Run(std::stop_token stop);

  Source source_;
  Sink sink_;

  std::mutex mutex_;  // guards queue_ only
  std::deque<Sequenced> queue_;

  // Publisher-thread state (no lock: only the publisher thread, or RunOnce's
  // caller in tests, touches it).
  flatbuffers::FlatBufferBuilder fbb_;
  /// "Ordered" placeholders (every field ~0), sized to the largest capacity.
  std::vector<link::FactEdge> placeholders_;
  std::string key_;
  /// Per subject key: its index and the last frame published.
  std::map<std::string, Held, std::less<>> held_;
  /// Subject indices forgotten, reused once not pending.
  std::vector<std::uint32_t> free_subjects_;
  std::uint32_t next_subject_{0U};
  /// The cell's frame of the last read (F8 writes at its read).
  std::string cell_frame_;
  /// F4: request id -> operation id.
  std::map<std::uint64_t, std::uint64_t> operations_;
  /// F1: request id -> reader; a watch is dropped once its F1 was published.
  std::map<std::uint64_t, WatchRead> watches_;
  /// F9: job id -> request id.
  std::map<std::string, std::uint64_t, std::less<>> jobs_;
  /// O20: run -> probe.
  std::map<std::uint64_t, ReadyProbe> pending_sources_;
  /// F3: run -> its captured node count (OpenRun).
  std::map<std::uint64_t, std::uint32_t> runs_;
  /// F5: the newest event published, and those published while not complete.
  std::optional<std::uint64_t> newest_stop_published_;
  std::set<std::uint64_t> open_stops_;
  /// F6: the installed rules published so far; a rule the catalog no longer
  /// has gets one last row (`installed: false`) and is forgotten.
  std::set<std::string, std::less<>> rules_;
  /// F3: the run whose scope was published last.
  std::optional<std::uint64_t> scope_run_;
  /// The marks taken by the last iteration (capacity reserved once).
  std::vector<core::ExecutionFactMarks::Mark> marks_;
  /// The first iteration reads every kind.
  bool baseline_due_{true};
  /// OD-470 (bg): current-facts reads whose kinds were busy (an Apply held
  /// the composition), in arrival order; answered at a later wake. Bounded by
  /// the engine: one declare-read outstanding at a time.
  std::vector<CurrentFactsEntry> held_reads_;

  std::jthread thread_;
};

/// The Stop ring's span the publisher reads back after a gap (several Stops
/// between two reads); older events left the ring.
inline constexpr std::uint64_t kMaximumStopRecordsPerCut = 64U;

}  // namespace manyforge::roboplan_backend::host_detail::engine_facts
