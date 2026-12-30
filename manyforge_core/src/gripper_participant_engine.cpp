#include <algorithm>
#include <condition_variable>
#include <limits>
#include <manyforge_core/execution_kernel.hpp>
#include <manyforge_core/execution_recovery_support.hpp>
#include <manyforge_core/gripper_participant_engine.hpp>
#include <manyforge_core/prepared_operation_participant_codec.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/error_code_mapping.hpp>
#include <manyforge_core/types/reason_codes.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <stdexcept>
#include <tuple>

#include "prepared_command_session_internal.hpp"

namespace manyforge::core {
namespace {
[[nodiscard]] bool prepared_command_matches_private_request(
    const PreparedOperationParticipantDTO& participant, const RuntimeParticipantBindingDTO& binding,
    const GripperCommandRequestDTO& request, GripperActuationKind actuation, GripperOutputMode output) noexcept {
  const auto* command = std::get_if<PreparedCapabilityCommandDTO>(&participant.payload);
  if (command == nullptr || binding.resources.size() != 1U || !binding.control_path.has_value() ||
      participant.command_target_id != binding.command_target_id) {
    return false;
  }
  const auto& resource = binding.resources.front();
  const auto& value = command->command_value;
  const auto kind = coordinate_kind(value.position);
  const auto target = kind == CoordinateKind::kAngular
                          ? std::get<AngularPositionDTO>(value.position).value_rad
                          : std::get<LinearPositionDTO>(value.position).value_m;
  std::optional<double> effort;
  if (value.max_effort.has_value()) {
    effort = kind == CoordinateKind::kAngular
                 ? std::get<AngularEffortDTO>(*value.max_effort).value_nm
                 : std::get<LinearEffortDTO>(*value.max_effort).value_n;
  }
  double duration = 0.0;
  bool wait_for_duration = false;
  for (const auto& option : command->validated_options) {
    const auto* value_s = std::get_if<double>(&option.value);
    const auto* value_bool = std::get_if<bool>(&option.value);
    if (option.option_id.value() == "command_duration_s" && value_s != nullptr) {
      duration = *value_s;
    } else if (option.option_id.value() == "wait_for_duration" && value_bool != nullptr) {
      wait_for_duration = *value_bool;
    } else {
      return false;
    }
  }
  const bool model_backed = resource.source_joint_name.has_value();
  const auto expected_group = model_backed && binding.model_groups.size() == 1U
                                  ? binding.model_groups.front().compiled_group_name
                                  : std::string{};
  return request.gripper_id == binding.command_target_id.value() &&
         request.group_id == expected_group &&
         request.joint_name == resource.compiled_resource_name &&
         request.target_position == target && request.duration_s == duration &&
         request.wait_for_duration == wait_for_duration &&
         request.part_held == value.part_held && request.max_effort == effort && request.commanded_state == "position" &&
         request.actuation_kind == (kind == CoordinateKind::kAngular ? "angular" : "linear") &&
         request.state_authority == binding.control_path->state_authority_id.value() &&
         request.completion_policy == (actuation == GripperActuationKind::kPneumatic
                                         ? (output == GripperOutputMode::kNone ? "no_output" : "output_delivery")
                                         : "goal_fenced_target_reached") &&
         request.grasp_confirmation_policy == (actuation == GripperActuationKind::kPneumatic
                                                  ? "not_required" : "binding_feedback_required") &&
         request.transport_kind == "resolved_binding" &&
         request.evidence == std::vector<std::string>{"command_terminal"} &&
         request.evidence_state == "required_pending" &&
         request.completion_timeout_s == command->completion_timeout_s;
}
}  // namespace
struct GripperParticipantEngine::PreparedCapabilityCommandSession final
    : detail::PreparedCommandSessionLifecycle, GripperPreparedSessionPin {
  explicit PreparedCapabilityCommandSession(
      ResolvedPreparedCapabilityCommandExecutionRequestDTO supplied)
      : authority(std::move(supplied)) {}

  ResolvedPreparedCapabilityCommandExecutionRequestDTO authority;
  // This session cannot be replaced while DispatchRequested is resident.
  // Publish its admission before the synchronous backend call and revoke it
  // before leaving that state, so the transport leaf can check one atomic.
  std::atomic<std::uint64_t> admission_token{0};
  std::weak_ptr<const void> engine_owner;
  std::shared_ptr<GripperLateCancelSlot> late_cancel_slot =
      std::make_shared<GripperLateCancelSlot>();
  GripperActuationKind actuation{GripperActuationKind::kPositionCommanded};
  std::uint64_t owner_lifecycle_generation{};
  std::optional<PrepareParticipantResultDTO> backend_prepare_result;
  std::optional<AddressedParticipantStopSettlementDTO> stop_settlement;
  bool stop_recovery_consumed{};
  std::optional<ParticipantStopStageResultDTO> translated_stop;
  // A Stop attempt is between its checks and its recorded result, with the
  // mutex released for the backend calls. Another attempt waits on
  // stop_translation_done (as it used to wait on the mutex); the fence and
  // other readers don't read it.
  bool stop_translating{};
  std::condition_variable stop_translation_done;
  /// The stored assessment, unless an unconsumed Stop settlement stands. Its
  /// inputs are this session's own facts and `observed`.
  std::optional<KernelRecoveryAssessmentDTO> close_assessment;
  /// The newest status read of its command target, by the target's own
  /// revision: reads end in any order. Written by `store_observed` only.
  std::optional<GripperCommandStatusDTO> observed;
  bool owner_loss_recorded{};
  bool owner_retirement_in_flight{};
  bool owner_retired{};
  std::string owner_retirement_reason;
  std::shared_ptr<const void> owner_proof_identity;
  std::optional<GripperOwnerRecoveryProofMode> owner_proof_mode;
  std::optional<std::uint64_t> owner_first_sequence;
  std::string owner_joint_order_token;
  std::optional<ObservedStateEvidenceDTO> owner_observed_evidence;
  ObservedReadinessTracker owner_rest_tracker;

  /// Its Stop's settlement is what its owner recovers from.
  [[nodiscard]] bool stop_settlement_stands() const noexcept {
    return stop_settlement.has_value() && !stop_recovery_consumed;
  }

  /// Stores `status` unless a newer one is stored. The caller holds mutex.
  void store_observed(const GripperCommandStatusDTO& status) {
    if (!observed || status.revision >= observed->revision) observed = status;
  }

  /// Computes and stores `close_assessment`; true when it changed. The caller
  /// holds mutex.
  bool assess_close(const std::int64_t now, const std::uint64_t epoch) {
    KernelRecoveryAssessmentDTO assessment;
    assessment.assessed_at_ns = now;
    assessment.control_command_epoch = epoch;
    assessment.execution_id = preparation_id;
    bool no_effect = state == ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch ||
                     state == ResolvedPreparedCapabilityCommandStateDTO::kPreparationFailed;
    bool completed = false;
    bool settled_failure = false;
    if ((state == ResolvedPreparedCapabilityCommandStateDTO::kDispatched ||
         state == ResolvedPreparedCapabilityCommandStateDTO::kDispatchFailed) &&
        dispatch_result && dispatch_result->command_id != 0U && observed) {
      const auto& status = *observed;
      const bool exact = status.command_id == dispatch_result->command_id &&
                         status.generation == dispatch_result->generation;
      completed = exact && dispatch_result->accepted && !dispatch_result->error &&
                  status.state == GripperCommandState::kCompleted;
      // Pneumatic finality settles its delivery transaction. A position-command
      // Failure alone does not prove containment of physical gripper motion.
      settled_failure = exact && actuation == GripperActuationKind::kPneumatic &&
                        status.state == GripperCommandState::kFailed;
      assessment.execution_id = dispatch_result->command_id;
    }
    assessment.execution_state = ExecutionState::kInterventionRequired;
    if (completed) {
      assessment.execution_state = ExecutionState::kCompleted;
    } else if (settled_failure ||
               state == ResolvedPreparedCapabilityCommandStateDTO::kPreparationFailed) {
      assessment.execution_state = ExecutionState::kFailed;
    } else if (no_effect) {
      assessment.execution_state = ExecutionState::kStopped;
    } else if (state == ResolvedPreparedCapabilityCommandStateDTO::kPrepared) {
      assessment.execution_state = ExecutionState::kPlanning;
    } else if (state == ResolvedPreparedCapabilityCommandStateDTO::kDispatchRequested ||
               state == ResolvedPreparedCapabilityCommandStateDTO::kDispatched) {
      assessment.execution_state = ExecutionState::kExecuting;
    }
    assessment.eligible_close =
        !ordinary_result_acknowledged && (no_effect || completed || settled_failure);
    assessment.reason_code =
        assessment.eligible_close ? "operation_close_ready" : "operation_close_unavailable";
    if (owner_retired && dispatch_result && dispatch_result->command_id != 0U) {
      assessment.execution_id = dispatch_result->command_id;
      assessment.execution_state = ExecutionState::kInterventionRequired;
      assessment.recovery_class = RecoveryClass::kUnknownFault;
      assessment.status = RecoveryAssessmentStatus::kResetRequired;
      assessment.eligible_close = !ordinary_result_acknowledged;
      assessment.reason_code = owner_retirement_reason;
      if (owner_observed_evidence) {
        const auto& sample = *owner_observed_evidence;
        assessment.observed_state_available = true;
        assessment.observed_state_sequence = sample.sequence;
        assessment.observed_state_source_id = sample.source_identity;
        assessment.observed_state_authority_profile = sample.authority_profile;
        assessment.observed_state_measured = sample.measured_authority;
        assessment.observed_state_fresh = sample.sampled_at_ns >= 0 && now >= sample.sampled_at_ns &&
            sample.freshness_budget_ns > 0 && now - sample.sampled_at_ns < sample.freshness_budget_ns;
        assessment.observed_state_at_rest = assessment.observed_state_fresh && sample.at_rest;
        if (sample.freshness_budget_ns > 0 && sample.sampled_at_ns >= 0 &&
            sample.sampled_at_ns <= std::numeric_limits<std::int64_t>::max() - sample.freshness_budget_ns)
          assessment.observed_state_valid_until_ns = sample.sampled_at_ns + sample.freshness_budget_ns;
      }
    }
    assessment.assessment_revision = close_assessment ? close_assessment->assessment_revision : 1U;
    const bool changed =
        !close_assessment || recovery_assessment_semantically_differs(*close_assessment, assessment);
    if (close_assessment && changed) ++assessment.assessment_revision;
    close_assessment = std::move(assessment);
    return changed;
  }
};

GripperParticipantEngine::GripperParticipantEngine(IGripperCommandBackend& backend, IClock& clock)
    : backend_(backend), clock_(clock) {
  // Share the existing production recovery readiness policy. Gripper-specific
  // velocity thresholds remain the exact typed Stop values in its source.
  const ExecutionKernelConfig config;
  owner_recovery_policy_ = RecoveryReadinessPolicy{config.recovery_require_measured_observation,
      config.recovery_ready_dwell_ns, config.recovery_ready_min_samples};
}
GripperParticipantEngine::~GripperParticipantEngine() = default;

void GripperParticipantEngine::InstallGripperOwnerRecoverySource(GripperOwnerRecoverySource source) {
  std::lock_guard lock(owner_recovery_source_mutex_);
  if (!source) throw ProblemError("source", ProblemKind::missing);
  if (owner_recovery_source_) throw ProblemError("source", ProblemKind::duplicate);
  owner_recovery_source_ = std::move(source);
}

void GripperParticipantEngine::notify_gripper_owner_loss_recorded(
    const std::string& id, std::uint64_t command_id, std::uint64_t generation) {
  (void)notify_exact_gripper_owner_loss_recorded(id, command_id, generation);
}

bool GripperParticipantEngine::notify_exact_gripper_owner_loss_recorded(
    const std::string& id, std::uint64_t command_id, std::uint64_t generation) {
  auto pins = backend_.tracked_gripper_prepared_sessions();
  if (auto active = active_prepared_command_session_.load()) pins.push_back(active);
  std::vector<const PreparedCapabilityCommandSession*> seen;
  bool matched = false;
  for (const auto& pin : pins) {
    const auto session = std::dynamic_pointer_cast<PreparedCapabilityCommandSession>(pin);
    if (!session || session->engine_owner.lock() != recovery_identity_) continue;
    if (std::find(seen.begin(), seen.end(), session.get()) != seen.end()) continue;
    seen.push_back(session.get());
    {
      std::lock_guard lock(session->mutex);
      if (!session->dispatch_result || session->dispatch_result->command_id != command_id ||
          session->dispatch_result->generation != generation ||
          session->authority.gripper().command_request.gripper_id != id) continue;
      session->owner_loss_recorded = true;
      matched = true;
    }
    AdvanceGripperOwnerRecoveryFor(session);
  }
  return matched;
}

GripperCommandStatusDTO GripperParticipantEngine::ObserveStatus(
    const std::shared_ptr<PreparedCapabilityCommandSession>& session) const {
  // The backend is read with no engine lock held: Kernel Stop acceptance
  // takes the session mutex and must never wait behind this read.
  const auto& id = session->authority.gripper().command_request.gripper_id;
  auto status = backend_.get_gripper_status(id);
  std::lock_guard lock(session->mutex);
  session->store_observed(status);
  return status;
}

void GripperParticipantEngine::RefreshAssessment(
    const std::shared_ptr<PreparedCapabilityCommandSession>& session, const bool replaced) const {
  KernelEvent event;
  {
    std::lock_guard lock(session->mutex);
    const bool changed = session->assess_close(clock_.now(), control_command_epoch_.load());
    if (session->stop_settlement_stands() || (!changed && !replaced)) return;
    event.execution_id = session->close_assessment->execution_id;
    event.from_state = event.to_state = session->close_assessment->execution_state;
    event.details = {{"trigger", "gripper_command_observed"},
                     {"assessment_revision",
                      std::to_string(session->close_assessment->assessment_revision)}};
  }
  // After the unlock: the Kernel's handler takes its own state lock.
  event.type = KernelEventType::kRecoveryAssessmentChanged;
  event.timestamp_ns = clock_.now();
  emit_event(std::move(event));
}

bool GripperParticipantEngine::AdvanceGripperOwnerRecovery() const {
  bool pending = AdvanceOwnerRecoveries();
  if (const auto session = active_prepared_command_session_.load()) {
    ObserveStatus(session);
    RefreshAssessment(session);
    // A retired owner's observation stops being fresh by time alone.
    std::lock_guard lock(session->mutex);
    pending = pending || (session->close_assessment && session->close_assessment->observed_state_fresh);
  }
  return pending;
}

bool GripperParticipantEngine::AdvanceOwnerRecoveries() const {
  auto pins = backend_.tracked_gripper_prepared_sessions();
  if (auto active = active_prepared_command_session_.load()) pins.push_back(active);
  std::vector<const PreparedCapabilityCommandSession*> seen;
  bool pending = false;
  for (const auto& pin : pins) {
    const auto session = std::dynamic_pointer_cast<PreparedCapabilityCommandSession>(pin);
    if (!session || session->engine_owner.lock() != recovery_identity_ ||
        std::find(seen.begin(), seen.end(), session.get()) != seen.end()) continue;
    seen.push_back(session.get());
    pending = AdvanceGripperOwnerRecoveryFor(session) || pending;
  }
  return pending;
}

bool GripperParticipantEngine::AdvanceGripperOwnerRecoveryFor(
    const std::shared_ptr<PreparedCapabilityCommandSession>& session) const {
  if (!session) return false;
  std::string id;
  std::uint64_t command_id = 0, generation = 0;
  {
    std::lock_guard lock(session->mutex);
    if (!session->owner_loss_recorded || session->owner_retired || session->owner_retirement_in_flight ||
        !session->dispatch_result || session->dispatch_result->command_id == 0U) return false;
    id = session->authority.gripper().command_request.gripper_id;
    command_id = session->dispatch_result->command_id;
    generation = session->dispatch_result->generation;
  }
  GripperOwnerRecoverySource source;
  {
    std::lock_guard lock(owner_recovery_source_mutex_);
    source = owner_recovery_source_;
  }
  if (!source) return true;
  const auto owner = backend_.rebuilt_unknown_owner(id, command_id, generation);
  if (!owner) return true;
  std::optional<GripperOwnerRecoveryEvidence> evidence;
  try { evidence = source(id, command_id, generation, owner); } catch (...) {}
  if (!evidence || !evidence->owner || evidence->owner != owner) {
    std::lock_guard lock(session->mutex);
    if (!session->owner_retired) session->owner_rest_tracker.reset();
    return true;
  }
  bool qualified = false;
  {
    std::lock_guard lock(session->mutex);
    if (!session->owner_loss_recorded || session->owner_retired || session->owner_retirement_in_flight ||
        !session->dispatch_result || session->dispatch_result->command_id != command_id ||
        session->dispatch_result->generation != generation) return true;
    if (session->owner_proof_identity != owner) {
      session->owner_proof_identity = owner;
      session->owner_proof_mode.reset();
      session->owner_first_sequence.reset();
      session->owner_joint_order_token.clear();
      session->owner_rest_tracker.reset();
    }
    if (session->owner_proof_mode && *session->owner_proof_mode != evidence->mode) return true;
    if (!session->owner_proof_mode) session->owner_proof_mode = evidence->mode;
    if (evidence->mode == GripperOwnerRecoveryProofMode::kNoFeedback) {
      qualified = true;
    } else {
      if (evidence->first_sequence == 0U) return true;
      if (session->owner_first_sequence &&
          (*session->owner_first_sequence != evidence->first_sequence ||
           session->owner_joint_order_token != evidence->joint_order_token)) return true;
      session->owner_first_sequence = evidence->first_sequence;
      session->owner_joint_order_token = evidence->joint_order_token;
      if (!evidence->sample || evidence->sample->sequence < evidence->first_sequence) {
        session->owner_rest_tracker.reset();
        return true;
      }
      qualified = session->owner_rest_tracker.update(*evidence->sample, evidence->joint_order_token,
                                                      owner_recovery_policy_, clock_.now());
    }
    if (!qualified) return true;
    session->owner_retirement_in_flight = true;
  }
  bool owner_retired = false;
  Result<void> retired = Result<void>::Err(MakeError("recovery_unavailable"));
  try { retired = backend_.retire_rebuilt_unknown(id, command_id, generation, owner); } catch (...) {}
  {
    std::lock_guard lock(session->mutex);
    session->owner_retirement_in_flight = false;
    if (retired.ok() && session->dispatch_result && session->dispatch_result->command_id == command_id &&
        session->dispatch_result->generation == generation) {
      session->owner_retired = owner_retired = true;
      if (evidence->mode == GripperOwnerRecoveryProofMode::kMeasured)
        session->owner_observed_evidence = evidence->sample;
      session->owner_retirement_reason = evidence->mode == GripperOwnerRecoveryProofMode::kMeasured
          ? std::string(kOwnerRebuildObservedAtRest) : std::string(kOwnerRebuildNoFeedback);
    }
  }
  // Here, whatever the steps after it do.
  if (owner_retired) RefreshAssessment(session);
  return !owner_retired;
}

ErrorDTO GripperParticipantEngine::unsupported_error() {
  return MakeError(kErrorUnsupportedCapability, ErrorReason::gripper_motion_control_unsupported);
}
std::uint64_t GripperParticipantEngine::bump_control_command_epoch() {
  auto current = control_command_epoch_.load(std::memory_order_acquire);
  do {
    if (current == std::numeric_limits<std::uint64_t>::max())
      throw std::overflow_error("gripper control generation exhausted");
  } while (!control_command_epoch_.compare_exchange_weak(current, current + 1U));
  return current + 1U;
}
void GripperParticipantEngine::emit_event(KernelEvent event) const {
  (void)event_publisher_.dispatch(event);
}
SubscriptionHandle GripperParticipantEngine::subscribe_events(EventCallback callback) {
  return event_publisher_.subscribe(std::move(callback));
}
void GripperParticipantEngine::unsubscribe_events(SubscriptionHandle handle) {
  event_publisher_.unsubscribe(handle);
}
GripperActuationKind GripperParticipantEngine::gripper_actuation_kind(
    const std::string& target) const {
  return backend_.gripper_actuation_kind(target);
}
GripperOutputMode GripperParticipantEngine::gripper_output_mode(const std::string& target) const {
  return backend_.gripper_output_mode(target);
}
AcknowledgeCompletedResultDTO GripperParticipantEngine::acknowledge_completed(
    const std::uint64_t preparation_id, const std::optional<std::uint64_t> expected_epoch) {
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  if (!session) return {false, unsupported_error()};
  const auto not_final = [] {
    return AcknowledgeCompletedResultDTO{
        false, MakeError(kErrorInvalidRequest, ErrorReason::pneumatic_command_not_final)};
  };
  bool read_status = false;
  std::uint64_t command_id{};
  std::uint64_t generation{};
  {
    std::lock_guard lock(session->mutex);
    if (session->actuation != GripperActuationKind::kPneumatic ||
        session->preparation_id != preparation_id ||
        (expected_epoch && *expected_epoch != control_command_epoch_.load()))
      return {false, unsupported_error()};
    if (session->ordinary_result_acknowledged) return {true, std::nullopt};
    read_status = session->state == ResolvedPreparedCapabilityCommandStateDTO::kDispatched &&
                  session->dispatch_result && session->dispatch_result->accepted &&
                  !session->dispatch_result->error;
    if (read_status) {
      command_id = session->dispatch_result->command_id;
      generation = session->dispatch_result->generation;
    } else if (session->state != ResolvedPreparedCapabilityCommandStateDTO::kDispatchFailed) {
      return not_final();
    }
  }
  if (read_status) {
    // The backend status is read with no engine lock held (as in
    // ObserveStatus): Kernel Stop acceptance takes the session mutex and
    // must never wait behind this read.
    const auto status = backend_.get_gripper_status(session->authority.gripper().command_request.gripper_id);
    if (status.command_id != command_id || status.generation != generation ||
        (status.state != GripperCommandState::kCompleted && status.state != GripperCommandState::kFailed))
      return not_final();
  }
  // Consume the ordinary result only. Admission closed by a shared Stop
  // remains closed; only the established Reset/recovery path may reopen it.
  // Pneumatic delivery Failure itself never closes backend admission.
  {
    std::lock_guard lock(session->mutex);
    session->ordinary_result_acknowledged = true;
  }
  RefreshAssessment(session);
  return {true, std::nullopt};
}
GripperCommandResultDTO GripperParticipantEngine::command_gripper(
    const GripperCommandRequestDTO& request) {
  return backend_.command_gripper(request);
}
Result<void> GripperParticipantEngine::validate_gripper_command(
    const GripperCommandRequestDTO& request) const {
  return backend_.validate_gripper_command(request);
}
GripperCommandStatusDTO GripperParticipantEngine::get_gripper_status(const std::string& id) const {
  return backend_.get_gripper_status(id);
}
GripperCommandStatusDTO GripperParticipantEngine::AdvanceGripperCommand(const std::string& id) {
  try { AdvanceOwnerRecoveries(); } catch (...) { /* Recovery remains pending. */ }
  const auto session = active_prepared_command_session_.load();
  if (session && session->authority.gripper().command_request.gripper_id == id) {
    auto status = ObserveStatus(session);
    RefreshAssessment(session);
    return status;
  }
  return backend_.get_gripper_status(id);
}
bool GripperParticipantEngine::rebuilt_gripper_unknown_pending(
    const std::string& id, std::uint64_t command_id, std::uint64_t generation) const {
  return backend_.rebuilt_unknown_pending(id, command_id, generation);
}
Result<void> GripperParticipantEngine::reset_gripper(const std::string& id,
                                                     const std::uint64_t command_id,
                                                     const std::uint64_t generation) {
  auto closed = close_gripper_generation(id, command_id, generation);
  if (!closed.ok()) return closed;
  return backend_.try_authorize_gripper_target_commands(id);
}
Result<void> GripperParticipantEngine::close_gripper_generation(const std::string& id,
                                                                const std::uint64_t command_id,
                                                                const std::uint64_t generation) {
  const auto before = backend_.get_gripper_status(id);
  if (before.gripper_id != id || command_id == 0U || before.command_id != command_id ||
      before.generation < generation || before.state == GripperCommandState::kExecuting ||
      (before.generation != generation && before.state != GripperCommandState::kIdle))
    return Result<void>::Err(MakeError("stale_gripper_state", ErrorReason::stale_gripper_state));
  backend_.invalidate_gripper_target_commands(id, GripperInvalidationReason::kReset);
  return Result<void>::Ok();
}
AddressedParticipantStopFenceResult GripperParticipantEngine::fence_addressed_participant_stop(
    const std::uint64_t execution_id) noexcept {
  // Call (1), under the addressed owner's state lock (stop state model §3.1
  // E2): a pointer load under the session-pointer leaf and the session-state
  // compare-and-assign under the session mutex. That state is this engine's
  // dispatch gate: `DispatchPreparedCapabilityCommand` moves it from Prepared
  // to DispatchRequested under the same mutex (`BeginDispatch`) before it
  // calls the backend. Nothing is left for call (2) (the port's no-op).
  // The stored assessment follows, unlocked, at the cancellation the owner
  // sends for each command it fenced (`CancelPreparedCapabilityCommand`).
  AddressedParticipantStopFenceResult result;
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  if (!session || execution_id == 0U) return result;
  std::lock_guard lock(session->mutex);
  if (session->state == ResolvedPreparedCapabilityCommandStateDTO::kPrepared &&
      session->preparation_id == execution_id) {
    session->state = ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch;
    result.closed_gates =
        static_cast<std::uint8_t>(AddressedParticipantStopFenceGate::kActiveSession);
  }
  if (session->state == ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch &&
      session->preparation_id == execution_id) {
    result.disposition = AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch;
    return result;
  }
  // DispatchRequested is the linearization point, before calling the backend.
  if (session->preparation_id == execution_id ||
      (session->dispatch_result && session->dispatch_result->command_id == execution_id))
    result.disposition = AddressedParticipantStopFenceDisposition::kDispatchCommitted;
  return result;
}

Result<std::uint64_t> GripperParticipantEngine::PrepareCapabilityCommand(
    ResolvedPreparedCapabilityCommandExecutionRequestDTO request) {
  if (!request.participant) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::prepared_command_participant_missing));
  }
  // The participant is the Kernel's own immutable product of this same
  // `execute` call (`resource_addressed_kernel_operations.cpp`, built by
  // `build_prepared_capability_command_participant`); it is not rebuilt and
  // compared again here (OD-470 workflow A1).
  const auto actuation = gripper_actuation_kind(request.binding.value().command_target_id.value());
  const auto output = gripper_output_mode(request.binding.value().command_target_id.value());
  if (output == GripperOutputMode::kNone && actuation != GripperActuationKind::kPneumatic)
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::gripper_output_mode_invalid));
  if (!std::holds_alternative<PreparedCapabilityCommandDTO>(request.participant->payload) ||
      !prepared_command_matches_private_request(*request.participant, request.binding.value(),
                                                request.gripper().command_request, actuation, output)) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::prepared_command_authority_mismatch));
  }
  auto validated = validate_gripper_command(request.gripper().command_request);
  if (!validated.ok()) {
    return Result<std::uint64_t>::Err(validated.error());
  }
  auto prepared = MakePrepareParticipantResult(*request.participant,
                                               PrepareParticipantResultStateDTO::kPrepared);
  if (!prepared.ok()) {
    return Result<std::uint64_t>::Err(prepared.error());
  }

  std::shared_ptr<PreparedCapabilityCommandSession> session;
  try {
    session = std::make_shared<PreparedCapabilityCommandSession>(std::move(request));
  } catch (...) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInternalError, ErrorReason::prepared_command_session_allocation_failed));
  }
  session->actuation = actuation;
  session->engine_owner = recovery_identity_;
  session->state = ResolvedPreparedCapabilityCommandStateDTO::kPrepared;
  session->backend_prepare_result = std::move(prepared.value());

  auto admitted = detail::AdmitPreparedCommandSession(
      std::move(session), active_prepared_command_session_, prepared_command_session_mutex_,
      next_execution_id_,
      [](const auto& value) -> const ContentDigest* {
        return value.authority.participant
                   ? &value.authority.participant->prepared_contract_digest : nullptr;
      },
      [](const auto& prior)
          -> std::optional<std::tuple<std::string, std::uint64_t, std::uint64_t>> {
        if (prior.state != ResolvedPreparedCapabilityCommandStateDTO::kDispatched ||
            !prior.dispatch_result || !prior.dispatch_result->accepted) return std::nullopt;
        return std::tuple{prior.authority.participant->command_target_id.value(),
                          prior.dispatch_result->command_id, prior.dispatch_result->generation};
      },
      [&](const auto& effect) {
        const auto& [target, command_id, generation] = effect;
        const auto status = AdvanceGripperCommand(target);
        return status.state == GripperCommandState::kExecuting &&
               status.command_id == command_id && status.generation == generation;
      });
  if (admitted.ok()) {
    if (const auto active = active_prepared_command_session_.load()) RefreshAssessment(active);
  }
  return admitted;
}

