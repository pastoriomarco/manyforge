#pragma once

// Typed `execution-events.sock` content (execution_events.fbs) for the event
// follower's tests: the state, journal rows and frames the host writes
// (manyforge_roboplan/src/execution_event_stream.hpp), built with the
// schema's generated builders, so the stand-in host sends what the real one
// sends (C13).

#include <flatbuffers/flatbuffers.h>
#include <manyforge_link_schema/execution_events_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <memory>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless::gateway::test_frames {

using Builder = flatbuffers::FlatBufferBuilder;

/// One resident operation (its operation state not listed: null) with its
/// published recovery-assessment revision, if any.
struct Resident {
  std::uint64_t operation_id{};
  std::optional<std::uint64_t> assessment_revision;
};

struct Job {
  std::string job_id;
  link::PlanningJobState state{link::PlanningJobState::planning};
};

/// The facts of one `state`; `resident_total` defaults to the rows' count.
struct StateFacts {
  std::uint64_t change{};
  std::vector<Resident> resident;
  std::vector<Job> jobs;
  std::optional<std::uint64_t> resident_total;
  std::uint64_t health_revision{};
};

template <class T>
flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<T>>> Empty(Builder &fbb) {
  return fbb.CreateVector(static_cast<const flatbuffers::Offset<T> *>(nullptr), 0U);
}

inline flatbuffers::Offset<link::ExecutionEventState> WriteState(Builder &fbb,
                                                                 const StateFacts &facts) {
  std::vector<flatbuffers::Offset<link::ResidentOperation>> rows;
  for (const auto &row : facts.resident) {
    flatbuffers::Offset<link::ResidentRecoveryAssessment> assessment;
    if (row.assessment_revision)
      assessment = link::CreateResidentRecoveryAssessment(
          fbb, *row.assessment_revision, fbb.CreateString("terminal_cleanup_pending"),
          link::RecoveryAssessmentStatus::waiting);
    link::ResidentOperationBuilder resident(fbb);
    resident.add_control_pending(false);
    resident.add_operation_id(row.operation_id);
    if (row.assessment_revision) resident.add_recovery_assessment(assessment);
    rows.push_back(resident.Finish());
  }
  const auto resident = fbb.CreateVector(rows);
  const auto operations = link::CreateOperationTable(
      fbb, facts.change, Empty<link::OperationTableEntry>(fbb), 0U, resident,
      facts.resident_total.value_or(facts.resident.size()));
  std::vector<flatbuffers::Offset<link::PlanningJobStreamRow>> job_rows;
  for (const auto &job : facts.jobs)
    job_rows.push_back(link::CreatePlanningJobStreamRow(fbb, fbb.CreateString(job.job_id),
                                                        link::PickPlaceKind::pick, 3U,
                                                        job.state));
  const auto jobs = fbb.CreateVector(job_rows);
  const auto tcp = Empty<link::ActiveTcpRobot>(fbb);
  const auto losses = Empty<link::CarriedObjectLastLoss>(fbb);
  const auto lost = Empty<link::CarriedObjectLostSignal>(fbb);
  const auto latch = link::CreateCellLatch(fbb, Empty<link::CellLatchCause>(fbb));
  const auto components = Empty<link::ComponentState>(fbb);
  const auto blocks = Empty<link::LinkError>(fbb);
  const auto holds = Empty<link::LinkError>(fbb);
  const auto faults = link::CreateRuntimeFaults(fbb);
  const auto samples = Empty<link::SignalSample>(fbb);
  const auto staging = link::CreateStagingProjection(fbb, facts.health_revision);
  link::ExecutionEventStateBuilder state(fbb);
  state.add_active_tcp_baseline(tcp);
  state.add_carried_object_last_losses(losses);
  state.add_carried_object_lost_signals(lost);
  state.add_cell_latch(latch);
  state.add_component_states(components);
  state.add_execution_blocks(blocks);
  state.add_execution_owner_ready(true);
  state.add_operations(operations);
  state.add_planning_jobs(jobs);
  state.add_rule_holds(holds);
  state.add_runtime_faults(faults);
  state.add_signal_samples(samples);
  state.add_staging_projection(staging);
  return state.Finish();
}

