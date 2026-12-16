#pragma once

// The engine's one event loop (model §2.2, "One event loop"; D5, D37;
// contract §1; OD-470 (aw)): it owns every run, every route and every kept
// subject. No period drives it and no high-rate data reaches it (E6): it
// moves on arrivals, on deadlines and on run controls only.
//
// Reading (N1). The loop reads its sockets itself: one epoll set, fixed at
// start (AddSource: the link ports L1-L3, and the P1/P2 sources of the
// surface), holds them and the wake descriptor (stop and signals). Level
// triggered: for each ready source it reads one message (a non-blocking
// read; a message's packets go into the source's one reassembly buffer, N2)
// and handles it completely, then asks again with no wait. Per-source order
// is the socket's (E5); sources are served one message each in turn; the
// kernel's receive buffer is the only buffer. With nothing ready it waits
// until the earliest deadline.
//
// Handling one arrival (Arrive, LinkClosed, OperatorCommand):
// 1. Route it. `accepted` and `result` by request id to the run or the owner
//    sink that sent it (the route ends at the result, or at its release for
//    `facts_follow_result`); a fact naming a request the same way; a fact
//    naming a `program_run_id` to that run; any other fact to its declared
//    engine-wide subject (N4), whose current value it becomes (or absent,
//    when its row says the subject is gone: `installed` or `resident`
//    false). A fact of an undeclared subject reaches the loop client
//    (History, the scene preparation) only (B4).
// 2. The run's observer sees it first; then every interested wait judges it
//    at once, in (run, leaf) order (Run::Arrive, Run::JudgeWatched). Nothing
//    is stored between arrival and judgement.
// 3. Each run woken by it is stepped until it is quiescent, in wake order,
//    before the next message is read (N6, B1): the next request leaves in
//    the arrival's turn.
//
// The link checks of the receiver's frames that need the outstanding
// requests (an `accepted` or a `result` for an unknown request, a second
// `accepted`, a fact before its request's `accepted`; contract §1, R1) read
// the routes: the routes are the single outstanding-request record (N5). A
// request's route stays until its result even when its attempt or its run
// ended or its owner sink went away; such a late answer is dropped.
//
// Rules: the loop never waits on a peer, a disk or a lock (OD-213, OD-118):
// a send is a non-blocking send on the loop (the socket buffer the only
// buffer; a peer that stops reading is a link fault), a log line is the
// LogSink's hand-off (the RecordsWriter).
//
// Tables (C2, C3, C6): routes are one fixed-capacity index, reserved at run
// open from each run's image ((2+1) x leaves, N5, and its Stop routes,
// 2 x leaves + 2, OD-495 (8)) plus the owner requests' room; subjects are declared at configuration (DeclareSubjects); the runs'
// ready ring holds every open run. An arrival only overwrites a subject's
// value, judges and queues: nothing grows on the arrival path.
//
// Stops (OD-541): an engine Stop goes on the urgent link (a source of the
// epoll set like the link ports, UrgentStopPort), its logical L1 route
// reserved first; each run is one urgent producer, its FIFO sized at open
// (RunUrgentStops). The send is non-blocking like every other.

#include "manyforge_program_engine/bounded_tables.hpp"
#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/late_series.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

class EventLoop;

/// The routes reserved for owner requests (the cycle owner's reads and rows,
/// the between-runs value source; never a run's Stop or work, which go on
/// the run's own routes, RunStopRoutes and RunWorkRoutes): the engine never
/// holds more, and its hello tells each receiver this number
/// (`owner_routes`, OD-470 (bo)). Derived (C16) as the sum of the producers'
/// structural maxima (OD-494 (4), OD-497 (29)), each holding its route until
/// its answer; the P1 term is the schema's bound (p1.fbs P1Bound.slots).
/// The P1 command slots' requests: one per Manager relay slot.
inline constexpr std::uint32_t kOwnerRoutesP1 = static_cast<std::uint32_t>(link::P1Bound::slots);
/// The cycle owner's command row (one at a time, G.11): its own request or,
/// between runs, its stored-value edit's one frame.
inline constexpr std::uint32_t kOwnerRoutesCommandRow = 1U;
/// The Applied scene preparation.
inline constexpr std::uint32_t kOwnerRoutesScenePreparation = 1U;
/// The rule-activation reset, the current-facts read and the FollowSubjects
/// read: one each in flight (OD-497 (29b)).
inline constexpr std::uint32_t kOwnerRoutesRuleReads = 3U;
/// The between-runs value source's follow (its Applied Program read, then
/// its `targets` read).
inline constexpr std::uint32_t kOwnerRoutesValueSourceFollow = 1U;
/// The between-runs source's baseline (or the one after its ready fact) and
/// its one loss declaration (OD-498 (c)).
inline constexpr std::uint32_t kOwnerRoutesValueSourceFrames = 2U;
/// No fact-driven frame counts: `interrupt_state.<rule>` is not published
/// and `motion_group_state.<group>` is a run's level frame (OD-510 (9)).
inline constexpr std::uint32_t kOwnerRoutes = kOwnerRoutesP1 + kOwnerRoutesCommandRow + kOwnerRoutesScenePreparation +
                                              kOwnerRoutesRuleReads + kOwnerRoutesValueSourceFollow +
                                              kOwnerRoutesValueSourceFrames;

