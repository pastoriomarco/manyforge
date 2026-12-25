#include "resource_addressed_execution_kernel_internal.hpp"
#include <manyforge_core/execution_recovery_support.hpp>
#include <manyforge_core/types/reason_codes.hpp>

namespace manyforge::core {

namespace {
bool recovery_request_names_assessment(const KernelRecoveryActionRequestDTO& request,
                                       const KernelRecoveryAssessmentDTO& assessment) {
  return request.expected_assessment_revision == assessment.assessment_revision &&
         request.expected_control_command_epoch == assessment.control_command_epoch &&
         request.expected_execution_id == assessment.execution_id;
}
bool recovery_requests_match(const KernelRecoveryActionRequestDTO& left,
                             const KernelRecoveryActionRequestDTO& right) {
  return left.request_key == right.request_key && left.action == right.action &&
         left.principal_id == right.principal_id &&
         left.expected_assessment_revision == right.expected_assessment_revision &&
         left.expected_control_command_epoch == right.expected_control_command_epoch &&
         left.expected_execution_id == right.expected_execution_id &&
         left.reason == right.reason && left.fresh_motion_attempt == right.fresh_motion_attempt;
}
}  // namespace

// Stop facts of one operation, read from its participants' stop states (K20).
bool ResourceAddressedExecutionKernel::any_participant_stopping(
    const ActiveOperation& operation) noexcept {
  return std::any_of(operation.participants.begin(), operation.participants.end(),
                     [](const auto& row) { return row.stop.phase == StopPhase::kStopping; });
}

// C16: `stopping` if any participant stops, else `failed` if any failed, else
// `stopped`; empty when no Stop covered the operation.
std::string_view ResourceAddressedExecutionKernel::operation_stop_phase(
    const ActiveOperation& operation) noexcept {
  if (!operation.state.stop_event_id) return {};
  bool failed = false;
  for (const auto& row : operation.participants) {
    if (row.stop.phase == StopPhase::kStopping) return to_string(StopPhase::kStopping);
    failed = failed || row.stop.phase == StopPhase::kFailed;
  }
  return to_string(failed ? StopPhase::kFailed : StopPhase::kStopped);
}

// The containing stage id of the first stopped participant (by ordinal),
// read from its executed plan by index; empty when none.
std::string ResourceAddressedExecutionKernel::operation_containing_stage_id(
    const ActiveOperation& operation) {
  for (const auto& row : operation.participants) {
    const auto& stop = row.stop;
    if (stop.phase != StopPhase::kStopped || stop.containing_stage == kNoStopStage ||
        stop.plan == nullptr || stop.containing_stage >= (*stop.plan)->stage_commands.size())
      continue;
    return (*stop.plan)->stage_commands[stop.containing_stage]
        .resolved_stage.stop_escalation_stage_id.value();
  }
  return {};
}

// K6 `requested_controlled_stop_succeeded`, identical in effect to the base
// test (2bf4744a kstop:2552-2582): the Stop ended nominal (every participant
// contained, not escalated, no error) and, for every motion participant whose
// fault plan carries the runtime-collision fault profile, every authoritative
// stage result of its attempt succeeded without error, was dispatched, ran
// the fault plan and was a controlled motion stop; at least one such result.
// The attempt's results are the participant's own Stop work (reset at G4),
// which replaces the base's match on the certificate's Stop identity.
bool ResourceAddressedExecutionKernel::requested_controlled_stop_succeeded(
    const ActiveOperation& operation) noexcept {
  return std::all_of(
      operation.participants.begin(), operation.participants.end(), [](const auto& row) {
        const auto& stop = row.stop;
        if (stop.phase != StopPhase::kStopped || stop.escalated || stop.error) return false;
        if (row.payload_kind != OperationParticipantPayloadKind::kMotion || !row.fault_stop_plan ||
            !(*row.fault_stop_plan)->participant_stop_profile ||
            (*row.fault_stop_plan)->participant_stop_profile_purpose !=
                ParticipantStopProfilePurposeDTO::kFault)
          return false;
        bool succeeded = false;
        for (const auto& retained : row.stop_work.retained_results) {
          if (!retained.authoritative) continue;
          const auto& result = retained.result;
          const auto& stage = result.request;
          if (result.error || result.outcome != ParticipantStopStageOutcomeDTO::kSucceeded ||
              result.attempt_disposition != StopStageAttemptDispositionDTO::kDispatched ||
              !row.fault_stop_plan->matches(stage.participant_stop_plan) ||
              stage.stage_index >= stage.participant_stop_plan->stage_commands.size())
            return false;
          const auto& command = stage.participant_stop_plan->stage_commands[stage.stage_index];
          if (command.resolved_stage.containment_command.command_kind !=
                  StopContainmentCommandKind::kMotionControlledStop ||
              command.resolved_stage.command_qualification.stop_action_class !=
                  StopActionClass::kControlled)
            return false;
          succeeded = true;
        }
        return succeeded;
      });
}

Result<OperationStateDTO> ResourceAddressedExecutionKernel::get_operation_state(
    const OperationNumber& operation_id) const {
  auto projection = get_operation_projection(operation_id);
  if (!projection.ok()) {
    return Result<OperationStateDTO>::Err(std::move(projection.error()));
  }
  return Result<OperationStateDTO>::Ok(std::move(projection.value().operation));
}

OperationReadProjectionDTO ResourceAddressedExecutionKernel::operation_projection_locked(
    const OperationStateDTO& state, const bool active, const bool control_pending) const {
  // Residency is the Kernel's authority over the operation, not table
  // membership. A retired manual operation still holds its cell-admission
  // claim until the owner releases it (advancing the admission generation);
  // publishing non-resident earlier lets a reader capture a generation that
  // the pending release is about to invalidate.
  const bool resident = active || (manual_operation_claim_.has_value() &&
                                   manual_operation_claim_->intent.owner_transaction_id ==
                                       CellAdmissionOwnerTransactionId(state.operation_id));
  const auto control = std::find_if(
      control_replay_ledger_.begin(), control_replay_ledger_.end(), [&](const auto& entry) {
        return entry.accepted.operation_id == state.operation_id;
      });
  return {state, resident,
          control == control_replay_ledger_.end() ? std::nullopt : std::optional(control->accepted),
          control_pending};
}

Result<OperationReadProjectionDTO> ResourceAddressedExecutionKernel::get_operation_projection(
    const OperationNumber& operation_id) const {
  if (!operation_id.nonzero()) {
    return reject<OperationReadProjectionDTO>(ErrorReason::operation_id_empty, ErrorCode::kInvalidRequest);
  }
  std::lock_guard state_lock(state_mutex_);
  const auto* active_operation = find_active_operation_locked(operation_id);
  if (active_operation != nullptr) {
    auto projection = operation_projection_locked(active_operation->state, true,
                                                  active_operation->pending_control.has_value());
    fill_participant_stop_observations(active_operation->participants, projection.operation);
    projection.recovery = active_operation->current_recovery();
    return Result<OperationReadProjectionDTO>::Ok(std::move(projection));
  }
  if (const auto* pending = find_pending_motion_operation_locked(operation_id);
      pending && (!pending->blend_token || pending->blend_token->blend_decision() ==
                                              ExecutionDispatchToken::BlendDecision::kAccepted)) {
    auto projection =
        operation_projection_locked(pending->state, true, pending->pending_control.has_value());
    if (pending->blend_token) {
      // Cancel can read the accepted operation before its worker publishes
      // the transfer. Stop uses this same decision under the owner lock.
      auto& state = projection.operation;
      state.state = state.participants.front().state = OperationStateKind::kExecuting;
      state.participants.front().prepared_used = true;
    }
    return Result<OperationReadProjectionDTO>::Ok(std::move(projection));
  }
  const auto historical = historical_operations_.find(operation_id);
  if (historical != historical_operations_.end()) {
    auto projection = operation_projection_locked(historical->operation, false, false);
    projection.recovery = historical->retirement_recovery;
    return Result<OperationReadProjectionDTO>::Ok(std::move(projection));
  }
  return reject<OperationReadProjectionDTO>(ErrorReason::operation_not_resident, ErrorCode::kMissingReference);
}

std::vector<OperationStateDTO> ResourceAddressedExecutionKernel::get_resident_operations(
    const std::optional<ProgramRunNumber>& program_run_id) const {
  std::lock_guard state_lock(state_mutex_);
  std::vector<OperationStateDTO> operations;
  operations.reserve(active_operations_.size());
  for (const auto& [operation_id, operation] : active_operations_) {
    static_cast<void>(operation_id);
    if (operation->state.program_run_id == program_run_id) {
      operations.push_back(operation->state);
      fill_participant_stop_observations(operation->participants, operations.back());
      for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
        if (!slot->empty() && !slot->mapped()->blend_token) operations.push_back(slot->mapped()->state);
    }
  }
  return operations;
}

std::optional<RequestKey> ResourceAddressedExecutionKernel::resident_operation_submit_key(
    const OperationNumber& operation_id) const {
  std::lock_guard state_lock(state_mutex_);
  const auto* operation = find_active_operation_locked(operation_id);
  if (operation == nullptr) {
    operation = find_pending_motion_operation_locked(operation_id);
    if (operation && operation->blend_token) return std::nullopt;
  }
  if (operation == nullptr)
    return std::nullopt;
  return operation->intent.request_context.request_key;
}

namespace {

// Every identity the entry carries is within the table's bound, and so is
// its participant count; otherwise the entry carries no alarm facts.
[[nodiscard]] bool operation_table_entry_bounded(const OperationStateDTO& state) {
  const auto bounded = [](const std::string& text) {
    return text.size() <= kOperationTableMaximumIdentityBytes;
  };
  if (state.participants.size() > kOperationTableMaximumParticipants ||
      !bounded(state.program_binding_id.value()))
    return false;
  // The copy under the lock stays bounded: at most 16 resources per
  // participant on average (the alarm subject keeps 16 of the union).
  std::size_t resources = 0U;
  for (const auto& participant : state.participants) {
    resources += participant.resources.size();
    if (resources > kOperationTableMaximumParticipants * kOperationTableMaximumSubjectResources)
      return false;
    for (const auto& resource : participant.resources)
      if (!bounded(resource.value())) return false;
    if (participant.terminal_error && !bounded(participant.terminal_error->code)) return false;
  }
  return true;
}

// Memory copy under the Kernel lock: bounded strings only (checked above).
void copy_operation_table_facts(const OperationStateDTO& state, OperationTableEntryDTO& entry) {
  entry.program_binding_id = state.program_binding_id.value();
  entry.program_run_id = state.program_run_id;
  for (const auto& participant : state.participants) {
    entry.resources.insert(entry.resources.end(), participant.resources.begin(),
                           participant.resources.end());
    OperationTableParticipantDTO facts{participant.state, participant.execution_scope.has_value(),
                                       participant.terminal_error.has_value(),
                                       participant.terminal_error
                                           ? participant.terminal_error->reason
                                           : std::nullopt,
                                       std::nullopt};
    if (participant.terminal_fact) {
      const auto& fact = *participant.terminal_fact;
      facts.terminal_fact = OperationTableTerminalFactDTO{
          fact.kind, fact.effect,
          !fact.error ? OperationTableFactError::kNone
          : participant.terminal_error && same_error(*fact.error, *participant.terminal_error)
              ? OperationTableFactError::kSameAsTerminalError
              : OperationTableFactError::kDifferent};
    }
    entry.participants.push_back(std::move(facts));
  }
  if (!state.participants.empty() && state.participants.front().terminal_error) {
    const auto& error = *state.participants.front().terminal_error;
    entry.terminal_error = OperationTableErrorDTO{error.code, error.reason};
  }
}

}  // namespace

OperationTableDTO ResourceAddressedExecutionKernel::get_operation_table() const {
  // Runs on the event-stream writer's thread, once per round. One section,
  // memory only: every resident operation is checked (at most
  // `request_replay_capacity`), at most `kOperationTableMaximumEntries`
  // bounded entries are copied, and at most
  // `kOperationTableMaximumResidentEntries` resident operations' states
  // (the copy a `read` makes, once per listed operation).
  OperationTableDTO table;
  struct Candidate final {
    const ActiveOperation* operation;
    std::optional<OperationTableRuntimeMonitorStopDTO> monitor_stop;
  };
  std::vector<Candidate> candidates;
  std::unique_lock state_lock(state_mutex_);
  table.change = operation_change_;
  const auto& records = stop_events_.records;
  const auto consider = [&](const ActiveOperation& operation) {
    // A pre-dispatch abort between its two sections (provider cancellations
    // out) is not listed: its second section retires it or keeps it resident.
    if (operation.pre_dispatch_cancellation_in_flight) return;
    const auto& state = operation.state;
    std::optional<OperationTableRuntimeMonitorStopDTO> monitor_stop;
    // Event n is at ring index (n - 1) mod R (as `read_stop`).
    if (state.stop_event_id && !records.empty()) {
      const auto& record = records[(state.stop_event_id->value() - 1U) % records.size()];
      if (record.event_id == *state.stop_event_id &&
          record.requested == StopKind::kRuntimeCollision)
        monitor_stop = OperationTableRuntimeMonitorStopDTO{record.reason, record.source_label,
                                                           record.request_key};
    }
    const bool fault = state.state == OperationStateKind::kFailed ||
                       state.state == OperationStateKind::kInterrupted ||
                       state.state == OperationStateKind::kInterventionRequired;
    if (fault || monitor_stop) candidates.push_back(Candidate{&operation, monitor_stop});
  };
  for (const auto& [operation_id, operation] : active_operations_) {
    static_cast<void>(operation_id);
    consider(*operation);
    for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
      if (!slot->empty() && !slot->mapped()->blend_token) consider(*slot->mapped());
  }
  table.faulted_total = candidates.size();
  const auto listed = std::min(candidates.size(), kOperationTableMaximumEntries);
  std::partial_sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(listed),
                    candidates.end(), [](const auto& left, const auto& right) {
                      return left.operation->state.operation_id <
                             right.operation->state.operation_id;
                    });
  table.faulted.reserve(listed);
  for (std::size_t index = 0U; index < listed; ++index) {
    const auto& operation = *candidates[index].operation;
    const auto& state = operation.state;
    auto& entry = table.faulted.emplace_back();
    entry.operation_id = state.operation_id;
    entry.operation_revision = state.operation_revision;
    entry.state = state.state;
    entry.stop_event_id = state.stop_event_id;
    if (operation.pending_control) entry.pending_control = operation.pending_control->accepted.control;
    entry.runtime_monitor_stop = candidates[index].monitor_stop;
    entry.complete = operation_table_entry_bounded(state);
    if (entry.complete) copy_operation_table_facts(state, entry);
  }
  // OD-213: every resident operation as `read` projects it (the active set:
  // with its participants' Stop observations; a takeover slot: as read
  // finds it), lowest ids first, at most `kOperationTableMaximumResidentEntries`.
  struct Resident final {
    OperationNumber operation_id;
    const ActiveOperation* operation;
    bool active;
  };
  std::vector<Resident> residents;
  for (const auto& [operation_id, operation] : active_operations_) {
    residents.push_back(Resident{operation_id, operation.get(), true});
    for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
      if (!slot->empty() && !slot->mapped()->blend_token)
        residents.push_back(Resident{slot->key(), slot->mapped().get(), false});
  }
  table.resident_total = residents.size();
  const auto resident_listed = std::min(residents.size(), kOperationTableMaximumResidentEntries);
  std::partial_sort(residents.begin(),
                    residents.begin() + static_cast<std::ptrdiff_t>(resident_listed),
                    residents.end(), [](const auto& left, const auto& right) {
                      return left.operation_id < right.operation_id;
                    });
  residents.erase(residents.begin() + static_cast<std::ptrdiff_t>(resident_listed), residents.end());
  table.resident.reserve(resident_listed);
  for (const auto& resident : residents) {
    auto& row = table.resident.emplace_back(
        OperationTableResidentDTO{OperationReadProjectionDTO{resident.operation->state}});
    auto& projection = row.projection;
    if (resident.active) {
      fill_participant_stop_observations(resident.operation->participants, projection.operation);
      projection.recovery = resident.operation->current_recovery();
    }
    projection.resident = true;
    projection.control_pending = resident.operation->pending_control.has_value();
  }
  // `last_control` as `operation_projection_locked` finds it (the ledger's
  // first entry of the operation), in one pass over the ledger.
  for (const auto& control : control_replay_ledger_) {
    const auto found = std::lower_bound(
        residents.begin(), residents.end(), control.accepted.operation_id,
        [](const auto& resident, const auto& id) { return resident.operation_id < id; });
    if (found == residents.end() || found->operation_id != control.accepted.operation_id) continue;
    auto& last_control =
        table.resident[static_cast<std::size_t>(found - residents.begin())].projection.last_control;
    if (!last_control) last_control = control.accepted;
  }
  state_lock.unlock();
  for (auto& entry : table.faulted) {
    auto& resources = entry.resources;
    std::sort(resources.begin(), resources.end());
    resources.erase(std::unique(resources.begin(), resources.end()), resources.end());
    entry.resource_total = resources.size();
    if (resources.size() > kOperationTableMaximumSubjectResources)
      resources.erase(resources.begin() +
                          static_cast<std::ptrdiff_t>(kOperationTableMaximumSubjectResources),
                      resources.end());
  }
  return table;
}