/// One journal row as the host writes it (an active-TCP change).
inline flatbuffers::Offset<link::OperationEvent> WriteEvent(Builder &fbb,
                                                            const std::uint64_t sequence) {
  const auto component = fbb.CreateString("lite6_main");
  const auto payload = link::CreateHistActiveTcpChangeV3(fbb, {}, component);
  const auto wall = fbb.CreateString("wall");
  const auto digest = fbb.CreateString("digest");
  const auto kind = fbb.CreateString("active_tcp_changed");
  link::OperationEventBuilder row(fbb);
  row.add_occurred_at_wall(wall);
  row.add_payload_type(link::HistJournalPayload::active_tcp_changed);
  row.add_payload(payload.Union());
  row.add_payload_digest(digest);
  row.add_record_kind(kind);
  row.add_sequence(sequence);
  return row.Finish();
}

/// The finished frame's bytes.
inline std::string Finish(Builder &fbb, const link::ExecutionEventMessage type,
                          const flatbuffers::Offset<void> message) {
  link::FinishExecutionEventFrameBuffer(fbb, link::CreateExecutionEventFrame(fbb, type, message));
  return {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()};
}

inline std::string HelloFrame(
    const std::uint32_t schema_version = link::catalog::kExecutionEventFrameSchemaVersion) {
  Builder fbb;
  const auto start = fbb.CreateString("00000000000003f9");
  return Finish(fbb, link::ExecutionEventMessage::hello,
                link::CreateHello(fbb, link::Role::execution_host, start, schema_version).Union());
}

inline std::string SnapshotFrame(const std::uint64_t cursor, const StateFacts &facts = {}) {
  Builder fbb;
  const auto state = WriteState(fbb, facts);
  return Finish(fbb, link::ExecutionEventMessage::snapshot,
                link::CreateExecutionEventSnapshotFrame(
                    fbb, cursor, link::ExecutionEventSnapshotReason::subscribed, state)
                    .Union());
}

inline std::string StateFrame(const StateFacts &facts) {
  Builder fbb;
  const auto state = WriteState(fbb, facts);
  return Finish(fbb, link::ExecutionEventMessage::state,
                link::CreateExecutionEventStateFrame(fbb, state).Union());
}

inline std::string EventFrame(const std::uint64_t sequence) {
  Builder fbb;
  const auto row = WriteEvent(fbb, sequence);
  return Finish(fbb, link::ExecutionEventMessage::event,
                link::CreateExecutionEventRowFrame(fbb, row).Union());
}

inline std::string ProgressFrame(const std::uint64_t operation_id) {
  Builder fbb;
  const std::vector<flatbuffers::Offset<link::OperationProgress>> rows{
      link::CreateOperationProgress(fbb, operation_id, 1U, 0.5)};
  return Finish(fbb, link::ExecutionEventMessage::progress,
                link::CreateExecutionEventProgressFrame(fbb, fbb.CreateVector(rows)).Union());
}

inline std::string HeartbeatFrame(const std::uint64_t cursor) {
  Builder fbb;
  return Finish(fbb, link::ExecutionEventMessage::heartbeat,
                link::CreateExecutionEventHeartbeatFrame(fbb, cursor).Union());
}

/// The host's error frame (OD-516 typed LinkError), as ErrorFrame() writes it:
/// the code's own (empty) arm, produced by the Kernel, with its outside text
/// when given and, when `reference_sequence` is nonzero, the reference of the
/// writer's record keeping it whole (OD-547 (1); writer epoch 7). The two
/// codes the tests send: `execution_event_stream_failed` (validation_problem
/// arm) and `execution_event_subscribers_full` (none).
inline std::string ErrorFrame(const std::string_view code, const std::string_view external_text,
                              const bool cut = false,
                              const std::uint64_t reference_sequence = 0U) {
  Builder fbb;
  link::LinkErrorT error;
  error.code = std::string(code);
  if (code == "execution_event_stream_failed")
    error.details.Set(link::ErrorDetailsValidationProblemT{});
  else
    error.details.Set(link::ErrorDetailsNoneT{});
  error.producer = "kernel";
  if (!external_text.empty() || cut) {
    error.external_text = std::make_unique<link::ExternalTextT>();
    error.external_text->text = std::string(external_text);
    error.external_text->cut = cut;
  }
  if (reference_sequence != 0U) {
    error.reference = std::make_unique<link::ErrorReferenceT>();
    error.reference->writer_epoch = 7U;
    error.reference->sequence = reference_sequence;
  }
  const auto packed = link::LinkError::Pack(fbb, &error);
  return Finish(fbb, link::ExecutionEventMessage::error, link::CreateErrorFrame(fbb, packed).Union());
}

}  // namespace manyforge::headless::gateway::test_frames