/// The request routes a run's leaves hold at most (N5): each wait's inline
/// entries (wait.hpp) and one kept past its result per leaf
/// (`facts_follow_result`).
[[nodiscard]] constexpr std::size_t RunNodeRoutes(const std::size_t leaves) noexcept {
  return (kInlineWaitRequests + 1U) * leaves;
}

/// The Stop share of the run's own routes (OD-495 (8) rule 2): the engine's
/// Stops of a run go on routes sized at its open, never on the shared owner
/// routes; every other source of those routes is counted too
/// (RunWorkRoutes), so no other request takes a Stop's place. Each Stop source counted at its
/// structural maximum, a Stop holding its route until the Stop ends:
/// - a leaf's `simulation_not_playing` Stop of its groups (RunOwner, leaf
///   end `kNotStarted`): at most one per leaf (a leaf ends once per attempt,
///   and the moving actions stay disabled while a Stop is pending,
///   `containment_pending`);
/// - the failure pause's Stop (RunOwner::PauseStop): one per tick round with
///   a new hold, each hold a leaf's: at most one per leaf;
/// - the publication-fault Stop (RunOwner::OnPublicationFault): one, the
///   run's publisher latches its fault once (ValuePublisher::Latch);
/// - the Program Stop of the run's Reset (CycleOwner, phase kStopping): one.
[[nodiscard]] constexpr std::size_t RunStopRoutes(const std::size_t leaves) noexcept {
  return 2U * leaves + 2U;
}

/// The work share of the run's own routes (OD-497 (29a), (29c)): the run
/// owner's Program-dependent requests go on the routes sized at its open,
/// never on the shared owner routes. Each source counted at its structural maximum, a
/// request holding its route until its result:
/// - a motion-attention check (Resume's per held motion, or Retry's): one
///   per leaf (one command row at a time, CycleOwner G.11);
/// - an operation recovery (a Resume's or a manual handover's cleanup per
///   held node, an offer's owner action): one per leaf;
/// - a failure hold's close and its releases (Continue, a manual result, a
///   branch's ending): two per leaf (the close, then the selection's and
///   the node's release);
/// - AfterResult bookkeeping: one per leaf (it keeps the leaf's route until
///   its answer, the one RunNodeRoutes keeps past its result);
/// - a command row's own request (start or release a selection, release a
///   Halt, a manual handover's read, an operator value edit's one frame):
///   one;
/// - the Mock pause: one, the latest snapshot sent at its answer (29c);
/// - the run's value frames (OD-510 (9)): the level frame of
///   `motion_group_state.<group>`, one in flight, the latest values sent at
///   its answer: one; the source's baseline (or the one after its ready
///   fact) and its one loss declaration: two; a grasp-lost write: one per
///   leaf (a target's next loss needs that leaf's next grasp).
[[nodiscard]] constexpr std::size_t RunWorkRoutes(const std::size_t leaves) noexcept {
  return 6U * leaves + 5U;
}

/// A run's routes on L1 (`open_run` `route_capacity`): its leaves', its
/// Stops' and its work's (the Stops and the work are L1 requests; the L2/L3
/// capacity notices carry RunNodeRoutes only).
[[nodiscard]] constexpr std::size_t RunRoutes(const std::size_t leaves) noexcept {
  return RunNodeRoutes(leaves) + RunStopRoutes(leaves) + RunWorkRoutes(leaves);
}

