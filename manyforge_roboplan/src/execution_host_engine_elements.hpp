#pragma once

// The execution host's element tables as code (engine-receiver contract §3
// and §5; industrial execution model E4, E5; slice S1.7 (b)).
//
// `EngineElements` supplies the router's `Handlers` (S1.5). Each request the
// contract lists for the host has a row in `HostRequestCatalog()`: its
// element, its E4 class (completes by itself, or opens something), how the
// host serves it (today's host command, an element of its own, or a typed
// refusal naming the slice that builds it) and the lane today's command uses.
// A row served by today's command is that command's canonical text (its
// members plus `api_version` and `command`) run through the same decode and
// the same Kernel or surface call as on its socket, so its outcome and typed
// codes are today's (contract §5, rows marked "today").
//
// A request that opens something is kept here until it ends (`opened_`): a
// motion until its operation is terminal, a Stop until it is complete, a
// planning job until it ended, a watch until it is released or cancelled, a
// line request (the pneumatic gripper, the simulator) until its worker
// answers. `Pump` ends what ended, and cancels a pneumatic command whose
// node a Stop holds (the Kernel's scope; the same cancel as the engine's); it
// runs on its own thread (`mf_engine_ends`), woken by the Kernel's change
// signal (no period, E6), and reads memory only through the host port.
//
// An `acknowledge_completed` (robot, gripper, the pneumatic element's
// logical operation) the Kernel refuses `operation_effect_in_flight` (the
// operation's dispatch has not returned) is held here (`held_`) and sent
// again, the same request, on the Kernel's change signal (raised when a
// dispatch returns) until its answer is final; the engine gets that one
// answer and never the in-flight refusal. The ends thread sends it again
// after its pass (`ResendHeld`), at once (`Lane::kComposition`: try_lock).
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One mutex guards `opened_` and `held_` only: map work, never a host call, a reply,
//   a router call or a second lock (a `Reply` is taken out and answered
//   after the unlock).
// - At-once handlers run on the link thread: memory or stable-Kernel work,
//   the composition only by try_lock (the port refuses `apply_in_progress`
//   while an Apply holds it). Lines and the pool may wait for the
//   composition's shared lock (as the deferred lanes do).
// - Handlers never throw: every failure is a typed refusal.
// - No timer: a pneumatic dwell is the Program's declared time (D22, O17);
//   nothing else waits on time.

#include "execution_host_engine_facts.hpp"
#include "execution_host_engine_routing.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/request_key.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <tuple>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {

using engine_link::CanonicalValue;
using engine_link::LinkError;
using engine_routing::ElementKind;
using engine_routing::Reply;
using engine_routing::RoutedRequest;

/// E4 (contract §3): a request that completes by itself, or one that opens
/// something that keeps going until it is cancelled or released.
enum class E4 : std::uint8_t { kCompletes, kOpens };

/// How the host serves a catalog row.
enum class Serving : std::uint8_t {
  /// Today's host command (`host_command`), its decode and its call.
  kToday,
  /// An element request of its own (cancel, run scope, watches, the
  /// pneumatic gripper, the simulator).
  kElement,
  /// Not built in this slice: a typed refusal `engine_request_not_available`
  /// naming the slice (`host_command` holds it).
  kNotYet,
};

/// Where today's command runs (its socket lane today).
enum class Lane : std::uint8_t {
  /// The stable Kernel without the composition (the control and component
  /// lanes' way): at once.
  kStableKernel,
  /// Needs the composition. At once: try_lock, busy -> `apply_in_progress`.
  kComposition,
  /// A pool or line request that may wait for the composition's shared lock
  /// (the deferred lanes' way): planning, a motion's admission.
  kPlanning,
};

struct CatalogRow {
  ElementKind kind{};
  std::string_view command;
  E4 e4{E4::kCompletes};
  Serving serving{Serving::kToday};
  /// kToday: today's host command; kNotYet: the slice that builds it.
  std::string_view host_command;
  Lane lane{Lane::kStableKernel};
};

/// The host's rows of contract §3.1 and §3.2, one per (element, command) the
/// router serves.
[[nodiscard]] std::span<const CatalogRow> HostRequestCatalog() noexcept;
[[nodiscard]] const CatalogRow *FindCatalogRow(ElementKind kind, std::string_view command) noexcept;

/// A request's answer: its value (`ok:true`) or its typed refusal.
using Answer = std::variant<CanonicalValue::Object, LinkError>;

/// Today's reply as an answer: the value without `api_version`, `command`
/// and `ok`; `ok:false` gives its `error` as the typed refusal.
[[nodiscard]] Answer AnswerOf(const CanonicalValue &response);

