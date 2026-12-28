#pragma once

// Typed encoders of the values the host's answers, facts and replies share
// (OD-470 (b), (ax); C5): each writes one schema table from its core DTO
// into the caller's builder (one builder per producing thread), replacing the
// CanonicalValue `*Value` builders of execution_host_responses.hpp.
// Naming: `Write<Table>(builder, dto)` -> `flatbuffers::Offset<link::<Table>>`.
// Owner: S5b W2c (replies); the facts publisher and the engine elements use
// them. Enum members are written from the DTO's own wire token, read against
// the schema's JSON names (one table: the generated descriptors).

#include <manyforge_core/stop_state.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/coordinate_state.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_core/types/runtime_scale.hpp>
#include <manyforge_core/types/tcp_entry.hpp>
#include <manyforge_core/types/operation_runtime.hpp>
#include <manyforge_core/types/program_execution_control.hpp>
#include <manyforge_core/types/recovery.hpp>
#include <manyforge_core/pick_place_planning_owner.hpp>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_core/types/motion_preview.hpp>
#include <manyforge_roboplan/retained_gripper_position_limits.hpp>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/shared_generated.h>
// [C] events and event-stream writers
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/io_activation_rule.hpp>
#include <manyforge_link_schema/execution_events_generated.h>
#include "execution_host_planning_jobs.hpp"
#include <string>
#include <vector>

#include "execution_host_reply.hpp"

#include <flatbuffers/flatbuffers.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace manyforge::roboplan_backend::host_detail::typed_values {

/// `LinkError` (error_details.fbs): the in-memory error (core::ErrorDTO,
/// the generated LinkErrorT) written as it is. `producer` names the error
/// when its own `producer` is empty; both empty: "kernel" (the host's
/// producer on its links, engine_link kExecutionHostReceiver.producer).
[[nodiscard]] flatbuffers::Offset<link::LinkError>
WriteLinkError(flatbuffers::FlatBufferBuilder &fbb, const core::ErrorDTO &error,
               std::string_view producer = "kernel");

/// `OperationState` (shared.fbs), the full form: the participants'
/// `progress` and the operation's `updated_at_ns` present.
[[nodiscard]] flatbuffers::Offset<link::OperationState>
WriteOperationState(flatbuffers::FlatBufferBuilder &fbb, const core::OperationStateDTO &state);

/// The operations-table form (the event stream): without `progress` and
/// `updated_at_ns`.
[[nodiscard]] flatbuffers::Offset<link::OperationState>
WriteOperationTableState(flatbuffers::FlatBufferBuilder &fbb, const core::OperationStateDTO &state);

/// `ProgramExecutionScope` (shared.fbs; ProgramExecutionScopeValue).
[[nodiscard]] flatbuffers::Offset<link::ProgramExecutionScope>
WriteProgramExecutionScope(flatbuffers::FlatBufferBuilder &fbb,
                           const core::ProgramExecutionScopeStateDTO &scope);

/// `ProgramRunHold` (shared.fbs; ProgramRunHoldValue of a present hold).
[[nodiscard]] flatbuffers::Offset<link::ProgramRunHold>
WriteProgramRunHold(flatbuffers::FlatBufferBuilder &fbb, const core::ProgramRunHoldFactsDTO &hold);

/// `RecoveryAssessment` (shared.fbs; RecoveryAssessmentValue).
[[nodiscard]] flatbuffers::Offset<link::RecoveryAssessment>
WriteRecoveryAssessment(flatbuffers::FlatBufferBuilder &fbb,
                        const core::KernelRecoveryAssessmentDTO &assessment);

/// `StopEventStatus` (execution_reply.fbs; StopEventStatusValue, `read_stop`).
[[nodiscard]] flatbuffers::Offset<link::StopEventStatus>
WriteStopEventStatus(flatbuffers::FlatBufferBuilder &fbb, const core::StopEventStatusDTO &status);

