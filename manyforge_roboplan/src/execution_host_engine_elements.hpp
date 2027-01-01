#pragma once

// The execution host's element tables as code (engine-receiver contract §3
// and §5; industrial execution model E4, E5; slice S1.7 (b)).
//
// `EngineElements` supplies the router's `Handlers` (S1.5). Each request the
// host serves has a row in the generated L1 catalog
// (link::catalog::kL1Rows, from l1.fbs; the router hands it with the
// request): its element, its E4 class (completes by itself, or opens
// something), how the host serves it (today's host command, or an element
// of its own) and the lane today's command uses. Rows are told apart by
// their typed body (`L1Request`), never by a command name.
// A row served by today's command hands its typed body table to the host's
// typed decoder and handler (`EngineHost::Run`), the same decode and the
// same Kernel or surface call as on its socket, so its outcome and typed
// codes are today's (contract §5, rows marked "today"). The handler writes
// its value into the answering thread's builder (ReplyOutcome) and the
// element embeds that table as the row's `L1Accepted` / `L1Result` arm.
//
// Answers (OD-470 (ax), C2): each answering thread encodes with its own
// encoder (one per thread, reused); an answer leaves as one encoded frame
// (`Reply::Accepted` / `Reply::Result`). A refusal from a Kernel ErrorDTO is
// the result frame's typed `LinkError` (typed_values::WriteLinkError).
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
// OD-450: no request acknowledges a completion; the Kernel retires every
// completed operation itself (the pneumatic logical record included).
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - One mutex guards the open and retired routes, `late_failures_`, `mock_ends_`,
//   `mock_kept_` and `route_slots_` only: map work, never a host call, a reply, a router call
//   or a second lock (a `Reply` is taken out and answered after the unlock).
// - At-once handlers run on the link thread: memory or stable-Kernel work,
//   the composition only by try_lock (the port refuses `apply_in_progress`
//   while an Apply holds it). Lines and the pool may wait for the
//   composition's shared lock (as the deferred lanes do).
// - Handlers never throw: every failure is a typed refusal.
// - No timer: a pneumatic dwell is the Program's declared time (D22, O17);
//   nothing else waits on time.

#include "execution_host_engine_facts.hpp"
#include "execution_host_engine_routing.hpp"
#include "execution_host_reply.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_core/ports/iio_signal_service.hpp>
#include <manyforge_core/types/io_confirm.hpp>
#include <manyforge_core/stop_state.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/geometry.hpp>
#include <manyforge_core/types/io_rule_state.hpp>
#include <manyforge_core/types/operation_runtime.hpp>
#include <manyforge_core/types/program_binding.hpp>
#include <manyforge_core/types/program_execution_control.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>

#include <flatbuffers/flatbuffers.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <variant>
#include <vector>

namespace manyforge::core {
struct ProgramSelectionSnapshot;
class ExecutionDispatchToken;
enum class BlendDisposition;
struct PreparedJoinResult;
}

namespace manyforge::engine_link {
struct SelectionAnswer;
}

namespace manyforge::roboplan_backend {
class IDataExchange;
}

