#pragma once

#include <cstdint>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/interrupt.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::core {

/// Backend-neutral, ROS-free recovery authority records. All types here are
/// immutable value objects: once
/// published they never change; a fact change publishes a new revision.
/// The kernel owns every field; no other layer may synthesize these.

/// Which stop authority produced a certificate.
enum class StopOwnerKind {
  kFaultPreemptWorker,
  kOperatorStopWorker,
  kMotionTripStop,
};

/// Definitive outcome a stop certificate attests.
enum class StopCertificateOutcome {
  kSucceeded,
  kPartial,
  kBackendPreemptFailed,
};

/// Evidence class behind `observed_state_at_rest` on a certificate.
/// `kMeasuredVelocity` means the stop owner's settle wait measured joint
/// velocities below the qualified threshold. `kQualifiedCommandedState` is
/// reserved for explicitly qualified preview-lane authority. Backend stop
/// acknowledgement alone is not at-rest evidence; such certificates use
/// `kUnavailable`.
enum class AtRestEvidence {
  kUnavailable,
  kQualifiedCommandedState,
  kMeasuredVelocity,
};

/// Recovery classification of the current kernel situation.
enum class RecoveryClass {
  kNone,
  kRuntimeCollision,
  kFailedValidation,
  kOrdinaryOperatorStop,
  kUnknownFault,
  /// A Stop the Program's own configuration requested (interrupt rule trip,
  /// carried object lost), settled at its first stage: the Program's
  /// ordinary failure, never an operator hold. Published by the addressed
  /// Kernel only; a participant engine never derives it.
  kOrdinaryProgramStop,
};

/// Shared recovery action identifiers. `reset_cycle` is offer-only:
/// assessments may advertise it and untrusted wire input may contain it, but
/// ApplyRecoveryAction always rejects it because the existing cycle Reset
/// route owns execution.
enum class RecoveryAction {
  kRetryMotionFromCurrentState,
  kAcknowledgeAndContinue,
  kRetryAfterSceneRepair,
  kReplanFromStoppedState,
  /// Offer-only action. ApplyRecoveryAction always rejects this value because
  /// the existing cycle Reset command is its sole execution path.
  kResetCycle,
};

/// Assessment status published to consumers.
enum class RecoveryAssessmentStatus {
  kUnavailable,     ///< No recovery situation or evidence is available.
  kWaiting,         ///< Recovery exists but is not yet admissible.
  kActionRequired,  ///< Explicit operator choice is required.
  kRetryReady,      ///< A non-resetting action is currently admissible.
  kResetRequired,   ///< Only the cycle Reset route can clear this state.
};

/// Automatic retry is narrower than the existing manual recovery actions.
enum class MotionRetryCause {
  kNotEligible,
  kPlanningNoEffect,
  kCollisionStopNominal,
};

enum class MotionRetryEffect {
  kKnownNoEffect,
  kEffectObserved,
  kEffectUncertain,
};

/// Closed Kernel-owned reasons; adapter error text never becomes policy.
enum class MotionRetryIneligibilityReason {
  kNone,
  kNotRetryableState,
  kFailureCauseNotRetryable,
  kDispatchAbsenceUnproven,
  kEffectUncertain,
  kEffectObserved,
  kValidationNotConclusiveCollision,
  kStrongerAuthorityActive,
  kLatchPresent,
  kStopNotSettled,
  kStopNotNominal,
  kStopNotControlled,
  kObservationNotQualified,
  kCollisionNotConclusive,
  kOperationInFlight,
  kProgramScopeRequired,
};

struct MotionRetryEligibilityDTO final {
  bool eligible{false};
  MotionRetryCause cause{MotionRetryCause::kNotEligible};
  MotionRetryEffect effect{MotionRetryEffect::kEffectUncertain};
  MotionRetryIneligibilityReason reason{MotionRetryIneligibilityReason::kNotRetryableState};

  friend bool operator==(const MotionRetryEligibilityDTO&,
                         const MotionRetryEligibilityDTO&) = default;
};

