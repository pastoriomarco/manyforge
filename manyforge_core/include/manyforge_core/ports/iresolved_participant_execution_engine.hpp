#pragma once

#include <cstdint>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execute_request.hpp>
#include <manyforge_core/types/execution_result.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/gripper.hpp>
#include <manyforge_core/types/kernel_event.hpp>
#include <manyforge_core/types/participant_stop_stage.hpp>
#include <manyforge_core/types/recovery.hpp>
#include <manyforge_core/types/runtime_scale.hpp>
#include <manyforge_core/types/stop_event.hpp>
#include <optional>
#include <string>

namespace manyforge::core {

/// Known terminal effects are necessary for motion-free retirement; an
/// internal consistency failure still requires diagnosis, not acknowledgement.
inline bool is_settled_execution_failure(const ParticipantExecutionFact& fact) {
  return fact.kind == ParticipantExecutionFactKind::kLocalFailure &&
         fact.effect == ParticipantEffectKnowledge::kEffectSettled && fact.error &&
         fact.error->code != to_string(ErrorCode::kInternalError) &&
         fact.error->code != to_string(ErrorCode::kInvariantViolation) &&
         fact.error->code != to_string(ErrorCode::kInvalidStateTransition);
}

/// Exact process-local handoff after the addressed owner has proved either
/// physical containment for one dispatched participant or effect-free
/// cancellation behind the dispatch barrier. `stop_event_id` is
/// the Stop event that started the participant's current stop attempt
/// (`ParticipantStopState::started_by`); the participant records only this
/// identity and MUST NOT issue another Stop.
struct AddressedParticipantStopSettlementRequestDTO final {
  std::uint64_t execution_id{};
  StopEventId stop_event_id{0U};
  /// Carries the exact addressed operation/participant/goal identity in both
  /// cases. For effect-free cancellation it has kNotDispatched disposition,
  /// successful outcome, no evidence items, and is never retained as a
  /// physical Stop-stage attempt.
  ParticipantStopStageResultDTO containment;
  OperationParticipantPayloadKind payload_kind{OperationParticipantPayloadKind::kMotion};
  bool effect_prevented_before_dispatch{};
};

/// Participant recovery evidence returned synchronously to the addressed
/// reducer after it recorded the owner's containment. The participant commits
/// no outcome; the addressed Kernel owns the operation terminal. Repeating the
/// exact request returns the same evidence; a conflicting Stop event id is
/// rejected without changing the participant.
struct AddressedParticipantStopSettlementDTO final {
  std::uint64_t execution_id{};
  StopEventId stop_event_id{0U};
  OperationNumber operation_id;
  OperationParticipantId participant_id;
  ControllerGoalId controller_goal_id;
  KernelRecoveryAssessmentDTO recovery_assessment;
  /// A contained local failure keeps its original cause and cannot acquire
  /// ordinary-Stop retry permission. Absence retains the ordinary Stop path.
  std::optional<ParticipantExecutionFact> terminal_fact{};
};

/// Result of the exact process-local Stop fence at the subordinate dispatch
/// handoff.  This is deliberately smaller than a Stop result: it says only
/// whether the addressed owner prevented the physical effect before dispatch
/// committed, or must continue with the prepared physical Stop cascade.
enum class AddressedParticipantStopFenceDisposition : std::uint8_t {
  kUnknown = 0,
  kEffectPreventedBeforeDispatch,
  kDispatchCommitted,
};

/// Dispatch gates the linearising fence call (1) moved from open to
/// fenced-before-dispatch. Call (2) completes exactly these. A bit set.
enum class AddressedParticipantStopFenceGate : std::uint8_t {
  kNone = 0,
  /// The active prepared session's (or the gripper session's) gate.
  kActiveSession = 1U << 0U,
  /// The pending moving replacement whose source is this execution.
  kPendingReplacement = 1U << 1U,
};

/// Result of fence call (1).
struct AddressedParticipantStopFenceResult final {
  AddressedParticipantStopFenceDisposition disposition{
      AddressedParticipantStopFenceDisposition::kUnknown};
  /// Bit set of `AddressedParticipantStopFenceGate`.
  std::uint8_t closed_gates{};
  /// `kDispatchCommitted` while the committed send has not returned: whether
  /// the goal went out is reported later by the participant
  /// (`KernelEventType::kParticipantDispatchOutcome`); the Stop's settlement
  /// waits for that report.
  bool send_outcome_pending{};