/// The run's urgent Stops (OD-541 (2), C17): the run is one urgent producer;
/// at most one of its Stops awaits the host's acceptance, the next ones wait
/// in the run's FIFO, sized at open to every Stop the run can have at once:
/// its owner Stops (RunStopRoutes) and its leaves' own Stops (`kernel.cell_stop`,
/// `motion.stop_groups`: a leaf holds one request at a time, so one per leaf).
/// Each queued Stop keeps its encoded command (kMaxUrgentCommandBytes).
[[nodiscard]] constexpr std::size_t RunUrgentStops(const std::size_t leaves) noexcept {
  return RunStopRoutes(leaves) + leaves;
}

/// A link's sending side (EngineLinkPort in production; a fake in tests).
class RequestSender {
 public:
  virtual ~RequestSender() = default;
  /// Encodes `request` (its link's frame) with the request id it assigns,
  /// `run` and `node`, and sends it at once, never waiting: the request id,
  /// or the link's typed refusal (nothing sent).
  [[nodiscard]] virtual std::variant<std::uint64_t, TypedError> Send(const OutgoingRequest &request,
                                                                     std::optional<RunId> run,
                                                                     const link::NodeAddressIn *node) = 0;
  /// L2, L3 (OD-470 (bo)): the routes `run` can hold outstanding on the
  /// link (open), or that it holds no more (`closed`, the same number). A
  /// send that finds the receiver not reading is a link fault, as for a
  /// request.
  virtual void SendRunCapacity(RunId run, std::uint32_t routes, bool closed) = 0;
};

/// The Stop rows the engine sends on its urgent link (OD-541 (7), the
/// Engine cross-link): `robot_stop`, `run_stop_program_run`,
/// `run_stop_program_selection`, `cell_cell_stop`. Each keeps its logical L1
/// route (request id, accepted, result, as today); only its command travels
/// on the urgent link. `*_stop_query` and `*_cancel` stay ordered on L1.
[[nodiscard]] bool IsUrgentStop(const OutgoingRequest &request) noexcept;

/// The urgent link's sending side (UrgentStopPort in production; a fake in
/// tests). OD-541: one SEQPACKET socketpair to the host, one frame per Stop.
class UrgentSender {
 public:
  virtual ~UrgentSender() = default;
  /// The next L1 request id, taken without an L1 frame (the Stop's logical
  /// L1 route, reserved before its urgent send), or L1's typed refusal (L1
  /// closed).
  [[nodiscard]] virtual std::variant<std::uint64_t, TypedError> ReserveL1RequestId() = 0;
  /// The Stop `request` (IsUrgentStop) as the urgent request's execution
  /// command, in the sender's command encoder (valid until the next call;
  /// reserved at start, C2), or the typed refusal (nothing to send).
  /// `l1_request_id`, `run`: its L1 route (a stand-in records them).
  [[nodiscard]] virtual std::variant<std::span<const std::uint8_t>, TypedError> EncodeStop(
      const OutgoingRequest &request, std::uint64_t l1_request_id, std::optional<RunId> run) = 0;
  /// Sends `command` at once, never waiting, as one urgent request carrying
  /// its correlation (UrgentEngineCorrelation: `l1_request_id`, the L1
  /// session epoch, `run`): its `request_seq`, or the link's typed refusal
  /// (closed; a full socket is the receiver not reading, a link fault that
  /// the next read reports).
  [[nodiscard]] virtual std::variant<std::uint64_t, TypedError> SendStop(std::span<const std::uint8_t> command,
                                                                         std::uint64_t l1_request_id, RunId run) = 0;
};