/// Immutable record that a stop authority reached a definitive result.
/// Keyed by (execution_id, stop_owner kind+generation); a late
/// completion from an older owner generation can never overwrite or become
/// authoritative for a newer generation.
struct KernelStopCertificateDTO {
  std::string schema_version = "manyforge.kernel_stop_certificate.v1";
  std::string certificate_id;
  /// Strictly increasing publication counter across all certificates.
  std::uint64_t certificate_revision = 0;
  StopCertificateOutcome completion_result = StopCertificateOutcome::kBackendPreemptFailed;
  StopOwnerKind stop_owner = StopOwnerKind::kOperatorStopWorker;
  std::uint64_t stop_owner_generation = 0;
  std::uint64_t execution_id = 0;
  std::uint64_t control_command_epoch = 0;
  std::string requested_stop_mode;
  std::string executed_stop_mode;
  std::string command_source;
  /// Meaningful for fault-preempt certificates; `kNoneRequired` otherwise.
  InterruptPreemptionResult preemption_result = InterruptPreemptionResult::kNoneRequired;
  bool backend_stop_confirmed = false;
  std::uint64_t observed_state_sequence = 0;
  std::string observed_state_source_id;
  std::int64_t observed_state_source_timestamp_ns = 0;
  std::int64_t observed_state_received_timestamp_ns = 0;
  bool observed_state_fresh = false;
  bool observed_state_at_rest = false;
  AtRestEvidence at_rest_evidence = AtRestEvidence::kUnavailable;
  /// Kernel clock time the definitive result was reached.
  std::int64_t completed_at_ns = 0;
  std::optional<ErrorDTO> terminal_error;
};

/// Minimal observed-state evidence consumed by recovery assessment. The
/// dedicated `ObservedRobotStateSnapshotDTO` publication is the production
/// source; until it exists no provider is wired and every observation-
/// dependent assessment publishes unavailable and rejects fail-closed.
/// Lifecycle `ExecutionSnapshotDTO` freshness MUST NOT be used here.
struct ObservedStateEvidenceDTO {
  std::uint64_t sequence = 0;
  std::int64_t sampled_at_ns = 0;
  std::int64_t freshness_budget_ns = 0;
  bool complete = false;
  bool at_rest = false;
  /// Stable token identifying joint ordering/identity of the source; a
  /// mismatch against the deployment token invalidates the evidence.
  std::string joint_order_token;
  std::string source_identity;
  /// Stable deployment profile carried by the selected publication lane.
  /// Recovery policy evaluates this fact explicitly; source names are never
  /// interpreted as authority.
  std::string authority_profile;
  bool measured_authority = false;
};

/// The only kernel statement of whether recovery is currently admissible.
/// Built from one coherent authority capture under
/// lifecycle ordering; published as an immutable copy under a leaf lock.
struct KernelRecoveryAssessmentDTO {
  std::string schema_version = "manyforge.kernel_recovery_assessment.v2";
  /// Strictly increasing whenever identity, authority, actionability,
  /// status, allowed actions, or reason changes. Equally admissible
  /// observation samples do not churn this revision.
  std::uint64_t assessment_revision = 0;
  std::int64_t assessed_at_ns = 0;
  std::uint64_t control_command_epoch = 0;
  std::uint64_t execution_id = 0;
  ExecutionState execution_state = ExecutionState::kIdle;
  RecoveryClass recovery_class = RecoveryClass::kNone;
  RecoveryAssessmentStatus status = RecoveryAssessmentStatus::kUnavailable;
  std::string source_id;
  std::string policy_id;
  InterruptPreemptionResult preemption_result = InterruptPreemptionResult::kNoneRequired;
  bool stop_owner_active = false;
  /// Every participant of the operation is `StopPhase::kStopped` (K20).
  bool backend_stop_confirmed = false;
  /// The event that started the newest stop attempt; 0 when never stopped.
  std::uint64_t stop_event_id = 0;
  /// Wire token of `StopPhase` over the operation's participants: the
  /// weakest-known phase (`stopping` if any stops, else `failed` if any
  /// failed, else `stopped`); empty when never stopped.
  std::string stop_phase;
  /// Containing stage id of the stopped participant(s); empty when none.
  std::string containing_stage_id;
  /// Observation facts. `observed_state_available=false` until a provider wires
  /// the dedicated publication; freshness/at-rest are then fail-closed.
  bool observed_state_available = false;
  bool observed_state_fresh = false;
  bool observed_state_at_rest = false;
  std::uint64_t observed_state_sequence = 0;
  std::string observed_state_source_id;
  std::string observed_state_authority_profile;
  bool observed_state_measured = false;
  std::int64_t observed_state_valid_until_ns = 0;
  bool stronger_authority_active = false;
  bool retry_admissible = false;
  std::vector<RecoveryAction> allowed_actions;
  /// Stable machine-readable reason for the current status.
  std::string reason_code;
  /// Bounded references to native events / certificate ids backing this
  /// assessment.
  std::vector<std::string> evidence_refs;

