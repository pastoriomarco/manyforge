#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <stop_token>
#include <utility>
#include <vector>

#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_core/types/trajectory_dto.hpp>

namespace manyforge::core {

// ---------------------------------------------------------------------------
// Execution port.
//
// ROS-free, transport-independent contract between Core and the mechanism that
// executes one robot participant's trajectories (today a stock JTC through the
// ManyForge JTC adapter; later possibly a direct vendor SDK). It asks only for
// facts such a mechanism can supply and never manufactures facts it does not
// report. Stop, recovery, homing and timeout policy stay in Core.
//
// Binding: one port instance serves one binding epoch. On rebinding
// (controller reactivated, hardware replaced, lane re-bound) the host
// constructs a new instance; there is no in-place rebind.
// ---------------------------------------------------------------------------

/// Increments whenever the controller/hardware binding changes (controller
/// reactivated, hardware replaced, lane re-bound). Every observation carries
/// it; facts from different epochs are never combined.
struct ExecutionBindingEpochTag final {};
using ExecutionBindingEpoch = StrongCounter<ExecutionBindingEpochTag>;

/// The mechanism's own goal identity (FollowJointTrajectory goal UUID on JTC),
/// recorded by the adapter with the goal key at every send. Opaque to Core:
/// used for traceability only, never parsed or compared across mechanisms.
/// May be empty while the goal is pending or after it was rejected (the
/// mechanism has not assigned or reported one): all bytes zero.
struct MechanismGoalId final {
  std::array<std::uint8_t, 16> bytes{};

  [[nodiscard]] bool empty() const noexcept {
    for (const auto byte : bytes) {
      if (byte != 0U) return false;
    }
    return true;
  }
  friend bool operator==(const MechanismGoalId&, const MechanismGoalId&) = default;
};

/// Lowercase hex of a mechanism goal id, for diagnostics only (logs, error
/// details); never on a time-critical path.
[[nodiscard]] inline std::string MechanismGoalIdHex(const MechanismGoalId& id) {
  constexpr char kDigits[] = "0123456789abcdef";
  std::string text(32U, '0');
  for (std::size_t index = 0; index < id.bytes.size(); ++index) {
    text[2U * index] = kDigits[id.bytes[index] >> 4U];
    text[2U * index + 1U] = kDigits[id.bytes[index] & 0x0FU];
  }
  return text;
}

/// The adapter's local receipt counter for one sample stream. Bookkeeping
/// only: it cannot reveal messages lost before receipt (`controller_state`
/// carries no producer sequence).
struct ExecutionReceiptCountTag final {};
using ExecutionReceiptCount = StrongCounter<ExecutionReceiptCountTag>;

/// Core's per-goal identity on the port is the Kernel-minted `ControllerGoalId`
/// (`strong_id.hpp`): the operation participant and a generation that advances
/// on every replacement of its goal (Stop ramp, spring-back), so `Replace`
/// always names two distinct goals. Binding identity is deliberately not part
/// of it: every observation carries the binding epoch instead.

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

/// What a command did. `kDispatched` means sent to the mechanism, not
/// accepted or applied: acceptance and effect are observed through
/// `ReadGoal()` / `ReadSample()`. `kEffectUncertain` means the send may or
/// may not have reached the mechanism; Core must treat it as possibly sent.
enum class ExecutionPortDispatch {
  kNotDispatched,
  kDispatched,
  kEffectUncertain,
};

/// Why a goal is replaced (OD-597 D2): a Stop's own trajectory (`kStop`: the
/// lane records the Stop instant and starts a signal recording), a motion
/// takeover (`kMotion`) or a scheduled join (`kBlend`). Only the join
/// publishes the exact controller reply to the dispatch token.
enum class ExecutionReplacementPurpose : std::uint8_t {
  kStop,
  kMotion,
  kBlend,
};

// ---------------------------------------------------------------------------
// Phase 5 seam (S5.1-S5.3): what the owner of a motion's request (the host
// element, P5-H) gives the Kernel's send, acceptance and sample path (P5-K)
// with the motion's dispatch token. Owner of this block: P5-K. Declarations
// only: nothing constructs, reads or calls any of it yet, and every default
// is today's behaviour (no triggers, nothing to confirm).
//
// Not here, on purpose:
// - I/O itself. The robot port asks only for facts the trajectory mechanism
//   supplies (header above); outputs go through each I/O device's one write
//   line in the host (D35), never through this port. `IExecutionPort` is
//   unchanged, so every adapter and fake stays as it is.
// - Late failures (D26, D33, F16, R5). The host stops the then-running motion
//   through the Kernel's existing Stop (`stop_into`, reason
//   `stopped_by_earlier_failure`) and attributes `caused_by` in its own
//   result; no port or token member is needed.
// - [S5.0] The firing rule (on which controller sample a point counts as
//   reached; whether the lag is converted to path time with the applied
//   factor) and the freshness budget of a confirmation sample. Both wait for
//   the S5.0 trigger-resolution and fresh-sample figures; P5-K writes them
//   behind the calls below.
// - [S5.0] A callback at the controller's acceptance of B. Gap effects and
//   A's triggers not yet fired are sent from the host's existing hand-over
//   (`EngineElements::FinishBlend`, `BlendDisposition::kCommitted`) unless the
//   S5.0 commit-instant figure shows that hand-over is too late; only then
//   does P5-K add an acceptance member here.
// ---------------------------------------------------------------------------

/// Triggers per motion (contract §3.3, spec 420 §9.2: at most 8).
inline constexpr std::size_t kExecutionMaxMotionTriggers = 8U;

/// Which point a trigger fired at (contract §4 F14 `point_used`).
enum class ExecutionTriggerPointUsed : std::uint8_t {
  kPoint,
  kIfNotBlendedIn,
  kIfBlendingOut,
  kAtCommit,
  kAtStart,
};

/// One trigger of a goal, resolved by the host before the dispatch
/// (model §2.6; D30, D34; contract §3.3): distance and from-end points turned
/// into path time, the "not blended in" alternative chosen, a from-start point
/// reduced by what the execution already travelled, a point no longer on the
/// fresh trajectory moved to 0 with `kAtStart`. Fired triggers of the
/// execution are not listed.
///
/// Path time is that of the trajectory this goal carries, as the
/// participant's original-path cursor counts it: for a blend the joined
/// trajectory from A's origin (blend-m2m3 `elapsed_path_s` rebase), with B's
/// points that the blend cuts off left out (they fire at the commit, D30 a).
struct ExecutionTriggerPoint final {
  /// Position in the motion node's trigger list (F14-F16 correlation).
  std::uint8_t index{0U};
  ExecutionTriggerPointUsed used{ExecutionTriggerPointUsed::kPoint};
  double path_s{0.0};
  /// D34 `point_if_blending_out`, in the same path time; used once B is
  /// committed. Also the OD-607 (1) send deadline: B is sent no later than
  /// the earliest of these, lag-compensated.
  std::optional<double> blend_out_path_s{};
  /// The output's declared lag (OD-607 (2), `lag_s` >= 0, default 0): the
  /// trigger fires this much before its point (ABB `EquipLag`); a point
  /// closer to the start than the lag fires at the start (F14
  /// `fired_at_start_by_lag`).
  double lag_s{0.0};