/// A descriptor in the loop's epoll set (N1): a link port, P1, P2.
class LoopSource {
 public:
  virtual ~LoopSource() = default;
  [[nodiscard]] virtual int fd() const noexcept = 0;
  /// The descriptor is readable (or closed): reads and hands to the loop at
  /// most one whole message, never waiting. A message whose packets have not
  /// all arrived stays in the source's reassembly buffer for the next round.
  virtual void OnReadable(EventLoop &loop) = 0;
  /// The descriptor has room again while the source asks for it
  /// (EventLoop::WatchWritable; OD-470 (bj) 132): sends what it kept, never
  /// waiting.
  virtual void OnWritable(EventLoop &loop) { static_cast<void>(loop); }
  /// The message this source holds (EventLoop::HoldForUrgent: L1's frame for
  /// a Stop whose urgent acceptance was not seen yet) may go on: the source
  /// hands it to the loop (Arrive) and rejoins the epoll set.
  virtual void OnHeldReleased(EventLoop &loop) { static_cast<void>(loop); }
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
  virtual void OnAnswer(RequestRef request, const LinkFrame &frame) = 0;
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
  virtual void OnUnroutedRunFact(RunId run, const LinkFrame &fact) {
    static_cast<void>(run);
    static_cast<void>(fact);
  }
  /// Every engine-wide fact (F8 `cell`, F17 `scene_revision`, ...), declared
  /// or not, before the runs see it (S2.4: the scene preparation waits for
  /// a pushed change after `authoring_not_ready`).
  virtual void OnGlobalFact(const LinkFrame &fact) { static_cast<void>(fact); }
  /// The link closed (OD-405, OD-470 (bd)), after its owner sinks and runs
  /// were told: its close cause and the error frame, when there was one.
  virtual void OnLinkClosed(const LinkLost &lost) { static_cast<void>(lost); }
  /// After every handled arrival and every turn.
  virtual void OnTurnEnd() {}
  /// The monotonic time the loop must turn at even with no run ready.
  [[nodiscard]] virtual std::optional<Nanoseconds> Deadline() const { return std::nullopt; }
};

/// One engine-wide subject the engine keeps (N4): declared at configuration
/// from the Deployment, the Applied Program and the catalog.
struct SubjectDeclaration {
  link::L1Fact fact{link::L1Fact::NONE};
  link::SystemValueSubject system{link::SystemValueSubject::NONE};
  std::string first;
  std::string second;
  std::optional<RunId> run;
  [[nodiscard]] SubjectView view() const noexcept { return {fact, system, first, second, run}; }
};

/// The loop's progress for P3 (OD-418 (3), N7): read by the liveness
/// thread, written by the loop.
struct LoopProgress {
  /// Completed turns, saturated at 2^53 - 1.
  std::atomic<std::uint64_t> turns{0U};
  std::atomic<bool> in_turn{false};
  /// The loop's epoll descriptor (it lives for the process): readable when
  /// any of the loop's sources or its wake descriptor is.
  std::atomic<int> epoll_fd{-1};

  /// A turn runs, or something waits to be read: read-only (poll of the
  /// epoll descriptor, no wait).
  [[nodiscard]] bool work_pending() const noexcept;
};

struct EngineConfig {
  Nanoseconds wake_to_quiescence_budget{kDefaultWakeToQuiescenceBudget};
  LateSeriesLimits late_lines{};
};

class EventLoop final : private RunServices {
 public:
  /// Makes the epoll set (start-up: throws std::runtime_error when it
  /// cannot). Declares the catalog's subjects (F8 `cell`, F17
  /// `scene_revision`, F19 `reset_position_capability`).
  EventLoop(const MonotonicClock &clock, LogSink &log, EngineConfig config = {});
  ~EventLoop() override;
  EventLoop(const EventLoop &) = delete;
  EventLoop &operator=(const EventLoop &) = delete;

  /// Before the first turn (L3: when it connects). A link without a sender
  /// refuses every request with its connection-lost code (L3 until it is
  /// connected). An L2 or L3 sender attached while runs are open is sent
  /// each open run's capacity notice at once (OD-470 (bo)), before any
  /// request of the run on it.
  void AttachLink(LinkId link, RequestSender &sender);
  /// Before the first turn (OD-541): the urgent link, on which every engine
  /// Stop (IsUrgentStop) goes; without it a Stop is refused with L1's
  /// connection-lost code.
  void AttachUrgent(UrgentSender &sender) noexcept { urgent_ = &sender; }
  /// Configuration: `source` joins the epoll set (a link port at start, L3
  /// when it connects; P1, P2).
  void AddSource(LoopSource &source);
  /// `source` leaves the epoll set (its link closed).
  void RemoveSource(LoopSource &source) noexcept;
  /// `source` (in the epoll set) is also served when writable, or no longer
  /// (OD-470 (bj) 132: a reply kept for a full socket).
  void WatchWritable(LoopSource &source, bool writable) noexcept;
  /// Configuration: the descriptor that wakes the loop (the signal
  /// handler's eventfd); its counter is drained when it is read.
  void SetWakeFd(int fd);
  /// Before the first turn (S2.4's cycle owner).
  void SetClient(LoopClient &client) { client_ = &client; }

