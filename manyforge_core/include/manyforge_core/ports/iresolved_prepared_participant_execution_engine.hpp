#pragma once

#include <cstdint>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/runtime_participant_stop_readiness.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execute_request.hpp>
#include <manyforge_core/types/gripper.hpp>
#include <manyforge_core/types/io_rule_stop_response.hpp>
#include <manyforge_core/types/motion_interrupt.hpp>
#include <manyforge_core/types/prepared_execution.hpp>
#include <manyforge_core/types/prepared_participant_stop_plan.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_core/types/stop_event.hpp>
#include <memory>
#include <optional>
#include <stop_token>
#include <vector>

namespace manyforge::core {

/// Qualification of the optional join. Standalone preparation succeeded independently.
/// kSourceUnreported: A's own execution (a fresh dispatch, or a path adopted
/// at a blend) has published no progress yet, so the cut cannot be checked
/// yet; not a missed deadline. A preparation reports such a built joined
/// path ready (the arm awaits the report, OD-662); the arm and send checks
/// refuse it.
enum class PreparedJoin { kNone, kReady, kMissedDeadline, kCollision, kUnavailable, kSourceUnreported };
using JoinFailure = link::ErrorDetailsPlanningFailureJoinFailure;
struct PreparedJoinResult final {
  PreparedJoin status{PreparedJoin::kNone};
  std::optional<JoinFailure> failure{};
  /// kUnavailable: the typed refusal of the joined path (the planner's, or
  /// final validation's), when one refused it; its details name the check.
  /// kCollision: the validation's error, whose details name the bodies.
  std::optional<ErrorDTO> error{};
};

namespace detail {
struct MotionResumeIntent;
}

struct ResolvedParticipantStopStageDTO;
struct SpringBackReturnPointDTO;

struct ResolvedPreparedMotionSpringReturnContextDTO final {
  std::shared_ptr<const ResolvedParticipantStopStageDTO> stage;
  std::shared_ptr<const SpringBackReturnPointDTO> point;
  /// Attach computation to this still-owned sent candidate; not a new session.
  std::uint64_t abandoned_preparation_id{};
};

/// Complete owner-issued authority for preparing one motion participant.
///
/// The addressed Kernel mints operation/participant/goal identity and owns the
/// sealed binding, readiness, and ordinary Stop plan. The
/// subordinate motion engine owns planning and validation evidence. Neither
/// side can construct a prepared participant without the other's exact facts.
struct ResolvedPreparedMotionReplacementContextDTO final {
  PreparedMotionReplacementSourceDTO source;
  /// Strictly positive whole preparation budget resolved from cell Deployment.
  /// No implicit reuse of the ordinary planning-only timeout.
  std::int64_t preparation_budget_ns{};
  std::optional<ResolvedPreparedMotionSpringReturnContextDTO> spring_return{};
  /// Optional cap measured from the same preparation start; connector and
  /// validation keep the whole preparation deadline.
  std::optional<std::int64_t> planning_budget_ns{};
  /// OD-603: shared send gate and controller acceptance decision for a
  /// validated join. No takeover budget, scale hold or D9 proof.
  std::shared_ptr<ExecutionDispatchToken> blend_token{};
};

struct ResolvedMotionInterruptScopeActionDTO final {
  MotionInterruptScopeId scope_id;
  InterruptPreemptionAction preemption_action;
  std::optional<StopEscalationStageId> stop_entry_stage_id{};
  std::optional<StopEscalationStageId> success_through_stage_id{};
};

struct ResolvedPreparedMotionExecutionRequestDTO final {
  ExecuteRequestDTO execution_request;
  OperationRevision operation_revision;
  RuntimeParticipantBinding binding;
  RuntimeParticipantStopReadiness stop_readiness;
  std::optional<double> requested_tcp_linear_speed_mps;
  double deployment_maximum_tcp_linear_speed_mps{};
  std::vector<HardStopResourceLimitDTO> retained_default_stop_limits;
  MotionInterruptNodeCategory stop_node_category{MotionInterruptNodeCategory::kGeneric};
  VerifiedParticipantStopPlan ordinary_stop_plan;
  std::optional<VerifiedParticipantStopPlan> fault_stop_plan;
  // Existing owner supplies semantic destinations only, never old dispatch authority.
  std::shared_ptr<const detail::MotionResumeIntent> continuation{};
  std::optional<ResolvedPreparedMotionReplacementContextDTO> replacement{};
  /// Exact sealed actions, supplied by the existing addressed admission owner.
  /// An empty/missing action cannot implicitly authorize a desired trip.
  std::vector<ResolvedMotionInterruptScopeActionDTO> interrupt_scope_actions{};
  std::optional<std::uint64_t> prepared_request_id{};
  /// The host's object for this motion (its output triggers); null: none.
  std::shared_ptr<IExecutionMotionEffects> motion_effects{};
};

enum class ResolvedPreparedMotionExecutionStateDTO : std::uint8_t {
  kPreparing = 0,
  kPrepared,
  kDispatchRequested,
  kDispatched,
  kPreparationFailed,
  kCancelledPreDispatch,
  kColdPrepared,  // sealed computation only; backend Prepare has not run
};

/// Data belonging to the observed physical session. The reserved identity is
/// not addressable until exact physical retirement promotes this product.
struct ResolvedPreparedMotionSpringColdResultDTO final {
  std::uint64_t reserved_execution_id{};
  ResolvedPreparedMotionExecutionStateDTO state{
      ResolvedPreparedMotionExecutionStateDTO::kPreparing};
  std::shared_ptr<const PreparedOperationParticipantDTO> participant;
  std::optional<ErrorDTO> error;
};

/// Observer-safe, process-local preparation state. Large canonical products
/// are retained by shared immutable ownership; this value is never serialized
/// and carries no public authority.
struct ResolvedPreparedMotionExecutionSnapshotDTO final {
  std::uint64_t execution_id{};
  ResolvedPreparedMotionExecutionStateDTO state{
      ResolvedPreparedMotionExecutionStateDTO::kPreparing};
  std::shared_ptr<const PreparedOperationParticipantDTO> participant;
  std::optional<PrepareParticipantResultDTO> backend_prepare_result;
  std::optional<ErrorDTO> error;
  /// Exact trajectory position for last_dispatched_participant;
  /// absent while moving, after an uncertain replacement, or without support.
  /// This is continuation data, not a Stop certificate or dispatch permission.
  std::optional<double> stopped_trajectory_time_s{};
  /// Last verified dispatch.
  /// Shared immutable reference only; no additional product copy or authority.
  std::shared_ptr<const PreparedOperationParticipantDTO> last_dispatched_participant{};
  std::optional<PreparedMotionReplacementObservationDTO> replacement{};
  std::optional<ResolvedPreparedMotionSpringColdResultDTO> spring_cold_result{};
  bool prepared_used{};
};

/// Complete owner-issued authority for preparing one non-trajectory command
/// participant. The prepared participant is already sealed by the addressed
/// Kernel; the private command request is the exact compiled transport input
/// derived from that value and its sealed runtime binding.
struct ResolvedPreparedGripperCommandAuthorityDTO final {
  RuntimeParticipantStopReadiness stop_readiness;
  std::vector<HardStopResourceLimitDTO> retained_default_stop_limits;
  MotionInterruptNodeCategory stop_node_category{MotionInterruptNodeCategory::kGeneric};
  GripperCommandRequestDTO command_request;
};

struct ResolvedPreparedCapabilityCommandExecutionRequestDTO final {
  std::shared_ptr<const PreparedOperationParticipantDTO> participant;
  RuntimeParticipantBinding binding;
  ResolvedPreparedGripperCommandAuthorityDTO authority;

