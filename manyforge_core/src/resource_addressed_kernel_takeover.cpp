#include "resource_addressed_execution_kernel_internal.hpp"
#include <manyforge_core/execution_recovery_support.hpp>

#include <cstdio>

namespace manyforge::core {
namespace {
// Unpublished capture storage. Required strong identities are filled from the
// current operation before this value can be recorded or published.
[[nodiscard]] OperationStateDTO empty_takeover_capture_storage() {
  return {OperationNumber(0U),
          OperationRevision(0U),
          ProgramBindingId(std::string{}),
          std::nullopt,
          OperationStateKind::kResolving,
          {},
          0,
          std::nullopt,
          std::nullopt};
}
}  // namespace

Result<std::optional<OperationAcceptedDTO>>
ResourceAddressedExecutionKernel::try_accept_motion_takeover(
    ActiveOperationNode& prepared_operation, ReplayEntry& prepared_replay,
    const RuntimeParticipantExecutionRegistration& registration,
    const std::function<void()>& end_admission) {
  using Outcome = Result<std::optional<OperationAcceptedDTO>>;
  if (prepared_operation.empty())
    return reject<std::optional<OperationAcceptedDTO>>(
        "takeover admission lost its prepared operation", "active_operation_lost",
        ErrorCode::kInvariantViolation);
  auto& candidate = *prepared_operation.mapped();
  if (candidate.participants.size() != 1U ||
      candidate.participants.front().payload_kind != OperationParticipantPayloadKind::kMotion)
    return Outcome::Ok(std::nullopt);
  auto* engine = candidate.participants.front().engine;
  OperationNumber incumbent_id{0U};
  {
    std::lock_guard lock(state_mutex_);
    for (const auto& [id, operation] : active_operations_)
      if (operation->participant_for(engine)) {
        incumbent_id = id;
        break;
      }
  }
  if (!incumbent_id.nonzero()) return Outcome::Ok(std::nullopt);

  // Ordinary operation writers serialize only capture/publication. Stop
  // bypasses this guard.
  OperationCommitGuard incumbent_commit(*this, incumbent_id);
  OperationStateDTO acceptance_state = empty_takeover_capture_storage();
  OperationStateDTO logical_state = empty_takeover_capture_storage();
  std::optional<std::uint64_t> cancel_unsent;
  IResolvedPreparedParticipantExecutionEngine* cancel_engine{};
  OperationAcceptedDTO accepted{RequestKey{},
                                RequestReplayStatusDTO::kAcceptedNew,
                                OperationNumber(0U),
                                OperationRevision(0U),
                                {},
                                0};
  OperationNumber candidate_id{0U};
  {
    std::lock_guard admission_lock(admission_lock_);
    std::lock_guard lock(state_mutex_);
    auto* incumbent = find_active_operation_locked(incumbent_id);
    auto* physical = incumbent ? incumbent->participant_for(engine) : nullptr;
    const auto busy = [&]() {
      return reject<std::optional<OperationAcceptedDTO>>(
          "the resolved participant engine owns an unsettled operation", "participant_engine_busy");
    };
    if (!physical) return Outcome::Ok(std::nullopt);
    if (candidate.manual || incumbent->manual || incumbent->participants.size() != 1U ||
        candidate.intent.program_run_id != incumbent->intent.program_run_id ||
        !program_cycle_claim_run_ || !program_cycle_claim_run_->capture ||
        program_cycle_claim_run_->program_run_id != candidate.intent.program_run_id ||
        !candidate.intent.participants.front().execution_scope || !physical->motion_request ||
        !physical->prepared_motion_engine || !candidate.participants.front().takeover_preparation ||
        physical->resources != candidate.participants.front().resources ||
        incumbent->state.stop_event_id || incumbent->pending_control ||
        incumbent->stop_effect_in_flight || incumbent->recovery_effect_in_flight ||
        incumbent->pre_dispatch_cancellation_in_flight || physical->stop_owns_reconciliation() ||
        terminal(incumbent->state.state))
      return busy();
    auto target_physical = candidate.participants.front().slot_owner;
    target_physical.operation_id = physical->slot_owner.operation_id;
    target_physical.operation_revision = physical->slot_owner.operation_revision;
    target_physical.participant_id = physical->slot_owner.participant_id;
    if (target_physical != physical->slot_owner) return busy();
    if (auto refusal = component_command_refusal_locked(registration))
      return Outcome::Err(std::move(*refusal));
    if (motion_admission_closed_locked())
      return reject<std::optional<OperationAcceptedDTO>>("new motion admission is closed",
                                                         "motion_admission_closed",
                                                         ErrorCode::kInvalidStateTransition);
    const auto scope = validate_program_execution_scope_locked(candidate.intent, false, false);
    if (!scope.ok()) return Outcome::Err(scope.error());
    if (auto refusal = operator_alarm_attention_refusal_locked(physical->resources))
      return Outcome::Err(std::move(*refusal));

    auto* winner = !incumbent->next_motion_takeover.empty()
                       ? incumbent->next_motion_takeover.mapped().get()
                   : !incumbent->pending_motion_takeover.empty()
                       ? incumbent->pending_motion_takeover.mapped().get()
                       : incumbent;
    const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
    const auto node_for = [&](const ActiveOperation& operation) -> const ProgramExecutionNodeDTO* {
      const auto row = std::find_if(
          operation.state.participants.begin(), operation.state.participants.end(),
          [](const auto& participant) {
            return participant.payload_kind == OperationParticipantPayloadKind::kMotion;
          });
      if (row == operation.state.participants.end() || !row->execution_scope) return nullptr;
      const auto node = std::lower_bound(
          nodes.begin(), nodes.end(), row->execution_scope->node_instance_id,
          [](const auto& value, const auto& id) { return value.instance_id < id; });
      return node != nodes.end() && node->instance_id == row->execution_scope->node_instance_id &&
                     node->owner_api == "kernel.operation"
                 ? &*node
                 : nullptr;
    };
    const auto* candidate_node = node_for(candidate);
    const auto* winner_node = node_for(*winner);
    if (!candidate_node || !winner_node) return busy();
    if (candidate_node->preemption_priority < winner_node->preemption_priority) {
      const auto& origin = *winner->state.participants.front().execution_scope;
      return Outcome::Err(ErrorDTO{"refused_by_priority",
                                   "a higher-priority Program motion owns this robot",
                                   {{"winner_operation_id", std::to_string(winner->state.operation_id.value())},
                                    {"winner_node_instance_id", origin.node_instance_id.value()},
                                    {"winner_node_attempt_id",
                                     std::to_string(origin.node_attempt_id.value())}}});
    }
    // OD-347: a Cartesian path never takes over a robot that is still moving;
    // its waypoint 0 is the start pose, which a moving robot is not at. It is
    // refused here, before anything is prepared, stopped or sent, and the
    // running motion continues. A not-yet-sent incumbent is superseded as for
    // every move (the robot is at rest).
    const auto* incumbent_fact =
        selected_cause_terminal_fact(incumbent->state.participants.front());
    const bool robot_moving =
        physical->prepared_dispatch_released && !physical->prepared_engine_no_effect_confirmed &&
        !(incumbent_fact && incumbent_fact->effect == ParticipantEffectKnowledge::kNoEffect);
    if (robot_moving && std::holds_alternative<CartesianPathDTO>(
                            candidate.participants.front().motion_request->motion)) {
      ErrorDTO refusal{"cartesian_path_moving_takeover_refused",
                       "a Cartesian path cannot take over a robot that is still moving",
                       {{"running_operation_id",
                         std::to_string(incumbent->state.operation_id.value())}}};
      if (const auto& running = incumbent->state.participants.front().execution_scope)
        refusal.details.emplace("running_node_instance_id", running->node_instance_id.value());
      return Outcome::Err(std::move(refusal));
    }
    // Active TCP: a preempt keeps the running move's TCP
    // and never changes the Active TCP; one resolving to another TCP is
    // refused on every lane, before anything is prepared or sent.
    // The requests' TCP frames carry their owners, so equal frames are
    // equal TCP entries.
    if (candidate.participants.front().motion_request->binding.tcp_frame !=
        winner->participants.front().motion_request->binding.tcp_frame) {
      return Outcome::Err(ErrorDTO{std::string(to_string(ErrorCode::kExecutionRejected)),
                                   "a preempt cannot change the robot's TCP during motion",
                                   {{"reason", "tool_context_change_during_motion"},
                                    {"cause", "tcp_differs"}}});
    }
    // The Deployment policy is not defaulted here. Final absence handling is
    // selected with the measured default before this feature is qualified.
    if (!candidate.participants.front().takeover_preparation_budget_ns) return busy();
    const auto& origin = *candidate.intent.participants.front().execution_scope;
    const auto node_index = static_cast<std::size_t>(candidate_node - nodes.data());
    if (node_index < program_cycle_claim_run_->motion_continuations.size()) {
      const auto& continuation = program_cycle_claim_run_->motion_continuations[node_index];
      // A sent take-over newcomer whose rest could not be captured (OD-269).
      if (continuation && continuation->resume_refusal)
        return Outcome::Err(*continuation->resume_refusal);
      if (continuation) {
        auto& row = candidate.participants.front();
        const auto& request = row.takeover_preparation->execution_request;
        if (continuation->origin.node_attempt_id == origin.node_attempt_id ||
            continuation->binding.value() != row.binding.value() ||
            continuation->base_frame != request.binding.base_frame ||
            continuation->tcp_frame != request.binding.tcp_frame ||
            continuation->planner_capability != request.binding.planner_capability_binding ||
            continuation->authored_motion_kind != request.motion.index())
          return reject<std::optional<OperationAcceptedDTO>>(
              "new attempt differs from its retained continuation",
              "program_motion_continuation_mismatch", ErrorCode::kInvalidRequest);
        row.continuation = continuation->intent;
        row.continuation_node_index = node_index;
        row.takeover_preparation->continuation = continuation->intent;
      }
    }

    // All variable-size state is built before publishing either identity.
    const bool unsent = winner != incumbent
                            ? !winner->participants.front().prepared_dispatch_released
                            : !physical->prepared_dispatch_released;
    logical_state = winner->state;
    logical_state.preemption = OperationPreemptionDTO{
        unsent ? OperationPreemptionKind::kSupersededUnsent : OperationPreemptionKind::kPreempted,
        {candidate.state.operation_id, origin.node_instance_id, origin.node_attempt_id}};
    logical_state.updated_at_ns = clock_.now();
    stamp_operation_capture_locked(*winner, logical_state);
    acceptance_state = candidate.state;
    accepted = candidate.accepted;
    candidate_id = candidate.state.operation_id;
    const bool replaces_next = !incumbent->next_motion_takeover.empty();
    if (replaces_next) {
      // A next-slot candidate has never borrowed an engine or crossed a gate.
      logical_state.state = OperationStateKind::kStopped;
      for (auto& row : logical_state.participants) {
        row.state = OperationStateKind::kStopped;
        row.terminal_fact =
            ParticipantExecutionFact{ParticipantExecutionFactKind::kCancelledBeforeDispatch,
                                     ParticipantEffectKnowledge::kNoEffect, std::nullopt};
      }
    }
    post_journal_record_locked(JournalRecord{
        JournalOperationAccepted{prepared_replay.intent, accepted, acceptance_state},
        "motion_preemption", accepted.request_key});
    post_operation_state_locked(
        *winner, JournalOperationState{logical_state, std::nullopt, "motion_preempted", {}},
        "motion_preemption", accepted.request_key);
    replay_ledger_.push_back(std::move(prepared_replay));
    if (replaces_next) {
      retain_historical_operation_locked(logical_state);
      incumbent->next_motion_takeover = std::move(prepared_operation);
    } else if (!incumbent->pending_motion_takeover.empty()) {
      winner->state = logical_state;
      incumbent->next_motion_takeover = std::move(prepared_operation);
      if (unsent && winner->participants.front().subordinate_id) {
        cancel_unsent = winner->participants.front().subordinate_id;
        cancel_engine = winner->participants.front().prepared_motion_engine;
      }
    } else {
      winner->state = logical_state;
      incumbent->pending_motion_takeover = std::move(prepared_operation);
    }
  }
  incumbent_commit.release();
  const auto contain_accepted_failure = [&](const ErrorDTO& failure) -> Result<void> {
    OperationNumber current_owner{0U};
    OperationNumber first_pending{0U};
    {
      std::lock_guard lock(state_mutex_);
      for (const auto& [id, operation] : active_operations_) {
        if ((!operation->pending_motion_takeover.empty() &&
             operation->pending_motion_takeover.key() == candidate_id) ||
            (!operation->next_motion_takeover.empty() &&
             operation->next_motion_takeover.key() == candidate_id)) {
          if (operation->state.stop_event_id) return Result<void>::Ok();
          current_owner = id;
          first_pending = operation->pending_motion_takeover.key();
          break;
        }
      }
    }
    if (!current_owner.nonzero()) return Result<void>::Ok();
    return begin_motion_takeover_fallback(current_owner, first_pending, failure);
  };
  // Published and resident (the incumbent keeps it as its pending
  // takeover): end submission ordering before the cancel and the advance,
  // which prepares the successor (point 5).
  end_admission();
  if (cancel_engine && cancel_unsent) {
    const auto cancelled = cancel_engine->CancelPreparedMotion(*cancel_unsent);
    if (!cancelled.ok()) {
      const auto contained = contain_accepted_failure(cancelled.error());
      if (!contained.ok()) return Outcome::Err(contained.error());
    }
  }
  const auto advanced = advance_motion_takeover(incumbent_id);
  if (!advanced.ok()) return Outcome::Err(advanced.error());
  return Outcome::Ok(accepted);
}

Result<void> ResourceAddressedExecutionKernel::reserve_cold_motion_takeover_goal_locked(
    ActiveOperation& candidate) {
  if (candidate.participants.size() != 1U || candidate.state.participants.size() != 1U ||
      !candidate.participants.front().takeover_preparation)
    return reject<void>("Cold takeover lost its exact future authority",
                        "motion_takeover_authority_missing", ErrorCode::kInvariantViolation);
  auto& row = candidate.participants.front();
  if (!row.prepared_dispatch_released) return Result<void>::Ok();
  const auto& current = candidate.state.participants.front();
  auto& future = row.takeover_preparation->execution_request.binding;
  if (future.operation_id != candidate.state.operation_id ||
      future.participant_id != current.participant_id ||
      future.controller_goal_id.participant() != current.command_id.participant())
    return reject<void>("Cold takeover changed its physical goal family",
                        "motion_takeover_goal_identity_mismatch", ErrorCode::kInvariantViolation);
  if (current.command_id.generation == std::numeric_limits<std::uint32_t>::max())
    return reject<void>("Controller goal generation space is exhausted",
                        "controller_goal_generation_exhausted", ErrorCode::kInternalError);
  const std::uint32_t next = current.command_id.generation + 1U;
  if (future.controller_goal_id.generation != next &&
      future.controller_goal_id.generation != current.command_id.generation)
    return reject<void>("Cold takeover future goal generation is stale",
                        "motion_takeover_goal_identity_mismatch", ErrorCode::kInvariantViolation);
  // Only private, not-yet-computed authority changes here. The sent goal and
  // public operation retain their exact goal until the settled owner transfer.
  future.controller_goal_id.generation = next;
  // The initial scale command is addressed to this same reserved future goal,
  // including when a repeated reservation already observes the next goal.
  if (auto& scale = row.takeover_preparation->execution_request.initial_runtime_scale; scale)
    scale->controller_goal_id.generation = next;
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::commit_motion_takeover_owner_locked(
    ActiveOperation& incumbent, ActiveOperation& candidate,
    const ResourceSlotOwnerTransferMode mode,
    std::pair<OperationStateDTO, OperationStateDTO>& captures) {
  auto* old_row = incumbent.participants.empty() ? nullptr : &incumbent.participants.front();
  auto* next_row = candidate.participants.empty() ? nullptr : &candidate.participants.front();
  if (!old_row || !next_row || incumbent.pending_motion_takeover.empty() ||
      incumbent.pending_motion_takeover.mapped().get() != &candidate ||
      active_operations_.contains(candidate.state.operation_id) || incumbent.pending_control ||
      incumbent.recovery_effect_in_flight || incumbent.stop_effect_in_flight ||
      old_row->dispatch_effect_in_flight || next_row->prepare_in_flight ||
      (mode == ResourceSlotOwnerTransferMode::kMoving && !next_row->prepared_participant) ||
      motion_admission_closed_locked() || cell_latched_locked())
    return reject<void>("takeover ownership is no longer current", "motion_takeover_owner_stale");
  const auto scope = validate_program_execution_scope_locked(candidate.intent, false, false);
  if (!scope.ok()) return scope;
  if (auto attention = operator_alarm_attention_refusal_locked(next_row->resources))
    return Result<void>::Err(std::move(*attention));
  if (mode == ResourceSlotOwnerTransferMode::kMoving &&
      (incumbent.state.stop_event_id || old_row->stop_owns_reconciliation() ||
       old_row->slot_state != ResourceSlotState::kDispatched || !incumbent.state.preemption ||
       incumbent.state.preemption->kind != OperationPreemptionKind::kPreempted))
    return reject<void>("moving takeover source is fenced", "motion_takeover_source_stale");
  const auto& old_public = incumbent.state.participants.front();
  const auto* old_fact = selected_cause_terminal_fact(old_public);
  // A Stop on the incumbent settles it only when every participant was
  // contained at its intended stage (K11: kStopped, not escalated).
  const bool cold_settled =
      incumbent.state.stop_event_id
          ? incumbent.terminal_stop_result().has_value() &&
                std::all_of(incumbent.participants.begin(), incumbent.participants.end(),
                            [](const auto& row) {
                              return row.stop.phase == StopPhase::kStopped && !row.stop.escalated;
                            })
          : old_fact && old_fact->effect == ParticipantEffectKnowledge::kNoEffect;
  if (mode == ResourceSlotOwnerTransferMode::kSettled &&
      (old_row->slot_state != ResourceSlotState::kTerminal || !cold_settled ||
       !terminal(old_public.state)))
    return reject<void>("cold takeover source is not settled",
                        "motion_takeover_source_not_settled");

  auto old_state = incumbent.state;
  if (mode == ResourceSlotOwnerTransferMode::kMoving) {
    auto& public_row = old_state.participants.front();
    public_row.state = OperationStateKind::kStopped;
    public_row.terminal_error.reset();
    public_row.terminal_fact =
        ParticipantExecutionFact{ParticipantExecutionFactKind::kPreemptedByReplacement,
                                 ParticipantEffectKnowledge::kEffectSettled, std::nullopt};
    old_state.state = OperationStateKind::kStopped;
    old_state.updated_at_ns = clock_.now();
  }
  // Settled handoffs also emit a new journal record, even though the source
  // state is already terminal. Its new record contents need their own capture.
  stamp_operation_capture_locked(incumbent, old_state);
  auto next_state = candidate.state;
  auto& next_public = next_state.participants.front();
  if (mode == ResourceSlotOwnerTransferMode::kSettled &&
      candidate.motion_takeover_spring_fallback) {
    if (!next_row->takeover_preparation || !next_row->motion_request)
      return reject<void>("Cold takeover lost its physical goal authority",
                          "motion_takeover_authority_missing", ErrorCode::kInvariantViolation);
    const auto& future = next_row->takeover_preparation->execution_request.binding;
    const auto& current_request = next_row->motion_request->binding;
    const auto current_generation = next_public.command_id.generation;
    const auto future_generation = future.controller_goal_id.generation;
    if (future.operation_id != candidate.state.operation_id ||
        future.participant_id != next_public.participant_id ||
        future.controller_goal_id.participant() != next_public.command_id.participant() ||
        future_generation == 0U ||
        (future_generation != current_generation &&
         (current_generation == std::numeric_limits<std::uint32_t>::max() ||
          future_generation != current_generation + 1U)) ||
        current_request.operation_id != candidate.state.operation_id ||
        current_request.participant_id != next_public.participant_id ||
        current_request.controller_goal_id != next_public.command_id)
      return reject<void>("Cold takeover physical goal authority changed",
                          "motion_takeover_goal_identity_mismatch", ErrorCode::kInvariantViolation);
    next_public.command_id.generation = future_generation;
  }
  next_public.state = mode == ResourceSlotOwnerTransferMode::kMoving
                          ? OperationStateKind::kExecuting
                      : next_row->prepared_participant ? OperationStateKind::kPrepared
                                                       : OperationStateKind::kPlanning;
  next_public.terminal_error.reset();
  next_public.terminal_fact.reset();
  next_state.state = next_public.state;
  next_state.updated_at_ns = clock_.now();
  if (mode == ResourceSlotOwnerTransferMode::kMoving) {
    next_state.motion_takeover = MotionTakeoverDecisionDTO{
        incumbent.state.operation_id, MotionTakeoverPathDTO::kMovingReplacement, std::nullopt,
        next_state.updated_at_ns,
        std::max<std::int64_t>(0, next_state.updated_at_ns - candidate.accepted.accepted_at_ns),
        next_row->takeover_preparation_budget_ns.value_or(0), std::nullopt,
        next_row->takeover_planning_budget_ns.value_or(0)};
  }
  stamp_operation_capture_locked(candidate, next_state);
  captures = {old_state, next_state};
  // The "decide" step's last check before the transfer (OD-175 D2): close
  // the source generation's collision-claim window, one compare-and-swap and
  // no lock. A claim that won first refuses with the reason the engine's
  // adoption proof gave for it; nothing is posted yet, so nothing is undone.
  if (mode == ResourceSlotOwnerTransferMode::kMoving &&
      (!candidate.takeover_source || !next_row->prepared_motion_engine ||
       !next_row->prepared_motion_engine->CloseMotionReplacementHazard(*candidate.takeover_source)))
    return reject<void>("Replacement adoption was refused",
                        "motion_replacement_source_hazard_authority");
  const auto snapshot = resource_slots_->coherent_snapshot();
  const std::vector<ResourceSlotOwnerTransferDTO> rows{
      {old_row->slot_owner, next_row->slot_owner, old_row->resources}};
  // This is the final fallible action. In moving mode the engine's "prove"
  // step has already checked its exact source before this "decide" step.
  auto transferred = resource_slots_->transfer_owners(snapshot, rows, mode);
  if (!transferred.ok()) return Result<void>::Err(std::move(transferred.error()));

  static_assert(std::is_nothrow_move_assignable_v<OperationStateDTO>);
  incumbent.state = std::move(old_state);
  if (mode == ResourceSlotOwnerTransferMode::kSettled &&
      candidate.motion_takeover_spring_fallback) {
    // The goal family was checked before CAS; publish only its generation
    // alongside the already-built current operation capture.
    next_row->motion_request->binding.controller_goal_id.generation =
        next_state.participants.front().command_id.generation;
  }
  old_row->ownership_transferred = true;
  // Move the now-consumed preparation authority to the retiring source. Its
  // ordinary closure reclaims it, outside this handover's critical section.
  static_assert(
      std::is_nothrow_move_assignable_v<std::optional<ResolvedPreparedMotionExecutionRequestDTO>>);
  old_row->takeover_preparation = std::move(next_row->takeover_preparation);
  next_row->takeover_preparation.reset();
  old_row->resources.clear();
  old_row->engine = nullptr;
  old_row->prepared_motion_engine = nullptr;
  old_row->stop_execution_port = nullptr;
  old_row->subordinate_id = 0U;
  old_row->subordinate_generation = 0U;
  old_row->preparation_id = 0U;
  old_row->reconciliation_in_flight = false;
  old_row->prepared_advance_in_flight = false;
  old_row->settle_reconcile_owed();
  old_row->slot_state = ResourceSlotState::kTerminal;
  candidate.state = std::move(next_state);
  next_row->slot_state = mode == ResourceSlotOwnerTransferMode::kMoving
                             ? ResourceSlotState::kDispatched
                             : ResourceSlotState::kReserved;
  next_row->prepared_dispatch_released = mode == ResourceSlotOwnerTransferMode::kMoving;
  candidate.dispatch_barrier_released = next_row->prepared_dispatch_released;
  candidate.takeover_source.reset();
  candidate.motion_takeover_spring_fallback.reset();
  candidate.pending_motion_takeover = std::move(incumbent.next_motion_takeover);
  // Insertion of this preallocated node cannot allocate. OperationNumber's
  // comparison is nonthrowing; uniqueness was checked before the table CAS.
  active_operations_.insert(std::move(incumbent.pending_motion_takeover));
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::advance_motion_takeover_impl(
    const OperationNumber& incumbent_id) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  OperationNumber candidate_id{0U};
  IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
  std::uint64_t source_id{};
  std::uint64_t candidate_execution_id{};
  bool original_unsent{};
  bool cancelled_by_stop{};
  bool superseded_unsent{};
  bool spring_fallback{};
  // A hand-over where either motion watches a signal (OD-223). A released
  // incumbent registers no further rule and the candidate registers at its
  // send, so a hand-over read here without rules stays without them.
  bool rule_bearing{};
  std::optional<ResolvedPreparedMotionExecutionRequestDTO> request;
  std::optional<PreparedMotionReplacementSourceDTO> source;
  std::shared_ptr<std::mutex> identity;
  {
    std::lock_guard lock(state_mutex_);
    auto* incumbent = find_active_operation_locked(incumbent_id);
    // A candidate of an earlier hand-over between its "decide" and "close"
    // steps (OD-175 D3, gate 5): its own take-over waits for the close.
    if (!incumbent || incumbent->pending_motion_takeover.empty() ||
        incumbent->takeover_advance_in_flight ||
        (!incumbent->participants.empty() &&
         incumbent->participants.front().handover_source_execution_id != 0U)) {
      // OD-499 (57) F11: another advance's claim owes the next reconcile
      // pass at its clear (the hand-over close raises its own).
      if (incumbent && !incumbent->pending_motion_takeover.empty() &&
          incumbent->takeover_advance_in_flight)
        incumbent->reconcile_owed_at_takeover_advance = true;
      return Result<void>::Ok();
    }
    auto& candidate = *incumbent->pending_motion_takeover.mapped();
    if (candidate.participants.empty() || incumbent->participants.empty())
      return Result<void>::Ok();
    auto& next = candidate.participants.front();
    const auto& old = incumbent->participants.front();
    const bool reset = incumbent->pending_control &&
                       incumbent->pending_control->accepted.control == OperationControlKind::kReset;
    if (reset &&
        (!incumbent->pending_control->effects_dispatched ||
         incumbent->pending_control->first_failure ||
         incumbent->pending_control->completed_effects !=
             incumbent->pending_control->expected_effects))
      return Result<void>::Ok();
    incumbent->takeover_advance_in_flight = true;
    identity = incumbent->commit_mutex;
    candidate_id = candidate.state.operation_id;
    prepared_engine = next.prepared_motion_engine;
    source_id = old.subordinate_id;
    candidate_execution_id = next.subordinate_id;
    const auto* old_fact = selected_cause_terminal_fact(incumbent->state.participants.front());
    original_unsent = !old.prepared_dispatch_released || old.prepared_engine_no_effect_confirmed ||
                      (old_fact && old_fact->effect == ParticipantEffectKnowledge::kNoEffect);
    superseded_unsent =
        candidate.state.preemption &&
        candidate.state.preemption->kind == OperationPreemptionKind::kSupersededUnsent;
    spring_fallback = candidate.motion_takeover_spring_fallback.has_value();
    rule_bearing = !old.io_rule_registrations.empty() || !next.io_rule_registrations.empty();
    cancelled_by_stop =
        reset ||
        (incumbent->state.stop_event_id &&
         (!spring_fallback || incumbent->takeover_cancelled));
    source = candidate.takeover_source;
    if (!spring_fallback && candidate_execution_id == 0U && next.takeover_preparation) {
      request = *next.takeover_preparation;
      next.prepare_in_flight = !cancelled_by_stop && !superseded_unsent && !original_unsent;
    }
  }
  // The hand-over's "close" step (OD-175 D3, K): today's release section,
  // plus, keyed on the candidate and the mark's value (not on the
  // incumbent's identity), the mark's clear and the wake of a Stop that
  // found it. One `state_mutex_` hold; the rule hand-off (OD-223) is
  // completed after the unlock. Runs once: explicitly after "apply", or from
  // `release` on every other exit, including unwinding.
  std::uint64_t handover_source{};
  StopHandoff* rule_handoff{};
  bool closed{};
  const auto close = [&](Result<void> rules, const bool check_new_rule) -> Result<void> {
    closed = true;
    {
      std::lock_guard lock(state_mutex_);
      auto* incumbent = find_active_operation_locked(incumbent_id);
      if (incumbent && incumbent->commit_mutex == identity) {
        incumbent->takeover_advance_in_flight = false;
        incumbent->settle_takeover_advance_owed();
        if (auto* pending = find_pending_motion_operation_locked(candidate_id)) {
          pending->participants.front().prepare_in_flight = false;
          NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        }
        settle_completed_control_locked(incumbent_id);
      }
      if (handover_source != 0U) {
        auto* candidate = find_active_operation_locked(candidate_id);
        if (candidate && !candidate->participants.empty() &&
            candidate->participants.front().handover_source_execution_id == handover_source) {
          candidate->participants.front().handover_source_execution_id = 0U;
          NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
          wake_stop_after_preparation_borrow_locked(candidate_id);
          // Handed over (OD-223): the new motion's rule, registered since its
          // send, is acted on at once, with no engine or participant lock.
          if (check_new_rule && rule_handoff && rules.ok() &&
              !candidate->participants.front().io_rule_registrations.empty())
            rules = process_io_rule_evidence_locked(*rule_handoff, &candidate_id);
        }
      }
    }
    if (rule_handoff) complete_stop_handoff(*rule_handoff);
    return rules;
  };
  const ScopeExit release([&] {
    if (!closed) (void)close(Result<void>::Ok(), false);
  });
  if (cancelled_by_stop || superseded_unsent) {
    const auto ended = end_pending_motion_takeover(incumbent_id, candidate_id, std::nullopt);
    return ended.ok() ? Result<void>::Ok() : Result<void>::Err(ended.error());
  }
  if (spring_fallback) return advance_motion_takeover_fallback(incumbent_id, candidate_id);
  if (original_unsent) return advance_unsent_motion_takeover(incumbent_id);
  if (!prepared_engine)
    return begin_motion_takeover_fallback(
        incumbent_id, candidate_id,
        error("motion_takeover_owner_missing", "Takeover lost its preparation owner",
              "motion_takeover_owner_missing"));

  if (candidate_execution_id == 0U) {
    auto captured = prepared_engine->CaptureMotionReplacementSource(source_id);
    if (!captured.ok()) {
      {
        std::lock_guard lock(state_mutex_);
        if (auto* pending = find_pending_motion_operation_locked(candidate_id)) {
          pending->participants.front().prepare_in_flight = false;
          NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        }
      }
      return begin_motion_takeover_fallback(incumbent_id, candidate_id, captured.error());
    }
    if (!request)
      return begin_motion_takeover_fallback(
          incumbent_id, candidate_id,
          error("motion_takeover_authority_missing", "Takeover lost its sealed authority",
                "motion_takeover_authority_missing"));
    {
      std::lock_guard lock(state_mutex_);
      auto* incumbent = find_active_operation_locked(incumbent_id);
      auto* candidate = find_pending_motion_operation_locked(candidate_id);
      if (!incumbent || !candidate || incumbent->pending_motion_takeover.empty() ||
          incumbent->pending_motion_takeover.key() != candidate_id ||
          incumbent->state.stop_event_id || candidate->state.preemption ||
          !candidate->participants.front().takeover_preparation_budget_ns) {
        if (candidate) {
          candidate->participants.front().prepare_in_flight = false;
          NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        }
        return Result<void>::Ok();
      }
      candidate->takeover_source = captured.value();
      request->replacement = ResolvedPreparedMotionReplacementContextDTO{
          captured.value(), *candidate->participants.front().takeover_preparation_budget_ns,
          std::nullopt, candidate->participants.front().takeover_planning_budget_ns};
    }
    const auto prepared = [&]() -> Result<std::uint64_t> {
      try {
        return prepared_engine->PrepareMotion(std::move(*request));
      } catch (...) {
        return reject<std::uint64_t>("Takeover preparation raised before dispatch",
                                     "motion_takeover_prepare_exception");
      }
    }();
    {
      std::lock_guard lock(state_mutex_);
      if (auto* candidate = find_pending_motion_operation_locked(candidate_id)) {
        auto& row = candidate->participants.front();
        row.prepare_in_flight = false;
        NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        if (prepared.ok()) row.subordinate_id = row.preparation_id = prepared.value();
      }
    }
    if (!prepared.ok())
      return begin_motion_takeover_fallback(incumbent_id, candidate_id, prepared.error());
    return Result<void>::Ok();
  }

  const auto observe_started = clock_.now();
  const auto observed = prepared_engine->ObservePreparedMotion(candidate_execution_id);
  const auto observe_finished = clock_.now();
  if (!observed.ok())
    return begin_motion_takeover_fallback(incumbent_id, candidate_id, observed.error());
  const auto& snapshot = observed.value();
  if (snapshot.execution_id != candidate_execution_id)
    return begin_motion_takeover_fallback(
        incumbent_id, candidate_id,
        error("motion_takeover_observation_stale", "Takeover observation changed identity",
              "motion_takeover_observation_stale"));
  if (snapshot.state == ResolvedPreparedMotionExecutionStateDTO::kPreparing)
    return Result<void>::Ok();
  if (snapshot.state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed ||
      snapshot.state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch)
    return begin_motion_takeover_fallback(
        incumbent_id, candidate_id,
        snapshot.error.value_or(error("motion_takeover_preparation_failed",
                                      "Takeover preparation did not produce a dispatchable curve",
                                      "motion_takeover_preparation_failed")));

  if (snapshot.state == ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
    const auto commit_started = clock_.now();
    OperationCommitGuard commit(*this, incumbent_id);
    const auto commit_acquired = clock_.now();
    std::int64_t state_acquired{};
    OperationStateDTO dispatch_state = empty_takeover_capture_storage();
    ContentDigest digest{std::string{}};
    const auto state_lock_started = clock_.now();
    {
      std::lock_guard lock(state_mutex_);
      state_acquired = clock_.now();
      auto* incumbent = find_active_operation_locked(incumbent_id);
      auto* candidate = find_pending_motion_operation_locked(candidate_id);
      if (!incumbent || !candidate || incumbent->state.stop_event_id ||
          incumbent->pending_motion_takeover.empty() ||
          incumbent->pending_motion_takeover.key() != candidate_id || candidate->state.preemption ||
          motion_admission_closed_locked())
        return Result<void>::Ok();
      auto& row = candidate->participants.front();
      if (!snapshot.participant || !snapshot.backend_prepare_result)
        return reject<void>("takeover preparation has no exact product",
                            "prepared_motion_observation_invalid", ErrorCode::kInvariantViolation);
      if (snapshot.participant->controller().ordinary_stop_plan != row.ordinary_stop_plan ||
          !prepared_fault_stop_plan_matches(snapshot.participant->controller().fault_stop_plan,
                                            row.fault_stop_plan) ||
          prepare_participant_result_field_error(*snapshot.backend_prepare_result,
                                                 *snapshot.participant))
        return reject<void>("takeover product differs from its resolved authority",
                            "prepared_motion_product_mismatch", ErrorCode::kInvariantViolation);
      row.prepared_participant = *snapshot.participant;
      digest = snapshot.participant->prepared_contract_digest;
      dispatch_state = candidate->state;
      dispatch_state.state = dispatch_state.participants.front().state =
          OperationStateKind::kDispatching;
      dispatch_state.updated_at_ns = clock_.now();
      stamp_operation_capture_locked(*candidate, dispatch_state);
      candidate->state = dispatch_state;
      post_operation_state_locked(*candidate,
                                  JournalOperationState{dispatch_state, std::nullopt,
                                                        "motion_takeover_dispatch_committed", {}},
                                  "motion_takeover_dispatch_committed");
    }
    {
      std::lock_guard lock(state_mutex_);
      auto* incumbent = find_active_operation_locked(incumbent_id);
      auto* candidate = find_pending_motion_operation_locked(candidate_id);
      if (!incumbent || !candidate || incumbent->state.stop_event_id ||
          candidate->state.preemption || motion_admission_closed_locked())
        return Result<void>::Ok();
      const auto scope = validate_program_execution_scope_locked(candidate->intent, false, false);
      if (!scope.ok()) return scope;
      if (auto attention =
              operator_alarm_attention_refusal_locked(candidate->participants.front().resources))
        return Result<void>::Err(std::move(*attention));
      auto& row = candidate->participants.front();
      // The new motion's rule counts from its send (OD-223): registered in
      // the hold that releases it, as at the ordinary dispatch barrier. A
      // refused registration takes the stop-and-restart route.
      if (row.motion_request && !row.motion_request->motion_interrupt_scopes.empty()) {
        if (const auto armed = arm_io_rules_locked(*candidate); !armed.ok()) {
          if (const auto retired = retire_io_rules_locked(*candidate); !retired.ok())
            return retired;
          return armed;
        }
      }
      row.prepared_dispatch_released = true;
    }
    commit.release();
    const auto dispatched = prepared_engine->DispatchPreparedMotion(candidate_execution_id, digest);
    (void)std::fprintf(stderr,
        "manyforge_moving_owner_phase operation_id=%llu execution_id=%llu "
        "observe_started_ns=%lld state_updated_ns=%lld observe_wall_ns=%lld "
        "commit_wait_wall_ns=%lld state_lock_wall_ns=%lld authority_wall_ns=%lld\n",
        static_cast<unsigned long long>(candidate_id.value()),
        static_cast<unsigned long long>(candidate_execution_id),
        static_cast<long long>(observe_started), static_cast<long long>(dispatch_state.updated_at_ns),
        static_cast<long long>(observe_finished - observe_started),
        static_cast<long long>(commit_acquired - commit_started),
        static_cast<long long>(state_acquired - state_lock_started),
        static_cast<long long>(dispatch_state.updated_at_ns - state_acquired));
    if (!dispatched.ok())
      return begin_motion_takeover_fallback(incumbent_id, candidate_id, dispatched.error());
    return Result<void>::Ok();
  }
  if (!snapshot.replacement) return Result<void>::Ok();
  if (snapshot.replacement->phase == PreparedMotionReplacementPhaseDTO::kNoEffect ||
      snapshot.replacement->phase == PreparedMotionReplacementPhaseDTO::kEffectUncertain)
    return begin_motion_takeover_fallback(
        incumbent_id, candidate_id,
        snapshot.replacement->error.value_or(
            error("motion_takeover_not_committed",
                  "Takeover could not establish the exact physical handover",
                  "motion_takeover_not_committed")));
  if (snapshot.replacement->phase != PreparedMotionReplacementPhaseDTO::kReadyToCommit || !source)
    return Result<void>::Ok();

  // P (prove, OD-175 D1): every engine and participant check that can fail,
  // on the incumbent's motion worker at its parked safe point only, with no
  // Kernel lock and no commit guard held. A Stop accepted meanwhile is not
  // held up by it; P or D then refuses.
  const auto proven =
      prepared_engine->ProvePreparedMotionReplacement(candidate_execution_id, *source);
  if (!proven.ok()) return begin_motion_takeover_fallback(incumbent_id, candidate_id, proven.error());
  if (!proven.value()) return Result<void>::Ok();

  // Obtained before the Kernel lock (it may allocate on the thread's first
  // Stop) and completed after it, as for every rule Stop; only a hand-over
  // whose motions watch a signal uses it (OD-223).
  rule_handoff = rule_bearing ? &thread_stop_handoff() : nullptr;
  // D (decide): under `state_mutex_` alone, memory only (plus the slot-table
  // leaf inside the transfer and, for a hand-over with rules, OD-223's rule
  // calls): ownership moves, the records are posted, the mark is set.
  std::pair<OperationStateDTO, OperationStateDTO> captures{empty_takeover_capture_storage(),
                                                           empty_takeover_capture_storage()};
  Result<void> decided = Result<void>::Ok();
  Result<void> rules = Result<void>::Ok();
  {
    std::unique_lock lock(state_mutex_);
    auto* incumbent = find_active_operation_locked(incumbent_id);
    auto* candidate = find_pending_motion_operation_locked(candidate_id);
    if (!incumbent || !candidate || incumbent->pending_motion_takeover.empty() ||
        incumbent->pending_motion_takeover.key() != candidate_id || incumbent->state.stop_event_id)
      return Result<void>::Ok();
    // The old motion's rule counts until the hand-over (OD-223): a trip acted
    // on here, before "decide", stops the old motion and there is no
    // hand-over; the Stop cancels the take-over through its ordinary path.
    if (rule_handoff && !incumbent->participants.front().io_rule_registrations.empty()) {
      const auto acted = process_io_rule_evidence_locked(*rule_handoff, &incumbent_id);
      if (!acted.ok() || incumbent->state.stop_event_id) {
        lock.unlock();
        complete_stop_handoff(*rule_handoff);
        return acted;
      }
    }
    try {
      decided = commit_motion_takeover_owner_locked(
          *incumbent, *candidate, ResourceSlotOwnerTransferMode::kMoving, captures);
    } catch (...) {
      decided = reject<void>("takeover commit could not preallocate its state",
                             "motion_takeover_commit_capacity");
    }
    if (decided.ok()) {
      post_operation_state_locked(*incumbent,
                                  JournalOperationState{std::move(captures.first), std::nullopt,
                                                        "motion_takeover_committed", {}},
                                  "motion_takeover_committed");
      post_operation_state_locked(*candidate,
                                  JournalOperationState{std::move(captures.second), std::nullopt,
                                                        "motion_takeover_committed", {}},
                                  "motion_takeover_committed");
      // The mark (OD-175 D3): until the close, the reconcile pass, a Stop's
      // progress, the speed step and this candidate's own take-over leave it
      // alone. Keyed on the old motion's execution id.
      candidate->participants.front().handover_source_execution_id = source_id;
      handover_source = source_id;
      // Handed over (OD-223): the old motion's rule ends here.
      auto& old_row = incumbent->participants.front();
      if (rule_handoff && !old_row.io_rule_registrations.empty())
        rules = retire_participant_io_rules_locked(old_row);
    }
  }
  if (!decided.ok()) {
    if (rule_handoff) complete_stop_handoff(*rule_handoff);
    return begin_motion_takeover_fallback(incumbent_id, candidate_id, decided.error());
  }
  // A (apply): the engine's and participant's swaps, no Kernel lock, no
  // refusal. A defect that throws here leaves K to `release`.
  prepared_engine->ApplyPreparedMotionReplacement(candidate_execution_id);
  // K (close).
  return close(std::move(rules), true);
}

Result<void> ResourceAddressedExecutionKernel::advance_motion_takeover(
    const OperationNumber& incumbent_id) {
  const auto advanced = advance_motion_takeover_impl(incumbent_id);
  if (advanced.ok()) return advanced;
  OperationNumber candidate_id{0U};
  bool fallback_owned{};
  bool operator_stop{};
  {
    std::lock_guard lock(state_mutex_);
    const auto* incumbent = find_active_operation_locked(incumbent_id);
    if (!incumbent || incumbent->pending_motion_takeover.empty()) return advanced;
    const auto& candidate = *incumbent->pending_motion_takeover.mapped();
    candidate_id = candidate.state.operation_id;
    fallback_owned = candidate.motion_takeover_spring_fallback.has_value();
    operator_stop = incumbent->state.stop_event_id &&
                    (!fallback_owned || incumbent->takeover_cancelled);
  }
  if (operator_stop) {
    const auto ended = end_pending_motion_takeover(incumbent_id, candidate_id, std::nullopt);
    return ended.ok() ? Result<void>::Ok() : Result<void>::Err(ended.error());
  }
  if (fallback_owned) {
    const auto ended = fail_pending_motion_takeover(incumbent_id, candidate_id, advanced.error());
    return ended.ok() ? Result<void>::Ok() : Result<void>::Err(ended.error());
  }
  return begin_motion_takeover_fallback(incumbent_id, candidate_id, advanced.error());
}

Result<bool> ResourceAddressedExecutionKernel::fail_pending_motion_takeover(
    const OperationNumber& incumbent_id, const OperationNumber& candidate_id, ErrorDTO failure) {
  return end_pending_motion_takeover(incumbent_id, candidate_id, std::move(failure));
}

Result<bool> ResourceAddressedExecutionKernel::retire_rebuilt_unknown_takeover_for_program_reset(
    const OperationNumber& incumbent_id) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  IResolvedParticipantExecutionEngine* local_engine{};
  IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
  std::uint64_t source_id{}, candidate_id{};
  OperationNumber candidate_operation{0U};
  std::shared_ptr<std::mutex> identity;
  OperationStateDTO expected_source = empty_takeover_capture_storage();
  OperationStateDTO expected_candidate = empty_takeover_capture_storage();
  {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    if (!source || source->pending_motion_takeover.empty()) return Result<bool>::Ok(false);
    if (source->participants.size() != 1U || source->state.participants.size() != 1U ||
        source->state.state != OperationStateKind::kInterventionRequired ||
        source->state.stop_event_id || source->stop_effect_in_flight || source->pending_control ||
        source->pre_dispatch_cancellation_in_flight || source->takeover_source ||
        source->ordinary_commit_in_flight || source->recovery_effect_in_flight ||
        source->takeover_advance_in_flight || !source->next_motion_takeover.empty() ||
        source->dispatch_effect_in_flight() || source->reconciliation_in_flight() ||
        source->has_pending_io_rule_response())
      return Result<bool>::Ok(false);
    auto& candidate = *source->pending_motion_takeover.mapped();
    if (candidate.participants.size() != 1U || candidate.state.participants.size() != 1U ||
        candidate.state.state != OperationStateKind::kInterventionRequired ||
        candidate.state.stop_event_id || candidate.motion_takeover_spring_fallback ||
        candidate.stop_effect_in_flight ||
        candidate.pending_control || candidate.recovery_effect_in_flight ||
        candidate.pre_dispatch_cancellation_in_flight ||
        candidate.takeover_advance_in_flight || candidate.has_pending_io_rule_response())
      return Result<bool>::Ok(false);
    auto& source_row = source->participants.front();
    auto& row = candidate.participants.front();
    const auto* source_fact = selected_cause_terminal_fact(source->state.participants.front());
    const auto* candidate_fact = selected_cause_terminal_fact(candidate.state.participants.front());
    if (!source_fact || source_fact->effect != ParticipantEffectKnowledge::kEffectUncertain ||
        !candidate_fact || candidate_fact->effect != ParticipantEffectKnowledge::kEffectUncertain ||
        !source_row.engine || row.engine != source_row.engine || !row.prepared_motion_engine ||
        dynamic_cast<IResolvedPreparedParticipantExecutionEngine*>(source_row.engine) !=
            row.prepared_motion_engine ||
        source_row.payload_kind != OperationParticipantPayloadKind::kMotion ||
        row.payload_kind != OperationParticipantPayloadKind::kMotion ||
        source_row.preparation_borrow_in_flight() || source_row.deferred_stop_settlement ||
        source_row.deferred_cancel_settlement ||
        source_row.subordinate_id == 0U || row.preparation_id == 0U || row.prepare_in_flight ||
        row.prepared_advance_in_flight || row.dispatch_effect_in_flight ||
        row.reconciliation_in_flight || row.deferred_stop_settlement ||
        row.deferred_cancel_settlement)
      return Result<bool>::Ok(false);
    source->takeover_advance_in_flight = true;
    identity = source->commit_mutex;
    local_engine = source_row.engine;
    prepared_engine = row.prepared_motion_engine;
    source_id = source_row.subordinate_id;
    candidate_id = row.preparation_id;
    candidate_operation = candidate.state.operation_id;
    expected_source = source->state;
    expected_candidate = candidate.state;
  }
  const ScopeExit release([&] {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    if (source && source->commit_mutex == identity) {
      source->takeover_advance_in_flight = false;
      source->settle_takeover_advance_owed();
      settle_completed_control_locked(incumbent_id);
    }
  });
  KernelRecoveryAssessmentDTO assessment;
  try {
    assessment = local_engine->get_recovery_assessment();
  } catch (...) {
    return reject<bool>("owner rebuild assessment is unavailable",
                        "owner_rebuild_assessment_unavailable", ErrorCode::kInternalError);
  }
  if (assessment.execution_id != source_id || !assessment.eligible_close ||
      assessment.reason_code != kOwnerRebuildObservedAtRest || assessment.stop_owner_active ||
      assessment.stronger_authority_active)
    return Result<bool>::Ok(false);
  Result<bool> retired = Result<bool>::Ok(false);
  try {
    retired = prepared_engine->RetireRebuiltUnknownPreparedMotion(source_id, candidate_id);
  } catch (...) {
    return reject<bool>("owner rebuild takeover cleanup outcome is unknown",
                        "owner_rebuild_takeover_cleanup_unresolved",
                        ErrorCode::kInvariantViolation);
  }
  if (!retired.ok()) return Result<bool>::Err(retired.error());
  if (!retired.value()) return Result<bool>::Ok(false);

  OperationCommitGuard commit(*this, incumbent_id);
  OperationStateDTO capture = empty_takeover_capture_storage();
  {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    if (!source || source->commit_mutex != identity || source->state.stop_event_id ||
        source->state != expected_source ||
        source->stop_effect_in_flight || source->pending_control ||
        source->pending_motion_takeover.empty() ||
        source->pending_motion_takeover.key() != candidate_operation)
      return reject<bool>("owner changed during unknown takeover retirement",
                          "owner_rebuild_takeover_cleanup_unresolved",
                          ErrorCode::kInvariantViolation);
    auto& candidate = *source->pending_motion_takeover.mapped();
    if (candidate.state != expected_candidate ||
        candidate.participants.front().preparation_id != candidate_id ||
        candidate.participants.front().prepare_in_flight ||
        candidate.participants.front().dispatch_effect_in_flight)
      return reject<bool>("candidate changed during unknown takeover retirement",
                          "owner_rebuild_takeover_cleanup_unresolved",
                          ErrorCode::kInvariantViolation);
    capture = candidate.state;
    stamp_operation_capture_locked(candidate, capture);
    post_operation_state_locked(candidate,
                                JournalOperationState{capture, std::nullopt,
                                                      "owner_rebuilt_unknown_takeover_retired", {}},
                                "owner_rebuilt_unknown_takeover_retired");
    retain_historical_operation_locked(std::move(capture));
    source->pending_motion_takeover = {};
  }
  return Result<bool>::Ok(true);
}

Result<bool> ResourceAddressedExecutionKernel::end_pending_motion_takeover(
    const OperationNumber& incumbent_id, const OperationNumber& candidate_id,
    std::optional<ErrorDTO> failure) {
  IResolvedPreparedParticipantExecutionEngine* engine{};
  IResolvedParticipantExecutionEngine* local_engine{};
  std::uint64_t preparation_id{};
  RequestKey close_key{};
  bool no_effect{};
  bool source_settled{};
  bool reset_cleanup{};
  bool stop_cancelled{};
  // The incumbent's Stop attempt ended, settled or not (OD-272).
  bool source_stop_ended{};
  // OD-269: a sent newcomer that an operator Stop ends keeps its rest for
  // the node's next attempt, as Resume keeps it for any stopped motion. The
  // rest and its storage are made with no Kernel lock held; under the lock
  // the remaining fields are only moved out of the retiring newcomer. What
  // is left over, or displaced from the slot, is freed after the lock.
  bool sent_motion{};
  std::shared_ptr<const detail::MotionResumeIntent> kept_intent;
  std::optional<ErrorDTO> kept_refusal;
  std::shared_ptr<std::optional<ProgramCycleClaimRun::MotionContinuation>> kept_storage;
  std::shared_ptr<const ProgramCycleClaimRun::MotionContinuation> displaced_continuation;
  {
    std::lock_guard lock(state_mutex_);
    const auto* source = find_active_operation_locked(incumbent_id);
    if (!source || source->pending_motion_takeover.empty() ||
        source->pending_motion_takeover.key() != candidate_id)
      return Result<bool>::Ok(false);
    auto& candidate = *find_active_operation_locked(incumbent_id)->pending_motion_takeover.mapped();
    const auto& row = candidate.participants.front();
    if (row.prepare_in_flight || row.dispatch_effect_in_flight) return Result<bool>::Ok(false);
    sent_motion = row.payload_kind == OperationParticipantPayloadKind::kMotion &&
                  row.prepared_dispatch_released && row.prepared_participant.has_value();
    engine = row.prepared_motion_engine;
    local_engine = row.engine;
    preparation_id = row.preparation_id;
    // The candidate's close at this preparation keeps one key (contract 1.4).
    close_key = owned_kernel_request_key(candidate.takeover_close_key, OperationRevision(0U),
                                         preparation_id);
    reset_cleanup =
        source->pending_control &&
        source->pending_control->accepted.control == OperationControlKind::kReset &&
        source->pending_control->effects_dispatched &&
        source->pending_control->expected_effects > 0U && !source->pending_control->first_failure &&
        source->pending_control->completed_effects == source->pending_control->expected_effects;
    no_effect = row.prepared_engine_no_effect_confirmed ||
                (preparation_id == 0U && !row.prepared_dispatch_released);
    // A Stop other than the takeover's own forced Stop cancelled it (E13).
    stop_cancelled = source->state.stop_event_id &&
                     (!candidate.motion_takeover_spring_fallback || source->takeover_cancelled);
    const auto* source_fact = selected_cause_terminal_fact(source->state.participants.front());
    // The incumbent's Stop attempt ended (K11; the outcome itself is the
    // participant's phase, read by the commit).
    source_stop_ended = source->state.stop_event_id && source->terminal_stop_result().has_value();
    source_settled = source_stop_ended && source_fact &&
                     source_fact->effect == ParticipantEffectKnowledge::kEffectSettled &&
                     terminal(source->state.participants.front().state);
    // Accepted Reset completion already retired pending membership first in
    // the existing Kernel cleanup. Its explicit effect result is authority;
    // a subsequent Missing observation is deliberately not consulted.
    source_settled = source_settled || reset_cleanup;
    // A previous successful cleanup remains represented by the terminal fact.
    // Do not recreate a retired membership or reinterpret Missing as
    // cancellation evidence.
    const auto* candidate_fact = selected_cause_terminal_fact(candidate.state.participants.front());
    if (preparation_id == 0U && candidate_fact)
      source_settled =
          source_settled || candidate_fact->effect == ParticipantEffectKnowledge::kEffectSettled;
    if (!source_settled && candidate_fact &&
        candidate_fact->effect == ParticipantEffectKnowledge::kEffectUncertain &&
        source->next_motion_takeover.empty())
      return Result<bool>::Ok(false);
    // OD-272: already shown stopping under this Stop, which has not ended:
    // nothing changes until it does (a later pass decides).
    if (stop_cancelled && !failure && !reset_cleanup && !source_stop_ended &&
        candidate.state.state == OperationStateKind::kStopping &&
        candidate.state.stop_event_id == source->state.stop_event_id &&
        source->next_motion_takeover.empty())
      return Result<bool>::Ok(false);
  }
  if (preparation_id != 0U && !reset_cleanup) {
    if (!engine)
      return reject<bool>("pending cleanup lost its exact engine", "motion_takeover_owner_missing",
                          ErrorCode::kInvariantViolation);
    // Sent replacements refuse pre-dispatch cancellation. Their exact Stop
    // owner still runs independently; retirement below requires its proof.
    // A takeover cancelled by a Stop does not wait here: its sent (or
    // possibly sent) candidate stays stopping below until the old motion's
    // Stop ends (OD-272), then ends settled, or as intervention required
    // with its effect uncertain, as a failed takeover does.
    const auto cancelled = engine->CancelPreparedMotion(preparation_id);
    if (!cancelled.ok() && !source_settled && !failure && !stop_cancelled)
      return Result<bool>::Ok(false);
    const auto observed = engine->ObservePreparedMotion(preparation_id);
    if (!observed.ok()) return Result<bool>::Err(observed.error());
    if (observed.value().execution_id != preparation_id)
      return reject<bool>("pending cleanup observation changed identity",
                          "motion_takeover_observation_stale");
    // Only this owner's physical observation can prove NoEffect. An attached
    // spring_cold_result describes unsent computation while the abandoned
    // presentation may still owe exact Stop/backend retirement.
    no_effect =
        no_effect ||
        observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch ||
        observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed ||
        (observed.value().replacement &&
         observed.value().replacement->phase == PreparedMotionReplacementPhaseDTO::kNoEffect);
    if (sent_motion && stop_cancelled && !failure && source_settled && !no_effect) {
      // Captured as Resume's recovery captures it (`apply_operation_recovery_action`),
      // before the retirement below drops the session; refused alike when not
      // capturable (the refusal then waits in the slot for the next attempt).
      const auto refused = [](ErrorDTO error) {
        error.details["continuation_error_code"] = error.code;
        error.code = "operation_recovery_invalid";
        return error;
      };
      kept_storage = std::make_shared<std::optional<ProgramCycleClaimRun::MotionContinuation>>();
      const auto& dispatched = observed.value().last_dispatched_participant;
      const auto* motion =
          dispatched ? std::get_if<PreparedMotionExecutionDTO>(&dispatched->payload) : nullptr;
      if (!motion) {
        kept_refusal = refused(error("motion_continuation_dispatch_unsettled",
                                     "motion dispatch outcome is not settled",
                                     "motion_continuation_dispatch_unsettled"));
      } else {
        auto captured = detail::capture_motion_resume_intent(
            motion->plan_request.motion, motion->trajectory,
            observed.value().stopped_trajectory_time_s);
        if (captured.ok())
          kept_intent =
              std::make_shared<const detail::MotionResumeIntent>(std::move(captured.value()));
        else
          kept_refusal = refused(captured.error());
      }
    }
    if (no_effect || source_settled) {
      // May join a completed computation. Never hold the addressed writer or
      // state mutex over this call; an on-stack candidate callback returns false.
      bool local_closed = false;
      if (no_effect && local_engine) {
        const auto assessment = local_engine->get_recovery_assessment();
        if (assessment.execution_id == preparation_id) {
          // Cold activation may already have made Y the ordinary local
          // session before the parent's settled owner CAS. Reuse its exact
          // motion-free close; pending-only retirement cannot close it.
          if (!assessment.eligible_close) return Result<bool>::Ok(false);
          KernelRecoveryActionRequestDTO request;
          request.request_key = close_key;
          request.action = RecoveryAction::kCloseOperation;
          request.principal_id = "kernel.motion_takeover";
          request.reason = "cancelled_before_owner_transfer";
          bind_recovery_request(request, assessment);
          const auto closed = local_engine->apply_recovery_action(request);
          if (closed.request_key != request.request_key || closed.action != request.action)
            return reject<bool>("candidate local close changed identity",
                                "motion_takeover_close_identity_mismatch",
                                ErrorCode::kInvariantViolation);
          if (!closed.accepted) return Result<bool>::Ok(false);
          local_closed = true;
        }
      }
      if (!local_closed) {
        const auto retired = engine->RetireCancelledPreparedMotion(preparation_id);
        if (!retired.ok()) return Result<bool>::Err(retired.error());
        if (!retired.value()) return Result<bool>::Ok(false);
      }
    }
  }

  OperationCommitGuard commit(*this, incumbent_id);
  const bool terminal_cleanup = no_effect || source_settled;
  // OD-272: a sent (or possibly sent) newcomer that a Stop cancelled stays
  // stopping, as any moving motion under a Stop, until the old motion's Stop
  // ends; then it ends settled, or unsettled (intervention required).
  const bool stop_pending =
      !terminal_cleanup && stop_cancelled && !failure && !reset_cleanup && !source_stop_ended;
  {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    if (!source || source->pending_motion_takeover.empty() ||
        source->pending_motion_takeover.key() != candidate_id)
      return Result<bool>::Ok(false);
    auto& candidate = *source->pending_motion_takeover.mapped();
    auto& row = candidate.participants.front();
    if (reset_cleanup &&
        (!source->pending_control ||
         source->pending_control->accepted.control != OperationControlKind::kReset ||
         !source->pending_control->effects_dispatched ||
         source->pending_control->expected_effects == 0U ||
         source->pending_control->first_failure ||
         source->pending_control->completed_effects != source->pending_control->expected_effects))
      return Result<bool>::Ok(false);
    if (row.preparation_id != preparation_id || row.prepare_in_flight)
      return reject<bool>("pending owner changed during cleanup",
                          "motion_takeover_candidate_stale");
    // The take-over ends without a hand-over: the candidate's rule,
    // registered at its send, ends with it (OD-223).
    if (!row.io_rule_registrations.empty()) {
      if (const auto retired = retire_participant_io_rules_locked(row); !retired.ok())
        return Result<bool>::Err(retired.error());
    }
    auto state = candidate.state;
    auto& participant = state.participants.front();
    // OD-285: after a cold promotion `no_effect` describes only the unsent
    // successor; the newcomer's sent replacement was retired settled.
    const bool unstarted = no_effect && !row.sent_before_cold_promotion;
    const auto effect = unstarted                     ? ParticipantEffectKnowledge::kNoEffect
                        : no_effect || source_settled ? ParticipantEffectKnowledge::kEffectSettled
                                                      : ParticipantEffectKnowledge::kEffectUncertain;
    state.state = participant.state =
        stop_pending       ? OperationStateKind::kStopping
        : terminal_cleanup ? (failure ? OperationStateKind::kFailed : OperationStateKind::kStopped)
                           : OperationStateKind::kInterventionRequired;
    participant.terminal_error = failure;
    if (!terminal_cleanup && !stop_pending && !participant.terminal_error)
      participant.terminal_error =
          error("motion_takeover_cleanup_unsettled", "The pending goal has not been proved ended",
                "motion_takeover_cleanup_unsettled");
    if (stop_pending)
      participant.terminal_fact.reset();
    else
      participant.terminal_fact = ParticipantExecutionFact{
          participant.terminal_error ? ParticipantExecutionFactKind::kLocalFailure
          : unstarted                ? ParticipantExecutionFactKind::kCancelledBeforeDispatch
                                     : ParticipantExecutionFactKind::kPreemptedByAddressedStop,
          effect, participant.terminal_error};
    state.stop_event_id = source->state.stop_event_id;
    state.updated_at_ns = clock_.now();
    stamp_operation_capture_locked(candidate, state);
    const char* const reason = stop_pending ? "motion_takeover_stopping" : "motion_takeover_ended";
    post_operation_state_locked(candidate, JournalOperationState{state, std::nullopt, reason, {}},
                                reason);
    // A failed predecessor never prepares its next slot. The next identity has
    // no engine membership and receives its own factual NoEffect failure.
    const bool ordinary_stop =
        source->state.stop_event_id &&
        (!candidate.motion_takeover_spring_fallback || source->takeover_cancelled);
    const bool end_next =
        (failure.has_value() || ordinary_stop || reset_cleanup) &&
        !source->next_motion_takeover.empty();
    if (end_next) {
      auto& next = *source->next_motion_takeover.mapped();
      auto next_state = next.state;
      auto& next_row = next_state.participants.front();
      next_state.state = next_row.state =
          failure ? OperationStateKind::kFailed : OperationStateKind::kStopped;
      next_row.terminal_error =
          failure ? std::optional(error("predecessor_handover_failed",
                                        "The preceding accepted handover did not commit",
                                        "predecessor_handover_failed"))
                  : std::nullopt;
      next_row.terminal_fact =
          ParticipantExecutionFact{failure ? ParticipantExecutionFactKind::kLocalFailure
                                           : ParticipantExecutionFactKind::kCancelledBeforeDispatch,
                                   ParticipantEffectKnowledge::kNoEffect, next_row.terminal_error};
      next_state.stop_event_id = source->state.stop_event_id;
      next_state.updated_at_ns = clock_.now();
      stamp_operation_capture_locked(next, next_state);
      post_operation_state_locked(
          next, JournalOperationState{next_state, std::nullopt, "motion_takeover_ended", {}},
          "motion_takeover_ended");
      next.state = std::move(next_state);
    }
    candidate.state = std::move(state);
    if (kept_storage && terminal_cleanup && program_cycle_claim_run_ &&
        program_cycle_claim_run_->capture &&
        program_cycle_claim_run_->program_run_id == candidate.state.program_run_id &&
        row.prepared_participant &&
        std::holds_alternative<PreparedMotionExecutionDTO>(row.prepared_participant->payload) &&
        candidate.intent.participants.front().execution_scope) {
      // OD-269: the node's slot, as Resume's recovery fills it. Moves only:
      // the newcomer and its product are retired below.
      auto& origin = *candidate.intent.participants.front().execution_scope;
      const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
      const auto node =
          std::lower_bound(nodes.begin(), nodes.end(), origin.node_instance_id,
                           [](const auto& value, const auto& id) { return value.instance_id < id; });
      const auto index = static_cast<std::size_t>(node - nodes.begin());
      if (node != nodes.end() && node->instance_id == origin.node_instance_id &&
          node->owner_api == "kernel.operation" &&
          index < program_cycle_claim_run_->motion_continuations.size()) {
        const auto authored_motion_kind =
            std::get<MotionParticipantIntentDTO>(candidate.intent.participants.front().payload)
                .motion.index();
        auto& product = *row.prepared_participant;
        auto& request = std::get<PreparedMotionExecutionDTO>(product.payload).plan_request;
        kept_storage->emplace(ProgramCycleClaimRun::MotionContinuation{
            std::move(origin), candidate_id, std::move(product.participant_id),
            std::move(product.prepared_contract_digest), std::move(row.binding),
            std::move(kept_intent), std::move(request.base_frame), std::move(request.tcp_frame),
            std::move(request.planner_capability_binding), authored_motion_kind,
            std::move(kept_refusal)});
        displaced_continuation = std::exchange(
            program_cycle_claim_run_->motion_continuations[index],
            std::shared_ptr<const ProgramCycleClaimRun::MotionContinuation>(kept_storage,
                                                                            &**kept_storage));
      }
    }
    if (terminal_cleanup) {
      row.prepared_engine_no_effect_confirmed = no_effect;
      row.preparation_id = row.subordinate_id = 0U;
      row.prepared_participant.reset();
    }
    const bool promote_next = terminal_cleanup && !failure && !reset_cleanup &&
                              !source->state.stop_event_id && !source->next_motion_takeover.empty();
    if (end_next) {
      retain_historical_operation_locked(source->next_motion_takeover.mapped()->state);
      source->next_motion_takeover = {};
    }
    if (!terminal_cleanup) return Result<bool>::Ok(false);
    retain_historical_operation_locked(source->pending_motion_takeover.mapped()->state);
    source->pending_motion_takeover = {};
    if (promote_next) source->pending_motion_takeover = std::move(source->next_motion_takeover);
  }
  return Result<bool>::Ok(true);
}

Result<bool> ResourceAddressedExecutionKernel::commit_settled_motion_takeover(
    const OperationNumber& incumbent_id, const OperationNumber& candidate_id,
    const ParticipantStopOutcomeDTO& incumbent) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  IResolvedPreparedParticipantExecutionEngine* engine{};
  std::uint64_t preparation_id{};
  {
    std::lock_guard lock(state_mutex_);
    const auto* source = find_active_operation_locked(incumbent_id);
    if (!source || source->pending_motion_takeover.empty() ||
        source->pending_motion_takeover.key() != candidate_id)
      return Result<bool>::Ok(false);
    const auto& candidate = *source->pending_motion_takeover.mapped();
    engine = candidate.participants.front().prepared_motion_engine;
    preparation_id = candidate.participants.front().preparation_id;
  }
  if (!engine || preparation_id == 0U)
    return reject<bool>("cold takeover has no prepared membership",
                        "motion_takeover_owner_missing");
  const auto observed = engine->ObservePreparedMotion(preparation_id);
  if (!observed.ok()) return Result<bool>::Err(observed.error());
  if (observed.value().execution_id != preparation_id ||
      observed.value().state != ResolvedPreparedMotionExecutionStateDTO::kPrepared ||
      !observed.value().participant || !observed.value().backend_prepare_result)
    return Result<bool>::Ok(false);
  OperationCommitGuard commit(*this, incumbent_id);
  std::pair<OperationStateDTO, OperationStateDTO> captures{empty_takeover_capture_storage(),
                                                           empty_takeover_capture_storage()};
  IResolvedParticipantExecutionEngine* ordinary_engine{};
  {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    auto* candidate = find_pending_motion_operation_locked(candidate_id);
    if (!source || !candidate || source->pending_motion_takeover.empty() ||
        source->pending_motion_takeover.key() != candidate_id || source->takeover_cancelled ||
        source->participants.size() != 1U || !source->terminal_stop_result().has_value() ||
        participant_stop_outcome(source->participants.front()) != incumbent ||
        incumbent.phase != StopPhase::kStopped || incumbent.escalated ||
        !candidate->motion_takeover_spring_fallback ||
        candidate->motion_takeover_spring_fallback->stop_event_id != incumbent.stop_event_id ||
        !candidate->motion_takeover_spring_fallback->stage ||
        !candidate->motion_takeover_spring_fallback->return_point)
      return reject<bool>("cold takeover lost its exact spring settlement",
                          "motion_takeover_source_not_settled");
    auto& row = candidate->participants.front();
    const auto& product = *observed.value().participant;
    if (product.controller().ordinary_stop_plan != row.ordinary_stop_plan ||
        !prepared_fault_stop_plan_matches(product.controller().fault_stop_plan,
                                          row.fault_stop_plan) ||
        prepare_participant_result_field_error(*observed.value().backend_prepare_result, product))
      return reject<bool>("cold product differs from its resolved authority",
                          "prepared_motion_product_mismatch", ErrorCode::kInvariantViolation);
    row.prepared_participant = product;
    ordinary_engine = row.engine;
    const auto transferred = commit_motion_takeover_owner_locked(
        *source, *candidate, ResourceSlotOwnerTransferMode::kSettled, captures);
    if (!transferred.ok()) return Result<bool>::Err(transferred.error());
    post_operation_state_locked(*source,
                                JournalOperationState{std::move(captures.first), std::nullopt,
                                                      "motion_takeover_cold_committed", {}},
                                "motion_takeover_cold_committed");
    post_operation_state_locked(*candidate,
                                JournalOperationState{std::move(captures.second), std::nullopt,
                                                      "motion_takeover_cold_committed", {}},
                                "motion_takeover_cold_committed");
    row.prepared_advance_in_flight = true;
  }
  const ScopeExit release_candidate_borrow([&] {
    std::lock_guard lock(state_mutex_);
    auto* candidate = find_active_operation_locked(candidate_id);
    auto* row = candidate ? candidate->participant_for(ordinary_engine) : nullptr;
    if (row && row->preparation_id == preparation_id) {
      row->prepared_advance_in_flight = false;
      row->settle_reconcile_owed();
      settle_completed_control_locked(candidate_id);
      wake_stop_after_preparation_borrow_locked(candidate_id);
    }
  });
  commit.release();
  const auto advanced = release_prepared_dispatch_barrier(
      candidate_id, ordinary_engine, preparation_id, *observed.value().participant);
  return advanced.ok() ? Result<bool>::Ok(true) : Result<bool>::Err(advanced.error());
}