  /// Configuration (at Deployment and at Apply, with no run open): the
  /// engine-wide subjects the engine keeps besides the catalog's (S2.4:
  /// active_tcp per component, grasp_lost per target, rule_state per
  /// declared `interrupt_state.<rule>`, gripper_status per tool target).
  /// Replaces the previous declaration; current values start absent.
  void DeclareSubjects(std::span<const SubjectDeclaration> subjects);

  /// S2.4, at run start. Refused with `program_capture_resolution_failed`
  /// when the tree cannot be built, or when the run id is already open.
  [[nodiscard]] std::variant<Run *, TypedError> OpenRun(RunSetup setup);
  /// S2.4, when the run ended: its open late series ends. Its requests'
  /// routes stay until their results (then dropped).
  void CloseRun(RunId run);
  [[nodiscard]] Run *FindRun(RunId run);
  /// The current value of a declared engine-wide subject; null when absent.
  [[nodiscard]] const KeptFact *LatestFact(const FactKey &key) const { return LatestGlobalFact(key); }
  /// OD-470 (bg) 111: the answer of the declared subjects' `current_facts`
  /// read, in `message` (the verified frame being read): each row's value
  /// becomes its declared subject's current value, a null value makes it
  /// absent. Rows of a subject not declared (a declaration replaced since the
  /// read) change nothing. The one way a read value reaches a subject.
  void ApplyCurrentFacts(std::string_view message, const link::CurrentFactsResult &result);

  /// Sends a request that is no node's own action (no node address), for a
  /// run or outside any run. Its answers go to `sink` until its result (also
  /// after the run closed). The link's typed refusal otherwise. A request
  /// marked `run_work` naming an open run (its Stops, its Program-dependent
  /// work) holds one of that run's own routes, sized at its open with every
  /// source counted (RunStopRoutes + RunWorkRoutes; OD-495 (8) rule 2,
  /// OD-497 (29a)), never a shared owner route.
  [[nodiscard]] std::variant<RequestRef, TypedError> SendOwnerRequest(std::optional<RunId> run,
                                                                     const OutgoingRequest &request,
                                                                     OwnerAnswerSink &sink);
  /// `sink` is going away: its later answers are dropped.
  void ForgetOwnerSink(const OwnerAnswerSink &sink);

  // --- Arrivals: each is handled completely, the woken runs stepped. ---

  /// The link rules of a receiver frame after the hello that need the
  /// routes (contract §1, R1): nullopt, or the rule it breaks (the port then
  /// closes the link with it, kViolation, and hands nothing on). Records an
  /// `accepted`. A result or fact for a run's request is within the run's
  /// declared capacities (OD-510 (2), Run::Admit). A link port calls it
  /// before Arrive.
  [[nodiscard]] std::optional<LinkBreach> Admit(const LinkFrame &frame);
  /// An `accepted`, `result` or `fact` after the hello (a link port's read
  /// step, after Admit; tests): handled completely, within this call (the
  /// frame's views are the port's read buffer).
  void Arrive(const LinkFrame &frame);
  /// The link closed (OD-405: a component fault): every request on it
  /// without its result is unknown; owner sinks are told in request-id
  /// order, then every run, then its waits on that link judge it.
  void LinkClosed(LinkId link, engine_link::LinkClosed closed);
  /// An operator command (P1), for the cycle owner.
  void OperatorCommandArrived(OperatorCommand command);

  // --- The urgent link (OD-541, the Engine cross-link). ---
  //
  // An engine Stop keeps its logical L1 route: its L1 request id is taken
  // and its route added before its urgent send; the host answers its
  // acceptance on the urgent link and its `accepted` and `result` on L1
  // under that id, as today. Each run is one producer: at most one of its
  // Stops awaits acceptance, the next wait in its FIFO (RunUrgentStops);
  // Stops of no open run share one producer (kOwnerRoutes). L1's frames for
  // a Stop whose acceptance was not seen yet are held (HoldForUrgent).