namespace manyforge::roboplan_backend::host_detail::engine_elements {

using engine_routing::ElementKind;
using engine_routing::Reply;
using engine_routing::RoutedRequest;

using ExchangeDevices = std::map<std::string, std::weak_ptr<IDataExchange>, std::less<>>;

/// OD-567 (15): readiness is a property of the devices this Program uses.
/// Check the live publication at Run admission, before registering the capture.
[[nodiscard]] std::optional<core::ErrorDTO> CheckExchangeReadiness(
    std::span<const core::ProgramDataExchangeBindingDTO> bindings, const ExchangeDevices &devices);

/// OD-652: the typed blend reason of an arm whose B was refused at its send
/// (or at the send's preparation): the class of the check that refused it,
/// from the token's refusal (core::ExecutionDispatchToken::refusal);
/// `send_refused` for a refusal no class names, one whose check does not
/// prove its class (several causes behind one reason), or none. The refusal
/// itself travels beside the class (F13 `error_reason`).
/// `not_prepared_in_time` only when B's preparation for the send ran out of
/// time.
[[nodiscard]] link::P2BlendReasonCode BlendSendRefusalReason(std::optional<core::ErrorReason> refusal) noexcept;

/// Where today's command runs (its socket lane today; the catalog's `lane`
/// column, generated from l1.fbs, OD-470 R2): the stable Kernel without the
/// composition (the control and component lanes' way: at once); the
/// composition (at once: try_lock, busy -> `apply_in_progress`); or a pool
/// or line request that may wait for the composition's shared lock (the
/// deferred lanes' way: planning, a motion's admission).
using Lane = link::catalog::Lane;
using engine_routing::CatalogRow;
using Builder = flatbuffers::FlatBufferBuilder;

/// The motion `outcome` (contract §3.1) from its terminal operation state and
/// preemption: `succeeded` (completed), `preempted`, `superseded` (superseded
/// unsent), `interrupted` (stopped, interrupted or cancelled before
/// dispatch), `failed` (failed, intervention required).
/// A deferred priority decision after admission carries refused_by_priority
/// on the failed participant. Immediate refusals stay admission errors.
[[nodiscard]] link::MotionOutcome MotionOutcomeOf(
    core::OperationStateKind state, std::optional<core::OperationPreemptionKind> preemption) noexcept;

/// The Stop context of an invalidated Program motion (production_ports.py
/// 3538-3555): the submitted key's operation-Stop part, this source label and
/// reason.
[[nodiscard]] std::string MotionCancelStopKey(const core::RequestKey &submit_key);
inline constexpr std::string_view kMotionCancelSourceLabel = "manyforge_behavior";
inline constexpr std::string_view kMotionCancelReason = "Program node was invalidated";
/// The Stop context of a motion stopped by an earlier step's late failure: a
/// part of its own, so a cancel of the same motion stays another request.
[[nodiscard]] std::string LateFailureStopKey(const core::RequestKey &submit_key);
inline constexpr std::string_view kLateFailureStopReason = "stopped_by_earlier_failure";

// ---------------------------------------------------------------------------
// What the port reads and returns (typed DTOs)

/// A node of a run (the request frame's `node`).
struct NodeKey {
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  friend auto operator<=>(const NodeKey &, const NodeKey &) = default;
};

/// A signal reference {component_id, signal_name}.
struct SignalKey {
  std::string component_id;
  std::string signal_name;
};

/// One output write's end: refused before it was made (failed, with the
/// refusal), or the device's outcome with its error, when it gave one.
struct ValveWriteResult {
  ValveWriteResult(link::ActionOutcome end, std::optional<core::ErrorDTO> cause = std::nullopt)
      : outcome(end), error(std::move(cause)) {}
  ValveWriteResult(core::ErrorDTO refusal) : outcome(link::ActionOutcome::failed), error(std::move(refusal)) {}
  link::ActionOutcome outcome;
  std::optional<core::ErrorDTO> error;
};

/// The pneumatic gripper (D22, O3, O17; contract §3.2 `gripper_command`).
struct PneumaticValve {
  SignalKey signal;
  std::string device;
  bool value{};
};

struct PneumaticInput {
  SignalKey signal;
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

/// The logical position's end (its operation's outcome and typed cause).
struct LogicalPositionEnd {
  link::MotionOutcome outcome{link::MotionOutcome::unknown};
  std::optional<core::ErrorDTO> terminal_error;
};

/// A simulator request's end (execution_host_simulation_requests.hpp).
struct SimulationEnd {
  link::SimulationOutcome outcome{link::SimulationOutcome::failed};
  std::optional<core::ErrorDTO> terminal_error;
};

/// A motion's terminal operation; `error` alone: its read failed, the
/// outcome is unknown (E4: shown, never re-sent).
struct MotionEndRead {
  std::optional<core::OperationStateDTO> state;
  /// `resident` (the operation table's name): false once the Kernel retired
  /// the operation.
  bool resident{};
  std::optional<core::ErrorDTO> error;
  bool prepared_used{};
  bool blend_committed{};
};

/// A complete Stop's status; `error` alone: its read failed (B2: the outcome
/// is unknown, its typed error carried).
struct StopEndRead {
  std::optional<core::StopEventStatusDTO> status;
  std::optional<core::ErrorDTO> error;
};

/// A targeted control's end (production_ports.py 4446-4473).
struct ControlEndRead {
  link::ControlOutcome outcome{link::ControlOutcome::unknown};
  std::optional<bool> resident;
  std::optional<core::ErrorDTO> error;
};

/// O16: a servo gripper's grasp check of one Close.
struct ServoGraspCheck {
  std::string program_binding_id;
  std::string component_id;
  std::string command_target_id;
};

/// `open_run`'s capture as registered.
struct OpenRunRead {
  std::uint64_t claim_generation{};
  /// The run's starting scope (F3's value, OD-429), read after the
  /// registration that created its node holds.
  engine_facts::RunScopeRead scope;
  /// The captured Program's nodes (the facts publisher's F3 edge bound).
  std::uint32_t nodes{};
  /// Bytes of named-selection membership per queued L1 Stop acceptance.
  std::size_t selection_mask_bytes{};
};

struct SelectionAnswerResources;

/// Snapshots the accepted Stop for the ordered writer. The sink copies the
/// borrowed mask before returning from the enqueue.
[[nodiscard]] engine_link::SelectionAnswer MakeSelectionAnswer(
    std::uint64_t request_id, const core::ProgramSelectionSnapshot &selection,
    const SelectionAnswerResources &resources);

/// OD-651: one arm confirm item as the host checks it when it sends B: its
/// I/O condition (the wire's source and condition), its node, and for a
/// reading the value B was prepared with (the commit result's evidence).
struct BlendConfirmItem {
  NodeKey node;
  std::optional<core::IoConditionValueDTO> reading;
};
struct BlendConfirmItems {
  std::vector<core::IoConfirmItemDTO> conditions;
  std::vector<BlendConfirmItem> items;
};
/// OD-651: the arm's `confirm[]` as I/O conditions, in its order, or the
/// typed refusal of an item no condition expresses (a non-level I/O
/// condition, an operand the key's comparison cannot take, a reading that
/// is no scalar). Allocates: at the arm only.
[[nodiscard]] std::variant<BlendConfirmItems, core::ErrorDTO> BlendConfirmItemsOf(const link::ArmMembers &members);

/// OD-651: an arm's confirm items bound on the I/O service (BindConfirm).
struct ConfirmBinding {
  std::shared_ptr<core::IIoSignalService> service;
  std::shared_ptr<core::IoConfirmBinding> binding;
};

/// The one read of an arm's confirm items at B's send (ConfirmAtSend,
/// called through B's motion effects before TryAdmit, outside its leaf), and
/// what the host reports of it after the token's decision (the missed node;
/// the evidence of a commit).
class BlendConfirmEffects final {
 public:
  BlendConfirmEffects(ConfirmBinding bound, std::vector<BlendConfirmItem> items);
  /// Bounded: the I/O layer's one lock, no allocation, logging or wait.
  [[nodiscard]] bool ConfirmAtSend() noexcept;
  /// After the token's decision: the node of the first item that missed;
  /// null when the read passed or never ran.
  [[nodiscard]] const NodeKey *MissedNode() const noexcept;
  [[nodiscard]] const std::vector<BlendConfirmItem> &items() const noexcept { return items_; }
  /// After a commit: item `index`'s evidence of the read that passed.
  [[nodiscard]] core::IoConfirmEvidenceDTO Evidence(std::size_t index) const noexcept;