Result<ResolvedPreparedCapabilityCommandSnapshotDTO>
GripperParticipantEngine::ObservePreparedCapabilityCommand(
    const std::uint64_t preparation_id) const {
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  if (!session) {
    return Result<ResolvedPreparedCapabilityCommandSnapshotDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::prepared_command_session_missing));
  }
  std::lock_guard lock(session->mutex);
  if (session->preparation_id != preparation_id) {
    return Result<ResolvedPreparedCapabilityCommandSnapshotDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::prepared_command_identity_mismatch));
  }
  return Result<ResolvedPreparedCapabilityCommandSnapshotDTO>::Ok(
      ResolvedPreparedCapabilityCommandSnapshotDTO{
          session->preparation_id, session->state, session->authority.participant,
          session->backend_prepare_result, session->controller_goal_id, session->dispatch_result, session->error});
}

Result<GripperCommandResultDTO> GripperParticipantEngine::DispatchPreparedCapabilityCommand(
    const std::uint64_t preparation_id, const ContentDigest& prepared_contract_digest,
    const ControllerGoalId& controller_goal_id) {
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  if (!session) {
    return Result<GripperCommandResultDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::prepared_command_session_missing));
  }
  {
    std::lock_guard lock(session->mutex);
    const auto begun = session->BeginDispatch(
        preparation_id,
        session->authority.participant ? &session->authority.participant->prepared_contract_digest : nullptr,
        prepared_contract_digest, controller_goal_id,
        [&] {
          // Lock order: session mutex -> backend status/map leaf lock (never the reverse).
          if (session->actuation == GripperActuationKind::kPneumatic)
            session->owner_lifecycle_generation = backend_.get_gripper_status(
                session->authority.gripper().command_request.gripper_id).lifecycle_generation;
        });
    if (!begun.ok()) return Result<GripperCommandResultDTO>::Err(begun.error());
    if (begun.value()) return Result<GripperCommandResultDTO>::Ok(*begun.value());
    session->admission_token.store(1, std::memory_order_release);
  }
  // The command is sent from here on: its assessment says so during the whole
  // backend call.
  RefreshAssessment(session);

  GripperCommandResultDTO dispatched;
  try {
    auto command_request = session->authority.gripper().command_request;
    command_request.late_cancel_slot = session->late_cancel_slot;
    command_request.prepared_session_pin = session;
    {
      std::lock_guard lock(session->late_cancel_slot->mutex);
      session->late_cancel_slot->preparation_id = preparation_id;
      session->late_cancel_slot->target = session->authority.participant->command_target_id;
    }
    command_request.addressed_identity =
        AddressedGripperCommandIdentityDTO{session->authority.participant->operation_id,
                                           session->authority.participant->operation_revision,
                                           session->authority.participant->participant_id,
                                           controller_goal_id};
    if (session->actuation == GripperActuationKind::kPneumatic) {
      command_request.owner_lifecycle_generation = session->owner_lifecycle_generation;
      command_request.admission_token =
          std::shared_ptr<const std::atomic<std::uint64_t>>(session, &session->admission_token);
      command_request.admission_token_expected = 1;
      command_request.committed_owner_is_current = [this, session](const auto& identity) {
        // Provider calls this only during the same synchronous command call.
        // No engine/session mutex is acquired under backend authority; the
        // atomic resident/phase reads avoid the inverse lock order.
        // The immutable goal/authority fields were published by the release
        // transition; no provider may retain this closure after the call.
        return active_prepared_command_session_.load() == session &&
            session->state.load() == ResolvedPreparedCapabilityCommandStateDTO::kDispatchRequested &&
            session->authority.participant &&
            session->authority.participant->operation_id == identity.operation_id &&
            session->authority.participant->operation_revision == identity.operation_revision &&
            session->authority.participant->participant_id == identity.participant_id &&
            session->controller_goal_id == identity.command_id;
      };
    }
    dispatched = command_gripper(command_request);
  } catch (const std::exception& exception) {
    // A ManyForge error the backend threw is the cause; any other exception's
    // text is outside text.
    auto error =
        MakeError(kErrorExecutionRejected, ErrorReason::prepared_command_dispatch_exception);
    if (dynamic_cast<const TypedError*>(&exception) != nullptr ||
        dynamic_cast<const ProblemError*>(&exception) != nullptr) {
      SetCause(error, CauseOf(exception, kErrorExecutionRejected, {}));
    } else {
      SetExternalText(error, exception.what());
    }
    dispatched = GripperCommandResultDTO{false, 0U, 0U, std::move(error)};
  } catch (...) {
    dispatched = GripperCommandResultDTO{
        false, 0U, 0U,
        MakeError(kErrorExecutionRejected, ErrorReason::prepared_command_dispatch_exception)};
  }
  {
    std::lock_guard lock(session->mutex);
    session->admission_token.store(2, std::memory_order_release);
    dispatched.late_cancel_slot = session->late_cancel_slot;
    session->RecordDispatch(dispatched);
  }
  try { ObserveStatus(session); } catch (...) { /* The next step observes it. */ }
  RefreshAssessment(session);
  return Result<GripperCommandResultDTO>::Ok(std::move(dispatched));
}

