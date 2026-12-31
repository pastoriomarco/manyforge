#include "resource_addressed_execution_kernel_internal.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/time/stuck_drain_wait.hpp>

#include <cstdio>

namespace manyforge::core {

std::optional<OperationJournalWriteFaultDTO>
ResourceAddressedExecutionKernel::get_operation_journal_write_fault() const {
  std::lock_guard state_lock(state_mutex_);
  return operation_journal_write_fault_;
}

std::optional<KernelInternalFaultDTO> ResourceAddressedExecutionKernel::get_internal_fault()
    const {
  std::lock_guard state_lock(state_mutex_);
  // Its containment Halt (S11) is never refused, so the fault is published
  // as soon as it is recorded.
  return internal_fault_;
}

bool ResourceAddressedExecutionKernel::retain_operation_journal_write_fault_fact_locked(
    std::string_view write_kind, const ErrorDTO& failure, const OperationStateDTO* state,
    std::optional<RequestKey> request_key) {
  // The first record not written of a loss episode is the alarm's fact; it
  // blocks no motion and clears when the episode ends.
  if (operation_journal_write_fault_) return false;
  OperationJournalWriteFaultDTO fact{
      std::string(write_kind), failure,
      std::nullopt, std::nullopt, std::move(request_key), std::nullopt, std::nullopt, false};
  if (state) {
    fact.operation_id = state->operation_id;
    fact.operation_revision = state->operation_revision;
    fact.program_run_id = state->program_run_id;
    if (state->participants.size() == 1U)
      fact.execution_scope = state->participants.front().execution_scope;
  }
  operation_journal_write_fault_ = std::move(fact);
  return true;
}

void ResourceAddressedExecutionKernel::stamp_operation_capture_locked(ActiveOperation& operation,
                                                                      OperationStateDTO& state) {
  if (operation.last_capture_order == static_cast<std::uint64_t>(INT64_MAX)) {
    throw TypedError(MakeError(ErrorCode::kInternalError,
                               ErrorReason::operation_journal_capture_order_exhausted));
  }
  for (auto& participant : state.participants) {
    if (participant.terminal_fact && !terminal(participant.state))
      participant.terminal_fact.reset();
  }
  state.journal_capture_order = ++operation.last_capture_order;
  mark_recovery_assessment_locked(operation);
  // Every stamped change, on any lane; its post or section owes the signal.
  note_operation_change_locked(false);
}

void ResourceAddressedExecutionKernel::note_operation_change_locked(const bool signal) noexcept {
  ++operation_change_;
  if (signal) state_mutex_.owe_change_signal();
}

Result<bool> ResourceAddressedExecutionKernel::record_operation_state_locked(
    OperationStateDTO& state, const RuntimeScaleStatusDTO* scale, const char* reason,
    std::span<const PreparedMotionDiagnosticsDTO> diagnostics,
    std::optional<RequestKey> request_key, const bool runtime_scale_observation) {
  auto* operation = find_active_operation_locked(state.operation_id);
  if (operation == nullptr || !operation->ordinary_commit_in_flight)
    return reject<bool>(ErrorReason::operation_commit_guard_missing, ErrorCode::kInvariantViolation);
  if (operation->recovery_effect_in_flight || operation->pre_dispatch_cancellation_in_flight)
    return Result<bool>::Ok(false);
  // The lock stays held: the capture is stamped, posted and then applied by
  // the caller in this one section.
  stamp_operation_capture_locked(*operation, state);
  // Ordinary rows carry the participants' `stop` objects too (C4).
  fill_participant_stop_observations(operation->participants, state);
  post_operation_state_locked(
      *operation,
      JournalOperationState{state,
                            scale == nullptr ? std::optional<RuntimeScaleStatusDTO>{}
                                             : std::optional(*scale),
                            reason,
                            {diagnostics.begin(), diagnostics.end()},
                            runtime_scale_observation},
      reason, std::move(request_key), false, &state);
  state.updated_at_ns = std::max(state.updated_at_ns, operation->state.updated_at_ns);
  return Result<bool>::Ok(true);
}

namespace {
const OperationStateDTO* journal_record_state(const JournalRecord& record) noexcept {
  if (const auto* accepted = std::get_if<JournalOperationAccepted>(&record.payload))
    return &accepted->state;
  if (const auto* control = std::get_if<JournalControlAccepted>(&record.payload))
    return &control->state;
  if (const auto* observed = std::get_if<JournalOperationState>(&record.payload))
    return &observed->state;
  if (const auto* scale = std::get_if<JournalRuntimeScaleAccepted>(&record.payload))
    return &scale->state;
  return nullptr;
}

// OD-547 (1), (4): each error a row holds without a reference gets the row's
// identity (the Kernel's writer epoch, the row's sequence); the row holds it
// whole. The writer thread does this before the write (an error's reference
// is one allocation: never in the posting section). Stop rows keep their
// code index and hold no ErrorDTO.
void reference_row_error(std::optional<ErrorDTO>& error, const ErrorReference& reference) {
  if (error && !error->reference) SetReference(*error, reference);
}

void reference_state_errors(OperationStateDTO& state, const ErrorReference& reference) {
  for (auto& participant : state.participants) {
    reference_row_error(participant.terminal_error, reference);
    if (participant.terminal_fact) reference_row_error(participant.terminal_fact->error, reference);
  }
  if (state.motion_takeover) reference_row_error(state.motion_takeover->cause, reference);
}

void reference_scale_errors(RuntimeScaleStatusDTO& status, const ErrorReference& reference) {
  for (auto& participant : status.participants) reference_row_error(participant.error, reference);
}

// OD-547 (1), (4), in the posting section: an error of the posted state
// without a reference takes the reference of the same error the operation
// already holds (an unchanged error keeps its first row), else this row's
// identity; the held error (`held`, memory at the post) and the state the
// caller applies after the post (`applied`) take the same reference when
// they hold that error without one.
void reference_posted_error(std::optional<ErrorDTO>& posted, std::optional<ErrorDTO>* held,
                            std::optional<ErrorDTO>* applied, const ErrorReference& row) {
  if (!posted || posted->reference) return;
  const bool reuse = held != nullptr && *held && (*held)->reference && same_error(**held, *posted);
  const ErrorReference reference = reuse ? *(*held)->reference : row;
  SetReference(*posted, reference);
  for (auto* target : {held, applied})
    if (target != nullptr && *target && !(*target)->reference && same_error(**target, *posted))
      SetReference(**target, reference);
}

OperationParticipantStateDTO* participant_named(OperationStateDTO* state,
                                                const OperationParticipantId& participant_id) {
  if (state == nullptr) return nullptr;
  for (auto& participant : state->participants)
    if (participant.participant_id == participant_id) return &participant;
  return nullptr;
}

void reference_posted_state(OperationStateDTO& posted, OperationStateDTO& held,
                            OperationStateDTO* applied, const ErrorReference& row) {
  if (applied == &held) applied = nullptr;
  for (auto& participant : posted.participants) {
    auto* in_memory = participant_named(&held, participant.participant_id);
    auto* to_apply = participant_named(applied, participant.participant_id);
    reference_posted_error(participant.terminal_error,
                           in_memory ? &in_memory->terminal_error : nullptr,
                           to_apply ? &to_apply->terminal_error : nullptr, row);
    if (participant.terminal_fact) {
      auto* memory_fact = in_memory && in_memory->terminal_fact ? &in_memory->terminal_fact->error : nullptr;
      auto* apply_fact = to_apply && to_apply->terminal_fact ? &to_apply->terminal_fact->error : nullptr;
      reference_posted_error(participant.terminal_fact->error, memory_fact, apply_fact, row);
    }
  }
  if (posted.motion_takeover) {
    auto* memory_cause = held.motion_takeover ? &held.motion_takeover->cause : nullptr;
    auto* apply_cause =
        applied && applied->motion_takeover ? &applied->motion_takeover->cause : nullptr;
    reference_posted_error(posted.motion_takeover->cause, memory_cause, apply_cause, row);
  }
}

void reference_record_errors(JournalRecord& record, const std::uint64_t writer_epoch) {
  ErrorReference reference;
  reference.writer_epoch = writer_epoch;
  reference.sequence = record.sequence;
  std::visit(
      [&](auto& payload) {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, JournalOperationAccepted> ||
                      std::is_same_v<Payload, JournalControlAccepted>) {
          reference_state_errors(payload.state, reference);
        } else if constexpr (std::is_same_v<Payload, JournalOperationState>) {
          reference_state_errors(payload.state, reference);
          if (payload.scale_status) reference_scale_errors(*payload.scale_status, reference);
          for (auto& diagnostic : payload.prepared_motion_diagnostics)
            reference_row_error(diagnostic.replan_error, reference);
        } else if constexpr (std::is_same_v<Payload, JournalRuntimeScaleAccepted>) {
          reference_state_errors(payload.state, reference);
          reference_scale_errors(payload.scale_status, reference);
        } else if constexpr (std::is_same_v<Payload, IoRuleStateChangeDTO>) {
          reference_row_error(payload.rule.unavailable_reason, reference);
        } else if constexpr (std::is_same_v<Payload, JournalIoAnomalyRecorded>) {
          if (!payload.error.reference) SetReference(payload.error, reference);
        } else if constexpr (std::is_same_v<Payload, JournalStopEventRow>) {
          // The first completed event that covers the attempt holds the error.
          if (!payload.completed || payload.record == nullptr) return;
          for (std::size_t index = 0U; index < payload.record->covered_count; ++index) {
            const auto& deviation = payload.record->covered[index].deviation;
            if (deviation == nullptr) continue;
            for (auto& failed : deviation->failed_stages)
              if (!failed.error.reference) SetReference(failed.error, reference);
            reference_row_error(deviation->monitoring_lost, reference);
          }
        } else if constexpr (std::is_same_v<Payload, JournalDataExchangeCompleted>) {
          reference_row_error(payload.error, reference);
        }
      },
      record.payload);
}
}  // namespace