 private:
  ConfirmBinding bound_;
  std::vector<BlendConfirmItem> items_;
  std::atomic<std::size_t> missed_{core::kIoConfirmPassed};
};

/// One effect of an arm's gap: the request the engine reserved for it, its
/// node and its row.
struct GapEffect {
  std::uint64_t request_id{};
  NodeKey node;
  link::L1Request row{link::L1Request::NONE};
};

/// An arm's gap effects in tree order, admitted at the arm as requests of
/// their elements; both null without effects.
struct Gap {
  std::shared_ptr<const std::vector<GapEffect>> effects;
  std::shared_ptr<engine_routing::Reservation> requests;
};

class MotionTriggers;

/// What the Kernel calls for a motion: its output triggers, and for one
/// blended into the confirm items read at its send. Nothing is sent to a
/// device from these calls.
class MotionEffects final : public core::IExecutionMotionEffects {
 public:
  /// Each may be null.
  MotionEffects(std::shared_ptr<BlendConfirmEffects> confirm, std::shared_ptr<MotionTriggers> triggers) noexcept
      : confirm_(std::move(confirm)), triggers_(std::move(triggers)) {}
  [[nodiscard]] bool ConfirmAtSend() noexcept override { return !confirm_ || confirm_->ConfirmAtSend(); }
  [[nodiscard]] bool HasTriggers() const noexcept override { return triggers_ != nullptr; }
  [[nodiscard]] core::ExecutionTriggerSchedule ResolveTriggers(core::ExecutionTriggerPath path) override;
  void OnTriggerDue(const core::ExecutionTriggerDue &due) noexcept override;
  void OnMotionEnded(double path_s) noexcept override;