  friend bool operator==(const ExecutionTriggerPoint&, const ExecutionTriggerPoint&) = default;
};

/// A goal's triggers, preallocated: read on the participant's sample path
/// without allocation. Ordered by `path_s`, then by `index`.
struct ExecutionTriggerSchedule final {
  std::array<ExecutionTriggerPoint, kExecutionMaxMotionTriggers> points{};
  std::uint8_t count{0U};

  friend bool operator==(const ExecutionTriggerSchedule&, const ExecutionTriggerSchedule&) = default;
};

/// One trigger the participant found due on the controller period (model
/// §2.6 "Who fires them"). The host writes its output on the device's line
/// and emits F14 (before the motion's result, R6).
struct ExecutionTriggerDue final {
  std::uint8_t index{0U};
  ExecutionTriggerPointUsed used{ExecutionTriggerPointUsed::kPoint};
  /// Local monotonic time of the decision (never a controller stamp).
  TimePoint decided_local_ns{0};
  /// The lag was longer than the time from the start to the point.
  bool fired_at_start_by_lag{false};
};

/// The host's per-motion object behind a dispatch token (one per motion
/// request, owned by the host's record of it and shared with the token).
/// Every call: noexcept, bounded, no allocation, I/O, logging, wait or lock
/// other than a leaf lock (OD-603 (7), C4). Defaults: no triggers, nothing to
/// confirm.
class IExecutionMotionEffects {
 public:
  virtual ~IExecutionMotionEffects() = default;

  /// This goal's triggers; null: none. Read at the dispatch; stable for the
  /// token's life.
  [[nodiscard]] virtual const ExecutionTriggerSchedule* Triggers() const noexcept {
    return nullptr;
  }

  /// A blend arm only (D32, D39; OD-603 (4) extension; OD-651): confirm the
  /// armed values, called once by the dispatch port at its last admission
  /// boundary before B is sent (after the scale check, outside the send leaf
  /// lock, before `TryAdmit`). One coherent read of the values the host
  /// keeps (I/O current samples, served Program values as last published,
  /// `interrupt_state` as published): the read is the decision point. A
  /// value that changed and changed back before it passes; a stale, missing
  /// or unknown one fails, whatever is expected. False: no commit; the port
  /// fences the token `kValueChanged` (a Stop or Disarm that won first keeps
  /// its reason) and the host reports `value_changed_too_late` naming the
  /// node of the first item that failed. A value changing after the read
  /// never undoes the blend. Bounded: the I/O layer's one lock, no
  /// allocation, I/O, logging or wait.
  [[nodiscard]] virtual bool ConfirmAtSend() noexcept { return true; }

  /// A trigger found due on this goal's trajectory. Called on the
  /// participant's sample path, at most once per listed trigger.
  virtual void OnTriggerDue(const ExecutionTriggerDue& due) noexcept {
    static_cast<void>(due);
  }

