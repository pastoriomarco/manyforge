#include "resource_addressed_execution_kernel_internal.hpp"
#include "admission_timing_internal.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/io_signal_descriptor.hpp>
#include <manyforge_core/io_condition_evaluator.hpp>
#include <manyforge_core/types/program_io_condition.hpp>

#include <cstdio>

namespace manyforge::core {

AuthoringAdmissionDTO ResourceAddressedExecutionKernel::GetAuthoringAdmission() const {
  return cell_admission_owner_->GetAuthoringAdmission();
}


Result<void> ResourceAddressedExecutionKernel::SetRouteRecoveryPending(bool pending) {
  std::lock_guard admission_lock(admission_lock_);
  return cell_admission_owner_->SetRouteRecoveryPending(pending);
}

void ResourceAddressedExecutionKernel::mark_motion_retry_run_end_locked(
    const ProgramRunNumber& run_id) {
  retire_program_io_watches_locked(run_id);
  for (auto& [id, operation] : active_operations_) {
    static_cast<void>(id);
    if (operation->state.program_run_id == run_id &&
        fresh_motion_node_indices_locked(*operation)) {
      operation->retry_run_ended = true;
      mark_recovery_assessment_locked(*operation);
    }
  }
}

Result<AuthoringAdmissionDTO> ResourceAddressedExecutionKernel::UpdateCellAdmissionReadiness(
    const CellAdmissionReadinessSnapshotDTO& snapshot,
    std::shared_ptr<IIoSignalService>* actual_retired_service) {
  if (actual_retired_service) actual_retired_service->reset();  // Destroy outside Core locks.
  // A Runner loss that follows a report without one names the run whose
  // motion is stopped below, after every Core lock is released.
  std::optional<ProgramRunNumber> lost_runner_run;
  auto updated = [&] {
    std::lock_guard admission_lock(admission_lock_);
    if (snapshot.program_runner_loss) {
      const auto valid = cell_admission_owner_->ValidateProgramRunnerContactLossSource(
          *snapshot.program_runner_loss);
      if (!valid.ok()) return Result<AuthoringAdmissionDTO>::Err(valid.error());
      if (snapshot.program_cycle_status_current)
        return reject<AuthoringAdmissionDTO>(ErrorReason::program_runner_contact_loss_invalid, ErrorCode::kInvalidRequest);
      std::lock_guard state_lock(state_mutex_);
      const auto& cycle = snapshot.program_runner_loss->established_cycle;
      const bool exact_replay = program_runner_loss_ == snapshot.program_runner_loss;
      if (!exact_replay &&
          (!program_cycle_claim_run_ ||
           program_cycle_claim_run_->program_run_id != cycle.program_run_id ||
           program_cycle_claim_run_->claim_generation != cycle.cycle_claim_generation)) {
        return reject<AuthoringAdmissionDTO>(ErrorReason::program_runner_contact_loss_stale, ErrorCode::kInvalidRequest);
      }
      // The current loss stays observable even if advancing ordinary
      // readiness fails its journal write. The host's rule pass re-evaluates
      // the rules that read Program values.
      if (!program_runner_loss_) {
        lost_runner_run = cycle.program_run_id;
        if (actual_retired_service) *actual_retired_service = io_signal_service_;
      }
      program_runner_loss_ = snapshot.program_runner_loss;
    }
    auto result = cell_admission_owner_->UpdateCellAdmissionReadiness(snapshot);
    if (result.ok()) {
      std::lock_guard state_lock(state_mutex_);
      // An accepted report without a loss ends it; the rule pass watches again.
      if (!snapshot.program_runner_loss && program_runner_loss_) {
        program_runner_loss_.reset();
        if (actual_retired_service) *actual_retired_service = io_signal_service_;
      }
      const auto bb_current = reconcile_program_blackboard_cycle_locked(
          snapshot.program_cycle_status, actual_retired_service);
      if (!bb_current.ok()) return Result<AuthoringAdmissionDTO>::Err(bb_current.error());
      if (program_cycle_claim_run_ && snapshot.program_cycle_status) {
        const auto& run = *program_cycle_claim_run_;
        const auto& status = *snapshot.program_cycle_status;
        const bool exact = status.program_run_id == run.program_run_id &&
                           status.cycle_claim_generation == run.claim_generation;
        if (snapshot.program_cycle_status_current && exact &&
            (status.state == ProgramCycleStateDTO::kTerminalAwaitingReset ||
             status.state == ProgramCycleStateDTO::kResetting))
          mark_motion_retry_run_end_locked(run.program_run_id);
      }
    }
    return result;
  }();
  if (lost_runner_run) stop_program_run_after_runner_loss(*lost_runner_run);
  return updated;
}

std::optional<ProgramRunnerContactLossDTO>
ResourceAddressedExecutionKernel::get_program_runner_loss() const {
  std::lock_guard state_lock(state_mutex_);
  return program_runner_loss_;
}

Result<CellAdmissionClaimDTO> ResourceAddressedExecutionKernel::AcquireCellAdmissionClaim(
    const CellAdmissionClaimIntentDTO& intent) {
  return acquire_cell_admission_claim(intent, nullptr);
}

Result<CellAdmissionClaimDTO> ResourceAddressedExecutionKernel::AcquireProgramResetClaim(
    const CellAdmissionClaimIntentDTO& intent, const ProgramCycleStatusDTO& program_cycle_status) {
  return acquire_cell_admission_claim(intent, &program_cycle_status);
}

Result<CellAdmissionClaimDTO> ResourceAddressedExecutionKernel::acquire_cell_admission_claim(
    const CellAdmissionClaimIntentDTO& intent, const ProgramCycleStatusDTO* program_reset_status) {
  detail::AdmissionTiming timing(false, {});
  if (intent.claim_kind == CellAdmissionClaimKindDTO::kManualOperation) {
    return reject<CellAdmissionClaimDTO>(ErrorReason::manual_operation_claim_requires_execute, ErrorCode::kInvalidRequest);
  }
  if (intent.claim_kind == CellAdmissionClaimKindDTO::kProgramReset && program_reset_status) {
    // The run to clean up comes from the carried status, in memory (OD-139).
    const auto run =
        cell_admission_owner_->ProgramResetRunForCleanup(intent, *program_reset_status);
    if (!run.ok()) return Result<CellAdmissionClaimDTO>::Err(run.error());
    // A preempted Runner task has already ended. Join its existing motion-free
    // cleanup before the whole-cell work check, without holding admission or
    // submission locks over participant calls. Actual in-flight work still
    // refuses this claim and remains available for a later explicit retry.
    const auto retired = retire_preempted_motion_operations();
    if (!retired.ok()) return Result<CellAdmissionClaimDTO>::Err(retired.error());
    if (run.value()) {
      const auto rebuilt = retire_rebuilt_motion_operations_for_program_reset(*run.value());
      if (!rebuilt.ok()) return Result<CellAdmissionClaimDTO>::Err(rebuilt.error());
    }
  }
  // Selected idle Reset mutates the whole cell. Serialize the physical work
  // check with every command submission, then retain the admission lock
  // through the durable claim so Start cannot win in between.
  std::unique_lock submit_lock(submission_mutex_, std::defer_lock);
  const bool physical_mutation = intent.claim_kind == CellAdmissionClaimKindDTO::kProgramReset;
  if (physical_mutation) {
    const auto wait_start = detail::AdmissionTiming::Clock::now();
    submit_lock.lock();
    timing.record->submission_wait += detail::AdmissionTiming::Clock::now() - wait_start;
  }
  const auto admission_wait_start = detail::AdmissionTiming::Clock::now();
  std::unique_lock admission_lock(admission_lock_);
  timing.record->admission_wait += detail::AdmissionTiming::Clock::now() - admission_wait_start;
  if (intent.claim_kind == CellAdmissionClaimKindDTO::kProgramCycle) {
    // A cell latch refuses a new Program run.
    std::lock_guard state_lock(state_mutex_);
    if (auto refusal = cell_latch_refusal_locked())
      return Result<CellAdmissionClaimDTO>::Err(std::move(*refusal));
  }
  if (physical_mutation) {
    std::lock_guard state_lock(state_mutex_);
    // Every blocking condition and every identity it concerns, so a caller
    // can tell exactly what must settle; nothing is retried or stopped. The
    // lists are whole (OD-547 (2)): a carrier's encoder keeps the first and
    // sets the total.
    using Blocking = link::ErrorDetailsKernelRefusalBlockingConditionsItem;
    link::ErrorDetailsKernelRefusalT details;
    if (pending_program_run_admission_.has_value())
      details.blocking_conditions.push_back(Blocking::program_run_admission_pending);
    if (!active_operations_.empty())
      details.blocking_conditions.push_back(Blocking::operations_active);
    if (operation_control_reconfiguration_busy_locked())
      details.blocking_conditions.push_back(Blocking::operation_control_busy);
    std::uint64_t busy_resources = 0U;
    for (const auto& slot : resource_slots_->snapshot()) {
      if (slot.state != ResourceSlotState::kFree || slot.owner.has_value()) {
        ++busy_resources;
        details.busy_resource_ids.push_back(slot.resource_id.value());
      }
    }
    if (busy_resources != 0U) details.blocking_conditions.push_back(Blocking::resources_not_free);
    if (!details.blocking_conditions.empty()) {
      const auto reason =
          intent.claim_kind == CellAdmissionClaimKindDTO::kProgramReset
              ? ErrorReason::program_reset_effects_not_settled
          : details.blocking_conditions.size() == 1U && busy_resources != 0U
              ? ErrorReason::component_lifecycle_resources_not_settled
              : ErrorReason::component_lifecycle_effects_not_settled;
      for (const auto& [operation_id, operation] : active_operations_) {
        static_cast<void>(operation);
        details.active_operation_ids.push_back(operation_id.value());
      }
      return Result<CellAdmissionClaimDTO>::Err(
          MakeError(ErrorCode::kExecutionRejected, reason, std::move(details)));
    }
  }
  auto acquired = program_reset_status
      ? cell_admission_owner_->AcquireProgramResetClaim(intent, *program_reset_status)
      : cell_admission_owner_->AcquireCellAdmissionClaim(intent);
  if (acquired.ok() && intent.claim_kind == CellAdmissionClaimKindDTO::kProgramCycle) {
    const auto refresh_start = detail::AdmissionTiming::Clock::now();
    refresh_execution_claims();
    timing.record->refresh += detail::AdmissionTiming::Clock::now() - refresh_start;
  }
  return acquired;
}

Result<CellAdmissionClaimDTO>
ResourceAddressedExecutionKernel::AcquireConfigurationApplyCellAdmissionClaim(
    const CellAdmissionClaimIntentDTO& intent,
    const CellAdmissionConfigurationApplyValidator& validate) {
  std::lock_guard submit_lock(submission_mutex_);
  std::lock_guard admission_lock(admission_lock_);
  return cell_admission_owner_->AcquireConfigurationApplyClaim(intent, validate);
}

Result<AuthoringAdmissionDTO>
ResourceAddressedExecutionKernel::ReleaseTerminalApplyClaimsAfterSuccess(
    const CellAdmissionClaimDTO& fresh_claim,
    const CellAdmissionClaimReleaseDTO& fresh_success_release,
    const CellAdmissionConfigurationApplySuccessValidator& validate) {
  std::lock_guard admission_lock(admission_lock_);
  return cell_admission_owner_->ReleaseTerminalApplyClaimsAfterSuccess(
      fresh_claim, fresh_success_release, validate);
}

Result<AuthoringAdmissionDTO> ResourceAddressedExecutionKernel::ReleaseCellAdmissionClaim(
    const CellAdmissionClaimReleaseDTO& release) {
  detail::AdmissionTiming timing(true, {});
  const auto wait_start = detail::AdmissionTiming::Clock::now();
  std::unique_lock admission_lock(admission_lock_);
  timing.record->admission_wait += detail::AdmissionTiming::Clock::now() - wait_start;
  auto released = cell_admission_owner_->ReleaseCellAdmissionClaim(release);
  if (released.ok()) {
    const auto refresh_start = detail::AdmissionTiming::Clock::now();
    refresh_execution_claims();
    timing.record->refresh += detail::AdmissionTiming::Clock::now() - refresh_start;
  }
  admission_lock.unlock();
  return released;
}

void ResourceAddressedExecutionKernel::refresh_execution_claims() {
  // Read actual remaining authority, not a replayed receipt. Do not acquire the inner owner lock under state_mutex_.
  const auto claim = cell_admission_owner_->held_claim(CellAdmissionClaimKindDTO::kProgramCycle);
  auto manual = cell_admission_owner_->held_claim(CellAdmissionClaimKindDTO::kManualOperation);
  // The retired claim and its hold state are destroyed after state_lock,
  // outside Stop's critical section.
  std::optional<ProgramCycleClaimRun> retired;
  bool fence_facts_changed = false;
  std::lock_guard state_lock(state_mutex_);
  // The end of `manual_operation_released`'s release.
  if (manual_operation_claim_ && !manual) state_mutex_.owe_change_signal();
  manual_operation_claim_.swap(manual);
  if (!claim.has_value()) {
    // L4 claim retire: the claim and its hold state are dropped (Program
    // Reset admits only with no resident operation, so nothing of the run
    // is stopping and its uncontained marks went with its operations).
    if (program_cycle_claim_run_) {
      mark_motion_retry_run_end_locked(program_cycle_claim_run_->program_run_id);
      retired = std::move(program_cycle_claim_run_);
      program_cycle_claim_run_.reset();
      ++hold_revision_;
      fence_facts_changed = true;
    }
  } else if (!program_cycle_claim_run_.has_value() ||
             program_cycle_claim_run_->claim_generation != claim->claim_generation) {
    // A new held Run changes dispatch authority immediately, but the previous
    // factual value store stays installed until its qualified baseline commits.
    // Exact Run-bound consumers cannot borrow that predecessor occurrence.
    if (program_cycle_claim_run_) mark_motion_retry_run_end_locked(program_cycle_claim_run_->program_run_id);
    retired = std::move(program_cycle_claim_run_);
    // A Program-cycle claim's owner transaction is its run number: the claim
    // is admitted only equal to the starting cycle's run.
    // L7: a new hold state (not frozen, nothing held) and the highest run
    // started (PD-13 as decided).
    program_cycle_claim_run_ = ProgramCycleClaimRun{
        std::get<ProgramRunNumber>(*claim->intent.owner_transaction_id), claim->claim_generation,
        claim->intent.program_cycle_evidence->applied_program_revision};
    if (program_cycle_claim_run_->program_run_id.value() > highest_program_run_started_.value())
      highest_program_run_started_ = program_cycle_claim_run_->program_run_id;
    ++hold_revision_;
    fence_facts_changed = true;  // the facts now describe the new claim run
  }
  // F3 and F8: posted after this thread's outermost Kernel unlock (OD-456).
  if (fence_facts_changed) state_mutex_.owe_change_signal();
  // An exact still-held claim retains its immutable capture and all holds.
}

Result<std::optional<CellAdmissionSettlementEvidenceDTO>>
ResourceAddressedExecutionKernel::manual_operation_settlement_locked(
    const CellAdmissionClaimDTO& claim) const {
  using Evidence = std::optional<CellAdmissionSettlementEvidenceDTO>;
  const auto parsed_operation_id = manual_claim_operation(claim.intent.owner_transaction_id);
  if (!parsed_operation_id) {
    return reject<Evidence>(ErrorReason::claim_identity_invalid, ErrorCode::kInvalidRequest);
  }
  const auto operation_id = *parsed_operation_id;
  if (pending_program_run_admission_.has_value() || active_operations_.contains(operation_id)) {
    return Result<Evidence>::Ok(std::nullopt);
  }
  const auto slots = resource_slots_->snapshot();
  for (const auto& resource : claim.intent.scope.resources) {
    const auto slot = std::find_if(slots.begin(), slots.end(),
                                   [&](const auto& row) { return row.resource_id == resource; });
    if (slot == slots.end() || slot->state != ResourceSlotState::kFree) {
      return Result<Evidence>::Ok(std::nullopt);
    }
  }
  const auto operation =
      historical_operations_.find(operation_id);
  const bool no_effect = operation == historical_operations_.end();
  // Absence is proof within this Kernel: its admission guard runs after the
  // pending Execute drains, and a held claim protects any accepted operation
  // from diagnostic-history eviction.
  const auto kind = no_effect ? CellAdmissionSettlementKindDTO::kProvenNoEffect
                              : CellAdmissionSettlementKindDTO::kTerminalEffectsSettled;
  using content_identity::CanonicalValue;
  const auto digest = content_identity::sha256_digest(
      content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
          {"schema", CanonicalValue("manyforge.manual_operation_settlement.v1")},
          {"operation_id", CanonicalValue(std::to_string(operation_id.value()))},
          {"claim_generation", CanonicalValue(std::to_string(claim.claim_generation.value()))},
          {"settlement", CanonicalValue(std::string(to_string(kind)))},
          {"operation_revision",
           CanonicalValue(no_effect ? std::string{}
                                    : std::to_string(operation->operation.operation_revision.value()))},
          {"capture_order",
           CanonicalValue(no_effect ? std::string{}
                                    : std::to_string(operation->operation.journal_capture_order))},
      })));
  return Result<Evidence>::Ok(CellAdmissionSettlementEvidenceDTO{kind, ContentDigest(digest)});
}