/// Today's canonical command text: `members` plus `api_version`
/// (`manyforge.execution_command.v5`) and `command`. Members that repeat the
/// envelope are refused (nullopt).
[[nodiscard]] std::optional<std::string> TodayCommandText(std::string_view command,
                                                          const CanonicalValue::Object &members);

/// The host's typed refusal on L1.
[[nodiscard]] LinkError HostRefusal(std::string code, std::string message,
                                    CanonicalValue::Object details = {});

/// A motion's `outcome` (contract §3.1) from its terminal operation state and
/// preemption kind (empty for none): `succeeded` (completed), `preempted`,
/// `superseded` (superseded unsent), `interrupted` (stopped, interrupted or
/// cancelled before dispatch), `failed` (failed, intervention required).
/// `refused_by_priority` stays the admission's typed refusal (OD-411 R8).
[[nodiscard]] std::string_view MotionOutcome(std::string_view state,
                                             std::string_view preemption_kind) noexcept;

// ---------------------------------------------------------------------------
// The pneumatic gripper (D22, O3, O17; contract §3.2 `gripper_command`)

struct PneumaticValve {
  /// `signal_reference` {component_id, signal_name}.
  CanonicalValue signal;
  std::string device;
  bool value{};
};

struct PneumaticInput {
  CanonicalValue signal;
  bool expected{};
};

/// The captured route of one command: valves in their write order, the
/// required inputs, and a Close's grasp evidence when the target's policy is
/// `required` (production_ports.py:5411-5466 and 1897-1928 today).
struct PneumaticPlan {
  std::vector<PneumaticValve> valves;
  std::vector<PneumaticInput> inputs;
  std::optional<PneumaticInput> grasp_evidence;
};

// ---------------------------------------------------------------------------
/// The Stop context of an invalidated Program motion, from its submitted key.
[[nodiscard]] CanonicalValue::Object MotionCancelStopMembers(const core::RequestKey &submit_key);

// The host port the tables call. Implemented by the surface; tests use a
// fake. Never throws; every failure is a typed refusal.