 private:
  std::shared_ptr<BlendConfirmEffects> confirm_;
  std::shared_ptr<MotionTriggers> triggers_;
};

/// An effect or trigger that failed after its motion went on.
struct LateFailure {
  std::uint64_t program_run_id{};
  /// The motions blended into one another that it belonged to
  /// (`Opened::blend_chain`): only one of them is stopped for it.
  std::uint64_t blend_chain{};
  /// The effect's request; for a trigger its motion's request and `index`.
  std::uint64_t request_id{};
  std::optional<std::uint8_t> index;
  /// The node that owns the effect or trigger.
  NodeKey node;
  core::ErrorDTO error;
};

/// What the host adds to an ended motion's result.
struct MotionFinish {
  /// The motion's output triggers, listed (`MotionTriggers::List`); null without.
  std::shared_ptr<MotionTriggers> triggers;
  /// A's commit result: the gap effects sent (`sent`); null without any.
  std::shared_ptr<const std::vector<GapEffect>> sent;
  /// Late failures that met this motion, in their order, and whether the host
  /// stopped it for the first of them.
  std::vector<LateFailure> late;
  bool late_stopped{false};
  /// OD-651: A's commit result: what each confirm item read when B was sent
  /// (`confirmed`); null without confirm items.
  std::shared_ptr<const BlendConfirmEffects> confirmed{};
  /// D27: the stop pose was read (with its TCP pose, if any); unread or
  /// failed: no stop pose.
  bool pose_read{false};
  std::optional<core::Pose3DTO> tcp_pose{};
  /// O16: the grasp evidence of a succeeded Close.
  std::optional<bool> grasp_confirmed{};
  /// The pool refused the step: the outcome is unknown.
  bool unposted{false};
};

// ---------------------------------------------------------------------------
// The host port the tables call. Implemented by the surface; tests use a
// fake. Never throws; every failure is a typed refusal (an ErrorDTO).

struct PerceptionElement;
class PerceptionScene;
/// A host without a scene owner for perception: every call refused
/// `program_runtime_owner_unavailable` (execution_host_perception.cpp).
[[nodiscard]] PerceptionScene &NoPerceptionScene() noexcept;

using PerceptionAccess = std::variant<std::shared_ptr<PerceptionElement>, core::ErrorDTO>;

class EngineHost {
 public:
  virtual ~EngineHost() = default;
  /// Only devices captured when this run opened. No new composition lookup.
  virtual std::shared_ptr<IDataExchange> ExchangeDevice(std::uint64_t, std::string_view) { return {}; }
  /// Today's command `type` with its typed body table `body`, on `lane` (see
  /// Lane): the host's typed decode and handler. The value is written into
  /// `builder` (the caller's encoder's builder).
  virtual ReplyOutcome Run(link::Command type, const void *body, Lane lane, Builder &builder,
                           std::stop_token stop) noexcept = 0;
  /// Prepare without admitting or dispatching a motion. The boolean tells
  /// whether the prepared result also contains a qualified joined path.
  virtual std::variant<core::PreparedJoinResult, core::ErrorDTO> PrepareTarget(
      std::uint64_t program_run_id, std::uint64_t prepare_request_id,
      const link::PrepareMembers &members, std::optional<std::uint64_t> predecessor_operation,
      std::stop_token stop) noexcept;
  virtual std::optional<core::ErrorDTO> DiscardTargetPreparation(
      std::uint64_t program_run_id, std::uint64_t prepare_request_id,
      std::string_view component_id, std::string_view command_target_id) noexcept;
  virtual ReplyOutcome SubmitTarget(std::uint64_t program_run_id, const link::SubmitCommand &submit,
                                    std::optional<std::uint64_t> preparation_id,
                                    std::shared_ptr<core::IExecutionMotionEffects> effects, Lane lane,
                                    Builder &builder, std::stop_token stop) noexcept;
  /// The declared lag of an output captured with the run. Memory only.
  virtual std::variant<double, core::ErrorDTO> OutputLag(std::uint64_t /*program_run_id*/,
                                                         const SignalKey & /*output*/) noexcept {
    return 0.0;
  }
  /// Memory-only read of the owner's invalidation evidence, also after
  /// invalidation and until this preparation is released.
  virtual std::optional<link::PreparationDiscardReason> ReadPreparationDiscard(
      std::uint64_t, std::uint64_t, std::string_view, std::string_view) noexcept {
    return std::nullopt;
  }
  /// An arm admits B but publishes no B operation progress until A's
  /// commit result. The returned payload is the usual SubmitReply receipt.
  virtual ReplyOutcome ArmTarget(std::uint64_t run, std::uint64_t arm_request_id,
                                 std::uint64_t predecessor_operation, const link::ArmMembers &members,
                                 std::shared_ptr<core::ExecutionDispatchToken> dispatch, Builder &builder,
                                 std::stop_token stop) noexcept;
  virtual core::BlendDisposition BlendState(
      std::uint64_t operation_id,
      const std::shared_ptr<core::ExecutionDispatchToken> &dispatch) noexcept;
  /// OD-651: bind an arm's confirm items on the cell's I/O service for the
  /// run (the Kernel's BindBlendConfirm). Memory only; allocates.
  virtual std::variant<ConfirmBinding, core::ErrorDTO> BindConfirm(
      std::uint64_t program_run_id, std::span<const core::IoConfirmItemDTO> items) noexcept;
  /// A motion's end once its operation is terminal; nullopt while it runs.
  /// Memory only.
  virtual std::optional<MotionEndRead> MotionEnd(std::uint64_t operation_id) noexcept = 0;
  /// `cancel` of a motion: the Stop of its operation at its current
  /// revision (production_ports.py:3538-3555), with the Stop context of
  /// `submit_key` (MotionCancelStopKey), and `attribution` (null: internal).
  /// Never queued.
  virtual std::optional<core::ErrorDTO> CancelMotion(std::uint64_t operation_id,
                                                     const core::RequestKey &submit_key,
                                                     const link::RequestAttribution *attribution) noexcept = 0;
  /// The same Stop for an earlier step's late failure (LateFailureStopKey).
  /// False: the motion had ended or a Stop already covered it, and nothing was
  /// sent.
  virtual bool StopForLateFailure(std::uint64_t operation_id, const core::RequestKey &submit_key) noexcept {
    return !CancelMotion(operation_id, submit_key, nullptr);
  }
  /// Requested by the next Stop that covers `device`: handed to `Run` with an
  /// output write admitted now. Any thread, memory only.
  virtual std::stop_token WriteStop(const std::string &device) noexcept {
    static_cast<void>(device);
    return {};
  }
  /// O16: a servo gripper `submit`'s grasp check, decided from the target
  /// descriptor as today's runner does (a Close with a `required` policy);
  /// nullopt when none applies. A pool worker.
  virtual std::optional<ServoGraspCheck> GraspCheckOf(const link::SubmitCommand &submit) noexcept = 0;
  /// The check's evidence after the Close succeeded (a failed read is no
  /// evidence). A pool worker.
  virtual bool ReadServoGrasp(const ServoGraspCheck &check) noexcept = 0;
  /// D27: the TCP pose of a Move until signal's or Probe search's final joint
  /// state, by forward kinematics in the motion's base frame (nullopt when
  /// the robot's model gives none). A pool worker.
  virtual std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(
      const core::ParticipantFinalStateDTO &final_state, std::string_view component_id) noexcept = 0;
  /// A Stop's end once it is complete; nullopt before. Memory only.
  virtual std::optional<StopEndRead> StopEnd(std::uint64_t event_id) noexcept = 0;
  /// A targeted control's end: nullopt while the Kernel holds the control
  /// pending, then `succeeded` once the operation is retired, `failed` with
  /// `operation_reset_failed` when it settled still resident, or
  /// `operation_control_superseded` when another control replaced it.
  virtual std::optional<ControlEndRead> ControlEnd(std::uint64_t operation_id,
                                                   const core::RequestKey &request_key,
                                                   std::uint64_t revision_after_acceptance) noexcept = 0;
  /// A planning job (`plan_pick`, `plan_place`), planned on the calling pool
  /// worker. Once admitted, the job is written into `builder` and `accepted`
  /// is called with it; `accepted` restarts the builder, and the job's
  /// result is written into it after.
  using JobAccepted = std::function<void(flatbuffers::Offset<link::PlanningJob> job, std::string_view job_id)>;
  virtual std::variant<flatbuffers::Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(
      link::Command type, const void *body, Builder &builder, const JobAccepted &accepted,
      std::stop_token stop) noexcept = 0;
  /// `open_run`: the capture registered (`register_program_run_capture`), the
  /// composition by try_lock, and `capacities` sized from its table.
  virtual std::variant<OpenRunRead, core::ErrorDTO> OpenRun(std::uint64_t program_run_id,
                                                            const link::OpenRunMembers &members,
                                                            engine_routing::RunCapacities &capacities) noexcept = 0;
  /// OD-429: `open_run`'s answer is on the link; the run's F3 may follow it.
  virtual void RunAnswered(std::uint64_t /*program_run_id*/) noexcept {}
  /// `close_run`'s composition gate: try_lock; busy -> `apply_in_progress`.
  virtual std::optional<core::ErrorDTO> CloseRunGate() noexcept = 0;
  /// Reset the exact run's resident terminal operations on its line and wait
  /// for the Kernel to retire them. No host lock is held across the wait.
  virtual std::optional<core::ErrorDTO> RetireRunOperations(std::uint64_t program_run_id,
                                                            std::stop_token stop) noexcept = 0;
  /// Program Reset's release of the ended manual operations, on the run
  /// element's line: Reset under `context` (the Program Reset's) and waited
  /// for as RetireRunOperations does. None resident: returns at once.
  virtual std::optional<core::ErrorDTO> ReleaseManualOperations(const core::PublicRequestContextDTO &context,
                                                                std::stop_token stop) noexcept = 0;
  /// `watch_value` on `interrupt_state.<rule>`: the watch id.
  virtual std::variant<std::uint64_t, core::ErrorDTO> RegisterRuleWatch(
      std::uint64_t program_run_id, std::string_view rule_id, core::IoGlobalRuleState expected,
      bool not_equal, bool edge) noexcept = 0;
  virtual void ReleaseRuleWatch(std::uint64_t watch_id) noexcept = 0;
  virtual void ReleaseRunRuleWatches(std::uint64_t program_run_id) noexcept = 0;
  /// The F1 readers (S1.6): memory only.
  virtual engine_facts::WatchRead RuleWatchReader(std::uint64_t watch_id) = 0;
  virtual engine_facts::WatchRead IoWatchReader(const link::IoWatchRegistration &registration) = 0;
  /// O20: the probe of a run's value-publication source, for the frame it
  /// refused `bb_source_not_ready`. Memory only.
  virtual engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t program_run_id,
                                                    const link::PublishProgramBbkeysCommand &frame) = 0;
  /// The pneumatic route of `gripper_command`'s target in the run's capture.
  virtual std::variant<PneumaticPlan, core::ErrorDTO> ResolvePneumatic(
      std::uint64_t program_run_id, const link::GripperCommandMembers &members) noexcept = 0;
  /// The admission of the plan's valve writes before `accepted`, as
  /// `set_io_output` admits a Program write (`admit_output_write`): the cell
  /// latch (`cell_latched`) and an `everything` rule's hold (`rule_holds`).
  /// Effect-free, memory only.
  virtual std::optional<core::ErrorDTO> AdmitValves(const PneumaticPlan &plan) noexcept = 0;
  /// The Kernel no longer runs `node` of the run: a Stop, Stop all, Halt or
  /// rule hold covering it holds it (its scope read, §5.2 row 3). Memory only.
  virtual bool NodeHeld(std::uint64_t program_run_id, const NodeKey &node) noexcept = 0;
  /// One valve write, run on the valve's device line.
  virtual ValveWriteResult WriteValve(
      std::uint64_t program_run_id, const NodeKey &node, const PneumaticValve &valve, const std::stop_token &stop) noexcept = 0;
  /// Waits until `input` reads its expected value (a level watch at the
  /// source), `deadline` (none: no time limit) or `cancel`: whether it was met.
  virtual std::variant<bool, core::ErrorDTO> AwaitInput(
      std::uint64_t program_run_id, const NodeKey &node, const PneumaticInput &input,
      std::optional<std::chrono::steady_clock::time_point> deadline, std::stop_token cancel) noexcept = 0;
  /// The input read once, as the runner's io.check_input does: its level
  /// (only a fresh boolean reads; anything else is `io_input_unavailable`).
  virtual std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t program_run_id, const NodeKey &node,
                                                       const PneumaticInput &input) noexcept = 0;
  /// The logical position: today's logical gripper command (a Kernel
  /// operation), submitted and waited for.
  virtual std::variant<LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(
      const link::SubmitCommand &logical_operation, std::stop_token cancel) noexcept = 0;
  /// The Program's dwell (D22): false when `cancel` ended it first.
  virtual bool Dwell(std::chrono::nanoseconds dwell, std::stop_token cancel) noexcept = 0;
  /// One simulator request (a `simulator_simulation_*` row, its typed body)
  /// through the host's simulator interface.
  virtual std::variant<SimulationEnd, core::ErrorDTO> Simulate(link::L1Request row, const void *body,
                                                               std::stop_token cancel) noexcept = 0;
  /// The perception element of `component_id` (contract §5.11): the
  /// component's request path and part list, made with its adapter; null
  /// when the Scenario has no such perception component. The composition
  /// lock only to take it, never across a call.
  virtual PerceptionAccess Perception(const std::string & /*component_id*/, bool /*at_once*/) noexcept {
    return std::shared_ptr<PerceptionElement>{};
  }
  /// The scene owner's side of the perception elements (the observed-set
  /// commit and the observation number's read).
  virtual PerceptionScene &PerceptionSceneOwner() noexcept { return NoPerceptionScene(); }
  /// `close_run` (OD-465 (3)): every perception element releases the run's
  /// claims. A verified Scene reload also discards the old list. Memory only.
  virtual void ClosePerceptionRun(bool /*scene_reloaded*/) noexcept {}
};