Result<void> ResourceAddressedExecutionKernel::validate_manual_operation_settlement(
    const CellAdmissionClaimDTO& claim, const CellAdmissionClaimReleaseDTO& release) const {
  std::lock_guard state_lock(state_mutex_);
  if (!manual_operation_claim_.has_value() || *manual_operation_claim_ != claim) {
    return reject<void>(ErrorReason::manual_operation_claim_stale);
  }
  const auto evidence = manual_operation_settlement_locked(claim);
  if (!evidence.ok()) return Result<void>::Err(evidence.error());
  if (!evidence.value().has_value() || *evidence.value() != release.settlement) {
    return reject<void>(ErrorReason::manual_operation_settlement_not_proven);
  }
  return Result<void>::Ok();
}

bool ResourceAddressedExecutionKernel::stopped_gripper_cancel_pending(
    const OperationNumber& operation_id) const {
  std::vector<std::pair<IResolvedParticipantExecutionEngine*, std::string>> cancelled_commands;
  {
    std::lock_guard state_lock(state_mutex_);
    const auto* operation = find_active_operation_locked(operation_id);
    if (operation == nullptr || operation->state.state != OperationStateKind::kStopped) return false;
    for (const auto& participant : operation->participants)
      if (participant.payload_kind == OperationParticipantPayloadKind::kCapabilityCommand &&
          participant.prepared_dispatch_released && participant.engine != nullptr)
        cancelled_commands.emplace_back(participant.engine,
                                        participant.binding.value().command_target_id.value());
  }
  return std::any_of(cancelled_commands.begin(), cancelled_commands.end(), [](const auto& command) {
    return command.first->AdvanceGripperCommand(command.second).cancellation_pending;
  });
}

