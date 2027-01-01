#pragma once

#include "execution_host_config.hpp"
#include <array>
#include <manyforge_component_manager/kernel_cell_admission_rpc_internal.hpp>
#include <manyforge_core/pick_place_planning_owner.hpp>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_core/component_coordinator.hpp>
#include <manyforge_core/types/io_blackboard.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/program_execution_control.hpp>
#include <manyforge_core/types/program_io.hpp>
#include <manyforge_core/types/program_mock_simulation.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_roboplan/program_reset_position.hpp>
#include <manyforge_link_schema/execution_command_generated.h>
#include <span>
#include <variant>

namespace manyforge::roboplan_backend::host_detail {

// --- JSON readers of the Manager's scene replies and the authored Program
// (execution_host_scene_bridge.cpp, execution_host_surface.cpp); the
// execution command itself is typed (DecodeCommand below, OD-470 (b)).

void RequireExactObjectSize(const CanonicalValue &value, std::size_t size,
                            std::string_view label);

const CanonicalValue &Member(const CanonicalValue &root,
                             std::string_view name);

std::string Text(const CanonicalValue &root, std::string_view name,
                 bool allow_empty = false);

double Number(const CanonicalValue &root, std::string_view name);

bool Boolean(const CanonicalValue &root, std::string_view name);

std::uint64_t Counter(const CanonicalValue &root, std::string_view name,
                      std::uint64_t minimum);

const CanonicalValue::Array &Array(const CanonicalValue &root,
                                   std::string_view name);

[[nodiscard]] core::SceneRevision
DecodeSceneRevision(const CanonicalValue &value);
[[nodiscard]] core::SceneRevision DecodePreparationScene(const link::SceneRevision &value);

/// An I/O watch's `registration` as this host's `register_io_watch` reply
/// writes it (the reply value; replies stay JSON until they are typed).
[[nodiscard]] core::IoWatchRegistrationDTO
DecodeIoWatchRegistration(const CanonicalValue &value);

// --- The typed execution command (execution_command.fbs; the exec sockets
// and the L1 rows served by today's command, OD-470 (b), (s)). The caller
// verified the buffer with the generated verifier (VerifyExecutionCommand);
// every value refusal keeps today's message (a std::runtime_error, answered
// `execution_command_invalid`).

[[nodiscard]] core::RequestAttributionDTO
DecodeRequestAttribution(const link::RequestAttribution &value);

/// An I/O watch's `registration` as the engine sends it back.
[[nodiscard]] core::IoWatchRegistrationDTO
DecodeIoWatchRegistration(const link::IoWatchRegistration &value);

[[nodiscard]] core::OperationIntentDTO
DecodeOperation(const link::OperationIntent &value,
                const core::RequestAttributionDTO &attribution);

enum class CommandKind {
  kStatus,
  kIdentity,
  kResetRobotPositionCapability,
  kResetRobotPosition,
  kTargets,
  kQueryTarget,
  kStartMockIoNodeSimulation,
  kEndMockIoNodeSimulation,
  kSetMockIoRunPaused,
  kRegisterIoWatch,
  kReadIoWatch,
  kReleaseIoWatch,
  kSetMockIoInput,
  kSetCarriedObjectLost,
  kPublishProgramBlackboard,
  kQueryOperation,
  kControlState,
  kObservation,
  kEvents,
  kPreviewMotion,
  kReadManualHandover,
  kPreviewCapabilityCommand,
  kRegisterProgramCapture,
  kSubmit,
  kRead,
  kReadStop,
  kGetOperationRecovery,
  kApplyOperationRecovery,
  kCloseOperation,
  kReset,
  kStop,
  kStopProgramRun,
  kStopProgramSelection,
  kReadProgramExecutionScope,
  kReadVolatileMotionTrace,
  kMarkSignalRecording,
  kStartProgramSelection,
  kReleaseProgramSelection,
  kCheckProgramNodeMotionAttention,
  kReleaseHalt,
  kStopAll,
  kHalt,
  kCellStop,
  kRecognizedStop,
  /// The published component model (component
  /// socket, in-memory).
  kReadComponentModel,
  kComponentRecoveryPreflight,
  /// One component action (component socket).
  kComponentAction,
  /// Node `rules.set_active`.
  kSetRuleActive,
  /// Every rule back to `active_at_start` (run end).
  kResetRuleActivation,
  /// Node `io.clear_outside_change`.
  kClearOutsideChange,
  /// One manual output write (`set_io_output`).
  kSetIoOutput,
  kSetIoOutputs,
  kSetRuntimeScaleControl,
  kGetRuntimeScaleControl,
  /// Pick/place planning: accepted at once as a planning job, planned on the
  /// submission-ordered lane (OD-213 (1)).
  kPlanPick,
  kPlanPlace,
  /// Planning-job read, cancel and release (component socket); memory only.
  kReadPlanningJob,
  kCancelPlanningJob,
  kReleasePlanningJob,
  /// Active TCP: every robot's Active TCP (the Runner's baseline).
  kReadActiveTcp,
  kResolveAttachActiveTcp,
  /// A read queued behind earlier enqueued submissions on this host.
  kReadActiveTcpOrdered,
  /// Active TCP: reset every robot to its End-effector
  /// TCP (Program Reset with reload, `simulation.reset`, world reload).
  kResetActiveTcp,
  /// One of the six `cell_admission_*` commands (`Command::cell_admission`).
  kCellAdmission,
};

enum class CommandLane {
  kOrdinary,
  kObservation,
  kComponent,
};

/// Commands whose addressed-Kernel entry takes its submission ordering. A
/// motion-preview session (and pick/place planning built on one) retains that
/// ordering for its whole planning transaction, so these commands run on the
/// submission-ordered lane, FIFO in host enqueue order, and never occupy the
/// ordinary lane that serves Reset, events and cell admission.
/// The authored Program's `mock_simulation` rows, after normalizing sealed
/// authoring omission/order (the request's rows are typed). This never
/// resolves/authorizes inputs.
[[nodiscard]] std::vector<core::ProgramMockSimulationSignalDTO>
DecodeProgramMockSimulationSignals(const CanonicalValue& rows);

[[nodiscard]] bool IsSubmissionOrdered(const CommandKind kind) noexcept;

/// Motion preview and pick/place planning: their before-planning scene latch
/// (a Manager round trip) runs first, with no lock held (OD-420 (A)).
[[nodiscard]] bool LatchesSceneBeforePlanning(const CommandKind kind) noexcept;

/// Ordinary projections that first read the live Scene revision from Manager.
/// That round trip waits on Manager (for example during an Apply), so it runs
/// on the Scene-read lane and never occupies the ordinary lane.
[[nodiscard]] bool ReadsManagerScene(const CommandKind kind) noexcept;

/// The in-memory Stop-progression read of the stable Kernel. It is served on
/// the component socket, never on the ordinary one.
[[nodiscard]] bool IsStopStatusRead(const CommandKind kind) noexcept;

/// Component actions (plain and recover-enable), their recovery preflight and
/// the component model read. Served only on the independent component socket.
[[nodiscard]] bool IsComponentLaneCommand(const CommandKind kind) noexcept;

/// `plan_pick` and `plan_place`: answered at once with a planning job.
[[nodiscard]] bool IsPlanningJobCommand(const CommandKind kind) noexcept;

/// `read_planning_job`, `cancel_planning_job`, `release_planning_job`: memory
/// only, served on the component socket.
[[nodiscard]] bool IsPlanningJobControl(const CommandKind kind) noexcept;

/// Every Stop form preempts advisory planning before it is dispatched: a
/// preview is effect-free and re-requestable, and containment never waits
/// for one. A pick/place planning job is not preempted by a Stop: only its
/// own cancel stops it (OD-213 (1)). A reset-position move preempts planning
/// jobs too, and an accepted Reset preempts both after acceptance (a refused
/// Reset changed nothing a preview depends on).
[[nodiscard]] bool PreemptsPlanning(const CommandKind kind) noexcept;

/// A component-lifecycle claim is a whole-cell configuration mutation: the
/// Kernel serializes it with the submission lock a preview session retains
/// for its whole planning time. Like Stop, it preempts advisory planning
/// before it is dispatched instead of waiting behind it. Other claim kinds
/// never take that lock.
[[nodiscard]] bool PreemptsPlanning(
    const component_manager::detail::KernelCellAdmissionRpcPacket
        &packet) noexcept;

/// `recognized_stop`: a Stop the transport recognized but does not forward as
/// asked (its body cannot be read, or it names another application start or
/// none); `source_label` is the caller's label where the transport has one.
using RecognizedStopCommand = core::RecognizedStopIngressDTO;

/// `frame_transform`: express `pose` (given in `source_frame`) in
/// `target_frame` through the cell frame resolver. The request members'
/// canonical JSON (the schema's view of them) is kept for the response echo.
struct FrameTransformQuery final {
  core::Pose3DTO pose;
  core::ReferenceDTO source_frame;
  core::ReferenceDTO target_frame;
  CanonicalValue pose_value;
  CanonicalValue source_frame_value;
  CanonicalValue target_frame_value;
};

struct TargetObservationQuery final {
  core::ProgramBindingId program_binding_id;
  std::optional<core::ProgramTargetReferenceDTO> target;
  std::optional<core::ProgramFrameReferenceDTO> frame;
  std::optional<core::ProgramFrameReferenceDTO> relative_to_frame;
  std::optional<FrameTransformQuery> frame_transform{};
  std::optional<core::ProgramSignalReferenceDTO> signal{};
};

struct MockIoInputSetRequest final {
  TargetObservationQuery query;
  core::IoSourceIncarnation expected_source_epoch;
  bool value;
};

/// Manager publication of one gripper's `carried_object_lost.<target>`
/// system signal level. The ids and the loss event id
/// are present iff `level`; `set_key` (the attachment's stored
/// `on_grasp_lost.set_key`) is null with `false`.
struct CarriedObjectLostSetRequest final {
  core::ControllableComponentId controllable_component_id;
  core::CommandTargetId command_target_id;
  bool level{};
  std::optional<std::string> carried_object_attachment_id;
  std::optional<std::string> scene_resource_id;
  std::optional<std::string> loss_event_id;
  std::optional<std::string> set_key;
};

struct ProgramOperationQuery final {
  core::ProgramBindingId program_binding_id;
  core::ProgramRunNumber program_run_id;
  core::ProgramTargetReferenceDTO target;
};

struct ComponentRecoveryConfirmation final {
  std::string snapshot_id;
  std::vector<core::ComponentRecoveryFact> confirmed;
};

struct Command final {
  explicit Command(CommandKind command_kind) : kind(command_kind) {}