/// The facts publisher's and the link's bindings (S1.6, R4), memory hand-offs.
struct FactHooks {
  std::function<void(std::uint64_t request_id, std::uint64_t operation_id)> bind_operation;
  std::function<void(std::uint64_t request_id, engine_facts::WatchRead read)> bind_watch;
  std::function<void(std::uint64_t request_id, std::string job_id)> bind_planning_job;
  std::function<void(std::uint64_t program_run_id, engine_facts::ReadyProbe probe)>
      note_value_source_pending;
  /// `open_run`, before its answer: the run's subjects (EngineFactPublisher::OpenRun).
  std::function<void(std::uint64_t program_run_id, std::uint32_t nodes)> open_run;
  std::function<void(std::uint64_t program_run_id)> close_run;
  /// R4: the link's frame slots of an open run's routes
  /// (engine_facts::RunFrameSlots of its `route_capacity`): added before
  /// `open_run`'s answer is sent (EngineLinkReceiver::AddFrameSlots),
  /// released after `close_run`'s result
  /// is handed over (EngineFactPublisher::ReleaseFrameSlots: removed once that
  /// result is on the link).
  std::function<void(std::size_t frames)> add_frame_slots;
  std::function<void(std::size_t frames)> remove_frame_slots;
  /// OD-470 (bg) 111 `run_current_facts`: served by the facts publisher
  /// (EngineFactPublisher::CurrentFacts), which answers `reply`.
  std::function<void(RoutedRequest request, Reply reply)> current_facts;
  std::function<void(std::uint64_t request_id, link::PreparationDiscardReason reason)>
      preparation_discarded;
  std::function<void(std::uint64_t request_id, link::P2BlendStatus status,
                     std::optional<engine_facts::BlendReason> reason)> blend_status;
  /// F13; `error_reason` (OD-652): the original typed refusal behind `reason`.
  std::function<void(std::uint64_t request_id, link::P2BlendReasonCode reason,
                     std::string node_instance_id, std::optional<link::ErrorReason> error_reason)>
      blend_not_possible;
  /// F14 and F15.
  std::function<void(std::uint64_t request_id, const core::ExecutionTriggerDue &due, double lag_s)> trigger_fired;
  std::function<void(std::uint64_t request_id, std::uint8_t index, link::TriggerOutcome outcome,
                     std::optional<core::ErrorDTO> error)> trigger_result;
  /// F16; `stopped_request_id`: the motion stopped for it, 0 for none.
  std::function<void(LateFailure failure, std::uint64_t stopped_request_id)> late_failure;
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
  /// and control that ended, and cancels every pneumatic command whose node
  /// a Stop holds. True when one ended.
  bool Pump();