Result<void> ResourceAddressedExecutionKernel::reconcile_manual_operation_admission() {
  // OD-499 (57) F11: held elsewhere, the holder's release owes this lane a
  // pass (KernelOwingMutex).
  if (!submission_mutex_.try_lock_or_owe()) return Result<void>::Ok();
  std::unique_lock submission_lock(submission_mutex_, std::adopt_lock);
  std::optional<OperationStateDTO> terminal;
  RequestKey settlement_key;
  {
    std::lock_guard state_lock(state_mutex_);
    if (manual_operation_claim_.has_value()) {
      const auto manual_operation_id =
          manual_claim_operation(manual_operation_claim_->intent.owner_transaction_id);
      auto* operation =
          manual_operation_id ? find_active_operation_locked(*manual_operation_id) : nullptr;
      // OD-450: a Completed manual operation is retired by the Kernel itself
      // (`retire_completed_operations`); a stopped one is Reset here.
      if (operation != nullptr &&
          (operation->state.state == OperationStateKind::kStopped ||
           operation->state.state == OperationStateKind::kCancelledPreDispatch)) {
        // This is only a candidate. Clean-terminal eligibility is decided
        // once, inside apply_control's operation commit/state guard.
        terminal = operation->state;
        settlement_key = owned_kernel_request_key(operation->manual_settlement_key,
                                                  operation->state.operation_revision);
      }
    }
  }
  // Retired once the controller reported the cancelled goal (next owner wake).
  if (terminal.has_value() && stopped_gripper_cancel_pending(terminal->operation_id))
    return Result<void>::Ok();
  if (terminal.has_value()) {
    const OperationControlRequestDTO request{
        {settlement_key, "kernel.manual_settlement"},
        terminal->operation_id,
        terminal->operation_revision,
        "retire owner-confirmed clean terminal manual operation",
        {}};
    const auto retired = apply_control(request, OperationControlKind::kReset, true);
    if (!retired.ok()) {
      // The existing exact operation-control gate wins a concurrent Stop or
      // terminal transition. Reconsider only these races on the owner wake.
      const auto& refusal = retired.error();
      if (HasReason(refusal, ErrorReason::operation_not_resident) ||
          HasReason(refusal, ErrorReason::operation_control_state_invalid) ||
          HasReason(refusal, ErrorReason::operation_control_busy) ||
          HasReason(refusal, ErrorReason::operation_effect_in_flight) ||
          HasReason(refusal, ErrorReason::manual_operation_not_clean_terminal))
        return Result<void>::Ok();
      return Result<void>::Err(retired.error());
    }
  }
  return reconcile_manual_operation_admission_locked();
}