std::uint64_t ResourceAddressedExecutionKernel::get_operation_change() const {
  std::lock_guard state_lock(state_mutex_);
  return operation_change_;
}

std::vector<OperationReadProjectionDTO>
ResourceAddressedExecutionKernel::get_latest_manual_operations(
    const std::vector<ProgramTargetReferenceDTO>& targets) const {
  const auto on_target = [](const OperationStateDTO& state,
                            const ProgramTargetReferenceDTO& target) {
    return !state.program_run_id &&
           std::any_of(state.participants.begin(), state.participants.end(),
                       [&](const auto& participant) {
                         return participant.controllable_component_id == target.component_id &&
                                participant.command_target_id == target.command_target_id;
                       });
  };
  std::lock_guard state_lock(state_mutex_);
  std::vector<OperationReadProjectionDTO> result;
  for (const auto& target : targets) {
    const auto before = result.size();
    for (const auto& [id, operation] : active_operations_) {
      static_cast<void>(id);
      if (on_target(operation->state, target)) {
        result.push_back(operation_projection_locked(operation->state, true,
                                                     operation->pending_control.has_value()));
        fill_participant_stop_observations(operation->participants, result.back().operation);
        result.back().recovery = operation->current_recovery();
        for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
          if (!slot->empty() && !slot->mapped()->blend_token)
            result.push_back(operation_projection_locked(slot->mapped()->state, true,
                                                         slot->mapped()->pending_control.has_value()));
      }
    }
    if (result.size() != before) continue;
    const auto latest =
        std::find_if(historical_operations_.rbegin(), historical_operations_.rend(),
                     [&](const auto& operation) { return on_target(operation.operation, target); });
    if (latest != historical_operations_.rend())
      result.push_back(operation_projection_locked(latest->operation, false, false));
  }
  return result;
}