  ResolvedPreparedCapabilityCommandExecutionRequestDTO(
      std::shared_ptr<const PreparedOperationParticipantDTO> supplied_participant,
      RuntimeParticipantBinding supplied_binding, RuntimeParticipantStopReadiness stop_readiness,
      std::vector<HardStopResourceLimitDTO> limits, MotionInterruptNodeCategory category,
      GripperCommandRequestDTO command_request)
      : participant(std::move(supplied_participant)), binding(std::move(supplied_binding)),
        authority(ResolvedPreparedGripperCommandAuthorityDTO{
            std::move(stop_readiness), std::move(limits), category, std::move(command_request)}) {}

  [[nodiscard]] const ResolvedPreparedGripperCommandAuthorityDTO& gripper() const {
    return authority;
  }
};

enum class ResolvedPreparedCapabilityCommandStateDTO : std::uint8_t {
  kPrepared = 0,
  kDispatchRequested,
  kDispatched,
  kDispatchFailed,
  kPreparationFailed,
  kCancelledPreDispatch,
};

/// Observer-safe process-local command preparation state. A dispatched result
/// is retained so exact goal/digest replay never emits a second transport
/// command.
struct ResolvedPreparedCapabilityCommandSnapshotDTO final {
  std::uint64_t preparation_id{};
  ResolvedPreparedCapabilityCommandStateDTO state{
      ResolvedPreparedCapabilityCommandStateDTO::kPreparationFailed};
  std::shared_ptr<const PreparedOperationParticipantDTO> participant;
  std::optional<PrepareParticipantResultDTO> backend_prepare_result;
  std::optional<ControllerGoalId> controller_goal_id;
  std::optional<GripperCommandResultDTO> dispatch_result;
  std::optional<ErrorDTO> error;
};

/// Two-phase subordinate motion engine used by the addressed Kernel's
/// prepared dispatch barrier. Prepare performs planning, validation, and
/// backend Prepare asynchronously but cannot dispatch physical motion.
class IResolvedPreparedParticipantExecutionEngine {
 public:
  virtual ~IResolvedPreparedParticipantExecutionEngine() = default;