ParticipantStopStageResultDTO GripperParticipantEngine::TranslateStopStage(
    const ResolvedParticipantStopStageDTO& stage, const RemainingStopBudgetDTO& budget,
    std::stop_token cancellation) {
  ParticipantStopStageResultDTO result{
      stage,
      StopStageAttemptDispositionDTO::kNotDispatched,
      ParticipantStopStageOutcomeDTO::kFailed,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      std::nullopt,
      0,
      {},
      std::nullopt};
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  const auto refuse = [&](const ErrorReason reason, const ErrorDTO* cause = nullptr) {
    result.error = MakeError(kErrorExecutionRejected, reason);
    if (cause != nullptr) SetCause(*result.error, *cause);
    if (stage.stage_index < stage.participant_stop_plan->stage_commands.size()) {
      for (const auto& expected : stage.participant_stop_plan->stage_commands[stage.stage_index]
                                       .resolved_stage.evidence_requirements) {
        StopEvidenceItemDTO item{
            expected.requirement.evidence_item_id,
            expected.requirement.evidence_kind,
            StopEvidenceItemStateDTO::kMissing,
            expected.resolved_source,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            result.error};
        result.evidence_items.push_back(std::move(item));
      }
    }
    return result;
  };
  if (!session) return refuse(ErrorReason::gripper_stop_session_missing);
  std::unique_lock lock(session->mutex);
  session->stop_translation_done.wait(lock, [&] { return !session->stop_translating; });
  // authority (and participant) are immutable after admission; the session is
  // pinned, so these stay valid after the mutex is released below.
  const auto& authority = session->authority;
  const auto& participant = authority.participant;
  if (!participant ||
      participant->operation_id != stage.operation_id ||
      participant->operation_revision != stage.operation_revision ||
      participant->participant_id != stage.participant_id ||
      session->controller_goal_id != stage.controller_goal_id)
    return refuse(ErrorReason::gripper_stop_command_mismatch);
  const auto valid = ValidateResolvedParticipantStopStage(
      stage, budget, authority.gripper().stop_readiness, authority.binding, participant->resources);
  if (!valid.ok()) {
    return refuse(ErrorReason::gripper_stop_stage_invalid, &valid.error());
  }
  if (session->translated_stop) {
    if (session->translated_stop->request == stage) return *session->translated_stop;
    const auto& prior = *session->translated_stop;
    if (prior.request.stop_event_id != stage.stop_event_id ||
        prior.outcome == ParticipantStopStageOutcomeDTO::kSucceeded ||
        prior.request.stage_index >= stage.stage_index)
      return refuse(ErrorReason::gripper_stop_identity_conflict);
  }
  if (cancellation.stop_requested())
    return refuse(ErrorReason::gripper_stop_cancelled_before_effect);
  const bool pneumatic = session->actuation == GripperActuationKind::kPneumatic;
  if (pneumatic) return refuse(ErrorReason::pneumatic_stop_not_applicable);
  if (session->state != ResolvedPreparedCapabilityCommandStateDTO::kDispatchRequested &&
      session->state != ResolvedPreparedCapabilityCommandStateDTO::kDispatched &&
      !(pneumatic && session->state == ResolvedPreparedCapabilityCommandStateDTO::kDispatchFailed))
    return refuse(ErrorReason::gripper_stop_command_not_dispatched);
  const auto& command = stage.participant_stop_plan->stage_commands.at(stage.stage_index).resolved_stage;
  const bool logical = command.containment_command.command_kind == StopContainmentCommandKind::kLogicalCancel;
  const bool position_hard = !pneumatic &&
      command.stage_kind == StopEscalationStageKind::kSoftwareHard &&
      command.containment_command.command_kind == StopContainmentCommandKind::kRegistered &&
      command.containment_command.registered_command_kind_id ==
          RegisteredStopCommandKindId("manyforge.stop.software_hard");
  if ((!logical && !position_hard) || command.evidence_requirements.empty() ||
      std::any_of(command.evidence_requirements.begin(), command.evidence_requirements.end(),
                  [](const auto& item) {
                    return item.requirement.evidence_kind !=
                               StopEvidenceRequirementKind::kLogicalCancellationNoContinuingEffect ||
                           item.requirement.source_requirement.source_kind !=
                               StopEvidenceSourceKind::kCommandTargetStatus ||
                           item.requirement.observation_semantics.observation_kind !=
                               StopEvidenceObservationKind::kCommandResult;
                  }))
    return refuse(ErrorReason::gripper_stop_policy_mismatch);
  const auto& id = authority.gripper().command_request.gripper_id;
  // Capture what the backend checks need, mark this attempt in progress and
  // release the session mutex: no engine lock is held across the backend
  // status reads or the invalidation (which sends the ROS cancel). Kernel
  // Stop acceptance (fence_addressed_participant_stop) takes this mutex
  // only briefly and never waits for the cancel.
  const auto dispatch_result = session->dispatch_result;
  session->stop_translating = true;
  lock.unlock();
  struct TranslationMark {
    PreparedCapabilityCommandSession& session;
    bool active{true};
    void finish(const ParticipantStopStageResultDTO* recorded) {
      {
        std::lock_guard relock(session.mutex);
        // Attempts are serialized on stop_translating, so this attempt's
        // capture is still current: record it.
        if (recorded != nullptr) session.translated_stop = *recorded;
        session.stop_translating = false;
      }
      active = false;
      session.stop_translation_done.notify_all();
    }
    ~TranslationMark() {
      if (active) finish(nullptr);
    }
  } mark{*session};
  const auto started = clock_.now();
  const auto before = backend_.get_gripper_status(id);
  if (before.gripper_id != id) return refuse(ErrorReason::gripper_stop_target_unavailable);
  if (!pneumatic && dispatch_result &&
      (!dispatch_result->accepted || dispatch_result->error ||
       before.command_id != dispatch_result->command_id ||
       before.generation != dispatch_result->generation))
    return refuse(ErrorReason::gripper_stop_backend_command_mismatch);

  // The maintained ROS backend's status locks are leaf map/runtime locks;
  // invalidation drops them before its cancel call, whose callbacks do not
  // enter this engine. No arbitrary backend implementation is assumed.
  // Close the genuine command generation and request cancel, without
  // awaiting its transport reply or the still-returning command dispatch.
  backend_.invalidate_gripper_target_commands(id, GripperInvalidationReason::kStop);
  result.attempt_disposition = StopStageAttemptDispositionDTO::kDispatched;
  const auto after = backend_.get_gripper_status(id);
  const auto observed = clock_.now();
  if (observed >= started) result.receiver_elapsed_duration_ns = observed - started;
  const bool fenced = pneumatic
      ? after.admission_closed && after.admission_generation > before.admission_generation &&
            after.command_id == before.command_id && after.generation == before.generation
      : after.command_id == before.command_id && after.generation > before.generation &&
            after.state != GripperCommandState::kExecuting;
  if (after.gripper_id != id || !fenced || after.revision == 0U || observed < started) {
    auto failed = refuse(ErrorReason::gripper_stop_generation_unavailable);
    mark.finish(&failed);
    return failed;
  }
  JsonObjectDTO facts{
      {"controller_goal_id",
       JsonValueDTO{JsonObjectDTO{
           {"generation", JsonValueDTO{static_cast<double>(stage.controller_goal_id.generation)}},
           {"operation_id",
            JsonValueDTO{static_cast<double>(stage.controller_goal_id.operation_id.value())}},
           {"ordinal", JsonValueDTO{static_cast<double>(stage.controller_goal_id.ordinal)}}}}},
      {"gripper_id", JsonValueDTO{id}},
      {"backend_command_id", JsonValueDTO{std::to_string(after.command_id)}},
      {"previous_generation", JsonValueDTO{std::to_string(before.generation)}},
      {"fenced_generation", JsonValueDTO{std::to_string(after.generation)}},
      {"admission_generation", JsonValueDTO{std::to_string(after.admission_generation)}},
      {"no_further_commands", JsonValueDTO{true}},
      {"admitted_transaction_preserved", JsonValueDTO{pneumatic}},
      {"dispatch_result_available", JsonValueDTO{dispatch_result.has_value()}},
      {"cancel_dispatch", JsonValueDTO{std::string("unavailable")}},
      {"cancel_dispatch_reason", JsonValueDTO{std::string("backend_does_not_publish_cancel_dispatch_status")}},
  };
  for (const auto& expected : command.evidence_requirements) {
    StopEvidenceItemDTO item{
        expected.requirement.evidence_item_id,
        expected.requirement.evidence_kind,
        StopEvidenceItemStateDTO::kSatisfied,
        expected.resolved_source,
        stage.provider_runtime_epoch,
        after.revision,
        0,  // This owner's direct status observation above.
        JsonValueDTO{facts},
        std::nullopt};
    result.evidence_items.push_back(std::move(item));
  }
  // Deliberately no controller ACK or motion-rest projection: this is only
  // the actual logical command fence. Kernel retains the dispatch-return hold.
  result.outcome = ParticipantStopStageOutcomeDTO::kSucceeded;
  const auto checked = ValidateParticipantStopStageResult(
      result, authority.gripper().stop_readiness, authority.binding, participant->resources);
  if (!checked.ok()) {
    result.outcome = ParticipantStopStageOutcomeDTO::kFailed;
    result.error = checked.error();
  }
  mark.finish(&result);
  return result;
}