 protected:
  IExecutionMotionEffects() = default;
  IExecutionMotionEffects(const IExecutionMotionEffects&) = default;
  IExecutionMotionEffects& operator=(const IExecutionMotionEffects&) = default;
};

struct ScaleSnapshot final {
  enum class Status { kFactor, kNoPriorFactor, kDeadlineExpired };
  Status status{Status::kNoPriorFactor};
  double factor{};
};

/// Exact one-shot boundary shared by a pending dispatch and its Stop.
class ExecutionDispatchToken final {
 public:
  explicit ExecutionDispatchToken(std::optional<std::uint64_t> execution_id = {},
                                  std::shared_ptr<IExecutionMotionEffects> effects = {}) noexcept
      : execution_id_(execution_id), effects_(std::move(effects)) {}
  [[nodiscard]] std::optional<std::uint64_t> execution_id() const noexcept {
    return execution_id_;
  }
  /// Phase 5: the motion's triggers and armed confirmations; null: none
  /// (every token today). Fixed at construction.
  [[nodiscard]] IExecutionMotionEffects* motion_effects() const noexcept { return effects_.get(); }
  enum class State { kReserved, kFenced, kAdmitted };
  // Sending freezes the input and speed. Only the exact controller reply
  // can commit a blend, and a Stop can still win until that reply arrives.
  enum class BlendDecision { kPending, kAccepted, kRejected, kStopped };
  BlendDecision ObserveBlendResponse(bool accepted) noexcept {
    if (state() != State::kAdmitted) return blend_decision();
    return DecideBlend(accepted ? BlendDecision::kAccepted : BlendDecision::kRejected);
  }
  BlendDecision FenceBlendAcceptance() noexcept {
    return DecideBlend(BlendDecision::kStopped);
  }
  [[nodiscard]] BlendDecision blend_decision() const noexcept {
    return blend_decision_.load(std::memory_order_acquire);
  }
  /// kValueChanged (OD-651): a confirm item missed at the send
  /// (IExecutionMotionEffects::ConfirmAtSend).
  enum class FenceReason { kOther, kDisarmed, kScaleChanged, kStopped, kValueChanged };
  [[nodiscard]] State Fence(FenceReason reason = FenceReason::kOther) noexcept {
    const auto desired = reason == FenceReason::kDisarmed ? Decision::kDisarmed
                       : reason == FenceReason::kStopped ? Decision::kStopped
                       : reason == FenceReason::kScaleChanged ? Decision::kScaleChanged
                       : reason == FenceReason::kValueChanged ? Decision::kValueChanged
                                                              : Decision::kFenced;
    return Decide(Pack(desired));
  }
  /// OD-652: a refusal of the dispatch (a blend: at B's send or the send's
  /// preparation), fenced with its typed reason. The reason wins with the
  /// fence, in the same decision: refusal() names it only when this fence
  /// won the token.
  [[nodiscard]] State Fence(const ErrorReason refusal) noexcept {
    return Decide(Pack(Decision::kFenced, refusal));
  }
  /// The same for a refusal's error: its reason, or a plain fence without one.
  [[nodiscard]] State Fence(const ErrorDTO& refusal) noexcept {
    return refusal.reason.has_value() ? Fence(*refusal.reason) : Fence();
  }
  [[nodiscard]] bool TryAdmit() noexcept {
    auto expected = Pack(Decision::kReserved);
    return state_.compare_exchange_strong(expected, Pack(Decision::kAdmitted),
                                          std::memory_order_acq_rel);
  }
  [[nodiscard]] State state() const noexcept {
    const auto decision = DecisionOf(state_.load(std::memory_order_acquire));
    return decision == Decision::kAdmitted ? State::kAdmitted
         : decision == Decision::kReserved ? State::kReserved : State::kFenced;
  }
  [[nodiscard]] FenceReason fence_reason() const noexcept {
    const auto decision = DecisionOf(state_.load(std::memory_order_acquire));
    return decision == Decision::kDisarmed ? FenceReason::kDisarmed
         : decision == Decision::kStopped ? FenceReason::kStopped
         : decision == Decision::kScaleChanged ? FenceReason::kScaleChanged
         : decision == Decision::kValueChanged ? FenceReason::kValueChanged : FenceReason::kOther;
  }
  /// OD-652: the typed refusal that fenced the token (Fence(ErrorReason));
  /// none for any other fence, or while the token is not fenced.
  [[nodiscard]] std::optional<ErrorReason> refusal() const noexcept {
    const auto packed = state_.load(std::memory_order_acquire);
    if (DecisionOf(packed) != Decision::kFenced || (packed & kHasRefusal) == 0U) return std::nullopt;
    return static_cast<ErrorReason>(packed >> kRefusalShift);
  }
  void Finish(ExecutionPortDispatch result) {
    {
      std::lock_guard lock(completion_mutex_);
      completion_ = result;
    }
    completion_ready_.notify_all();
  }
  [[nodiscard]] std::optional<ExecutionPortDispatch> WaitUntil(
      std::chrono::steady_clock::time_point deadline, std::stop_token cancellation = {}) {
    std::unique_lock lock(completion_mutex_);
    if (!completion_ready_.wait_until(lock, cancellation, deadline, [&] { return completion_.has_value(); }))
      return std::nullopt;
    return completion_;
  }
 private:
  BlendDecision DecideBlend(BlendDecision decision) noexcept {
    auto expected = BlendDecision::kPending;
    return blend_decision_.compare_exchange_strong(expected, decision, std::memory_order_acq_rel)
               ? decision : expected;
  }
  std::atomic<BlendDecision> blend_decision_{BlendDecision::kPending};
  const std::optional<std::uint64_t> execution_id_;
  const std::shared_ptr<IExecutionMotionEffects> effects_;
  // The winning reason must be observable in the same decision as the fence:
  // the decision (low byte) and a refusal's typed reason (OD-652, high half)
  // are one atomic word.
  enum class Decision : std::uint8_t {
    kReserved, kFenced, kAdmitted, kDisarmed, kScaleChanged, kStopped, kValueChanged
  };
  static_assert(sizeof(ErrorReason) <= sizeof(std::uint16_t));
  static constexpr std::uint32_t kHasRefusal = 0x100U;
  static constexpr unsigned kRefusalShift = 16U;
  [[nodiscard]] static constexpr std::uint32_t Pack(const Decision decision) noexcept {
    return static_cast<std::uint32_t>(decision);
  }
  [[nodiscard]] static constexpr std::uint32_t Pack(const Decision decision, const ErrorReason refusal) noexcept {
    return static_cast<std::uint32_t>(decision) | kHasRefusal |
           (static_cast<std::uint32_t>(refusal) << kRefusalShift);
  }
  [[nodiscard]] static constexpr Decision DecisionOf(const std::uint32_t packed) noexcept {
    return static_cast<Decision>(packed & 0xFFU);
  }
  [[nodiscard]] State Decide(const std::uint32_t desired) noexcept {
    auto expected = Pack(Decision::kReserved);
    state_.compare_exchange_strong(expected, desired, std::memory_order_acq_rel);
    return DecisionOf(expected) == Decision::kAdmitted ? State::kAdmitted : State::kFenced;
  }
  std::atomic<std::uint32_t> state_{Pack(Decision::kReserved)};
  std::mutex completion_mutex_;
  std::condition_variable_any completion_ready_;
  std::optional<ExecutionPortDispatch> completion_;
};

/// Why a command was not dispatched. Present only with `kNotDispatched`.
enum class ExecutionPortRefusal {
  /// The named key is not the mechanism's current goal (or is already used).
  kStaleKey,
  /// The input violates the command's contract (shape, timing, range).
  kInvalidInput,
  /// The lane does not support the command (see `ExecutionLaneFactsDTO`).
  kUnsupported,
  /// The controller or hardware is not active/bound.
  kNotReady,
};

struct ExecutionPortCommandResultDTO final {
  ExecutionPortDispatch dispatch{ExecutionPortDispatch::kNotDispatched};
  std::optional<ExecutionPortRefusal> refusal{};
  /// Diagnostic detail for a refusal or an uncertain effect.
  std::optional<ErrorDTO> error{};