  friend bool operator==(const AddressedParticipantStopFenceResult&,
                         const AddressedParticipantStopFenceResult&) = default;
};

/// Subordinate single-participant execution mechanism used by the addressed
/// Kernel owner. It does not resolve Program roles, select a robot/group, or
/// reserve resources; those responsibilities remain outside this port.
class IResolvedParticipantExecutionEngine {
 public:
  virtual ~IResolvedParticipantExecutionEngine() = default;

  /// Fence call (1), the linearising part (stop state model §3.1 E2/E11).
  /// Called with the addressed owner's state lock held, so it does only:
  /// store the fence execution id (atomic); copy the active and pending
  /// session pointers under the engine's session-pointer leaf lock; move the
  /// dispatch gates from open to fenced-before-dispatch by compare-and-swap.
  /// A gripper does its session-state compare-and-assign under its session
  /// lock (its dispatch gate). Nothing else: no other lock, no wake-up, no
  /// cancellation callback, no process signal, no allocation, no print.
  /// It never issues a backend command or claims containment.
  virtual AddressedParticipantStopFenceResult fence_addressed_participant_stop(
      std::uint64_t execution_id) noexcept {
    (void)execution_id;
    return {};
  }
  /// Fence call (2), after the addressed owner released its locks and before
  /// it publishes the participant's Stop lane index. Made after every call (1)
  /// that named an execution, also when no gate closed (`closed_gates` 0):
  /// it always revokes the lookahead permits, and for the gates call (1)
  /// closed it does the rest of the fence (session and pending state writes
  /// under their own locks, the replacement's stop request, planning and
  /// validation cancels, wake-ups). Never dispatches.
  virtual void complete_addressed_participant_stop_fence(std::uint64_t execution_id,
                                                         std::uint8_t closed_gates) noexcept {
    (void)execution_id;
    (void)closed_gates;
  }
  /// Record the addressed owner's containment for one exact participant
  /// execution after the owner has already contained its dispatched goal or
  /// proved that dispatch never occurred, and return the participant's
  /// recovery evidence. The participant commits no outcome. This
  /// process-local handoff MUST NOT issue another backend Stop command or
  /// publish another Stop certificate.
  virtual Result<AddressedParticipantStopSettlementDTO> settle_addressed_participant_stop(
      const AddressedParticipantStopSettlementRequestDTO& request) {
    (void)request;
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError("addressed_participant_stop_settlement_unavailable",
                  ErrorReason::addressed_participant_stop_settlement_unavailable));
  }
  /// Retires one exact subordinate execution after the addressed Kernel has
  /// already committed an immutable containment certificate. Retirement is
  /// motion-free: it retires the prepared membership and local bookkeeping and
  /// MUST NOT reset the backend, command motion or issue another Stop.
  virtual ResetResultDTO reset_after_certified_containment(
      std::uint64_t execution_id, std::optional<std::uint64_t> expected_epoch = std::nullopt) = 0;
  /// Retires one exact Completed subordinate execution in process-local state.
  /// This method MUST NOT call a controller, vendor transport, execution
  /// backend, or any other physical-effect boundary.
  virtual AcknowledgeCompletedResultDTO acknowledge_completed(
      std::uint64_t execution_id, std::optional<std::uint64_t> expected_epoch = std::nullopt) = 0;

  /// Private single-participant realization for the addressed owner's exact,
  /// generation-fenced runtime-scale contract. The engine validates and
  /// echoes the owner-resolved binding; it never selects or mints identities.
  virtual Result<ResolvedRuntimeScaleAcceptedDTO> set_runtime_scale(
      const ResolvedRuntimeScaleCommandDTO& command) = 0;
  virtual Result<ResolvedRuntimeScaleStatusDTO> runtime_scale_status(
      const OperationNumber& operation_id, const ControlBindingId& control_binding_id) const = 0;
  /// OD-72: the operator's speed setting for this participant's binding,
  /// idle or moving: it overwrites the participant's ramp target (latest
  /// `sequence` wins), which a starting motion reads when it registers its
  /// ramp. Never refused; engines without runtime scaling ignore it. Called
  /// with no addressed-owner lock held.
  virtual void store_runtime_scale_setting(double /*scale*/, std::uint64_t /*sequence*/) {}
  /// Lock-free, non-waiting read of whether the mechanism can scale now. The
  /// addressed owner calls it under its state lock, so it MUST NOT take a lock
  /// shared with backend calls or wait on another thread.
  [[nodiscard]] virtual RuntimeScaleMechanismAvailability runtime_scale_availability()
      const noexcept {
    return RuntimeScaleMechanismAvailability::kAvailable;
  }