void ResourceAddressedExecutionKernel::post_journal_record_locked(JournalRecord record) {
  // An operation's record (accepted, control accepted, speed accepted) is
  // applied in this section whether or not its row is queued: the stream
  // reads it from memory.
  if (journal_record_state(record) != nullptr) note_operation_change_locked();
  if (journal_queue_.size() >= kJournalQueueCapacity) {
    ++journal_records_dropped_;
    on_journal_queue_full_locked(record);
    return;
  }
  record.sequence = ++journal_last_sequence_;
  journal_queue_.push_back(std::move(record));
  journal_posted_count_.fetch_add(1U, std::memory_order_release);
  wake_journal_writer();
}

void ResourceAddressedExecutionKernel::post_stop_journal_record_locked(
    JournalRecord record) noexcept {
  const auto capacity = std::holds_alternative<JournalStopEventRow>(record.payload)
                            ? kJournalQueueCapacity + kJournalQueueStopReserve
                            : kJournalQueueCapacity;
  if (journal_queue_.size() >= capacity) {
    ++journal_records_dropped_;
    on_journal_queue_full_locked(record);
    return;
  }
  record.sequence = ++journal_last_sequence_;
  journal_queue_.push_back(std::move(record));  // reserved: never reallocates
  journal_posted_count_.fetch_add(1U, std::memory_order_release);
}