  friend bool operator==(const ExecutionPortCommandResultDTO&,
                         const ExecutionPortCommandResultDTO&) = default;
};

/// One replacement's start on the SAME controller clock as its associated
/// source sample. The shifted trajectory's time zero and this stamp are one
/// command; this is neither a local-clock timestamp nor installation proof.
/// EXPERIMENTAL release-timer outcome of one replacement (Core holds before
/// the send through its injected waiter; the port never sleeps).
enum class ExecutionReleaseHold {
  kNone,      // no release timer
  kHeld,      // held until the release instant, then the existing checks ran
  kMissed,    // the instant had already passed: sent at once (timer-free path)
  kDeadline,  // holding would cross an existing deadline: sent at once
};

/// EXPERIMENTAL producer-policy record of one scheduled replacement, present
/// only when a lane experiment flag is set (diagnostics and the release
/// instant). Controller-clock stamps except `release_local_ns`, which is on
/// the local clock of the sample receipts.
struct ExecutionReplacementExperimentDTO final {
  /// Controller update stamp (`controller_state` header) the grid comes from.
  TimePoint source_stamp_ns{0};
  /// Target tick T: the existing whole-period start; the stamp is T, or
  /// T + P/2 with the mid-tick flag.
  TimePoint target_tick_ns{0};
  /// Release timer only: send at T - P/2 - expected latency (receipt-mapped).
  std::optional<TimePoint> release_local_ns{};
  ExecutionReleaseHold release_hold{ExecutionReleaseHold::kNone};
  Duration expected_latency_ns{0};
  Duration start_allowance_ns{0};
  double factor{0.0};
  /// Flags applied to this replacement.
  bool midtick_stamp{false};
  bool v0_payload{false};
  bool spring_back_fast{false};
  bool start_allowance_override{false};

  friend bool operator==(const ExecutionReplacementExperimentDTO&,
                         const ExecutionReplacementExperimentDTO&) = default;
};

struct ExecutionReplacementStartDTO final {
  ExecutionBindingEpoch binding_epoch{0U};
  TimePoint controller_start_stamp_ns{0};
  /// Present only with a lane experiment flag (diagnostics; the port logs it
  /// and sends exactly as without it).
  std::optional<ExecutionReplacementExperimentDTO> experiment{};