class EngineHost {
 public:
  virtual ~EngineHost() = default;
  /// Today's command `command` with `members`, on `lane` (see Lane).
  virtual Answer Run(std::string_view command, const CanonicalValue::Object &members, Lane lane,
                     std::stop_token stop) noexcept = 0;
  /// A motion's `result` value once its operation is terminal; nullopt while
  /// it runs. Memory only.
  virtual std::optional<CanonicalValue::Object> MotionEnd(std::uint64_t operation_id) noexcept = 0;
  /// `cancel` of a motion: the Stop of its operation at its current
  /// revision (production_ports.py:3538-3555), with the submitted key's
  /// Stop context, the attribution and reason. Never queued.
  virtual Answer CancelMotion(std::uint64_t operation_id,
                              const CanonicalValue::Object &cancel_members) noexcept = 0;
  /// O16: a servo gripper `submit`'s grasp check, decided from the target
  /// descriptor as today's runner does (a Close with a `required` policy);
  /// nullopt when none applies. A pool worker (may wait for the
  /// composition's shared lock).
  virtual std::optional<CanonicalValue::Object> ServoGraspCheck(
      const CanonicalValue::Object &submit_members) noexcept = 0;
  /// The check's evidence after the Close succeeded: value {confirmed}. A
  /// pool worker.
  virtual Answer ReadServoGrasp(const CanonicalValue::Object &check) noexcept = 0;
  /// D27: the stop pose of a Move until signal or Probe search from the
  /// `stop_state` `MotionEnd` gave: the joint positions and the TCP pose by
  /// forward kinematics in the motion's base frame. A pool worker.
  virtual Answer StopPose(const CanonicalValue &stop_state,
                          std::string_view component_id) noexcept = 0;
  /// A Stop's `result` value once it is complete; nullopt before. Memory only.
  virtual std::optional<CanonicalValue::Object> StopEnd(std::uint64_t event_id) noexcept = 0;
  /// A targeted control's end (production_ports.py 4446-4473): nullopt while
  /// the Kernel holds the control pending, then its outcome: `succeeded`
  /// once the operation is retired, `failed` with `operation_reset_failed`
  /// when it settled still resident, or `operation_control_superseded` when
  /// another control replaced it.
  virtual std::optional<CanonicalValue::Object> ControlEnd(std::uint64_t operation_id,
                                                           const core::RequestKey &request_key,
                                                           std::uint64_t revision_after_acceptance) noexcept = 0;
  /// A planning job (`plan_pick`, `plan_place`), planned on the calling pool
  /// worker: `accepted` is called with the job once it is admitted, and the
  /// return is the job's result.
  virtual Answer PlanJob(std::string_view command, const CanonicalValue::Object &members,
                         const std::function<void(CanonicalValue::Object)> &accepted,
                         std::stop_token stop) noexcept = 0;
  /// `open_run`: the capture registered (`register_program_run_capture`), the
  /// composition by try_lock, and `capacities` sized from its table.
  virtual Answer OpenRun(std::uint64_t program_run_id, const CanonicalValue::Object &members,
                         engine_routing::RunCapacities &capacities) noexcept = 0;
  /// OD-429: `open_run`'s answer is on the link; the run's F3 may follow it.
  virtual void RunAnswered(std::uint64_t /*program_run_id*/) noexcept {}
  /// `close_run`'s composition gate: try_lock; busy -> `apply_in_progress`.
  virtual std::optional<LinkError> CloseRunGate() noexcept = 0;
  /// Reset the exact run's resident terminal operations on its line and wait
  /// for the Kernel to retire them. No host lock is held across the wait.
  virtual std::optional<LinkError> RetireRunOperations(std::uint64_t program_run_id,
                                                       std::stop_token stop) noexcept = 0;
  /// `watch_value` on `interrupt_state.<rule>`: value {watch_id}.
  virtual Answer RegisterRuleWatch(std::uint64_t program_run_id, std::string_view rule_id,
                                   std::string_view expected_state, bool not_equal,
                                   bool edge) noexcept = 0;
  virtual void ReleaseRuleWatch(std::uint64_t watch_id) noexcept = 0;
  virtual void ReleaseRunRuleWatches(std::uint64_t program_run_id) noexcept = 0;
  /// The F1 readers (S1.6): memory only.
  virtual engine_facts::WatchRead RuleWatchReader(std::uint64_t watch_id) = 0;
  virtual engine_facts::WatchRead IoWatchReader(const CanonicalValue &registration) = 0;
  /// O20: the probe of a run's value-publication source, for the frame
  /// (`members`) it refused `bb_source_not_ready`. Memory only.
  virtual engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t program_run_id,
                                                    const CanonicalValue::Object &members) = 0;
  /// The pneumatic route of `gripper_command`'s target in the run's capture.
  virtual std::variant<PneumaticPlan, LinkError> ResolvePneumatic(
      std::uint64_t program_run_id, const CanonicalValue::Object &members) noexcept = 0;
  /// The admission of the plan's valve writes before `accepted`, as
  /// `set_io_output` admits a Program write (`admit_output_write`): the cell
  /// latch (`cell_latched`) and an `everything` rule's hold (`rule_holds`).
  /// Effect-free, memory only.
  virtual std::optional<LinkError> AdmitValves(const PneumaticPlan &plan) noexcept = 0;
  /// The Kernel no longer runs `node` of the run: a Stop, Stop all, Halt or
  /// rule hold covering it holds it (its scope read, §5.2 row 3). Memory only.
  virtual bool NodeHeld(std::uint64_t program_run_id,
                        const engine_link::NodeAddress &node) noexcept = 0;
  /// One valve write, run on the valve's device line: value {outcome, error}.
  virtual Answer WriteValve(std::uint64_t program_run_id, const engine_link::NodeAddress &node,
                            const PneumaticValve &valve) noexcept = 0;
  /// Waits until `input` reads its expected value (a level watch at the
  /// source), or `cancel`: value {met}.
  virtual Answer AwaitInput(std::uint64_t program_run_id, const engine_link::NodeAddress &node,
                            const PneumaticInput &input, std::stop_token cancel) noexcept = 0;
  /// The grasp evidence read: value {value}.
  virtual Answer ReadInput(std::uint64_t program_run_id, const engine_link::NodeAddress &node,
                           const PneumaticInput &input) noexcept = 0;
  /// The logical position: today's logical gripper command (a Kernel
  /// operation), submitted and waited for; value {operation_id, outcome,
  /// operation (its end's state, revision and participants), terminal_error?}.
  virtual Answer RecordLogicalPosition(const CanonicalValue::Object &logical_operation,
                                       std::stop_token cancel) noexcept = 0;
  /// The Program's dwell (D22): false when `cancel` ended it first.
  virtual bool Dwell(std::chrono::nanoseconds dwell, std::stop_token cancel) noexcept = 0;
  /// One simulator request (`simulation_*`) through the host's simulator
  /// interface; value: today's reply.
  virtual Answer Simulate(std::string_view command, const CanonicalValue::Object &members,
                          std::stop_token cancel) noexcept = 0;
};