/// `StopStatus` (l1_values.fbs; F5's value, a Stop's `stop_status`).
[[nodiscard]] flatbuffers::Offset<link::StopStatus>
WriteStopStatus(flatbuffers::FlatBufferBuilder &fbb, const core::StopEventStatusDTO &status);

/// The execution command sockets' one reply (OD-470 (b), (ax)): `outcome`
/// finished as an `ExecutionReply` (MFXR) in `fbb`, the builder the handler
/// wrote its value into; a refusal as `ExecutionRefusal` with its error typed
/// (WriteLinkError). `api_version` v5 for the cell-admission replies,
/// else v8 (execution_reply.fbs ResponseApiVersion). The bytes stay valid
/// until `fbb` is cleared.
[[nodiscard]] std::span<const std::uint8_t> FinishExecutionReply(flatbuffers::FlatBufferBuilder &fbb,
                                                                 const ReplyOutcome &outcome);

/// The refused command of a cell-admission refusal (its wire name).
[[nodiscard]] link::RefusedCommand RefusedCommandOf(std::string_view command);

/// The schema enum value whose JSON name is `token` (the DTO's wire token);
/// throws std::logic_error for a token the schema does not declare (a
/// defect: the schema and the DTO's token set disagree). The enum's index is
/// looked up once per enum type.
[[nodiscard]] int EnumIndexOf(std::string_view enum_name);
[[nodiscard]] std::int64_t EnumValueAt(int enum_index, std::string_view token);

template <class E>
[[nodiscard]] E EnumOf(const std::string_view enum_name, const std::string_view token) {
  static const int index = EnumIndexOf(enum_name);
  return static_cast<E>(EnumValueAt(index, token));
}

// --- [R] Stop, planning-job and cell-admission writers ---------------------

/// Reserve the caller's covered/stale rows and the writer thread's offsets.
void PrepareStopAccepted(core::StopAcceptedDTO &accepted, std::size_t participants);

/// `StopAccepted` (shared.fbs; StopAcceptedValue).
[[nodiscard]] flatbuffers::Offset<link::StopAccepted> WriteStopAccepted(flatbuffers::FlatBufferBuilder &fbb,
                                                                       const core::StopAcceptedDTO &accepted);

/// `ProgramSelectionAccepted` (shared.fbs; ProgramSelectionAcceptedValue).
[[nodiscard]] flatbuffers::Offset<link::ProgramSelectionAccepted>
WriteProgramSelectionAccepted(flatbuffers::FlatBufferBuilder &fbb,
                              const core::ProgramExecutionSelectionAcceptedDTO &accepted,
                              std::span<const std::string_view> group_ids);

/// `PlanningJob` (shared.fbs, `manyforge.planning_job.v1`): the result only
/// when done, the error only when failed.
[[nodiscard]] flatbuffers::Offset<link::PlanningJob> WritePlanningJob(flatbuffers::FlatBufferBuilder &fbb,
                                                                     const PlanningJobSnapshot &job);

// --- [A] operation and Program writers ---------------------------------------

/// `Pose` (shared.fbs; PoseValue).
[[nodiscard]] flatbuffers::Offset<link::Pose> WritePose(flatbuffers::FlatBufferBuilder &fbb,
                                                        const core::Pose3DTO &pose);

/// `SceneRevision` (shared.fbs; SceneRevisionValue).
[[nodiscard]] flatbuffers::Offset<link::SceneRevision>
WriteSceneRevision(flatbuffers::FlatBufferBuilder &fbb, const core::SceneRevision &revision);

/// `ProjectionRevision` (shared.fbs; ProjectionRevisionValue).
[[nodiscard]] flatbuffers::Offset<link::ProjectionRevision>
WriteProjectionRevision(flatbuffers::FlatBufferBuilder &fbb, const core::ProjectionRevisionDTO &revision);

/// One `ActiveTcpRobot` row (shared.fbs; ActiveTcpBaselineValue's row).
[[nodiscard]] flatbuffers::Offset<link::ActiveTcpRobot>
WriteActiveTcpRobot(flatbuffers::FlatBufferBuilder &fbb, std::string_view component_id,
                    const std::optional<core::TcpEntryReferenceDTO> &entry, std::uint64_t registration_generation,
                    std::uint64_t sequence);