  /// Qualification of the exact bound lane, read without a transport call.
  virtual bool SupportsScheduledReplacement() const noexcept { return false; }

  /// OD-603: computation on the preparation pool only. No execution identity,
  /// backend preparation or dispatch. Only robot motion engines support it.
  /// The last argument (OD-671): the predecessor asks B's goal to be
  /// resolved again just before the blend is sent.
  virtual Result<void> PrepareSpeculativeMotion(
      std::uint64_t, ExecuteRequestDTO, std::optional<std::uint64_t>,
      std::optional<SceneRevision>, std::stop_token = {}, double = 0.0, bool = false) {
    return Result<void>::Err(ErrorCode::kUnsupportedCapability);
  }
  virtual PreparedJoinResult JoinedPathStatus(std::uint64_t) const noexcept { return {}; }
  virtual void DiscardSpeculativeMotion(std::optional<std::uint64_t> = std::nullopt) noexcept {}

  virtual Result<std::uint64_t> PrepareMotion(
      ResolvedPreparedMotionExecutionRequestDTO request) = 0;

  virtual Result<ResolvedPreparedMotionExecutionSnapshotDTO> ObservePreparedMotion(
      std::uint64_t execution_id) const = 0;

  /// Release one exact prepared participant after the owner has observed that
  /// it is prepared. Digest disagreement and
  /// repeated or stale identities fail before backend dispatch.
  virtual Result<void> DispatchPreparedMotion(std::uint64_t execution_id,
                                              const ContentDigest& prepared_contract_digest) = 0;

  /// Bounded pre-dispatch cancellation. This requests cancellation of active
  /// planning/validation and releases a waiting prepare barrier; it never calls
  /// a transport Stop primitive and is idempotent for a terminal session.
  virtual Result<void> CancelPreparedMotion(std::uint64_t execution_id) = 0;

