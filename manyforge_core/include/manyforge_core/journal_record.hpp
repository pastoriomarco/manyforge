#pragma once

#include <cstddef>
#include <cstdint>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/stop_state.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/io_rule_state.hpp>
#include <manyforge_core/types/operation_runtime.hpp>
#include <manyforge_core/types/prepared_operation_diagnostics.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/runtime_scale.hpp>
#include <manyforge_core/types/tcp_entry.hpp>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::core {

/// Places of a Stop-record writer queue beyond its ordinary capacity that only
/// Stop records take (OD-116 (2), C17). One constant for the Kernel journal
/// writer queue and the History writer queue, which records those Stop rows
/// (OD-499 (49), C16).
inline constexpr std::size_t kJournalQueueStopReserve = 194U;

/// `operation_accepted`: the values the acceptance section made.
struct JournalOperationAccepted final {
  OperationIntentDTO intent;
  OperationAcceptedDTO accepted;
  OperationStateDTO state;
};

/// `control_accepted`.
struct JournalControlAccepted final {
  OperationControlRequestDTO request;
  OperationControlAcceptedDTO accepted;
  OperationStateDTO state;
};

/// `state_observed` or `operation_prepared` (the reason decides, as in the row).
struct JournalOperationState final {
  OperationStateDTO state;
  std::optional<RuntimeScaleStatusDTO> scale_status;
  const char* transition_reason{};
  std::vector<PreparedMotionDiagnosticsDTO> prepared_motion_diagnostics;
  bool runtime_scale_observation{};
};

/// `runtime_scale_accepted`.
struct JournalRuntimeScaleAccepted final {
  RuntimeScaleRequestDTO request;
  RuntimeScaleAcceptedDTO accepted;
  OperationStateDTO state;
  RuntimeScaleStatusDTO scale_status;
};

/// `stop_event_accepted` or `stop_event_completed`. Posted as a reference into
/// the Stop event ring; the writer copies the ring record into `record` just
/// before the write.
struct JournalStopEventRow final {
  StopEventId event_id{0U};
  std::uint32_t ring_slot{};
  bool completed{};
  std::shared_ptr<const StopEventRecord> record{};
};

/// `cell_claim_acquired`: one cell-admission claim taking effect.
struct JournalCellClaimAcquired final {
  CellAdmissionClaimDTO claim;
};

/// `cell_claim_released`: one held claim released.
struct JournalCellClaimReleased final {
  CellAdmissionClaimDTO claim;
  CellAdmissionClaimReleaseDTO release;
  std::int64_t released_at_ns{};
};

/// `io_anomaly_recorded` (OD-579 (10)): one merged I/O anomaly record (count
/// plus first occurrence whole, C25), posted by the device's background flush
/// (`post_io_anomaly_recorded`). The error is the record whole; the journal
/// writer gives it the row's identity as its reference. Not an operation row.
struct JournalIoAnomalyRecorded final {
  std::string component_id;
  /// The anomaly's token (`output_overwritten`, `wrong_io_seq_number`,
  /// `output_externally_set`).
  std::string anomaly;
  /// Some anomaly the record holds has the reaction `alarm`.
  bool alarm{};
  ErrorDTO error;
  std::int64_t occurred_at_ns{};
};

enum class DataExchangeOutcome : std::uint8_t { kCompleted, kNotPerformed, kEffectUnknown, kCancelled };
enum class DataExchangeAlarmPriority : std::uint8_t { kLow, kMedium, kHigh, kCritical };

/// One settlement posted by the execution host, including late settlements.
struct JournalDataExchangeCompleted final {
  std::string component;
  std::string operation;
  DataExchangeOutcome outcome{DataExchangeOutcome::kNotPerformed};
  content_identity::CanonicalValue outputs{content_identity::CanonicalValue::Object{}};
  std::optional<ErrorDTO> error;
  content_identity::CanonicalValue error_details{content_identity::CanonicalValue::Object{}};
  std::optional<DataExchangeAlarmPriority> alarm_priority;
  std::optional<ProgramRunNumber> program_run_id;
  std::optional<ProgramNodeExecutionScopeDTO> execution_scope;
  std::int64_t occurred_at_ns{};
  std::int64_t duration_ns{};
};

/// One component that holds or held the cell latched. What happened to it is
/// whole in its own alarm (fault, e-stop, offline) or its failed Stop's event;
/// this names which one.
struct CellLatchRecordCause final {
  std::string component_id;
  CellLatchCauseKind kind{CellLatchCauseKind::kFault};
  /// The fault's or stop's code, or the component state's reason.
  std::optional<std::string> code;

  friend bool operator==(const CellLatchRecordCause&, const CellLatchRecordCause&) = default;
};

/// `cell_latch_changed`: the cell latched, or its latch cleared. One latch
/// episode has exactly these two rows: causes that join it meanwhile are in
/// the second one. An episode starts only with a Stop or during an execution
/// and ends when every component is healthy and idle, so an unsteady cause
/// adds no rows. Not an operation row. Posted, where the latch changes, as a
/// reference to its episode in the Kernel's ring; the writer fills in
/// `causes`, `duration_ns` and `more_causes` just before the write.
struct JournalCellLatchChanged final {
  bool latched{};
  /// While latched: what latched the cell. Cleared: everything that held it.
  std::vector<CellLatchRecordCause> causes{};
  std::int64_t occurred_at_ns{};
  /// Cleared only: how long the cell was latched.
  std::optional<std::int64_t> duration_ns{};
  /// Not 0: more causes were present than listed. An approximate count, not
  /// the number of distinct ones: one cause can count several times, and
  /// causes present at different times are not added up.
  std::uint32_t more_causes{};
  std::uint64_t episode{};
};

/// `active_tcp_changed`: one confirmed Active TCP change, posted by the robot
/// owner after its own lock is released (`post_active_tcp_change`).
using JournalRecordPayload =
    std::variant<JournalOperationAccepted, JournalControlAccepted, JournalOperationState,
                 JournalRuntimeScaleAccepted, JournalStopEventRow, IoRuleStateChangeDTO, JournalCellClaimAcquired,
                 JournalCellClaimReleased, ActiveTcpChangeDTO, JournalIoAnomalyRecorded,
                 JournalDataExchangeCompleted, JournalCellLatchChanged>;

/// One record posted to the journal writer in the section that made the
/// action. Queue order is action order.
struct JournalRecord final {
  JournalRecordPayload payload;
  /// The write kind named by the journal write fault if this record fails.
  const char* write_kind{};
  std::optional<RequestKey> fault_request_key{};
  /// Stop-lane record (Stop rows, Stop captures): a failure is logged with
  /// its row and does not set the journal write fault.
  bool stop_lane{};
  /// The Stop ring slot was overwritten before the copy.
  bool skipped{};
  /// The row identity (OD-547 (4), OD-549 (6)): minted when the record is
  /// queued, in the posting section, from the Kernel's plain counter, so
  /// queue order is sequence order. Unique and increasing across starts (the
  /// counter continues past the journal's stored maximum, BeginStart). A
  /// skipped or failed record leaves a gap. With the Kernel's writer epoch it
  /// is the reference the writer sets on each error of the row that has none
  /// (ResourceAddressedExecutionKernel::write_journal_batch); the row holds
  /// those errors whole.
  std::uint64_t sequence{};
};

/// One record of a batch that was not written.
struct JournalRecordFailure final {
  std::size_t index{};
  ErrorDTO error;
};

struct JournalBatchResult final {
  std::vector<JournalRecordFailure> failures;
};

}  // namespace manyforge::core