Result<void> GripperParticipantEngine::CancelPreparedCapabilityCommand(
    const std::uint64_t preparation_id) {
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  if (!session) {
    return Result<void>::Err(
        MakeError(kErrorMissingReference, ErrorReason::prepared_command_session_missing));
  }
  auto cancelled = Result<void>::Ok();
  {
    std::lock_guard lock(session->mutex);
    cancelled = session->CancelBeforeDispatch(preparation_id);
  }
  if (cancelled.ok()) RefreshAssessment(session);
  return cancelled;
}

Result<AddressedParticipantStopSettlementDTO>
GripperParticipantEngine::settle_addressed_participant_stop(
    const AddressedParticipantStopSettlementRequestDTO& request) {
  const auto& containment = request.containment;
  const auto stop_event_id = request.stop_event_id;
  const auto dispatched_containment_complete =
      !request.effect_prevented_before_dispatch &&
      containment.outcome == ParticipantStopStageOutcomeDTO::kSucceeded &&
      !containment.error.has_value() &&
      containment.attempt_disposition != StopStageAttemptDispositionDTO::kNotDispatched &&
      std::all_of(
          containment.evidence_items.begin(), containment.evidence_items.end(),
          [](const auto& item) { return item.state == StopEvidenceItemStateDTO::kSatisfied; });
  const auto no_effect_cancellation_complete =
      request.effect_prevented_before_dispatch &&
      containment.outcome == ParticipantStopStageOutcomeDTO::kSucceeded &&
      !containment.error.has_value() &&
      containment.attempt_disposition == StopStageAttemptDispositionDTO::kNotDispatched &&
      !containment.actual_provider_contract_mode.has_value() &&
      !containment.recoverable_substitution_reason.has_value() &&
      !containment.controller_acknowledgement_sequence.has_value() &&
      !containment.source_epoch.has_value() && !containment.source_sequence.has_value() &&
      containment.evidence_items.empty();
  if (request.execution_id == 0U || !stop_event_id.nonzero() ||
      (!dispatched_containment_complete && !no_effect_cancellation_complete) ||
      containment.request.stop_event_id != stop_event_id) {
    return Result<AddressedParticipantStopSettlementDTO>::Err(MakeError(
        kErrorInvalidRequest, ErrorReason::addressed_participant_stop_settlement_handoff_invalid));
  }

  // Capability commands share the addressed owner's physical Stop and
  // certificate, but own a distinct local command lifecycle. Settle that
  // lifecycle directly instead of routing it through the motion FSM.
  std::shared_ptr<PreparedCapabilityCommandSession> command_session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    command_session = active_prepared_command_session_.load();
  }
  if (request.payload_kind == OperationParticipantPayloadKind::kCapabilityCommand &&
      command_session) {
    std::unique_lock session_lock(command_session->mutex);
    const auto& participant = command_session->authority.participant;
    const auto& stage = containment.request;
    // The addressed handoff names this resident preparation/session. Backend
    // command identity is separate and is used only for exact backend cleanup.
    const bool exact_execution = command_session->preparation_id == request.execution_id;
    const bool exact_participant = exact_execution && participant &&
                                   participant->operation_id == stage.operation_id &&
                                   participant->participant_id == stage.participant_id &&
                                   participant->operation_revision == stage.operation_revision;
    const bool exact_dispatch =
        !request.effect_prevented_before_dispatch && exact_participant &&
        command_session->state == ResolvedPreparedCapabilityCommandStateDTO::kDispatched &&
        command_session->dispatch_result.has_value() &&
        command_session->dispatch_result->accepted &&
        !command_session->dispatch_result->error.has_value() &&
        command_session->controller_goal_id == stage.controller_goal_id;
    const bool exact_no_effect =
        request.effect_prevented_before_dispatch && exact_participant &&
        command_session->state == ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch;
    if (!exact_dispatch && !exact_no_effect) {
      return Result<AddressedParticipantStopSettlementDTO>::Err(MakeError(
          kErrorMissingReference, ErrorReason::addressed_participant_stop_execution_mismatch, [&] {
            link::ErrorDetailsStateMismatchT details;
            details.requested_execution_id = request.execution_id;
            details.current_execution_id = command_session->preparation_id;
            return details;
          }()));
    }
    if (!request.effect_prevented_before_dispatch) {
      const auto valid_containment = ValidateParticipantStopStageResult(
          containment, command_session->authority.gripper().stop_readiness,
          command_session->authority.binding, participant->resources);
      if (!valid_containment.ok()) {
        return Result<AddressedParticipantStopSettlementDTO>::Err(valid_containment.error());
      }
    }
    if (command_session->stop_settlement.has_value()) {
      if (command_session->stop_settlement->stop_event_id == stop_event_id &&
          command_session->stop_settlement->operation_id == stage.operation_id &&
          command_session->stop_settlement->participant_id == stage.participant_id &&
          command_session->stop_settlement->controller_goal_id == stage.controller_goal_id) {
        return Result<AddressedParticipantStopSettlementDTO>::Ok(*command_session->stop_settlement);
      }
      return Result<AddressedParticipantStopSettlementDTO>::Err(MakeError(
          kErrorInvalidRequest, ErrorReason::addressed_participant_stop_identity_conflict));
    }

    if (!request.effect_prevented_before_dispatch) {
      const auto& dispatched = *command_session->dispatch_result;
      auto closed = close_gripper_generation(
          command_session->authority.gripper().command_request.gripper_id,
          dispatched.command_id, dispatched.generation);
      if (!closed.ok()) {
        return Result<AddressedParticipantStopSettlementDTO>::Err(closed.error());
      }
      // The Stop's cancel is fire-and-forget, so a ROS action goal's
      // cancel terminal normally arrives after this settlement. The command
      // is already fenced (new idle generation), so the Stop is settled.
      // Until that terminal the backend refuses to reopen admission; the
      // Stop's recovery or close, or the operation Reset
      // (reset_capability_command -> reset_gripper) reopens it, or reports
      // that typed refusal if it still applies.
      (void)backend_.try_authorize_gripper_target_commands(
          command_session->authority.gripper().command_request.gripper_id);
    }

    KernelRecoveryAssessmentDTO assessment;
    assessment.assessment_revision = 1U;
    assessment.assessed_at_ns = clock_.now();
    assessment.control_command_epoch = bump_control_command_epoch();
    assessment.execution_id = request.execution_id;
    assessment.execution_state = ExecutionState::kStopped;
    assessment.recovery_class = RecoveryClass::kOrdinaryOperatorStop;
    assessment.status = RecoveryAssessmentStatus::kRetryReady;
    assessment.source_id = request.effect_prevented_before_dispatch
                               ? "addressed_participant_cancelled_before_dispatch"
                               : "addressed_participant_stop";
    assessment.backend_stop_confirmed = true;
    assessment.stop_event_id = stop_event_id.value();
    assessment.stop_phase = std::string(to_string(StopPhase::kStopped));
    // A dispatched containment was validated above (stage index in its plan).
    if (!request.effect_prevented_before_dispatch)
      assessment.containing_stage_id = stage.participant_stop_plan->stage_commands[stage.stage_index]
                                           .resolved_stage.stop_escalation_stage_id.value();
    assessment.retry_admissible = true;
    assessment.allowed_actions = {RecoveryAction::kReplanFromStoppedState,
                                  RecoveryAction::kResetCycle};
    assessment.reason_code = reason_codes::kRecoveryStopCertified;
    assessment.evidence_refs = {std::to_string(stop_event_id.value())};
    command_session->stop_recovery_consumed = false;
    command_session->stop_settlement = AddressedParticipantStopSettlementDTO{
        request.execution_id,       stop_event_id,
        stage.operation_id,         stage.participant_id,
        stage.controller_goal_id,
        std::move(assessment)};
    auto settled = *command_session->stop_settlement;
    session_lock.unlock();
    // The stored assessment changed: the Stop's settlement is what
    // `get_recovery_assessment` now returns. After the unlock: the Kernel's
    // handler takes its own state lock.
    KernelEvent event;
    event.type = KernelEventType::kRecoveryAssessmentChanged;
    event.execution_id = request.execution_id;
    event.timestamp_ns = clock_.now();
    event.from_state = ExecutionState::kStopped;
    event.to_state = ExecutionState::kStopped;
    event.details = {
        {"trigger", "addressed_participant_stop_settled"},
        {"assessment_revision",
         std::to_string(settled.recovery_assessment.assessment_revision)},
        {"stop_event_id", std::to_string(stop_event_id.value())}};
    emit_event(std::move(event));
    return Result<AddressedParticipantStopSettlementDTO>::Ok(std::move(settled));
  }
  if (request.payload_kind == OperationParticipantPayloadKind::kCapabilityCommand) {
    return Result<AddressedParticipantStopSettlementDTO>::Err(MakeError(
        kErrorMissingReference, ErrorReason::addressed_participant_stop_command_session_missing));
  }

  return Result<AddressedParticipantStopSettlementDTO>::Err(unsupported_error());
}