std::optional<std::vector<std::size_t>>
ResourceAddressedExecutionKernel::fresh_motion_node_indices_locked(
    const ActiveOperation& operation) const {
  if (operation.manual || !program_cycle_claim_run_ || !program_cycle_claim_run_->capture ||
      program_cycle_claim_run_->program_run_id != operation.state.program_run_id ||
      operation.participants.empty() ||
      operation.participants.size() != operation.state.participants.size())
    return std::nullopt;
  const auto& capture = *program_cycle_claim_run_->capture;
  if (!capture.table) return std::nullopt;
  std::vector<std::size_t> indices;
  for (std::size_t index = 0; index < operation.participants.size(); ++index) {
    const auto& participant = operation.participants[index];
    const auto& scope = operation.state.participants[index].execution_scope;
    if (participant.payload_kind != OperationParticipantPayloadKind::kMotion || !scope ||
        !scope->node_attempt_id.nonzero())
      return std::nullopt;
    const auto node = std::lower_bound(
        capture.table->nodes.begin(), capture.table->nodes.end(), scope->node_instance_id,
        [](const auto& row, const auto& id) { return row.instance_id < id; });
    if (node == capture.table->nodes.end() || node->instance_id != scope->node_instance_id ||
        node->owner_api != "kernel.operation")
      return std::nullopt;
    const auto node_index = static_cast<std::size_t>(node - capture.table->nodes.begin());
    if (node_index >= program_cycle_claim_run_->motion_continuations.size()) return std::nullopt;
    indices.push_back(node_index);
  }
  return indices;
}

MotionRetryEligibilityDTO ResourceAddressedExecutionKernel::operation_retry_eligibility_locked(
    const ActiveOperation& operation, const std::vector<KernelRecoveryAssessmentDTO>& assessments,
    const bool recovery_owner) const {
  const auto refuse = [](MotionRetryIneligibilityReason reason,
                         MotionRetryEffect effect = MotionRetryEffect::kEffectUncertain) {
    return MotionRetryEligibilityDTO{false, MotionRetryCause::kNotEligible, effect, reason};
  };
  if (operation.retry_run_ended)
    return refuse(MotionRetryIneligibilityReason::kProgramScopeRequired);
  if (cell_latched_locked()) return refuse(MotionRetryIneligibilityReason::kLatchPresent);
  if (operation.retry_eligibility_in_flight(recovery_owner))
    return refuse(MotionRetryIneligibilityReason::kOperationInFlight);
  if (operation.participants.size() != 1U) return {};
  if (assessments.empty() || assessments.size() != operation.participants.size() ||
      std::any_of(operation.participants.begin(), operation.participants.end(),
                  [](const auto& row) {
                    return row.payload_kind != OperationParticipantPayloadKind::kMotion;
                  }))
    return {};
  const bool collision = std::any_of(
      operation.participants.begin(), operation.participants.end(), [](const auto& row) {
        return row.runtime_collision_error.has_value() || row.component_fault_cause.has_value();
      });
  if (!collision) {
    if (operation.state.stop_event_id)
      return refuse(MotionRetryIneligibilityReason::kNotRetryableState);
    if (!std::all_of(assessments.begin(), assessments.end(), [](const auto& row) {
          return row.retry_eligibility.eligible &&
                 row.retry_eligibility.cause == MotionRetryCause::kPlanningNoEffect &&
                 row.retry_eligibility.effect == MotionRetryEffect::kKnownNoEffect;
        })) {
      const auto ineligible =
          std::find_if(assessments.begin(), assessments.end(),
                       [](const auto& row) { return !row.retry_eligibility.eligible; });
      return ineligible == assessments.end() ? MotionRetryEligibilityDTO{}
                                             : ineligible->retry_eligibility;
    }
    return {true, MotionRetryCause::kPlanningNoEffect, MotionRetryEffect::kKnownNoEffect,
            MotionRetryIneligibilityReason::kNone};
  }
  for (const auto& row : operation.participants) {
    if (row.component_fault_cause)
      return refuse(MotionRetryIneligibilityReason::kCollisionNotConclusive);
    if (!row.runtime_collision_error) continue;
    if (!conclusive_runtime_collision(*row.runtime_collision_error))
      return refuse(MotionRetryIneligibilityReason::kCollisionNotConclusive);
  }
  const auto stop_result = operation.terminal_stop_result();
  if (!stop_result) return refuse(MotionRetryIneligibilityReason::kStopNotSettled);
  if (*stop_result != StopEventResult::kStopped)
    return refuse(MotionRetryIneligibilityReason::kStopNotNominal,
                  MotionRetryEffect::kEffectObserved);
  if (!requested_controlled_stop_succeeded(operation))
    return refuse(MotionRetryIneligibilityReason::kStopNotControlled,
                  MotionRetryEffect::kEffectObserved);
  for (std::size_t index = 0U; index < assessments.size(); ++index) {
    const auto& row = assessments[index];
    if (row.stronger_authority_active)
      return refuse(MotionRetryIneligibilityReason::kStrongerAuthorityActive);
    if (row.execution_state != ExecutionState::kStopped ||
        row.recovery_class != RecoveryClass::kOrdinaryOperatorStop || !row.retry_admissible ||
        !row.backend_stop_confirmed || !row.observed_state_available || !row.observed_state_fresh ||
        !row.observed_state_at_rest || row.observed_state_valid_until_ns <= clock_.now() ||
        row.stop_event_id == 0U ||
        row.stop_event_id != operation.participants[index].stop.started_by.value())
      return refuse(MotionRetryIneligibilityReason::kObservationNotQualified,
                    MotionRetryEffect::kEffectObserved);
  }
  return {true, MotionRetryCause::kCollisionStopNominal, MotionRetryEffect::kEffectObserved,
          MotionRetryIneligibilityReason::kNone};
}

bool ResourceAddressedExecutionKernel::operation_close_eligible_locked(
    const ActiveOperation& operation, const std::vector<KernelRecoveryAssessmentDTO>& assessments,
    const bool closure_owner) const {
  if (operation.participants.empty() ||
      operation.participants.size() != operation.state.participants.size() ||
      operation.participants.size() != assessments.size() ||
      (!closure_owner &&
       (operation.recovery_effect_in_flight || operation.ordinary_commit_in_flight)) ||
      operation.stop_effect_in_flight || operation.pending_control ||
      operation.pre_dispatch_cancellation_in_flight || operation.dispatch_effect_in_flight() ||
      operation.reconciliation_in_flight() || operation.takeover_advance_in_flight ||
      !operation.pending_motion_takeover.empty() || !operation.next_motion_takeover.empty() ||
      operation.takeover_source || !operation.stop_allows_retirement())
    return false;
  const bool no_effect = operation.never_dispatched_and_quiescent() ||
                         (closure_owner && !operation.dispatch_barrier_released &&
                          !operation.state.stop_event_id &&
                          std::all_of(operation.participants.begin(), operation.participants.end(),
                                      [](const auto& row) {
                                        return !row.prepared_dispatch_released &&
                                               row.slot_state == ResourceSlotState::kTerminal;
                                      }));
  const auto rebuilt_unknown = [&](std::size_t index) {
    const auto& row = operation.participants[index];
    const auto& assessment = assessments[index];
    const auto& state = operation.state.participants[index];
    const auto* fact = selected_cause_terminal_fact(state);
    return row.engine && row.subordinate_id != 0U &&
           state.state == OperationStateKind::kInterventionRequired && fact &&
           fact->effect == ParticipantEffectKnowledge::kEffectUncertain &&
           assessment.execution_id == row.subordinate_id && assessment.eligible_close &&
           (assessment.reason_code == kOwnerRebuildObservedAtRest ||
            assessment.reason_code == kOwnerRebuildNoFeedback);
  };
  bool has_rebuilt_unknown = false;
  for (std::size_t index = 0; index < assessments.size(); ++index)
    has_rebuilt_unknown = has_rebuilt_unknown || rebuilt_unknown(index);
  const bool terminal_state =
      operation.state.state == OperationStateKind::kCompleted ||
      operation.state.state == OperationStateKind::kFailed ||
      operation.state.state == OperationStateKind::kStopped ||
      operation.state.state == OperationStateKind::kCancelledPreDispatch ||
      (operation.state.state == OperationStateKind::kInterventionRequired &&
       (no_effect || (!operation.state.stop_event_id && has_rebuilt_unknown) ||
        (operation.state.stop_event_id &&
         std::all_of(operation.state.participants.begin(), operation.state.participants.end(),
                     [](const auto& row) {
                       if (row.state == OperationStateKind::kStopped ||
                           row.state == OperationStateKind::kCompleted) return true;
                       const auto* fact = selected_cause_terminal_fact(row);
                       return row.state == OperationStateKind::kFailed && fact &&
                              is_settled_execution_failure(*fact);
                     }))));
  if (!terminal_state) return false;
  for (std::size_t index = 0; index < operation.participants.size(); ++index) {
    const auto& row = operation.participants[index];
    const auto& state = operation.state.participants[index];
    const auto& assessment = assessments[index];
    const auto* associated_fact = selected_cause_terminal_fact(state);
    if (!terminal(state.state) || row.preparation_borrow_in_flight() ||
        row.deferred_stop_settlement || assessment.stronger_authority_active ||
        (associated_fact &&
         associated_fact->effect == ParticipantEffectKnowledge::kEffectUncertain &&
         !rebuilt_unknown(index)))
      return false;
    if (row.ownership_transferred) {
      if (!associated_fact) return false;
      const auto& fact = *associated_fact;
      const bool moving = fact.kind == ParticipantExecutionFactKind::kPreemptedByReplacement &&
                          fact.effect == ParticipantEffectKnowledge::kEffectSettled;
      const bool effect_prevented =
          fact.effect == ParticipantEffectKnowledge::kNoEffect &&
          (fact.kind == ParticipantExecutionFactKind::kCancelledBeforeDispatch ||
           fact.kind == ParticipantExecutionFactKind::kLocalFailure);
      const bool stopped =
          fact.kind == ParticipantExecutionFactKind::kPreemptedByAddressedStop &&
          fact.effect == ParticipantEffectKnowledge::kEffectSettled &&
          operation.terminal_stop_result().has_value();
      // The exact owner CAS already detached this private row after moving
      // recognition, Stop settlement or local NoEffect cleanup. Preserve its
      // actual fact rather than manufacturing a moving-replacement outcome.
      if ((!moving && !effect_prevented && !stopped) || !row.resources.empty() || row.engine ||
          row.prepared_motion_engine || row.stop_execution_port || row.subordinate_id != 0U ||
          row.preparation_id != 0U || row.slot_state != ResourceSlotState::kTerminal)
        return false;
      continue;
    }
    // A Prepare refusal before an identity exists has no subordinate to retire.
    if (no_effect && row.preparation_id == 0U && row.subordinate_id == 0U) continue;
    if (!assessment.eligible_close) return false;
    // The participant's settlement names the event of its own attempt.
    if (operation.state.stop_event_id &&
        (!operation.terminal_stop_result() ||
         assessment.stop_event_id != row.stop.started_by.value()))
      return false;
  }
  return true;
}

