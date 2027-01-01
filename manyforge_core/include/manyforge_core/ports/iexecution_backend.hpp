#pragma once

#include <manyforge_core/execution_progress_publication.hpp>
#include <manyforge_core/observed_robot_state_publication.hpp>
#include <manyforge_core/ports/icontrol_domain_execution_port.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execution_result.hpp>
#include <manyforge_core/types/motion_interrupt.hpp>
#include <manyforge_core/types/prepared_execution.hpp>
#include <manyforge_core/types/runtime_scale.hpp>
#include <manyforge_core/types/trajectory_dto.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <utility>

namespace manyforge::core {

/// A critical internal fault of a dispatched execution (a
/// controller cycle later than the lane margin). A backend reports it by
/// throwing it from the execution handle; the Kernel's critical-fault path issues
/// the lane's hard stop (`stop()`) and ends the motion InterventionRequired
/// with `error`, exactly as for a worker exception after dispatch.
class ExecutionCriticalFault final : public std::runtime_error {
 public:
  explicit ExecutionCriticalFault(ErrorDTO error)
      : std::runtime_error(ErrorJson(error)), error_(std::move(error)) {}
  [[nodiscard]] const ErrorDTO& error() const noexcept { return error_; }

 private:
  ErrorDTO error_;
};

/// Execution backend interface
///
/// Responsibilities:
/// - Execute a time-parameterized joint trajectory
/// - Provide phase feedback for kernel events
/// - Provide stop/reset primitives with bounded kernel semantics
///
/// Threading:
/// - Stop admission MUST be non-blocking from the kernel caller perspective
/// - Reset MUST be prompt during planning/validation cancellation, but may wait
///   for a bounded stop-before-reset sequence while the robot is moving
/// - Stop/Reset MUST be safe to call from a different thread than ExecuteTrajectory
/// - The kernel MUST NOT issue concurrent ExecuteTrajectory calls to the same backend instance
class IExecutionBackend : public IControlDomainExecutionPort {
 public:
  virtual ~IExecutionBackend() = default;

  /// Qualification of the exact bound lane, read without a transport call.
  virtual bool SupportsScheduledReplacement() const noexcept { return false; }

  /// Side-effect-free exact participant preparation. Implementations accept
  /// only the motion_execution payload. execution_id is the owning Kernel's
  /// existing monotonic execution ID.
  /// The backend and that ID owner share a lifetime. Retain current membership
  /// only; preparation never sends a transport command.
  virtual PrepareParticipantResultDTO Prepare(const PreparedOperationParticipantDTO& participant,
                                              std::uint64_t execution_id) = 0;

  /// Owner-authorized retirement after worker, dispatch, Stop and recovery
  /// quiescence. Never stops motion or resets observed state. Old requests must
  /// not reopen retired membership, and stale retirement cannot clear a newer
  /// execution. Failure retains membership and prevents owner release.
  virtual Result<void> RetirePreparedExecution(std::uint64_t execution_id) = 0;

  /// Returns once no execution is still running and no Stop stage is in
  /// flight (what `RetirePreparedExecution` requires), or on `stop`. No
  /// period: it wakes on the controller's reports, a Stop stage's end and the
  /// binding's loss, which ends the execution (OD-214). The caller holds no
  /// lock (OD-524 (1)).
  virtual void WaitUntilQuiescent(std::stop_token stop) = 0;

  /// Ends every wait on this backend's execution handles now (lock-free; a
  /// waiter re-checks and waits again). The Kernel's worker raises it for a
  /// retirement's stop and a replacement's progress (OD-524 (1)).
  virtual void WakeWaiters() noexcept = 0;

  /// The wake generation a handle waiter reads before its own checks and
  /// passes in `ExecutionWait::seen`: a `WakeWaiters` (or report) after the
  /// read ends that wait (OD-524 (1)).
  [[nodiscard]] virtual WakeGeneration ReadWakeGeneration() const noexcept = 0;