  friend bool operator==(const ExecutionReplacementStartDTO&,
                         const ExecutionReplacementStartDTO&) = default;
};

// ---------------------------------------------------------------------------
// Observation
// ---------------------------------------------------------------------------

enum class ExecutionGoalPhase {
  /// Sent, acceptance not yet reported.
  kPending,
  /// Accepted by the mechanism, not yet observed executing.
  kAccepted,
  kExecuting,
  kTerminal,
};

enum class ExecutionGoalResult {
  kSucceeded,
  kAbortedPathTolerance,
  kAbortedGoalTolerance,
  kCanceled,
  kRejected,
  /// Replaced by `ExecutionGoalObservationDTO::preempted_by`. Reported only
  /// when that successor was accepted on the same binding epoch while the
  /// controller stayed active; otherwise the result is `kEndedUnknown`.
  kPreemptedBy,
  /// The goal ended without a reported cause (e.g. controller deactivated,
  /// binding changed); the controller's lifecycle facts decide.
  kEndedUnknown,
};

[[nodiscard]] inline const char* to_string(ExecutionGoalResult result) noexcept {
  switch (result) {
    case ExecutionGoalResult::kSucceeded:
      return "succeeded";
    case ExecutionGoalResult::kAbortedPathTolerance:
      return "aborted_path_tolerance";
    case ExecutionGoalResult::kAbortedGoalTolerance:
      return "aborted_goal_tolerance";
    case ExecutionGoalResult::kCanceled:
      return "canceled";
    case ExecutionGoalResult::kRejected:
      return "rejected";
    case ExecutionGoalResult::kPreemptedBy:
      return "preempted_by";
    case ExecutionGoalResult::kEndedUnknown:
      return "ended_unknown";
  }
  return "unknown";
}

/// One action-feedback message of one goal (FollowJointTrajectory feedback
/// on JTC). Unlike `ExecutionControllerSampleDTO` it is attributed to its goal
/// by the mechanism itself. Every joint vector follows
/// `ReadLaneFacts().joint_names`.
struct ExecutionGoalFeedbackDTO final {
  /// Mechanism clock; never compared with local stamps.
  TimePoint source_stamp_ns{0};
  /// Local monotonic receipt time.
  TimePoint local_receipt_stamp_ns{0};
  /// Path time since the start of this goal's trajectory.
  double cursor_s{0.0};
  /// Desired state of this goal's trajectory at the cursor.
  std::vector<double> desired_positions_rad;
  std::vector<double> desired_velocities_rad_s;
  std::vector<double> desired_accelerations_rad_s2;
  /// Actual positions as reported with the feedback.
  std::vector<double> actual_positions_rad;

  friend bool operator==(const ExecutionGoalFeedbackDTO&,
                         const ExecutionGoalFeedbackDTO&) = default;
};

/// Goal records each adapter keeps: two, the active goal and its
/// predecessor (so `kPreemptedBy` stays readable during a Stop replacement).
/// It bounds the facts kept, not the number of motions. When a new goal
/// arrives the oldest finished record is dropped; if both records are still
/// unfinished the new goal is refused with `kNotReady` (never a silent drop). Ownership:
/// Core is the authority against replay across goals and operations (it mints
/// every controller goal id uniquely and never reuses one); the mechanism
/// accepts commands only for its current active or pending key and refuses any
/// other key as stale, without history and without ordering opaque ids. A
/// dropped record reads as `nullopt`; Core reads a goal's terminal result
/// before submitting the next goal.
inline constexpr std::size_t kExecutionGoalRecordCapacity = 2;

/// Goal-scoped facts for one key.
struct ExecutionGoalObservationDTO final {
  ControllerGoalId key;
  MechanismGoalId mechanism_goal_id{};
  /// Binding epoch the goal was sent on.
  ExecutionBindingEpoch binding_epoch{0U};
  ExecutionGoalPhase phase{ExecutionGoalPhase::kPending};
  /// Set only in `kTerminal`.
  std::optional<ExecutionGoalResult> result{};
  /// Set only with `ExecutionGoalResult::kPreemptedBy`.
  std::optional<ControllerGoalId> preempted_by{};
  /// The controller's own non-empty result text (JTC `error_string`), at most
  /// 512 bytes cut on a UTF-8 boundary. Set only in `kTerminal`.
  std::optional<std::string> controller_error_text{};
  /// Local monotonic time at which the acceptance was received.
  std::optional<TimePoint> accepted_stamp_ns{};
  /// Latest action feedback of this goal; absent before the first one.
  std::optional<ExecutionGoalFeedbackDTO> latest_feedback{};
  /// Local monotonic receipt time of the terminal result (every result,
  /// including `kCanceled`). Set only in `kTerminal`.
  std::optional<TimePoint> terminal_local_receipt_stamp{};
  /// Local monotonic time at which the cancel was sent to the mechanism
  /// (absent while a cancel on a pending goal is only latched).
  std::optional<TimePoint> cancel_sent_local_stamp{};
  /// Local monotonic receipt time of the mechanism's POSITIVE acknowledgement
  /// of this exact cancel (for JTC: an accepted cancel response for this
  /// goal's UUID). A negative or ambiguous cancel response never sets it; the
  /// cancel then stays uncertain and Core's Stop deadline decides. An
  /// acknowledgement is neither the terminal result nor the hard-stop finish.
  std::optional<TimePoint> cancel_ack_local_receipt_stamp{};