Result<OperationRecoveryProjectionDTO>
ResourceAddressedExecutionKernel::get_operation_recovery_assessment(
    const OperationNumber& operation_id) const {
  if (!operation_id.nonzero()) {
    return reject<OperationRecoveryProjectionDTO>(ErrorReason::operation_id_empty, ErrorCode::kInvalidRequest);
  }
  std::shared_ptr<const OperationRecoveryProjectionDTO> published;
  {
    std::lock_guard state_lock(state_mutex_);
    const auto* operation = find_active_operation_locked(operation_id);
    if (operation != nullptr) published = operation->current_recovery();
  }
  if (published == nullptr)
    return reject<OperationRecoveryProjectionDTO>(ErrorReason::operation_recovery_unavailable, ErrorCode::kInvalidStateTransition);
  return Result<OperationRecoveryProjectionDTO>::Ok(*published);
}

namespace {
/// Whether the operation's participants can be assessed now: each still has
/// its engine or handed its physical ownership over, and no Stop effect runs.
template <typename Operation>
bool recovery_assessable(const Operation& operation) {
  return !operation.participants.empty() && !operation.stop_effect_in_flight &&
         std::all_of(operation.participants.begin(), operation.participants.end(),
                     [](const auto& row) { return row.engine != nullptr || row.ownership_transferred; });
}

/// One reading of an operation's engines: what it was begun on, and the
/// borrow that keeps them.
struct RecoveryReading final {
  OperationRevision revision;
  std::optional<StopEventId> stop_event_id;
  std::vector<IResolvedParticipantExecutionEngine*> engines;
  EngineBorrow borrow;
};

/// `state_mutex_` held, as for `same_engines` and `still_read`.
template <typename Operation>
RecoveryReading begin_recovery_reading(const Operation& operation) {
  RecoveryReading reading{
      operation.state.operation_revision, operation.state.stop_event_id, {}, {}};
  for (const auto& participant : operation.participants) {
    reading.engines.push_back(participant.engine);
    if (participant.engine != nullptr) reading.borrow.Add(participant.engine_slot);
  }
  return reading;
}

template <typename Operation>
bool same_engines(const Operation& operation, const RecoveryReading& reading) {
  return std::equal(operation.participants.begin(), operation.participants.end(),
                    reading.engines.begin(), reading.engines.end(),
                    [](const auto& row, const auto* engine) { return row.engine == engine; });
}

/// Whether the operation is still the one the reading was begun on.
template <typename Operation>
bool still_read(const Operation& operation, const RecoveryReading& reading) {
  return operation.state.operation_revision == reading.revision &&
         operation.state.stop_event_id == reading.stop_event_id &&
         recovery_assessable(operation) && same_engines(operation, reading);
}

/// Each engine's stored assessment, in order; the fixed one for a participant
/// without an engine. No lock held. nullopt: an engine's read failed.
std::optional<std::vector<KernelRecoveryAssessmentDTO>> read_engine_assessments(
    const std::vector<IResolvedParticipantExecutionEngine*>& engines) {
  std::vector<KernelRecoveryAssessmentDTO> assessments;
  assessments.reserve(engines.size());
  try {
    for (const auto* engine : engines) {
      if (engine) {
        assessments.push_back(engine->get_recovery_assessment());
        continue;
      }
      KernelRecoveryAssessmentDTO transferred;
      transferred.assessment_revision = 1U;
      transferred.execution_state = ExecutionState::kStopped;
      transferred.eligible_close = true;
      transferred.reason_code = "physical_ownership_transferred";
      assessments.push_back(std::move(transferred));
    }
  } catch (...) {
    return std::nullopt;
  }
  return assessments;
}
}  // namespace

void ResourceAddressedExecutionKernel::mark_recovery_assessment_locked(
    ActiveOperation& operation) noexcept {
  operation.recovery_assessment_changed = true;
  state_mutex_.owe_wake(recovery_assessment_wake_);
}

void ResourceAddressedExecutionKernel::mark_recovery_assessments_locked() noexcept {
  for (const auto& entry : active_operations_) mark_recovery_assessment_locked(*entry.second);
}

void ResourceAddressedExecutionKernel::end_recovery_effect_locked(
    ActiveOperation& operation) noexcept {
  operation.recovery_effect_in_flight = false;
  mark_recovery_assessment_locked(operation);
  NotifyExecutionEventChange();  // The reconcile lane retries.
}

bool ResourceAddressedExecutionKernel::publish_next_recovery_assessment(
    std::optional<OperationNumber>& last) {
  std::optional<RecoveryReading> reading;
  {
    std::lock_guard state_lock(state_mutex_);
    // The marked operations take turns, by id. One under a brief claim keeps
    // its mark: the claim's end wakes this thread.
    const auto marked = [](const auto& entry) {
      return entry.second->recovery_assessment_changed && !entry.second->briefly_claimed();
    };
    const auto next =
        last ? active_operations_.upper_bound(*last) : active_operations_.begin();
    auto found = std::find_if(next, active_operations_.end(), marked);
    if (found == active_operations_.end()) {
      found = std::find_if(active_operations_.begin(), next, marked);
      if (found == next) return false;
    }
    last = found->first;
    auto& operation = *found->second;
    operation.recovery_assessment_changed = false;
    // What makes it assessable again marks it again.
    if (!recovery_assessable(operation)) return true;
    reading.emplace(begin_recovery_reading(operation));
  }
  const auto assessments = read_engine_assessments(reading->engines);
  std::lock_guard state_lock(state_mutex_);
  reading->borrow.Release();
  auto* operation = find_active_operation_locked(*last);
  if (operation == nullptr || !same_engines(*operation, *reading)) {
    // The release of an engine that left meanwhile may have met this borrow.
    state_mutex_.owe_change_signal();
    if (operation != nullptr) operation->recovery_assessment_changed = true;
    return true;
  }
  if (operation->recovery_assessment_changed) return true;  // Read again.
  if (operation->briefly_claimed() || !still_read(*operation, *reading)) {
    operation->recovery_assessment_changed = true;
    return true;
  }
  if (!assessments) return true;
  auto recovery = operation_recovery_locked(*operation, *assessments);
  if (!recovery.ok()) return true;
  const auto& published = operation->published_recovery;
  const auto& next = recovery.value();
  if (!published || !operation->published_recovery_of_this_end() ||
      published->assessment.assessment_revision != next.assessment.assessment_revision) {
    state_mutex_.owe_change_signal();
  } else if (published->operation_revision != next.operation_revision ||
             published->stop_event_id != next.stop_event_id ||
             published->assessment.observed_state_valid_until_ns !=
                 next.assessment.observed_state_valid_until_ns) {
    // Only the operations fact carries these; no reader of the change signal does.
    PostExecutionFactMarks(kFactMarkOperations);
  } else {
    return true;
  }
  operation->published_recovery =
      std::make_shared<const OperationRecoveryProjectionDTO>(std::move(recovery.value()));
  operation->recovery_assessment_inputs = *assessments;
  operation->published_recovery_capture_order = operation->last_capture_order;
  return true;
}