  /// Optional source-fenced takeover on this same execution owner. Unsupported
  /// backends retain ordinary preparation/dispatch behavior unchanged.
  virtual Result<PreparedMotionReplacementSourceDTO> CaptureReplacementSource(
      std::uint64_t /*execution_id*/, std::uint64_t /*execution_generation*/,
      const ControllerGoalId& /*goal*/, const ContentDigest& /*digest*/) const {
    return Result<PreparedMotionReplacementSourceDTO>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// OD-662: whether CaptureReplacementSource's only refusal would be that the
  /// source has no published progress sample yet (it is otherwise capturable).
  [[nodiscard]] virtual bool ReplacementSourceAwaitsReport(
      std::uint64_t /*execution_id*/, std::uint64_t /*execution_generation*/,
      const ControllerGoalId& /*goal*/, const ContentDigest& /*digest*/) const {
    return false;
  }

  /// Owner-fenced host scaling hold, charged to the existing preparation
  /// deadline. Capture remains read-only; Stop freeze remains independently owned.
  virtual Result<void> BeginReplacementPreparationScaleHold(
      const PreparedMotionReplacementSourceDTO&, std::uint64_t,
      std::int64_t, std::stop_token) {
    return Result<void>::Err(ErrorCode::kUnsupportedCapability);
  }
  virtual Result<void> EndReplacementPreparationScaleHold(std::uint64_t) {
    return Result<void>::Ok();
  }

  virtual PrepareParticipantResultDTO PrepareReplacement(
      const PreparedOperationParticipantDTO& participant, std::uint64_t /*candidate_id*/,
      const PreparedMotionReplacementSourceDTO& /*source*/) {
    return MakePrepareParticipantResult(
               participant, PrepareParticipantResultStateDTO::kRejected,
               MakeError(kErrorUnsupportedCapability))
        .value();
  }

  /// The output triggers of the execution just prepared (`Prepare` or
  /// `PrepareReplacement`), before it can be sent.
  virtual void SetMotionTriggers(std::uint64_t /*execution_id*/,
                                 std::shared_ptr<IExecutionMotionEffects> /*effects*/,
                                 const ExecutionTriggerSchedule& /*schedule*/) {}

  /// Called by `DispatchReplacement` with no lock held, after any release
  /// hold and immediately before the goal send. An error cancels the send:
  /// the replacement is not dispatched and reports that error.
  using ReplacementSendRecheck = std::function<std::optional<ErrorDTO>()>;

  /// A Program blend uses the validated joined path and the addressed
  /// send token. Dispatch never waits for a goal response.
  virtual bool BlendDue(const PreparedMotionReplacementSourceDTO&, double) const noexcept {
    return true;
  }
  virtual PreparedMotionReplacementDispatchDTO DispatchBlend(
      const PreparedMotionReplacementSourceDTO&, std::uint64_t,
      const PreparedOperationParticipantDTO&, const ControllerGoalId&, double,
      std::shared_ptr<ExecutionDispatchToken>, const ReplacementSendRecheck&) {
    return {{ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kUnsupported,
             MakeError(kErrorUnsupportedCapability)}, std::nullopt};
  }
  virtual void ApplyBlend(std::uint64_t) {}

  virtual PreparedMotionReplacementDispatchDTO DispatchReplacement(
      const PreparedMotionReplacementSourceDTO& /*source*/, std::uint64_t /*candidate_id*/,
      const PreparedOperationParticipantDTO& /*participant*/,
      const ControllerGoalId& /*successor_goal*/, std::int64_t /*preparation_deadline_ns*/,
      const ReplacementSendRecheck& /*recheck_before_send*/ = {}) {
    return {{ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kUnsupported,
             MakeError(kErrorUnsupportedCapability)},
            std::nullopt};
  }

  virtual Result<PreparedMotionReplacementObservationDTO> ObserveReplacement(
      const PreparedMotionReplacementSourceDTO& /*source*/, std::uint64_t /*candidate_id*/) const {
    return Result<PreparedMotionReplacementObservationDTO>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// The take-over's "prove" step (OD-175 D1): every adoption check that can
  /// fail, under the participant's own locks, with no Kernel lock held. It
  /// changes no ownership; `ApplyReplacement` follows only after the Kernel
  /// decided the hand-over.
  virtual Result<void> ProveReplacement(const PreparedMotionReplacementSourceDTO& /*source*/,
                                        std::uint64_t /*candidate_id*/) {
    return Result<void>::Err(ErrorCode::kUnsupportedCapability);
  }

  /// The take-over's "apply" step (OD-175 D1): the participant's swaps for a
  /// candidate `ProveReplacement` proved and the Kernel then decided. It has
  /// no refusal. Not noexcept: a defect that throws here leaves the Kernel's
  /// close step to run during unwinding.
  virtual void ApplyReplacement(std::uint64_t /*candidate_id*/) {}

  /// The apply-tool-context action of a new (non-replacement) goal, run
  /// by the Kernel before the motion counts as running and before `Dispatch`:
  /// the lane sends the robot's TCP and payload for this motion when they
  /// differ and waits until the robot has settled. An error refuses the
  /// motion before it is sent. Default: nothing to apply.
  virtual Result<void> ApplyToolContext(const PreparedOperationParticipantDTO& /*participant*/) {
    return Result<void>::Ok();
  }

  /// Dispatch one already-prepared participant under the Kernel-minted goal.
  /// Exact repetition returns the same goal-bound handle and never sends a
  /// second transport command.
  virtual ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& participant,
                                   const ControllerGoalId& controller_goal_id) = 0;

  /// Execute a trajectory
  ///
  /// @param trajectory The trajectory to execute
  /// @return ExecutionHandle for tracking the execution
  virtual ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) = 0;