  friend bool operator==(const ExecutionGoalObservationDTO&,
                         const ExecutionGoalObservationDTO&) = default;
};

/// One controller-wide sample (JTC `controller_state`).
///
/// It is not assigned to any goal. Core associates it with a goal only by
/// evidence (the goal's own action feedback, or the observed switch of the
/// cursor to the new trajectory); a stamp after acceptance is not sufficient.
/// Every joint vector follows `ReadLaneFacts().joint_names` (the
/// binding's controller joint order), independent of any submitted trajectory.
///
/// Cancel association (Core's hard-stop finish): a sample counts for
/// a cancel only if its local receipt is ordered after the cancel was sent
/// (`cancel_sent_local_stamp`) AND it shows the controller actually switching
/// to its cancel trajectory (cursor restarting, or the reference jumping to
/// the cancel trajectory's start). The switch may precede the receipt of the
/// cancel acknowledgement or result. An old zero sample, or a trajectory frozen
/// at factor 0, never counts. The hard stop is finished when the cancel's
/// associated braking reference reaches zero velocity, or when the
/// controller reports an applied factor of 0 and has positively acknowledged
/// this cancel (its cancel trajectory cannot advance at factor 0; installing it
/// may still step the commanded position once to the cancel trajectory's start,
/// e.g. the measured position). Neither is physical-rest or loop-consumption
/// evidence; otherwise Core's Stop deadline decides. Local receipt ordering and the same
/// controller's source stamps may be used together; controller source stamps
/// are never compared with local clocks. The exact rule is fixed by the
/// characterization of concrete callback orders.
struct ExecutionControllerSampleDTO final {
  /// Controller clock. Orders samples of one controller only; never compared
  /// with local stamps or with another machine's clock.
  TimePoint source_stamp_ns{0};
  /// Local monotonic receipt time.
  TimePoint local_receipt_stamp_ns{0};
  ExecutionReceiptCount local_receipt_count{0U};
  ExecutionBindingEpoch binding_epoch{0U};
  /// Path time since the start of the currently sampled trajectory. Restarts
  /// at every replacement and at hold; Core maps it back to the original path.
  double cursor_s{0.0};
  /// Speed factor as reported applied by the controller; absent when the
  /// controller does not report one. Published is not applied.
  std::optional<double> applied_factor{};
  /// Commanded reference; derivatives in path-time units at the applied factor.
  std::vector<double> reference_positions_rad;
  std::vector<double> reference_velocities_rad_s;
  std::vector<double> reference_accelerations_rad_s2;
  /// Last written command (`output`). Velocities are absent on position-only
  /// lanes.
  std::vector<double> command_positions_rad;
  std::optional<std::vector<double>> command_velocities_rad_s{};
  /// Hardware state. Velocities only where the hardware exports them.
  std::vector<double> measured_positions_rad;
  std::optional<std::vector<double>> measured_velocities_rad_s{};
  /// Position error as reported by the controller.
  std::vector<double> error_positions_rad;

  friend bool operator==(const ExecutionControllerSampleDTO&,
                         const ExecutionControllerSampleDTO&) = default;
};

struct ExecutionReadinessDTO final {
  bool controller_active{false};
  bool controller_bound{false};
  bool hardware_active{false};
  ExecutionBindingEpoch binding_epoch{0U};

  friend bool operator==(const ExecutionReadinessDTO&,
                         const ExecutionReadinessDTO&) = default;
};

/// Controller timing since the previous `ReadTiming()`. Best-effort:
/// every field is absent when the mechanism did not report it. Telemetry loss
/// (stamp gaps) is distinct from controller lateness (periodicity).
struct ExecutionTimingDTO final {
  ExecutionBindingEpoch binding_epoch{0U};
  /// Controller-manager periodicity statistics.
  std::optional<double> period_mean_s{};
  std::optional<double> period_min_s{};
  std::optional<double> period_max_s{};
  std::optional<double> period_stddev_s{};
  /// Largest gap between consecutive `controller_state` source stamps.
  std::optional<double> max_state_stamp_gap_s{};
  /// Samples received in the window (local receipt counter delta).
  std::optional<std::uint64_t> received_samples{};

  friend bool operator==(const ExecutionTimingDTO&, const ExecutionTimingDTO&) = default;
};

/// How `Cancel` brings the mechanism to rest (JTC
/// `decelerate_on_cancel` on every lane is `kDecelerate`).
enum class ExecutionCancelSemantics {
  kDecelerate,
  kHold,
};

/// Whether the lane's controller keeps goal tolerances. Every ros2_control
/// lane (Mock, Isaac, Real) keeps them: its per-joint `goal` constraint is the
/// lane's arrival tolerance, so a succeeded goal finished within it
/// (`robot_at_target`). `kErased` sends -1 for every joint on each goal.
enum class ExecutionGoalTolerancePolicy {
  kErased,
  kKept,
};

/// EXPERIMENTAL independent opt-ins for scheduled replacements (stock JTC 6.10
/// A/B tests), all default off; set only from the Mock lane's environment.
struct ExecutionReplacementExperimentFlagsDTO final {
  /// `MANYFORGE_EXPERIMENTAL_RELEASE_TIMER`: hold until T - P/2 - latency.
  bool release_timer{false};
  /// `MANYFORGE_EXPERIMENTAL_MIDTICK_STAMP`: stamp T + P/2, D for that stamp.
  bool midtick_stamp{false};
  /// `MANYFORGE_EXPERIMENTAL_V0_PAYLOAD`: no negative-time prefix; the first
  /// point at 0 holds the planned state at the stamp.
  bool v0_payload{false};
  /// `MANYFORGE_EXPERIMENTAL_SCHEDULED_SPRING_BACK_FAST`: spring_back_fast as
  /// a scheduled V0 replacement instead of a zero-stamp one.
  bool scheduled_spring_back_fast{false};
  /// `MANYFORGE_EXPERIMENTAL_RELEASE_TIMER_LATENCY_MS`: send to callback
  /// completion plus `controller_state` transport (the receipt mapping's bias).
  double expected_latency_s{0.0015};
  /// Diagnostic only: the effective allowance remains the Stop config's value.
  bool start_allowance_override{false};