  CommandKind kind;
  std::optional<TargetObservationQuery> target_query;
  std::optional<core::ProgramBindingId> attach_binding_id;
  std::optional<core::ProgramTargetReferenceDTO> attach_holder;
  std::optional<MockIoInputSetRequest> mock_io_input_set{};
  std::optional<CarriedObjectLostSetRequest> carried_object_lost_set{};
  std::optional<core::ProgramNodeMockSimulationRequestDTO> mock_node_simulation{};
  std::optional<core::ProgramNodeMockSimulationScopeDTO> mock_node_simulation_end{};
  std::optional<core::ProgramRunMockSimulationPauseRequestDTO> mock_run_simulation_pause{};
  std::optional<core::ProgramIoWatchRequestDTO> io_watch_request{};
  std::optional<core::IoWatchRegistrationDTO> io_watch_registration{};
  std::optional<core::ProgramIoWatchScopeReleaseRequestDTO>
      io_watch_scope_release{};
  bool io_watch_condition_unsupported{};
  std::optional<core::IoProgramBlackboardPublicationDTO>
      blackboard_publication{};
  std::optional<ProgramOperationQuery> operation_query;
  std::optional<core::OperationIntentDTO> operation;
  std::optional<std::uint64_t> preparation_id{};  // Private L1 Start only.
  std::optional<core::OperationNumber> blend_predecessor{};
  std::shared_ptr<core::ExecutionDispatchToken> blend_token{};
  std::shared_ptr<core::IExecutionMotionEffects> motion_effects{};  // A Start's triggers.
  std::optional<core::ProgramRunExecutionCaptureDTO> program_capture;
  std::optional<core::ProgramExecutionSelectionRequestDTO> program_selection;
  std::span<const std::string_view> selection_groups{};
  std::optional<core::ProgramNodeMotionAttentionCheckDTO> program_node_attention;
  std::optional<ProgramResetPositionRequest> reset_robot_position;
  std::uint64_t expected_hold_revision{};
  std::optional<core::ContentDigest> operation_digest;
  std::optional<core::OperationNumber> operation_id;
  std::optional<core::StopEventId> stop_event_id;
  /// `read_stop`'s held read (OD-499 (48)): the state the client knows
  /// (true: complete); absent: answered at once.
  std::optional<bool> stop_known_complete;
  std::optional<core::ProgramRunNumber> program_run_id;
  std::optional<core::OperationControlRequestDTO> control;
  std::optional<core::OperationRevision> expected_operation_revision;
  std::optional<core::KernelRecoveryActionRequestDTO> operation_recovery;
  std::optional<core::KernelCloseRequestDTO> operation_close;
  std::optional<core::StopIntentDTO> stop;
  const core::StopIntentView *stop_view{};
  /// Body of `stop_all`, `halt` and `cell_stop`.
  std::optional<core::FullStopIntentDTO> cell_wide_stop;
  std::optional<core::ProgramRunEndIntentDTO> program_run_end;
  std::optional<RecognizedStopCommand> recognized_stop;
  std::optional<std::string> component_id{};
  std::optional<core::ComponentAction> component_action{};
  std::optional<ComponentRecoveryConfirmation> recovery_preflight{};
  std::optional<core::InterruptPolicyId> rule_id{};
  bool rule_active{};
  std::optional<core::IoSignalId> outside_change_output{};
  /// `set_io_output`: the output, its value and who writes it (`origin`
  /// `manual` or `program`; a manual write waits while motion executes).
  std::optional<core::IoSignalId> io_output_signal{};
  std::variant<bool, double> io_output_value{false};
  bool io_output_manual{};
  /// A Program write's `automatic_retries` and `anomaly_reactions`, for
  /// `set_io_output` and `set_io_outputs`.
  IoWriteOptions io_write_options{};
  /// `set_io_outputs` (OD-432): several outputs of one component, one write.
  std::vector<std::pair<core::IoSignalId, std::variant<bool, double>>> io_outputs{};
  std::optional<core::RuntimeScaleControlRequestDTO> runtime_scale_control;
  std::optional<core::RuntimeScaleControlSelectorDTO>
      runtime_scale_control_selector;
  std::uint64_t after_sequence{};
  std::size_t event_limit{};
  std::size_t trace_allowance_bytes{};
  /// `read_volatile_motion_trace`: the page's cursor text, checked at
  /// decode (MotionTraceCursor::Parse); empty: the first page.
  std::string trace_cursor;
  /// `mark_signal_recording`: the operator's reason, 1..256 bytes.
  std::string signal_mark_reason;
  std::optional<core::ApplicationStartId> observation_after_application_start_id;
  std::optional<std::string> observation_after_source_epoch;
  std::optional<std::uint64_t> observation_after_source_sequence;
  bool observation_cursor_supplied{};
  std::optional<core::PickSequencePlanningIntentDTO> pick_planning;
  std::optional<core::PlaceSequencePlanningIntentDTO> place_planning;
  /// `read_planning_job`, `cancel_planning_job`, `release_planning_job`: the
  /// job's name (the planning request's `sequence_id`).
  std::optional<std::string> planning_job_id;
  /// Host-internal, never decoded: the ticket of the planning job a
  /// submission-ordered lane entry runs.
  std::uint64_t planning_job_ticket{};
  /// `kCellAdmission`: today's cell-admission packet.
  std::optional<component_manager::detail::KernelCellAdmissionRpcPacket> cell_admission{};
};

/// Stop decode storage. Prepare on the owning thread before serving requests.
/// Consume the command and its group views synchronously, before the next
/// decode or release of the verified frame. The command's owning group_ids
/// stay empty on this path.
class StopCommandDecoder final {
 public:
  void prepare();
  [[nodiscard]] static bool handles(link::Command type) noexcept;
  [[nodiscard]] Command &decode(link::Command type, const void *body);
  [[nodiscard]] Command &decode(const link::ExecutionCommand &command) {
    return decode(command.command_type(), command.command());
  }