  /// Synchronize the backend-owned planning scene from the authoritative
  /// observed execution state before planning.
  ///
  /// Native/offline execution backends may treat this as a no-op.
  /// Real/observed controller-backed adapters use it as the hard gate between
  /// measured robot state and planning: if a fresh complete observed state
  /// cannot be obtained, planning must not proceed from stale authored or
  /// commanded state. Command-authoritative simulation profiles instead
  /// synchronize their backend-authored state under their deployment
  /// contract; controller feedback remains conformance evidence there.
  virtual Result<void> sync_observed_state_before_planning() = 0;

  /// Stop the current execution
  ///
  /// If no execution is in flight, returns accepted=false with invalid_request.
  ///
  /// @return StopResultDTO indicating whether stop was accepted
  virtual StopResultDTO stop() = 0;

  /// Reset the execution backend
  ///
  /// @return ResetResultDTO indicating whether reset was accepted
  virtual ResetResultDTO reset() = 0;

  /// Return the latest observer-safe backend snapshot.
  ///
  /// This is intentionally part of the execution backend contract rather
  /// than an implementation detail: controller-backed adapters must expose
  /// observed/predicted execution state without forcing the kernel or UI to
  /// know which ROS topics/actions produced it.
  virtual ExecutionSnapshot get_execution_snapshot() const = 0;

  /// Dedicated observed-robot-state publication.
  ///
  /// This is deliberately separate from get_execution_snapshot(): lifecycle
  /// state is not robot-state authority. The returned object is backend-owned,
  /// immutable to the kernel, and must outlive every kernel call. A null
  /// result means observed-state-dependent collision/recovery checks fail
  /// closed; production backends are required to override it.
  virtual const ObservedRobotStatePublication* observed_robot_state_publication() const noexcept {
    return nullptr;
  }

  /// Exact prepared execution (zero when none) and first observation sequence
  /// after an owner rebuild.
  virtual std::optional<std::pair<std::uint64_t, std::uint64_t>>
  owner_rebuild_observation() const { return std::nullopt; }
  virtual void record_owner_rebuild_rest(std::uint64_t) noexcept {}
  virtual bool owner_rebuild_unknown_candidate(std::uint64_t, std::uint64_t) const {
    return false;
  }

  /// Dedicated exact trajectory-time cursor publication.
  /// This is distinct from lifecycle progress and observed robot state. A
  /// null result means generation-fenced runtime lookahead is unavailable.
  virtual const ExecutionProgressPublication* execution_progress_publication() const noexcept {
    return nullptr;
  }

  /// Original accepted-trajectory cursor retained at completed Stop.
  /// This bounded local read is scoped to the exact dispatch generation. It
  /// does not renew lookahead liveness or prove settlement/admission. Missing
  /// or uncertain correspondence returns nullopt, never replacement progress.
  virtual std::optional<double> stopped_trajectory_time_s(
      std::uint64_t /*execution_generation*/) const {
    return std::nullopt;
  }

  /// Retire exactly one backend progress generation after the kernel has
  /// disarmed every runtime-lookahead consumer for that execution. Stop,
  /// reset, failure, and authority-loss paths still invalidate eagerly;
  /// this handoff exists so natural completion cannot masquerade as cursor
  /// loss in the backend-result -> kernel-terminal interval.
  virtual void retire_execution_progress_generation(
      std::uint64_t execution_generation) noexcept = 0;

  /// Atomically arbitrate runtime-lookahead stop authority against natural
  /// completion for the exact backend dispatch generation.
  virtual ExecutionProgressHazardClaimResult claim_execution_progress_hazard(
      std::uint64_t execution_generation) noexcept = 0;