  /// L1's admitted frame `frame` names a Stop whose urgent acceptance was not
  /// seen yet: `source` keeps it (its read buffer, no copy) and leaves the
  /// epoll set, so L1's later frames keep their order behind it; the loop
  /// calls `source.OnHeldReleased` at the acceptance or at the urgent link's
  /// end. False: hand it on now (Arrive).
  [[nodiscard]] bool HoldForUrgent(const LinkFrame &frame, LoopSource &source);
  /// The host accepted the urgent request `request_seq`: its producer's next
  /// Stop is sent, a held L1 frame of it goes on. False: no Stop awaits that
  /// acceptance (the urgent port closes the link: a peer defect).
  [[nodiscard]] bool UrgentAccepted(std::uint64_t request_seq);
  /// The host refused it with `error`: the refusal is its L1 route's result
  /// (the route ends, as a refused L1 request's), then the producer's next
  /// Stop is sent. False as UrgentAccepted.
  [[nodiscard]] bool UrgentRefused(std::uint64_t request_seq, const link::LinkError &error);
  /// The urgent link closed (OD-541 (5): a component fault, never reopened;
  /// the engine's link fault is latched as for L1, LoopClient::OnLinkClosed).
  /// A Stop whose L1 frame is held keeps it as its outcome; every other Stop
  /// without its acceptance, sent or still queued, is `unknown` (OD-214),
  /// never re-sent: its owner sink or its waiting leaf is told (a lost link
  /// of that request only: L1 stays).
  void UrgentLinkClosed(engine_link::LinkClosed closed);

  /// The runs whose Program-clock deadline passed, then every run woken
  /// since: each stepped until quiescent. False when no run was stepped.
  bool Turn();
  /// Read only: a run is ready to be stepped.
  [[nodiscard]] bool RunReady() const { return ready_count_ != 0U; }
  /// The monotonic time of the earliest deadline (the scheduled runs', the
  /// client's); nullopt when there is none.
  [[nodiscard]] std::optional<Nanoseconds> NextDeadline() const;
  /// The production loop: turns, reads one message per ready source per
  /// round, waits on the epoll set until the earliest deadline, until
  /// `stop`. An exception out of a turn is the engine's internal error
  /// (OD-411 R19): `on_internal_error` is called once with the typed error
  /// (`program_engine_internal_error`; a ManyForge error escaping the turn
  /// is its whole cause, any other exception its outside text) and the loop
  /// turns no more (its state is not trusted), waiting on its wake
  /// descriptor only until `stop`. Nothing terminates by design.
  void RunUntil(const std::atomic<bool> &stop, LoopProgress &progress,
                const std::function<void(core::ErrorDTO)> &on_internal_error);
  [[nodiscard]] int epoll_fd() const noexcept { return epoll_; }
  /// The engine's one log (a client's cold-path warning, e.g. a lost link).
  [[nodiscard]] LogSink &log() const noexcept { return log_; }

  [[nodiscard]] LateCounts LateCountsOf(RunId run) const;

 private:
  struct RunRecord {
    RunId id{};
    std::unique_ptr<Run> run;
    LateSeries late;
    bool in_line{false};
    std::optional<Nanoseconds> wake_started;
    /// The routes reserved for it at open (its image).
    std::size_t route_room{0U};
    /// Its own owner routes, its Stops' and its work's (OD-495 (8) rule 2,
    /// OD-497 (29a)): reserved at open (RunStopRoutes + RunWorkRoutes), and
    /// held.
    std::size_t run_room{0U};
    std::size_t run_routes{0U};
  };
  /// An engine Stop's urgent state (OD-541), on its L1 route.
  enum class UrgentState : std::uint8_t {
    kNone,
    /// In its producer's FIFO, not sent yet.
    kQueued,
    /// Sent; its acceptance not seen yet (L1's frames for it are held).
    kAwaiting,
    /// Accepted: L1's frames for it go on.
    kAccepted,
    /// Its outcome was settled `unknown` at the urgent link's end: L1's late
    /// frames for it are dropped.
    kLost,
  };
  struct RequestRoute {
    RunId run{};
    /// Set for an owner request: its answers go here, not to a run (null
    /// once the sink was forgotten).
    OwnerAnswerSink *sink{nullptr};
    bool owner{false};
    /// An owner route on its run's own routes, not a shared owner route.
    bool run_route{false};
    bool facts_follow_result{false};
    bool accepted{false};
    /// Its result arrived (kept for the facts that follow it).
    bool resulted{false};
    UrgentState urgent{UrgentState::kNone};
  };
  /// One urgent producer (OD-541 (2)): a run's Stops, or the Stops of no
  /// open run. Sized at run open (at the loop's start for the latter, C2);
  /// a closed run's producer stays until its last Stop was sent and accepted.
  struct UrgentProducer {
    UrgentProducer(RunId producer_run, std::size_t capacity);
    struct Queued {
      std::uint64_t l1_request_id{};
      RunId run{};
      std::size_t size{0U};
    };
    [[nodiscard]] bool idle() const noexcept { return !awaiting.has_value() && count == 0U; }
    /// The queued Stop's command (its slot of kMaxUrgentCommandBytes).
    [[nodiscard]] std::span<const std::uint8_t> Command(std::size_t at) const noexcept;
    void Push(std::uint64_t l1_request_id, RunId stop_run, std::span<const std::uint8_t> command) noexcept;
    void Pop() noexcept;