/// `OperationAccepted` (shared.fbs; AcceptedValue, `submit`'s `accepted`).
[[nodiscard]] flatbuffers::Offset<link::OperationAccepted>
WriteOperationAccepted(flatbuffers::FlatBufferBuilder &fbb, const core::OperationAcceptedDTO &accepted);

/// `OperationControlAccepted` (shared.fbs; ControlAcceptedValue).
[[nodiscard]] flatbuffers::Offset<link::OperationControlAccepted>
WriteOperationControlAccepted(flatbuffers::FlatBufferBuilder &fbb, const core::OperationControlAcceptedDTO &accepted);

/// The `RecoveryParticipant` rows (shared.fbs; RecoveryParticipantsValue).
[[nodiscard]] flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::RecoveryParticipant>>>
WriteRecoveryParticipants(flatbuffers::FlatBufferBuilder &fbb,
                          const std::vector<core::OperationRecoveryParticipantDTO> &participants);

/// `RecoveryActionResult` (shared.fbs; RecoveryActionResultValue).
[[nodiscard]] flatbuffers::Offset<link::RecoveryActionResult>
WriteRecoveryActionResult(flatbuffers::FlatBufferBuilder &fbb, const core::KernelRecoveryActionResultDTO &result);

/// `CloseOperationResult` (shared.fbs).
[[nodiscard]] flatbuffers::Offset<link::CloseOperationResult>
WriteCloseOperationResult(flatbuffers::FlatBufferBuilder &fbb, const core::KernelCloseResultDTO &result);

/// `RuntimeScaleControlStatus` (execution_reply.fbs;
/// RuntimeScaleControlStatusValue).
[[nodiscard]] flatbuffers::Offset<link::RuntimeScaleControlStatus>
WriteRuntimeScaleControlStatus(flatbuffers::FlatBufferBuilder &fbb, const core::RuntimeScaleControlStatusDTO &status);

/// `ReadManualHandoverReply` (shared.fbs; ManualHandoverResponseValue).
[[nodiscard]] flatbuffers::Offset<link::ReadManualHandoverReply>
WriteReadManualHandoverReply(flatbuffers::FlatBufferBuilder &fbb,
                             const core::ResolvedManualControlAvailability &availability,
                             std::string_view intent_digest, const core::RequestKey &request_key);

/// `MotionPathPreview` (execution_reply.fbs; MotionPathPreviewValue, whose
/// checks the caller ran first). `diagnostic_reason`: the diagnostic form
/// (clearance violations, schema_version, kind, reason).
[[nodiscard]] flatbuffers::Offset<link::MotionPathPreview>
WriteMotionPathPreview(flatbuffers::FlatBufferBuilder &fbb, const core::MotionPathPreview &path,
                       const core::RuntimeParticipantBindingDTO &binding, const std::string *diagnostic_reason);

/// `MotionPreviewReceipt` (execution_reply.fbs), its shape checked (a
/// crossing shape throws). `receipt_digest` (BATCH-050-ROWS-2 C3): `sha256:`
/// over the written receipt's canonical JSON without that member, read
/// through the generated view (the form Headless checks).
[[nodiscard]] flatbuffers::Offset<link::MotionPreviewReceipt>
WriteMotionPreviewReceipt(flatbuffers::FlatBufferBuilder &fbb, const core::MotionPreviewResultDTO &preview,
                          const core::OperationIntentDTO &intent, std::string_view intent_digest,
                          const core::RuntimeParticipantBindingDTO &binding,
                          flatbuffers::Offset<link::MotionPathPreview> path_preview);