  [[nodiscard]] bool any() const {
    return release_timer || midtick_stamp || v0_payload || scheduled_spring_back_fast ||
           start_allowance_override;
  }
  friend bool operator==(const ExecutionReplacementExperimentFlagsDTO&,
                         const ExecutionReplacementExperimentFlagsDTO&) = default;
};

/// Static facts of the bound lane; fixed per binding epoch.
struct ExecutionLaneFactsDTO final {
  /// The binding's controller joint order. Sample vectors follow it;
  /// submitted trajectories use the same joint set (the adapter maps by name).
  std::vector<std::string> joint_names;
  bool supports_scale{false};
  bool has_measured_velocity{false};
  ExecutionCancelSemantics cancel_semantics{ExecutionCancelSemantics::kDecelerate};
  /// Nominal action-feedback and `controller_state` rates.
  double feedback_rate_hz{0.0};
  double state_rate_hz{0.0};
  /// Nominal controller-manager update rate; Core publishes the speed ramp at
  /// this rate.
  double controller_update_rate_hz{0.0};
  ExecutionGoalTolerancePolicy goal_tolerance_policy{ExecutionGoalTolerancePolicy::kErased};
  /// Qualified binding supports one atomic replacement trajectory/start stamp
  /// command. Unqualified lanes retain their existing immediate replacement.
  bool supports_scheduled_replacement{false};
  /// EXPERIMENTAL, default off; acts only with `supports_scheduled_replacement`.
  ExecutionReplacementExperimentFlagsDTO experiment{};

  friend bool operator==(const ExecutionLaneFactsDTO&,
                         const ExecutionLaneFactsDTO&) = default;
};

// ---------------------------------------------------------------------------
// Port
// ---------------------------------------------------------------------------

/// A scheduled replacement in a port's own send form, built once at
/// preparation so the time-critical send only shifts its point times and
/// transmits it. Built and sent by the same port and used by one send; the
/// caller owns it and retires it off the time-critical path.
class ExecutionPreparedReplacement {
 public:
  virtual ~ExecutionPreparedReplacement() = default;
};

/// The send form of a port without its own: the trajectory itself.
struct ExecutionPreparedTrajectory final : ExecutionPreparedReplacement {
  explicit ExecutionPreparedTrajectory(TrajectoryDTO value) : trajectory(std::move(value)) {}
  TrajectoryDTO trajectory;
};

/// Execution port for one robot participant.
///
/// Non-blocking contract: no call waits on the controller. Commands send and
/// return; reads return the latest received facts. Calls may come from any
/// host thread, including transport callbacks.
class IExecutionPort {
 public:
  virtual ~IExecutionPort() = default;

  /// Start a goal. Waypoint times are path time; positions, velocities and
  /// accelerations are required (Core's sampler fills them). The joint set is
  /// that of `ReadLaneFacts().joint_names`; the adapter maps by name.
  virtual ExecutionPortCommandResultDTO Submit(const ControllerGoalId& key,
                                               const TrajectoryDTO& trajectory,
                                               std::shared_ptr<ExecutionDispatchToken> token = {}) = 0;

  /// Replace the active goal with a trajectory that continues it (soft Stop
  /// ramp, spring-back). Transport-neutral: the trajectory may start with
  /// points at or before the mechanism's current time, so the mechanism keeps
  /// following the original points through the lead-in. ROS realization
  /// (ManyMove's past-point join): Core keeps the original trajectory's past
  /// points with all times shifted by the elapsed time (negative times on the
  /// wire, never clamped), followed by the Stop ramp; the adapter serializes
  /// them faithfully. `kStaleKey` when `active_key` is not the current goal.
  /// Every goal, a Stop's included, gets the lane's goal check (a Stop
  /// trajectory has the same arrival tolerance and `goal_time` as a motion). A cancel-type Stop sends no goal.
  /// `purpose`: a Stop's replacement or a motion takeover.
  virtual ExecutionPortCommandResultDTO Replace(
      const ControllerGoalId& active_key, const ControllerGoalId& next_key,
      const TrajectoryDTO& trajectory, ExecutionReplacementPurpose purpose,
      std::shared_ptr<ExecutionDispatchToken> token = {}) = 0;