 private:
  [[nodiscard]] Command &decode_selection(const link::StopProgramSelectionCommand &wire);
  [[nodiscard]] Command &decode_stop(const link::StopCommand &wire);

  Command command_{CommandKind::kStopProgramSelection};
  std::array<std::string_view, core::kMaxProgramExecutionGroups> groups_{};
  core::StopIntentView stop_intent_{};
  std::vector<core::StopOperationTargetDTO> operation_targets_;
  std::vector<core::StopComponentTargetView> component_targets_;
  std::vector<core::StopResourceTargetView> resource_targets_;
  // Park reserved storage here when an optional field is absent.
  std::string selection_principal_;
  std::string stopped_by_storage_;
  std::string cell_principal_;
  std::string program_end_principal_;
  std::string recognized_principal_;
  std::string recognized_source_;
};

/// The exec sockets' request: `bytes` verified as an `ExecutionCommand`
/// (generated verifier, its depth and table bounds and file identifier), or
/// nullptr (a shape refusal: `execution_command_invalid`, OD-470 (s)).
[[nodiscard]] const link::ExecutionCommand *VerifiedExecutionCommand(std::string_view bytes) noexcept;

/// One command table of the `Command` union (`type`, `body`), as the exec
/// sockets and the L1 rows served by today's command carry it.
[[nodiscard]] Command DecodeCommand(link::Command type, const void *body);

[[nodiscard]] inline Command DecodeCommand(const link::ExecutionCommand &command) {
  return DecodeCommand(command.command_type(), command.command());
}

[[nodiscard]] core::ProjectionRevisionDTO
DecodeProjectionRevision(const CanonicalValue &value);

[[nodiscard]] core::ErrorDTO DecodeManagerError(const CanonicalValue &value);

[[nodiscard]] CanonicalValue CanonicalCodecValue(const std::string_view bytes,
                                                 const std::string_view label);

[[nodiscard]] core::RequestReplayStatusDTO
DecodeRequestReplayStatus(const CanonicalValue &root,
                          const std::string_view name);

[[nodiscard]] core::SceneProjectionCommitStatusDTO
DecodeSceneProjectionCommitStatus(const CanonicalValue &root,
                                  const std::string_view name);

[[nodiscard]] core::SceneUpdateStatusDTO
DecodeSceneUpdateStatus(const CanonicalValue &value);
} // namespace manyforge::roboplan_backend::host_detail
