#include "prepared_command_session_internal.hpp"
#include <algorithm>
#include <condition_variable>
#include <limits>
#include <manyforge_core/execution_recovery_support.hpp>
#include <manyforge_core/execution_kernel.hpp>
#include <manyforge_core/gripper_participant_engine.hpp>
#include <manyforge_core/prepared_operation_participant_codec.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/types/error_code_mapping.hpp>
#include <manyforge_core/types/reason_codes.hpp>
#include <stdexcept>
#include <tuple>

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
         request.max_effort == effort && request.commanded_state == "position" &&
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
  mutable std::optional<KernelRecoveryAssessmentDTO> close_assessment;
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

  KernelRecoveryAssessmentDTO assess_close(const std::optional<GripperCommandStatusDTO>& observed,
                                           const std::int64_t now,
                                           const std::uint64_t epoch) const {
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
    if (close_assessment && recovery_assessment_semantically_differs(*close_assessment, assessment))
      ++assessment.assessment_revision;
    close_assessment = assessment;
    return assessment;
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
  if (!source || owner_recovery_source_)
    throw std::invalid_argument("gripper owner recovery source must be installed once");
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

void GripperParticipantEngine::AdvanceGripperOwnerRecovery() const {
  auto pins = backend_.tracked_gripper_prepared_sessions();
  if (auto active = active_prepared_command_session_.load()) pins.push_back(active);
  std::vector<const PreparedCapabilityCommandSession*> seen;
  for (const auto& pin : pins) {
    const auto session = std::dynamic_pointer_cast<PreparedCapabilityCommandSession>(pin);
    if (!session || session->engine_owner.lock() != recovery_identity_ ||
        std::find(seen.begin(), seen.end(), session.get()) != seen.end()) continue;
    seen.push_back(session.get());
    AdvanceGripperOwnerRecoveryFor(session);
  }
}

void GripperParticipantEngine::AdvanceGripperOwnerRecoveryFor(
    const std::shared_ptr<PreparedCapabilityCommandSession>& session) const {
  if (!session) return;
  std::string id;
  std::uint64_t command_id = 0, generation = 0;
  {
    std::lock_guard lock(session->mutex);
    if (!session->owner_loss_recorded || session->owner_retired || session->owner_retirement_in_flight ||
        !session->dispatch_result || session->dispatch_result->command_id == 0U) return;
    id = session->authority.gripper().command_request.gripper_id;
    command_id = session->dispatch_result->command_id;
    generation = session->dispatch_result->generation;
  }
  GripperOwnerRecoverySource source;
  {
    std::lock_guard lock(owner_recovery_source_mutex_);
    source = owner_recovery_source_;
  }
  if (!source) return;
  const auto owner = backend_.rebuilt_unknown_owner(id, command_id, generation);
  if (!owner) return;
  std::optional<GripperOwnerRecoveryEvidence> evidence;
  try { evidence = source(id, command_id, generation, owner); } catch (...) {}
  if (!evidence || !evidence->owner || evidence->owner != owner) {
    std::lock_guard lock(session->mutex);
    if (!session->owner_retired) session->owner_rest_tracker.reset();
    return;
  }
  bool qualified = false;
  {
    std::lock_guard lock(session->mutex);
    if (!session->owner_loss_recorded || session->owner_retired || session->owner_retirement_in_flight ||
        !session->dispatch_result || session->dispatch_result->command_id != command_id ||
        session->dispatch_result->generation != generation) return;
    if (session->owner_proof_identity != owner) {
      session->owner_proof_identity = owner;
      session->owner_proof_mode.reset();
      session->owner_first_sequence.reset();
      session->owner_joint_order_token.clear();
      session->owner_rest_tracker.reset();
    }
    if (session->owner_proof_mode && *session->owner_proof_mode != evidence->mode) return;
    if (!session->owner_proof_mode) session->owner_proof_mode = evidence->mode;
    if (evidence->mode == GripperOwnerRecoveryProofMode::kNoFeedback) {
      qualified = true;
    } else {
      if (evidence->first_sequence == 0U) return;
      if (session->owner_first_sequence &&
          (*session->owner_first_sequence != evidence->first_sequence ||
           session->owner_joint_order_token != evidence->joint_order_token)) return;
      session->owner_first_sequence = evidence->first_sequence;
      session->owner_joint_order_token = evidence->joint_order_token;
      if (!evidence->sample || evidence->sample->sequence < evidence->first_sequence) {
        session->owner_rest_tracker.reset();
        return;
      }
      qualified = session->owner_rest_tracker.update(*evidence->sample, evidence->joint_order_token,
                                                      owner_recovery_policy_, clock_.now());
    }
    if (!qualified) return;
    session->owner_retirement_in_flight = true;
  }
  Result<void> retired = Result<void>::Err(ErrorDTO{"recovery_unavailable", "Gripper retirement failed", {}});
  try { retired = backend_.retire_rebuilt_unknown(id, command_id, generation, owner); } catch (...) {}
  {
    std::lock_guard lock(session->mutex);
    session->owner_retirement_in_flight = false;
    if (retired.ok() && session->dispatch_result && session->dispatch_result->command_id == command_id &&
        session->dispatch_result->generation == generation) {
      session->owner_retired = true;
      if (evidence->mode == GripperOwnerRecoveryProofMode::kMeasured)
        session->owner_observed_evidence = evidence->sample;
      session->owner_retirement_reason = evidence->mode == GripperOwnerRecoveryProofMode::kMeasured
          ? std::string(kOwnerRebuildObservedAtRest) : std::string(kOwnerRebuildNoFeedback);
    }
  }
}

ErrorDTO GripperParticipantEngine::unsupported_error() {
  return {kErrorUnsupportedCapability,
          "Motion control is unavailable on a gripper participant",
          {{"reason", "gripper_motion_control_unsupported"}}};
}
std::uint64_t GripperParticipantEngine::bump_control_command_epoch() {
  auto current = control_command_epoch_.load(std::memory_order_acquire);
  do {
    if (current == std::numeric_limits<std::uint64_t>::max())
      throw std::overflow_error("gripper control generation exhausted");
  } while (!control_command_epoch_.compare_exchange_weak(current, current + 1U));
  return current + 1U;
}
void GripperParticipantEngine::emit_event(KernelEvent event) {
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
    return AcknowledgeCompletedResultDTO{false, ErrorDTO{kErrorInvalidRequest,
        "Pneumatic command has not reached its final exit condition",
        {{"reason", "pneumatic_command_not_final"}}}};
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
    // The backend status is read with no engine lock held (as
    // get_recovery_assessment): Kernel Stop acceptance takes the session
    // mutex and must never wait behind this read.
    const auto status = backend_.get_gripper_status(session->authority.gripper().command_request.gripper_id);
    if (status.command_id != command_id || status.generation != generation ||
        (status.state != GripperCommandState::kCompleted && status.state != GripperCommandState::kFailed))
      return not_final();
  }
  // Consume the ordinary result only. Admission closed by a shared Stop
  // remains closed; only the established Reset/recovery path may reopen it.
  // Pneumatic delivery Failure itself never closes backend admission.
  std::lock_guard lock(session->mutex);
  session->ordinary_result_acknowledged = true;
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
  try { AdvanceGripperOwnerRecovery(); } catch (...) { /* Recovery remains pending. */ }
  return backend_.get_gripper_status(id);
}
bool GripperParticipantEngine::rebuilt_gripper_unknown_pending(
    const std::string& id, std::uint64_t command_id, std::uint64_t generation) const {
  return backend_.rebuilt_unknown_pending(id, command_id, generation);
}
Result<std::uint64_t> GripperParticipantEngine::stop_gripper(const std::string& id,
                                                             const std::uint64_t command_id,
                                                             const std::uint64_t generation) {
  if (backend_.gripper_actuation_kind(id) == GripperActuationKind::kPneumatic)
    return Result<std::uint64_t>::Err(ErrorDTO{kErrorInvalidRequest,
        "Pneumatic output transactions do not participate in Stop containment",
        {{"reason", "pneumatic_stop_not_applicable"}}});
  const auto before = backend_.get_gripper_status(id);
  if (before.gripper_id != id || command_id == 0U || before.command_id != command_id ||
      before.generation != generation || before.state != GripperCommandState::kExecuting)
    return Result<std::uint64_t>::Err(ErrorDTO{"stale_gripper_state",
                                               "Gripper changed before scoped Stop",
                                               {{"reason", "stale_gripper_state"}}});
  backend_.invalidate_gripper_target_commands(id, GripperInvalidationReason::kStop);
  const auto after = backend_.get_gripper_status(id);
  if (after.gripper_id != id || after.command_id != command_id || after.generation == generation ||
      after.state != GripperCommandState::kIdle)
    return Result<std::uint64_t>::Err(ErrorDTO{"gripper_stop_unconfirmed",
                                               "Gripper Stop has no new idle generation",
                                               {{"reason", "gripper_stop_unconfirmed"}}});
  return Result<std::uint64_t>::Ok(after.generation);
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
    return Result<void>::Err(ErrorDTO{"stale_gripper_state",
                                      "Gripper changed before scoped Reset",
                                      {{"reason", "stale_gripper_state"}}});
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
        ErrorDTO{kErrorInvalidRequest,
                 "Prepared capability command requires one immutable participant",
                 {{"reason", "prepared_command_participant_missing"}}});
  }
  const auto verified = VerifyPreparedOperationParticipant(
      *request.participant, request.binding, request.gripper().stop_readiness,
      request.gripper().retained_default_stop_limits, request.gripper().stop_node_category);
  if (!verified.ok()) {
    return Result<std::uint64_t>::Err(verified.error());
  }
  const auto actuation = gripper_actuation_kind(request.binding.value().command_target_id.value());
  const auto output = gripper_output_mode(request.binding.value().command_target_id.value());
  if (output == GripperOutputMode::kNone && actuation != GripperActuationKind::kPneumatic)
    return Result<std::uint64_t>::Err(ErrorDTO{kErrorInvalidRequest,
        "No output is only supported for a strict pneumatic target",
        {{"reason", "gripper_output_mode_invalid"}}});
  if (!std::holds_alternative<PreparedCapabilityCommandDTO>(request.participant->payload) ||
      !prepared_command_matches_private_request(*request.participant, request.binding.value(),
                                                request.gripper().command_request, actuation, output)) {
    return Result<std::uint64_t>::Err(
        ErrorDTO{kErrorInvalidRequest,
                 "Prepared capability command differs from its compiled private request",
                 {{"reason", "prepared_command_authority_mismatch"}}});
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
        ErrorDTO{kErrorInternalError,
                 "Prepared capability-command session allocation failed",
                 {{"reason", "prepared_command_session_allocation_failed"}}});
  }
  session->actuation = actuation;
  session->engine_owner = recovery_identity_;
  session->state = ResolvedPreparedCapabilityCommandStateDTO::kPrepared;
  session->backend_prepare_result = std::move(prepared.value());

  return detail::AdmitPreparedCommandSession(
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
        const auto status = get_gripper_status(target);
        return status.state == GripperCommandState::kExecuting &&
               status.command_id == command_id && status.generation == generation;
      });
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
        ErrorDTO{kErrorMissingReference,
                 "Prepared capability-command session is not resident",
                 {{"reason", "prepared_command_session_missing"}}});
  }
  std::lock_guard lock(session->mutex);
  if (session->preparation_id != preparation_id) {
    return Result<ResolvedPreparedCapabilityCommandSnapshotDTO>::Err(
        ErrorDTO{kErrorMissingReference,
                 "Prepared capability-command identity is stale",
                 {{"reason", "prepared_command_identity_mismatch"}}});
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
        ErrorDTO{kErrorMissingReference,
                 "Prepared capability-command session is not resident",
                 {{"reason", "prepared_command_session_missing"}}});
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
    dispatched = GripperCommandResultDTO{
        false, 0U, 0U,
        ErrorDTO{
            kErrorExecutionRejected,
            "Capability-command backend threw during dispatch",
            {{"reason", "prepared_command_dispatch_exception"}, {"exception", exception.what()}}}};
  } catch (...) {
    dispatched =
        GripperCommandResultDTO{false, 0U, 0U,
                                ErrorDTO{kErrorExecutionRejected,
                                         "Capability-command backend threw during dispatch",
                                         {{"reason", "prepared_command_dispatch_exception"},
                                          {"exception", reason_codes::kUnknownNonStdException}}}};
  }
  {
    std::lock_guard lock(session->mutex);
    session->admission_token.store(2, std::memory_order_release);
    dispatched.late_cancel_slot = session->late_cancel_slot;
    session->RecordDispatch(dispatched);
  }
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
  const auto refuse = [&](const std::string& reason, const std::string& message) {
    result.error = ErrorDTO{kErrorExecutionRejected, message, {{"reason", reason}}};
    if (stage.stage_index < stage.participant_stop_plan.stage_commands.size()) {
      for (const auto& expected : stage.participant_stop_plan.stage_commands[stage.stage_index]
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
  if (!session)
    return refuse("gripper_stop_session_missing", "Gripper Stop has no resident preparation");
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
    return refuse("gripper_stop_command_mismatch", "Gripper Stop names another prepared command");
  const auto valid = ValidateResolvedParticipantStopStage(
      stage, budget, authority.gripper().stop_readiness.value().resolved_stop_base_plan, authority.binding,
      authority.gripper().retained_default_stop_limits, authority.gripper().stop_node_category, participant->resources);
  if (!valid.ok()) {
    return refuse("gripper_stop_stage_invalid", valid.error().message);
  }
  if (session->translated_stop) {
    if (session->translated_stop->request == stage) return *session->translated_stop;
    const auto& prior = *session->translated_stop;
    if (prior.request.stop_event_id != stage.stop_event_id ||
        prior.outcome == ParticipantStopStageOutcomeDTO::kSucceeded ||
        prior.request.stage_index >= stage.stage_index)
      return refuse("gripper_stop_identity_conflict", "Another Stop already fenced this command");
  }
  if (cancellation.stop_requested())
    return refuse("gripper_stop_cancelled_before_effect", "Gripper Stop was cancelled before effect");
  const bool pneumatic = session->actuation == GripperActuationKind::kPneumatic;
  if (pneumatic)
    return refuse("pneumatic_stop_not_applicable",
                  "Pneumatic output transactions do not participate in Stop containment");
  if (session->state != ResolvedPreparedCapabilityCommandStateDTO::kDispatchRequested &&
      session->state != ResolvedPreparedCapabilityCommandStateDTO::kDispatched &&
      !(pneumatic && session->state == ResolvedPreparedCapabilityCommandStateDTO::kDispatchFailed))
    return refuse("gripper_stop_command_not_dispatched", "Gripper Stop has no dispatched command");
  const auto& command = stage.participant_stop_plan.stage_commands.at(stage.stage_index).resolved_stage;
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
    return refuse("gripper_stop_policy_mismatch", "Gripper Stop requires its logical-cancellation policy");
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
  if (before.gripper_id != id)
    return refuse("gripper_stop_target_unavailable", "Gripper Stop target status is unavailable");
  if (!pneumatic && dispatch_result &&
      (!dispatch_result->accepted || dispatch_result->error ||
       before.command_id != dispatch_result->command_id ||
       before.generation != dispatch_result->generation))
    return refuse("gripper_stop_backend_command_mismatch", "Gripper Stop target names another backend command");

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
    auto failed = refuse("gripper_stop_generation_unavailable",
                         "Gripper command target did not publish its generation fence");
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
      result, authority.gripper().stop_readiness.value().resolved_stop_base_plan, authority.binding,
      authority.gripper().retained_default_stop_limits, authority.gripper().stop_node_category, participant->resources);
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
    return Result<void>::Err(ErrorDTO{kErrorMissingReference,
                                      "Prepared capability-command session is not resident",
                                      {{"reason", "prepared_command_session_missing"}}});
  }
  std::lock_guard lock(session->mutex);
  return session->CancelBeforeDispatch(preparation_id);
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
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        ErrorDTO{kErrorInvalidRequest,
                 "Addressed Stop settlement handoff is incomplete",
                 {{"reason", "addressed_participant_stop_settlement_handoff_invalid"}}});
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
      return Result<AddressedParticipantStopSettlementDTO>::Err(
          ErrorDTO{kErrorMissingReference,
                   "Addressed Stop names a stale prepared capability command",
                   {{"reason", "addressed_participant_stop_execution_mismatch"},
                    {"requested_execution_id", std::to_string(request.execution_id)},
                    {"current_execution_id", std::to_string(command_session->preparation_id)}}});
    }
    if (!request.effect_prevented_before_dispatch) {
      const auto valid_containment = ValidateParticipantStopStageResult(
          containment, command_session->authority.gripper().stop_readiness.value().resolved_stop_base_plan,
          command_session->authority.binding,
          command_session->authority.gripper().retained_default_stop_limits,
          command_session->authority.gripper().stop_node_category, participant->resources);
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
      return Result<AddressedParticipantStopSettlementDTO>::Err(
          ErrorDTO{kErrorInvalidRequest,
                   "A different Stop already owns the capability-command terminal",
                   {{"reason", "addressed_participant_stop_identity_conflict"}}});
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
      // Stop's recovery (apply_recovery_action) or the operation Reset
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
      assessment.containing_stage_id = stage.participant_stop_plan.stage_commands[stage.stage_index]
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
    // D17, B §2: the published assessment changed (the Stop's settlement is
    // what `get_recovery_assessment` now returns), raised as the motion
    // engine raises it (`ExecutionKernel::publish_recovery_assessment_locked`)
    // so the Kernel owes the operation's publication and the facts push it.
    // After the unlock: the Kernel's handler takes its own state lock.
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
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        ErrorDTO{kErrorMissingReference,
                 "Addressed Stop names no resident prepared capability command",
                 {{"reason", "addressed_participant_stop_command_session_missing"}}});
  }

  return Result<AddressedParticipantStopSettlementDTO>::Err(unsupported_error());
}