  /// Same identity/prefix contract as Replace, with its time-zero anchored to
  /// the named binding's controller clock. Refusal is explicit; silently
  /// falling back to an immediate send would change the chosen curve origin.
  virtual ExecutionPortCommandResultDTO ReplaceScheduled(
      const ControllerGoalId& /*active_key*/, const ControllerGoalId& /*next_key*/,
      const TrajectoryDTO& /*trajectory*/, const ExecutionReplacementStartDTO& /*start*/,
      ExecutionReplacementPurpose /*purpose*/,
      std::shared_ptr<ExecutionDispatchToken> /*token*/ = {}) {
    return {ExecutionPortDispatch::kNotDispatched, ExecutionPortRefusal::kUnsupported,
            std::nullopt};
  }

  /// Builds the send form of a scheduled replacement whose times are on its
  /// joined path's origin. Called at preparation, never on a time-critical
  /// path; never null. An input the send would refuse is refused by that
  /// send, with the same code.
  virtual std::unique_ptr<ExecutionPreparedReplacement> PrepareScheduledReplacement(
      const TrajectoryDTO& trajectory) {
    return std::make_unique<ExecutionPreparedTrajectory>(trajectory);
  }

  /// ReplaceScheduled for a replacement built by this port's
  /// `PrepareScheduledReplacement`: every point time is shifted by
  /// `-origin_s` in place (the caller's join rebase), then sent, with no
  /// per-point allocation. `latest_send_ns` (local clock, `IClock`), when
  /// given, is the caller's send deadline: a port with a transport checks it
  /// immediately before the send and, once passed, refuses `kNotDispatched`
  /// with `motion_replacement_join_origin_expired`, leaving `token` unadmitted.
  /// This default (no transport, no clock) does not check it.
  virtual ExecutionPortCommandResultDTO ReplaceScheduledPrepared(
      const ControllerGoalId& active_key, const ControllerGoalId& next_key,
      ExecutionPreparedReplacement& prepared, const double origin_s,
      const ExecutionReplacementStartDTO& start, std::optional<TimePoint> /*latest_send_ns*/,
      ExecutionReplacementPurpose purpose, std::shared_ptr<ExecutionDispatchToken> token = {}) {
    auto& trajectory = static_cast<ExecutionPreparedTrajectory&>(prepared).trajectory;
    for (auto& waypoint : trajectory.waypoints) waypoint.time_from_start_s -= origin_s;
    for (auto& milestone : trajectory.cartesian_waypoint_times_s) milestone -= origin_s;
    return ReplaceScheduled(active_key, next_key, trajectory, start, purpose, std::move(token));
  }

  /// The lane's hard stop. The acknowledgement never implies rest: the
  /// finish is decided by Core (see the cancel
  /// association on `ExecutionControllerSampleDTO`). On a goal still pending
  /// (no mechanism handle yet) the mechanism latches the cancel and sends it
  /// on acceptance, returning `kEffectUncertain` meanwhile. If a pending
  /// replacement is rejected, the port transfers its held cancellation to
  /// the restored live predecessor in that binding, even after the caller
  /// finishes. Send outside the response callback. Each goal retains its
  /// own send, acknowledgement and finish evidence. A refused or
  /// unsent cancel is never containment evidence.
  virtual ExecutionPortCommandResultDTO Cancel(
      const ControllerGoalId& key,
      std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max()) = 0;

  /// Publish one speed factor in [0, 1]. Values apply in send order on
  /// one binding epoch; a new epoch starts at the configured initial factor.
  /// The applied factor is read back from `ReadSample()`.
  /// Reserve in the caller's scale authority before releasing its lock. A
  /// later reservation also fences a previously reserved unpublished value.
  virtual std::uint64_t ReserveScaleSequence() noexcept {
    return scale_sequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
  }
  [[nodiscard]] virtual bool IsLatestScaleSequence(std::uint64_t sequence) const noexcept {
    return scale_sequence_.load(std::memory_order_acquire) == sequence;
  }
  virtual ExecutionPortCommandResultDTO SetScale(double value, std::uint64_t sequence) = 0;
  /// After fencing older reservations, wait only for this port's scale leaf
  /// and return the last dispatched or effect-uncertain factor, if any.
  virtual ScaleSnapshot SnapshotScaleAfterFence(std::chrono::steady_clock::time_point deadline) = 0;
  /// Whether the controller currently listens for scale input (a matched
  /// subscriber). Lock-free and non-waiting. nullopt: not observable.
  [[nodiscard]] virtual std::optional<bool> ScaleInputListening() const noexcept {
    return std::nullopt;
  }

 private:
  std::atomic<std::uint64_t> scale_sequence_{0};

 public:

  /// Goal-scoped facts; nullopt for a key never sent through this port or
  /// whose record left the ring (`kExecutionGoalRecordCapacity`).
  virtual std::optional<ExecutionGoalObservationDTO> ReadGoal(
      const ControllerGoalId& key) const = 0;

  /// Latest controller-wide sample; nullopt before the first one on the
  /// current binding.
  virtual std::optional<ExecutionControllerSampleDTO> ReadSample() const = 0;

  virtual ExecutionReadinessDTO ReadReadiness() const = 0;

  /// Timing since the previous call; starts a new window.
  virtual ExecutionTimingDTO ReadTiming() = 0;

  virtual ExecutionLaneFactsDTO ReadLaneFacts() const = 0;
};

}  // namespace manyforge::core