  MotionRetryEligibilityDTO retry_eligibility;
  /// General motion-free retirement permission, independent of retry policy.
  bool eligible_close{false};

  friend bool operator==(const KernelRecoveryAssessmentDTO&,
                         const KernelRecoveryAssessmentDTO&) = default;
};

/// Request for the single generation-bound kernel recovery command.
struct KernelRecoveryActionRequestDTO {
  RequestKey request_key;
  RecoveryAction action = RecoveryAction::kRetryMotionFromCurrentState;
  std::string principal_id;
  std::uint64_t expected_assessment_revision = 0;
  std::uint64_t expected_control_command_epoch = 0;
  std::uint64_t expected_execution_id = 0;
  std::string reason;
  /// The addressed owner requires exact captured node scope and effect proof.
  /// False preserves manual recovery continuation.
  bool fresh_motion_attempt{false};

  friend bool operator==(const KernelRecoveryActionRequestDTO&,
                         const KernelRecoveryActionRequestDTO&) = default;
};

/// Result of `ApplyRecoveryAction`. On rejection the kernel state,
/// certificate, stop owner, backend command, and control epoch are unchanged
/// and `resulting_assessment` carries the newest assessment.
struct KernelRecoveryActionResultDTO {
  RequestKey request_key;
  RecoveryAction action = RecoveryAction::kRetryMotionFromCurrentState;
  bool accepted = false;
  KernelRecoveryAssessmentDTO resulting_assessment;
  std::optional<ErrorDTO> error;
};

/// Retires the ownership of an ended execution or operation: no motion, no
/// Reset, no fault clearance. The receiver decides on its current facts.
struct KernelCloseRequestDTO {
  RequestKey request_key;
  std::string principal_id;
  /// Compared exactly when present. Required while the end is unknown
  /// (intervention required), and sent before an automatic retry.
  std::optional<std::uint64_t> expected_assessment_revision;
  std::uint64_t expected_control_command_epoch = 0;
  std::uint64_t expected_execution_id = 0;
  std::string reason;

  friend bool operator==(const KernelCloseRequestDTO&, const KernelCloseRequestDTO&) = default;
};

/// Result of a close. On rejection nothing changed and
/// `resulting_assessment` is the one it was decided on.
struct KernelCloseResultDTO {
  RequestKey request_key;
  bool accepted = false;
  KernelRecoveryAssessmentDTO resulting_assessment;
  std::optional<ErrorDTO> error;
};

const char* recovery_class_name(RecoveryClass recovery_class);
const char* recovery_action_name(RecoveryAction action);
const char* recovery_assessment_status_name(RecoveryAssessmentStatus status);
const char* motion_retry_cause_name(MotionRetryCause cause);
const char* motion_retry_effect_name(MotionRetryEffect effect);
const char* motion_retry_ineligibility_reason_name(MotionRetryIneligibilityReason reason);

}  // namespace manyforge::core