/// Read the captured signal once, as the runner's io.check_input does.
[[nodiscard]] Answer ReadPneumaticInput(EngineHost &host, const std::string &program_binding_id,
                                       const CanonicalValue &signal);

/// The facts publisher's bindings (S1.6), memory hand-offs.
struct FactHooks {
  std::function<void(std::uint64_t request_id, std::uint64_t operation_id)> bind_operation;
  std::function<void(std::uint64_t request_id, engine_facts::WatchRead read)> bind_watch;
  std::function<void(std::uint64_t request_id, std::string job_id)> bind_planning_job;
  std::function<void(std::uint64_t program_run_id, engine_facts::ReadyProbe probe)>
      note_value_source_pending;
  std::function<void(std::uint64_t program_run_id)> close_run;
};

class EngineElements final {
 public:
  EngineElements(EngineHost &host, FactHooks facts, core::ExecutionEventChangeSignal &signal);
  /// Stop().
  ~EngineElements();
  EngineElements(const EngineElements &) = delete;
  EngineElements &operator=(const EngineElements &) = delete;

  /// The router whose lines, pool and capacities the tables use (cancel,
  /// `open_run`, `close_run`, the valves' device writes). Set once, before
  /// the first request.
  void Attach(engine_routing::EngineRequestRouter &router) noexcept;
  /// The router's handlers; they call into this object.
  [[nodiscard]] engine_routing::EngineRequestRouter::Handlers Handlers();

  /// Starts and ends the `mf_engine_ends` thread.
  void Start();
  void Stop() noexcept;
  /// One pass on the calling thread (tests): ends every opened motion, Stop
  /// and planning job that ended, and cancels every pneumatic command whose
  /// node a Stop holds. True when one ended.
  bool Pump();
  /// Sends every held acknowledgement again on the calling thread (the ends
  /// thread after each change; tests).
  void ResendHeld();

  /// The handlers (public for tests driving them without a router).
  void AtOnce(RoutedRequest request, Reply reply);
  void OnLine(RoutedRequest request, Reply reply, std::stop_token stop);
  void OnPool(RoutedRequest request, Reply reply, std::stop_token stop);

 private:
  enum class OpenedKind : std::uint8_t { kOperation, kStop, kControl, kIoWatch, kRuleWatch, kJob, kLine };
  struct Opened {
    OpenedKind kind{OpenedKind::kOperation};
    std::optional<std::uint64_t> program_run_id;
    /// Operation id, Stop event id, or rule watch id.
    std::uint64_t id{};
    /// The original submit key for the motion's addressed Stop; a targeted
    /// control's own key.
    std::optional<core::RequestKey> submit_key;
    /// A cancel met this motion still in admission: its Stop was sent once.
    bool admission_cancelled{false};
    /// A targeted control's `operation_revision_after_acceptance`.
    std::uint64_t control_revision{};
    /// A planning job's id.
    std::string job_id;
    /// An I/O watch's registration.
    CanonicalValue registration;
    /// The kept reply; empty for a line request (its worker answers).
    std::optional<Reply> reply;
    /// A line request's cancel.
    std::stop_source cancel;
    /// A pneumatic command's node: a Stop that holds it ends the command as
    /// its cancel does (`Pump`, contract §5.2 row 3).
    std::optional<engine_link::NodeAddress> node;
    /// O16: a servo gripper's grasp check, read after a successful Close on
    /// the gripper's pool line, and that element.
    std::optional<CanonicalValue::Object> grasp_check;
    std::string component_id;
    std::string command_target_id;
  };
  /// The steps of an ended motion that read beyond memory, on its robot's or
  /// gripper's pool line (never on the ends thread), then its one result:
  /// D27's stop pose, O16's grasp evidence of a succeeded Close.
  /// A targeted robot control (`reset`): accepted at the Kernel's
  /// acceptance, its one result at the control's end (OD-214).
  void ControlRequest(const CatalogRow &row, RoutedRequest request, Reply reply);
  void FinishOnPool(Opened opened, CanonicalValue::Object end);