    RunId run{};
    bool run_closed{false};
    /// The Stop awaiting its acceptance: its L1 request id, its request_seq.
    std::optional<std::uint64_t> awaiting;
    std::uint64_t awaiting_seq{0U};
    /// The FIFO: a ring of `queued.size()` entries, each with its slot.
    std::vector<Queued> queued;
    std::size_t head{0U};
    std::size_t count{0U};
    std::vector<std::uint8_t> bytes;
  };
  /// The L1 frame a source holds for a Stop awaiting acceptance.
  struct Held {
    RequestRef request;
    LoopSource *source{nullptr};
  };
  struct RequestRefHash {
    [[nodiscard]] std::uint64_t operator()(const RequestRef &ref) const noexcept {
      return MixHash((ref.request_id << 2U) ^ static_cast<std::uint64_t>(ref.link));
    }
  };
  /// A kept engine-wide subject (N4).
  struct Subject {
    SubjectDeclaration declared;
    FactKey key;
    /// The current value: absent before the first fact and after a row that
    /// said the subject is gone.
    KeptFact latest;
    /// The waits watching it, in (run, leaf) order, and the observers, in
    /// run order (intrusive, FactWatch).
    FactWatch *waits{nullptr};
    FactWatch *observers{nullptr};
  };

  // RunServices.
  std::variant<RequestRef, NodeFailure> Send(RunId run, const NodeAttempt &attempt,
                                             const OutgoingRequest &request) override;
  void ReleaseRequest(RunId run, RequestRef request) override;
  const KeptFact *LatestGlobalFact(const FactKey &key) const override;
  void LinkFact(FactWatch &watch, const FactKey &key, bool observer) override;
  void UnlinkFact(FactWatch &watch) noexcept override;
  void WakeRun(RunId run) override;