KernelRecoveryAssessmentDTO GripperParticipantEngine::get_recovery_assessment() const {
  std::shared_ptr<PreparedCapabilityCommandSession> command_session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    command_session = active_prepared_command_session_.load();
  }
  if (!command_session) return {};
  std::lock_guard session_lock(command_session->mutex);
  if (command_session->stop_settlement_stands()) {
    auto assessment = command_session->stop_settlement->recovery_assessment;
    assessment.eligible_close = true;
    return assessment;
  }
  return command_session->close_assessment.value_or(KernelRecoveryAssessmentDTO{});
}
struct GripperParticipantEngine::RecoveryStep final {
  /// What it was decided on.
  KernelRecoveryAssessmentDTO assessment;
  /// The accepted step's result; absent when refused.
  std::optional<KernelRecoveryAssessmentDTO> next;
  std::optional<ErrorDTO> rejection;
  bool assessment_changed{};

  [[nodiscard]] KernelRecoveryAssessmentDTO result() const { return next ? *next : assessment; }
};

void GripperParticipantEngine::ConsumeStopSettlement(PreparedCapabilityCommandSession& session,
                                                     RecoveryStep& step) {
  if (session.state == ResolvedPreparedCapabilityCommandStateDTO::kDispatched) {
    // A dispatched command's Stop settlement may not have reopened admission
    // before its cancel terminal. Consuming that Stop is the next reopen
    // point; until the terminal, refuse cleanly with the backend's reason.
    auto reopened = backend_.try_authorize_gripper_target_commands(
        session.authority.gripper().command_request.gripper_id);
    if (!reopened.ok()) {
      step.rejection = reopened.error();
      return;
    }
  }
  session.stop_recovery_consumed = true;
  step.next.emplace();
  step.next->assessment_revision = step.assessment.assessment_revision + 1U;
  step.next->assessed_at_ns = clock_.now();
  step.next->control_command_epoch = bump_control_command_epoch();
  step.next->execution_state = ExecutionState::kIdle;
  step.next->recovery_class = RecoveryClass::kNone;
  step.next->status = RecoveryAssessmentStatus::kUnavailable;
  step.next->reason_code = reason_codes::kRecoveryNoneActive;
}