  void Serve(const CatalogRow &row, RoutedRequest request, Reply reply, std::stop_token stop);
  void ServeToday(const CatalogRow &row, RoutedRequest request, Reply reply, std::stop_token stop);
  void Submit(const CatalogRow &row, RoutedRequest request, Reply reply, std::stop_token stop);
  void StopRequest(const CatalogRow &row, RoutedRequest request, Reply reply);
  void PlanJob(RoutedRequest request, Reply reply, std::stop_token stop);
  void Cancel(RoutedRequest request, Reply reply);
  void OpenRun(RoutedRequest request, Reply reply);
  void CloseRun(RoutedRequest request, Reply reply, std::stop_token stop);
  void RegisterIoWatch(RoutedRequest request, Reply reply);
  void ReleaseIoWatch(RoutedRequest request, Reply reply);
  void WatchValue(RoutedRequest request, Reply reply);
  void PublishValues(const CatalogRow &row, RoutedRequest request, Reply reply);
  void GripperCommand(RoutedRequest request, Reply reply, std::stop_token line_stop);
  /// The pneumatic command's logical operation, ended: its
  /// `acknowledge_completed` at its exact revision through `Acknowledge`
  /// (never the command again), waited for on the line. nullopt once
  /// acknowledged; else the Kernel's refusal.
  [[nodiscard]] std::optional<LinkError> AcknowledgeLogical(std::uint64_t request_id,
                                                            std::uint64_t program_run_id,
                                                            const CanonicalValue::Object &logical,
                                                            const CanonicalValue::Object &recorded,
                                                            std::stop_token line_stop);

  /// An `acknowledge_completed` the Kernel refused `operation_effect_in_flight`.
  struct HeldAcknowledgement {
    std::optional<std::uint64_t> program_run_id;
    CanonicalValue::Object members;
    /// Called once with the final answer.
    std::function<void(Answer)> done;
    /// The Kernel's last in-flight refusal (the answer at `close_run`).
    LinkError refusal;
  };
  /// Sends `acknowledge_completed` with `members` on `lane`; `done` gets
  /// its final answer, at once or once a held one is final. `key` is the
  /// engine request it answers (unique on the link).
  void Acknowledge(std::uint64_t key, std::optional<std::uint64_t> program_run_id,
                   CanonicalValue::Object members, Lane lane, std::stop_token stop,
                   std::function<void(Answer)> done);
  /// Sends `held` until its answer is final (`done`) or it is held again.
  void SendHeld(std::uint64_t key, HeldAcknowledgement held, Lane lane, std::stop_token stop);
  [[nodiscard]] std::optional<HeldAcknowledgement> TakeHeld(std::uint64_t key);
  void Simulate(RoutedRequest request, Reply reply, std::stop_token line_stop);

  /// Keeps `opened` under `request_id` (memory only under the lock).
  void Keep(std::uint64_t request_id, Opened opened);
  /// Stops the motion `request_id` once it is admitted, if a cancel met it
  /// still in admission (E4, contract §5.1 row 14). False: no such motion kept.
  bool CancelAdmitted(std::uint64_t request_id, const CanonicalValue *attribution);
  /// Takes `request_id` out, if kept.
  [[nodiscard]] std::optional<Opened> Take(std::uint64_t request_id);
  /// The request id of the I/O watch kept with `registration`.
  [[nodiscard]] std::optional<std::uint64_t> FindIoWatch(const CanonicalValue &registration);
  /// The watch's own result at its release or cancel (R7: a met watch's
  /// match is its result).
  void EndWatch(Opened opened, std::string_view released_by);
  /// O4 (contract §3.1 `io.*`, interrupt motions on the Mock lane): the
  /// input script riding with a node request is started as today's
  /// `start_mock_io_node_simulation` before the request, and ended
  /// (`end_mock_io_node_simulation`, the start's occurrence) once the request
  /// has its result. A refused start is the request's refusal
  /// `mock_simulation_refused` with the start's reason.
  [[nodiscard]] std::optional<LinkError> StartMock(std::uint64_t request_id,
                                                   std::optional<std::uint64_t> program_run_id,
                                                   const CanonicalValue &script);
  void EndMock(std::uint64_t request_id);
  void EndRunMocks(std::uint64_t program_run_id);
  void Run(std::stop_token stop);

  EngineHost &host_;
  FactHooks facts_;
  core::ExecutionEventChangeSignal &signal_;
  engine_routing::EngineRequestRouter *router_{};

  std::mutex mutex_;  // guards opened_, held_ and mock_ends_ only
  std::map<std::uint64_t, Opened> opened_;
  /// Held acknowledgements by their key, until final, `close_run` or Stop().
  std::map<std::uint64_t, HeldAcknowledgement> held_;
  /// The END of each started input script, by its node request, with its run.
  std::map<std::uint64_t, std::pair<std::optional<std::uint64_t>, CanonicalValue::Object>> mock_ends_;
  /// A script kept across a watch registered again after a Halt (the
  /// release names `keep_mock_simulation`), by (run, node, attempt), until
  /// that attempt's next registration adopts it.
  std::map<std::tuple<std::uint64_t, std::string, std::uint64_t>,
           std::pair<std::optional<std::uint64_t>, CanonicalValue::Object>>
      mock_kept_;

  std::jthread thread_;
};

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