Result<void> ResourceAddressedExecutionKernel::advance_unsent_motion_takeover(
    const OperationNumber& incumbent_id) {
  IResolvedParticipantExecutionEngine* engine{};
  IResolvedPreparedParticipantExecutionEngine* prepared_engine{};
  std::uint64_t source_id{};
  OperationNumber candidate_id{0U};
  std::optional<ResolvedPreparedMotionExecutionRequestDTO> authority;
  bool source_closed{};
  bool superseded_before_prepare{};
  RequestKey close_key{};
  {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    if (!source || source->pending_motion_takeover.empty()) return Result<void>::Ok();
    auto& old = source->participants.front();
    const auto& candidate = *source->pending_motion_takeover.mapped();
    const auto* old_fact = selected_cause_terminal_fact(source->state.participants.front());
    const bool known_no_effect =
        old.prepared_engine_no_effect_confirmed ||
        (old_fact && old_fact->effect == ParticipantEffectKnowledge::kNoEffect);
    if (source->state.stop_event_id || (old.prepared_dispatch_released && !known_no_effect) ||
        old.prepare_in_flight || old.prepared_advance_in_flight || old.reconciliation_in_flight) {
      // OD-499 (57) F11: a claim of the incumbent's row owes the next
      // reconcile pass at its clear (`prepare_in_flight` raises at its own).
      if (!source->state.stop_event_id && !(old.prepared_dispatch_released && !known_no_effect) &&
          !old.prepare_in_flight)
        old.owe_reconcile();
      return Result<void>::Ok();
    }
    engine = old.engine;
    prepared_engine = old.prepared_motion_engine;
    source_id = old.preparation_id;
    source_closed = old.prepared_engine_no_effect_confirmed && source_id == 0U;
    superseded_before_prepare =
        old.superseded_before_prepare && source_id == 0U && old.subordinate_id == 0U;
    candidate_id = candidate.state.operation_id;
    authority = candidate.participants.front().takeover_preparation;
    close_key = owned_kernel_request_key(
        find_active_operation_locked(incumbent_id)->unsent_takeover_close_key);
  }
  if (!engine || !prepared_engine || !authority)
    return reject<void>("unsent takeover lost its local authority",
                        "motion_takeover_owner_missing");
  std::optional<ParticipantExecutionFact> source_fact;
  if (superseded_before_prepare) {
    // OD-420 (C): its queued Prepare never ran, so the engine holds nothing
    // of it: no preparation to cancel or close. Its fact is the one today's
    // cancel of the unsent preparation reports.
    source_fact = ParticipantExecutionFact{ParticipantExecutionFactKind::kCancelledBeforeDispatch,
                                           ParticipantEffectKnowledge::kNoEffect, std::nullopt};
  } else if (!source_closed) {
    if (source_id == 0U)
      return Result<void>::Ok();  // The original Prepare borrow has not returned.
    auto status = engine->get_status();
    if (status.execution_id != source_id || !status.fact ||
        status.fact->effect != ParticipantEffectKnowledge::kNoEffect) {
      const auto cancelled = prepared_engine->CancelPreparedMotion(source_id);
      if (!cancelled.ok()) return cancelled;
      status = engine->get_status();
    }
    if (status.execution_id != source_id || !status.fact ||
        status.fact->effect != ParticipantEffectKnowledge::kNoEffect)
      return Result<void>::Ok();
    source_fact = status.fact;
    const auto assessment = engine->get_recovery_assessment();
    if (assessment.execution_id != source_id || !assessment.eligible_close)
      return Result<void>::Ok();
    KernelRecoveryActionRequestDTO request;
    request.request_key = close_key;
    request.action = RecoveryAction::kCloseOperation;
    request.principal_id = "kernel.motion_takeover";
    request.reason = "superseded_before_dispatch";
    bind_recovery_request(request, assessment);
    // Common local motion-free closure owns joins and membership cleanup. It
    // may return not eligible while the worker's terminal publication unwinds.
    const auto closed = engine->apply_recovery_action(request);
    if (closed.request_key != request.request_key || closed.action != request.action)
      return reject<void>("unsent local closure changed request identity",
                          "motion_takeover_close_identity_mismatch",
                          ErrorCode::kInvariantViolation);
    if (!closed.accepted) return Result<void>::Ok();
  }

  OperationCommitGuard commit(*this, incumbent_id);
  std::pair<OperationStateDTO, OperationStateDTO> captures{empty_takeover_capture_storage(),
                                                           empty_takeover_capture_storage()};
  {
    std::lock_guard lock(state_mutex_);
    auto* source = find_active_operation_locked(incumbent_id);
    auto* candidate = find_pending_motion_operation_locked(candidate_id);
    if (!source || !candidate || source->pending_motion_takeover.empty() ||
        source->pending_motion_takeover.key() != candidate_id)
      return Result<void>::Ok();
    auto& old = source->participants.front();
    if (old.preparation_id != source_id || old.prepare_in_flight ||
        (old.prepared_dispatch_released && !old.prepared_engine_no_effect_confirmed &&
         (!source_fact || source_fact->effect != ParticipantEffectKnowledge::kNoEffect)))
      return reject<void>("unsent source changed during local closure",
                          "motion_takeover_source_stale");
    // Preserve the actual terminal reason reported before local cleanup.
    // Later passes use this retained fact, never an Idle/Missing inference.
    if (source_fact) {
      auto& row = source->state.participants.front();
      row.state = source->state.state =
          source_fact->error ? OperationStateKind::kFailed : OperationStateKind::kStopped;
      row.terminal_fact = *source_fact;
      row.terminal_error = source_fact->error;
      source->state.updated_at_ns = clock_.now();
      stamp_operation_capture_locked(*source, source->state);
    }
    old.prepared_engine_no_effect_confirmed = true;
    old.preparation_id = old.subordinate_id = 0U;
    if (source->state.stop_event_id) {
      old.stop_cancelled_pre_dispatch = true;
      wake_stop_after_preparation_borrow_locked(incumbent_id);
      return Result<void>::Ok();
    }
    if (old.slot_state != ResourceSlotState::kTerminal) {
      const auto terminal_slot =
          resource_slots_->transition(old.slot_owner, old.resources, ResourceSlotState::kTerminal);
      if (!terminal_slot.ok()) return terminal_slot;
      old.slot_state = ResourceSlotState::kTerminal;
    }
    const auto transferred = commit_motion_takeover_owner_locked(
        *source, *candidate, ResourceSlotOwnerTransferMode::kSettled, captures);
    if (!transferred.ok()) return transferred;
    post_operation_state_locked(*source,
                                JournalOperationState{std::move(captures.first), std::nullopt,
                                                      "motion_takeover_unsent_committed", {}},
                                "motion_takeover_unsent_committed");
    post_operation_state_locked(*candidate,
                                JournalOperationState{std::move(captures.second), std::nullopt,
                                                      "motion_takeover_unsent_committed", {}},
                                "motion_takeover_unsent_committed");
    candidate->participants.front().prepare_in_flight = true;
  }
  commit.release();
  authority->replacement.reset();
  // OD-420 (A), (C): the successor's Prepare, whose first step is the
  // before-planning scene latch (a Manager round trip), runs on the robot's
  // planning-pool line like a single motion's, outside every lock (also the
  // caller's composition lock). Its failures are results after `accepted`
  // (OD-418 (1)). Take-over admission itself stayed synchronous.
  if (const auto pool = planning_pool_.load(std::memory_order_acquire)) {
    const auto& target = authority->binding.value();
    auto work = std::make_shared<ResolvedPreparedMotionExecutionRequestDTO>(std::move(*authority));
    const bool posted = pool->Post(
        PlanningPoolElement{target.controllable_component_id, target.command_target_id},
        [ingress = engine_event_ingress_, candidate_id, engine, prepared_engine, work]() {
          auto entered = ingress->Enter();
          if (entered.owner() == nullptr) return;  // the Kernel is closing
          auto& kernel = *entered.owner();
          const auto prepared = kernel.prepare_takeover_successor(candidate_id, engine,
                                                                  prepared_engine, std::move(*work));
          if (!prepared.ok())
            static_cast<void>(kernel.fail_pre_dispatch(candidate_id, prepared.error()));
        });
    if (posted) return Result<void>::Ok();
    {
      std::lock_guard lock(state_mutex_);
      if (auto* candidate = find_active_operation_locked(candidate_id)) {
        candidate->participants.front().prepare_in_flight = false;
        NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        wake_stop_after_preparation_borrow_locked(candidate_id);
      }
    }
    return fail_pre_dispatch(candidate_id,
                             error(std::string(to_string(ErrorCode::kExecutionRejected)),
                                   "the execution host's planning pool is closed",
                                   "planning_pool_closed"));
  }
  return prepare_takeover_successor(candidate_id, engine, prepared_engine, std::move(*authority));
}