Result<void> ResourceAddressedExecutionKernel::reconcile_manual_operation_admission_locked() {
  std::lock_guard admission_lock(admission_lock_);
  std::optional<CellAdmissionClaimDTO> claim;
  std::optional<CellAdmissionSettlementEvidenceDTO> evidence;
  {
    std::lock_guard state_lock(state_mutex_);
    if (!manual_operation_claim_.has_value()) return Result<void>::Ok();
    claim = manual_operation_claim_;
    auto current = manual_operation_settlement_locked(*claim);
    if (!current.ok()) return Result<void>::Err(current.error());
    evidence = std::move(current.value());
  }
  if (!evidence.has_value()) return Result<void>::Ok();
  const auto released = cell_admission_owner_->ReleaseCellAdmissionClaim(
      {claim->intent.owner_role, claim->intent.owner_transaction_id,
       claim->intent.request_key,
       claim->acquired_admission_generation, claim->claim_generation, *evidence});
  if (!released.ok()) return Result<void>::Err(released.error());
  // A manual claim release leaves the Program claim as recorded: every
  // Program-cycle claim change refreshes itself (Acquire/Release above), so no
  // Program-run fence fact changes here.
  refresh_execution_claims();
  return Result<void>::Ok();
}

std::optional<CellAdmissionClaimDTO>
ResourceAddressedExecutionKernel::ReadHeldCellAdmissionClaim(
    const CellAdmissionClaimKindDTO kind) const {
  return cell_admission_owner_->held_claim(kind);
}

std::optional<CellAdmissionClaimDTO> ResourceAddressedExecutionKernel::ReadHeldCellAdmissionClaim(
    const CellAdmissionClaimKindDTO kind,
    const CellAdmissionOwnerTransactionId& owner_transaction_id) const {
  return cell_admission_owner_->held_claim(kind, owner_transaction_id);
}

std::vector<CellAdmissionClaimDTO> ResourceAddressedExecutionKernel::ReadHeldCellAdmissionClaims(
    const CellAdmissionClaimKindDTO kind) const {
  return cell_admission_owner_->held_claims(kind);
}

Result<CellAdmissionRecoveryReceiptDTO>
ResourceAddressedExecutionKernel::GetCellAdmissionRecoveryReceipt(
    const CellAdmissionRecoveryReceiptQueryDTO& query) const {
  return cell_admission_owner_->GetCellAdmissionRecoveryReceipt(query);
}

Result<void> ResourceAddressedExecutionKernel::ValidateProgramResetSceneAuthorization(
    const ProgramResetSceneAuthorizationDTO& authorization) const {
  std::lock_guard admission_lock(admission_lock_);
  return cell_admission_owner_->ValidateProgramResetSceneAuthorization(authorization);
}

Result<void> ResourceAddressedExecutionKernel::ValidateProgramResetPositionAuthorization(
    const ProgramResetPositionAuthorizationDTO& authorization) const {
  std::lock_guard submission_lock(submission_mutex_);
  std::lock_guard admission_lock(admission_lock_);
  {
    std::lock_guard state_lock(state_mutex_);
    if (pending_program_run_admission_ || !active_operations_.empty() ||
        operation_control_reconfiguration_busy_locked())
      return reject<void>(ErrorReason::program_reset_effects_not_settled);
    for (const auto& slot : resource_slots_->snapshot()) {
      if (slot.state != ResourceSlotState::kFree || slot.owner)
        return reject<void>(ErrorReason::program_reset_resources_not_settled);
    }
    // OD-215 (decided 1.i): the move back is motion; refused while the disk
    // cannot keep ManyForge's records. A Reset without it is unaffected.
    if (auto refusal = program_reset_position_disk_refusal_locked())
      return Result<void>::Err(std::move(*refusal));
  }
  return cell_admission_owner_->ValidateProgramResetPositionAuthorization(authorization);
}

std::optional<ErrorDTO> ResourceAddressedExecutionKernel::program_reset_position_disk_refusal()
    const {
  std::lock_guard state_lock(state_mutex_);
  return program_reset_position_disk_refusal_locked();
}

Result<void> ResourceAddressedExecutionKernel::notify_io_rule_evidence_processing(
    const std::shared_ptr<IIoSignalService>& affected_service) const {
  if (!affected_service || !config_.io_rule_evidence_processing_notification)
    return Result<void>::Ok();
  try {
    config_.io_rule_evidence_processing_notification(affected_service);
    return Result<void>::Ok();
  } catch (...) {
    return Result<void>::Err(MakeError(
        "internal_error", ErrorReason::io_rule_evidence_processing_notification_failed));
  }
}

Result<void> ResourceAddressedExecutionKernel::Publish(
    const ManagerLivenessObservationDTO& observation) {
  // Deliberately bypasses operation admission. Notify only after the owner's
  // health/transition mutexes and the invalidation's state/signal locks unwind.
  std::shared_ptr<IIoSignalService> affected_service;
  auto notification = Result<void>::Ok();
  auto result = [&] {
    const ScopeExit notify([&] {
      notification = notify_io_rule_evidence_processing(affected_service);
    });
    return cell_admission_owner_->Publish(observation, &affected_service);
  }();
  if (!notification.ok()) {
    if (result.ok()) return notification;
    // The notification's failure is the cause, unless the error has one.
    auto error = result.error();
    if (!error.cause) SetCause(error, notification.error());
    return Result<void>::Err(std::move(error));
  }
  return result;
}

Result<OperatorAlarmAttentionAcceptedDTO>
ResourceAddressedExecutionKernel::PublishOperatorAlarmAttention(
    const OperatorAlarmAttentionSnapshotDTO& snapshot) {
  if (auto valid = validate_operator_alarm_attention_snapshot(snapshot); !valid.ok()) {
    return Result<OperatorAlarmAttentionAcceptedDTO>::Err(valid.error());
  }
  if (snapshot.cell_id != config_.cell_id) {
    return Result<OperatorAlarmAttentionAcceptedDTO>::Err(
        MakeError("operator_alarm_attention_cell_mismatch", ErrorReason::operator_alarm_attention_cell_mismatch));
  }
  // Single-host precondition: a projection from another host or boot is
  // refused.
  if (config_.operator_alarm_attention.has_value() &&
      snapshot.owner_host_boot_id != config_.operator_alarm_attention->host_boot_id) {
    return Result<OperatorAlarmAttentionAcceptedDTO>::Err(
        MakeError("operator_alarm_attention_host_mismatch", ErrorReason::operator_alarm_attention_host_mismatch));
  }
  // A small bounded copy under the state lock that admission reads; Stop
  // acceptance never waits on any I/O here.
  //
  // Fencing contract. The one Headless sender lives exactly as long as this
  // Kernel (one application start), so its publications form one series:
  // generations are monotonic, and one generation names exactly one content:
  // identical content is the heartbeat that refreshes the receipt time, while
  // different content under the same generation is refused.
  std::lock_guard state_lock(state_mutex_);
  if (operator_alarm_attention_.has_value()) {
    const auto& retained = operator_alarm_attention_->snapshot;
    if (snapshot.generation < retained.generation) {
      return Result<OperatorAlarmAttentionAcceptedDTO>::Err(
          MakeError("operator_alarm_attention_stale", ErrorReason::operator_alarm_attention_generation_stale));
    }
    if (snapshot.generation == retained.generation && snapshot != retained) {
      return Result<OperatorAlarmAttentionAcceptedDTO>::Err(
          MakeError("operator_alarm_attention_conflict", ErrorReason::operator_alarm_attention_generation_conflict));
    }
  }
  const bool reset_position_refused = program_reset_position_disk_refusal_locked().has_value();
  operator_alarm_attention_ = RetainedOperatorAlarmAttentionDTO{snapshot, clock_.now()};
  // F19 reads the disk refusal (OD-219): marked at the unlock when it changed.
  if (program_reset_position_disk_refusal_locked().has_value() != reset_position_refused)
    state_mutex_.owe_change_signal();
  return Result<OperatorAlarmAttentionAcceptedDTO>::Ok(
      OperatorAlarmAttentionAcceptedDTO{snapshot.generation});
}