void ResourceAddressedExecutionKernel::post_operation_state_locked(
    ActiveOperation& operation, JournalOperationState state, const char* write_kind,
    std::optional<RequestKey> request_key, const bool stop_lane, OperationStateDTO* applied) {
  // The state is applied in this section whether or not its row is queued.
  note_operation_change_locked(!stop_lane);
  JournalRecord record{std::move(state), write_kind, std::move(request_key), stop_lane, false};
  if (journal_queue_.size() >= kJournalQueueCapacity) {
    ++journal_records_dropped_;
    on_journal_queue_full_locked(record);
    return;
  }
  record.sequence = ++journal_last_sequence_;
  // OD-547 (4): the errors this row is the first to hold take its identity
  // as their reference, here and in the operation's memory, before they
  // leave the Kernel. Not on the Stop lane (no allocation there): its rows'
  // errors are referenced by the writer, and memory at the next ordinary row.
  if (!stop_lane) {
    ErrorReference row;
    row.writer_epoch = journal_writer_epoch_;
    row.sequence = record.sequence;
    reference_posted_state(std::get<JournalOperationState>(record.payload).state,
                           operation.state, applied, row);
  }
  journal_queue_.push_back(std::move(record));
  journal_posted_count_.fetch_add(1U, std::memory_order_release);
  if (!stop_lane) wake_journal_writer();
}

void ResourceAddressedExecutionKernel::post_journal_records(std::span<JournalRecord> records) {
  {
    std::lock_guard state_lock(state_mutex_);
    for (auto& record : records) {
      if (journal_queue_.size() >= kJournalQueueCapacity) {
        ++journal_records_dropped_;
        on_journal_queue_full_locked(record);
        continue;
      }
      record.sequence = ++journal_last_sequence_;
      journal_queue_.push_back(std::move(record));
      journal_posted_count_.fetch_add(1U, std::memory_order_release);
    }
  }
  wake_journal_writer();
}

void ResourceAddressedExecutionKernel::SetActiveTcpChangeObserver(
    std::shared_ptr<const ActiveTcpChangeObserver> observer) {
  active_tcp_change_observer_.store(std::move(observer), std::memory_order_release);
}

void ResourceAddressedExecutionKernel::post_active_tcp_change(ActiveTcpChangeDTO change) {
  // OD-422 (2): every change reaches the engine facts in commit order (the
  // robot owner posts its changes in order, within its arm step).
  if (const auto observer = active_tcp_change_observer_.load(std::memory_order_acquire);
      observer != nullptr && *observer)
    (*observer)(change);
  JournalRecord record{std::move(change), "active_tcp_changed"};
  post_journal_records(std::span<JournalRecord>(&record, 1U));
  // As the row's own commit did when it was written directly: the stream's
  // `state` (the robot's Active TCP baseline) is read again at once.
  NotifyExecutionEventChange();
}

void ResourceAddressedExecutionKernel::post_io_anomaly_recorded(JournalIoAnomalyRecorded record) {
  JournalRecord row{std::move(record), "io_anomaly_recorded"};
  post_journal_records(std::span<JournalRecord>(&row, 1U));
  NotifyExecutionEventChange();
}

std::optional<ErrorReference> ResourceAddressedExecutionKernel::post_data_exchange_completed(
    JournalDataExchangeCompleted completed) {
  const bool needs_reference = completed.error && !completed.error->reference;
  std::lock_guard lock(state_mutex_);
  const auto before = journal_last_sequence_;
  post_journal_record_locked(JournalRecord{std::move(completed), "data_exchange_finished"});
  if (!needs_reference || journal_last_sequence_ == before) return std::nullopt;
  ErrorReference reference;
  reference.writer_epoch = journal_writer_epoch_;
  reference.sequence = journal_last_sequence_;
  return reference;
}