/// `CapabilityCommandPreviewReceipt` (execution_reply.fbs), as
/// WriteMotionPreviewReceipt.
[[nodiscard]] flatbuffers::Offset<link::CapabilityCommandPreviewReceipt>
WriteCapabilityCommandPreviewReceipt(flatbuffers::FlatBufferBuilder &fbb,
                                     const core::CapabilityCommandPreviewResultDTO &preview,
                                     const core::OperationIntentDTO &intent, std::string_view intent_digest,
                                     const std::optional<RetainedGripperPositionLimits> &limits);

/// The target actually rejected by collision checking. Read the full kernel
/// error before its lean link projection removes the joint vectors.
[[nodiscard]] flatbuffers::Offset<link::RejectedPose>
WriteRejectedPose(flatbuffers::FlatBufferBuilder &fbb, const core::ErrorDTO &error,
                  std::optional<std::uint64_t> candidate_index = std::nullopt,
                  std::optional<link::PickCandidateStage> stage = std::nullopt);

/// `PickPlacePlanningResult` (shared.fbs; PickPlacePlanningResultValue).
[[nodiscard]] flatbuffers::Offset<link::PickPlacePlanningResult>
WritePickPlacePlanningResult(flatbuffers::FlatBufferBuilder &fbb, std::string_view sequence_id,
                             core::PickPlaceExecutionKindDTO kind, const core::PickPlacePlanningResultDTO &result);

// --- [B] target, status, component and I/O writers ---------------------------

/// `ExecutionIdentity` (shared.fbs; IdentityValue, schema
/// "manyforge.execution_identity.v3", mode component_lifecycle).
[[nodiscard]] flatbuffers::Offset<link::ExecutionIdentity>
WriteExecutionIdentity(flatbuffers::FlatBufferBuilder &fbb, std::uint64_t active_publication_generation,
                       std::string_view application_start_id, std::string_view cell_id,
                       std::string_view graph_revision, std::string_view retained_bundle_id);

/// `IoSignalObservation` (shared.fbs; IoSignalObservationValue).
[[nodiscard]] flatbuffers::Offset<link::IoSignalObservation>
WriteIoSignalObservation(flatbuffers::FlatBufferBuilder &fbb, const core::IoSignalObservationDTO &observation);
[[nodiscard]] flatbuffers::Offset<link::IoMatchedSample>
WriteIoMatchedSample(flatbuffers::FlatBufferBuilder &fbb, const core::IoSignalSampleDTO &sample);

/// `IoSignalTargetObservation` (shared.fbs; IoSignalResponseValue's
/// `target_observation`, schema "manyforge.target_observation.v3").
[[nodiscard]] flatbuffers::Offset<link::IoSignalTargetObservation>
WriteIoSignalTargetObservation(flatbuffers::FlatBufferBuilder &fbb, std::string_view program_binding_id,
                               std::string_view component_id, std::string_view signal_name,
                               const core::IoSignalObservationDTO &observation);

/// `IoWatchRegistration` (shared.fbs; IoWatchRegistrationValue).
[[nodiscard]] flatbuffers::Offset<link::IoWatchRegistration>
WriteIoWatchRegistration(flatbuffers::FlatBufferBuilder &fbb, const core::IoWatchRegistrationDTO &registration);

/// `IoWatchResult` (execution_reply.fbs; IoWatchResultValue).
[[nodiscard]] flatbuffers::Offset<link::IoWatchResult>
WriteIoWatchResult(flatbuffers::FlatBufferBuilder &fbb, const core::IoWatchResultDTO &result);

/// `IoOutputWriteResult` (shared.fbs; IoOutputWriteResponseValue's `result`).
[[nodiscard]] flatbuffers::Offset<link::IoOutputWriteResult>
WriteIoOutputWriteResult(flatbuffers::FlatBufferBuilder &fbb, core::ActionOutcome outcome,
                         const std::optional<core::ErrorDTO> &error,
                         std::span<const link::IoOutputWriteDetail> details = {});

/// `ComponentStop` (shared.fbs; ComponentStopValue).
[[nodiscard]] flatbuffers::Offset<link::ComponentStop>
WriteComponentStop(flatbuffers::FlatBufferBuilder &fbb, const core::ComponentStop &stop);

