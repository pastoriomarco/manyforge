#include "resource_addressed_execution_kernel_internal.hpp"

namespace manyforge::core {
namespace {

/// The Stop control executor token of a participant that is stopping: its
/// Stop lane index and generation (§2.2). Absent when it holds no lane.
[[nodiscard]] std::optional<StopControlWorkToken> stopping_participant_token(
    const ActiveOperationParticipant& participant) noexcept {
  if (participant.stop.phase != StopPhase::kStopping || participant.stop.lane_index == kNoStopLane)
    return std::nullopt;
  return StopControlWorkToken{participant.stop.lane_index, participant.stop.lane_generation};
}

/// A Kernel-internal Stop of one whole operation (S14 and the lost final
/// dispatch admission): operator attribution, as today's acceptance gave
/// these Stops (none is the Program's own request). `target` must outlive the
/// call that consumes the request.
[[nodiscard]] StopRequest internal_operation_stop(const RequestKey& key, StopKind kind,
                                                  const StopOperationTargetDTO& target,
                                                  std::string_view source_label,
                                                  std::string_view reason,
                                                  std::optional<StopMode> mode = std::nullopt) {
  StopRequest request;
  request.request_key = key;
  request.kind = kind;
  request.selector = StopSelectorKind::kOperations;
  request.operations = std::span<const StopOperationTargetDTO>(&target, 1U);
  request.source_label = source_label;
  request.reason = reason;
  request.attribution_rank = StopAttribution{StopAttributionClass::kOperator, 0, 0U};
  request.mode = mode;
  return request;
}

}  // namespace

ResourceAddressedExecutionKernel::ActiveOperation*
ResourceAddressedExecutionKernel::find_pending_motion_operation_locked(
    const OperationNumber& operation_id) noexcept {
  for (auto& [id, operation] : active_operations_) {
    static_cast<void>(id);
    for (auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
      if (!slot->empty() && slot->key() == operation_id) return slot->mapped().get();
  }
  return nullptr;
}

const ResourceAddressedExecutionKernel::ActiveOperation*
ResourceAddressedExecutionKernel::find_pending_motion_operation_locked(
    const OperationNumber& operation_id) const noexcept {
  for (const auto& [id, operation] : active_operations_) {
    static_cast<void>(id);
    for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
      if (!slot->empty() && slot->key() == operation_id) return slot->mapped().get();
  }
  return nullptr;
}

std::optional<OperationNumber> ResourceAddressedExecutionKernel::find_event_operation_locked(
    const IResolvedParticipantExecutionEngine* engine, const std::uint64_t subordinate_id,
    const std::optional<std::uint64_t> subscription_id) const {
  if (engine == nullptr || subordinate_id == 0U) {
    return std::nullopt;
  }
  std::optional<OperationNumber> result;
  bool ambiguous = false;
  const auto consider = [&](const OperationNumber& id, const ActiveOperation& operation) {
    const ActiveOperationParticipant* participant = nullptr;
    if (subscription_id) {
      const auto found = std::find_if(operation.participants.begin(), operation.participants.end(),
          [&](const auto& item) { return item.engine_subscription_id == *subscription_id; });
      if (found != operation.participants.end()) participant = &*found;
    } else {
      participant = operation.participant_for(engine);
    }
    if (!participant || participant->subordinate_id != subordinate_id) return;
    if (result) ambiguous = true;
    else result = id;
  };
  for (const auto& [operation_id, operation] : active_operations_) {
    consider(operation_id, *operation);
    for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
      if (!slot->empty()) consider(slot->key(), *slot->mapped());
  }
  if (ambiguous) return std::nullopt;
  return result;
}

Result<void> ResourceAddressedExecutionKernel::record_late_cancel_uncertain(
    IResolvedParticipantExecutionEngine* engine, const std::uint64_t execution_id) {
  std::optional<OperationNumber> operation_id;
  double progress = 0.0;
  std::optional<OperationNumber> takeover_owner;
  const auto exact_uncertain = [&](const ActiveOperation& operation) {
    const auto* participant = operation.participant_for(engine);
    if (!participant || participant->subordinate_id != execution_id ||
        participant->payload_kind != OperationParticipantPayloadKind::kMotion)
      return false;
    const auto row = std::find_if(operation.state.participants.begin(),
                                  operation.state.participants.end(), [&](const auto& value) {
      return value.participant_id == participant->slot_owner.participant_id;
    });
    return operation.state.state == OperationStateKind::kInterventionRequired &&
           row != operation.state.participants.end() &&
           row->state == OperationStateKind::kInterventionRequired && row->terminal_fact &&
           row->terminal_fact->effect == ParticipantEffectKnowledge::kEffectUncertain;
  };
  {
    std::lock_guard lock(state_mutex_);
    operation_id = find_event_operation_locked(engine, execution_id);
    if (!operation_id) {
      const auto holds = [&](const ActiveOperation& operation) {
        const auto* participant = operation.participant_for(engine);
        return participant != nullptr && participant->subordinate_id == execution_id;
      };
      const bool held = std::any_of(
          active_operations_.begin(), active_operations_.end(), [&](const auto& row) {
            return holds(*row.second) ||
                   (!row.second->pending_motion_takeover.empty() &&
                    holds(*row.second->pending_motion_takeover.mapped())) ||
                   (!row.second->next_motion_takeover.empty() &&
                    holds(*row.second->next_motion_takeover.mapped()));
          });
      if (engine == nullptr || execution_id == 0U || held)
        return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
      // An execution is registered before its goal is sent, and its operation
      // is closed only with its end recorded: nothing is left to record.
      return Result<void>::Ok();
    }
    const auto* operation = find_active_operation_locked(*operation_id);
    if (!operation) {
      operation = find_pending_motion_operation_locked(*operation_id);
      for (const auto& [owner_id, owner] : active_operations_) {
        for (const auto* slot : {&owner->pending_motion_takeover, &owner->next_motion_takeover})
          if (!slot->empty() && slot->key() == *operation_id) takeover_owner = owner_id;
      }
    }
    if (!operation)
      return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
    if (terminal(operation->state.state) &&
        operation->state.state != OperationStateKind::kInterventionRequired)
      return reject<void>(ErrorReason::late_cancel_operation_terminal, ErrorCode::kInvariantViolation);
    const auto* participant = operation->participant_for(engine);
    if (!participant || participant->payload_kind != OperationParticipantPayloadKind::kMotion)
      return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
    const auto row = std::find_if(operation->state.participants.begin(),
                                  operation->state.participants.end(), [&](const auto& value) {
      return value.participant_id == participant->slot_owner.participant_id;
    });
    if (row == operation->state.participants.end())
      return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
    if (terminal(row->state) && row->state != OperationStateKind::kInterventionRequired)
      return reject<void>(ErrorReason::late_cancel_participant_terminal, ErrorCode::kInvariantViolation);
    // OD-583: Stop owns the outcome and its History record, including
    // uncertainty. A late handoff must not publish a second terminal.
    if (participant->stop_owns_reconciliation()) return Result<void>::Ok();
    progress = row->progress;
  }
  if (takeover_owner) {
    // Serialized with the incumbent's takeover commits; the exact uncertain
    // candidate snapshot is recorded again.
    OperationCommitGuard commit(*this, *takeover_owner);
    std::unique_lock lock(state_mutex_);
    auto* owner = find_active_operation_locked(*takeover_owner);
    auto* operation = find_pending_motion_operation_locked(*operation_id);
    const auto owned_by_original = [&] {
      if (!commit.claimed() || !owner || !owner->ordinary_commit_in_flight || !operation) return false;
      for (const auto* slot : {&owner->pending_motion_takeover, &owner->next_motion_takeover})
        if (!slot->empty() && slot->key() == *operation_id && slot->mapped().get() == operation)
          return true;
      return false;
    };
    if (!owned_by_original() || !exact_uncertain(*operation))
      return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
    auto capture = operation->state;
    stamp_operation_capture_locked(*operation, capture);
    operation->state.journal_capture_order = capture.journal_capture_order;
    post_operation_state_locked(
        *operation,
        JournalOperationState{std::move(capture), std::nullopt,
                              "late_cancel_uncertainty_confirmed", {}},
        "late_cancel_uncertainty_confirmed");
    return Result<void>::Ok();
  }
  const auto failure = MakeError("execution_aborted", ErrorReason::late_cancel_outcome_unknown);
  const ParticipantExecutionFact fact{ParticipantExecutionFactKind::kLocalFailure,
                                      ParticipantEffectKnowledge::kEffectUncertain, failure};
  bool durable_applied = false;
  const auto applied = apply_subordinate_state(*operation_id, engine, execution_id,
      OperationStateKind::kInterventionRequired, progress, failure, false, fact, true,
      &durable_applied);
  if (!applied.ok()) return applied;
  std::lock_guard lock(state_mutex_);
  const auto* operation = find_active_operation_locked(*operation_id);
  if (!durable_applied) {
    // Stop may have claimed this execution since the mapping above.
    const auto* participant = operation ? operation->participant_for(engine) : nullptr;
    if (participant && participant->subordinate_id == execution_id && participant->stop_owns_reconciliation())
      return Result<void>::Ok();
    return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
  }
  if (!operation || !exact_uncertain(*operation))
    return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::record_late_cancel_uncertain(
    IResolvedParticipantExecutionEngine* engine, const std::uint64_t preparation_id,
    const std::uint64_t command_id, const std::uint64_t generation, const CommandTargetId& target) {
  if (!engine || preparation_id == 0U || command_id == 0U || generation == 0U || target.empty())
    return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
  std::optional<OperationNumber> operation_id;
  double progress = 0.0;
  std::optional<ErrorDTO> prior_owner_loss;
  std::optional<ParticipantExecutionFact> prior_owner_loss_fact;
  {
    std::lock_guard lock(state_mutex_);
    bool stop_owned = false;
    bool open = false;
    for (const auto& [id, operation] : active_operations_) {
      const auto* participant = operation->participant_for(engine);
      open = open || (participant && participant->preparation_id == preparation_id);
      if (!participant || participant->payload_kind != OperationParticipantPayloadKind::kCapabilityCommand ||
          participant->preparation_id != preparation_id || participant->subordinate_id != command_id ||
          participant->subordinate_generation != generation ||
          participant->binding.value().command_target_id != target) continue;
      if (operation_id)
        return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
      operation_id = id;
      const auto row = std::find_if(operation->state.participants.begin(), operation->state.participants.end(),
          [&](const auto& value) { return value.participant_id == participant->slot_owner.participant_id; });
      if (row == operation->state.participants.end())
        return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
      if (terminal(operation->state.state) && operation->state.state != OperationStateKind::kInterventionRequired)
        return reject<void>(ErrorReason::late_cancel_operation_terminal, ErrorCode::kInvariantViolation);
      if (terminal(row->state) && row->state != OperationStateKind::kInterventionRequired)
        return reject<void>(ErrorReason::late_cancel_participant_terminal, ErrorCode::kInvariantViolation);
      // Keep checking for an ambiguous mapping even when Stop owns this command.
      stop_owned = participant->stop_owns_reconciliation();
      if (stop_owned) continue;
      progress = row->progress;
      if (row->state == OperationStateKind::kInterventionRequired && row->terminal_fact &&
          row->terminal_fact->effect == ParticipantEffectKnowledge::kEffectUncertain &&
          row->terminal_error &&
          HasReason(*row->terminal_error, ErrorReason::gripper_owner_lost_outcome_unknown)) {
        prior_owner_loss = row->terminal_error;
        prior_owner_loss_fact = row->terminal_fact;
      }
    }
    // As for a motion: registered before it is sent, closed only with its end
    // recorded.
    if (stop_owned || !open) return Result<void>::Ok();
  }
  if (!operation_id)
    return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
  const auto failure = prior_owner_loss.value_or(
      MakeError("execution_aborted", ErrorReason::late_gripper_cancel_outcome_unknown));
  const ParticipantExecutionFact fact = prior_owner_loss_fact.value_or(
      ParticipantExecutionFact{ParticipantExecutionFactKind::kLocalFailure,
                               ParticipantEffectKnowledge::kEffectUncertain, failure});
  bool durable_applied = false;
  const auto applied = apply_subordinate_state(*operation_id, engine, command_id,
      OperationStateKind::kInterventionRequired, progress, failure, false, fact, true,
      &durable_applied, preparation_id, generation, target);
  if (!applied.ok()) return applied;
  std::lock_guard lock(state_mutex_);
  const auto* operation = find_active_operation_locked(*operation_id);
  const auto* participant = operation ? operation->participant_for(engine) : nullptr;
  if (!participant || participant->preparation_id != preparation_id ||
      participant->subordinate_id != command_id || participant->subordinate_generation != generation ||
      participant->binding.value().command_target_id != target)
    return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
  if (!durable_applied) {
    if (participant->stop_owns_reconciliation()) return Result<void>::Ok();
    return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
  }
  const auto row = std::find_if(operation->state.participants.begin(), operation->state.participants.end(),
      [&](const auto& value) { return value.participant_id == participant->slot_owner.participant_id; });
  if (operation->state.state != OperationStateKind::kInterventionRequired ||
      row == operation->state.participants.end() || row->state != OperationStateKind::kInterventionRequired ||
      !row->terminal_fact || row->terminal_fact->effect != ParticipantEffectKnowledge::kEffectUncertain)
    return reject<void>(ErrorReason::late_cancel_projection_pending, ErrorCode::kExecutionRejected);
  return Result<void>::Ok();
}

Result<bool> ResourceAddressedExecutionKernel::confirm_prepared_command_no_effect(
    const OperationNumber& operation_id, IResolvedParticipantExecutionEngine* engine,
    const std::uint64_t preparation_id) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  OperationCommitGuard commit(*this, operation_id);
  IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
  OperationRevision revision(0U);
  std::shared_ptr<std::mutex> resident;
  bool proof_borrow_claimed = false;
  const ScopeExit release_proof_borrow([&] {
    if (!proof_borrow_claimed) return;
    std::lock_guard lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation ? operation->participant_for(engine) : nullptr;
    if (participant && operation->commit_mutex == resident && participant->preparation_id == preparation_id &&
        participant->prepared_motion_engine == prepared_engine) {
      participant->prepared_advance_in_flight = false;
      participant->settle_reconcile_owed();
      settle_completed_control_locked(operation_id);
      wake_stop_after_preparation_borrow_locked(operation_id);
    }
  });
  {
    std::lock_guard lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation ? operation->participant_for(engine) : nullptr;
    if (!participant || !participant->non_motion_transaction() || !preparation_id ||
        participant->preparation_id != preparation_id || participant->dispatch_effect_in_flight ||
        participant->prepare_in_flight || operation->pending_control || operation->recovery_effect_in_flight ||
        participant->subordinate_generation != 0U || !participant->prepared_motion_engine)
      return Result<bool>::Ok(false);
    prepared_engine = participant->prepared_motion_engine;
    revision = operation->state.operation_revision;
    resident = operation->commit_mutex;
    if (!participant->prepared_advance_in_flight && !participant->reconciliation_in_flight) {
      participant->prepared_advance_in_flight = true;
      proof_borrow_claimed = true;
    }
  }
  const auto observed = prepared_engine->ObservePreparedCapabilityCommand(preparation_id);
  if (!observed.ok()) return Result<bool>::Err(observed.error());
  const auto& snapshot = observed.value();
  if (snapshot.preparation_id != preparation_id ||
      snapshot.state != ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch ||
      snapshot.dispatch_result || !snapshot.participant)
    return Result<bool>::Ok(false);
  std::lock_guard lock(state_mutex_);
  auto* operation = find_active_operation_locked(operation_id);
  auto* participant = operation ? operation->participant_for(engine) : nullptr;
  if (!participant || operation->commit_mutex != resident ||
      operation->state.operation_revision != revision || operation->pending_control ||
      operation->recovery_effect_in_flight || participant->preparation_id != preparation_id ||
      participant->prepared_motion_engine != prepared_engine || participant->dispatch_effect_in_flight ||
      participant->prepare_in_flight || participant->subordinate_generation != 0U ||
      !participant->stop_cancelled_pre_dispatch || !participant->non_motion_transaction() ||
      snapshot.participant->operation_id != operation_id ||
      snapshot.participant->operation_revision != operation->accepted.operation_revision ||
      snapshot.participant->participant_id != participant->slot_owner.participant_id ||
      snapshot.participant->command_target_id != participant->binding.value().command_target_id)
    return Result<bool>::Ok(false);
  participant->prepared_engine_no_effect_confirmed = true;
  if (!snapshot.error && participant->last_subordinate_error) {
    if (participant->last_subordinate_error->code == to_string(ErrorCode::kInvalidRequest) &&
        HasReason(*participant->last_subordinate_error,
                  ErrorReason::prepared_command_dispatch_mismatch)) {
      // The exact actual owner has now proved its irreversible, clean
      // precommit cancellation after the real dispatch call returned. Its
      // expected rejected late Dispatch is a diagnostic, not a failed output.
      // Unknown/mismatched observations never reach this resident CAS.
      participant->last_subordinate_error.reset();
    }
  }
  return Result<bool>::Ok(true);
}

Result<void> ResourceAddressedExecutionKernel::discard_uncommitted_ordinary_preparations(
    const OperationNumber& operation_id, const ErrorDTO& failure) {
  struct Target final {
    IResolvedParticipantExecutionEngine* engine{};
    IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
    OperationParticipantPayloadKind kind{};
    bool pneumatic{};
    std::uint64_t preparation_id{};
    std::optional<ErrorDTO> failure;
  };
  std::vector<Target> targets;
  {
    std::lock_guard lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    if (!operation || operation->pending_control || operation->recovery_effect_in_flight ||
        operation->pre_dispatch_cancellation_in_flight)
      return Result<void>::Ok();
    if (operation->dispatch_barrier_released)
      return reject<void>(ErrorReason::pre_dispatch_failure_after_release, ErrorCode::kInvariantViolation);
    for (auto& participant : operation->participants) {
      if (participant.stop_owns_reconciliation()) continue;
      participant.last_subordinate_error = failure;
      if (participant.prepared_dispatch_released || participant.dispatch_effect_in_flight)
        return reject<void>(ErrorReason::pre_dispatch_failure_after_release, ErrorCode::kInvariantViolation);
      participant.stop_cancelled_pre_dispatch = true;
      const auto row = std::find_if(operation->state.participants.begin(), operation->state.participants.end(),
          [&](const auto& value) { return value.participant_id == participant.slot_owner.participant_id; });
      if (row == operation->state.participants.end())
        return reject<void>(ErrorReason::operation_participant_state_missing, ErrorCode::kInvariantViolation);
      if ((terminal(row->state) && participant.slot_state == ResourceSlotState::kTerminal) ||
          participant.prepare_in_flight || participant.prepared_advance_in_flight ||
          participant.reconciliation_in_flight) {
        // OD-499 (57) F11: when only a claim blocks it, the claim's holder
        // leaves this cancellation to a later reconcile pass; its clear
        // raises the change signal (`prepare_in_flight` raises at its own).
        if (!participant.prepare_in_flight &&
            !(terminal(row->state) && participant.slot_state == ResourceSlotState::kTerminal))
          participant.owe_reconcile();
        continue;
      }
      participant.prepared_advance_in_flight = true;
      targets.push_back({participant.engine, participant.prepared_motion_engine, participant.payload_kind,
                         participant.non_motion_transaction(), participant.preparation_id,
                         participant.last_subordinate_error});
    }
  }
  std::optional<ErrorDTO> first_error;
  for (const auto& target : targets) {
    auto cancelled = target.preparation_id == 0U ? Result<void>::Ok()
        : target.prepared_engine ? cancel_prepared_participant(*target.prepared_engine, target.kind,
                                                              target.preparation_id)
        : reject<void>(ErrorReason::prepared_cancellation_target_missing, ErrorCode::kInvariantViolation);
    {
      std::lock_guard lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant = operation ? operation->participant_for(target.engine) : nullptr;
      if (!participant || participant->preparation_id != target.preparation_id) continue;
      participant->prepared_advance_in_flight = false;
      participant->settle_reconcile_owed();
      if (!cancelled.ok()) participant->last_subordinate_error = cancelled.error();
    }
    if (cancelled.ok() && target.pneumatic &&
        target.preparation_id != 0U) {
      const auto proof = confirm_prepared_command_no_effect(operation_id, target.engine, target.preparation_id);
      if (!proof.ok()) continue;
      if (!proof.value()) continue;
    }
    const auto cause = !cancelled.ok() ? std::optional(cancelled.error()) : target.failure;
    auto applied = apply_subordinate_state(
        operation_id, target.engine, target.preparation_id,
        cause ? OperationStateKind::kInterventionRequired
              : OperationStateKind::kCancelledPreDispatch,
        0.0, cause, false,
        cancelled.ok() ? std::optional(ParticipantExecutionFact{
                             cause ? ParticipantExecutionFactKind::kLocalFailure
                                   : ParticipantExecutionFactKind::kCancelledBeforeDispatch,
                             ParticipantEffectKnowledge::kNoEffect, cause})
                       : std::nullopt);
    if (!cancelled.ok() && !first_error) first_error = cancelled.error();
    if (!applied.ok() && !first_error) first_error = applied.error();
  }
  return first_error ? Result<void>::Err(*first_error) : Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::fail_pre_dispatch(
    const OperationNumber& operation_id, ErrorDTO failure) {
  struct Cancellation final {
    IResolvedPreparedParticipantExecutionEngine* engine{};
    OperationParticipantPayloadKind payload_kind{OperationParticipantPayloadKind::kMotion};
    std::uint64_t preparation_id{};
  };
  std::vector<Cancellation> cancellations;
  std::vector<ResourceSlotReservationOwnerDTO> reservation_rows;
  enum class FailureRoute { kDone, kOrdinary, kWhole };
  const auto failure_route_locked = [&](const ActiveOperation* operation) {
    if (operation == nullptr) return FailureRoute::kDone;
    // This decision belongs to EACH locked ownership check. Stop can win
    // while the refusal is waiting for its commit gate.
    return operation->state.stop_event_id ? FailureRoute::kOrdinary : FailureRoute::kWhole;
  };
  FailureRoute route;
  {
    // A Stop-owned cancellation callback must not wait for the ordinary gate.
    std::lock_guard state_lock(state_mutex_);
    route = failure_route_locked(find_active_operation_locked(operation_id));
  }
  if (route == FailureRoute::kDone) return Result<void>::Ok();
  if (route == FailureRoute::kOrdinary)
    return discard_uncommitted_ordinary_preparations(operation_id, failure);
  {
    OperationCommitGuard commit(*this, operation_id);
    std::unique_lock state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    route = failure_route_locked(operation);
    if (route == FailureRoute::kDone) return Result<void>::Ok();
    if (route == FailureRoute::kOrdinary) {
      state_lock.unlock();
      commit.release();
      return discard_uncommitted_ordinary_preparations(operation_id, failure);
    }
    if (std::all_of(
            operation->participants.begin(), operation->participants.end(),
            [](const auto& participant) { return participant.stop_cancelled_pre_dispatch; })) {
      // This operation's abort already owns cancellation and final cleanup.
      return Result<void>::Ok();
    }
    if (operation->dispatch_barrier_released ||
        std::any_of(
            operation->participants.begin(), operation->participants.end(),
            [](const auto& participant) { return participant.prepared_dispatch_released; })) {
      return reject<void>(ErrorReason::pre_dispatch_failure_after_release, ErrorCode::kInvariantViolation);
    }

    cancellations.reserve(operation->participants.size());
    reservation_rows.reserve(operation->participants.size());
    operation->pre_dispatch_cancellation_in_flight = true;
    for (auto& participant : operation->participants) {
      participant.stop_cancelled_pre_dispatch = true;
      participant.last_subordinate_error = failure;
      if (participant.prepared_motion_engine != nullptr && participant.subordinate_id != 0U) {
        cancellations.push_back(Cancellation{participant.prepared_motion_engine,
                                             participant.payload_kind, participant.subordinate_id});
      }
      reservation_rows.push_back({participant.slot_owner, participant.resources});
    }
    // Nothing is published here: the refusal's end becomes visible only in
    // the section below that retires it, so a reader that sees the end can
    // move the robot at once (OD-258). Until then the Kernel treats it as
    // ended (`ActiveOperation::ended`).
  }

  std::optional<ErrorDTO> cancellation_failure;
  for (const auto& cancellation : cancellations) {
    auto cancelled = cancel_prepared_participant(*cancellation.engine, cancellation.payload_kind,
                                                 cancellation.preparation_id);
    if (!cancelled.ok() && !cancellation_failure.has_value()) {
      cancellation_failure = cancelled.error();
    }
  }

  OperationCommitGuard commit(*this, operation_id);
  std::unique_lock state_lock(state_mutex_);
  auto* operation = find_active_operation_locked(operation_id);
  if (operation == nullptr) return Result<void>::Ok();
  operation->pre_dispatch_cancellation_in_flight = false;
  mark_recovery_assessment_locked(*operation);
  NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
  if (operation->state.stop_event_id) {
    // Stop may also arrive while the refusal's provider cancellations are
    // out. Finish only the ordinary rows through their actual owner
    // proof/slot transition; moving rows remain Stop-owned.
    state_lock.unlock();
    commit.release();
    return discard_uncommitted_ordinary_preparations(operation_id, failure);
  }
  // An admission refusal takes the same no-effect failure outcome as a
  // failed preparation.
  for (auto& row : operation->state.participants) {
    row.state = OperationStateKind::kInterventionRequired;
    row.progress = 0.0;
    row.terminal_error = failure;
  }
  operation->state.state = OperationStateKind::kInterventionRequired;
  operation->state.updated_at_ns = clock_.now();
  stamp_operation_capture_locked(*operation, operation->state);
  if (cancellation_failure.has_value()) {
    for (auto& row : operation->state.participants) {
      if (row.state == OperationStateKind::kCancelledPreDispatch) {
        row.state = OperationStateKind::kInterventionRequired;
        row.terminal_error = cancellation_failure;
      }
    }
  }
  if (!cancellation_failure) {
    for (auto& row : operation->state.participants) {
      row.terminal_fact = ParticipantExecutionFact{
          row.terminal_error ? ParticipantExecutionFactKind::kLocalFailure
                             : ParticipantExecutionFactKind::kCancelledBeforeDispatch,
          ParticipantEffectKnowledge::kNoEffect, row.terminal_error};
    }
  }
  auto captured = operation->state;
  auto durable = record_operation_state_locked(captured, nullptr,
      cancellation_failure.has_value() ? "admission_refused_cancel_failed"
                                       : "admission_refused_before_dispatch");
  if (!durable.ok()) {
    return Result<void>::Err(durable.error());
  }
  if (!durable.value()) return Result<void>::Ok();
  operation->state = std::move(captured);
  // A reconcile pass's claim is no borrow: before dispatch the pass only
  // advances the preparation, whose own borrow is counted below, and it reads
  // the operation again by id afterwards. Counting it kept a refusal the pass
  // itself found (or overlapped) resident, and the robot's next move was
  // refused `participant_engine_busy` (OD-258).
  if (operation->dispatch_effect_in_flight() ||
      std::any_of(operation->participants.begin(), operation->participants.end(),
                  [](const auto& participant) {
                    return participant.preparation_borrow_in_flight();
                  })) {
    // A sibling may still hold a borrowed engine from before the abort. Keep
    // the fault resident; existing explicit Reset can retire it after drain.
    return Result<void>::Ok();
  }
  std::sort(reservation_rows.begin(), reservation_rows.end(),
            [](const auto& left, const auto& right) {
              return std::tie(left.owner.operation_id, left.owner.participant_id) <
                     std::tie(right.owner.operation_id, right.owner.participant_id);
            });
  const auto released = resource_slots_->release_batch(reservation_rows);
  if (!released.ok()) {
    return released;
  }
  for (auto& participant : operation->participants) {
    participant.slot_state = ResourceSlotState::kTerminal;
  }
  for (const auto& participant : operation->participants)
    if (participant.stop.phase == StopPhase::kFailed)
      count_participant_phase_locked(participant, StopPhase::kFailed, std::nullopt);
  {
    auto retained = operation->state;
    fill_participant_stop_observations(operation->participants, retained);
    retain_historical_operation_locked(std::move(retained));
  }
  active_operations_.erase(operation_id);
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::advance_prepared_motion(
    const OperationNumber& operation_id, IResolvedParticipantExecutionEngine* engine) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  struct Target final {
    IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
    IResolvedParticipantExecutionEngine* engine{};
    std::uint64_t subordinate_id{};
    RuntimeParticipantBinding binding;
    RuntimeParticipantStopReadiness readiness;
    std::vector<HardStopResourceLimitDTO> retained_default_stop_limits;
    MotionInterruptNodeCategory stop_node_category{MotionInterruptNodeCategory::kGeneric};
    VerifiedParticipantStopPlan ordinary_stop_plan;
    std::optional<VerifiedParticipantStopPlan> fault_stop_plan;
  };
  std::optional<Target> target;
  {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
    if (participant == nullptr ||
        participant->payload_kind != OperationParticipantPayloadKind::kMotion ||
        operation->recovery_effect_in_flight || participant->prepared_motion_engine == nullptr ||
        participant->subordinate_id == 0U || participant->prepared_dispatch_released ||
        participant->prepared_advance_in_flight || participant->prepared_participant.has_value() ||
        operation->dispatch_barrier_released ||
        (operation->ended() && !operation->state.stop_event_id.has_value())) {
      // OD-499 (57) F11: another advance holds the claim; its clear owes the
      // next reconcile pass (only this cause: the pass's own claim never
      // owes itself, E7).
      if (participant != nullptr && participant->prepared_advance_in_flight)
        participant->reconcile_owed = true;
      return Result<void>::Ok();
    }
    if (!operation->pending_motion_takeover.empty() && operation->state.preemption &&
        operation->state.preemption->kind == OperationPreemptionKind::kSupersededUnsent)
      return Result<void>::Ok();
    participant->prepared_advance_in_flight = true;
    target.emplace(Target{
        participant->prepared_motion_engine, participant->engine, participant->subordinate_id,
        participant->binding, *participant->stop_readiness,
        participant->retained_default_stop_limits, participant->stop_node_category,
        participant->ordinary_stop_plan, participant->fault_stop_plan});
  }

  const auto release_claim = [&]() {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(target->engine);
    if (participant != nullptr && participant->subordinate_id == target->subordinate_id) {
      participant->prepared_advance_in_flight = false;
      participant->settle_reconcile_owed();
      settle_completed_control_locked(operation_id);
      wake_stop_after_preparation_borrow_locked(operation_id);
    }
  };

  auto snapshot = target->prepared_engine->ObservePreparedMotion(target->subordinate_id);
  if (!snapshot.ok()) {
    release_claim();
    return Result<void>::Err(snapshot.error());
  }
  if (snapshot.value().execution_id != target->subordinate_id) {
    release_claim();
    return reject<void>(ErrorReason::prepared_motion_observation_identity_mismatch, ErrorCode::kInvariantViolation);
  }
  if (snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kPreparing) {
    release_claim();
    return Result<void>::Ok();
  }

  if (snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed ||
      snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch) {
    const bool cancelled =
        snapshot.value().state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
    const auto failure = snapshot.value().error.value_or(
        cancelled ? MakeError(ErrorCode::kInvalidStateTransition,
                              ErrorReason::prepared_motion_cancelled_pre_dispatch)
                  : MakeError(ErrorCode::kExecutionRejected,
                              ErrorReason::prepared_motion_prepare_failed));
    bool stop_owns_terminal = false;
    {
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant =
          operation == nullptr ? nullptr : operation->participant_for(target->engine);
      if (participant != nullptr) {
        participant->prepared_advance_in_flight = false;
        participant->settle_reconcile_owed();
        participant->last_subordinate_error = failure;
        stop_owns_terminal = participant->stop_owns_reconciliation();
        if (stop_owns_terminal) {
          settle_completed_control_locked(operation_id);
          wake_stop_after_preparation_borrow_locked(operation_id);
        }
      }
    }
    if (stop_owns_terminal) {
      return Result<void>::Ok();
    }
    return apply_subordinate_state(
        operation_id, target->engine, target->subordinate_id,
        cancelled ? OperationStateKind::kStopped : OperationStateKind::kInterventionRequired, 0.0,
        cancelled ? std::optional<ErrorDTO>{} : std::optional(failure));
  }

  if (!snapshot.value().participant || !snapshot.value().backend_prepare_result ||
      snapshot.value().state != ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
    release_claim();
    return reject<void>(ErrorReason::prepared_motion_observation_invalid, ErrorCode::kInvariantViolation);
  }
  if (snapshot.value().participant->controller().ordinary_stop_plan != target->ordinary_stop_plan ||
      !prepared_fault_stop_plan_matches(snapshot.value().participant->controller().fault_stop_plan,
                                        target->fault_stop_plan) ||
      prepare_participant_result_field_error(*snapshot.value().backend_prepare_result,
                                             *snapshot.value().participant)
          .has_value()) {
    release_claim();
    return reject<void>(ErrorReason::prepared_motion_product_mismatch, ErrorCode::kInvariantViolation);
  }

  return release_prepared_dispatch_barrier(operation_id, target->engine, target->subordinate_id,
                                           *snapshot.value().participant, snapshot.value().prepared_used);
}

void ResourceAddressedExecutionKernel::settle_deferred_capability_stop(
    const OperationNumber& operation_id, IResolvedParticipantExecutionEngine* participant_engine,
    IResolvedParticipantExecutionEngine* settlement_engine,
    const AddressedParticipantStopSettlementRequestDTO& request) {
  // The same exact settlement the Stop would have requested had the command
  // already returned (the Stop did not wait for it).
  std::optional<ErrorDTO> failure;
  std::optional<KernelRecoveryAssessmentDTO> decision;
  if (settlement_engine == nullptr) {
    failure = MakeError(ErrorCode::kInvariantViolation, ErrorReason::participant_stop_settlement_authority_missing);
  } else {
    try {
      auto settled = settlement_engine->settle_addressed_participant_stop(request);
      if (!settled.ok()) {
        failure = settled.error();
      } else {
        const auto& value = settled.value();
        const auto& recovery = value.recovery_assessment;
        if (value.execution_id != request.execution_id ||
            value.stop_event_id != request.stop_event_id ||
            recovery.execution_id != request.execution_id ||
            (recovery.status != RecoveryAssessmentStatus::kRetryReady &&
             !stopped_awaiting_terminal_cleanup(recovery))) {
          failure = MakeError(ErrorCode::kInvariantViolation, ErrorReason::participant_stop_settlement_mismatch);
        } else {
          decision = std::move(settled.value().recovery_assessment);
        }
      }
    } catch (const std::exception& exception) {
      failure = caught_error(ErrorCode::kInvariantViolation,
                             ErrorReason::participant_stop_settlement_threw, exception);
    } catch (...) {
      failure = MakeError(ErrorCode::kInvariantViolation, ErrorReason::participant_stop_settlement_threw);
    }
  }
  std::lock_guard state_lock(state_mutex_);
  auto* operation = find_active_operation_locked(operation_id);
  auto* participant =
      operation == nullptr ? nullptr : operation->participant_for(participant_engine);
  if (!participant) return;
  if (failure)
    participant->last_subordinate_error = std::move(failure);
  else if (participant->stop.started_by == request.stop_event_id)
    participant->stop_work.retirement_recovery = std::move(decision);
}

void ResourceAddressedExecutionKernel::settle_deferred_pre_dispatch_cancellations() noexcept {
  struct ReturnedCancellation final {
    OperationNumber operation_id;
    IResolvedParticipantExecutionEngine* engine{};
    AddressedParticipantStopSettlementRequestDTO request;
    OperationStateKind state{OperationStateKind::kStopped};
    std::optional<ErrorDTO> error;
  };
  try {
    std::vector<ReturnedCancellation> returned;
    {
      std::lock_guard state_lock(state_mutex_);
      for (auto& [operation_id, operation] : active_operations_) {
        for (auto& participant : operation->participants) {
          auto& deferred = participant.deferred_cancel_settlement;
          if (!deferred.has_value() || !deferred->returned_state.has_value() ||
              deferred->settlement_in_flight) {
            continue;
          }
          deferred->settlement_in_flight = true;
          returned.push_back(ReturnedCancellation{operation_id, participant.engine,
                                                  deferred->request, *deferred->returned_state,
                                                  deferred->returned_error});
        }
      }
    }
    for (auto& cancellation : returned) {
      std::optional<ErrorDTO> failure;
      if (cancellation.state == OperationStateKind::kStopped) {
        // The same exact settlement the Stop would have requested had the
        // cancellation already returned.
        settle_deferred_capability_stop(cancellation.operation_id, cancellation.engine,
                                        cancellation.engine, cancellation.request);
      } else {
        failure = cancellation.error.value_or(
            MakeError(ErrorCode::kExecutionAborted, ErrorReason::prepared_cancel_terminal_failed));
      }
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(cancellation.operation_id);
      auto* participant =
          operation == nullptr ? nullptr : operation->participant_for(cancellation.engine);
      if (participant == nullptr || !participant->deferred_cancel_settlement.has_value() ||
          participant->deferred_cancel_settlement->request.execution_id !=
              cancellation.request.execution_id) {
        continue;
      }
      if (failure.has_value()) {
        participant->last_subordinate_error = std::move(failure);
      }
      participant->deferred_cancel_settlement.reset();
      mark_recovery_assessment_locked(*operation);
    }
  } catch (...) {
  }
}

Result<void> ResourceAddressedExecutionKernel::release_prepared_dispatch_barrier(
    const OperationNumber& operation_id, IResolvedParticipantExecutionEngine* engine,
    std::uint64_t preparation_id, const PreparedOperationParticipantDTO& participant_product,
    bool prepared_used) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  // OD-515 (A1): rule states this call changed reach node conditions after its locks.
  const ScopeExit rule_states_after([this] { notify_rule_states_owed(); });
  struct DispatchTarget final {
    OperationParticipantId participant_id;
    OperationParticipantPayloadKind payload_kind{OperationParticipantPayloadKind::kMotion};
    IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
    IResolvedParticipantExecutionEngine* engine{};
    std::uint64_t preparation_id{};
    ContentDigest contract_digest;
    ControllerGoalId controller_goal_id;
  };
  struct CancellationTarget final {
    IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
    OperationParticipantPayloadKind payload_kind{OperationParticipantPayloadKind::kMotion};
    std::uint64_t preparation_id{};
  };

  auto io_stop_scratch = acquire_stop_scratch();
  StopHandoff& io_stop_handoff = io_stop_scratch.handoff();
  const ScopeExit publish_io_stop([&] { complete_stop_handoff(io_stop_handoff); });
  bool cancel_instead = false;
  bool non_motion_cancel = false;
  std::optional<CancellationTarget> cancellation_target;
  std::optional<StopControlWorkToken> stop_wakeup;
  std::vector<DispatchTarget> dispatch_targets;
  const ScopeExit release_advance([&] {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
    if (participant != nullptr && participant->preparation_id == preparation_id) {
      participant->prepared_advance_in_flight = false;
      participant->settle_reconcile_owed();
      settle_completed_control_locked(operation_id);
      // The Stop branch below wakes its Stop while this read still holds the
      // borrow; that pass can only wait. Wake it again now that it has ended.
      wake_stop_after_preparation_borrow_locked(operation_id);
    }
  });
  {
    OperationCommitGuard commit(*this, operation_id);
    std::unique_lock state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
    if (participant == nullptr || participant->subordinate_id != preparation_id) {
      return Result<void>::Ok();
    }
    if (!participant->prepared_dispatch_released && !operation->pending_motion_takeover.empty() &&
        operation->state.preemption &&
        operation->state.preemption->kind == OperationPreemptionKind::kSupersededUnsent) {
      // Newcomer acceptance precedes the asynchronous no-effect drain. The
      // existing addressed barrier must never release this superseded source.
      participant->prepared_advance_in_flight = false;
      participant->settle_reconcile_owed();
      return Result<void>::Ok();
    }
    fence_held_prepared_program_commands_locked(operation->state.program_run_id, io_stop_handoff);
    if (participant->stop_owns_reconciliation() && operation->state.stop_event_id.has_value()) {
      stop_wakeup = stopping_participant_token(*participant);
      if (stop_wakeup) stop_control_executor_->ArmDeadline(*stop_wakeup, clock_.now());
    } else if (participant->slot_state != ResourceSlotState::kReserved ||
               participant->stop_cancelled_pre_dispatch || operation->ended()) {
      cancel_instead = true;
      non_motion_cancel = participant->non_motion_transaction();
      // The read's borrow continues through disposal of its prepared product.
      participant->prepared_advance_in_flight = true;
      cancellation_target =
          CancellationTarget{participant->prepared_motion_engine, participant->payload_kind,
                             participant->subordinate_id};
    } else {
      participant->prepared_participant = participant_product;
      auto prepared_state = operation->state;
      const auto state_row =
          std::find_if(prepared_state.participants.begin(), prepared_state.participants.end(),
                       [&](const auto& row) {
                         return row.participant_id == participant->slot_owner.participant_id;
                       });
      if (state_row == prepared_state.participants.end()) {
        return reject<void>(ErrorReason::operation_participant_state_missing, ErrorCode::kInvariantViolation);
      }
      state_row->state = OperationStateKind::kPrepared;
      state_row->prepared_used = prepared_used;
      prepared_state.state = OperationStateKind::kPrepared;
      prepared_state.updated_at_ns = clock_.now();
      std::vector<PreparedMotionDiagnosticsDTO> motion_diagnostics;
      motion_diagnostics.reserve(operation->participants.size());
      for (const auto& candidate : operation->participants) {
        if (candidate.payload_kind != OperationParticipantPayloadKind::kMotion) {
          continue;
        }
        if (!candidate.prepared_participant.has_value()) {
          return reject<void>(ErrorReason::prepared_motion_product_missing, ErrorCode::kInvariantViolation);
        }
        auto diagnostic = prepared_motion_diagnostics(*candidate.prepared_participant);
        if (!diagnostic.ok()) {
          return Result<void>::Err(diagnostic.error());
        }
        diagnostic.value().replan_error = candidate.replan_error;
        motion_diagnostics.push_back(std::move(diagnostic.value()));
      }
      std::sort(motion_diagnostics.begin(), motion_diagnostics.end(),
                [](const auto& left, const auto& right) {
                  return left.participant_id < right.participant_id;
                });
      auto durable = record_operation_state_locked(prepared_state,
          operation->runtime_scale_status.has_value() ? &*operation->runtime_scale_status
                                                      : nullptr,
          participant->payload_kind == OperationParticipantPayloadKind::kMotion
              ? "subordinate_motion_prepared"
              : "subordinate_command_prepared",
          motion_diagnostics);
      if (!durable.ok()) {
        return Result<void>::Err(durable.error());
      }
      if (!durable.value()) {
        participant = operation->participant_for(engine);
        if (participant) { participant->prepared_advance_in_flight = false; participant->settle_reconcile_owed(); }
        return Result<void>::Ok();
      }
      fence_held_prepared_program_commands_locked(operation->state.program_run_id, io_stop_handoff);
      const auto cancelled_command = std::find_if(operation->participants.begin(),
          operation->participants.end(), [](const auto& candidate) {
            return candidate.non_motion_transaction() && candidate.stop_cancelled_pre_dispatch;
          });
      if (cancelled_command != operation->participants.end()) {
        auto* prepared_engine = cancelled_command->prepared_motion_engine;
        auto* cancelled_engine = cancelled_command->engine;
        const auto cancelled_id = cancelled_command->preparation_id;
        const auto resident = operation->commit_mutex;
        const bool own_cancel_claim = !cancelled_command->prepared_advance_in_flight;
        cancelled_command->prepared_advance_in_flight = true;
        state_lock.unlock();
        commit.release();
        const ScopeExit release_cancel([&] {
          if (!own_cancel_claim) return;
          std::lock_guard lock(state_mutex_);
          auto* current = find_active_operation_locked(operation_id);
          auto* row = current ? current->participant_for(cancelled_engine) : nullptr;
          if (row && current->commit_mutex == resident && row->preparation_id == cancelled_id) {
            row->prepared_advance_in_flight = false;
            row->settle_reconcile_owed();
            settle_completed_control_locked(operation_id);
            wake_stop_after_preparation_borrow_locked(operation_id);
          }
        });
        const auto cancelled = prepared_engine->CancelPreparedCapabilityCommand(cancelled_id);
        if (!cancelled.ok()) return cancelled;
        const auto proof = confirm_prepared_command_no_effect(operation_id, cancelled_engine, cancelled_id);
        if (!proof.ok()) return Result<void>::Ok();
        if (!proof.value()) return Result<void>::Ok();
        return apply_subordinate_state(operation_id, cancelled_engine, cancelled_id,
            OperationStateKind::kCancelledPreDispatch, 0.0, std::nullopt);
      }
      // Final pre-dispatch recheck. The
      // prepared-state write above released state_mutex_, so attention is
      // evaluated only here, in the same lock hold that transitions the
      // slots and releases dispatch: an alarm published or a projection
      // aged out at any earlier instant is observed. Dispatch none; the
      // shared pre-dispatch path cancels every prepared participant. Every
      // refusal here ends this advance's borrow first, so the failure is
      // not kept resident behind it (OD-258).
      const auto refuse_before_dispatch = [&](ErrorDTO refusal) {
        participant = operation->participant_for(engine);
        if (participant != nullptr) { participant->prepared_advance_in_flight = false; participant->settle_reconcile_owed(); }
        state_lock.unlock();
        commit.release();
        return fail_pre_dispatch(operation_id, std::move(refusal));
      };
      if (!operation->manual) {
        if (auto refusal = operator_alarm_attention_refusal_locked(
                operation_resources(operation->participants))) {
          operation->state = std::move(prepared_state);
          return refuse_before_dispatch(std::move(*refusal));
        }
      }

      // Interrupt evaluation is paused while the cell is latched.
      if (global_io_rule_catalog_ && !cell_latched_locked()) {
        const auto evaluated = global_io_rule_service_->EvaluateRules();
        if (!evaluated.ok()) return evaluated;
        const auto qualified = arm_pending_global_io_rules_locked();
        if (!qualified.ok()) return qualified;
        for (const auto& candidate : operation->participants) {
          if (const auto refusal =
                  global_io_rule_command_refusal_locked(candidate.binding.value(), operation)) {
            return refuse_before_dispatch(*refusal);
          }
        }
      }
      const auto armed = arm_io_rules_locked(*operation);
      if (!armed.ok()) {
        const auto retired = retire_io_rules_locked(*operation);
        if (!retired.ok()) {
          return retired;
        }
        return refuse_before_dispatch(armed.error());
      }
      auto response = process_io_rule_evidence_locked(io_stop_handoff, &operation_id);
      if (response.ok())
        response = process_global_io_rule_evidence_locked(io_stop_handoff, &operation_id);
      if (!response.ok()) {
        return response;
      }
      // A Stop that touched the operation settles it, except a pneumatic
      // logical record (OD-446): its Stop only stamped it (no fence, it
      // completes by itself), so nothing else would ever dispatch or end it.
      if (operation->state.stop_event_id &&
          !std::all_of(operation->participants.begin(), operation->participants.end(),
                       [](const auto& row) { return row.pneumatic_logical_record(); }))
        return Result<void>::Ok();
      for (const auto& candidate : operation->participants) {
        if (const auto refusal = global_io_rule_command_refusal_locked(candidate.binding.value(), operation)) {
          return refuse_before_dispatch(*refusal);
        }
      }
      // The durable Prepared copy predates arm/evidence evaluation. Preserve
      // those freshly owned outcomes for the same exact participant rows.
      if (!std::equal(prepared_state.participants.begin(),
                      prepared_state.participants.end(),
                      operation->state.participants.begin(),
                      operation->state.participants.end(),
                      [](const auto &prepared, const auto &current) {
                        return prepared.participant_id ==
                               current.participant_id;
                      })) {
        return reject<void>(ErrorReason::io_rule_participant_state_mismatch, ErrorCode::kInvariantViolation);
      }
      auto transitioned = resource_slots_->transition(operation->participants.front().slot_owner,
                                                      operation->participants.front().resources,
                                                      ResourceSlotState::kDispatched);
      if (!transitioned.ok()) {
        return transitioned;
      }
      for (std::size_t index = 0U; index < prepared_state.participants.size(); ++index)
        prepared_state.participants[index].io_rule_outcomes =
            std::move(operation->state.participants[index].io_rule_outcomes);
      operation->state = std::move(prepared_state);
      operation->dispatch_barrier_released = true;
      dispatch_targets.reserve(operation->participants.size());
      for (auto& candidate : operation->participants) {
        if (!candidate.prepared_participant.has_value() ||
            candidate.prepared_motion_engine == nullptr || candidate.subordinate_id == 0U) {
          return reject<void>(ErrorReason::released_prepared_product_missing, ErrorCode::kInvariantViolation);
        }
        const auto public_row =
            std::find_if(operation->state.participants.begin(),
                         operation->state.participants.end(), [&](const auto& row) {
                           return row.participant_id == candidate.slot_owner.participant_id;
                         });
        if (public_row == operation->state.participants.end()) {
          return reject<void>(ErrorReason::operation_participant_state_missing, ErrorCode::kInvariantViolation);
        }
        candidate.slot_state = ResourceSlotState::kDispatched;
        dispatch_targets.push_back(DispatchTarget{
            candidate.slot_owner.participant_id, candidate.payload_kind,
            candidate.prepared_motion_engine, candidate.engine, candidate.subordinate_id,
            candidate.prepared_participant->prepared_contract_digest,
            public_row->command_id});
      }
      std::sort(dispatch_targets.begin(), dispatch_targets.end(),
                [](const auto& left, const auto& right) {
                  return left.participant_id < right.participant_id;
                });
    }
  }

  if (stop_wakeup.has_value()) {
    stop_control_executor_->Publish(*stop_wakeup);
    return Result<void>::Ok();
  }
  if (cancel_instead) {
    const auto cancelled =
        cancellation_target.has_value() && cancellation_target->prepared_engine != nullptr
            ? cancel_prepared_participant(*cancellation_target->prepared_engine,
                                          cancellation_target->payload_kind,
                                          cancellation_target->preparation_id)
            : reject<void>(ErrorReason::prepared_cancellation_target_missing, ErrorCode::kInvariantViolation);
    {
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
      if (participant != nullptr && participant->subordinate_id == preparation_id) {
        participant->prepared_advance_in_flight = false;
        participant->settle_reconcile_owed();
        wake_stop_after_preparation_borrow_locked(operation_id);
        if (cancelled.ok()) {
          settle_completed_control_locked(operation_id);
        } else {
          participant->last_subordinate_error = cancelled.error();
        }
      }
    }
    if (!cancelled.ok()) return Result<void>::Err(cancelled.error());
    if (!non_motion_cancel) return Result<void>::Ok();
    const auto proof = confirm_prepared_command_no_effect(operation_id, engine, preparation_id);
    if (!proof.ok()) return Result<void>::Ok();
    if (!proof.value()) return Result<void>::Ok();
    return apply_subordinate_state(operation_id, engine, preparation_id,
        OperationStateKind::kCancelledPreDispatch, 0.0, std::nullopt);
  }

  for (const auto& dispatch_target : dispatch_targets) {
    struct AdmissionStop final {
      RequestKey key;
      StopOperationTargetDTO target;
      bool handover_stale{};
    };
    std::optional<AdmissionStop> admission_stop;
    std::optional<AddressedParticipantStopSettlementRequestDTO> deferred_settlement;
    IResolvedParticipantExecutionEngine* deferred_settlement_engine{};
    bool cancelled_before_provider = false;
    std::optional<ErrorDTO> global_dispatch_refusal;
    {
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant =
          operation == nullptr ? nullptr : operation->participant_for(dispatch_target.engine);
      if (participant == nullptr || participant->subordinate_id != dispatch_target.preparation_id) {
        continue;
      }
      if (participant->stop_owns_reconciliation()) continue;
      // Interrupt evaluation is paused while the cell is latched.
      if (global_io_rule_catalog_ && !cell_latched_locked()) {
        const auto evaluated = global_io_rule_service_->EvaluateRules();
        if (!evaluated.ok()) return evaluated;
        const auto qualified = arm_pending_global_io_rules_locked();
        if (!qualified.ok()) return qualified;
        global_dispatch_refusal = global_io_rule_command_refusal_locked(participant->binding.value(), operation);
        if (!global_dispatch_refusal) {
          auto response = process_io_rule_evidence_locked(io_stop_handoff, &operation_id);
          if (response.ok())
            response = process_global_io_rule_evidence_locked(io_stop_handoff, &operation_id);
          if (!response.ok()) return response;
          if (participant->stop_owns_reconciliation()) continue;
          global_dispatch_refusal = global_io_rule_command_refusal_locked(participant->binding.value(), operation);
        }
      }
      if (global_dispatch_refusal) {
        // OD-426: nothing was sent. Undo this advance's own release (the slot
        // leaves Dispatched for Terminal) and end its borrow, so the refusal
        // below ends the operation with no effect, as at the barrier.
        const auto ended = resource_slots_->transition(participant->slot_owner,
                                                       participant->resources,
                                                       ResourceSlotState::kTerminal);
        if (!ended.ok()) return ended;
        participant->slot_state = ResourceSlotState::kTerminal;
        operation->dispatch_barrier_released = false;
        if (auto* advancing = operation->participant_for(engine)) {
          advancing->prepared_advance_in_flight = false;
          advancing->settle_reconcile_owed();
        }
      } else {
        fence_held_prepared_program_commands_locked(operation->state.program_run_id, io_stop_handoff);
        cancelled_before_provider = participant->non_motion_transaction() &&
                                    participant->stop_cancelled_pre_dispatch;
        const bool handover_stale =
            operation->manual_handover &&
            !validate_manual_program_handover_locked(*operation->manual_handover).ok();
        const bool admission_closed = motion_admission_closed_locked();
        if ((admission_closed || handover_stale) && participant->non_motion_transaction()) {
          participant->stop_cancelled_pre_dispatch = true;
          participant->last_subordinate_error =
              MakeError(ErrorCode::kExecutionRejected,
                        handover_stale ? ErrorReason::manual_handover_scope_stale
                                       : ErrorReason::motion_admission_closed);
          cancelled_before_provider = true;
        } else if (admission_closed || handover_stale) {
          // Reuse exact Stop settlement for an admitted operation whose final
          // dispatch lost to a cell fault. Its unreleased product is cancelled.
          admission_stop = AdmissionStop{
              owned_kernel_request_key(operation->admission_closed_stop_key),
              StopOperationTargetDTO{operation_id, operation->state.operation_revision},
              handover_stale};
        } else if (!cancelled_before_provider) {
          participant->prepared_dispatch_released = true;
          participant->dispatch_effect_in_flight = true;
        }
      }
    }

    // The refused request was not sent: its typed refusal ends the
    // operation, its prepared product is cancelled and its resources freed.
    if (global_dispatch_refusal)
      return fail_pre_dispatch(operation_id, std::move(*global_dispatch_refusal));
    if (admission_stop.has_value()) {
      // Never refused (§5.3): the operation's participants are stopped.
      (void)submit_stop(internal_operation_stop(
          admission_stop->key, StopKind::kPreparedDispatchInvalid, admission_stop->target,
          "kernel.admission",
          admission_stop->handover_stale ? "manual_handover_scope_stale"
                                         : "motion_admission_closed"));
      return Result<void>::Ok();
    }

    if (cancelled_before_provider) {
      std::shared_ptr<std::mutex> resident;
      std::optional<ErrorDTO> cause;
      bool own_claim = false;
      {
        std::lock_guard lock(state_mutex_);
        auto* operation = find_active_operation_locked(operation_id);
        auto* participant = operation ? operation->participant_for(dispatch_target.engine) : nullptr;
        if (!participant || participant->preparation_id != dispatch_target.preparation_id ||
            participant->dispatch_effect_in_flight || participant->prepare_in_flight ||
            (participant->prepared_advance_in_flight && dispatch_target.engine != engine)) {
          // OD-499 (57) F11: left to a later reconcile pass after that claim.
          if (participant && participant->prepared_advance_in_flight &&
              dispatch_target.engine != engine)
            participant->reconcile_owed = true;
          continue;
        }
        resident = operation->commit_mutex;
        cause = participant->last_subordinate_error;
        own_claim = !participant->prepared_advance_in_flight;
        participant->prepared_advance_in_flight = true;
      }
      const ScopeExit release_cancel([&] {
        if (!own_claim) return;
        std::lock_guard lock(state_mutex_);
        auto* operation = find_active_operation_locked(operation_id);
        auto* participant = operation ? operation->participant_for(dispatch_target.engine) : nullptr;
        if (participant && operation->commit_mutex == resident &&
            participant->preparation_id == dispatch_target.preparation_id) {
          participant->prepared_advance_in_flight = false;
          participant->settle_reconcile_owed();
          settle_completed_control_locked(operation_id);
          wake_stop_after_preparation_borrow_locked(operation_id);
        }
      });
      const auto cancelled = dispatch_target.prepared_engine->CancelPreparedCapabilityCommand(
          dispatch_target.preparation_id);
      if (!cancelled.ok()) continue;
      const auto proof = confirm_prepared_command_no_effect(operation_id, dispatch_target.engine,
                                                            dispatch_target.preparation_id);
      if (!proof.ok() || !proof.value()) continue;
      const auto applied = apply_subordinate_state(operation_id, dispatch_target.engine,
          dispatch_target.preparation_id,
          cause ? OperationStateKind::kInterventionRequired : OperationStateKind::kCancelledPreDispatch,
          0.0, cause);
      if (!applied.ok()) return applied;
      continue;
    }

    Result<void> dispatched = Result<void>::Ok();
    std::optional<GripperCommandResultDTO> command_result;
    if (dispatch_target.payload_kind == OperationParticipantPayloadKind::kMotion) {
      dispatched = dispatch_target.prepared_engine->DispatchPreparedMotion(
          dispatch_target.preparation_id, dispatch_target.contract_digest);
    } else {
      auto command = dispatch_target.prepared_engine->DispatchPreparedCapabilityCommand(
          dispatch_target.preparation_id, dispatch_target.contract_digest,
          dispatch_target.controller_goal_id);
      if (!command.ok()) {
        dispatched = Result<void>::Err(command.error());
      } else if (!command.value().accepted || command.value().error.has_value() ||
                 command.value().command_id == 0U || command.value().generation == 0U) {
        dispatched = Result<void>::Err(command.value().error.value_or(
            MakeError(ErrorCode::kExecutionRejected, ErrorReason::subordinate_command_result_invalid)));
      } else {
        command_result = command.value();
      }
    }
    {
      // Returning from the provider ends the dispatch borrow, independently of
      // the ordinary state capture, so Stop can settle this participant.
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant =
          operation == nullptr ? nullptr : operation->participant_for(dispatch_target.engine);
      if (participant != nullptr && participant->subordinate_id == dispatch_target.preparation_id) {
        participant->dispatch_effect_in_flight = false;
        mark_recovery_assessment_locked(*operation);
        // A settlement refused while the dispatch was in flight
        // (`operation_effect_in_flight`) may be sent again now: the
        // section's unlock raises the change signal its waiters follow.
        state_mutex_.owe_change_signal();
        // OD-450: a completion held back by this dispatch is retired now.
        note_completed_retirement_locked(*operation);
        if (participant->deferred_stop_settlement.has_value()) {
          deferred_settlement = std::move(participant->deferred_stop_settlement);
          participant->deferred_stop_settlement.reset();
          deferred_settlement_engine = participant->engine;
        }
        if (!dispatched.ok()) {
          participant->last_subordinate_error = dispatched.error();
        } else if (command_result.has_value()) {
          participant->subordinate_id = command_result->command_id;
          participant->subordinate_generation = command_result->generation;
        }
        if (participant->stop_owns_reconciliation() && operation->state.stop_event_id.has_value()) {
          stop_wakeup = stopping_participant_token(*participant);
          if (stop_wakeup) stop_control_executor_->ArmDeadline(*stop_wakeup, clock_.now());
        }
      }
    }
    if (stop_wakeup.has_value()) {
      stop_control_executor_->Publish(*stop_wakeup);
    }
    if (deferred_settlement.has_value()) {
      settle_deferred_capability_stop(operation_id, dispatch_target.engine,
                                      deferred_settlement_engine, *deferred_settlement);
    }
    if (command_result.has_value()) {
      OperationCommitGuard commit(*this, operation_id);
      std::unique_lock state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant =
          operation == nullptr ? nullptr : operation->participant_for(dispatch_target.engine);
      if (participant != nullptr && !participant->stop_owns_reconciliation() &&
          participant->preparation_id == dispatch_target.preparation_id &&
          participant->subordinate_id == command_result->command_id &&
          participant->subordinate_generation == command_result->generation) {
        auto executing_state = operation->state;
        const auto public_row = std::find_if(
            executing_state.participants.begin(), executing_state.participants.end(),
            [&](const auto& row) { return row.participant_id == dispatch_target.participant_id; });
        if (public_row == executing_state.participants.end()) {
          dispatched =
              reject<void>(ErrorReason::operation_participant_state_missing, ErrorCode::kInvariantViolation);
        } else if (public_row->state == OperationStateKind::kPrepared ||
                   public_row->state == OperationStateKind::kDispatching) {
          // Reconciliation or Stop may already have advanced this participant
          // while we waited for the ordinary gate. Never restore an older state.
          public_row->state = OperationStateKind::kExecuting;
          if (operation->state.state != OperationStateKind::kInterventionRequired)
            executing_state.state = aggregate_participant_state(executing_state.participants);
          executing_state.updated_at_ns = clock_.now();
          auto durable = record_operation_state_locked(executing_state,
                                                       operation->runtime_scale_status.has_value()
                                                           ? &*operation->runtime_scale_status
                                                           : nullptr,
                                                       "subordinate_command_admitted");
          if (!durable.ok()) {
            dispatched = Result<void>::Err(durable.error());
          } else if (durable.value()) {
            operation->state = std::move(executing_state);
          }
        }
        if (!dispatched.ok()) participant->last_subordinate_error = dispatched.error();
      }
    }
    if (command_result && command_result->late_cancel_slot) {
      const auto& slot = command_result->late_cancel_slot;
      std::optional<CommandTargetId> failed_target;
      std::string failed_gripper_id;
      {
        std::lock_guard lock(slot->mutex);
        if (slot->preparation_id == dispatch_target.preparation_id &&
            slot->command_id == command_result->command_id &&
            slot->generation == command_result->generation && slot->target) {
          slot->receipt_installed = true;
          if (slot->state == GripperLateCancelState::kFailed && !slot->gripper_id.empty()) {
            if (!slot->handoff_running.exchange(true, std::memory_order_acq_rel)) {
              failed_target = slot->target;
              failed_gripper_id = slot->gripper_id;
            }
          }
        }
      }
      if (failed_target) {
        struct ReleaseHandoff {
          std::atomic<bool>& running;
          ~ReleaseHandoff() { running.store(false, std::memory_order_release); }
        } release_handoff{slot->handoff_running};
        // The session stays pinned across this unlocked call. A refused
        // hand-off remains visible to teardown and can be retried safely.
        const auto handed_off = record_late_cancel_uncertain(dispatch_target.engine,
            dispatch_target.preparation_id, command_result->command_id,
            command_result->generation, *failed_target);
        bool owner_notified = false;
        if (handed_off.ok()) {
          try {
            owner_notified = dispatch_target.engine->notify_exact_gripper_owner_loss_recorded(
                failed_gripper_id, command_result->command_id, command_result->generation);
          } catch (...) {
            // Preserve the failed slot until exact-session notification succeeds.
          }
        }
        if (owner_notified) {
          std::function<void()> state_changed;
          {
            std::lock_guard lock(slot->mutex);
            if (slot->state == GripperLateCancelState::kFailed &&
                slot->preparation_id == dispatch_target.preparation_id &&
                slot->command_id == command_result->command_id &&
                slot->generation == command_result->generation && slot->target == failed_target &&
                slot->gripper_id == failed_gripper_id) {
              slot->state = GripperLateCancelState::kHandedOff;
              state_changed = slot->state_changed;
            }
          }
          if (state_changed) state_changed();
        }
      }
    }
    if (dispatched.ok()) {
      continue;
    }
    bool held_no_effect = false;
    {
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant = operation ? operation->participant_for(dispatch_target.engine) : nullptr;
      held_no_effect = participant && participant->non_motion_transaction() &&
                       participant->stop_cancelled_pre_dispatch;
      // prepared_dispatch_released is historical Kernel permission, not engine commitment.
    }
    if (held_no_effect) {
      // The fence cancelled it under the Kernel state lock: the engine stores
      // its assessment here, unlocked, before the end is reported.
      const auto cancelled = dispatch_target.prepared_engine->CancelPreparedCapabilityCommand(
          dispatch_target.preparation_id);
      if (!cancelled.ok()) continue;
      const auto proof = confirm_prepared_command_no_effect(operation_id, dispatch_target.engine,
                                                            dispatch_target.preparation_id);
      if (!proof.ok()) continue;
      if (!proof.value()) continue;  // Unknown owner outcome retains its actual reservation.
      const auto applied = apply_subordinate_state(operation_id, dispatch_target.engine,
          dispatch_target.preparation_id, OperationStateKind::kCancelledPreDispatch, 0.0, std::nullopt);
      if (!applied.ok()) return applied;
      continue;
    }
    bool pneumatic_failure = false;
    {
      std::lock_guard state_lock(state_mutex_);
      const auto* current = find_active_operation_locked(operation_id);
      const auto* participant = current ? current->participant_for(dispatch_target.engine) : nullptr;
      pneumatic_failure = participant && participant->finishes_current_gripper_transaction();
    }
    if (pneumatic_failure) {
      auto failed = apply_subordinate_state(operation_id, dispatch_target.engine,
          dispatch_target.preparation_id, OperationStateKind::kFailed, 0.0, dispatched.error());
      if (!failed.ok()) return failed;
      continue;  // Ordinary final Failure.
    }
    return apply_subordinate_state(
        operation_id, dispatch_target.engine, dispatch_target.preparation_id,
        OperationStateKind::kInterventionRequired, 0.0, dispatched.error());
  }
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::advance_prepared_capability_command(
    const OperationNumber& operation_id, IResolvedParticipantExecutionEngine* engine) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  std::optional<std::uint64_t> cancelled_preparation;
  IResolvedPreparedParticipantExecutionEngine* cancelled_engine{};
  std::shared_ptr<std::mutex> cancelled_resident;
  std::optional<ErrorDTO> cancellation_cause;
  {
    std::lock_guard lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation ? operation->participant_for(engine) : nullptr;
    if (participant && participant->non_motion_transaction() &&
        participant->stop_cancelled_pre_dispatch && participant->preparation_id &&
        !participant->prepare_in_flight && !participant->dispatch_effect_in_flight &&
        !participant->prepared_advance_in_flight && !participant->reconciliation_in_flight &&
        !operation->pending_control && !operation->recovery_effect_in_flight &&
        participant->prepared_motion_engine) {
      cancelled_preparation = participant->preparation_id;
      cancelled_engine = participant->prepared_motion_engine;
      cancelled_resident = operation->commit_mutex;
      participant->prepared_advance_in_flight = true;
    } else if (participant && participant->non_motion_transaction() &&
               participant->stop_cancelled_pre_dispatch && participant->preparation_id &&
               !participant->prepare_in_flight && !participant->dispatch_effect_in_flight &&
               !operation->pending_control && !operation->recovery_effect_in_flight &&
               participant->prepared_motion_engine) {
      // OD-499 (57) F11: the cancellation waits for a claim (another
      // advance, or the pass that called this); its clear owes the next pass.
      participant->owe_reconcile();
    }
  }
  if (cancelled_preparation) {
    const auto cancelled =
        cancelled_engine->CancelPreparedCapabilityCommand(*cancelled_preparation);
    const auto proof = cancelled.ok() ? confirm_prepared_command_no_effect(operation_id, engine,
                                                                           *cancelled_preparation)
                                      : Result<bool>::Ok(false);
    bool current = false;
    {
      std::lock_guard lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant = operation ? operation->participant_for(engine) : nullptr;
      current = participant && operation->commit_mutex == cancelled_resident &&
                participant->preparation_id == *cancelled_preparation &&
                participant->prepared_motion_engine == cancelled_engine;
      if (current) {
        participant->prepared_advance_in_flight = false;
        participant->settle_reconcile_owed();
        if (!cancelled.ok()) participant->last_subordinate_error = cancelled.error();
        cancellation_cause = participant->last_subordinate_error;
        settle_completed_control_locked(operation_id);
        wake_stop_after_preparation_borrow_locked(operation_id);
      }
    }
    if (!current || !cancelled.ok() || !proof.ok() || !proof.value()) return Result<void>::Ok();
    return apply_subordinate_state(operation_id, engine, *cancelled_preparation,
                                   cancellation_cause ? OperationStateKind::kInterventionRequired
                                                      : OperationStateKind::kCancelledPreDispatch,
                                   0.0, cancellation_cause);
  }
  struct Target final {
    IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
    IResolvedParticipantExecutionEngine* engine{};
    std::uint64_t preparation_id{};
    RuntimeParticipantBinding binding;
    std::optional<RuntimeParticipantStopReadiness> readiness;
    std::vector<HardStopResourceLimitDTO> retained_default_stop_limits;
    MotionInterruptNodeCategory stop_node_category{MotionInterruptNodeCategory::kGeneric};
    VerifiedParticipantStopPlan ordinary_stop_plan;
  };

  std::optional<Target> target;
  {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
    if (participant == nullptr ||
        participant->payload_kind != OperationParticipantPayloadKind::kCapabilityCommand ||
        operation->recovery_effect_in_flight || participant->prepared_motion_engine == nullptr ||
        participant->subordinate_id == 0U || participant->prepared_dispatch_released ||
        participant->prepared_advance_in_flight || participant->prepared_participant.has_value() ||
        operation->dispatch_barrier_released ||
        (operation->ended() && !operation->state.stop_event_id.has_value())) {
      // OD-499 (57) F11: as advance_prepared_motion.
      if (participant != nullptr && participant->prepared_advance_in_flight)
        participant->reconcile_owed = true;
      return Result<void>::Ok();
    }
    const auto state_row =
        std::find_if(operation->state.participants.begin(), operation->state.participants.end(),
                     [&](const auto& row) {
                       return row.participant_id == participant->slot_owner.participant_id;
                     });
    if (state_row == operation->state.participants.end()) {
      return reject<void>(ErrorReason::operation_participant_state_missing, ErrorCode::kInvariantViolation);
    }
    participant->prepared_advance_in_flight = true;
    target.emplace(Target{participant->prepared_motion_engine, participant->engine,
                          participant->subordinate_id, participant->binding,
                          participant->stop_readiness, participant->retained_default_stop_limits,
                          participant->stop_node_category, participant->ordinary_stop_plan});
  }

  const auto release_claim = [&]() {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(target->engine);
    if (participant != nullptr && participant->subordinate_id == target->preparation_id) {
      participant->prepared_advance_in_flight = false;
      participant->settle_reconcile_owed();
      settle_completed_control_locked(operation_id);
      wake_stop_after_preparation_borrow_locked(operation_id);
    }
  };

  auto snapshot = target->prepared_engine->ObservePreparedCapabilityCommand(target->preparation_id);
  if (!snapshot.ok()) {
    release_claim();
    return Result<void>::Err(snapshot.error());
  }
  if (snapshot.value().preparation_id != target->preparation_id) {
    release_claim();
    return reject<void>(ErrorReason::prepared_command_observation_identity_mismatch, ErrorCode::kInvariantViolation);
  }
  if (snapshot.value().state == ResolvedPreparedCapabilityCommandStateDTO::kPreparationFailed ||
      snapshot.value().state == ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch) {
    const bool cancelled =
        snapshot.value().state == ResolvedPreparedCapabilityCommandStateDTO::kCancelledPreDispatch;
    const auto failure = snapshot.value().error.value_or(
        cancelled ? MakeError(ErrorCode::kInvalidStateTransition,
                              ErrorReason::prepared_command_cancelled_pre_dispatch)
                  : MakeError(ErrorCode::kExecutionRejected,
                              ErrorReason::prepared_command_prepare_failed));
    bool stop_owns_terminal = false;
    {
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      auto* participant =
          operation == nullptr ? nullptr : operation->participant_for(target->engine);
      if (participant != nullptr) {
        participant->prepared_advance_in_flight = false;
        participant->settle_reconcile_owed();
        participant->last_subordinate_error = failure;
        stop_owns_terminal = participant->stop_owns_reconciliation();
        if (stop_owns_terminal) {
          settle_completed_control_locked(operation_id);
          wake_stop_after_preparation_borrow_locked(operation_id);
        }
      }
    }
    if (stop_owns_terminal) {
      return Result<void>::Ok();
    }
    const bool pneumatic =
        target->readiness &&
        target->readiness->value().resolved_stop_base_plan.gripper_actuation_kind ==
            GripperActuationKind::kPneumatic;
    if (cancelled && pneumatic) {
      const auto proof =
          confirm_prepared_command_no_effect(operation_id, target->engine, target->preparation_id);
      if (!proof.ok()) return Result<void>::Ok();
      if (!proof.value()) return Result<void>::Ok();
    }
    return apply_subordinate_state(
        operation_id, target->engine, target->preparation_id,
        cancelled ? (pneumatic ? OperationStateKind::kCancelledPreDispatch
                               : OperationStateKind::kStopped)
                  : OperationStateKind::kInterventionRequired,
        0.0, cancelled ? std::optional<ErrorDTO>{} : std::optional(failure));
  }
  if (snapshot.value().state != ResolvedPreparedCapabilityCommandStateDTO::kPrepared ||
      !snapshot.value().participant || !snapshot.value().backend_prepare_result.has_value()) {
    release_claim();
    return reject<void>(ErrorReason::prepared_command_observation_invalid, ErrorCode::kInvariantViolation);
  }
  if (snapshot.value().participant->controller().ordinary_stop_plan !=
          target->ordinary_stop_plan ||
      prepare_participant_result_field_error(*snapshot.value().backend_prepare_result,
                                             *snapshot.value().participant)
          .has_value()) {
    release_claim();
    return reject<void>(ErrorReason::prepared_command_product_mismatch, ErrorCode::kInvariantViolation);
  }

  return release_prepared_dispatch_barrier(operation_id, target->engine, target->preparation_id,
                                           *snapshot.value().participant);
}

Result<void> ResourceAddressedExecutionKernel::apply_subordinate_state(
    const OperationNumber& operation_id, IResolvedParticipantExecutionEngine* engine,
    std::uint64_t subordinate_id, OperationStateKind state, double progress,
    std::optional<ErrorDTO> terminal_error, const bool observe_current_motion,
    std::optional<ParticipantExecutionFact> terminal_fact, const bool require_unfinalized_motion,
    bool* durable_applied, std::optional<std::uint64_t> exact_gripper_preparation,
    std::optional<std::uint64_t> exact_gripper_generation,
    std::optional<CommandTargetId> exact_gripper_target) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  if (durable_applied) *durable_applied = false;
  std::optional<ParticipantFinalStateDTO> final_state;
  {
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
    if (participant != nullptr && participant->stop_owns_reconciliation()) {
      // The participant's Stop attempt owns its terminal. A
      // synchronous Stop callback must never wait behind the ordinary gate.
      if (terminal_error.has_value() && participant->subordinate_id == subordinate_id)
        participant->last_subordinate_error = terminal_error;
      return Result<void>::Ok();
    }
  }
  OperationCommitGuard commit(*this, operation_id);
  std::optional<std::uint64_t> sampled_command_generation;
  std::optional<std::string> sampled_command_target;
  if (observe_current_motion) {
    // Callbacks and polling share this observation path under one writer gate.
    OperationParticipantPayloadKind payload_kind;
    std::uint64_t expected_generation{};
    std::string command_target;
    {
      std::lock_guard state_lock(state_mutex_);
      const auto* operation = find_active_operation_locked(operation_id);
      const auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
      if (participant == nullptr || participant->stop_owns_reconciliation() ||
          (participant->payload_kind == OperationParticipantPayloadKind::kCapabilityCommand &&
           participant->dispatch_effect_in_flight) ||
          participant->subordinate_id != subordinate_id)
        return Result<void>::Ok();
      payload_kind = participant->payload_kind;
      expected_generation = participant->subordinate_generation;
      command_target = participant->binding.value().command_target_id.value();
    }
    if (payload_kind == OperationParticipantPayloadKind::kCapabilityCommand) {
      terminal_fact.reset();
      const auto current = engine->AdvanceGripperCommand(command_target);
      if (current.gripper_id != command_target ||
          (current.state != GripperCommandState::kIdle &&
           (current.command_id != subordinate_id || current.generation != expected_generation)))
        return Result<void>::Ok();
      sampled_command_generation = expected_generation;
      sampled_command_target = command_target;
      progress = current.progress;
      terminal_error.reset();
      switch (current.state) {
        case GripperCommandState::kIdle:
          state = OperationStateKind::kInterventionRequired;
          terminal_error = MakeError("invariant_violation", ErrorReason::gripper_command_lost);
          break;
        case GripperCommandState::kExecuting:
          if (engine->rebuilt_gripper_unknown_pending(command_target, subordinate_id,
                                                      expected_generation)) {
            state = OperationStateKind::kInterventionRequired;
            terminal_error = MakeError("execution_aborted", ErrorReason::gripper_owner_lost_outcome_unknown);
            terminal_fact = ParticipantExecutionFact{ParticipantExecutionFactKind::kLocalFailure,
                                                       ParticipantEffectKnowledge::kEffectUncertain,
                                                       terminal_error};
          } else {
            state = OperationStateKind::kExecuting;
          }
          break;
        case GripperCommandState::kCompleted:
          state = OperationStateKind::kCompleted;
          break;
        case GripperCommandState::kFailed:
          state = OperationStateKind::kFailed;
          terminal_error =
              current.error.value_or(MakeError("execution_aborted", ErrorReason::gripper_command_failed_without_error));
          break;
      }
    } else {
      const auto current = engine->get_status();
      if (current.execution_id != subordinate_id) return Result<void>::Ok();
      terminal_fact = current.fact;
      final_state = current.final_state;
      const auto observed = participant_operation_state(current);
      if (observed != state) terminal_error.reset();
      state = observed;
      progress = current.progress;
      if (state != OperationStateKind::kFailed && state != OperationStateKind::kStopped &&
          state != OperationStateKind::kInterventionRequired &&
          state != OperationStateKind::kInterrupted) {
        terminal_error.reset();
      } else if (const auto fact_error = participant_fact_error(current); fact_error.has_value()) {
        terminal_error = fact_error;
      } else if (!terminal_error &&
                 (state != OperationStateKind::kStopped || current.last_error != ErrorCode::kSuccess)) {
        terminal_error = status_error(current.last_error);
      }
    }
  }
  std::unique_lock state_lock(state_mutex_);
  auto* active_operation = find_active_operation_locked(operation_id);
  auto* active_participant =
      active_operation == nullptr ? nullptr : active_operation->participant_for(engine);
  if (active_participant == nullptr || active_operation->recovery_effect_in_flight ||
      active_operation->pre_dispatch_cancellation_in_flight) {
    return Result<void>::Ok();
  }
  if (exact_gripper_preparation &&
      (active_participant->payload_kind != OperationParticipantPayloadKind::kCapabilityCommand ||
       active_participant->preparation_id != *exact_gripper_preparation ||
       active_participant->subordinate_id != subordinate_id ||
       !exact_gripper_generation || active_participant->subordinate_generation != *exact_gripper_generation ||
       !exact_gripper_target ||
       active_participant->binding.value().command_target_id != *exact_gripper_target))
    return reject<void>(ErrorReason::late_cancel_execution_unmapped, ErrorCode::kInvariantViolation);
  if (sampled_command_generation.has_value() &&
      (active_participant->subordinate_id != subordinate_id ||
       active_participant->subordinate_generation != *sampled_command_generation ||
       active_participant->binding.value().command_target_id.value() != *sampled_command_target ||
       active_participant->dispatch_effect_in_flight))
    return Result<void>::Ok();
  // Stop may have won while this ordinary callback waited for its writer
  // gate or sampled the subordinate. Its Stop attempt still owns settlement.
  if (active_participant->stop_owns_reconciliation()) {
    return Result<void>::Ok();
  }
  if (state == OperationStateKind::kPrepared && active_operation->pending_control.has_value() &&
      (active_operation->pending_control->accepted.control == OperationControlKind::kReset ||
       active_operation->pending_control->accepted.control ==
           OperationControlKind::kAcknowledgeCompleted)) {
    // The subordinate Idle transition confirms the settling effect. The
    // durable owner retains the terminal state named by the accepted control;
    // it does not republish that private FSM reset as a new active operation.
    return Result<void>::Ok();
  }
  if (active_participant->payload_kind == OperationParticipantPayloadKind::kMotion) {
    if (subordinate_id == 0U) {
      return reject<void>(ErrorReason::subordinate_execution_id_empty, ErrorCode::kInvariantViolation);
    }
    // The execute result establishes event ownership. Events observed before
    // that result are ignored rather than guessed from an engine-global slot;
    // reconcile_subordinate_state() closes the resulting observation window.
    if (active_participant->subordinate_id == 0U ||
        active_participant->subordinate_id != subordinate_id) {
      return Result<void>::Ok();
    }
  }

  auto desired_slot = slot_state_for(state);
  if (active_participant->finishes_current_gripper_transaction() &&
      active_participant->slot_state == ResourceSlotState::kStopping &&
      desired_slot == ResourceSlotState::kDispatched)
    desired_slot.reset();
  const auto desired_slot_value = desired_slot.value_or(active_participant->slot_state);
  const bool slot_changed =
      desired_slot.has_value() && active_participant->slot_state != desired_slot_value;
  const auto participant_iterator = std::find_if(
      active_operation->state.participants.begin(), active_operation->state.participants.end(),
      [&](const auto& participant) {
        return participant.participant_id == active_participant->slot_owner.participant_id;
      });
  if (participant_iterator == active_operation->state.participants.end()) {
    return reject<void>(ErrorReason::operation_participant_state_missing, ErrorCode::kInvariantViolation);
  }
  const auto& participant = *participant_iterator;
  if (require_unfinalized_motion && terminal(participant.state) &&
      participant.state != OperationStateKind::kInterventionRequired)
    return reject<void>(ErrorReason::late_cancel_participant_terminal, ErrorCode::kInvariantViolation);
  if (active_participant->payload_kind == OperationParticipantPayloadKind::kCapabilityCommand &&
      participant.terminal_fact && participant.terminal_fact->effect == ParticipantEffectKnowledge::kEffectUncertain &&
      participant.terminal_error &&
      HasReason(*participant.terminal_error, ErrorReason::gripper_owner_lost_outcome_unknown) &&
      !(durable_applied && state == participant.state &&
        same_error(terminal_error, participant.terminal_error) &&
        same_fact(terminal_fact, participant.terminal_fact))) {
    // Rebuilt-owner retirement may make the backend idle, but cannot rewrite
    // the already journaled uncertain outcome as a success or lost command.
    return Result<void>::Ok();
  }
  if (active_participant->non_motion_transaction() && terminal(participant.state) &&
      state != participant.state)
    return Result<void>::Ok();
  if (terminal(active_operation->state.state) && state != active_operation->state.state &&
      !(active_participant->non_motion_transaction() && !terminal(participant.state) &&
        active_participant->prepared_dispatch_released &&
        !active_participant->dispatch_effect_in_flight &&
        (state == OperationStateKind::kCompleted || state == OperationStateKind::kFailed)) &&
      !(state == OperationStateKind::kCancelledPreDispatch && !terminal(participant.state) &&
        active_participant->stop_cancelled_pre_dispatch &&
        active_participant->subordinate_generation == 0U &&
        !active_participant->dispatch_effect_in_flight &&
        (!active_participant->prepared_dispatch_released ||
         active_participant->prepared_engine_no_effect_confirmed)))
    return Result<void>::Ok();
  if (active_participant->finishes_current_gripper_transaction() &&
      participant.state == OperationStateKind::kFailed && participant.terminal_error &&
      participant.pneumatic_transaction_final) {
    // Late provider Success cannot rewrite the first terminal transaction.
    return Result<void>::Ok();
  }
  if (!std::isfinite(progress)) {
    return reject<void>(ErrorReason::subordinate_progress_invalid, ErrorCode::kInvariantViolation);
  }
  const double bounded_progress = std::clamp(progress, 0.0, 1.0);
  const bool failure_terminal = state == OperationStateKind::kFailed ||
                                state == OperationStateKind::kStopped ||
                                state == OperationStateKind::kInterrupted ||
                                state == OperationStateKind::kInterventionRequired;
  if (failure_terminal) {
    const bool generic_subordinate_error =
        terminal_error.has_value() &&
        HasReason(*terminal_error, ErrorReason::subordinate_terminal_error);
    if (!active_participant->finishes_current_gripper_transaction() &&
        active_operation->state.stop_event_id.has_value() &&
        participant.terminal_error.has_value()) {
      // Stop feedback cannot erase a cleanup fault already owned by this
      // participant. Its containment outcome is on its Stop state.
      terminal_error = participant.terminal_error;
    } else if ((!terminal_error.has_value() || generic_subordinate_error) &&
               active_participant->last_subordinate_error.has_value()) {
      terminal_error = active_participant->last_subordinate_error;
    }
  }
  // The Kernel's own fact on the row (never supplied by a provider): the
  // FINAL selected error after retained/provider fallbacks ends the pneumatic
  // transaction. Only the captured typed target mode grants it.
  bool pneumatic_transaction_final = false;
  if (state == OperationStateKind::kFailed &&
      active_participant->finishes_current_gripper_transaction()) {
    if (!terminal_error)
      terminal_error = MakeError("execution_aborted", ErrorReason::pneumatic_delivery_not_confirmed);
    pneumatic_transaction_final = true;
  }
  // Retain the participant's factual ending independently of the selected
  // cleanup/provider cause. Permissions qualify that association separately.
  if (!terminal(state)) terminal_fact.reset();
  const bool same_terminal_fact = same_fact(participant.terminal_fact, terminal_fact);
  const bool same_terminal_error =
      participant.terminal_error.has_value() == terminal_error.has_value() &&
      (!terminal_error.has_value() ||
       (same_error(*participant.terminal_error, *terminal_error) &&
        participant.pneumatic_transaction_final == pneumatic_transaction_final));
  if (!durable_applied && !slot_changed && participant.state == state && same_terminal_fact &&
      (!terminal(state) || same_terminal_error)) {
    // Progress is current presentation, not a durable lifecycle transition.
    // Retain the latest scalar without writing a full operation snapshot on
    // every sample. A later transition records its complete current state.
    if (participant.progress != bounded_progress) {
      participant_iterator->progress = bounded_progress;
      active_operation->state.updated_at_ns = clock_.now();
    }
    return Result<void>::Ok();
  }

  auto observed_state = active_operation->state;
  auto& observed_participant = *std::find_if(
      observed_state.participants.begin(), observed_state.participants.end(),
      [&](const auto& candidate) {
        return candidate.participant_id == active_participant->slot_owner.participant_id;
      });
  if (terminal(state) &&
      (!active_participant->io_rule_registrations.empty() ||
       std::any_of(participant_iterator->io_rule_outcomes.begin(),
                   participant_iterator->io_rule_outcomes.end(),
                   [](const auto& outcome) { return !outcome.terminal_cause; }))) {
    const auto retired = retire_participant_io_rules_locked(*active_participant);
    if (!retired.ok()) {
      return retired;
    }
    observed_participant.io_rule_outcomes = participant_iterator->io_rule_outcomes;
    for (auto& outcome : observed_participant.io_rule_outcomes) {
      if (outcome.stop_event_id) {
        // Cleanup can finish after a broader logical Stop response. Preserve
        // its actual/pending Stop result and winning operation fault cause.
        continue;
      }
      if (outcome.terminal_cause) continue;
      if (!outcome.evidence.source_losses.empty()) {
        outcome.terminal_cause = MotionExecutionTerminalCause::kFailed;
        outcome.error = MakeError("interrupt_source_unavailable", ErrorReason::io_rule_required_source_lost);
        if (state == OperationStateKind::kCompleted) {
          state = OperationStateKind::kFailed;
          terminal_error = outcome.error;
        }
      } else if (outcome.evidence.evaluation_error || outcome.evidence.trip) {
        outcome.terminal_cause = MotionExecutionTerminalCause::kFailed;
        outcome.error = outcome.evidence.evaluation_error.value_or(
            MakeError(kErrorMotionInterruptBackendStopFailed, ErrorReason::io_rule_terminal_without_response_certificate));
        if (state == OperationStateKind::kCompleted) {
          state = OperationStateKind::kFailed;
          terminal_error = outcome.error;
        }
      } else if (state == OperationStateKind::kCompleted && terminal_fact &&
                 terminal_fact->kind == ParticipantExecutionFactKind::kComputedCompletion &&
                 terminal_fact->effect == ParticipantEffectKnowledge::kEffectSettled) {
        outcome.terminal_cause = MotionExecutionTerminalCause::kNoSignalTrip;
      } else {
        outcome.terminal_cause = state == OperationStateKind::kStopped
                                     ? MotionExecutionTerminalCause::kStopped
                                     : MotionExecutionTerminalCause::kFailed;
        outcome.error = terminal_error;
      }
    }
  }
  if (terminal(state) && state != OperationStateKind::kInterventionRequired) {
    for (const auto& outcome : observed_participant.io_rule_outcomes) {
      if (!outcome.stop_result || !outcome.error || !outcome.evidence.trip ||
          outcome.terminal_cause != MotionExecutionTerminalCause::kFailed ||
          outcome.arbitration_disposition != IoRuleArbitrationDispositionDTO::kActive)
        continue;
      const auto policy = std::find_if(
          active_participant->io_motion_rule_policies.begin(),
          active_participant->io_motion_rule_policies.end(),
          [&](const auto& value) { return value.policy_id == outcome.registration.policy_id; });
      if (policy != active_participant->io_motion_rule_policies.end() && policy->semantics &&
          policy->semantics->preemption_action == InterruptPreemptionAction::kPreemptTrajectory &&
          policy->semantics->post_latch_disposition ==
              InterruptPostLatchDisposition::kFaultTerminal) {
        state = OperationStateKind::kFailed;
        terminal_error = outcome.error;
        pneumatic_transaction_final = false;
      }
    }
  }
  const bool journaled_gripper_owner_loss = sampled_command_generation && sampled_command_target &&
      terminal_fact && terminal_fact->effect == ParticipantEffectKnowledge::kEffectUncertain &&
      terminal_error && same_error(terminal_fact->error, terminal_error) &&
      HasReason(*terminal_error, ErrorReason::gripper_owner_lost_outcome_unknown);
  if (terminal(state) && state != OperationStateKind::kCompleted) {
    for (const auto& registration : registrations_) {
      const auto& slot = registration.speculation;
      if (slot && slot->request && slot->predecessor == operation_id) {
        slot->invalidated_request = slot->request;
        slot->invalidation = SpeculativePreparationInvalidation::kExecutingMotionFailed;
        slot->request = 0U;
      }
    }
  }
  observed_participant.state = state;
  observed_participant.progress = bounded_progress;
  observed_participant.terminal_fact = std::move(terminal_fact);
  // D27: kept once known (the motion's stop pose).
  if (final_state) observed_participant.final_state = std::move(final_state);
  if (terminal(state)) {
    observed_participant.terminal_error = std::move(terminal_error);
    observed_participant.pneumatic_transaction_final = pneumatic_transaction_final;
  }
  // An owed ordinary result changes its row, not an already latched
  // operation-level invariant fault which has no participant reducer cause.
  if (active_operation->state.state != OperationStateKind::kInterventionRequired)
    observed_state.state = aggregate_participant_state(observed_state.participants);
  if (observed_state.state != OperationStateKind::kInterventionRequired &&
      active_operation->has_pending_io_rule_response())
    observed_state.state = OperationStateKind::kStopping;
  observed_state.updated_at_ns = clock_.now();
  auto durable_state = record_operation_state_locked(observed_state,
      active_operation->runtime_scale_status.has_value() ? &*active_operation->runtime_scale_status
                                                         : nullptr,
      "subordinate_state_observed");
  if (!durable_state.ok()) {
    return Result<void>::Err(durable_state.error());
  }
  if (!durable_state.value()) return Result<void>::Ok();
  if (slot_changed) {
    auto transition = resource_slots_->transition(
        active_participant->slot_owner, active_participant->resources, desired_slot_value);
    if (!transition.ok()) {
      auto intervention = observed_state;
      intervention.state = OperationStateKind::kInterventionRequired;
      auto& failed_participant = *std::find_if(
          intervention.participants.begin(), intervention.participants.end(),
          [&](const auto& candidate) {
            return candidate.participant_id == active_participant->slot_owner.participant_id;
          });
      failed_participant.state = OperationStateKind::kInterventionRequired;
      failed_participant.terminal_error = transition.error();
      failed_participant.pneumatic_transaction_final = false;
      intervention.updated_at_ns = clock_.now();
      auto durable_failure =
          record_operation_state_locked(intervention,
                                        active_operation->runtime_scale_status.has_value()
                                            ? &*active_operation->runtime_scale_status
                                            : nullptr,
                                        "resource_transition_failed_after_state_observation");
      if (durable_failure.ok() && durable_failure.value()) {
        active_operation->state = std::move(intervention);
      }
      return transition;
    }
    active_participant->slot_state = desired_slot_value;
  }
  active_operation->state = std::move(observed_state);
  if (durable_applied) *durable_applied = true;
  // OD-450: the controller reported the completion: the Kernel settles it.
  note_completed_retirement_locked(*active_operation);
  state_lock.unlock();
  if (journaled_gripper_owner_loss) {
    // Only the applied owner-loss fact authorizes retiring this command.
    try { engine->notify_gripper_owner_loss_recorded(*sampled_command_target, subordinate_id,
                                                      *sampled_command_generation); }
    catch (...) { /* The exact command remains unknown. */ }
  }
  return Result<void>::Ok();
}

void ResourceAddressedExecutionKernel::on_engine_event(IResolvedParticipantExecutionEngine* engine,
                                                       const std::uint64_t subscription_id,
                                                       const KernelEvent& event) {
  if (event.type == KernelEventType::kParticipantDispatchOutcome) {
    // The participant's report of a committed send that a Stop found still
    // in flight. Records the outcome for that Stop and wakes its lane; the
    // Stop lane settles (never here, inside the participant's call).
    std::optional<StopControlWorkToken> stop_wakeup;
    {
      std::lock_guard state_lock(state_mutex_);
      const auto operation_id =
          find_event_operation_locked(engine, event.execution_id, subscription_id);
      auto* operation =
          operation_id.has_value() ? find_active_operation_locked(*operation_id) : nullptr;
      auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
      if (participant != nullptr &&
          participant->motion_send_outcome_awaited == event.execution_id) {
        participant->motion_send_outcome_awaited = 0U;
        const auto dispatched = event.details.find("dispatched");
        const bool sent = dispatched != event.details.end() && dispatched->second == "true";
        if (!sent && event.participant_fact.has_value() &&
            event.participant_fact->kind == ParticipantExecutionFactKind::kCancelledBeforeDispatch)
          participant->motion_send_refused_by_stop = event.execution_id;
        stop_wakeup = stopping_participant_token(*participant);
        if (stop_wakeup.has_value()) stop_control_executor_->ArmDeadline(*stop_wakeup, clock_.now());
      }
    }
    if (stop_wakeup.has_value()) stop_control_executor_->Publish(*stop_wakeup);
    return;
  }
  if (event.type == KernelEventType::kReplacementSourceReported ||
      event.type == KernelEventType::kReplacementSourceEnded) {
    // OD-662: an awaited hand-over source reported (or ended first); the
    // reconcile lane advances the pending hand-over (never here, inside the
    // worker's call). A report is kept: A ending before that advance is then
    // no unconfirmed controller state.
    if (event.type == KernelEventType::kReplacementSourceReported) {
      std::lock_guard lock(state_mutex_);
      for (auto& [id, operation] : active_operations_) {
        static_cast<void>(id);
        if (operation->pending_motion_takeover.empty() || operation->participants.empty()) continue;
        const auto& source = operation->participants.front();
        if (source.engine_subscription_id == subscription_id &&
            source.subordinate_id == event.execution_id) {
          operation->pending_motion_takeover.mapped()->takeover_source_reported = true;
          break;
        }
      }
    }
    NotifyExecutionEventChange();
    return;
  }
  if (event.type == KernelEventType::kRecoveryAssessmentChanged ||
      event.type == KernelEventType::kRecoveryObservationExtended) {
    // The engine's stored assessment changed: that of each active operation
    // it serves is published again.
    {
      std::lock_guard state_lock(state_mutex_);
      for (auto& [id, operation] : active_operations_) {
        static_cast<void>(id);
        if (operation->participant_for(engine) != nullptr)
          mark_recovery_assessment_locked(*operation);
      }
    }
    // Only the observation's deadline moved: nothing else follows.
    if (event.type == KernelEventType::kRecoveryObservationExtended) return;
  }
  // A path that failed its collision check and is planned again (planning
  // thread): the robot takes another path than the first one. A validation
  // that ends the preparation has no next attempt; its error is the operation's.
  if (event.type == KernelEventType::kValidationFailed && event.error &&
      event.details.contains("next_attempt_index")) {
    std::lock_guard state_lock(state_mutex_);
    const auto keep = [&](ActiveOperation& operation) {
      for (auto& participant : operation.participants)
        if (participant.engine_subscription_id == subscription_id &&
            (participant.subordinate_id == event.execution_id ||
             participant.subordinate_id == 0U) &&
            !participant.replan_error)
          participant.replan_error = event.error;
    };
    for (auto& [id, operation] : active_operations_) {
      static_cast<void>(id);
      keep(*operation);
      for (auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
        if (!slot->empty()) keep(*slot->mapped());
    }
  }
  std::optional<OperationNumber> pending_owner;
  bool accepted_blend{};
  {
    std::lock_guard lock(state_mutex_);
    for (const auto& [id, operation] : active_operations_) {
      if (operation->blend_source &&
          operation->participants.front().engine_subscription_id == subscription_id &&
          operation->participants.front().subordinate_id == event.execution_id) {
        pending_owner = operation->blend_source;
        accepted_blend = true;
        break;
      }
      if (operation->pending_motion_takeover.empty()) continue;
      const auto& pending = *operation->pending_motion_takeover.mapped();
      if (pending.participants.front().engine_subscription_id == subscription_id &&
          pending.participants.front().subordinate_id == event.execution_id &&
          event.execution_id != 0U) {
        pending_owner = id;
        if (pending.blend_token && pending.blend_token->state() ==
                                       ExecutionDispatchToken::State::kFenced) {
          // Retirement can join this very preparation thread. Its completion
          // wakes the reconcile lane, which owns that join outside state.
          state_mutex_.owe_change_signal();
          return;
        }
        accepted_blend = pending.blend_token &&
            pending.blend_token->blend_decision() == ExecutionDispatchToken::BlendDecision::kAccepted;
        break;
      }
    }
  }
  if (pending_owner) {
    if (accepted_blend) {
      const auto phase = event.details.find("phase");
      if (event.type == KernelEventType::kParticipantPrepared && phase != event.details.end() &&
          phase->second == "replacement_commit_safe_point")
        apply_accepted_blend(*pending_owner, event.execution_id);
      return;
    }
    const auto phase = event.details.find("phase");
    if (phase != event.details.end() && phase->second == "blend_response") {
      // Retirement can join the preparation worker that emitted this event.
      NotifyExecutionEventChange();
      return;
    }
    (void)advance_motion_takeover(*pending_owner);
    return;
  }
  // S14: a Kernel-internal Stop of one whole operation, made after the lock
  // below is released.
  struct OperationStop final {
    RequestKey key;
    StopOperationTargetDTO target;
    std::string_view reason;
  };
  if (event.type == KernelEventType::kCollisionDetected) {
    std::optional<OperationStop> containment;
    std::optional<StopControlWorkToken> escalation_wakeup;
    {
      std::lock_guard state_lock(state_mutex_);
      auto operation_id = find_event_operation_locked(engine, event.execution_id, subscription_id);
      if (!operation_id.has_value() && event.execution_id != 0U) {
        // OD-175 D4: between a hand-over's "decide" and "apply" steps the
        // engine still names the old motion's execution; a collision report
        // naming it counts for the candidate that carries the mark with that
        // source id (collision reports only; no other event is aliased).
        for (const auto& [id, candidate] : active_operations_) {
          const auto marked = std::find_if(
              candidate->participants.begin(), candidate->participants.end(),
              [&](const auto& row) {
                return row.engine_subscription_id == subscription_id &&
                       row.handover_source_execution_id == event.execution_id;
              });
          if (marked != candidate->participants.end()) {
            operation_id = id;
            break;
          }
        }
      }
      auto* operation =
          operation_id.has_value() ? find_active_operation_locked(*operation_id) : nullptr;
      auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
      if (operation != nullptr && participant != nullptr && !operation->ended()) {
        // The participant's typed monitor/lookahead error (C-4): its reason
        // becomes `runtime_collision_reason` under the containment's reason.
        auto collision_error =
            event.error.value_or(MakeError(ErrorCode::kExecutionAborted));
        // Lost or stale measured robot state, and (OD-217) collision checks
        // that did not run in time, stop motion through the same containment,
        // each under its own typed reason: nothing was found in contact.
        const bool checks_stopped =
            HasReason(collision_error, ErrorReason::runtime_monitor_checks_stopped);
        const bool observation_lost =
            !checks_stopped && runtime_monitor_observation_lost(collision_error);
        const std::string_view stop_reason =
            checks_stopped     ? std::string_view(error_codes::kRuntimeMonitorChecksStopped)
            : observation_lost ? std::string_view(error_codes::kRuntimeMonitorObservationLost)
                               : std::string_view("runtime_collision_fault");
        if (DetailsOf<link::ErrorDetailsExecutionAbortT>(collision_error) == nullptr)
          collision_error.details.Set(link::ErrorDetailsExecutionAbortT{});
        auto* collision_facts = DetailsOf<link::ErrorDetailsExecutionAbortT>(collision_error);
        collision_facts->runtime_collision_reason = collision_error.reason;
        collision_error.code = checks_stopped || observation_lost
                                   ? std::string(stop_reason)
                                   : std::string(to_string(ErrorCode::kExecutionAborted));
        collision_error.reason = checks_stopped     ? ErrorReason::runtime_monitor_checks_stopped
                                 : observation_lost ? ErrorReason::runtime_monitor_observation_lost
                                                    : ErrorReason::runtime_collision_fault;
        // A collision fact during an active Stop is escalation input for that
        // Stop's participant work, never dropped and never a second Stop.
        bool stop_owns_collision = false;
        if (operation->state.stop_event_id.has_value()) {
          if (collision_facts->in_collision.value_or(false)) {
            auto stop_error = std::move(collision_error);
            stop_error.reason = ErrorReason::stop_path_collision;
            DetailsOf<link::ErrorDetailsExecutionAbortT>(stop_error)->stop_event_id =
                operation->state.stop_event_id->value();
            // The participant's own Stop work consumes it as escalation input.
            auto& work = participant->stop_work;
            if (participant->stop.phase == StopPhase::kStopping && !work.terminal) {
              if (!work.collision_escalation_error.has_value())
                work.collision_escalation_error = std::move(stop_error);
              work.collision_escalation_pending = true;
              escalation_wakeup = stopping_participant_token(*participant);
              if (escalation_wakeup.has_value())
                stop_control_executor_->ArmDeadline(*escalation_wakeup, clock_.now());
            }
          } else if ((checks_stopped || observation_lost) &&
                     participant->stop.phase == StopPhase::kStopping &&
                     !participant->stop_work.terminal && !participant->stop_work.monitoring_lost &&
                     (!participant->runtime_collision_error ||
                      participant->runtime_collision_error->reason != collision_error.reason)) {
            // The Stop goes on unchanged; its completed event says that the
            // rest of it ran without the runtime collision checks.
            participant->stop_work.monitoring_lost = std::move(collision_error);
          }
          // During an active Stop a collision fact is escalation input (on
          // contact) or evidence; it never opens a second Stop, and after the
          // participant's containment is proven it cannot reopen it.
          stop_owns_collision = true;
        }
        if (!stop_owns_collision) {
          participant->last_subordinate_error = collision_error;
          participant->runtime_collision_error = collision_error;
          mark_recovery_assessment_locked(*operation);
          containment = OperationStop{
              owned_kernel_request_key(participant->runtime_collision_stop_key,
                                       operation->state.operation_revision),
              StopOperationTargetDTO{operation->state.operation_id,
                                     operation->state.operation_revision},
              stop_reason};
        }
      }
    }
    if (escalation_wakeup.has_value()) {
      stop_control_executor_->Publish(*escalation_wakeup);
    }
    if (containment.has_value()) {
      (void)submit_stop(internal_operation_stop(containment->key, StopKind::kRuntimeCollision,
                                                containment->target, "kernel.runtime_collision",
                                                containment->reason, StopMode::kFault));
    }
    return;
  }
  if (event.type == KernelEventType::kStopRequested) {
    // The participant held its motion at zero speed for the user-set hold
    // timeout. Like an operator Stop, the Kernel ends the operation Stopped
    // (no error) through its own Stop, which issues the lane's hard stop; an
    // operation already owned by a Stop or ended is left alone.
    const auto reason = event.details.find("reason");
    if (reason == event.details.end() || reason->second != kZeroSpeedHoldStopReason) return;
    std::optional<OperationStop> hold_stop;
    {
      std::lock_guard state_lock(state_mutex_);
      const auto operation_id = find_event_operation_locked(engine, event.execution_id, subscription_id);
      auto* operation =
          operation_id.has_value() ? find_active_operation_locked(*operation_id) : nullptr;
      auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
      if (operation != nullptr && participant != nullptr && !operation->ended() &&
          !operation->state.stop_event_id.has_value()) {
        hold_stop = OperationStop{
            owned_kernel_request_key(participant->zero_speed_hold_stop_key,
                                     operation->state.operation_revision),
            StopOperationTargetDTO{operation->state.operation_id,
                                   operation->state.operation_revision},
            kZeroSpeedHoldStopReason};
      }
    }
    if (hold_stop.has_value()) {
      (void)submit_stop(internal_operation_stop(hold_stop->key, StopKind::kHoldTimeout,
                                                hold_stop->target, kZeroSpeedHoldStopSource,
                                                hold_stop->reason, StopMode::kHard));
    }
    return;
  }
  if (event.type == KernelEventType::kParticipantPrepared) {
    std::optional<OperationNumber> operation_id;
    {
      std::lock_guard state_lock(state_mutex_);
      operation_id = find_event_operation_locked(engine, event.execution_id, subscription_id);
    }
    if (operation_id.has_value()) {
      (void)advance_prepared_motion(*operation_id, engine);
    }
    return;
  }
  if (event.type == KernelEventType::kErrorRaised) {
    if (!event.error.has_value()) {
      return;
    }
    std::optional<OperationNumber> operation_id;
    std::optional<OperationStop> containment;
    {
      std::lock_guard state_lock(state_mutex_);
      operation_id = find_event_operation_locked(engine, event.execution_id, subscription_id);
      if (operation_id.has_value()) {
        auto* active_operation = find_active_operation_locked(*operation_id);
        if (active_operation != nullptr) {
          auto* participant = active_operation->participant_for(engine);
          if (participant != nullptr) {
            participant->last_subordinate_error = event.error;
            // The prepared handle's field errors
            // (`prepared_execution_handle_field_error`).
            const bool invalid_prepared_dispatch =
                HasReason(*event.error,
                          ErrorReason::prepared_execution_handle_request_identity_invalid) ||
                HasReason(*event.error, ErrorReason::prepared_execution_handle_observer_missing) ||
                HasReason(*event.error, ErrorReason::prepared_execution_handle_membership_mismatch);
            if (invalid_prepared_dispatch && participant->prepared_dispatch_released &&
                !active_operation->state.stop_event_id.has_value()) {
              containment = OperationStop{
                  owned_kernel_request_key(active_operation->prepared_dispatch_stop_key,
                                           active_operation->state.operation_revision),
                  StopOperationTargetDTO{active_operation->state.operation_id,
                                         active_operation->state.operation_revision},
                  "prepared_dispatch_membership_invalid"};
            }
          }
        }
      }
    }
    if (containment.has_value()) {
      (void)submit_stop(internal_operation_stop(containment->key,
                                                StopKind::kPreparedDispatchInvalid,
                                                containment->target,
                                                "kernel.prepared_dispatch_validation",
                                                containment->reason));
    }
    if (operation_id.has_value()) {
      (void)advance_prepared_motion(*operation_id, engine);
    }
    return;
  }
  if (event.type != KernelEventType::kStateTransition &&
      event.type != KernelEventType::kExecuteStarted &&
      event.type != KernelEventType::kParticipantSettled) {
    return;
  }
  if (event.type == KernelEventType::kParticipantSettled && !event.participant_fact.has_value()) {
    return;
  }
  // Participants report working phases and facts; the outcome of a fact is
  // committed here, never by the participant.
  auto state = event.type == KernelEventType::kExecuteStarted ? OperationStateKind::kExecuting
               : event.type == KernelEventType::kParticipantSettled
                   ? participant_outcome(*event.participant_fact)
                   : operation_state(event.to_state);
  std::optional<OperationNumber> operation_id;
  std::optional<StopControlWorkToken> stop_wakeup;
  bool aggregate_stop_owns_terminal = false;
  {
    std::lock_guard state_lock(state_mutex_);
    operation_id = find_event_operation_locked(engine, event.execution_id, subscription_id);
    auto* operation =
        operation_id.has_value() ? find_active_operation_locked(*operation_id) : nullptr;
    if (auto* participant = operation == nullptr ? nullptr : operation->participant_for(engine);
        participant != nullptr && participant->deferred_cancel_settlement.has_value() &&
        participant->deferred_cancel_settlement->request.execution_id == event.execution_id) {
      // The late cancellation reply of a never-dispatched participant
      // whose Stop already closed. The closed Stop keeps owning this
      // participant's terminal; only its deferred settlement is tidied up, on
      // the Stop lane (never inside the subordinate's callback).
      auto& deferred = *participant->deferred_cancel_settlement;
      if (terminal(state) && !deferred.returned_state.has_value()) {
        deferred.returned_state = state;
        deferred.returned_error = event.error;
        stop_control_executor_->ArmDeadline(deferred.stop_token, clock_.now());
      }
      return;
    }
    const auto* stop_participant =
        operation == nullptr ? nullptr : operation->participant_for(engine);
    if (stop_participant != nullptr && stop_participant->stop_owns_reconciliation() &&
        operation->state.stop_event_id.has_value() && operation->stop_effect_in_flight) {
      // The participant's own Stop attempt owns its terminal; its Stop work
      // observes the prepared cancellation's terminal.
      auto* participant = operation->participant_for(engine);
      stop_wakeup = stopping_participant_token(*participant);
      if (stop_wakeup.has_value()) {
        aggregate_stop_owns_terminal = true;
        observe_prepared_cancellation_terminal(participant->stop_work, event.execution_id, state,
                                               event.error);
        stop_control_executor_->ArmDeadline(*stop_wakeup, clock_.now());
      }
    }
  }
  if (stop_wakeup.has_value()) {
    stop_control_executor_->Publish(*stop_wakeup);
  }
  if (aggregate_stop_owns_terminal) {
    // The participant's Stop attempt is the only public terminal owner while
    // its exact settlement is in flight. Subordinate feedback is a
    // wake-up/evidence fact, not a competing operation transition.
    return;
  }
  if (!operation_id.has_value()) {
    return;
  }
  (void)apply_subordinate_state(*operation_id, engine, event.execution_id, state, 0.0, event.error,
                                true);
}

Result<void> ResourceAddressedExecutionKernel::reconcile_subordinate_state() {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  std::vector<OperationNumber> takeover_owners;
  // OD-149: speed steps the speed-scale thread left pending (busy commit
  // guard) or failures it left to record. Empty: no further work.
  std::vector<OperationNumber> runtime_scale_steps;
  {
    std::lock_guard lock(state_mutex_);
    for (const auto& [id, operation] : active_operations_) {
      if (!operation->pending_motion_takeover.empty())
        takeover_owners.push_back(id);
      if (operation->pending_runtime_scale.has_value()) runtime_scale_steps.push_back(id);
    }
  }
  std::optional<ErrorDTO> takeover_error;
  for (const auto& id : takeover_owners) {
    const auto advanced = advance_motion_takeover(id);
    if (!advanced.ok() && !takeover_error) takeover_error = advanced.error();
  }
  const auto retired_preempted = retire_preempted_motion_operations();
  if (!retired_preempted.ok() && !takeover_error) takeover_error = retired_preempted.error();
  // After the takeovers, before this pass reads the speed status below, so a
  // step run here reads "applied" in this same pass. Never waits for a guard.
  for (const auto& id : runtime_scale_steps) run_runtime_scale_step(id);
  struct ReconcileTarget final {
    OperationNumber operation_id;
    IResolvedParticipantExecutionEngine* engine{};
    IResolvedPreparedParticipantExecutionEngine* prepared_motion_engine{};
    OperationParticipantPayloadKind payload_kind{OperationParticipantPayloadKind::kMotion};
    std::uint64_t subordinate_id{};
    std::uint64_t subordinate_generation{};
    std::string command_target;
    OperationStateKind public_state{OperationStateKind::kPrepared};
    bool prepared_dispatch_released{};
    bool cancelled_preparation_pending{};
    std::optional<ControlBindingId> runtime_scale_control_binding_id;
  };
  std::vector<ReconcileTarget> targets;
  {
    std::lock_guard state_lock(state_mutex_);
    targets.reserve(active_operations_.size() * 2U);
    for (const auto& [operation_id, operation] : active_operations_) {
      // Operation controls own their subordinate transition until their
      // accepted effect returns. A scheduler pass skips, rather than waits on,
      // that exact operation; disjoint operations still reconcile. The claim
      // also coalesces concurrent scheduler calls without holding a lock over
      // subordinate I/O.
      if (operation->pending_control.has_value() ||
          operation->recovery_effect_in_flight ||
          operation->pre_dispatch_cancellation_in_flight) {
        continue;
      }
      for (auto& participant : operation->participants) {
        // A candidate between its hand-over's "decide" and "close" steps
        // (OD-175 D3, gate 1): its engine is not adopted yet; the next pass
        // reads it.
        if (participant.stop_owns_reconciliation() || participant.reconciliation_in_flight || participant.prepare_in_flight ||
            participant.dispatch_effect_in_flight || participant.subordinate_id == 0U ||
            participant.handover_source_execution_id != 0U) {
          // OD-499 (57) F11: a concurrent pass's claim owes the next pass.
          // The other causes raise the signal at their own clears.
          if (participant.reconciliation_in_flight) participant.reconcile_owed = true;
          continue;
        }
        const auto public_participant =
            std::find_if(operation->state.participants.begin(), operation->state.participants.end(),
                         [&](const auto& candidate) {
                           return candidate.participant_id == participant.slot_owner.participant_id;
                         });
        if (public_participant == operation->state.participants.end()) {
          continue;
        }
        // StopControl and terminal settlement own these states and the pass
        // changes nothing in them (below), so it takes no claim on them: a
        // claim would hold their close and recovery assessment at every pass.
        // What its clear did for them is done here: OD-450 (a), the mark that
        // retries a refused retirement of a completion.
        if (public_participant->state == OperationStateKind::kStopping ||
            terminal(public_participant->state)) {
          note_completed_retirement_locked(*operation);
          continue;
        }
        participant.reconciliation_in_flight = true;
        std::optional<ControlBindingId> runtime_scale_control_binding_id;
        if (operation->runtime_scale_status.has_value()) {
          runtime_scale_control_binding_id =
              participant.binding.value().control_path->control_binding_id;
        }
        targets.push_back(ReconcileTarget{
            operation_id, participant.engine, participant.prepared_motion_engine,
            participant.payload_kind, participant.subordinate_id,
            participant.subordinate_generation,
            participant.binding.value().command_target_id.value(), public_participant->state,
            participant.prepared_dispatch_released,
            participant.non_motion_transaction() && participant.stop_cancelled_pre_dispatch,
            std::move(runtime_scale_control_binding_id)});
      }
    }
  }

  std::optional<ErrorDTO> first_error = std::move(takeover_error);
  for (const auto& target : targets) {
    Result<void> applied = Result<void>::Ok();
    if (target.public_state == OperationStateKind::kStopping || terminal(target.public_state)) {
      // StopControl and terminal settlement own these states. Nominal
      // subordinate polling must not reinterpret the backend's deliberate
      // cancellation/idle transition before the participant's Stop ends.
    } else if (target.payload_kind == OperationParticipantPayloadKind::kMotion) {
      bool dispatch_released = target.prepared_dispatch_released;
      if (target.prepared_motion_engine != nullptr && !dispatch_released) {
        applied = advance_prepared_motion(target.operation_id, target.engine);
        std::lock_guard state_lock(state_mutex_);
        const auto* operation = find_active_operation_locked(target.operation_id);
        const auto* participant =
            operation == nullptr ? nullptr : operation->participant_for(target.engine);
        dispatch_released = participant != nullptr && participant->prepared_dispatch_released;
      }
      if (!applied.ok() || !dispatch_released) {
        // Preparation is effect-free. Do not reinterpret the subordinate's
        // private Planning/Validating state as public execution progress while
        // the owner still holds the dispatch barrier.
      } else {
        applied = apply_subordinate_state(target.operation_id, target.engine, target.subordinate_id,
                                          target.public_state, 0.0, std::nullopt, true);
        if (applied.ok() && target.runtime_scale_control_binding_id.has_value()) {
          const auto scale_status = target.engine->runtime_scale_status(
              target.operation_id, *target.runtime_scale_control_binding_id);
          if (scale_status.ok()) {
            applied = apply_runtime_scale_status(target.engine, scale_status.value());
          } else {
            OperationCommitGuard commit(*this, target.operation_id);
            std::unique_lock state_lock(state_mutex_);
            auto* active_operation = find_active_operation_locked(target.operation_id);
            if (active_operation != nullptr && active_operation->runtime_scale_status.has_value()) {
              auto public_status = *active_operation->runtime_scale_status;
              public_status.state = RuntimeScaleApplicationState::kFailed;
              public_status.updated_at_ns = clock_.now();
              const auto* participant = active_operation->participant_for(target.engine);
              const auto row =
                  std::find_if(public_status.participants.begin(), public_status.participants.end(),
                               [&](const auto& item) {
                                 return participant && item.participant_id ==
                                                           participant->slot_owner.participant_id;
                               });
              if (row != public_status.participants.end()) {
                row->state = RuntimeScaleApplicationState::kFailed;
                row->error = scale_status.error();
              }
              applied = retain_runtime_scale_observation_locked(*active_operation, std::move(public_status),
                  "runtime_scale_reconcile_unavailable");
            }
          }
        }
      }
    } else if (!target.prepared_dispatch_released || target.cancelled_preparation_pending) {
      // Drop only this polling claim while the same prepared-owner observer
      // obtains its per-operation writer gate. No provider effect is active.
      if (target.cancelled_preparation_pending) {
        std::lock_guard lock(state_mutex_);
        auto* operation = find_active_operation_locked(target.operation_id);
        if (auto* participant = operation ? operation->participant_for(target.engine) : nullptr) {
          participant->reconciliation_in_flight = false;
          participant->settle_reconcile_owed();
        }
      }
      applied = advance_prepared_capability_command(target.operation_id, target.engine);
    } else {
      applied = apply_subordinate_state(target.operation_id, target.engine,
          target.subordinate_id, target.public_state, 0.0, std::nullopt, true);
    }
    if (!applied.ok() && !first_error.has_value()) {
      first_error = applied.error();
    }
    {
      std::lock_guard state_lock(state_mutex_);
      auto* active_operation = find_active_operation_locked(target.operation_id);
      if (active_operation != nullptr) {
        auto* participant = active_operation->participant_for(target.engine);
        if (participant != nullptr) {
          participant->reconciliation_in_flight = false;
          participant->settle_reconcile_owed();
          settle_completed_control_locked(target.operation_id);
        }
      }
    }
  }
  return first_error.has_value() ? Result<void>::Err(*first_error) : Result<void>::Ok();
}

std::vector<ResourceSlotSnapshotDTO> ResourceAddressedExecutionKernel::resource_snapshot() const {
  return resource_slots_->snapshot();
}

ResourceSlotTableSnapshotDTO ResourceAddressedExecutionKernel::resource_table_snapshot() const {
  return resource_slots_->coherent_snapshot();
}

}  // namespace manyforge::core