void ResourceAddressedExecutionKernel::wake_journal_writer() noexcept {
  journal_writer_->Wake();
}

void ResourceAddressedExecutionKernel::on_journal_queue_full_locked(
    const JournalRecord& record) noexcept {
  note_journal_records_lost_locked(record, 1U, journal_records_lost_error());
  // OD-215: the level the Headless disk check reads (the fact above names
  // only the episode's first cause). Set here, it stays until a batch leaves
  // the queue written empty. F8 shows it at this section's unlock: the
  // writer may be the stalled party (OD-456).
  if (!std::exchange(operation_journal_write_fault_->queue_full, true))
    state_mutex_.owe_change_signal();
}


void ResourceAddressedExecutionKernel::note_journal_records_lost_locked(
    const JournalRecord& first, const std::uint64_t count, const ErrorDTO& error) {
  journal_records_not_written_ += count;
  const std::string_view write_kind = first.write_kind ? first.write_kind : "";
  if (retain_operation_journal_write_fault_fact_locked(write_kind, error,
                                                       journal_record_state(first),
                                                       first.fault_request_key))
    journal_loss_line_owed_ = true;
}

bool ResourceAddressedExecutionKernel::write_journal_batch(
    std::vector<JournalRecord>& taken) noexcept {
  std::uint64_t dropped = 0U;
  std::uint64_t posted_through = 0U;
  {
    std::lock_guard state_lock(state_mutex_);
    if (journal_queue_.empty() && journal_records_dropped_ == 0U) return false;
    journal_queue_.swap(taken);
    dropped = std::exchange(journal_records_dropped_, 0U);
    posted_through = journal_posted_count_.load(std::memory_order_relaxed);
  }
  dropped += copy_journal_stop_rows(taken);
  dropped += copy_journal_cell_latch_rows(taken);
  JournalBatchResult result;
  const auto fail_all = [&](ErrorDTO failure) {
    result.failures.clear();
    for (std::size_t index = 0U; index < taken.size(); ++index)
      if (!taken[index].skipped) result.failures.push_back({index, failure});
  };
  try {
    for (auto& record : taken)
      if (!record.skipped) reference_record_errors(record, journal_writer_epoch_);
    result = journal_.WriteBatch(taken, dropped);
  } catch (const std::exception& exception) {
    fail_all(CauseOf(exception, "operation_journal_exception", {},
                     ErrorReason::operation_journal_exception));
  } catch (...) {
    fail_all(MakeError("operation_journal_exception", ErrorReason::operation_journal_exception));
  }
  std::optional<OperationJournalWriteFaultDTO> episode_started;
  bool episode_ended = false;
  bool queue_written_empty = false;
  {
    std::lock_guard state_lock(state_mutex_);
    if (!result.failures.empty())
      note_journal_records_lost_locked(taken[result.failures.front().index],
                                       result.failures.size(),
                                       result.failures.front().error);
    if (std::exchange(journal_loss_line_owed_, false))
      episode_started = operation_journal_write_fault_;
    // A loss episode ends at a later batch that writes everything it took and
    // leaves the queue empty: the alarm clears.
    episode_ended = !episode_started && operation_journal_write_fault_.has_value() &&
                    result.failures.empty() && journal_queue_.empty() &&
                    journal_records_dropped_ == 0U;
    if (episode_ended) operation_journal_write_fault_.reset();
    // OD-215: "queue full" ends once a batch, written or not, leaves the
    // queue empty with no drop pending (a store failing for another reason
    // cannot hold the disk check's stop).
    queue_written_empty = !episode_ended && operation_journal_write_fault_.has_value() &&
                          operation_journal_write_fault_->queue_full &&
                          journal_queue_.empty() && journal_records_dropped_ == 0U;
    if (queue_written_empty) operation_journal_write_fault_->queue_full = false;
  }
  if (episode_started)
    (void)std::fprintf(stderr, "manyforge_journal_write_fault kind=%s code=%s\n",
                       episode_started->write_kind.c_str(), episode_started->error.code.c_str());
  // The `state` stream message carries the alarm's fact: wake its readers.
  if (episode_started || episode_ended || queue_written_empty)
    NotifyExecutionChange(kFactMarkCell);  // F8's runtime faults (OD-456)
  taken.clear();
  journal_writer_->MarkWritten(posted_through);
  return true;
}

void ResourceAddressedExecutionKernel::report_journal_records_not_written(
    const std::uint64_t undrained) noexcept {
  std::uint64_t not_written = 0U;
  {
    std::lock_guard state_lock(state_mutex_);
    not_written = journal_records_not_written_;
  }
  if (not_written + undrained == 0U) return;
  (void)std::fprintf(stderr,
                     "manyforge_fault code=operation_journal_records_lost not_written=%llu "
                     "undrained=%llu\n",
                     static_cast<unsigned long long>(not_written),
                     static_cast<unsigned long long>(undrained));
}