void GripperParticipantEngine::FinishRecoveryStep(
    const std::shared_ptr<PreparedCapabilityCommandSession>& session, const RecoveryStep& step,
    const RequestKey& request_key, const char* action, const std::string& principal_id) const {
  if (step.next) {
    try { ObserveStatus(session); } catch (...) { /* The next step observes it. */ }
  }
  if (step.next || step.assessment_changed) RefreshAssessment(session, true);
  KernelEvent event;
  event.execution_id = step.assessment.execution_id;
  event.timestamp_ns = clock_.now();
  event.details = {{"request_key", RequestKeyText(request_key)},
                   {"action", action},
                   {"principal_id", principal_id},
                   {"assessment_revision", std::to_string(step.assessment.assessment_revision)},
                   {"stop_event_id", std::to_string(step.assessment.stop_event_id)}};
  if (step.rejection) {
    event.type = KernelEventType::kRecoveryActionRejected;
    event.error = step.rejection;
  } else {
    event.type = KernelEventType::kRecoveryActionAccepted;
    event.from_state = ExecutionState::kStopped;
    event.to_state = ExecutionState::kIdle;
    event.details["backend_reset_performed"] = "false";
    event.details["reason_code"] = std::string(core::event_codes::kRecoveryActionAccepted.token);
  }
  emit_event(std::move(event));
}

