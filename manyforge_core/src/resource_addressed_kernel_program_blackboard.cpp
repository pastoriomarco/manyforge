#include <manyforge_core/types/program_binding.hpp>

#include "resource_addressed_execution_kernel_internal.hpp"

namespace manyforge::core {
namespace {

ErrorDTO bb_error(const ErrorReason reason, const bool malformed = false) {
  return MakeError(malformed ? ErrorCode::kInvalidRequest : ErrorCode::kStaleGeneration, reason);
}

// The same Runner names a cycle the Manager liveness heartbeat has not yet
// delivered to this Kernel (e.g. the between-Runs baseline right after the
// Runner journals its new Idle cycle). Not admitted and retryable: the
// Runner's bounded not-ready retry resends it once the cycle is observed.
// An older or equal generation, or another Runner epoch, stays stale.
ErrorDTO bb_cycle_not_observed() {
  return MakeError("bb_source_not_ready", ErrorReason::program_bb_cycle_not_observed);
}

bool cycle_not_yet_observed(const IoProgramBlackboardScopeDTO& scope,
                            const ProgramCycleStatusDTO& cycle) {
  return scope.cycle_generation > cycle.cycle_generation;
}

bool cycle_matches(const IoProgramBlackboardScopeDTO& scope, const ProgramCycleStatusDTO& cycle) {
  return scope.cycle_generation == cycle.cycle_generation &&
         scope.program_run_id == cycle.program_run_id &&
         scope.claim_generation == cycle.cycle_claim_generation;
}

bool context_valid(const AppliedProgramBlackboardContextDTO& context) {
  if (context.program_revision.empty() || context.program_binding_id.empty() ||
      context.retained_bundle_id.empty() || context.graph_revision.empty() ||
      !context.active_publication_generation.nonzero() ||
      context.active_publication_generation.value() > kMaximumKernelJsonInteger ||
      !context.program_binding || !context.blackboard_key_declarations || !context.io_conditions ||
      context.maximum_value_bytes == 0U)
    return false;
  const auto& binding = *context.program_binding;
  if (binding.program_binding_id != context.program_binding_id ||
      binding.program_revision != context.program_revision ||
      binding.retained_bundle_id != context.retained_bundle_id ||
      binding.graph_revision != context.graph_revision)
    return false;
  const auto& declarations = *context.blackboard_key_declarations;
  std::string previous;
  std::size_t name_bytes = 0U;
  for (const auto& key : context.required_keys) {
    if (key.name.empty() || key.name.find('\0') != std::string::npos ||
        (!previous.empty() && previous >= key.name) ||
        key.name.size() > context.maximum_value_bytes - name_bytes)
      return false;
    name_bytes += key.name.size();
    previous = key.name;
    const auto declaration = std::find_if(declarations.begin(), declarations.end(),
                                          [&](const auto& row) { return row.name == key.name; });
    if (declaration == declarations.end() ||
        DeclaredBlackboardValueKind(declaration->declared_type) != key.value_kind)
      return false;
  }
  for (const auto& key : context.io_conditions->referenced_program_blackboard_keys) {
    const auto installed =
        std::lower_bound(context.required_keys.begin(), context.required_keys.end(), key.name,
                         [](const auto& row, const auto& name) { return row.name < name; });
    if (installed == context.required_keys.end() || *installed != key) return false;
  }
  return true;
}

bool same_context(const AppliedProgramBlackboardContextDTO& left,
                  const AppliedProgramBlackboardContextDTO& right) {
  return left.active_publication_generation == right.active_publication_generation &&
         left.program_revision == right.program_revision &&
         left.program_binding_id == right.program_binding_id &&
         left.retained_bundle_id == right.retained_bundle_id &&
         left.graph_revision == right.graph_revision &&
         *left.program_binding == *right.program_binding &&
         *left.blackboard_key_declarations == *right.blackboard_key_declarations &&
         left.required_keys == right.required_keys &&
         left.maximum_value_bytes == right.maximum_value_bytes;
}

// The keys a value source serves (OD-650 (4a)): the Applied Program's
// required keys (the host's rules read them) and every other key the source's
// baseline publishes, each a declared Program key of its declared kind (the
// keys a run's `confirm_at_blend` decisions and waits read; the engine owns
// that set). Nullopt when a published key is not such a key, or is in the
// host's own `interrupt_state.*` namespace (the rules' states, which the
// validation view lists but no value source carries, OD-510 (9)). The
// baseline must still carry every required key (the snapshot's union
// check). The
// declarations are the Program's validation view, sorted by key and unique
// (program_contract.cpp with_system_key_declarations): each extra key is
// found by binary search, O(extras x log declarations), memory only.
std::optional<std::vector<IoBlackboardKeyDescriptorDTO>> served_keys(
    const AppliedProgramBlackboardContextDTO& context,
    const IoProgramBlackboardPublicationDTO& baseline) {
  std::vector<IoBlackboardKeyDescriptorDTO> keys = context.required_keys;
  const auto& declarations = *context.blackboard_key_declarations;
  for (const auto& row : baseline.values) {
    const auto required =
        std::lower_bound(context.required_keys.begin(), context.required_keys.end(), row.name,
                         [](const auto& key, const auto& name) { return key.name < name; });
    if (required != context.required_keys.end() && required->name == row.name) continue;
    if (row.name == "interrupt_state" || row.name.starts_with("interrupt_state."))
      return std::nullopt;
    const auto declaration =
        std::lower_bound(declarations.begin(), declarations.end(), row.name,
                         [](const auto& key, const auto& name) { return key.name < name; });
    if (declaration == declarations.end() || declaration->name != row.name ||
        DeclaredBlackboardValueKind(declaration->declared_type) != row.value_kind)
      return std::nullopt;
    keys.push_back({row.name, row.value_kind});
  }
  std::sort(keys.begin(), keys.end(),
            [](const auto& left, const auto& right) { return left.name < right.name; });
  return keys;
}

IoSourceIncarnation source_incarnation(const IoProgramBlackboardScopeDTO& scope) {
  using content_identity::CanonicalValue;
  const CanonicalValue identity(CanonicalValue::Object{
      {"publication", CanonicalValue(std::to_string(scope.active_publication_generation.value()))},
      {"binding", CanonicalValue(scope.program_binding_id.value())},
      {"cycle", CanonicalValue(std::to_string(scope.cycle_generation))},
      {"claim", scope.claim_generation
                    ? CanonicalValue(std::to_string(scope.claim_generation->value()))
                    : CanonicalValue(nullptr)},
      {"run", scope.program_run_id
                  ? CanonicalValue(std::to_string(scope.program_run_id->value()))
                  : CanonicalValue(nullptr)}});
  return IoSourceIncarnation(
      content_identity::framed_sha256("program-blackboard-source", "1.0", identity));
}

}  // namespace

std::shared_ptr<const AppliedProgramBlackboardContextDTO>
ResourceAddressedExecutionKernel::applied_program_blackboard_context() const {
  std::lock_guard state_lock(state_mutex_);
  return applied_program_blackboard_context_;
}

Result<void> ResourceAddressedExecutionKernel::retire_program_blackboard_source_locked(
    std::shared_ptr<IIoSignalService>* actual_retired_service) {
  if (!program_blackboard_source_ || program_blackboard_source_retired_) return Result<void>::Ok();
  if (!io_signal_service_) return Result<void>::Err(bb_error(ErrorReason::program_bb_service_missing));
  // Notification only: actual source unavailability is set before the service's
  // potentially failing history append. The caller wakes it after all locks.
  if (actual_retired_service) *actual_retired_service = io_signal_service_;
  const auto retired =
      io_signal_service_->RetireProgramBlackboardSource(*program_blackboard_source_);
  if (!retired.ok()) return retired;
  program_blackboard_source_retired_ = true;
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::reconcile_program_blackboard_cycle_locked(
    const std::optional<ProgramCycleStatusDTO>& cycle,
    std::shared_ptr<IIoSignalService>* actual_retired_service) {
  if (program_blackboard_source_) {
    const auto& prior = program_blackboard_source_->scope;
    // A healthy same-owner Reset/new Run keeps its accepted value store until
    // the actual replacement baseline commits atomically. Readiness is not a
    // fabricated source frame or a permission for new-Run dispatch to use it.
    // A closed (not current) cycle alone is not a teardown: the Manager closes
    // readiness before every Run end and Reset step. Actual Runner contact
    // loss and Manager liveness loss retire through their own paths.
    if (!cycle || !applied_program_blackboard_context_ ||
        prior.program_binding_id != applied_program_blackboard_context_->program_binding_id ||
        prior.active_publication_generation !=
            applied_program_blackboard_context_->active_publication_generation)
      return retire_program_blackboard_source_locked(actual_retired_service);
  }
  return Result<void>::Ok();
}

bool ResourceAddressedExecutionKernel::program_blackboard_source_matches_operation_locked(
    const ActiveOperation& operation) const {
  std::optional<ProgramRunNumber> expected_run;
  const bool captured_node = std::any_of(operation.intent.participants.begin(),
      operation.intent.participants.end(), [](const auto& participant) {
        return participant.execution_scope.has_value();
      });
  // Manual work has no run. Only admitted captured-node/held-intervention
  // facts establish one.
  if (captured_node) expected_run = operation.state.program_run_id;
  if (operation.manual_handover) expected_run = operation.manual_handover->capture.program_run_id;
  const auto parent_claim = manual_operation_claim_ &&
          manual_operation_claim_->intent.owner_transaction_id ==
              CellAdmissionOwnerTransactionId(operation.state.operation_id)
      ? parent_program_cycle_claim(manual_operation_claim_->intent) : std::nullopt;
  if (!expected_run && parent_claim) {
    if (!program_cycle_claim_run_ || program_cycle_claim_run_->claim_generation != *parent_claim)
      return false;
    expected_run = program_cycle_claim_run_->program_run_id;
  }
  if (!expected_run) return true;  // Truly no Run may observe retained factual values.
  // While the Runner cannot be heard its values count as unavailable.
  if (program_runner_loss_ || !program_cycle_claim_run_ || !program_cycle_claim_run_->capture ||
      program_cycle_claim_run_->program_run_id != expected_run ||
      !program_blackboard_source_ || program_blackboard_source_retired_ ||
      !applied_program_blackboard_context_)
    return false;
  const auto& held = *program_cycle_claim_run_;
  if (operation.manual_handover &&
      operation.manual_handover->capture.claim_generation != held.claim_generation)
    return false;
  const auto& source = program_blackboard_source_->scope;
  return source.program_run_id == expected_run && source.claim_generation == held.claim_generation &&
      source.program_binding_id == held.capture->program_binding_id &&
      source.active_publication_generation ==
          applied_program_blackboard_context_->active_publication_generation;
}

bool ResourceAddressedExecutionKernel::program_blackboard_scope_current_locked(
    const IoProgramBlackboardScopeDTO& scope, const ProgramCycleStatusDTO& cycle,
    const AppliedProgramBlackboardContextDTO& context) const {
  return context.program_binding &&
         program_blackboard_scope_current_locked(scope, cycle,
                                                 context.active_publication_generation,
                                                 *context.program_binding);
}

bool ResourceAddressedExecutionKernel::program_blackboard_scope_current_locked(
    const IoProgramBlackboardScopeDTO& scope, const ProgramCycleStatusDTO& cycle,
    ActiveBundlePublicationGeneration expected_publication,
    const ProgramBindingDTO& actual_binding) const {
  if (scope.program_binding_id != actual_binding.program_binding_id ||
      scope.active_publication_generation != expected_publication ||
      scope.cycle_generation != cycle.cycle_generation)
    return false;
  const bool idle_predecessor = cycle.state == ProgramCycleStateDTO::kIdleAfterReset &&
                                !cycle.program_run_id && !cycle.cycle_claim_generation &&
                                !cycle.terminal_or_settlement_reference;
  if (program_cycle_claim_run_) {
    const auto& held = *program_cycle_claim_run_;
    const auto& capture = held.capture;
    if (!scope.program_run_id || !scope.claim_generation || !capture || !capture->binding ||
        held.program_run_id != *scope.program_run_id ||
        held.claim_generation != *scope.claim_generation ||
        capture->program_run_id != *scope.program_run_id ||
        capture->claim_generation != *scope.claim_generation ||
        capture->program_binding_id != actual_binding.program_binding_id ||
        capture->program_revision != actual_binding.program_revision ||
        capture->retained_bundle_id != actual_binding.retained_bundle_id ||
        capture->graph_revision != actual_binding.graph_revision)
      return false;
    // K-6, as the claim admission reads it (kernel_cell_admission_owner.cpp
    // `MatchingStartingProgramCycleLocked`): `starting` names its run only
    // after the claim; until then the run number is the cycle generation.
    const bool starting_without_claim =
        cycle.state == ProgramCycleStateDTO::kStarting &&
        cycle.program_run_id.value_or(ProgramRunNumber(cycle.cycle_generation)) == *scope.program_run_id &&
        !cycle.cycle_claim_generation;
    return cycle_matches(scope, cycle) || idle_predecessor || starting_without_claim;
  }
  if (scope.program_run_id) {
    // Finishing a Run never retires its accepted value-store occurrence. The
    // already installed exact source remains factual while Manager catches up;
    // this receipt cannot authorize a new Run or create a fresh source.
    const bool retained = program_blackboard_source_ && !program_blackboard_source_retired_ &&
                          program_blackboard_source_->scope == scope;
    return (retained && (cycle_matches(scope, cycle) || idle_predecessor)) ||
           (cycle.state == ProgramCycleStateDTO::kTerminalAwaitingReset &&
            cycle_matches(scope, cycle));
  }
  if (program_blackboard_source_ && !program_blackboard_source_retired_ &&
      program_blackboard_source_->scope.program_run_id &&
      program_blackboard_source_->scope.cycle_generation == scope.cycle_generation)
    return false;  // A lagging Idle projection cannot resurrect the predecessor source.
  return cycle_matches(scope, cycle);
}

Result<void> ResourceAddressedExecutionKernel::ValidatePendingProgramBlackboardScope(
    const IoProgramBlackboardScopeDTO& scope, const ProgramBindingDTO& candidate,
    ActiveBundlePublicationGeneration publication,
    const std::shared_ptr<IIoSignalService>& expected_service) {
  if (!publication.nonzero() || publication.value() > kMaximumKernelJsonInteger ||
      candidate.program_binding_id.empty() ||
      candidate.program_revision.empty() || candidate.retained_bundle_id.empty() ||
      candidate.graph_revision.empty() ||
      scope.program_run_id.has_value() != scope.claim_generation.has_value() ||
      (scope.program_run_id && !scope.program_run_id->nonzero()) ||
      (scope.claim_generation && !scope.claim_generation->nonzero()))
    return Result<void>::Err(bb_error(ErrorReason::program_bb_scope_stale));
  std::lock_guard submission_lock(submission_mutex_);
  std::lock_guard admission_lock(admission_lock_);
  // A matching pending Apply fence is an observation, never a source grant.
  // Real installation/publication still require the existing fence to clear.
  auto owner = cell_admission_owner_->AcquireProgramBlackboardAdmission();
  if (!owner.ok()) return Result<void>::Err(owner.error());
  std::lock_guard state_lock(state_mutex_);
  const bool staged_service = staged_global_io_rule_catalog_ &&
      staged_global_io_rule_catalog_->catalog &&
      staged_global_io_rule_catalog_->service == expected_service &&
      staged_global_io_rule_catalog_->context ==
          IoRuleAppliedContextDTO{publication,
                                  candidate.retained_bundle_id, candidate.graph_revision} &&
      staged_global_io_rule_catalog_->catalog->program_binding_id == candidate.program_binding_id;
  if (!expected_service || (io_signal_service_ != expected_service && !staged_service) ||
      owner.value().retained_bundle_id() != candidate.retained_bundle_id ||
      stop_retained_bundle_id_ != candidate.retained_bundle_id ||
      stop_graph_revision_ != candidate.graph_revision)
    return Result<void>::Err(bb_error(ErrorReason::program_bb_scope_stale));
  if (!program_blackboard_scope_current_locked(scope, owner.value().cycle(), publication,
                                               candidate))
    return Result<void>::Err(
        scope.program_binding_id == candidate.program_binding_id &&
                scope.active_publication_generation == publication &&
                cycle_not_yet_observed(scope, owner.value().cycle())
            ? bb_cycle_not_observed()
            : bb_error(ErrorReason::program_bb_scope_stale));
  return Result<void>::Ok();
}

bool ResourceAddressedExecutionKernel::program_blackboard_source_ready(
    const std::uint64_t cycle_generation) const {
  // The two not-ready reasons the Kernel gives (`program_bb_cycle_status_closed`,
  // `program_bb_cycle_not_observed`) both end here; the guard is released at
  // once and nothing is admitted.
  const auto owner = cell_admission_owner_->AcquireProgramBlackboardAdmission();
  return owner.ok() && owner.value().cycle().cycle_generation >= cycle_generation;
}

Result<void> ResourceAddressedExecutionKernel::InstallAppliedProgramBlackboardContext(
    AppliedProgramBlackboardContextDTO context,
    const std::shared_ptr<IIoSignalService>& expected_service) {
  if (!context_valid(context))
    return Result<void>::Err(bb_error(ErrorReason::program_bb_context_invalid, true));
  auto immutable = std::make_shared<const AppliedProgramBlackboardContextDTO>(std::move(context));
  std::lock_guard submission_lock(submission_mutex_);
  std::lock_guard admission_lock(admission_lock_);
  if (!config_.operation_admission_gate ||
      config_.operation_admission_gate->has_held_configuration_fences())
    return Result<void>::Err(bb_error(ErrorReason::program_bb_apply_fence_held));
  // Owner -> Kernel state is the existing validator order. The guard retains
  // actual health through commit; no journal/host I/O or Stop dispatch occurs.
  auto owner = cell_admission_owner_->AcquireProgramBlackboardAdmission();
  if (!owner.ok()) return Result<void>::Err(owner.error());
  std::lock_guard state_lock(state_mutex_);
  if (owner.value().retained_bundle_id() != immutable->retained_bundle_id || !expected_service ||
      io_signal_service_ != expected_service ||
      stop_retained_bundle_id_ != immutable->retained_bundle_id ||
      stop_graph_revision_ != immutable->graph_revision)
    return Result<void>::Err(bb_error(ErrorReason::program_bb_context_stale));
  if (applied_program_blackboard_context_) {
    const auto& current = *applied_program_blackboard_context_;
    if (immutable->active_publication_generation < current.active_publication_generation)
      return Result<void>::Err(bb_error(ErrorReason::program_bb_context_stale));
    if (immutable->active_publication_generation == current.active_publication_generation) {
      if (!same_context(*immutable, current))
        return Result<void>::Err(bb_error(ErrorReason::program_bb_context_conflict, true));
      return Result<void>::Ok();  // Repeated same actual publication notice is inert.
    }
  }
  const auto retired = retire_program_blackboard_source_locked();
  if (!retired.ok()) return retired;
  applied_program_blackboard_context_ = std::move(immutable);
  return Result<void>::Ok();
}

Result<IoProgramBlackboardAcknowledgementDTO>
ResourceAddressedExecutionKernel::PublishProgramBlackboard(
    const IoProgramBlackboardPublicationDTO& publication) {
  auto admitted = admit_program_blackboard_frame(publication);
  // BBK-1: this frame's own evaluation (trip, Stop, release) runs before its
  // ACK, as for set_rule_active; an evaluation failure surfaces on the host's
  // next ProcessIoRuleEvidence.
  if (admitted.ok()) (void)ProcessIoRuleEvidence();
  return admitted;
}

Result<IoProgramBlackboardAcknowledgementDTO>
ResourceAddressedExecutionKernel::admit_program_blackboard_frame(
    const IoProgramBlackboardPublicationDTO& publication) {
  using Reply = Result<IoProgramBlackboardAcknowledgementDTO>;
  const auto trusted_received_at_ns = clock_.now();
  std::lock_guard submission_lock(submission_mutex_);
  std::lock_guard admission_lock(admission_lock_);
  if (!config_.operation_admission_gate ||
      config_.operation_admission_gate->has_held_configuration_fences())
    return Reply::Err(bb_error(ErrorReason::program_bb_apply_fence_held));
  auto owner = cell_admission_owner_->AcquireProgramBlackboardAdmission();
  if (!owner.ok()) {
    // The Manager's brief transition close: not admitted, retried by the
    // Runner within its existing budget once readiness is current again.
    if (HasReason(owner.error(), ErrorReason::program_bb_cycle_status_closed))
      return Reply::Err(
          MakeError("bb_source_not_ready", ErrorReason::program_bb_cycle_status_closed));
    // An update or loss declaration refused while the Runner cannot be heard
    // loses its source at once; the sender gets the typed loss proof its
    // declaration waits for.
    if (publication.kind != IoBlackboardPublicationKind::kBaseline) {
      std::lock_guard state_lock(state_mutex_);
      if (program_runner_loss_ && program_blackboard_source_ &&
          program_blackboard_source_->scope == publication.scope) {
        const auto retired = retire_program_blackboard_source_locked();
        if (!retired.ok()) return Reply::Err(retired.error());
        return Reply::Err(bb_error(ErrorReason::program_bb_source_lost));
      }
    }
    return Reply::Err(owner.error());
  }
  std::lock_guard state_lock(state_mutex_);
  const auto& context = applied_program_blackboard_context_;
  if (!context || !io_signal_service_ ||
      owner.value().retained_bundle_id() != context->retained_bundle_id ||
      stop_retained_bundle_id_ != context->retained_bundle_id ||
      stop_graph_revision_ != context->graph_revision)
    return Reply::Err(bb_error(ErrorReason::program_bb_source_not_installed));
  const auto& scope = publication.scope;
  const bool current =
      scope.program_binding_id == context->program_binding_id &&
      scope.active_publication_generation == context->active_publication_generation &&
      program_blackboard_scope_current_locked(scope, owner.value().cycle(), *context);
  if (!current) {
    if (program_blackboard_source_ && !program_blackboard_source_retired_ &&
        program_blackboard_scope_current_locked(program_blackboard_source_->scope,
                                                owner.value().cycle(), *context) &&
        program_blackboard_source_->scope.active_publication_generation ==
            context->active_publication_generation) {
      const auto known = io_signal_service_->WasProgramBlackboardScopeRetired(scope);
      if (!known.ok()) return Reply::Err(known.error());
      if (known.value()) {
        const auto& actual = *program_blackboard_source_;
        return Reply::Ok({actual.scope.program_binding_id,
                          actual.scope.cycle_generation, actual.scope.program_run_id,
                          actual.incarnation, std::nullopt,
                          actual.scope.active_publication_generation,
                          IoProgramBlackboardAcknowledgementStatus::kSuperseded});
      }
    }
    if (scope.program_binding_id == context->program_binding_id &&
        scope.active_publication_generation == context->active_publication_generation &&
        cycle_not_yet_observed(scope, owner.value().cycle()))
      return Reply::Err(bb_cycle_not_observed());
    return Reply::Err(bb_error(ErrorReason::program_bb_scope_stale));
  }
  auto received = publication;
  // Capture at this trusted receiver entry, before a blocked admission/drain
  // can restamp an old frame. External/device timestamps never grant freshness.
  received.trusted_received_at_ns = trusted_received_at_ns;
  if (!program_blackboard_source_ || program_blackboard_source_retired_ ||
      program_blackboard_source_->scope != scope) {
    if (publication.kind != IoBlackboardPublicationKind::kBaseline) {
      // An update to this exact retired source gets the typed loss proof.
      if (program_blackboard_source_ && program_blackboard_source_->scope == scope)
        return Reply::Err(bb_error(ErrorReason::program_bb_source_lost));
      return Reply::Err(bb_error(ErrorReason::program_bb_baseline_required, true));
    }
    auto keys = served_keys(*context, received);
    if (!keys) return Reply::Err(bb_error(ErrorReason::program_bb_key_union_mismatch, true));
    IoProgramBlackboardSourceBindingDTO binding{scope, InterruptSourceId("program.blackboard"),
                                                source_incarnation(scope), std::move(*keys),
                                                context->maximum_value_bytes};
    const auto accepted = io_signal_service_->PublishProgramBlackboardBaseline(binding,
        program_blackboard_source_ ? std::optional(program_blackboard_source_->incarnation)
                                   : std::nullopt, received);
    if (!accepted.ok()) return accepted;
    // The service owns one validated source/snapshot/registration commit. An
    // invalid replacement never retires the previous factual value store.
    program_blackboard_source_ = std::move(binding);
    program_blackboard_source_retired_ = false;
    return accepted;
  }
  return io_signal_service_->PublishProgramBlackboard(received);
}

}  // namespace manyforge::core