ResourceAddressedExecutionKernel::ActiveOperation*
ResourceAddressedExecutionKernel::find_active_operation_locked(
    const OperationNumber& operation_id) noexcept {
  const auto found = active_operations_.find(operation_id);
  return found == active_operations_.end() ? nullptr : found->second.get();
}

const ResourceAddressedExecutionKernel::ActiveOperation*
ResourceAddressedExecutionKernel::find_active_operation_locked(
    const OperationNumber& operation_id) const noexcept {
  const auto found = active_operations_.find(operation_id);
  return found == active_operations_.end() ? nullptr : found->second.get();
}

std::vector<OperationNumber> ResourceAddressedExecutionKernel::durable_operation_retention_ids_locked()
    const {
  std::vector<OperationNumber> retained;
  retained.reserve(3U * active_operations_.size() + 1U);
  for (const auto& [operation_id, operation] : active_operations_) {
    retained.push_back(operation_id);
    for (const auto* slot : {&operation->pending_motion_takeover, &operation->next_motion_takeover})
      if (!slot->empty()) retained.push_back(slot->key());
  }
  if (manual_operation_claim_.has_value()) {
    if (const auto operation_id =
            manual_claim_operation(manual_operation_claim_->intent.owner_transaction_id))
      retained.push_back(*operation_id);
  }
  std::sort(retained.begin(), retained.end());
  retained.erase(std::unique(retained.begin(), retained.end()), retained.end());
  return retained;
}

bool ResourceAddressedExecutionKernel::evict_oldest_historical_operation_locked(
    const std::span<const OperationNumber> protected_operation_ids) {
  const auto compactable = std::find_if(
      historical_operations_.begin(), historical_operations_.end(), [&](const auto& operation) {
        return !std::binary_search(protected_operation_ids.begin(), protected_operation_ids.end(),
                                   operation.operation.operation_id);
      });
  if (compactable == historical_operations_.end()) {
    return false;
  }
  const auto retired_id = compactable->operation.operation_id;
  historical_operations_.erase(compactable);
  replay_ledger_.erase_if([&](const ReplayEntry& entry) {
    return entry.accepted.operation_id == retired_id;
  });
  control_replay_ledger_.erase_if([&](const ControlReplayEntry& entry) {
    return entry.accepted.operation_id == retired_id;
  });
  std::erase_if(operation_recovery_replay_ledger_, [&](const OperationRecoveryReplayEntry& entry) {
    return entry.operation_id == retired_id;
  });
  return true;
}

std::size_t ResourceAddressedExecutionKernel::resident_operation_count_locked() const noexcept {
  auto count = active_operations_.size();
  for (const auto& [id, operation] : active_operations_) {
    static_cast<void>(id);
    count += !operation->pending_motion_takeover.empty();
    count += !operation->next_motion_takeover.empty();
  }
  return count;
}

bool ResourceAddressedExecutionKernel::make_operation_admission_capacity_locked() {
  const auto protected_operation_ids = durable_operation_retention_ids_locked();
  while (!historical_operations_.empty() &&
         resident_operation_count_locked() + historical_operations_.size() >=
             config_.request_replay_capacity) {
    if (!evict_oldest_historical_operation_locked(protected_operation_ids)) {
      return false;
    }
  }
  return resident_operation_count_locked() + historical_operations_.size() <
         config_.request_replay_capacity;
}

void ResourceAddressedExecutionKernel::retain_historical_operation_locked(
    OperationStateDTO state, std::shared_ptr<const OperationRecoveryProjectionDTO> recovery) {
  // Terminal operation detail is diagnostic history, not execution
  // authority. Keep it and the latest state-conditioned correlations bounded
  // together. Active/uncertain operations remain in active_operations_ and
  // are therefore never selected for this compaction.
  const auto protected_operation_ids = durable_operation_retention_ids_locked();
  while (!historical_operations_.empty() &&
         resident_operation_count_locked() + historical_operations_.size() >
             config_.request_replay_capacity) {
    if (!evict_oldest_historical_operation_locked(protected_operation_ids)) {
      break;
    }
  }
  historical_operations_.push_back({std::move(state), std::move(recovery)});
}