  /// Read-only selected target actuation. Existing non-gripper engines retain
  /// their position/motion behavior; the genuine gripper owner supplies its
  /// strictly configured target mode before prepared or Stop work is built.
  virtual GripperActuationKind gripper_actuation_kind(const std::string&) const {
    return GripperActuationKind::kPositionCommanded;
  }
  /// Existing engines retain commanded output; only strict authored targets
  /// may expose the explicit pneumatic none choice.
  virtual GripperOutputMode gripper_output_mode(const std::string&) const {
    return GripperOutputMode::kCommanded;
  }

  virtual GripperCommandResultDTO command_gripper(const GripperCommandRequestDTO& request) = 0;
  virtual Result<void> validate_gripper_command(const GripperCommandRequestDTO& request) const = 0;
  /// An observation: no effect.
  virtual GripperCommandStatusDTO get_gripper_status(const std::string& gripper_id) const = 0;
  /// The owner's step for that target's command: what the engine must do for
  /// it (retire a proven rebuilt owner, store its assessment), then its status.
  virtual GripperCommandStatusDTO AdvanceGripperCommand(const std::string& gripper_id) {
    return get_gripper_status(gripper_id);
  }
  /// Exact command whose old failed owner was replaced; never infers outcome.
  virtual bool rebuilt_gripper_unknown_pending(const std::string&, std::uint64_t,
                                                std::uint64_t) const { return false; }
  /// The addressed owner calls this only after journaling the exact uncertain fact.
  virtual void notify_gripper_owner_loss_recorded(const std::string&, std::uint64_t,
                                                   std::uint64_t) {}
  virtual bool notify_exact_gripper_owner_loss_recorded(const std::string&, std::uint64_t,
                                                        std::uint64_t) { return false; }
  /// Reset the exact subordinate gripper generation without routing through
  /// the motion state machine. Reset is invoked only after the addressed
  /// owner has either observed an ordinary terminal generation or committed
  /// an immutable containment certificate. In the latter case the backend may
  /// already have advanced to a newer idle generation.
  virtual Result<void> reset_gripper(const std::string& gripper_id,
                                     std::uint64_t expected_command_id,
                                     std::uint64_t expected_generation) = 0;

  /// Participant-local Reset after Kernel admission. Physical implementations
  /// preserve their original gripper dispatch.
  virtual Result<void> reset_capability_command(const std::string& target,
                                                std::uint64_t command_id,
                                                std::uint64_t generation) {
    return reset_gripper(target, command_id, generation);
  }

  /// Working phase plus, once the current execution has ended, the
  /// participant fact about how it ended (`ExecutionStatus::fact`). Engines
  /// report facts; the addressed Kernel derives the operation outcome.
  virtual ExecutionStatus get_status() const = 0;
  virtual KernelRecoveryAssessmentDTO get_recovery_assessment() const { return {}; }
  virtual KernelRecoveryActionResultDTO apply_recovery_action(
      const KernelRecoveryActionRequestDTO& request) {
    return KernelRecoveryActionResultDTO{
        request.request_key, request.action, false, get_recovery_assessment(),
        MakeError("recovery_unavailable", ErrorReason::recovery_port_unavailable)};
  }
  /// Retires this participant's ended execution, without motion, Reset or
  /// fault clearance. A refusal changes nothing.
  virtual KernelCloseResultDTO close_execution(const KernelCloseRequestDTO& request) {
    return KernelCloseResultDTO{
        request.request_key, false, get_recovery_assessment(),
        MakeError("recovery_unavailable", ErrorReason::recovery_port_unavailable)};
  }
  virtual SubscriptionHandle subscribe_events(EventCallback callback) = 0;
  virtual void unsubscribe_events(SubscriptionHandle handle) = 0;
};

}  // namespace manyforge::core