/// `RuntimeScaleControlSelector` (shared.fbs; RuntimeScaleControlSelectorValue).
[[nodiscard]] flatbuffers::Offset<link::RuntimeScaleControlSelector>
WriteRuntimeScaleControlSelector(flatbuffers::FlatBufferBuilder &fbb,
                                 const core::RuntimeScaleControlSelectorDTO &selector);

/// `RuntimeScaleControlAccepted` (execution_reply.fbs;
/// RuntimeScaleControlAcceptedValue).
[[nodiscard]] flatbuffers::Offset<link::RuntimeScaleControlAccepted>
WriteRuntimeScaleControlAccepted(flatbuffers::FlatBufferBuilder &fbb,
                                 const core::RuntimeScaleControlAcceptedDTO &accepted);

/// The retained artifacts the targets reply carries, from their canonical
/// form into their schema tables (shared.fbs; the strict schema reader
/// link::schema_json::FromCanonicalValue, so the reply's JSON is the
/// artifact's): a motion or gripper target descriptor, a Stop response.
[[nodiscard]] flatbuffers::Offset<link::ManualControlMotionDescriptor>
WriteMotionDescriptor(flatbuffers::FlatBufferBuilder &fbb, const content_identity::CanonicalValue &descriptor);
[[nodiscard]] flatbuffers::Offset<link::ManualControlGripperDescriptor>
WriteGripperDescriptor(flatbuffers::FlatBufferBuilder &fbb, const content_identity::CanonicalValue &descriptor);
[[nodiscard]] flatbuffers::Offset<link::StopResponse>
WriteStopResponse(flatbuffers::FlatBufferBuilder &fbb, const content_identity::CanonicalValue &response);

/// A `CoordinatePosition` union arm (shared.fbs; CoordinatePositionValue).
struct CoordinateValue final {
  link::CoordinatePosition type{link::CoordinatePosition::NONE};
  flatbuffers::Offset<void> value{};
};
[[nodiscard]] CoordinateValue WriteCoordinatePosition(flatbuffers::FlatBufferBuilder &fbb,
                                                              const core::CoordinatePositionDTO &position);

/// `CellStopAction` (execution_reply.fbs; CellStopActionValue).
[[nodiscard]] flatbuffers::Offset<link::CellStopAction>
WriteCellStopAction(flatbuffers::FlatBufferBuilder &fbb, const core::CellStopActionProjectionDTO &action);

/// A `MotionReference` union arm (shared.fbs; the request form
/// DecodeReference, execution_host_commands.cpp) and its type.
struct MotionReferenceValue final {
  link::MotionReference type{link::MotionReference::NONE};
  flatbuffers::Offset<void> value{};
};
[[nodiscard]] MotionReferenceValue WriteMotionReference(flatbuffers::FlatBufferBuilder &fbb,
                                                        const core::ReferenceDTO &reference);

// --- [C] events and event-stream writers -------------------------------------

/// One `signal_samples` row's inputs (SignalSampleValue): the sample and its
/// descriptor's direction and ownership.
struct SignalSampleRow {
  core::SignalSample sample;
  bool output{};
  bool controller_owned{};
};

/// The component-model facts `read_component_model` (control read), `events`
/// and the event-stream state (state read) carry, read as DTOs first
/// (ExecutionCommandSurface::ReadComponentModel).
struct ComponentModelFacts {
  core::CellLatch cell_latch;
  std::vector<core::ComponentState> component_states;
  std::vector<core::ErrorDTO> rule_holds;
  /// Kernel blocks of no component (internal fault, lost Manager).
  std::vector<core::ErrorDTO> execution_blocks;
  std::vector<SignalSampleRow> signal_samples;
  /// The control read: samples carry `age_ns`; the two id lists are written.
  bool control{};
  std::vector<std::string> required_signal_ids;
  std::vector<std::string> program_motion_component_ids;
};