KernelRecoveryActionResultDTO GripperParticipantEngine::apply_recovery_action(
    const KernelRecoveryActionRequestDTO& request) {
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  RecoveryStep step;
  const bool recovers = session && [&] {
    std::lock_guard session_lock(session->mutex);
    // Another command may have been prepared meanwhile: nothing to recover.
    if (active_prepared_command_session_.load() != session || !session->stop_settlement_stands())
      return false;
    step.assessment = session->stop_settlement->recovery_assessment;
    step.assessment.eligible_close = true;
    RecoveryAuthorityCapture capture;
    capture.control_command_epoch = step.assessment.control_command_epoch;
    const auto decision = evaluate_recovery_admission(request, capture, step.assessment);
    if (decision.admitted)
      ConsumeStopSettlement(*session, step);
    else
      step.rejection =
          recovery_action_rejection_error(request, step.assessment, decision.rejection_reason);
    return true;
  }();
  if (!recovers)
    return KernelRecoveryActionResultDTO{
        request.request_key, request.action, false, {},
        MakeError("recovery_unavailable", ErrorReason::recovery_assessment_unavailable)};
  FinishRecoveryStep(session, step, request.request_key, recovery_action_name(request.action),
                     request.principal_id);
  return KernelRecoveryActionResultDTO{request.request_key, request.action, step.next.has_value(),
                                       step.result(), step.rejection};
}