  [[nodiscard]] RunRecord *Find(RunId run) noexcept;
  [[nodiscard]] const RunRecord *Find(RunId run) const noexcept;
  /// OD-510 (2): the run `route` routes `frame` to admits it (Run::Admit).
  [[nodiscard]] std::optional<LinkBreach> AdmitToRun(const RequestRoute *route, const LinkFrame &frame);
  void Route(const LinkFrame &frame);
  void RouteGlobalFact(const LinkFrame &frame);
  void AddRoute(RequestRef ref, RequestRoute route);
  /// A run's route `ref` was erased (its result, its release, its run's
  /// close): the last one of a closed run on an L2 or L3 link sends the
  /// run's closing capacity notice (OD-470 (bo)).
  void RouteErased(RequestRef ref, const RequestRoute &route);
  /// An owner route `route` was erased: its owner or run Stop count drops.
  void OwnerRouteErased(const RequestRoute &route);
  /// The node routes `run` holds on `link` (cold: a run's close).
  [[nodiscard]] std::size_t RunRoutesOn(RunId run, LinkId link) const;
  void Wake(RunRecord &record, Nanoseconds at);
  void PushReady(RunId run);
  [[nodiscard]] RunId PopReady();
  void WakeDueRuns();
  /// Steps every woken run until quiescent, in wake order.
  bool StepReady();
  /// After every handled arrival.
  void Settled();
  void Serve(LoopSource *source, std::uint32_t events);
  void ReserveRoutes();
  void Log(std::optional<std::string> line);
  /// An engine Stop (IsUrgentStop) with its route `route`: its L1 request id
  /// taken and its route added, then sent at once on the urgent link, or
  /// queued behind its producer's Stop awaiting acceptance (no allocation
  /// after run open, C2; never waiting). A send refused (the urgent link
  /// closed or not reading) adds no route.
  [[nodiscard]] std::variant<RequestRef, TypedError> SendUrgent(std::optional<RunId> run,
                                                               const OutgoingRequest &request,
                                                               RequestRoute route);
  /// The producer of `run`'s Stops (a closed run's while it is busy), else
  /// the one of no open run.
  [[nodiscard]] UrgentProducer &ProducerOf(std::optional<RunId> run) noexcept;
  /// The producer whose Stop awaits the acceptance `request_seq`; null when none.
  [[nodiscard]] UrgentProducer *AwaitingSeq(std::uint64_t request_seq) noexcept;
  /// Sends the producer's queued Stops while none awaits acceptance (FIFO);
  /// a refused send keeps the rest for the urgent link's end.
  void SendQueuedUrgent(UrgentProducer &producer);
  /// A Stop's route ended (its result, or its run's link lost): its
  /// producer's slot is free.
  void UrgentRouteEnded(std::uint64_t l1_request_id);
  /// Erases the producers of closed runs that are idle.
  void DropIdleProducers() noexcept;
  /// The held L1 frame of `request`, if any, goes on.
  void ReleaseHeld(const RequestRef &request);
  /// The urgent Stop `ref` (route `route`) is `unknown` (the urgent link
  /// lost): its owner sink (into lost_owners_) or its waiting leaf is told.
  void SettleUnknown(const RequestRef &ref, RequestRoute &route, const LinkLost &lost);

  const MonotonicClock &clock_;
  LogSink &log_;
  EngineConfig config_;
  int epoll_{-1};
  int wake_fd_{-1};
  std::size_t sources_{0U};
  std::array<RequestSender *, kLinkCount> senders_{};
  /// OD-541: the urgent link's sending side, its producers (one per open
  /// run, and closed runs' while busy; reserved at run open) and the one of
  /// no open run, and the L1 frame held for a Stop awaiting acceptance.
  UrgentSender *urgent_{nullptr};
  std::vector<std::unique_ptr<UrgentProducer>> producers_;
  UrgentProducer outside_;
  std::optional<Held> held_;
  /// The last request id sent per link (contract §1: a fact may name only a
  /// request sent).
  std::array<std::uint64_t, kLinkCount> last_sent_{};
  LoopClient *client_{nullptr};
  /// The open runs, in id order (a record stays where it is while open).
  std::vector<std::unique_ptr<RunRecord>> runs_;
  /// The ready line: a ring of run ids in the order they were woken, each
  /// at most once (room for every open run).
  std::vector<RunId> ready_ring_;
  std::size_t ready_head_{0U};
  std::size_t ready_count_{0U};
  DenseMap<RequestRef, RequestRoute, RequestRefHash> routes_;
  /// Declared subjects and their index (C6).
  std::vector<Subject> subjects_;
  DenseMap<FactKey, std::uint32_t, FactKeyHash> subject_index_;
  /// The run being stepped: a wake of it is its own (it steps until
  /// quiescent); CloseRun from its own step waits for its end.
  std::optional<RunId> advancing_;
  /// An arrival is being routed: a CloseRun waits for its end.
  bool routing_{false};
  std::vector<RunId> deferred_closes_;
  /// Owner routes held (at most kOwnerRoutes).
  std::uint32_t owner_routes_{0U};
  /// OD-470 (bo): closed runs whose routes remain on an L2 or L3 link; the
  /// last one's erasure sends the closing notice. At most one per (closed
  /// run with routes, link), reserved with the runs.
  struct Closing {
    RunId run{};
    LinkId link{LinkId::kManager};
    std::size_t remaining{0U};
    std::uint32_t routes{0U};
  };
  std::vector<Closing> closing_;
  // Scratch, kept across turns (sized with the runs and routes).
  std::vector<std::pair<Nanoseconds, RunId>> due_;
  std::vector<std::pair<RequestRef, OwnerAnswerSink *>> lost_owners_;
  std::vector<RunId> recipients_;
};

}  // namespace manyforge::program_engine