  /// The one way an effect's or trigger's failure after its motion went on
  /// reaches the engine. Its own answer is handed over before this call. The
  /// ends thread stops the motion of that chain then running, unless a Stop
  /// covers it already; F16 and that motion's result follow. Any thread;
  /// memory only.
  void FailLate(LateFailure failure);

  // OD-541, Engine cross-link: an engine Stop arrives on the engine's urgent
  // link with the L1 route it reserved; its one terminal result goes on L1
  // under that route, from the completion scan, as before. Called on the
  // `mf_urgent_links` thread; memory only under `mutex_`.

  /// Keeps `l1_request_id` as a Stop of the open run `program_run_id`, to be
  /// answered on L1 as `row`'s. False: the run is not open here, or the
  /// route is already kept. Before the Stop is submitted.
  [[nodiscard]] bool ReserveUrgentStop(std::uint64_t l1_request_id, std::uint64_t program_run_id,
                                       link::L1Request row);
  /// Binds the accepted Stop's event to its kept route and wakes the
  /// completion scan. A Program selection's acceptance is queued first on
  /// L1, from its captured selection snapshot (OD-594).
  void BindUrgentStop(std::uint64_t l1_request_id, std::uint64_t event_id,
                      const core::ProgramSelectionSnapshot *selection);
  /// A refused or unknown acceptance: the kept route is released, unanswered
  /// on L1 (the engine settles it from the urgent reply).
  void ReleaseUrgentStop(std::uint64_t l1_request_id) noexcept;

  /// The handlers (public for tests driving them without a router).
  void AtOnce(RoutedRequest request, Reply reply);
  void OnLine(RoutedRequest request, Reply reply, std::stop_token stop);
  void OnPool(RoutedRequest request, Reply reply, std::stop_token stop);