ResourceAddressedExecutionKernel::ResourceAddressedExecutionKernel(
    std::vector<RuntimeParticipantExecutionRegistration> registrations, IClock& clock,
    IOperationJournal& journal,
    ResourceAddressedExecutionKernelConfig config)
    : registry_(extract_bindings(registrations)),
      admission_mutex_(config.operation_admission_gate != nullptr
                           ? config.operation_admission_gate->shared_admission_mutex()
                           : std::make_shared<std::recursive_mutex>()),
      resource_slots_(std::make_shared<ResourceSlotTable>(
          registrations.empty() ? config.empty_runtime_resource_inventory
                                : registry_.resource_inventory(),
          extract_published_active_control_configurations(registrations), admission_mutex_)),
      registrations_(std::move(registrations)),
      clock_(clock),
      journal_(journal),
      config_(std::move(config)),
      engine_event_ingress_(std::make_shared<EngineEventIngress>()) {
  if (!config_.empty_runtime_resource_inventory.empty() &&
      (!registrations_.empty() || !config_.empty_runtime_retained_bundle_id.has_value() ||
       !config_.empty_runtime_graph_revision.has_value() ||
       !std::is_sorted(config_.empty_runtime_resource_inventory.begin(),
                       config_.empty_runtime_resource_inventory.end()) ||
       std::adjacent_find(config_.empty_runtime_resource_inventory.begin(),
                          config_.empty_runtime_resource_inventory.end()) !=
           config_.empty_runtime_resource_inventory.end())) {
    throw ProblemError("empty_runtime_resource_inventory", ProblemKind::invalid_value);
  }
  if (config_.operator_alarm_attention.has_value() &&
      (config_.operator_alarm_attention->maximum_snapshot_age_ns <= 0 ||
       config_.operator_alarm_attention->host_boot_id.empty())) {
    throw ProblemError("operator_alarm_attention", ProblemKind::invalid_value);
  }
  if (config_.application_start_id.value == 0U)
    throw ProblemError("application_start_id", ProblemKind::missing);
  if (config_.cell_id.empty()) throw ProblemError("cell_id", ProblemKind::empty);
  if (config_.request_replay_capacity == 0U ||
      config_.request_replay_capacity > kMaxOperationReplayEntries)
    throw ProblemError("request_replay_capacity", ProblemKind::out_of_range);
  if (config_.cell_admission_claim_capacity == 0U ||
      config_.cell_admission_claim_capacity > kMaximumCellAdmissionClaims)
    throw ProblemError("cell_admission_claim_capacity", ProblemKind::out_of_range);
  if (config_.operation_admission_gate != nullptr &&
      !resource_slots_->shares_admission_mutex(
          config_.operation_admission_gate->shared_admission_mutex())) {
    throw ProblemError("operation_admission_gate", ProblemKind::mismatch);
  }
  auto stop_facts = derive_stop_static_facts(registrations_, config_);
  stop_retained_bundle_id_ = std::move(stop_facts.retained_bundle_id);
  stop_graph_revision_ = std::move(stop_facts.graph_revision);
  stop_component_scope_ = std::move(stop_facts.components);
  for (const auto& configuration : extract_active_control_configurations(registrations_)) {
    if (!domain_has_complete_stop_readiness(registrations_, configuration.control_domain_id)) {
      runtime_route_configuration_publication_required_.insert(configuration.control_domain_id);
    }
  }
  runtime_scale_control_settings_.reserve(registrations_.size());
  // A settled row of an operation and one in flight.
  operation_recovery_replay_ledger_.reserve(2U * config_.request_replay_capacity);
  // Slots and index nodes for every bounded ledger, allocated once here.
  replay_ledger_.reserve(config_.request_replay_capacity);
  control_replay_ledger_.reserve(config_.request_replay_capacity);
  runtime_scale_control_replay_ledger_.reserve(config_.request_replay_capacity);
  historical_operations_.reserve(config_.request_replay_capacity);
  journal_queue_.reserve(kJournalQueueCapacity + kJournalQueueStopReserve);
  const auto initially_qualified_participants = qualified_execution_engine_count(registrations_);
  prequalified_max_live_stop_participants_ =
      config_.prequalified_max_live_stop_participants == 0U
          ? std::max<std::size_t>(1U, initially_qualified_participants)
          : config_.prequalified_max_live_stop_participants;
  if (initially_qualified_participants > prequalified_max_live_stop_participants_ ||
      prequalified_max_live_stop_participants_ >
          kMaximumPrequalifiedStopStageAttemptLanes / kMaxStopEscalationStages) {
    throw ProblemError("prequalified_max_live_stop_participants", ProblemKind::out_of_range);
  }
  // Stop state (§2.2, §2.4), allocated once: N_max Stop lane indexes
  // (generations from 1), R event records each sized for N_max covered
  // participants, and 2R index buckets. Nothing here is resized later.
  const auto lanes = prequalified_max_live_stop_participants_;
  const auto lane_words = (lanes + 63U) / 64U;
  stop_lanes_.free.resize(lanes);
  stop_lanes_.owners.resize(lanes);
  stop_lane_generations_ = std::make_unique<std::atomic<std::uint32_t>[]>(lanes);
  for (std::size_t index = 0U; index < lanes; ++index) {
    // Popped from the back: index 0 is handed out first.
    stop_lanes_.free[index] = static_cast<std::uint16_t>(lanes - 1U - index);
    stop_lanes_.owners[index].generation = 1U;
    stop_lane_generations_[index].store(1U, std::memory_order_relaxed);
  }
  stop_lanes_.free_count = static_cast<std::uint16_t>(lanes);
  stop_events_.records.resize(config_.request_replay_capacity);
  for (auto& record : stop_events_.records) {
    record.covered.resize(lanes);
    record.covered_lanes.resize(lane_words);
    record.stale.resize(lanes);
  }
  stop_events_.index.assign(2U * config_.request_replay_capacity, kStopRingEmptyBucket);
  stop_touched_operations_.reserve(lanes);
  stop_fence_scratch_ = std::make_unique<ResourceSlotStopFenceScratch>(lanes);
  rebuild_stop_component_table_locked();  // construction is single-threaded
  init_stop_scratch_pool(lanes,
                         (stop_component_count_.load(std::memory_order_relaxed) + 63U) / 64U);
  journal_writer_ = std::make_unique<JournalWriter>(*this);
  recovery_assessment_publisher_ = std::make_unique<RecoveryAssessmentPublisher>(*this);
  stop_control_executor_ = std::make_unique<BoundedStopControlExecutor>(
      lanes, clock_, static_cast<IStopControlWorkReceiver&>(*this));
  if (!stop_control_executor_->prequalified_ready() ||
      stop_control_executor_->capacity() != lanes) {
    throw TypedError(MakeError(ErrorCode::kInternalError,
                               ErrorReason::stop_control_executor_not_ready));
  }
  // Pre-start only the current cell's attempt workers; reconfiguration
  // resizes the pool (up to the ceiling above) at its commit.
  const auto pool_participants = std::max<std::size_t>(1U, initially_qualified_participants);
  stop_stage_attempt_executor_ = std::make_unique<BoundedStopStageAttemptExecutor>(
      pool_participants * kMaxStopEscalationStages, pool_participants,
      static_cast<IStopStageAttemptCompletionReceiver&>(*this));
  if (!stop_stage_attempt_executor_->prequalified_ready() ||
      stop_stage_attempt_executor_->prequalified_max_live_participants() != pool_participants) {
    throw TypedError(MakeError(ErrorCode::kInternalError,
                               ErrorReason::stop_stage_attempt_workers_not_ready));
  }
  auto operation_control_engines = distinct_execution_engines(registrations_);
  if (!operation_control_engines.empty()) {
    operation_control_executor_ = std::make_unique<BoundedOperationControlExecutor>(
        std::move(operation_control_engines),
        static_cast<IOperationControlEffectCompletionReceiver&>(*this));
    if (!operation_control_executor_->prequalified_ready()) {
      throw TypedError(MakeError(ErrorCode::kInternalError,
                                 ErrorReason::operation_control_lanes_not_ready));
    }
  }

  auto begun = journal_.BeginStart(config_.application_start_id, clock_.now(),
                                  config_.request_replay_capacity);
  if (!begun.ok()) {
    auto failure = MakeError(ErrorCode::kInternalError,
                             ErrorReason::kernel_durable_owner_admission_failed);
    SetCause(failure, begun.error());
    throw TypedError(std::move(failure));
  }
  journal_last_sequence_ = begun.value();
  journal_writer_epoch_ = DrawWriterEpoch();
  cell_admission_owner_ = std::make_unique<KernelCellAdmissionOwner>(
      std::min(config_.request_replay_capacity, config_.cell_admission_claim_capacity), clock_,
      [this](std::span<JournalRecord> records) { post_journal_records(records); },
      config_.cell_admission_intervention_validator,
      [this](const CellAdmissionClaimDTO& claim, const CellAdmissionClaimReleaseDTO& release) {
        if (claim.intent.claim_kind == CellAdmissionClaimKindDTO::kManualOperation) {
          return validate_manual_operation_settlement(claim, release);
        }
        return config_.cell_admission_settlement_validator
                   ? config_.cell_admission_settlement_validator(claim, release)
                   : reject<void>(ErrorReason::settlement_owner_reader_unavailable);
      },
      config_.manager_liveness_required_set,
      [this](const ProgramNodeAdmissionEvidenceDTO& evidence) {
        return validate_program_node_claim(evidence);
      },
      [this](std::shared_ptr<IIoSignalService>* affected_service) {
        std::lock_guard state_lock(state_mutex_);
        return retire_program_blackboard_source_locked(affected_service);
      });
  refresh_execution_claims();  // construction is single-threaded; no reader yet

  try {
    for (const auto& registration : registrations_) {
      if (std::any_of(engine_subscriptions_.begin(), engine_subscriptions_.end(),
                      [&](const EngineSubscription& item) {
                        return item.engine == registration.engine;
                      })) {
        continue;
      }
      auto* engine = registration.engine;
      auto component_id = registration.binding.value().controllable_component_id.value();
      if (next_engine_subscription_id_ == std::numeric_limits<std::uint64_t>::max())
        throw TypedError(MakeError(ErrorCode::kInternalError,
                                   ErrorReason::engine_subscription_identity_exhausted));
      const auto sequence_id = next_engine_subscription_id_++;
      auto ingress = engine_event_ingress_;
      const auto handle = engine->subscribe_events(
          [ingress = std::move(ingress), engine, sequence_id](const KernelEvent& event) {
            auto entered = ingress->Enter();
            if (auto* owner = entered.owner()) owner->on_engine_event(engine, sequence_id, event);
          });
      engine_subscriptions_.push_back(EngineSubscription{engine, handle, sequence_id, std::move(component_id)});
    }
    for (auto& registration : registrations_) {
      const auto subscription = std::find_if(
          engine_subscriptions_.begin(), engine_subscriptions_.end(),
          [&](const EngineSubscription& value) { return value.engine == registration.engine; });
      registration.engine_subscription_id = subscription->sequence_id;
      registration.speculation = subscription->speculation;
    }
    // Opening is the final construction step. A callback captured while the
    // constructor was still assembling subscriptions observes closed ingress
    // rather than a partially constructed Kernel.
    engine_event_ingress_->Open(*this);
  } catch (...) {
    for (const auto& subscription : engine_subscriptions_) {
      subscription.engine->unsubscribe_events(subscription.handle);
    }
    engine_subscriptions_.clear();
    throw;
  }
}