std::optional<ErrorDTO> ResourceAddressedExecutionKernel::operator_alarm_attention_refusal_locked(
    const std::vector<ResourceId>& reserved_resources) const {
  if (!config_.operator_alarm_attention.has_value()) return std::nullopt;
  std::optional<OperatorAlarmAttentionConfigurationDTO> active_configuration;
  if (stop_retained_bundle_id_.has_value() && stop_graph_revision_.has_value()) {
    active_configuration =
        OperatorAlarmAttentionConfigurationDTO{*stop_retained_bundle_id_, *stop_graph_revision_};
  }
  return evaluate_operator_alarm_motion_attention(
      operator_alarm_attention_, *config_.operator_alarm_attention, config_.cell_id,
      active_configuration, clock_.now(), reserved_resources);
}

std::optional<ErrorDTO> ResourceAddressedExecutionKernel::disk_cannot_keep_records_refusal_locked(
    const ErrorReason reason) const {
  if (!config_.operator_alarm_attention.has_value()) return std::nullopt;
  // The refusal's code is its reason's token.
  auto refusal = evaluate_disk_cannot_keep_records_refusal(
      operator_alarm_attention_, *config_.operator_alarm_attention, config_.cell_id,
      clock_.now(), link::EnumNameErrorReason(reason));
  if (refusal) refusal->reason = reason;
  return refusal;
}

std::optional<ErrorDTO>
ResourceAddressedExecutionKernel::program_reset_position_disk_refusal_locked() const {
  return disk_cannot_keep_records_refusal_locked(
      ErrorReason::reset_position_disk_cannot_keep_records);
}

namespace {
/// Visit the sealed resource lists in place. The release predicate needs
/// only an intersection, while operator attention needs the ordered union.
template <typename Visitor>
bool visit_selection_resources(const ProgramRunExecutionCaptureDTO& capture,
                               std::span<const std::uint32_t> node_indices, Visitor visit) {
  if (!capture.table || !capture.binding) return false;
  const auto& nodes = capture.table->nodes;
  for (const auto index : node_indices) {
    if (index >= nodes.size()) continue;
    for (const auto& effect : nodes[index].target_effects) {
      if (!effect.effectful) continue;
      // The exact sealed Program Binding names each target role's resources.
      for (const auto& target : capture.binding->target_bindings) {
        if (target.target != effect.target) continue;
        for (const auto& role : target.resource_role_bindings) {
          if (visit(role.resource_ids)) return true;
        }
      }
    }
  }
  return false;
}
}  // namespace

std::vector<ResourceId> ResourceAddressedExecutionKernel::program_selection_resources_locked(
    const std::vector<std::uint32_t>& node_indices) const {
  if (!program_cycle_claim_run_ || !program_cycle_claim_run_->capture) return {};
  std::set<ResourceId> resources;
  visit_selection_resources(*program_cycle_claim_run_->capture, node_indices, [&](const auto& ids) {
    resources.insert(ids.begin(), ids.end());
    return false;
  });
  return {resources.begin(), resources.end()};
}

bool ResourceAddressedExecutionKernel::program_selection_has_manual_operation_locked(
    const std::span<const std::uint32_t> node_indices) const {
  if (!program_cycle_claim_run_ || !program_cycle_claim_run_->capture) return false;
  const auto manual = [](const auto& item) {
    return !item.second->state.program_run_id && !item.second->ended();
  };
  const auto first = std::find_if(active_operations_.begin(), active_operations_.end(), manual);
  if (first == active_operations_.end()) return false;
  return visit_selection_resources(*program_cycle_claim_run_->capture, node_indices, [&](const auto& ids) {
    for (auto it = first; it != active_operations_.end(); ++it) {
      if (!manual(*it)) continue;
      const auto& operation = it->second;
      for (const auto& participant : operation->participants)
        for (const auto& resource : participant.resources)
          if (std::find(ids.begin(), ids.end(), resource) != ids.end()) return true;
    }
    return false;
  });
}

Result<void> ResourceAddressedExecutionKernel::check_program_node_motion_attention(
    const ProgramNodeMotionAttentionCheckDTO& request) const {
  std::lock_guard state_lock(state_mutex_);
  if (!program_cycle_claim_run_.has_value() || !program_cycle_claim_run_->capture ||
      !program_cycle_claim_run_->capture->table ||
      request.program_run_id != program_cycle_claim_run_->program_run_id) {
    return reject<void>(ErrorReason::program_selection_stale, ErrorCode::kInvalidStateTransition);
  }
  const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
  const auto node = std::lower_bound(
      nodes.begin(), nodes.end(), request.node_instance_id,
      [](const auto& row, const auto& id) { return row.instance_id < id; });
  if (node == nodes.end() || node->instance_id != request.node_instance_id) {
    return reject<void>(ErrorReason::program_node_unknown, ErrorCode::kInvalidRequest);
  }
  if (auto refusal = operator_alarm_attention_refusal_locked(program_selection_resources_locked(
          {static_cast<std::uint32_t>(node - nodes.begin())}))) {
    return Result<void>::Err(std::move(*refusal));
  }
  return Result<void>::Ok();
}

void ResourceAddressedExecutionKernel::retire_program_io_watches_locked(
    const ProgramRunNumber& run_id) {
  if (!program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != run_id ||
      program_cycle_claim_run_->io_watches_retired)
    return;
  auto& run = *program_cycle_claim_run_;
  // Close registration first, under the same Kernel -> signals lock order.
  run.io_watches_retired = true;
  run.io_watch_scopes.clear();
  if (io_signal_service_) {
    // The installed service must accept an exact owner/run previously accepted
    // by RegisterLevelWatch. An over-bound identity cannot own any such watch.
    (void)io_signal_service_->ReleaseRunWatches(run.program_run_id);
  }
}