 private:
  enum class OpenedKind : std::uint8_t { kOperation, kBlend, kStop, kControl, kIoWatch, kRuleWatch, kJob, kLine, kExchange };
  /// An I/O watch's registration, kept as its own small buffer (its
  /// release names it again).
  struct Registration {
    std::string catalog_generation;
    std::string registration_id;
    flatbuffers::DetachedBuffer bytes;
    [[nodiscard]] const link::IoWatchRegistration &table() const;
  };
  /// A started input script's END (the START's occurrence).
  struct MockEnd {
    std::optional<std::uint64_t> program_run_id;
    link::MockIoNodeEndSchema schema_version{};
    std::string program_binding_id;
    std::uint64_t claim_generation{};
    std::uint64_t script_run_id{};
    std::string node_instance_id;
    std::uint64_t node_attempt_id{};
    std::string node_start_index;
  };
  /// Single producer (family completion), single consumer (Pump). No
  /// callback holds a request, router, composition or EngineElements pointer.
  struct ExchangeEnd {
    std::vector<std::uint8_t> result;
    std::optional<core::ErrorDTO> error;
    std::atomic<bool> ready{false};
  };
  struct PreparationScope;
  struct Opened {
    std::shared_ptr<ExchangeEnd> exchange;
    bool run_closed{};
    OpenedKind kind{OpenedKind::kOperation};
    std::optional<std::uint64_t> program_run_id;
    /// The request's own row: its answer arms.
    link::L1Request row{link::L1Request::NONE};
    /// Operation id, Stop event id, or rule watch id.
    std::uint64_t id{};
    /// Before dispatch B keeps a reference to A's ordinary request. A's
    /// terminal route is held until the Kernel decides this arm.
    std::optional<std::uint64_t> predecessor_request;
    /// A motion's: the request of the first motion of the blends it is part of.
    std::uint64_t blend_chain{};
    /// The outgoing blend belongs to this predecessor's node.
    std::string blend_source_node;
    /// The standalone preparation may survive rejection of the joined goal.
    std::shared_ptr<const PreparationScope> blend_preparation;
    std::optional<std::uint64_t> successor_request;
    std::shared_ptr<core::ExecutionDispatchToken> dispatch;
    /// A blend arm's confirm items.
    std::shared_ptr<BlendConfirmEffects> confirm;
    /// The motion's output triggers; null without.
    std::shared_ptr<MotionTriggers> triggers;
    /// A blend arm's gap effects.
    Gap gap;
    bool stop_when_admitted{};
    /// An arm the Kernel refused because a Stop had ended its predecessor:
    /// that end. The ends thread answers the predecessor, then the arm.
    std::optional<MotionEndRead> predecessor_end;
    /// MotionFinish `late`, `late_stopped`.
    std::vector<LateFailure> late;
    bool late_stopped{false};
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
    std::shared_ptr<const Registration> registration;
    /// The kept reply; empty for a line request (its worker answers).
    std::optional<Reply> reply;
    /// A line request's cancel.
    std::stop_source cancel{std::nostopstate};
    /// A pneumatic command's node: a Stop that holds it ends the command as
    /// its cancel does (`Pump`, contract §5.2 row 3). An I/O watch's node:
    /// its script is kept by that attempt (ReleaseIoWatch).
    std::optional<NodeKey> node;
    /// O16: a servo gripper's grasp check, read after a successful Close on
    /// the gripper's pool line, and that element.
    std::optional<ServoGraspCheck> grasp_check;
    std::string component_id;
    std::string command_target_id;
  };
  // The uncounted reply can be recreated from the route IDs on demand.
  struct UrgentStopRoute {
    std::uint64_t program_run_id{};
    std::uint64_t event_id{};
    link::L1Request row{link::L1Request::NONE};
    std::shared_ptr<const SelectionAnswerResources> selection;
  };
  using UrgentStopRoutes = std::map<std::uint64_t, UrgentStopRoute>;
  struct RunRouteSlots {
    std::size_t frames{};
    std::size_t stop_capacity{};
    std::shared_ptr<const SelectionAnswerResources> selection;
    /// Same node type as the active map. Free nodes all have the same key.
    std::multimap<std::uint64_t, UrgentStopRoute> free_stops;
  };
  /// Recovers a Stop's map node while its run still owns storage (mutex held).
  void RecycleUrgentStopLocked(UrgentStopRoutes::node_type node) noexcept;
  /// The steps of an ended motion that read beyond memory, on its robot's or
  /// gripper's pool line (never on the ends thread), then its one result:
  /// D27's stop pose, O16's grasp evidence of a succeeded Close.
  void FinishOnPool(Opened opened, MotionEndRead end);

  void Serve(RoutedRequest request, Reply reply, std::stop_token stop);
  /// Today's command `type` with `body` (the request's, or one the element
  /// built), its value the row's result.
  void ServeToday(const RoutedRequest &request, Reply reply, link::Command type, const void *body,
                  std::stop_token stop);
  void TargetControl(const RoutedRequest &request, Reply reply, std::stop_token stop);
  void PrepareTarget(const RoutedRequest &request, Reply reply, std::stop_token stop);
  void DiscardTargetPreparation(const RoutedRequest &request, Reply reply);
  void Arm(RoutedRequest request, Reply reply, std::stop_token stop);
  void AdmitArm(const RoutedRequest &request, Reply reply, std::uint64_t predecessor,
                std::shared_ptr<core::ExecutionDispatchToken> dispatch, bool joined,
                std::stop_token stop);
  /// The arm's gap effects as requests of their elements, admitted now; the
  /// typed refusal of one the host cannot take.
  std::variant<Gap, core::ErrorDTO> ReserveGap(const RoutedRequest &arm, std::uint64_t run,
                                               std::uint64_t blend_chain);
  void ReleaseArm(std::uint64_t id, std::uint64_t source);
  void Disarm(const RoutedRequest &request, Reply reply);
  bool FinishBlend(std::uint64_t request_id);
  /// The result of the arm's stopped predecessor (`Opened::predecessor_end`),
  /// then the arm's `not_started`. False: not such an arm.
  bool FinishStaleArm(std::uint64_t request_id);
  /// Hands each queued late failure to the motion of its chain then running.
  /// Any other motion goes on, also on the same robot.
  void StopForLateFailures();
  void Submit(const RoutedRequest &request, Reply reply, std::stop_token stop);
  /// The object of a motion's output triggers, every write reserved on its
  /// device's line; null without triggers.
  [[nodiscard]] std::variant<std::shared_ptr<MotionTriggers>, core::ErrorDTO> MakeTriggers(
      const RoutedRequest &request,
      const flatbuffers::Vector<flatbuffers::Offset<link::TriggerRequest>> *triggers, std::uint64_t blend_chain);
  /// Sends what the open motions' triggers have due and hands over what they
  /// have to report.
  void ReportTriggers();
  /// A trigger's write failed: stops the motion of its chain then running.
  void FailTriggers(const MotionTriggers &triggers,
                    std::vector<std::pair<std::uint8_t, core::ErrorDTO>> failures);
  void StopRequest(const RoutedRequest &request, Reply reply, link::Command type, const void *body);
  /// A targeted Reset: accepted at the Kernel's acceptance, its one result
  /// at the control's end (OD-214).
  void ControlRequest(const RoutedRequest &request, Reply reply, link::Command type, const void *body);
  void PlanJob(const RoutedRequest &request, Reply reply, std::stop_token stop);
  void Cancel(const RoutedRequest &request, Reply reply);
  void OpenRun(const RoutedRequest &request, Reply reply);
  void CloseRun(const RoutedRequest &request, Reply reply, std::stop_token stop);
  void ReleaseManualOperations(const RoutedRequest &request, Reply reply, std::stop_token stop);
  void RegisterIoWatch(const RoutedRequest &request, Reply reply);
  void ReleaseIoWatch(const RoutedRequest &request, Reply reply);
  void WatchValue(const RoutedRequest &request, Reply reply);
  void PublishValues(const RoutedRequest &request, Reply reply);
  void GripperCommand(const RoutedRequest &request, Reply reply, std::stop_token line_stop);
  void Exchange(const RoutedRequest &request, Reply reply);
  void FinishExchange(Opened opened);
  void Perceive(const RoutedRequest &request, Reply reply, std::stop_token stop);
  void Simulate(const RoutedRequest &request, Reply reply, std::stop_token line_stop);
  /// The ends thread only, for a motion that ended and was taken out: its last
  /// fired triggers are sent and told, and what its result adds is collected.
  MotionFinish FinishOf(Opened &opened);
  /// The ended motion's one result (SubmitResult) and the F16 of its late
  /// failures: before the result when the host stopped it for them, else after.
  bool AnswerMotionEnd(Reply &reply, link::L1Request row, const MotionEndRead &end, const MotionFinish &finish);