Result<void> ResourceAddressedExecutionKernel::prepare_takeover_successor(
    const OperationNumber& candidate_id, IResolvedParticipantExecutionEngine* engine,
    IResolvedPreparedParticipantExecutionEngine* prepared_engine,
    ResolvedPreparedMotionExecutionRequestDTO authority) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  {
    // A Stop that reached the newcomer while its Prepare was queued owns it:
    // nothing is planned, and the Stop's wait for this borrow ends here (as
    // `prepare_admitted_motion`).
    std::lock_guard lock(state_mutex_);
    auto* candidate = find_active_operation_locked(candidate_id);
    if (candidate == nullptr || candidate->participants.front().stop_owns_reconciliation() ||
        candidate->state.stop_event_id.has_value() || candidate->ended()) {
      if (candidate != nullptr) {
        candidate->participants.front().prepare_in_flight = false;
        NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        wake_stop_after_preparation_borrow_locked(candidate_id);
        settle_completed_control_locked(candidate_id);
      }
      return Result<void>::Ok();
    }
  }
  const ScopeExit release_candidate_borrow([&] {
    std::lock_guard lock(state_mutex_);
    if (auto* candidate = find_active_operation_locked(candidate_id)) {
      candidate->participants.front().prepare_in_flight = false;
      NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
      wake_stop_after_preparation_borrow_locked(candidate_id);
      settle_completed_control_locked(candidate_id);
    }
  });
  const auto prepared = [&]() -> Result<std::uint64_t> {
    try {
      return prepared_engine->PrepareMotion(std::move(authority));
    } catch (...) {
      return reject<std::uint64_t>("Ordinary successor preparation raised before dispatch",
                                   "motion_takeover_prepare_exception");
    }
  }();
  bool cancel_late_preparation{};
  {
    std::lock_guard lock(state_mutex_);
    auto* candidate = find_active_operation_locked(candidate_id);
    if (!candidate)
      return reject<void>("borrowed ordinary preparation lost its owner",
                          "motion_takeover_candidate_stale", ErrorCode::kInvariantViolation);
    auto& row = candidate->participants.front();
    cancel_late_preparation = candidate->terminal_stop_result().has_value();
    row.prepare_in_flight = cancel_late_preparation;
    if (!cancel_late_preparation) NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
    if (prepared.ok()) {
      if (row.subordinate_id != 0U && row.subordinate_id != prepared.value())
        return reject<void>("ordinary candidate event changed preparation identity",
                            "subordinate_execution_id_mismatch", ErrorCode::kInvariantViolation);
      row.preparation_id = row.subordinate_id = prepared.value();
    }
    if (!cancel_late_preparation) wake_stop_after_preparation_borrow_locked(candidate_id);
  }
  if (cancel_late_preparation && prepared.ok()) {
    const auto cancelled = prepared_engine->CancelPreparedMotion(prepared.value());
    if (!cancelled.ok()) return cancelled;
  }
  {
    std::lock_guard lock(state_mutex_);
    if (auto* candidate = find_active_operation_locked(candidate_id)) {
      candidate->participants.front().prepare_in_flight = false;
      NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
      wake_stop_after_preparation_borrow_locked(candidate_id);
    }
  }
  if (!prepared.ok()) {
    OperationNumber next_id{0U};
    {
      std::lock_guard lock(state_mutex_);
      if (const auto* candidate = find_active_operation_locked(candidate_id);
          candidate && !candidate->pending_motion_takeover.empty())
        next_id = candidate->pending_motion_takeover.key();
    }
    if (next_id.nonzero()) {
      const auto failed = fail_pending_motion_takeover(
          candidate_id, next_id,
          error("predecessor_handover_failed", "The preceding handover could not prepare",
                "predecessor_handover_failed"));
      if (!failed.ok()) return Result<void>::Err(failed.error());
      if (!failed.value()) return Result<void>::Ok();
    }
    return fail_pre_dispatch(candidate_id, prepared.error());
  }
  return advance_prepared_motion(candidate_id, engine);
}

}  // namespace manyforge::core