Result<ResourceAddressedExecutionKernel::CurrentOperationRecovery>
ResourceAddressedExecutionKernel::current_operation_recovery(
    const OperationNumber& operation_id) const {
  if (!operation_id.nonzero())
    return reject<CurrentOperationRecovery>(ErrorReason::operation_id_empty, ErrorCode::kInvalidRequest);
  std::optional<RecoveryReading> reading;
  {
    std::lock_guard state_lock(state_mutex_);
    const auto* operation = find_active_operation_locked(operation_id);
    if (operation == nullptr || !recovery_assessable(*operation))
      return reject<CurrentOperationRecovery>(ErrorReason::operation_recovery_unavailable, ErrorCode::kInvalidStateTransition);
    reading.emplace(begin_recovery_reading(*operation));
  }
  auto assessments = read_engine_assessments(reading->engines);
  std::lock_guard state_lock(state_mutex_);
  reading->borrow.Release();
  const auto* operation = find_active_operation_locked(operation_id);
  if (operation == nullptr || !same_engines(*operation, *reading))
    state_mutex_.owe_change_signal();  // The release of an engine may have met this borrow.
  if (!assessments)
    return reject<CurrentOperationRecovery>(ErrorReason::operation_recovery_unavailable, ErrorCode::kInternalError);
  if (operation == nullptr || !still_read(*operation, *reading))
    return reject<CurrentOperationRecovery>(ErrorReason::operation_recovery_stale, ErrorCode::kStaleGeneration);
  auto projection = operation_recovery_locked(*operation, *assessments);
  if (!projection.ok()) return Result<CurrentOperationRecovery>::Err(projection.error());
  const bool published = operation->published_recovery &&
                         operation->published_recovery->assessment.assessment_revision ==
                             projection.value().assessment.assessment_revision;
  return Result<CurrentOperationRecovery>::Ok(CurrentOperationRecovery{
      std::move(projection.value()), std::move(*assessments), published});
}

std::shared_ptr<const OperationRecoveryProjectionDTO>
ResourceAddressedExecutionKernel::retirement_recovery_locked(const ActiveOperation& operation) const {
  // All Reset effects have settled. The participant results belong to
  // this attempt and are still present even though the engines are Idle.
  std::vector<KernelRecoveryAssessmentDTO> assessments;
  assessments.reserve(operation.participants.size());
  for (const auto& participant : operation.participants) {
    const auto& recovery = participant.stop_work.retirement_recovery;
    if (!recovery) return {};  // Admission allows one participant. A pre-preparation Stop has no execution to assess.
    assessments.push_back(*recovery);
  }
  auto read = operation_recovery_locked(operation, assessments);
  if (!read.ok()) return {};
  return std::make_shared<const OperationRecoveryProjectionDTO>(std::move(read.value()));
}

std::shared_ptr<const OperationRecoveryProjectionDTO>
ResourceAddressedExecutionKernel::retirement_recovery_locked(
    const ActiveOperation& operation, CurrentOperationRecovery reading) const {
  auto& assessment = reading.projection.assessment;
  const auto revision = recovery_revision_locked(operation, reading.participants, assessment);
  if (!revision) return {};
  assessment.assessment_revision = *revision;
  return std::make_shared<const OperationRecoveryProjectionDTO>(std::move(reading.projection));
}

bool ResourceAddressedExecutionKernel::recovery_reading_current_locked(
    const ActiveOperation& operation, const CurrentOperationRecovery& reading) const {
  const auto& assessment = reading.projection.assessment;
  return recovery_revision_locked(operation, reading.participants, assessment) ==
         std::optional(assessment.assessment_revision);
}

std::optional<std::uint64_t> ResourceAddressedExecutionKernel::recovery_revision_locked(
    const ActiveOperation& operation, const std::vector<KernelRecoveryAssessmentDTO>& assessments,
    const KernelRecoveryAssessmentDTO& assessment) const {
  if (!operation.published_recovery)
    return assessments.size() == 1U ? assessments.front().assessment_revision : 1U;
  const auto& published = operation.published_recovery->assessment;
  const auto& retained = operation.recovery_assessment_inputs;
  bool semantic_change = retained.size() != assessments.size() ||
                         recovery_assessment_semantically_differs(published, assessment);
  for (std::size_t index = 0; !semantic_change && index < assessments.size(); ++index)
    semantic_change =
        retained[index].assessment_revision != assessments[index].assessment_revision ||
        recovery_assessment_semantically_differs(retained[index], assessments[index]);
  if (!semantic_change) return published.assessment_revision;
  if (published.assessment_revision >= kMaximumKernelJsonInteger) return std::nullopt;
  return published.assessment_revision + 1U;
}

Result<OperationRecoveryProjectionDTO>
ResourceAddressedExecutionKernel::operation_recovery_locked(
    const ActiveOperation& operation,
    const std::vector<KernelRecoveryAssessmentDTO>& assessments) const {
  std::vector<OperationRecoveryParticipantDTO> participants;
  participants.reserve(operation.participants.size());
  for (const auto& participant : operation.participants) {
    const auto& binding = participant.binding.value();
    std::optional<CapabilityProviderBindingId> provider;
    if (binding.capability_provider_path.has_value()) {
      provider = binding.capability_provider_path->capability_provider_binding_id;
    }
    participants.push_back(OperationRecoveryParticipantDTO{
        participant.slot_owner.participant_id, binding.controllable_component_id,
        binding.command_target_id, binding.capability_id,
        participant.slot_owner.binding_identity.control_domain_id,
        participant.slot_owner.binding_identity.controller.control_binding_id,
        std::move(provider),
        participant.slot_owner.controller_authority.control_route_id,
        participant.slot_owner.controller_authority.active_control_configuration_id,
        participant.slot_owner.controller_authority.active_control_configuration_generation,
        participant.resources});
  }
  KernelRecoveryAssessmentDTO assessment = assessments.front();
  assessment.retry_eligibility = operation_retry_eligibility_locked(operation, assessments);
  assessment.eligible_close = operation_close_eligible_locked(operation, assessments);
  // K20: the Stop facts are the Kernel's own, read from the participants'
  // stop states (a re-attempt shows the Stop owner active again, §3.3).
  assessment.stop_event_id =
      operation.state.stop_event_id ? operation.state.stop_event_id->value() : 0U;
  assessment.stop_phase = std::string(operation_stop_phase(operation));
  assessment.containing_stage_id = operation_containing_stage_id(operation);
  assessment.backend_stop_confirmed =
      std::all_of(operation.participants.begin(), operation.participants.end(),
                  [](const auto& row) { return row.stop.phase == StopPhase::kStopped; });
  // The Kernel's own fact on the published row (no participant sets it).
  assessment.stop_owner_active = any_participant_stopping(operation);
  // The Stop's attribution decides an ordinary Stop's class: only a Stop
  // the Program's own configuration requested, contained at its first
  // stage, is its ordinary failure; every other Stopped operation stays an
  // operator hold. An uncontained participant is an unknown fault.
  if (assessment.recovery_class == RecoveryClass::kOrdinaryOperatorStop &&
      operation.ordinary_program_stop())
    assessment.recovery_class = RecoveryClass::kOrdinaryProgramStop;
  if (std::any_of(operation.participants.begin(), operation.participants.end(),
                  [](const auto& row) { return row.stop.phase == StopPhase::kFailed; }))
    assessment.recovery_class = RecoveryClass::kUnknownFault;
  if (std::any_of(operation.participants.begin(), operation.participants.end(),
                  [](const auto& row) {
                    return row.runtime_collision_error.has_value() ||
                           row.component_fault_cause.has_value();
                  })) {
    assessment.recovery_class = RecoveryClass::kRuntimeCollision;
    // OD-373 (A): only a collision Stop contained cleanly (the move ended
    // Stopped) is replanned from its stopped state; one that left the move
    // intervention-required needs Reset, like any intervention-required
    // participant.
    if (operation.state.state == OperationStateKind::kInterventionRequired &&
        std::erase(assessment.allowed_actions, RecoveryAction::kReplanFromStoppedState) > 0U) {
      assessment.retry_admissible = false;
      assessment.status = RecoveryAssessmentStatus::kResetRequired;
    }
  }
  // OD-569 (C24, E1): the status is the operation's, and its status,
  // `retry_admissible` and `allowed_actions` agree. A status that offers
  // no retry offers no motion-producing action.
  const auto withhold_motion_recovery = [&](const RecoveryAssessmentStatus status,
                                            const char* reason) {
    std::erase_if(assessment.allowed_actions, motion_producing_recovery);
    assessment.retry_admissible = false;
    assessment.status = status;
    assessment.reason_code = reason;
  };
  if (operation.stop_refuses_recovery()) {
    // (3) A Stop that refuses recovery decides Reset, from the same fact
    // that refuses the recovery action (`stop_allows_retirement`).
    withhold_motion_recovery(RecoveryAssessmentStatus::kResetRequired,
                             reason_codes::kRecoveryLatchNotRetryable);
    if (std::find(assessment.allowed_actions.begin(), assessment.allowed_actions.end(),
                  RecoveryAction::kResetCycle) == assessment.allowed_actions.end())
      assessment.allowed_actions.push_back(RecoveryAction::kResetCycle);
  } else if (assessment.execution_state == ExecutionState::kFailed &&
             operation.close_pending()) {
    // (1) A failed operation not closed yet waits: its retry would be
    // refused now ((2): the recovery action refuses each pending fact).
    // Its closing event publishes the decided status. A Stopped
    // participant keeps its decided publication ((4)).
    withhold_motion_recovery(RecoveryAssessmentStatus::kWaiting,
                             reason_codes::kRecoveryOperationCloseUnavailable);
  }
  const auto revision = recovery_revision_locked(operation, assessments, assessment);
  if (!revision)
    return reject<OperationRecoveryProjectionDTO>(ErrorReason::operation_recovery_unavailable, ErrorCode::kInternalError);
  assessment.assessment_revision = *revision;
  return Result<OperationRecoveryProjectionDTO>::Ok(
      OperationRecoveryProjectionDTO{operation.state.operation_revision, operation.state.stop_event_id,
                                     std::move(assessment),
                                     std::move(participants)});
}