  /// Keeps `opened` under `request_id` (memory only under the lock).
  void Keep(std::uint64_t request_id, Opened opened);
  /// Stops the motion `request_id` once it is admitted, if a cancel met it
  /// still in admission (E4, contract §5.1 row 14). False: no such motion kept.
  bool CancelAdmitted(std::uint64_t request_id, const link::RequestAttribution *attribution,
                      std::optional<core::ErrorDTO> *refusal = nullptr);
  /// Takes `request_id` out, if kept.
  [[nodiscard]] std::optional<Opened> Take(std::uint64_t request_id, bool allow_armed_predecessor = true);
  /// The request id of the I/O watch kept with `registration`.
  [[nodiscard]] std::optional<std::uint64_t> FindIoWatch(const link::IoWatchRegistration &registration);
  /// The watch's own result at its release or cancel (R7: a met watch's
  /// match is its result).
  void EndWatch(Opened opened, link::WatchReleasedBy released_by);
  /// O4 (contract §3.1 `io.*`): the input script riding with a watch
  /// registration is started as today's `start_mock_io_node_simulation`
  /// before the registration, and ended (`end_mock_io_node_simulation`, the
  /// start's occurrence) once the request has its result. A refused start
  /// is the request's refusal `mock_simulation_refused` with the start's
  /// code and message. An acknowledged start's answer (its applied and
  /// inactive rows, `started_at_ns`) is the accepted answer's typed
  /// `mock_simulation` (written into `builder`): the run's History record of
  /// it (spec 260).
  [[nodiscard]] std::variant<flatbuffers::Offset<link::StartMockIoNodeSimulationReply>, core::ErrorDTO>
  StartMock(std::uint64_t request_id, std::optional<std::uint64_t> program_run_id,
            const link::MockIoNodeStart &script, Builder &builder);
  void EndMock(std::uint64_t request_id);
  void EndRunMocks(std::uint64_t program_run_id);
  void SendEndMock(const MockEnd &end);
  void Run(std::stop_token stop);

  EngineHost &host_;
  FactHooks facts_;
  core::ExecutionEventChangeSignal &signal_;
  engine_routing::EngineRequestRouter *router_{};

  std::mutex mutex_;
  struct PreparationScope {
    engine_routing::ElementKey target;
  };
  struct ReadyPreparation {
    std::uint64_t run{};
    std::uint64_t request{};
    std::shared_ptr<const PreparationScope> scope;
    bool watch_discard{};
    bool joined{};
  };
  std::map<engine_routing::ElementKey, ReadyPreparation> preparations_;
  std::map<std::uint64_t, Opened> opened_;
  /// The triggers of each running motion, by its request; kept until its
  /// result is queued and every write is answered.
  std::map<std::uint64_t, std::shared_ptr<MotionTriggers>> triggers_;
  /// Not handed to a motion yet (FailLate).
  std::vector<LateFailure> late_failures_;
  UrgentStopRoutes urgent_stops_;
  /// Pool pins from closed or replaced runs, released by the ends thread.
  std::multimap<std::uint64_t, UrgentStopRoute> retired_urgent_stops_;
  /// The END of each started input script, by its node request.
  std::map<std::uint64_t, MockEnd> mock_ends_;
  /// A script kept across a watch registered again after a Halt (the
  /// release names `keep_mock_simulation`), by the released watch's (run,
  /// node, attempt), until that attempt's next registration adopts it.
  std::map<std::tuple<std::uint64_t, std::string, std::uint64_t>, MockEnd> mock_kept_;
  /// R4: the frame slots and Stop route storage reserved at run open.
  std::map<std::uint64_t, RunRouteSlots> route_slots_;

  std::jthread thread_;
};

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