  /// Complete cleanup of an exact canceled/known-no-effect candidate, or a
  /// candidate contained by the exact settled source Stop, while
  /// keeping it observable until this call succeeds. Called outside addressed
  /// state; never sends a command or retires a possibly live candidate. Success
  /// proves cleanup only, not NoEffect, and leaves the stopped source resident.
  virtual Result<bool> RetireCancelledPreparedMotion(std::uint64_t /*candidate_id*/) {
    return Result<bool>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// Program Reset only: retire exact unknown successor membership after the
  /// rebuilt owner's qualified rest, without a command or outcome rewrite.
  virtual Result<bool> RetireRebuiltUnknownPreparedMotion(std::uint64_t /*source_id*/,
                                                           std::uint64_t /*candidate_id*/) {
    return Result<bool>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// OD-662: true while the incumbent is otherwise capturable but has no
  /// published progress sample yet (its only capture refusal). The engine then
  /// emits `kReplacementSourceReported` once, at the publication that ends the
  /// wait (or when the source stops awaiting it), or `kReplacementSourceEnded`
  /// when the source ended first. Never blocks.
  virtual bool AwaitMotionReplacementSource(std::uint64_t /*execution_id*/) { return false; }

  /// Read one exact incumbent source without changing preparation or effects.
  virtual Result<PreparedMotionReplacementSourceDTO> CaptureMotionReplacementSource(
      std::uint64_t /*execution_id*/) const {
    return Result<PreparedMotionReplacementSourceDTO>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// The take-over's "prove" step (OD-175 D1), on the incumbent's own motion
  /// worker at its parked safe point only: every adoption check that can
  /// fail, with no Kernel lock held. False means not this worker or not
  /// parked yet; nothing changes in that case. An error refuses the
  /// hand-over (the Kernel's fallback route).
  virtual Result<bool> ProvePreparedMotionReplacement(
      std::uint64_t /*candidate_id*/, const PreparedMotionReplacementSourceDTO& /*source*/) {
    return Result<bool>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// The "decide" step's last check (OD-175 D2), called under the Kernel's
  /// state lock: closes the source generation's collision-claim window with
  /// one compare-and-swap, no lock. False when a claim already won.
  virtual bool CloseMotionReplacementHazard(
      const PreparedMotionReplacementSourceDTO& /*source*/) noexcept {
    return false;
  }

  /// The "apply" step (OD-175 D1), on the same worker after the Kernel
  /// decided the hand-over, with no Kernel lock held: the engine's and the
  /// participant's swaps. No refusal; not noexcept (a defect that throws
  /// leaves the Kernel's close step to run during unwinding).
  virtual void ApplyPreparedMotionReplacement(std::uint64_t /*candidate_id*/) {}

  /// Reuse one cold sealed spring-return candidate only after exact source
  /// Stop/local settlement. `incumbent` is the source participant's stop
  /// outcome of the attempt started by the fallback's Stop event (K11);
  /// its `stop_event_id` replaces the former certificate identity.
  /// Called outside addressed state; may retire the completed source
  /// worker/membership, but never dispatches or resets.
  virtual Result<bool> PrepareColdMotionAfterStop(
      std::uint64_t /*candidate_id*/, const ParticipantStopOutcomeDTO& /*incumbent*/) {
    return Result<bool>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// Side-effect-free preparation of one exact capability-command product.
  /// The returned identity addresses only this retained preparation; no
  /// transport command may be issued before DispatchPreparedCapabilityCommand.
  virtual Result<std::uint64_t> PrepareCapabilityCommand(
      ResolvedPreparedCapabilityCommandExecutionRequestDTO request) = 0;

  virtual Result<ResolvedPreparedCapabilityCommandSnapshotDTO> ObservePreparedCapabilityCommand(
      std::uint64_t preparation_id) const = 0;

  /// Release one exact prepared command under the Kernel-minted goal. Exact
  /// repetition returns the retained dispatch result without a second effect.
  virtual Result<GripperCommandResultDTO> DispatchPreparedCapabilityCommand(
      std::uint64_t preparation_id, const ContentDigest& prepared_contract_digest,
      const ControllerGoalId& controller_goal_id) = 0;

  /// Cancel one command preparation before dispatch. This is idempotent and
  /// cannot call a physical Stop primitive.
  virtual Result<void> CancelPreparedCapabilityCommand(std::uint64_t preparation_id) = 0;
};

}  // namespace manyforge::core