Result<KernelRecoveryActionResultDTO>
ResourceAddressedExecutionKernel::apply_operation_recovery_action(
    const OperationNumber& operation_id, const OperationRevision expected_operation_revision,
    const KernelRecoveryActionRequestDTO& request) {
  if (request.action == RecoveryAction::kCloseOperation)
    return close_operation(operation_id, expected_operation_revision, request);
  const auto retain_current_recovery = [&](OperationRecoveryReplayEntry entry) {
    std::erase_if(operation_recovery_replay_ledger_,
                  [&](const OperationRecoveryReplayEntry& current) {
                    return current.operation_id == entry.operation_id;
                  });
    operation_recovery_replay_ledger_.push_back(std::move(entry));
  };
  if (!operation_id.nonzero() || expected_operation_revision.value() == 0U) {
    return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_invalid, ErrorCode::kInvalidRequest);
  }
  std::lock_guard recovery_lock(operation_recovery_mutex_);
  // Replay precedes observation: accepted retirement removes the resident row.
  bool stopped = false;
  {
    std::lock_guard state_lock(state_mutex_);
    const auto replay = std::find_if(
        operation_recovery_replay_ledger_.begin(), operation_recovery_replay_ledger_.end(),
        [&](const auto& row) { return row.request.request_key == request.request_key; });
    if (replay != operation_recovery_replay_ledger_.end()) {
      if (replay->operation_id != operation_id ||
          replay->operation_revision != expected_operation_revision ||
          !recovery_requests_match(replay->request, request))
        return reject<KernelRecoveryActionResultDTO>(ErrorReason::request_id_conflict, ErrorCode::kInvalidRequest);
      if (replay->outcome_unresolved)
        return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
      return Result<KernelRecoveryActionResultDTO>::Ok(replay->result);
    }
    const auto* operation = find_active_operation_locked(operation_id);
    stopped = operation && operation->state.operation_revision == expected_operation_revision &&
              operation->state.stop_event_id.has_value();
  }
  // The recovery borrow itself makes a failed execution look pending.
  // Read once before the borrow for both admission and retirement.
  std::optional<CurrentOperationRecovery> fresh;
  if (request.fresh_motion_attempt || stopped) {
    auto current = current_operation_recovery(operation_id);
    if (current.ok())
      fresh = std::move(current.value());
    else if (request.fresh_motion_attempt)
      return Result<KernelRecoveryActionResultDTO>::Err(current.error());
  }
  auto participant_request = request;
  std::optional<std::vector<std::size_t>> fresh_node_indices;
  IResolvedParticipantExecutionEngine* engine = nullptr;
  std::optional<StopEventId> stop_event_id;
  std::optional<ProgramRunExecutionCaptureDTO> continuation_capture;
  std::size_t continuation_index{};
  std::shared_ptr<ProgramCycleClaimRun::MotionContinuation> continuation;
  IResolvedPreparedParticipantExecutionEngine* prepared_engine = nullptr;
  std::uint64_t preparation_id{};
  {
    std::lock_guard state_lock(state_mutex_);
    if (request.fresh_motion_attempt &&
        std::any_of(operation_recovery_replay_ledger_.begin(),
                    operation_recovery_replay_ledger_.end(), [&](const auto& row) {
                      return row.operation_id == operation_id && row.outcome_unresolved;
                    }))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
    auto* operation = find_active_operation_locked(operation_id);
    if (operation == nullptr ||
        operation->state.operation_revision != expected_operation_revision ||
        operation->participants.size() != 1U || operation->participants.front().engine == nullptr ||
        operation->stop_effect_in_flight) {
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_stale, ErrorCode::kStaleGeneration);
    }
    if (operation->has_pending_io_rule_response() || operation->takeover_advance_in_flight ||
        !operation->pending_motion_takeover.empty() ||
        !operation->next_motion_takeover.empty() || operation->ordinary_commit_in_flight ||
        operation->pending_control.has_value() ||
        operation->recovery_effect_in_flight ||
        operation->pre_dispatch_cancellation_in_flight || operation->dispatch_effect_in_flight() ||
        operation->reconciliation_in_flight() ||
        std::any_of(
            operation->participants.begin(), operation->participants.end(),
            [](const auto& participant) { return participant.preparation_borrow_in_flight(); }))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_busy, ErrorCode::kInvalidStateTransition);
    if (motion_producing_recovery(request.action)) {
      if (auto refusal = cell_latch_refusal_locked())
        return Result<KernelRecoveryActionResultDTO>::Err(std::move(*refusal));
    }
    if (motion_producing_recovery(request.action) && !operation->manual) {
      if (auto refusal = operator_alarm_attention_refusal_locked(
              operation_resources(operation->participants))) {
        return Result<KernelRecoveryActionResultDTO>::Err(std::move(*refusal));
      }
    }
    if (!operation->stop_allows_retirement()) {
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_busy, ErrorCode::kInvalidStateTransition);
    }
    if (fresh && !recovery_reading_current_locked(*operation, *fresh))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_stale, ErrorCode::kStaleGeneration);
    if (request.fresh_motion_attempt) {
      fresh_node_indices = fresh_motion_node_indices_locked(*operation);
      const auto& assessment = fresh->projection.assessment;
      if (fresh->projection.operation_revision != expected_operation_revision ||
          !recovery_request_names_assessment(request, assessment) ||
          !assessment.retry_eligibility.eligible || !assessment.retry_admissible ||
          !motion_producing_recovery(request.action) ||
          std::find(assessment.allowed_actions.begin(), assessment.allowed_actions.end(),
                    request.action) == assessment.allowed_actions.end() ||
          !fresh_node_indices)
        return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_invalid, ErrorCode::kInvalidStateTransition);
      continuation_capture = *program_cycle_claim_run_->capture;
    }
    // The request names the operation's assessment: the one read above, or
    // else the published one. Its revision may include owner-only Stop facts.
    // A stale outer revision can equal the current local revision; it must
    // never fall through to the local owner as if it named that assessment.
    const auto published = operation->current_recovery();
    const auto* const named = fresh ? &fresh->projection.assessment
                              : published ? &published->assessment
                                          : nullptr;
    if (named == nullptr || !recovery_request_names_assessment(request, *named))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_stale, ErrorCode::kStaleGeneration);
    // Translate only an exact addressed request to the local identity.
    const auto& participants = fresh ? fresh->participants : operation->recovery_assessment_inputs;
    if (participants.size() == 1U) bind_recovery_request(participant_request, participants.front());
    engine = operation->participants.front().engine;
    stop_event_id = operation->state.stop_event_id;
    const auto& participant = operation->participants.front();
    const auto& public_participant = operation->state.participants.front();
    if (!request.fresh_motion_attempt &&
        (request.action == RecoveryAction::kRetryMotionFromCurrentState ||
         request.action == RecoveryAction::kReplanFromStoppedState ||
         request.action == RecoveryAction::kAcknowledgeAndContinue ||
         request.action == RecoveryAction::kRetryAfterSceneRepair) &&
        participant.payload_kind == OperationParticipantPayloadKind::kMotion &&
        participant.prepared_dispatch_released && participant.prepared_participant &&
        public_participant.execution_scope && program_cycle_claim_run_ &&
        program_cycle_claim_run_->program_run_id == operation->state.program_run_id &&
        program_cycle_claim_run_->capture) {
      const auto& capture = *program_cycle_claim_run_->capture;
      const auto& scope = *public_participant.execution_scope;
      const auto node = std::lower_bound(
          capture.table->nodes.begin(), capture.table->nodes.end(), scope.node_instance_id,
          [](const auto& row, const auto& id) { return row.instance_id < id; });
      // An internal pick/place phase has the same motion payload shape, but
      // its continuation belongs to the existing sequence owner, not this slot.
      if (node != capture.table->nodes.end() && node->instance_id == scope.node_instance_id &&
          node->owner_api == "kernel.operation") {
        continuation_capture = capture;
        continuation_index = static_cast<std::size_t>(node - capture.table->nodes.begin());
        const auto& source =
            std::get<PreparedMotionExecutionDTO>(participant.prepared_participant->payload)
                .plan_request;
        continuation = std::make_shared<ProgramCycleClaimRun::MotionContinuation>(
            ProgramCycleClaimRun::MotionContinuation{
                scope,
                operation_id,
                public_participant.participant_id,
                participant.prepared_participant->prepared_contract_digest,
                participant.binding,
                {},
                source.base_frame,
                source.planner_capability_binding});
        prepared_engine = participant.prepared_motion_engine;
        preparation_id = participant.subordinate_id;
        continuation->authored_motion_kind =
            std::get<MotionParticipantIntentDTO>(operation->intent.participants.front().payload)
                .motion.index();
      }
    }
    operation->recovery_effect_in_flight = true;
  }

  const ScopeExit release_recovery_borrow([&] {
    {
      std::lock_guard state_lock(state_mutex_);
      if (auto* operation = find_active_operation_locked(operation_id)) {
        end_recovery_effect_locked(*operation);
      }
    }
  });
  // Copy the semantic destination before recovery clears the subordinate.
  // This observer never grants rest: the operation's contained Stop is
  // checked both above and at publication below. Stop can overtake this read.
  // The capture's own error is the refusal's cause (C18).
  const auto capture_rejected = [](ErrorDTO error) {
    auto rejected = MakeError("operation_recovery_invalid");
    rejected.reason = error.reason;
    SetCause(rejected, std::move(error));
    return Result<KernelRecoveryActionResultDTO>::Err(std::move(rejected));
  };
  try {
    if (continuation) {
      if (!prepared_engine)
        return capture_rejected(MakeError("motion_continuation_unavailable", ErrorReason::motion_continuation_unavailable));
      auto snapshot = prepared_engine->ObservePreparedMotion(preparation_id);
      if (!snapshot.ok()) return capture_rejected(snapshot.error());
      const auto& observed = snapshot.value();
      if (observed.execution_id != preparation_id)
        return capture_rejected(MakeError("motion_continuation_identity_mismatch", ErrorReason::motion_continuation_identity_mismatch));
      const auto& source = observed.last_dispatched_participant;
      if (!source &&
          (observed.state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch ||
           observed.state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed)) {
        // Only a never-dispatched attempt can leave the prior slot unchanged.
        // A dispatched attempt retains its actual prior dispatch below.
        continuation.reset();
      } else if (!source) {
        return capture_rejected(MakeError("motion_continuation_dispatch_unsettled", ErrorReason::motion_continuation_dispatch_unsettled));
      } else {
        if (source->prepared_contract_digest != continuation->prepared_contract_digest ||
            source->operation_id != operation_id ||
            source->participant_id != continuation->participant_id ||
            !std::holds_alternative<PreparedMotionExecutionDTO>(source->payload))
          return capture_rejected(MakeError("motion_continuation_identity_mismatch", ErrorReason::motion_continuation_identity_mismatch));
        const auto& motion = std::get<PreparedMotionExecutionDTO>(source->payload);
        continuation->base_frame = motion.plan_request.base_frame;
        continuation->planner_capability = motion.plan_request.planner_capability_binding;
        continuation->intent =
            std::make_shared<const detail::MotionResumeIntent>(detail::capture_motion_resume_intent(
                motion.plan_request.motion, motion.trajectory, observed.stopped_trajectory_time_s));
      }
    }
  } catch (...) {
    return capture_rejected(MakeError("motion_continuation_capture_failed", ErrorReason::motion_continuation_capture_failed));
  }
  if (request.fresh_motion_attempt) {
    std::vector<KernelRecoveryAssessmentDTO> current;
    try {
      current.push_back(engine->get_recovery_assessment());
    } catch (...) {
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_unavailable, ErrorCode::kInternalError);
    }
    std::lock_guard state_lock(state_mutex_);
    const auto* operation = find_active_operation_locked(operation_id);
    if (!operation || !operation_retry_eligibility_locked(*operation, current, true).eligible ||
        !fresh_motion_node_indices_locked(*operation) ||
        !recovery_request_names_assessment(participant_request, current.front()))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_stale, ErrorCode::kStaleGeneration);
  }
  {
    std::lock_guard state_lock(state_mutex_);
    const auto* operation = find_active_operation_locked(operation_id);
    if (!operation || operation->state.operation_revision != expected_operation_revision ||
        operation->state.stop_event_id != stop_event_id ||
        operation->stop_effect_in_flight || !operation->stop_allows_retirement() ||
        operation->participants.size() != 1U || operation->participants.front().engine != engine ||
        (continuation_capture &&
         (!program_cycle_claim_run_ || !program_cycle_claim_run_->capture ||
          program_cycle_claim_run_->capture->table != continuation_capture->table ||
          program_cycle_claim_run_->claim_generation != continuation_capture->claim_generation ||
          program_cycle_claim_run_->program_run_id != continuation_capture->program_run_id)))
      return Result<KernelRecoveryActionResultDTO>::Err(
          MakeError("operation_recovery_stale", ErrorReason::operation_recovery_stale));
  }

  KernelRecoveryActionResultDTO result;
  try {
    result = engine->apply_recovery_action(participant_request);
  } catch (...) {
    std::lock_guard state_lock(state_mutex_);
    if (auto* operation = find_active_operation_locked(operation_id)) {
      end_recovery_effect_locked(*operation);
    }
    retain_current_recovery(OperationRecoveryReplayEntry{
        operation_id, expected_operation_revision, request,
        KernelRecoveryActionResultDTO{
            request.request_key,
            request.action,
            false,
            {},
            MakeError("operation_recovery_outcome_unresolved", ErrorReason::operation_recovery_outcome_unresolved)},
        true});
    return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
  }
  std::unique_lock retirement_submission(submission_mutex_, std::defer_lock);
  if (result.accepted) retirement_submission.lock();
  std::optional<OperationCommitGuard> retirement_commit;
  if (result.accepted) retirement_commit.emplace(*this, operation_id);
  {
    std::unique_lock state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    if (operation != nullptr) {
      end_recovery_effect_locked(*operation);
    }
    if (operation == nullptr ||
        operation->state.operation_revision != expected_operation_revision ||
        operation->state.stop_event_id != stop_event_id ||
        operation->stop_effect_in_flight || operation->takeover_advance_in_flight ||
        !operation->pending_motion_takeover.empty() || !operation->next_motion_takeover.empty() ||
        operation->participants.size() != 1U || operation->participants.front().engine != engine ||
        !operation->stop_allows_retirement() || result.request_key != request.request_key ||
        result.action != request.action) {
      retain_current_recovery(OperationRecoveryReplayEntry{
          operation_id, expected_operation_revision, request, result, true});
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
    }
    if (!result.accepted) {
      retain_current_recovery(
          OperationRecoveryReplayEntry{operation_id, expected_operation_revision, request, result});
      return Result<KernelRecoveryActionResultDTO>::Ok(std::move(result));
    }
    if ((continuation || request.fresh_motion_attempt) &&
        (!program_cycle_claim_run_ || !program_cycle_claim_run_->capture ||
         program_cycle_claim_run_->capture->table != continuation_capture->table ||
         program_cycle_claim_run_->claim_generation != continuation_capture->claim_generation ||
         program_cycle_claim_run_->program_run_id != continuation_capture->program_run_id ||
         (request.fresh_motion_attempt && (cell_latched_locked() || operation->retry_run_ended)) ||
         continuation_index >= program_cycle_claim_run_->motion_continuations.size())) {
      retain_current_recovery(OperationRecoveryReplayEntry{
          operation_id, expected_operation_revision, request, result, true});
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
    }
    auto owner_rows =
        retained_owner_rows(operation->participants, resource_slots_->coherent_snapshot());
    if (!owner_rows.ok()) {
      retain_current_recovery(OperationRecoveryReplayEntry{
          operation_id, expected_operation_revision, request, result, true});
      return Result<KernelRecoveryActionResultDTO>::Err(owner_rows.error());
    }
    if (!owner_rows.value().empty()) {
      auto released = resource_slots_->release_batch(owner_rows.value());
      if (!released.ok()) {
        retain_current_recovery(OperationRecoveryReplayEntry{
            operation_id, expected_operation_revision, request, result, true});
        return Result<KernelRecoveryActionResultDTO>::Err(released.error());
      }
    }
    retain_current_recovery(
        OperationRecoveryReplayEntry{operation_id, expected_operation_revision, request, result});
    if (fresh_node_indices)
      for (const auto index : *fresh_node_indices)
        program_cycle_claim_run_->motion_continuations[index].reset();
    if (continuation)
      program_cycle_claim_run_->motion_continuations[continuation_index] = std::move(continuation);
    // The accepted retirement must also end live ownership:
    // emergency Stop bypasses submission ordering and must see the existing
    // historical, nonresident representation once the slots are released.
    // §4.2: the retired operation's uncontained marks leave the run's counters.
    for (const auto& participant : operation->participants)
      if (participant.stop.phase == StopPhase::kFailed)
        count_participant_phase_locked(participant, StopPhase::kFailed, std::nullopt);
    {
      auto retained = operation->state;
      fill_participant_stop_observations(operation->participants, retained);
      std::shared_ptr<const OperationRecoveryProjectionDTO> recovery;
      if (fresh && fresh->projection.operation_revision == retained.operation_revision &&
          fresh->projection.stop_event_id == retained.stop_event_id)
        recovery = retirement_recovery_locked(*operation, std::move(*fresh));
      retain_historical_operation_locked(std::move(retained), std::move(recovery));
    }
    active_operations_.erase(operation_id);
    // Recovery posts no row: the stream learns the retirement from memory.
    note_operation_change_locked();
  }
  return Result<KernelRecoveryActionResultDTO>::Ok(std::move(result));
}