void ResourceAddressedExecutionKernel::SetPlanningPool(
    std::shared_ptr<IPlanningPool> pool) noexcept {
  planning_pool_.store(std::move(pool), std::memory_order_release);
}

ResourceAddressedExecutionKernel::~ResourceAddressedExecutionKernel() {
  Close();
  // Only now may the drained lanes themselves be destroyed. Nothing can reach
  // them afterwards, so a lane cannot post to the journal writer.
  operation_control_executor_.reset();
  stop_control_executor_.reset();
  stop_stage_attempt_executor_.reset();
  recovery_assessment_publisher_.reset();
  journal_writer_.reset();
}

void ResourceAddressedExecutionKernel::Close() noexcept {
  // OD-589 (c): the teardown, once, before destruction; the owner that seals
  // the journal calls it first, the destructor otherwise.
  if (std::exchange(closed_, true)) return;
  // Engine callbacks are the outermost asynchronous ingress. Closing the
  // guard first prevents a callback already copied by a publisher from
  // acquiring the Kernel. Unsubscribe removes future snapshots, and Drain
  // waits for callbacks that entered before Close while all state and worker
  // lanes they may reach are still alive and open.
  // Closing it also turns a planning-pool Prepare that starts later into a
  // no-op (OD-418 (1)); Drain below waits for one already running.
  engine_event_ingress_->Close();
  planning_pool_.store(nullptr, std::memory_order_release);
  for (const auto& subscription : engine_subscriptions_) {
    subscription.engine->unsubscribe_events(subscription.handle);
  }
  engine_subscriptions_.clear();
  engine_event_ingress_->Drain();
  // Its only outside calls read an engine's stored assessment, so it ends.
  recovery_assessment_publisher_->Close();
  std::vector<ErrorDTO> rule_retire_failures;
  {
    std::lock_guard state_lock(state_mutex_);
    if (program_cycle_claim_run_)
      retire_program_io_watches_locked(program_cycle_claim_run_->program_run_id);
    rule_retire_failures = retire_all_io_rules_locked();
    static_cast<void>(retire_program_blackboard_source_locked());
  }
  for (const auto& failure : rule_retire_failures) {
    (void)std::fprintf(stderr, "manyforge_fault code=%.*s error=%s reason=%s\n",
                       static_cast<int>(error_codes::kIoRuleTeardownRetireFailed.size()),
                       error_codes::kIoRuleTeardownRetireFailed.data(), failure.code.c_str(),
                       failure.reason ? link::EnumNameErrorReason(*failure.reason) : "-");
  }

  // With participant events drained, each lane can close its own ingress and
  // settle all causally accepted work before its worker object is retired.
  if (operation_control_executor_ != nullptr) {
    operation_control_executor_->CloseIngress();
    WaitForDrain("kernel.operation_control_executor", std::chrono::seconds(5),
                 [&](std::chrono::nanoseconds bound) {
                   return operation_control_executor_->DrainFor(bound);
                 });
  }
  if (stop_stage_attempt_executor_ != nullptr) {
    stop_stage_attempt_executor_->CloseIngress();
    WaitForDrain("kernel.stop_stage_attempt_executor", std::chrono::seconds(5),
                 [&](std::chrono::nanoseconds bound) {
                   return stop_stage_attempt_executor_->DrainFor(bound);
                 });
  }
  if (stop_control_executor_ != nullptr) {
    // Attempt completion callbacks remain allowed to rearm/publish their
    // owning StopControl slot until every isolated provider call has drained.
    // Drain those causal wakeups before closing StopControl ingress.
    WaitForDrain("kernel.stop_control_executor", std::chrono::seconds(5),
                 [&](std::chrono::nanoseconds bound) {
                   return stop_control_executor_->DrainFor(bound);
                 });
    stop_control_executor_->CloseIngress();
  }
  if (journal_writer_ != nullptr) {
    // Every record posted by the drained lanes is written here, while the
    // journal, clock, scheduler and every participant engine are still alive.
    journal_writer_->Close();
    journal_writer_->ReportQueuedAtDrain();
    WaitForDrain("kernel.journal_writer", std::chrono::seconds(5),
                 [&](std::chrono::nanoseconds bound) {
                   return journal_writer_->DrainFor(bound);
                 });
    journal_writer_->ReportShutdown();
  }
}

}  // namespace manyforge::core