Result<void> ResourceAddressedExecutionKernel::InstallProgramIoSignalService(
    std::shared_ptr<IIoSignalService> service, const RetainedBundleId& expected_retained_bundle_id,
    const GraphRevision& expected_graph_revision) {
  std::lock_guard state_lock(state_mutex_);
  if (!stop_retained_bundle_id_ || !stop_graph_revision_ ||
      *stop_retained_bundle_id_ != expected_retained_bundle_id ||
      *stop_graph_revision_ != expected_graph_revision) {
    return reject<void>(ErrorReason::io_signal_service_context_stale, ErrorCode::kStaleGeneration);
  }
  if (service == io_signal_service_) return Result<void>::Ok();
  if (global_io_rule_applied_context_) {
    return reject<void>(ErrorReason::io_signal_service_global_catalog_active, ErrorCode::kInvalidStateTransition);
  }
  if (has_active_io_rules_locked()) {
    return reject<void>(ErrorReason::io_signal_service_rules_active, ErrorCode::kInvalidStateTransition);
  }
  if (program_cycle_claim_run_ && program_cycle_claim_run_->capture) {
    return reject<void>(ErrorReason::io_signal_service_program_active, ErrorCode::kInvalidStateTransition);
  }
  const auto retired = retire_program_blackboard_source_locked();
  if (!retired.ok()) return retired;
  applied_program_blackboard_context_.reset();
  program_blackboard_source_.reset();
  program_blackboard_source_retired_ = false;
  io_signal_service_ = std::move(service);
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::validate_current_program_io_run_scope_locked(
    const ProgramRunMockSimulationScopeDTO& request) const {
  if (!program_cycle_claim_run_ ||
      !program_cycle_claim_run_->capture || !program_cycle_claim_run_->capture->binding ||
      !program_cycle_claim_run_->capture->table ||
      request.program_run_id != program_cycle_claim_run_->program_run_id ||
      request.claim_generation != program_cycle_claim_run_->claim_generation ||
      request.program_binding_id != program_cycle_claim_run_->capture->program_binding_id) {
    return reject<void>(ErrorReason::io_watch_scope_stale, ErrorCode::kStaleGeneration);
  }
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::validate_current_program_io_node_scope_locked(
    const ProgramIoWatchScopeReleaseRequestDTO& request) const {
  const auto current = validate_current_program_io_run_scope_locked(
      {request.program_binding_id, request.claim_generation, request.program_run_id});
  if (!current.ok()) return current;
  if (!valid_program_node_execution_scope(request.node)) {
    return reject<void>(ErrorReason::io_watch_scope_invalid, ErrorCode::kInvalidRequest);
  }
  const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
  const auto node =
      std::lower_bound(nodes.begin(), nodes.end(), request.node.node_instance_id,
                       [](const auto& row, const auto& id) { return row.instance_id < id; });
  if (node == nodes.end() || node->instance_id != request.node.node_instance_id)
    return reject<void>(ErrorReason::io_watch_node_unsupported, ErrorCode::kInvalidRequest);
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::validate_program_io_watch_scope_locked(
    const ProgramIoWatchScopeReleaseRequestDTO& request) const {
  const auto current = validate_current_program_io_node_scope_locked(request);
  if (!current.ok()) return current;
  const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
  const auto node = std::lower_bound(nodes.begin(), nodes.end(), request.node.node_instance_id,
      [](const auto& row, const auto& id) { return row.instance_id < id; });
  if (!std::any_of(
          node->target_effects.begin(), node->target_effects.end(), [](const auto& effect) {
            return effect.capability_id.value() == "io.gpio.wait_for_input" && !effect.effectful;
          })) {
    return reject<void>(ErrorReason::io_watch_node_unsupported, ErrorCode::kInvalidRequest);
  }
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::SetProgramRunMockSimulationPaused(
    const ProgramRunMockSimulationPauseRequestDTO& request) {
  // SAME current Run lock as START/END and actual Run retirement. The service
  // alone retains revision ordering and the host-monotonic remaining delays.
  std::lock_guard state_lock(state_mutex_);
  const auto current = validate_current_program_io_run_scope_locked(request.scope);
  if (!current.ok()) return current;
  if (request.run_revision == 0U)
    return reject<void>(ErrorReason::mock_simulation_invalid, ErrorCode::kInvalidRequest);
  if (program_cycle_claim_run_->io_watches_retired)
    return reject<void>(ErrorReason::mock_simulation_scope_stale, ErrorCode::kStaleGeneration);
  const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
  if (request.held_node_instance_ids.size() > nodes.size())
    return reject<void>(ErrorReason::mock_simulation_invalid, ErrorCode::kInvalidRequest);
  for (std::size_t index = 0U; index < request.held_node_instance_ids.size(); ++index) {
    const auto& id = request.held_node_instance_ids[index];
    if (id.empty() || id.value().size() > 128U || id.value().find('\0') != std::string::npos ||
        (index != 0U && !(request.held_node_instance_ids[index - 1U] < id)))
      return reject<void>(ErrorReason::mock_simulation_invalid, ErrorCode::kInvalidRequest);
    const auto found = std::lower_bound(nodes.begin(), nodes.end(), id,
        [](const auto& node, const auto& identity) { return node.instance_id < identity; });
    if (found == nodes.end() || found->instance_id != id)
      return reject<void>(ErrorReason::mock_simulation_node_unknown, ErrorCode::kInvalidRequest);
  }
  if (!io_signal_service_)
    return reject<void>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  return io_signal_service_->SetProgramRunMockSimulationPaused(request);
}

Result<void> ResourceAddressedExecutionKernel::EndProgramNodeMockSimulation(
    const ProgramNodeMockSimulationScopeDTO& scope) {
  std::lock_guard state_lock(state_mutex_);
  const auto current = validate_current_program_io_node_scope_locked(
      {scope.program_binding_id, scope.claim_generation, scope.program_run_id, scope.node});
  if (!current.ok()) return current;
  if (scope.node_start_index == 0U)
    return reject<void>(ErrorReason::mock_simulation_invalid, ErrorCode::kInvalidRequest);
  const auto& run = *program_cycle_claim_run_;
  if (!io_signal_service_)
    return reject<void>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  if (run.io_watches_retired) {
    // Only this already owner-retired, still-exact captured Run can obtain
    // its cleanup receipt here. Retry the SAME service with retained IDs:
    // the retired flag alone is not proof of successful cancellation.
    return io_signal_service_->ReleaseRunWatches(run.program_run_id);
  }
  return io_signal_service_->EndProgramNodeMockSimulation(scope, run.capture->table->nodes.size());
}

Result<ProgramNodeMockSimulationAcknowledgementDTO>
ResourceAddressedExecutionKernel::StartProgramNodeMockSimulation(
    const ProgramNodeMockSimulationRequestDTO& request) {
  using Reply = Result<ProgramNodeMockSimulationAcknowledgementDTO>;
  // SAME current Run owner serializes source mutation against authoritative
  // ReleaseRunWatches retirement. No duplicated index/replay state lives here.
  std::lock_guard state_lock(state_mutex_);
  const auto& scope = request.scope;
  const auto current = validate_current_program_io_node_scope_locked(
      {scope.program_binding_id, scope.claim_generation, scope.program_run_id, scope.node});
  if (!current.ok()) return Reply::Err(current.error());
  if (scope.node_start_index == 0U || request.signals.empty())
    return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::mock_simulation_invalid, ErrorCode::kInvalidRequest);
  const auto& run = *program_cycle_claim_run_;
  if (run.io_watches_retired)
    return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::mock_simulation_scope_stale, ErrorCode::kStaleGeneration);
  if (!io_signal_service_)
    return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  const auto& capture = *run.capture;
  const auto node = std::lower_bound(capture.table->nodes.begin(), capture.table->nodes.end(),
      scope.node.node_instance_id, [](const auto& row, const auto& id) { return row.instance_id < id; });
  const ProgramNodeIoConditionDTO* node_condition = nullptr;
  if (capture.io_conditions) {
    const auto found = std::find_if(capture.io_conditions->program_node_conditions.begin(),
        capture.io_conditions->program_node_conditions.end(), [&](const auto& row) {
          return row.node_instance_id == scope.node.node_instance_id;
        });
    if (found != capture.io_conditions->program_node_conditions.end()) node_condition = &*found;
  }
  std::vector<ResolvedProgramMockSimulationSignalDTO> resolved;
  resolved.reserve(request.signals.size());
  for (std::size_t index = 0; index < request.signals.size(); ++index) {
    const auto& row = request.signals[index];
    if (index != 0U && !(request.signals[index - 1U].signal < row.signal))
      return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::mock_simulation_invalid, ErrorCode::kInvalidRequest);
    const auto& signals = capture.binding->signal_bindings;
    const auto signal = std::lower_bound(signals.begin(), signals.end(), row.signal,
        [](const auto& value, const auto& id) { return value.reference < id; });
    if (signal == signals.end() || signal->reference != row.signal ||
        signal->direction != IoSignalDirection::kInput || signal->value_type != IoSignalValueType::kBoolean)
      return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::io_signal_unbound, ErrorCode::kInvalidRequest);
    const IoSignalId id{row.signal.component_id, row.signal.signal_name};
    const bool checked_condition_input = node_condition && node_condition->condition &&
        std::any_of(node_condition->condition->inputs().begin(), node_condition->condition->inputs().end(),
                    [&](const auto& input) {
                      const auto* actual = std::get_if<IoSignalId>(&input.source);
                      return actual && *actual == id;
                    });
    const bool direct_read_input = std::any_of(node->target_effects.begin(), node->target_effects.end(),
        [&](const auto& effect) {
          return !effect.effectful && effect.target == signal->target &&
              (effect.capability_id.value() == "io.gpio.get_input" ||
               effect.capability_id.value() == "io.gpio.wait_for_input");
        });
    if (!checked_condition_input && !direct_read_input)
      return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::mock_simulation_node_mismatch, ErrorCode::kInvalidRequest);
    const auto observation = io_signal_service_->ReadSignal(id);
    if (!observation.ok()) return Reply::Err(observation.error());
    const auto digest = ComputeIoSignalDescriptorDigest(observation.value().descriptor);
    if (!digest.ok()) return Reply::Err(digest.error());
    if (observation.value().cursor.catalog_generation == 0U || digest.value() != signal->signal_descriptor_digest)
      return reject<ProgramNodeMockSimulationAcknowledgementDTO>(ErrorReason::io_signal_descriptor_stale, ErrorCode::kStaleGeneration);
    resolved.push_back({id, digest.value(), observation.value().cursor.catalog_generation,
                        observation.value().installed_incarnation});
  }
  return io_signal_service_->StartProgramNodeMockSimulation(request, resolved, capture.table->nodes.size());
}