RequestKey ResourceAddressedExecutionKernel::operation_recovery_close_key(
    const OperationNumber& operation_id, const OperationRevision revision,
    const std::uint64_t assessment_revision) {
  std::lock_guard state_lock(state_mutex_);
  auto* operation = find_active_operation_locked(operation_id);
  // An operation that left has nothing to close; its close is then refused.
  if (operation == nullptr) return mint_kernel_request_key();
  return owned_kernel_request_key(operation->recovery_close_key, revision, assessment_revision);
}

Result<void> ResourceAddressedExecutionKernel::retire_preempted_motion_operations() {
  std::vector<OperationNumber> sources;
  {
    std::lock_guard state_lock(state_mutex_);
    for (const auto& [id, operation] : active_operations_) {
      if (!operation->manual && operation->state.preemption &&
          operation->state.state == OperationStateKind::kStopped &&
          operation->participants.size() == 1U &&
          operation->participants.front().payload_kind == OperationParticipantPayloadKind::kMotion)
        sources.push_back(id);
    }
  }
  for (const auto& id : sources) {
    // Logical preemption already ended the Runner task. The existing closure
    // owner alone decides when its remaining physical/local work can retire.
    auto current = current_operation_recovery(id);
    if (!current.ok() || !current.value().projection.assessment.eligible_close) continue;
    // Refused once, an operation is closed on a published reading only: that
    // publication starts the next pass, and its refusal is then replayed.
    if (!current.value().published) {
      std::lock_guard state_lock(state_mutex_);
      if (std::any_of(operation_recovery_replay_ledger_.begin(),
                      operation_recovery_replay_ledger_.end(), [&](const auto& row) {
                        return row.operation_id == id && !row.result.accepted &&
                               row.request.action == RecoveryAction::kCloseOperation;
                      }))
        continue;
    }
    const auto closed = close_for_cleanup(id, std::move(current.value()), "kernel.motion_takeover",
                                          "retire_preempted_motion");
    if (!closed.ok()) {
      // A newer Stop or another exact cleanup can win between the read and
      // closure. Its ownership remains authoritative; never bypass it.
      if (HasReason(closed.error(), ErrorReason::operation_recovery_stale)) continue;
      return Result<void>::Err(closed.error());
    }
  }
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::retire_rebuilt_motion_operations_for_program_reset(
    const ProgramRunNumber& run_id) {
  std::vector<OperationNumber> candidates;
  {
    std::lock_guard state_lock(state_mutex_);
    for (const auto& [id, operation] : active_operations_) {
      if (!operation->manual &&
          operation->state.program_run_id == run_id &&
          operation->state.state == OperationStateKind::kInterventionRequired &&
          !operation->state.stop_event_id)
        candidates.push_back(id);
    }
  }
  for (const auto& id : candidates) {
    const auto pending = retire_rebuilt_unknown_takeover_for_program_reset(id);
    if (!pending.ok()) return Result<void>::Err(pending.error());
    auto current = current_operation_recovery(id);
    if (!current.ok() || !current.value().projection.assessment.eligible_close) continue;
    const bool rebuilt = std::any_of(
        current.value().participants.begin(), current.value().participants.end(),
        [](const auto& row) {
          return (row.reason_code == kOwnerRebuildObservedAtRest ||
                  row.reason_code == kOwnerRebuildNoFeedback) && row.eligible_close;
        });
    if (!rebuilt) continue;
    const auto closed = close_for_cleanup(id, std::move(current.value()), "kernel.program_reset",
                                          "retire_owner_rebuilt_unknown_motion");
    if (!closed.ok()) return Result<void>::Err(closed.error());
    if (!closed.value().accepted) return Result<void>::Ok();
  }
  return Result<void>::Ok();
}

std::optional<Result<KernelRecoveryActionResultDTO>>
ResourceAddressedExecutionKernel::recorded_close(
    const OperationNumber& operation_id, const OperationRevision expected_operation_revision,
    const KernelRecoveryActionRequestDTO& request) const {
  std::lock_guard state_lock(state_mutex_);
  for (const auto& entry : operation_recovery_replay_ledger_) {
    if (entry.request.request_key != request.request_key) continue;
    if (entry.operation_id != operation_id ||
        entry.operation_revision != expected_operation_revision ||
        !recovery_requests_match(entry.request, request))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::request_id_conflict, ErrorCode::kInvalidRequest);
    if (entry.outcome_unresolved)
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
    return Result<KernelRecoveryActionResultDTO>::Ok(entry.result);
  }
  if (std::any_of(operation_recovery_replay_ledger_.begin(),
                  operation_recovery_replay_ledger_.end(), [&](const auto& row) {
                    return row.operation_id == operation_id && row.outcome_unresolved;
                  }))
    return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
  return std::nullopt;
}