  /// The take-over's "decide" step closes the exact generation's hazard
  /// authority (OD-175 D2): false when a claim won first or the generation is
  /// not current. Atomics only, no lock.
  virtual bool close_execution_progress_hazard(std::uint64_t execution_generation) noexcept = 0;

  /// Update the runtime velocity scale used by active execution.
  ///
  /// This is a live control surface, not a trajectory planning
  /// parameter. Implementations SHOULD use an atomic / lock-free store so
  /// discrete trajectory workers can read it cheaply on every tick. A scale
  /// of 0.0 means "hold trajectory time" rather than Stop. Inputs MUST be
  /// finite and clamped to [0, 1]; the kernel validates before forwarding and
  /// implementations should still defend in depth.
  virtual void set_runtime_velocity_scale(double /*scale*/) {
    // Default: no-op. Backends that support runtime velocity scaling override.
  }

  /// OD-72: the same update ordered by the accepted value's process-wide
  /// sequence: a value older than one already applied is superseded (latest
  /// value wins), never an error. Sequence 0 is unordered.
  virtual void apply_runtime_velocity_scale(double scale, std::uint64_t /*sequence*/) {
    set_runtime_velocity_scale(scale);
  }

  /// Observer-safe acknowledgement/application status for the private
  /// mechanism. `supported=false` is the fail-closed default; retained
  /// binding qualification is a separate mandatory admission check.
  virtual RuntimeScaleMechanismStatusDTO runtime_velocity_scale_status() const {
    return RuntimeScaleMechanismStatusDTO{};
  }

  /// Lock-free, non-waiting availability of the mechanism (see
  /// `RuntimeScaleMechanismAvailability`). Backends without a dynamic fact
  /// keep the qualification-only default.
  [[nodiscard]] virtual RuntimeScaleMechanismAvailability runtime_velocity_scale_availability()
      const noexcept {
    return RuntimeScaleMechanismAvailability::kAvailable;
  }

  // ---------------------------------------------------------------
  // Controlled-stop capability surface.
  //
  // The kernel reads this once at arm time to enforce pre-dispatch
  // capability gating on `complete_move_on_signal` scopes. Default
  // returns an empty capability set so backends that have not
  // implemented the controlled-stop contract fail closed: any
  // execute request carrying a move-scoped trip policy is rejected
  // with `motion_interrupt_arm_failed` and reason
  // `stop_mode_not_supported_by_backend`. Backends override once
  // they declare at least one production-qualified stop mode in
  // their capability profile.
  // ---------------------------------------------------------------
  virtual MotionInterruptStopCapabilityDTO get_motion_interrupt_stop_capability() const {
    return MotionInterruptStopCapabilityDTO{};
  }

  // ---------------------------------------------------------------
  // Controlled-stop result surface.
  //
  // Called by the kernel at trip time when a `complete_move_on_signal`
  // latch fires. The backend MUST execute the requested stop mode (or the
  // sole explicitly authorized and qualified recoverable substitution),
  // wait for the controller within the assigned Kernel Stop envelope, and return a
  // `ControlledStopResultDTO` describing what actually happened. The
  // kernel validates exact requested/executed provenance on top of this
  // result and downgrades the outcome to `failed` on any deviation.
  //
  // The default implementation returns `accepted=false` with a
  // `motion_interrupt_backend_stop_failed` error so backends that
  // have not yet implemented the controlled-stop contract fail
  // closed. The capability gate also rejects these
  // backends at arm time when the supported_stop_modes set is empty;
  // this default exists for backends that mistakenly declare a
  // non-empty capability set without overriding this method.
  // ---------------------------------------------------------------
  virtual ControlledStopResultDTO execute_controlled_stop(
      const MotionInterruptStopProfileDTO& /*profile*/) {
    ControlledStopResultDTO result;
    result.accepted = false;
    result.backend_stop_confirmed = false;
    result.error = MakeError(kErrorMotionInterruptBackendStopFailed, ErrorReason::controlled_stop_port_not_implemented);
    return result;
  }

  /// Cancellable controlled-stop variant used by operator interventions.
  ///
  /// The default keeps source compatibility for existing backends. Backends
  /// with bounded waits or replay loops should override this overload and
  /// poll the stop token so a later stop/reset can preempt a soft stop.
  virtual ControlledStopResultDTO execute_controlled_stop(
      const MotionInterruptStopProfileDTO& profile, std::stop_token /*stop_token*/) {
    return execute_controlled_stop(profile);
  }
};

}  // namespace manyforge::core