Result<IoWatchRegistrationDTO> ResourceAddressedExecutionKernel::RegisterProgramIoWatch(
    const ProgramIoWatchRequestDTO& request) {
  std::lock_guard state_lock(state_mutex_);
  const auto scope_valid = validate_program_io_watch_scope_locked(
      {request.program_binding_id, request.claim_generation, request.program_run_id, request.node});
  if (!scope_valid.ok()) return Result<IoWatchRegistrationDTO>::Err(scope_valid.error());
  if (program_cycle_claim_run_->io_watches_retired) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_watch_run_retired, ErrorCode::kInvalidStateTransition);
  }
  const auto& capture = *program_cycle_claim_run_->capture;
  const auto node = std::lower_bound(
      capture.table->nodes.begin(), capture.table->nodes.end(), request.node.node_instance_id,
      [](const auto& row, const auto& id) { return row.instance_id < id; });
  // The caller supplies a direct signal reference. Resolve the exact retained
  // signal before checking the node's qualified target capability.
  const auto& name = request.signal.signal_name;
  const bool changed_outside = name.size() > kChangedOutsideSignalSuffix.size() &&
                               name.ends_with(kChangedOutsideSignalSuffix);
  const ProgramSignalReferenceDTO base_signal{
      request.signal.component_id,
      changed_outside ? name.substr(0, name.size() - kChangedOutsideSignalSuffix.size()) : name};
  const auto& signals = capture.binding->signal_bindings;
  const auto signal = std::lower_bound(signals.begin(), signals.end(), base_signal,
      [](const auto& row, const auto& id) { return row.reference < id; });
  if (signal == signals.end() || signal->reference != base_signal) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_unbound, ErrorCode::kInvalidRequest);
  }
  if (node == capture.table->nodes.end() || node->instance_id != request.node.node_instance_id ||
      !std::any_of(node->target_effects.begin(), node->target_effects.end(), [&](const auto& effect) {
        return effect.target == signal->target &&
               effect.capability_id.value() == "io.gpio.wait_for_input" && !effect.effectful;
      })) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_watch_node_unsupported, ErrorCode::kInvalidRequest);
  }
  if (changed_outside && signal->direction != IoSignalDirection::kOutput) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_direction_mismatch, ErrorCode::kInvalidRequest);
  }
  if (!changed_outside && signal->direction != IoSignalDirection::kInput) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_direction_mismatch, ErrorCode::kUnsupportedCapability);
  }
  if (!changed_outside && signal->value_type != IoSignalValueType::kBoolean) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_type_mismatch, ErrorCode::kUnsupportedCapability);
  }
  if (!io_signal_service_) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  }
  auto& run = *program_cycle_claim_run_;
  if (run.io_watch_admission_closed) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_watch_scope_capacity_exhausted, ErrorCode::kInvalidStateTransition);
  }
  if (std::any_of(run.io_watch_scopes.begin(), run.io_watch_scopes.end(), [&](const auto& scope) {
        return !scope.registration && scope.node == request.node;
      })) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_watch_scope_released, ErrorCode::kInvalidStateTransition);
  }
  if (run.io_watch_scopes.size() >= capture.table->nodes.size()) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_watch_scope_capacity_exhausted, ErrorCode::kInvalidStateTransition);
  }
  // The sealed binding pins the bound signal (the output, for a
  // changed_outside watch); the watch then reads the core-held signal.
  const IoSignalId bound{signal->reference.component_id, signal->reference.signal_name};
  const auto observation = io_signal_service_->ReadSignal(bound);
  if (!observation.ok()) return Result<IoWatchRegistrationDTO>::Err(observation.error());
  const auto digest = ComputeIoSignalDescriptorDigest(observation.value().descriptor);
  if (!digest.ok()) return Result<IoWatchRegistrationDTO>::Err(digest.error());
  if (digest.value() != signal->signal_descriptor_digest) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_descriptor_stale, ErrorCode::kStaleGeneration);
  }
  if (changed_outside && !HoldsChangedOutside(observation.value().descriptor)) {
    return reject<IoWatchRegistrationDTO>(ErrorReason::io_signal_changed_outside_unavailable, ErrorCode::kInvalidRequest);
  }
  const IoSignalId id = changed_outside ? ChangedOutsideSignalId(bound) : bound;
  // Reserve cancellation capacity before the service can schedule any Mock
  // answer. A known failed registration has no effect and releases its slot.
  run.io_watch_scopes.push_back({request.node, std::nullopt});
  const auto registered = io_signal_service_->RegisterLevelWatch(
      {{request.program_run_id, request.node},
       id,
       request.expected_value,
       request.trigger});
  if (registered.ok()) {
    run.io_watch_scopes.back().registration = registered.value();
  } else {
    run.io_watch_scopes.pop_back();
  }
  return registered;
}