KernelRecoveryAssessmentDTO GripperParticipantEngine::get_recovery_assessment() const {
  try { AdvanceGripperOwnerRecovery(); } catch (...) { /* Recovery remains pending. */ }
  std::shared_ptr<PreparedCapabilityCommandSession> command_session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    command_session = active_prepared_command_session_.load();
  }
  if (!command_session) return {};
  {
    std::lock_guard session_lock(command_session->mutex);
    if (command_session->stop_settlement && !command_session->stop_recovery_consumed) {
      auto assessment = command_session->stop_settlement->recovery_assessment;
      assessment.eligible_close = true;
      return assessment;
    }
  }
  const auto observed =
      backend_.get_gripper_status(command_session->authority.gripper().command_request.gripper_id);
  std::lock_guard session_lock(command_session->mutex);
  // A Stop may have installed exact settlement while the backend was observed.
  if (command_session->stop_settlement && !command_session->stop_recovery_consumed) {
    auto assessment = command_session->stop_settlement->recovery_assessment;
    assessment.eligible_close = true;
    return assessment;
  }
  return command_session->assess_close(observed, clock_.now(), control_command_epoch_.load());
}
KernelRecoveryActionResultDTO GripperParticipantEngine::apply_recovery_action(
    const KernelRecoveryActionRequestDTO& request) {
  std::shared_ptr<PreparedCapabilityCommandSession> command_session;
  {
    std::lock_guard lock(prepared_command_session_mutex_);
    command_session = active_prepared_command_session_.load();
  }
  if (command_session) {
    std::optional<GripperCommandStatusDTO> observed;
    bool ordinary_close = false;
    if (request.action == RecoveryAction::kCloseOperation) {
      std::lock_guard session_lock(command_session->mutex);
      ordinary_close = !command_session->stop_settlement || command_session->stop_recovery_consumed;
    }
    if (ordinary_close)
      observed = backend_.get_gripper_status(command_session->authority.gripper().command_request.gripper_id);
    std::optional<KernelRecoveryAssessmentDTO> addressed_assessment;
    std::optional<KernelRecoveryAssessmentDTO> resulting_assessment;
    std::optional<ErrorDTO> rejection;
    {
      std::lock_guard session_lock(command_session->mutex);
      if (command_session->stop_settlement.has_value() &&
          !command_session->stop_recovery_consumed) {
        addressed_assessment = command_session->stop_settlement->recovery_assessment;
        addressed_assessment->eligible_close = true;
        RecoveryAuthorityCapture capture;
        capture.control_command_epoch = addressed_assessment->control_command_epoch;
        const auto decision = evaluate_recovery_admission(request, capture, *addressed_assessment);
        if (!decision.admitted) {
          rejection = recovery_action_rejection_error(request, *addressed_assessment,
                                                      decision.rejection_reason);
        } else if (auto reopened =
                       command_session->state !=
                               ResolvedPreparedCapabilityCommandStateDTO::kDispatched
                           ? Result<void>::Ok()
                           : backend_.try_authorize_gripper_target_commands(
                                 command_session->authority.gripper().command_request.gripper_id);
                   !reopened.ok()) {
          // A dispatched command's Stop settlement may not have reopened
          // admission before its cancel terminal. Consuming that Stop
          // (Resume/replan or close) is the next reopen point; until the
          // terminal, refuse cleanly with the backend's typed reason.
          rejection = reopened.error();
        } else {
          command_session->stop_recovery_consumed = true;
          KernelRecoveryAssessmentDTO next;
          next.assessment_revision = addressed_assessment->assessment_revision + 1U;
          next.assessed_at_ns = clock_.now();
          next.control_command_epoch = bump_control_command_epoch();
          next.execution_state = ExecutionState::kIdle;
          next.recovery_class = RecoveryClass::kNone;
          next.status = RecoveryAssessmentStatus::kUnavailable;
          next.reason_code = reason_codes::kRecoveryNoneActive;
          resulting_assessment = std::move(next);
        }
      } else if (request.action == RecoveryAction::kCloseOperation) {
        addressed_assessment =
            command_session->assess_close(observed, clock_.now(), control_command_epoch_.load());
        RecoveryAuthorityCapture capture;
        capture.control_command_epoch = addressed_assessment->control_command_epoch;
        const auto decision = evaluate_recovery_admission(request, capture, *addressed_assessment);
        if (!decision.admitted) {
          rejection = recovery_action_rejection_error(request, *addressed_assessment,
                                                      decision.rejection_reason);
        } else {
          // Consume local ownership only; backend admission, attachment and faults persist.
          command_session->ordinary_result_acknowledged = true;
          KernelRecoveryAssessmentDTO next;
          next.assessment_revision = addressed_assessment->assessment_revision + 1U;
          next.assessed_at_ns = clock_.now();
          next.control_command_epoch = bump_control_command_epoch();
          next.reason_code = "operation_closed";
          resulting_assessment = std::move(next);
        }
      }
    }
    if (addressed_assessment.has_value()) {
      KernelEvent event;
      event.execution_id = addressed_assessment->execution_id;
      event.timestamp_ns = clock_.now();
      event.details = {
          {"request_key", RequestKeyText(request.request_key)},
          {"action", recovery_action_name(request.action)},
          {"principal_id", request.principal_id},
          {"assessment_revision", std::to_string(addressed_assessment->assessment_revision)},
          {"stop_event_id", std::to_string(addressed_assessment->stop_event_id)}};
      if (rejection.has_value()) {
        event.type = KernelEventType::kRecoveryActionRejected;
        event.error = rejection;
        event.details.insert(rejection->details.begin(), rejection->details.end());
        emit_event(std::move(event));
        return KernelRecoveryActionResultDTO{request.request_key, request.action, false,
                                             *addressed_assessment, std::move(rejection)};
      }
      event.type = KernelEventType::kRecoveryActionAccepted;
      event.from_state = ExecutionState::kStopped;
      event.to_state = ExecutionState::kIdle;
      event.details["backend_reset_performed"] = "false";
      event.details["reason_code"] = "recovery_action_accepted";
      emit_event(std::move(event));
      return KernelRecoveryActionResultDTO{request.request_key, request.action, true,
                                           *resulting_assessment, std::nullopt};
    }
  }
  return KernelRecoveryActionResultDTO{request.request_key,
                                       request.action,
                                       false,
                                       {},
                                       ErrorDTO{"recovery_unavailable",
                                                "No command recovery assessment is active",
                                                {{"reason", "recovery_assessment_unavailable"}}}};
}

}  // namespace manyforge::core