KernelCloseResultDTO GripperParticipantEngine::close_execution(
    const KernelCloseRequestDTO& request) {
  std::shared_ptr<PreparedCapabilityCommandSession> session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    session = active_prepared_command_session_.load();
  }
  RecoveryStep step;
  const bool closes = session && [&] {
    const auto stopped = [&] {
      std::lock_guard session_lock(session->mutex);
      return session->stop_settlement_stands();
    }();
    // The backend is read with no engine lock held (as in `ObserveStatus`).
    std::optional<GripperCommandStatusDTO> status;
    if (!stopped)
      status = backend_.get_gripper_status(
          session->authority.gripper().command_request.gripper_id);
    // Decided on this caller's status or a newer one, while the session is
    // still the active one and with the Stop settlement as it is now.
    std::lock_guard session_lock(session->mutex);
    if (status) session->store_observed(*status);
    if (active_prepared_command_session_.load() != session) return false;
    const bool settled_stop = session->stop_settlement_stands();
    if (settled_stop) {
      step.assessment = session->stop_settlement->recovery_assessment;
      step.assessment.eligible_close = true;
    } else {
      step.assessment_changed =
          session->assess_close(clock_.now(), control_command_epoch_.load());
      step.assessment = *session->close_assessment;
    }
    if (const auto decision = evaluate_close_admission(request, step.assessment);
        !decision.admitted) {
      step.rejection = close_rejection_error(request, step.assessment, decision.rejection_reason);
    } else if (settled_stop) {
      ConsumeStopSettlement(*session, step);
    } else {
      // Consume local ownership only; backend admission, attachment and faults persist.
      session->ordinary_result_acknowledged = true;
      step.next.emplace();
      step.next->assessment_revision = step.assessment.assessment_revision + 1U;
      step.next->assessed_at_ns = clock_.now();
      step.next->control_command_epoch = bump_control_command_epoch();
      step.next->reason_code = "operation_closed";
    }
    return true;
  }();
  if (!closes)
    return KernelCloseResultDTO{
        request.request_key, false, {},
        MakeError("recovery_unavailable", ErrorReason::recovery_assessment_unavailable)};
  FinishRecoveryStep(session, step, request.request_key, "close_operation", request.principal_id);
  return KernelCloseResultDTO{request.request_key, step.next.has_value(), step.result(),
                              step.rejection};
}

}  // namespace manyforge::core
