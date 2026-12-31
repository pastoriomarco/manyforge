#pragma once

#include <cstdint>
#include <functional>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/recovery.hpp>
#include <map>
#include <optional>
#include <string>

namespace manyforge::core {

/// Kernel event types
enum class KernelEventType {
  kStateTransition,  // state machine transition
  kPlanStarted,      // planning phase started
  kPlanCompleted,    // planning phase completed
  kCacheHit,         // trajectory found in cache
  kCacheMiss,        // cache lookup returned empty
  kCacheRevalidationFailed,  // cached trajectory failed current validation; re-planned
  kCacheInvalidated, // cached trajectory invalidated
  kValidationStarted,  // validation phase started
  kValidationPassed,   // validation passed
  kValidationFailed,   // validation failed
  kParticipantPrepared,  // immutable participant prepared; no effect dispatched
  // The participant's execution ended; `participant_fact` says how. A fact for
  // the addressed owner, which commits the operation outcome.
  kParticipantSettled,
  kExecuteStarted,     // execution phase started
  kExecuteCompleted,   // execution phase completed
  kStopRequested,      // stop requested
  kStopIssued,         // stop issued to backend
  kRuntimeVelocityScaleChanged,  // runtime velocity scale changed
  kCompletedAcknowledged,  // completed terminal outcome acknowledged
  kFailedValidationAcknowledged,  // retryable validation failure acknowledged
  // Intervention acknowledgement. Emitted when an explicit operator/runtime
  // call clears `kInterventionRequired`. `details` carries `principal_id`
  // and `reason`. `execute()` MUST NOT clear the state implicitly — the
  // boundary is load-bearing for the operator-intervention audit trail.
  kInterventionAcknowledged,
  kErrorRaised,        // error occurred
  kCollisionDetected,  // collision detected during execution
  // Motion-scoped interrupt outcomes.
  // `motion_interrupt_scope_armed` / `motion_interrupt_scope_reaped`
  // surface the binding lifecycle. `motion_interrupt_queued_update_dropped`
  // and `motion_trip_secondary_signal` come from the manager. Arm-time
  // failures emit `kMotionInterruptArmFailed` (kernel-owned, not
  // surfaced by the manager because the kernel decides not to dispatch).
  // `kMotionExecutionOutcomeRecorded` is the terminal record event
  // of a motion execution; details carry the outcome's
  // `terminal_cause`, plus `execution_id`, `move_id`, and any
  // trip-specific identifiers when present.
  kMotionInterruptScopeArmed,
  kMotionInterruptScopeReaped,
  kMotionInterruptArmFailed,
  kMotionInterruptQueuedUpdateDropped,
  kMotionTripSecondarySignal,
  kMotionTripFailed,
  kMotionTripCompleted,
  kMotionExecutionOutcomeRecorded,
  // Recovery authority evidence.
  kRecoveryAssessmentChanged,
  kRecoveryActionAccepted,
  kRecoveryActionRejected,
  // Generation-bound effective runtime collision coverage summary. Emitted
  // once when a controlled-stop monitor window closes; details retain exact
  // attempts/queries/unavailable gaps without creating a new runtime fault.
  kRuntimeCollisionCoverage,
  kContactRuleViolation,
  // The outcome of a committed motion send, reported only to an addressed
  // Stop whose fence found that send still in flight: `details["dispatched"]`
  // is "true" once the session is marked dispatched; otherwise "false", with
  // `participant_fact` the participant's recorded fact (cancelled before
  // dispatch when that Stop came first).
  kParticipantDispatchOutcome,
  // OD-662: a hand-over source awaited by the Kernel (`AwaitMotionReplacementSource`)
  // published its first progress report, or stopped awaiting one without
  // ending. Emitted once per await; the addressed owner's reconcile lane
  // advances the hand-over.
  kReplacementSourceReported,
  // OD-662: the awaited source ended without a report seen: its controller
  // state never confirmed the cut. Emitted instead of the above; wakes the
  // same advance.
  kReplacementSourceEnded,
  // The stored recovery assessment's observation deadline moved, and nothing
  // else of it. Can follow every observation, so it takes no sequence and is
  // not in the flight record.
  kRecoveryObservationExtended,
};

/// Kernel event structure
struct KernelEvent {
  KernelEventType type;
  uint64_t execution_id;
  int64_t timestamp_ns;  // from IClock

  // For kStateTransition
  ExecutionState from_state;
  ExecutionState to_state;

  // For kErrorRaised
  std::optional<ErrorDTO> error;

  // General-purpose structured key-value data
  std::map<std::string, std::string> details;

  /// Monotonic, contiguous dispatch-order sequence assigned by the kernel at
  /// dispatch time (1-based; 0 = not yet dispatched). Consumers use gaps to
  /// detect event loss anywhere in the pipeline. Declared
  /// last so the ubiquitous positional aggregate initializers stay valid.
  uint64_t sequence = 0;

  /// For kParticipantSettled: the participant's fact about the ended execution.
  std::optional<ParticipantExecutionFact> participant_fact = std::nullopt;

  /// Original local-failure proof, captured before dispatching its event.
  /// Current recovery authority is still rechecked by the addressed owner.
  std::optional<MotionRetryEligibilityDTO> retry_eligibility = std::nullopt;
};

/// Event callback type. Must be thread-safe.
using EventCallback = std::function<void(const KernelEvent&)>;

/// Subscription handle for unsubscribing.
struct SubscriptionHandle {
  uint64_t id;
};

}  // namespace manyforge::core