Result<ResourceAddressedExecutionKernel::BlendConfirmBinding>
ResourceAddressedExecutionKernel::BindBlendConfirm(const ProgramRunNumber run,
                                                   const std::span<const IoConfirmItemDTO> items) {
  using Reply = Result<BlendConfirmBinding>;
  std::shared_ptr<IIoSignalService> service;
  {
    std::lock_guard state_lock(state_mutex_);
    if (!program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != run ||
        !program_cycle_claim_run_->capture)
      return reject<BlendConfirmBinding>(ErrorReason::io_watch_run_retired, ErrorCode::kInvalidStateTransition);
    if (!io_signal_service_)
      return reject<BlendConfirmBinding>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
    const auto& signals = program_cycle_claim_run_->capture->binding->signal_bindings;
    for (const auto& item : items) {
      for (const auto& input : item.condition.inputs) {
        const auto* id = std::get_if<IoSignalId>(&input.source);
        if (id == nullptr) continue;
        // As a watch binds its signal (RegisterProgramIoWatch): the sealed
        // binding pins the input (the output, for `changed_outside`).
        const auto& name = id->name;
        const bool changed_outside = name.size() > kChangedOutsideSignalSuffix.size() &&
                                     name.ends_with(kChangedOutsideSignalSuffix);
        const ProgramSignalReferenceDTO base{
            id->controllable_component_id,
            changed_outside ? name.substr(0, name.size() - kChangedOutsideSignalSuffix.size()) : name};
        const auto signal = std::lower_bound(signals.begin(), signals.end(), base,
            [](const auto& row, const auto& reference) { return row.reference < reference; });
        if (signal == signals.end() || signal->reference != base)
          return reject<BlendConfirmBinding>(ErrorReason::io_signal_unbound, ErrorCode::kInvalidRequest);
        if (signal->direction != (changed_outside ? IoSignalDirection::kOutput : IoSignalDirection::kInput))
          return reject<BlendConfirmBinding>(ErrorReason::io_signal_direction_mismatch, ErrorCode::kInvalidRequest);
        if (!changed_outside && signal->value_type != IoSignalValueType::kBoolean)
          return reject<BlendConfirmBinding>(ErrorReason::io_signal_type_mismatch, ErrorCode::kUnsupportedCapability);
      }
    }
    service = io_signal_service_;
  }
  auto bound = service->BindConfirm(items);
  if (!bound.ok()) return Reply::Err(bound.error());
  return Reply::Ok(BlendConfirmBinding{std::move(service), std::move(bound.value())});
}

Result<IoWatchResultDTO> ResourceAddressedExecutionKernel::ReadProgramIoWatch(
    const IoWatchRegistrationDTO& registration) const {
  std::lock_guard state_lock(state_mutex_);
  if (!io_signal_service_) {
    return reject<IoWatchResultDTO>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  }
  return io_signal_service_->ReadWatch(registration);
}

Result<void> ResourceAddressedExecutionKernel::ReleaseProgramIoWatch(
    const IoWatchRegistrationDTO& registration) {
  std::lock_guard state_lock(state_mutex_);
  if (!io_signal_service_) {
    return reject<void>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  }
  const auto released = io_signal_service_->ReleaseWatch(registration);
  if (released.ok() && program_cycle_claim_run_) {
    // The exact known reply proves that this original register preceded its
    // release. Normal attempts do not accumulate a lifetime history budget.
    std::erase_if(program_cycle_claim_run_->io_watch_scopes, [&](const auto& scope) {
      return scope.registration && *scope.registration == registration;
    });
  }
  return released;
}

Result<void> ResourceAddressedExecutionKernel::ReleaseProgramIoWatchScope(
    const ProgramIoWatchScopeReleaseRequestDTO& request) {
  std::lock_guard state_lock(state_mutex_);
  const auto scope_valid = validate_program_io_watch_scope_locked(request);
  if (!scope_valid.ok()) return scope_valid;
  auto& run = *program_cycle_claim_run_;
  if (run.io_watches_retired) return Result<void>::Ok();
  if (!io_signal_service_) {
    return reject<void>(ErrorReason::io_signal_service_unavailable, ErrorCode::kUnsupportedCapability);
  }
  // Install the end fence before service calls or allocations can fail. A
  // failed cancellation is not an ACK, but late registration stays closed.
  const auto existing = std::find_if(run.io_watch_scopes.begin(), run.io_watch_scopes.end(),
                                     [&](const auto& scope) { return scope.node == request.node; });
  bool exhausted = false;
  if (existing != run.io_watch_scopes.end()) {
    existing->registration.reset();
    // Duplicate actual registrations share one retained uncertain-scope fence.
    const auto keep = static_cast<std::size_t>(existing - run.io_watch_scopes.begin());
    for (std::size_t index = run.io_watch_scopes.size(); index-- > keep + 1U;) {
      if (run.io_watch_scopes[index].node == request.node)
        run.io_watch_scopes.erase(run.io_watch_scopes.begin() + static_cast<std::ptrdiff_t>(index));
    }
  } else if (run.io_watch_scopes.size() >= run.capture->table->nodes.size()) {
    // A known release must never reopen admission for this unrecorded scope.
    run.io_watch_admission_closed = true;
    exhausted = true;
  } else {
    try {
      run.io_watch_scopes.push_back({request.node, std::nullopt});
    } catch (...) {
      // In particular, allocation failure cannot leave an ended unknown
      // register admissible. Still cancel any actual matching service watch.
      run.io_watch_admission_closed = true;
      exhausted = true;
    }
  }
  const auto released = io_signal_service_->ReleaseNodeWatches(
      {request.program_run_id, request.node});
  if (!released.ok()) return released;
  if (exhausted) {
    // Report the actual fault/fence instead of a false clean-cancel ACK.
    // Other watches are unchanged and no motion Stop is invented here.
    // The Run's watch admission is fenced; its matching watches are released.
    return Result<void>::Err(
        MakeError(ErrorCode::kExecutionRejected, ErrorReason::io_watch_scope_capacity_exhausted));
  }
  return Result<void>::Ok();
}

void ResourceAddressedExecutionKernel::ContainInternalFault(
    const std::string_view reason_code) noexcept {
  ContainInternalFault(MakeError(reason_code));
}

void ResourceAddressedExecutionKernel::ContainInternalFault(const ErrorDTO& error) noexcept {
  const std::string_view reason_code = error.code;
  try {
    {
      std::lock_guard state_lock(state_mutex_);
      // F8's runtime faults (the fault and its later count), at the unlock.
      state_mutex_.owe_change_signal();
      // One fault per runtime: a repeating throw only counts, so it requests
      // no further Halt (no journal growth per event).
      if (internal_fault_) {
        ++internal_fault_->later_count;
        return;
      }
      internal_fault_ = KernelInternalFaultDTO{std::string(reason_code), 0U, error};
    }
    // S11: the internal fault is a Halt (APPROVED): Stop all's hold and
    // scope, the claimed run frozen; operator class, internal transport. A
    // Stop is never refused.
    StopRequest request;
    request.request_key = mint_kernel_request_key();
    request.kind = StopKind::kInternalFault;
    request.selector = StopSelectorKind::kCell;
    request.source_label = "kernel.internal_fault";
    request.reason = reason_code;
    request.attribution_rank = StopAttribution{StopAttributionClass::kOperator, 0, 0U};
    (void)submit_stop(request);
  } catch (...) {
  }
  (void)std::fprintf(stderr, "manyforge_fault code=%.*s state=contained\n",
                     static_cast<int>(reason_code.size()), reason_code.data());
}

Result<AuthoringAdmissionDTO> ResourceAddressedExecutionKernel::ReplaceManagerLivenessRequiredSet(
    const ManagerLivenessRequiredSetDTO& required_set) {
  std::shared_ptr<IIoSignalService> affected_service;
  auto notification = Result<void>::Ok();
  auto result = [&] {
    const ScopeExit notify([&] {
      notification = notify_io_rule_evidence_processing(affected_service);
    });
    return cell_admission_owner_->ReplaceManagerLivenessRequiredSet(required_set,
                                                                    &affected_service);
  }();
  if (!notification.ok()) {
    if (result.ok()) return Result<AuthoringAdmissionDTO>::Err(notification.error());
    // The notification's failure is the cause, unless the error has one.
    auto error = result.error();
    if (!error.cause) SetCause(error, notification.error());
    return Result<AuthoringAdmissionDTO>::Err(std::move(error));
  }
  return result;
}

}  // namespace manyforge::core