Result<KernelRecoveryActionResultDTO> ResourceAddressedExecutionKernel::close_operation(
    const OperationNumber& operation_id, const OperationRevision expected_operation_revision,
    const KernelRecoveryActionRequestDTO& request) {
  if (!operation_id.nonzero() || expected_operation_revision.value() == 0U ||
      request.principal_id.empty())
    return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_invalid, ErrorCode::kInvalidRequest);
  std::lock_guard recovery_lock(operation_recovery_mutex_);
  // Replay precedes observation: an accepted close removes the resident row.
  if (auto recorded = recorded_close(operation_id, expected_operation_revision, request))
    return std::move(*recorded);
  if (request.fresh_motion_attempt)
    return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_invalid, ErrorCode::kInvalidRequest);
  auto current = current_operation_recovery(operation_id);
  if (!current.ok()) return Result<KernelRecoveryActionResultDTO>::Err(current.error());
  return close_operation_as_read(operation_id, expected_operation_revision, request,
                                 std::move(current.value()));
}

Result<KernelRecoveryActionResultDTO> ResourceAddressedExecutionKernel::close_for_cleanup(
    const OperationNumber& operation_id, CurrentOperationRecovery reading, std::string principal_id,
    std::string reason) {
  const auto revision = reading.projection.operation_revision;
  const auto& assessment = reading.projection.assessment;
  KernelRecoveryActionRequestDTO request;
  // An unpublished reading's revision can still be published with another
  // content, so only a published one owns a key that replays.
  request.request_key =
      reading.published
          ? operation_recovery_close_key(operation_id, revision, assessment.assessment_revision)
          : mint_kernel_request_key();
  request.action = RecoveryAction::kCloseOperation;
  request.principal_id = std::move(principal_id);
  request.reason = std::move(reason);
  bind_recovery_request(request, assessment);
  std::lock_guard recovery_lock(operation_recovery_mutex_);
  if (auto recorded = recorded_close(operation_id, revision, request)) return std::move(*recorded);
  return close_operation_as_read(operation_id, revision, request, std::move(reading));
}

Result<KernelRecoveryActionResultDTO> ResourceAddressedExecutionKernel::close_operation_as_read(
    const OperationNumber& operation_id, const OperationRevision expected_operation_revision,
    const KernelRecoveryActionRequestDTO& request, CurrentOperationRecovery reading) {
  const auto retain = [&](OperationRecoveryReplayEntry entry) {
    std::erase_if(operation_recovery_replay_ledger_,
                  [&](const auto& row) { return row.operation_id == entry.operation_id; });
    operation_recovery_replay_ledger_.push_back(std::move(entry));
  };
  const auto& assessment = reading.projection.assessment;
  const auto& closure_assessments = reading.participants;
  struct Target {
    IResolvedParticipantExecutionEngine* engine;
    KernelRecoveryActionRequestDTO request;
  };
  std::vector<Target> targets;
  {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    if (!operation || operation->ordinary_commit_in_flight ||
        operation->recovery_effect_in_flight ||
        operation->state.operation_revision != expected_operation_revision ||
        reading.projection.operation_revision != expected_operation_revision ||
        !recovery_reading_current_locked(*operation, reading) ||
        !recovery_request_names_assessment(request, assessment) || !assessment.eligible_close ||
        !operation_close_eligible_locked(*operation, closure_assessments, true))
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_stale, ErrorCode::kStaleGeneration);
    for (std::size_t index = 0; index < operation->participants.size(); ++index) {
      const auto& row = operation->participants[index];
      if (row.ownership_transferred || (row.preparation_id == 0U && row.subordinate_id == 0U))
        continue;
      auto local_request = request;
      bind_recovery_request(local_request, closure_assessments[index]);
      targets.push_back({row.engine, std::move(local_request)});
    }
    operation->recovery_effect_in_flight = true;
  }
  const ScopeExit release_borrow([&] {
    std::lock_guard state_lock(state_mutex_);
    if (auto* operation = find_active_operation_locked(operation_id)) {
      end_recovery_effect_locked(*operation);
    }
  });
  KernelRecoveryActionResultDTO result{request.request_key, request.action, true, {}, std::nullopt};
  const auto unresolved = [&] {
    std::lock_guard state_lock(state_mutex_);
    retain({operation_id, expected_operation_revision, request, result, true});
    return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved,
                                                 ErrorCode::kInvariantViolation);
  };
  std::size_t consumed = 0U;
  try {
    for (auto& target : targets) {
      const auto local = target.engine->apply_recovery_action(target.request);
      if (local.request_key != request.request_key || local.action != request.action)
        return unresolved();
      if (!local.accepted) {
        if (consumed != 0U) return unresolved();
        result.accepted = false;
        result.resulting_assessment = assessment;
        result.error = local.error;
        std::lock_guard state_lock(state_mutex_);
        retain({operation_id, expected_operation_revision, request, result});
        return Result<KernelRecoveryActionResultDTO>::Ok(std::move(result));
      }
      ++consumed;
    }
  } catch (...) {
    return unresolved();
  }
  // Local cleanup can emit participant callbacks. Acquire ordinary commit
  // serialization only after those calls return, in the existing lock order.
  // Emergency Stop bypasses submission ordering and is rechecked below.
  std::lock_guard submission_lock(submission_mutex_);
  OperationCommitGuard commit(*this, operation_id);
  {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    if (!operation || operation->state.operation_revision != expected_operation_revision ||
        operation->state.stop_event_id != reading.projection.stop_event_id ||
        !operation_close_eligible_locked(*operation, closure_assessments, true)) {
      retain({operation_id, expected_operation_revision, request, result, true});
      return reject<KernelRecoveryActionResultDTO>(ErrorReason::operation_recovery_outcome_unresolved, ErrorCode::kInvariantViolation);
    }
    result.resulting_assessment.assessment_revision = assessment.assessment_revision;
    result.resulting_assessment.reason_code = "operation_closed";
    const auto retired = retire_operation_ownership_locked(
        operation_id, true, true, retirement_recovery_locked(*operation, std::move(reading)));
    if (!retired.ok()) {
      retain({operation_id, expected_operation_revision, request, result, true});
      return Result<KernelRecoveryActionResultDTO>::Err(retired.error());
    }
    // Accepted replay becomes visible only after resource and continuation release.
    retain({operation_id, expected_operation_revision, request, result});
  }
  return Result<KernelRecoveryActionResultDTO>::Ok(std::move(result));
}

}  // namespace manyforge::core