struct ComponentModelOffsets {
  flatbuffers::Offset<link::CellLatch> cell_latch;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ComponentState>>> component_states;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::LinkError>>> rule_holds;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::LinkError>>> execution_blocks;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::SignalSample>>> signal_samples;
  /// Control read only (else null).
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>> required_signal_ids;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>> program_motion_component_ids;
};

/// The component-model members (ComponentModelFields: CellLatchValue,
/// ComponentStateValue, RuleHoldsValue, SignalSampleValue).
[[nodiscard]] ComponentModelOffsets WriteComponentModel(flatbuffers::FlatBufferBuilder &fbb,
                                                        const ComponentModelFacts &facts);

/// The `runtime_faults` inputs (RuntimeFaultsValue), read from the Kernel.
struct RuntimeFaultFacts {
  std::optional<core::OperationJournalWriteFaultDTO> operation_journal_write_fault;
  std::optional<core::ProgramRunnerContactLossDTO> program_runner_loss;
  std::optional<core::KernelInternalFaultDTO> kernel_internal_fault;
  core::ApplicationStartId application_start_id{};
};

/// `RuntimeFaults` (shared.fbs; RuntimeFaultsValue, ProgramRunnerLossValue).
[[nodiscard]] flatbuffers::Offset<link::RuntimeFaults> WriteRuntimeFaults(flatbuffers::FlatBufferBuilder &fbb,
                                                                          const RuntimeFaultFacts &faults);

struct InterruptRuleOffsets {
  flatbuffers::Offset<link::InterruptRuleCatalog> catalog;
  flatbuffers::Offset<link::InterruptRuleStateBaseline> baseline;
};

/// `interrupt_rule_catalog` and `interrupt_rule_state_baseline`
/// (InterruptRuleEventMetadataFields; both null without a projection). Its
/// checks run before anything is written: a projection they refuse throws
/// with the builder untouched.
[[nodiscard]] InterruptRuleOffsets WriteInterruptRuleFields(
    flatbuffers::FlatBufferBuilder &fbb, const std::optional<core::IoRuleStateProjectionDTO> &projection);

/// `OperationTable` (execution_events.fbs). A resident
/// row whose operation takes more than
/// core::kOperationTableMaximumResidentOperationBytes of the builder is
/// written with a null operation (the bound read over the typed bytes).
[[nodiscard]] flatbuffers::Offset<link::OperationTable> WriteOperationTable(flatbuffers::FlatBufferBuilder &fbb,
                                                                            const core::OperationTableDTO &table);

/// One journal row (`OperationEvent`; OperationEventPageValue's row): its
/// durable payload, stored as canonical JSON, read by the generated reader
/// as the row's typed `payload` (the disk edge). Throws on a payload that is
/// not canonical JSON or not of the schema; the builder is then unusable
/// until Clear().
[[nodiscard]] flatbuffers::Offset<link::OperationEvent> WriteOperationEvent(
    flatbuffers::FlatBufferBuilder &fbb, const core::OperationJournalEventDTO &event);

/// `OperationEventPage` (OperationEventPageValue, schema
/// "manyforge.execution_event_page.v4").
[[nodiscard]] flatbuffers::Offset<link::OperationEventPage> WriteOperationEventPage(
    flatbuffers::FlatBufferBuilder &fbb, const core::OperationJournalEventPageDTO &page);

/// One `operation_progress` row (OperationProgressValue).
struct OperationProgressRow {
  std::uint64_t operation_id{};
  std::uint64_t operation_revision{};
  double progress{};
};

[[nodiscard]] flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::OperationProgress>>>
WriteOperationProgress(flatbuffers::FlatBufferBuilder &fbb, std::span<const OperationProgressRow> rows);

/// `planning_jobs` (PlanningJobsStreamValue): each job's state, never its result.
[[nodiscard]] flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::PlanningJobStreamRow>>>
WritePlanningJobStreamRows(flatbuffers::FlatBufferBuilder &fbb, std::span<const PlanningJobStreamRow> rows);

}  // namespace manyforge::roboplan_backend::host_detail::typed_values
