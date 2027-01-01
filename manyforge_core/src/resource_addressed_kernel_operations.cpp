#include "resource_addressed_execution_kernel_internal.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>

#include <atomic>

namespace manyforge::core {
namespace {

/// OD-72: the process-wide order of accepted speed values. Allocated under
/// the Kernel state lock together with the value it orders (a setting write,
/// an operation's scale, a motion's seed), so a later allocation is always
/// the later value; process-wide because a retained participant outlives a
/// Kernel. Starts at 1: 0 is "unordered".
[[nodiscard]] std::uint64_t next_runtime_scale_value_sequence() noexcept {
  static std::atomic<std::uint64_t> last{0U};
  return last.fetch_add(1U, std::memory_order_relaxed) + 1U;
}

/// Writes the seed read in the inserting section into a motion request built
/// with a placeholder.
void reseed_runtime_scale(std::optional<ExecuteRequestDTO>& request, const double scale,
                          const std::uint64_t value_sequence) {
  if (!request.has_value() || !request->initial_runtime_scale.has_value()) return;
  request->initial_runtime_scale->requested_scale = scale;
  request->initial_runtime_scale->value_sequence = value_sequence;
}

/// The rule actions a prepared motion carries: one per interrupt scope of its
/// request, from the policies admitted with it. Used by the ordinary start
/// and a take-over's replacement alike.
[[nodiscard]] Result<void> add_interrupt_scope_actions(
    ResolvedPreparedMotionExecutionRequestDTO& request,
    const std::vector<IoMotionRulePolicyBindingDTO>& policies) {
  for (const auto& scope : request.execution_request.motion_interrupt_scopes) {
    const auto policy = std::find_if(policies.begin(), policies.end(), [&](const auto& value) {
      return value.policy_id.value() == scope.policy_id;
    });
    if (policy == policies.end() || !policy->semantics)
      return reject<void>(ErrorReason::motion_interrupt_action_not_admitted, ErrorCode::kInvalidRequest);
    request.interrupt_scope_actions.push_back(
        {MotionInterruptScopeId(scope.scope_id), policy->semantics->preemption_action,
         policy->stop_entry_stage_id, policy->success_through_stage_id});
  }
  return Result<void>::Ok();
}

}  // namespace

Result<ResourceAddressedExecutionKernel::RuntimeScaleControlResolution>
ResourceAddressedExecutionKernel::resolve_runtime_scale_control_target_locked(
    const RuntimeScaleControlSelectorDTO& selector) const {
  if (selector.program_binding_id.empty() || selector.component_id.empty() ||
      selector.command_target_id.empty()) {
    return reject<RuntimeScaleControlResolution>(ErrorReason::runtime_scale_control_selector_invalid, ErrorCode::kInvalidRequest);
  }

  std::optional<RuntimeScaleControlResolution> selected;
  bool target_found = false;
  bool not_listening = false;
  // A lane that cannot scale is an unqualified route; a capable lane whose
  // controller is not listening right now refuses with its own reason.
  const auto mechanism_skips = [&](const RuntimeParticipantExecutionRegistration& registration) {
    const auto availability = runtime_scale_availability_of(registration.engine);
    if (availability == RuntimeScaleMechanismAvailability::kControllerNotListening)
      not_listening = true;
    return availability != RuntimeScaleMechanismAvailability::kAvailable;
  };
  for (const auto& registration : registrations_) {
    const auto& binding = registration.binding.value();
    if (binding.program_binding_id != selector.program_binding_id ||
        binding.controllable_component_id != selector.component_id ||
        binding.command_target_id != selector.command_target_id) {
      continue;
    }
    target_found = true;
    // The persistent operator setting belongs to the motion binding. A
    // qualified operation-scale capability authorizes a command to an already
    // addressed operation; it does not introduce another setting/authority.
    if (binding.capability_id.value() != "execution.trajectory.execute" ||
        !binding.control_path.has_value() ||
        !binding.control_path->runtime_scale_qualification.has_value() ||
        mechanism_skips(registration)) {
      continue;
    }
    const auto& control = *binding.control_path;
    const auto& qualification = *control.runtime_scale_qualification;
    RuntimeScaleControlResolution candidate{selector,
                                            control.control_domain_id,
                                            control.control_domain_revision,
                                            control.control_binding_id,
                                            control.control_binding_revision,
                                            qualification.scaling_domain_id,
                                            control.active_control_configuration_id,
                                            control.active_control_configuration_generation};
    if (selected.has_value() && *selected != candidate) {
      return reject<RuntimeScaleControlResolution>(ErrorReason::runtime_scale_control_scope_ambiguous, ErrorCode::kInvalidStateTransition);
    }
    selected = std::move(candidate);
  }
  // Managed runtimes retain physical registrations independently of any
  // authored Program. Resolve a captured Program role through its immutable
  // binding to that same physical target instead of installing aliases for
  // every saved Program in the execution host.
  if (!selected.has_value() && program_cycle_claim_run_ && program_cycle_claim_run_->capture &&
      program_cycle_claim_run_->capture->binding &&
      program_cycle_claim_run_->capture->program_binding_id == selector.program_binding_id) {
    const auto& capture = *program_cycle_claim_run_->capture;
    const auto target =
        std::find_if(capture.binding->target_bindings.begin(),
                     capture.binding->target_bindings.end(), [&](const auto& binding) {
                       return binding.target.component_id == selector.component_id &&
                              binding.target.command_target_id == selector.command_target_id;
                     });
    if (target != capture.binding->target_bindings.end()) {
      target_found = true;
      for (const auto& registration : registrations_) {
        const auto& binding = registration.binding.value();
        if (binding.controllable_component_id != target->target.component_id ||
            binding.command_target_id != target->target.command_target_id ||
            binding.capability_id.value() != "execution.trajectory.execute" ||
            !binding.control_path || !binding.control_path->runtime_scale_qualification ||
            mechanism_skips(registration))
          continue;
        const auto& control = *binding.control_path;
        const auto& qualification = *control.runtime_scale_qualification;
        RuntimeScaleControlResolution candidate{selector,
                                                control.control_domain_id,
                                                control.control_domain_revision,
                                                control.control_binding_id,
                                                control.control_binding_revision,
                                                qualification.scaling_domain_id,
                                                control.active_control_configuration_id,
                                                control.active_control_configuration_generation};
        if (selected && *selected != candidate) {
          return reject<RuntimeScaleControlResolution>(ErrorReason::runtime_scale_control_scope_ambiguous, ErrorCode::kInvalidStateTransition);
        }
        selected = std::move(candidate);
      }
    }
  }
  if (!selected.has_value() && not_listening) {
    return reject<RuntimeScaleControlResolution>(ErrorReason::runtime_scale_controller_not_listening,
                                  ErrorCode::kUnsupportedCapability);
  }
  if (!selected.has_value()) {
    return reject<RuntimeScaleControlResolution>(
        target_found ? ErrorReason::runtime_scale_control_unsupported
                     : ErrorReason::runtime_scale_control_target_missing,
        target_found ? ErrorCode::kUnsupportedCapability : ErrorCode::kMissingReference);
  }
  return Result<RuntimeScaleControlResolution>::Ok(std::move(*selected));
}

Result<ResourceAddressedExecutionKernel::RuntimeScaleControlScope>
ResourceAddressedExecutionKernel::resolve_runtime_scale_control_locked(
    const RuntimeScaleControlSelectorDTO& selector) const {
  RuntimeScaleControlScope scope{selector, {}};
  if (selector.group_targets.empty()) {
    auto member = resolve_runtime_scale_control_target_locked(selector);
    if (!member.ok()) return Result<RuntimeScaleControlScope>::Err(member.error());
    scope.members.push_back(std::move(member.value()));
  } else {
    if (!selector.component_id.empty() || !selector.command_target_id.empty() ||
        selector.group_targets.size() < 2U ||
        selector.group_targets.size() > kMaxOperationParticipants) {
      return reject<RuntimeScaleControlScope>(ErrorReason::runtime_scale_control_selector_invalid, ErrorCode::kInvalidRequest);
    }
    scope.members.reserve(selector.group_targets.size());
    for (const auto& target : selector.group_targets) {
      auto member = resolve_runtime_scale_control_target_locked(
          {selector.program_binding_id, target.component_id, target.command_target_id});
      if (!member.ok()) return Result<RuntimeScaleControlScope>::Err(member.error());
      scope.members.push_back(std::move(member.value()));
    }
    std::sort(scope.members.begin(), scope.members.end(),
              [](const auto& a, const auto& b) { return a.key() < b.key(); });
    if (std::adjacent_find(scope.members.begin(), scope.members.end(),
                           [](const auto& a, const auto& b) { return a.same_control_scope(b); }) !=
        scope.members.end()) {
      return reject<RuntimeScaleControlScope>(ErrorReason::runtime_scale_group_member_duplicate, ErrorCode::kInvalidRequest);
    }
  }
  return Result<RuntimeScaleControlScope>::Ok(std::move(scope));
}

double ResourceAddressedExecutionKernel::runtime_scale_setting_for_binding_locked(
    const RuntimeParticipantBindingDTO& binding) const noexcept {
  if (!binding.control_path.has_value() ||
      !binding.control_path->runtime_scale_qualification.has_value()) {
    return 1.0;
  }
  const auto& control = *binding.control_path;
  const auto& qualification = *control.runtime_scale_qualification;
  const RuntimeScaleControlResolution resolution{
      RuntimeScaleControlSelectorDTO{binding.program_binding_id, binding.controllable_component_id,
                                     binding.command_target_id},
      control.control_domain_id,
      control.control_domain_revision,
      control.control_binding_id,
      control.control_binding_revision,
      qualification.scaling_domain_id,
      control.active_control_configuration_id,
      control.active_control_configuration_generation};
  const auto found =
      std::find_if(runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
                   [&](const RuntimeScaleControlSetting& setting) {
                     return setting.resolution.members.size() == 1U &&
                            setting.resolution.members.front().same_control_scope(resolution);
                   });
  return found == runtime_scale_control_settings_.end() ? 1.0 : found->requested_scale;
}

Result<RuntimeScaleControlStatusDTO> ResourceAddressedExecutionKernel::get_runtime_scale_control(
    const RuntimeScaleControlSelectorDTO& selector) const {
  std::lock_guard state_lock(state_mutex_);
  return runtime_scale_control_locked(selector, false);
}

Result<RuntimeScaleControlStatusDTO>
ResourceAddressedExecutionKernel::present_runtime_scale_control(
    const RuntimeScaleControlSelectorDTO& selector) const {
  std::lock_guard state_lock(state_mutex_);
  return runtime_scale_control_locked(selector, true);
}

Result<RuntimeScaleControlStatusDTO> ResourceAddressedExecutionKernel::runtime_scale_control_locked(
    const RuntimeScaleControlSelectorDTO& selector, const bool present_group) const {
  const auto resolved = resolve_runtime_scale_control_locked(selector);
  if (!resolved.ok()) {
    return Result<RuntimeScaleControlStatusDTO>::Ok(
        RuntimeScaleControlStatusDTO{selector, RuntimeScaleControlGeneration(0U), 1.0, false, true,
                                     std::nullopt,  // control_domain_id
                                     std::nullopt,  // control_domain_revision
                                     std::nullopt,  // control_binding_id
                                     std::nullopt,  // control_binding_revision
                                     std::nullopt,  // scaling_domain_id
                                     std::nullopt,  // active_control_configuration_id
                                     std::nullopt,  // active_control_configuration_generation
                                     std::nullopt,  // active_operation_id
                                     std::nullopt,  // active_operation_revision
                                     std::nullopt,  // active_operation_scale_generation
                                     std::nullopt,  // effective_scale
                                     std::nullopt,  // application_state
                                     resolved.error()});
  }
  const auto& scope = resolved.value();
  const bool group = scope.members.size() > 1U;
  const auto setting =
      std::find_if(runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
                   [&](const RuntimeScaleControlSetting& candidate) {
                     return candidate.resolution.same_control_scope(scope);
                   });
  const auto generation = setting == runtime_scale_control_settings_.end()
                              ? RuntimeScaleControlGeneration(0U)
                              : setting->generation;
  const auto requested_scale =
      setting == runtime_scale_control_settings_.end() ? 1.0 : setting->requested_scale;
  const auto member_effective_scale = [&](const RuntimeScaleControlResolution& member) {
    const auto effective = std::find_if(
        runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
        [&](const RuntimeScaleControlSetting& candidate) {
          return candidate.resolution.members.size() == 1U &&
                 candidate.resolution.members.front().same_control_scope(member);
        });
    return effective == runtime_scale_control_settings_.end() ? 1.0
                                                              : effective->requested_scale;
  };

  const auto matches_scope = [&](const RuntimeParticipantBindingDTO& binding) {
    if (!binding.control_path || !binding.control_path->runtime_scale_qualification) return false;
    const auto& control = *binding.control_path;
    const auto& qualification = *control.runtime_scale_qualification;
    return std::any_of(scope.members.begin(), scope.members.end(), [&](const auto& member) {
      return control.control_domain_id == member.control_domain_id &&
             control.control_domain_revision == member.control_domain_revision &&
             control.control_binding_id == member.control_binding_id &&
             control.control_binding_revision == member.control_binding_revision &&
             qualification.scaling_domain_id == member.scaling_domain_id &&
             control.active_control_configuration_id == member.active_control_configuration_id &&
             control.active_control_configuration_generation ==
                 member.active_control_configuration_generation;
    });
  };
  std::vector<const ActiveOperation*> active;
  for (const auto& [operation_id, operation] : active_operations_) {
    static_cast<void>(operation_id);
    // A move that is only ending normally takes no further speed: the setting
    // is the next motion's, so the control stays open.
    if (operation->ended() || operation->move_ending()) {
      continue;
    }
    bool matches = false;
    for (const auto& participant : operation->participants) {
      const auto& binding = participant.binding.value();
      if (participant.payload_kind != OperationParticipantPayloadKind::kMotion ||
          !binding.control_path.has_value() ||
          !binding.control_path->runtime_scale_qualification.has_value()) {
        continue;
      }
      matches = matches_scope(binding);
      if (matches) {
        break;
      }
    }
    if (!matches) {
      continue;
    }
    active.push_back(operation.get());
  }

  // An ordinary execution group consists of independent operations. Present
  // its one authoritative velocity setting when the selected target belongs
  // to exactly one current multi-motion group. The target set is derived from
  // the sealed Program capture; the browser never invents group membership.
  if (present_group && !group && program_cycle_claim_run_ && program_cycle_claim_run_->capture &&
      !active.empty()) {
    const auto& capture = *program_cycle_claim_run_->capture;
    std::optional<std::uint32_t> selected_node;
    for (const auto* operation : active) {
      for (std::size_t participant_index = 0;
           participant_index < operation->participants.size() &&
           participant_index < operation->intent.participants.size();
           ++participant_index) {
        const auto& participant = operation->participants[participant_index];
        if (participant.binding.value().controllable_component_id != selector.component_id ||
            participant.binding.value().command_target_id != selector.command_target_id)
          continue;
        const auto& execution_scope =
            operation->intent.participants[participant_index].execution_scope;
        if (!execution_scope) continue;
        const auto node =
            std::lower_bound(capture.table->nodes.begin(), capture.table->nodes.end(),
                             execution_scope->node_instance_id,
                             [](const auto& row, const auto& id) { return row.instance_id < id; });
        if (node != capture.table->nodes.end() &&
            node->instance_id == execution_scope->node_instance_id) {
          selected_node = static_cast<std::uint32_t>(node - capture.table->nodes.begin());
          break;
        }
      }
      if (selected_node) break;
    }
    const ProgramExecutionSelectionDTO* selected_group = nullptr;
    if (selected_node) {
      for (const auto& candidate : capture.table->named_selections) {
        if (!std::binary_search(candidate.node_indices.begin(), candidate.node_indices.end(),
                                *selected_node))
          continue;
        if (selected_group != nullptr) {
          selected_group = nullptr;
          break;
        }
        selected_group = &candidate;
      }
    }
    if (selected_group != nullptr) {
      RuntimeScaleControlSelectorDTO group_selector{capture.program_binding_id, ControllableComponentId(""),
                                                    CommandTargetId("")};
      for (const auto node_index : selected_group->node_indices) {
        const auto& node = capture.table->nodes[node_index];
        for (const auto& effect : node.target_effects) {
          if (!effect.effectful ||
              effect.capability_id != CapabilityId("execution.trajectory.execute"))
            continue;
          const auto target = std::find_if(
              capture.binding->target_bindings.begin(),
              capture.binding->target_bindings.end(),
              [&](const auto& binding) { return binding.target == effect.target; });
          if (target == capture.binding->target_bindings.end()) continue;
          group_selector.group_targets.push_back(
              {target->target.component_id, target->target.command_target_id});
        }
      }
      std::sort(group_selector.group_targets.begin(), group_selector.group_targets.end(),
                [](const auto& left, const auto& right) {
                  return std::tie(left.component_id, left.command_target_id) <
                         std::tie(right.component_id, right.command_target_id);
                });
      group_selector.group_targets.erase(
          std::unique(group_selector.group_targets.begin(), group_selector.group_targets.end()),
          group_selector.group_targets.end());
      if (group_selector.group_targets.size() > 1U)
        return runtime_scale_control_locked(group_selector, false);
    }
  }

  const auto& first = scope.members.front();
  RuntimeScaleControlStatusDTO status{selector,
                                      generation,
                                      requested_scale,
                                      true,
                                      false,
                                      first.control_domain_id,
                                      first.control_domain_revision,
                                      first.control_binding_id,
                                      first.control_binding_revision,
                                      first.scaling_domain_id,
                                      first.active_control_configuration_id,
                                      first.active_control_configuration_generation,
                                      std::nullopt,
                                      std::nullopt,
                                      std::nullopt,
                                      std::nullopt,
                                      std::nullopt,
                                      std::nullopt};
  if (group) {
    status.control_domain_id.reset();
    status.control_domain_revision.reset();
    status.control_binding_id.reset();
    status.control_binding_revision.reset();
    status.scaling_domain_id.reset();
    status.active_control_configuration_id.reset();
    status.active_control_configuration_generation.reset();
    for (const auto& member : scope.members) {
      status.group_members.push_back(
          {{member.selector.component_id, member.selector.command_target_id},
           member.control_domain_id,
           member.control_domain_revision,
           member.control_binding_id,
           member.control_binding_revision,
           member.scaling_domain_id,
           member.active_control_configuration_id,
           member.active_control_configuration_generation});
    }
    const auto first_effective = member_effective_scale(scope.members.front());
    if (std::all_of(scope.members.begin(), scope.members.end(), [&](const auto& member) {
          return std::abs(member_effective_scale(member) - first_effective) <= 1e-12;
        })) {
      status.effective_scale = first_effective;
    } else {
      // A null effective value with an applied state explicitly means that
      // the member settings are mixed, not that evidence is unavailable.
      status.application_state = RuntimeScaleApplicationState::kApplied;
    }
  }
  if (!group && active.size() > 1U) {
    status.frozen = true;
    status.reason = MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_scale_control_active_ambiguous);
    return Result<RuntimeScaleControlStatusDTO>::Ok(std::move(status));
  }
  if (active.size() == 1U) {
    status.active_operation_id = active.front()->state.operation_id;
    status.active_operation_revision = active.front()->state.operation_revision;
    if (active.front()->runtime_scale_status.has_value()) {
      status.active_operation_scale_generation =
          active.front()->runtime_scale_status->runtime_scale_generation;
      status.effective_scale = active.front()->runtime_scale_status->effective_scale;
      status.application_state = active.front()->runtime_scale_status->state;
    }
  } else if (group && !active.empty()) {
    const auto first_scale =
        active.front()->runtime_scale_status
            ? std::optional(active.front()->runtime_scale_status->effective_scale)
            : std::nullopt;
    if (first_scale && std::all_of(active.begin(), active.end(), [&](const auto* operation) {
          return operation->runtime_scale_status &&
                 std::abs(operation->runtime_scale_status->effective_scale - *first_scale) <= 1e-12;
        }))
      status.effective_scale = *first_scale;
    else
      status.effective_scale.reset();
    if (std::any_of(active.begin(), active.end(), [](const auto* operation) {
          return operation->runtime_scale_status &&
                 operation->runtime_scale_status->state == RuntimeScaleApplicationState::kFailed;
        }))
      status.application_state = RuntimeScaleApplicationState::kFailed;
    else if (std::any_of(active.begin(), active.end(), [](const auto* operation) {
               return operation->runtime_scale_status &&
                      operation->runtime_scale_status->state ==
                          RuntimeScaleApplicationState::kRejected;
             }))
      status.application_state = RuntimeScaleApplicationState::kRejected;
    else if (std::any_of(active.begin(), active.end(), [](const auto* operation) {
               return operation->runtime_scale_status && operation->runtime_scale_status->state ==
                                                             RuntimeScaleApplicationState::kPending;
             }))
      status.application_state = RuntimeScaleApplicationState::kPending;
    else
      status.application_state = RuntimeScaleApplicationState::kApplied;
  }
  // Retain the setting and live observation while the exact route is closed.
  // A retained scaling capability is not evidence of current route readiness.
  const bool route_closed =
      std::any_of(scope.members.begin(), scope.members.end(), [&](const auto& member) {
        const auto route = runtime_route_configuration_readbacks_.find(member.control_domain_id);
        return runtime_route_configuration_publication_required_.contains(
                   member.control_domain_id) ||
               (route != runtime_route_configuration_readbacks_.end() &&
                (!route->second.operation_admission_open ||
                 route->second.active_configuration.active_control_configuration_id !=
                     member.active_control_configuration_id ||
                 route->second.active_configuration.active_control_configuration_generation !=
                     member.active_control_configuration_generation));
      });
  if (route_closed) {
    status.frozen = true;
    status.reason = MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_route_configuration_not_ready);
    return Result<RuntimeScaleControlStatusDTO>::Ok(std::move(status));
  }
  if (active.empty()) {
    return Result<RuntimeScaleControlStatusDTO>::Ok(std::move(status));
  }
  if (std::any_of(active.begin(), active.end(), [](const auto* operation) {
        return operation->state.state == OperationStateKind::kStopping ||
               operation->state.stop_event_id.has_value();
      })) {
    status.frozen = true;
    status.reason = MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_scale_control_stop_active);
  } else if (group && std::any_of(active.begin(), active.end(), [&](const auto* operation) {
               return std::any_of(operation->participants.begin(), operation->participants.end(),
                                  [&](const auto& participant) {
                                    return participant.payload_kind !=
                                               OperationParticipantPayloadKind::kMotion ||
                                           !matches_scope(participant.binding.value());
                                  });
             })) {
    status.frozen = true;
    status.reason = MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_scale_group_scope_busy);
  } else if (group && std::any_of(active.begin(), active.end(), [](const auto* operation) {
               return operation->state.state != OperationStateKind::kPlanning &&
                      operation->state.state != OperationStateKind::kValidating &&
                      operation->state.state != OperationStateKind::kPrepared &&
                      operation->state.state != OperationStateKind::kDispatching &&
                      operation->state.state != OperationStateKind::kExecuting;
             })) {
    status.frozen = true;
    status.reason = MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_scale_group_state_invalid);
  }
  return Result<RuntimeScaleControlStatusDTO>::Ok(std::move(status));
}

Result<OperationAcceptedDTO> ResourceAddressedExecutionKernel::execute(
    const OperationIntentDTO& intent) {
  return execute_with_preparation(intent, std::nullopt);
}

Result<OperationAcceptedDTO> ResourceAddressedExecutionKernel::execute_with_preparation(
    const OperationIntentDTO& intent, std::optional<std::uint64_t> prepared_request_id,
    std::shared_ptr<IExecutionMotionEffects> motion_effects) {
  return execute_motion_or_arm(intent, prepared_request_id, OperationNumber(0U), {}, motion_effects);
}

Result<OperationAcceptedDTO> ResourceAddressedExecutionKernel::arm_motion(
    const OperationIntentDTO& intent, std::uint64_t prepare_request_id,
    OperationNumber predecessor, std::shared_ptr<ExecutionDispatchToken> token) {
  if (!token || !predecessor.nonzero() || !prepare_request_id ||
      intent.participants.size() != 1U || !intent.participants.front().execution_scope ||
      !std::holds_alternative<MotionParticipantIntentDTO>(intent.participants.front().payload))
    return reject<OperationAcceptedDTO>(ErrorReason::prepared_motion_authority_mismatch,
                                        ErrorCode::kInvalidRequest);
  const auto effects = token->motion_effects();
  return execute_motion_or_arm(intent, prepare_request_id, predecessor, std::move(token), effects);
}

BlendDisposition ResourceAddressedExecutionKernel::blend_disposition(
    OperationNumber successor, const std::shared_ptr<ExecutionDispatchToken>& token) const {
  std::lock_guard lock(state_mutex_);
  if (!token) return BlendDisposition::kMissed;
  if (const auto* pending = find_pending_motion_operation_locked(successor);
      pending && pending->blend_token == token) {
    // Both effects are uncertain. A's terminal result must reach Program
    // before Reset can retire the private membership against rebuild proof.
    if (pending->state.state == OperationStateKind::kInterventionRequired &&
        token->blend_decision() == ExecutionDispatchToken::BlendDecision::kStopped)
      return BlendDisposition::kStopped;
    return BlendDisposition::kWaiting;
  }
  if (const auto* active = find_active_operation_locked(successor);
      active && active->blend_source)
    return BlendDisposition::kWaiting;
  switch (token->blend_decision()) {
    case ExecutionDispatchToken::BlendDecision::kAccepted: return BlendDisposition::kCommitted;
    case ExecutionDispatchToken::BlendDecision::kRejected: return BlendDisposition::kRejected;
    case ExecutionDispatchToken::BlendDecision::kStopped: return BlendDisposition::kStopped;
    case ExecutionDispatchToken::BlendDecision::kPending: break;
  }
  switch (token->fence_reason()) {
    case ExecutionDispatchToken::FenceReason::kStopped: return BlendDisposition::kStopped;
    case ExecutionDispatchToken::FenceReason::kDisarmed: return BlendDisposition::kDisarmed;
    case ExecutionDispatchToken::FenceReason::kValueChanged: return BlendDisposition::kValueChanged;
    default: return BlendDisposition::kMissed;
  }
}

Result<OperationAcceptedDTO> ResourceAddressedExecutionKernel::execute_motion_or_arm(
    const OperationIntentDTO& intent, std::optional<std::uint64_t> prepared_request_id,
    OperationNumber predecessor, std::shared_ptr<ExecutionDispatchToken> token,
    const std::shared_ptr<IExecutionMotionEffects>& motion_effects) {
  if (std::any_of(intent.participants.begin(), intent.participants.end(), [](const auto& row) {
        return std::holds_alternative<SetTcpParticipantIntentDTO>(row.payload);
      })) {
    return execute_set_tcp(intent);
  }
  // Lock scope (OD-67, point 5): submission_mutex_ orders admission only:
  // validation, the durable manual claim, resource reservation and
  // registration in active_operations_, acceptance plus the replay
  // entry. It linearizes that with the replay ledgers, route/registration
  // reconfiguration, I/O-rule staging, blackboard writes and Reset/Apply
  // settled-work checks, which all take it too. Speed scaling does not take
  // it: the speed setting and its value sequence are read in the state_mutex_
  // section that inserts the operation. end_admission() releases it
  // before a motion's subordinate Prepare (a later speed change reaches its
  // participant's ramp target, latest value wins, OD-72), before a motion
  // takeover's cancel and advance (try_accept_motion_takeover), and before a
  // command's advance/dispatch: from there on the operation is resident and
  // its own commit guard, flags and Stop fences order every effect, exactly
  // as on the scheduler's reconcile path.
  std::unique_lock submit_lock(submission_mutex_);
  bool manual_claim_acquired = false;
  bool pending_program_run_registered = false;
  bool admission_ended = false;
  const auto end_admission = [&] {
    if (admission_ended) return;
    admission_ended = true;
    if (pending_program_run_registered) {
      std::lock_guard state_lock(state_mutex_);
      if (pending_program_run_admission_ == intent.program_run_id) {
        pending_program_run_admission_.reset();
        pending_program_run_admission_node_.reset();
        state_mutex_.owe_change_signal();  // F3's release block reasons
      }
    }
    // Runs after pending work is cleared, but while Execute still owns
    // ordinary submission ordering.
    if (manual_claim_acquired) {
      try {
        static_cast<void>(reconcile_manual_operation_admission_locked());
      } catch (...) {
      }
      // An unsettled result is not retried here: the durable claim itself
      // keeps conflicting work closed. The existing reconciliation lane
      // retries release and surfaces an unresolved error; do not introduce a
      // second, permanently latched admission inhibit.
    }
    submit_lock.unlock();
  };
  const ScopeExit end_admission_on_return([&] { end_admission(); });

  auto validation = validate_operation_intent(intent);
  if (!validation.ok()) {
    return Result<OperationAcceptedDTO>::Err(validation.error());
  }

  {
    std::lock_guard state_lock(state_mutex_);
    const auto replay =
        replay_ledger_.find(intent.request_context.request_key);
    if (replay != replay_ledger_.end()) {
      if (!SameRequestIgnoringClientAddress(replay->intent, intent)) {
        return Result<OperationAcceptedDTO>::Err(
            MakeError("request_id_conflict", ErrorReason::request_id_conflict));
      }
      auto accepted = replay->accepted;
      accepted.replay_status = RequestReplayStatusDTO::kReplayedExact;
      return Result<OperationAcceptedDTO>::Ok(std::move(accepted));
    }
    // A retained receipt is observation of the original decision, not fresh
    // motion admission. Keep it readable while Stop/fault fences reject every
    // request absent from the replay ledger.
    if (motion_admission_closed_locked()) {
      return reject<OperationAcceptedDTO>(ErrorReason::motion_admission_closed, ErrorCode::kInvalidStateTransition);
    }
    // A cell latch refuses every node command, manual motion and manual I/O.
    if (auto refusal = cell_latch_refusal_locked()) {
      return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
    }
    if (!make_operation_admission_capacity_locked()) {
      return Result<OperationAcceptedDTO>::Err(
          MakeError("operation_capacity_full", ErrorReason::operation_capacity_full));
    }
    if (const auto scope = validate_program_execution_scope_locked(intent); !scope.ok()) {
      return Result<OperationAcceptedDTO>::Err(scope.error());
    }
    if (pending_program_run_admission_.has_value()) {
      return reject<OperationAcceptedDTO>(ErrorReason::program_run_admission_invariant, ErrorCode::kInvariantViolation);
    }
    if (intent.program_run_id) {
      pending_program_run_admission_ = intent.program_run_id;
      // OD-451: the admitting node (its captured index; the scope check
      // above found it in the capture).
      pending_program_run_admission_node_.reset();
      const auto& claim = program_cycle_claim_run_;
      if (claim.has_value() && claim->capture && claim->capture->table)
        for (const auto& participant : intent.participants) {
          if (!participant.execution_scope.has_value()) continue;
          const auto& nodes = claim->capture->table->nodes;
          const auto node = std::lower_bound(
              nodes.begin(), nodes.end(), participant.execution_scope->node_instance_id,
              [](const auto& row, const auto& id) { return row.instance_id < id; });
          if (node != nodes.end() && node->instance_id == participant.execution_scope->node_instance_id)
            pending_program_run_admission_node_ = static_cast<std::uint32_t>(node - nodes.begin());
          break;
        }
      pending_program_run_registered = true;
      state_mutex_.owe_change_signal();  // F3's release block reasons
    }
  }

  auto resolved = resolve_registration(intent, 0U);
  {
    std::lock_guard state_lock(state_mutex_);
    if (motion_admission_closed_locked())
      return reject<OperationAcceptedDTO>(ErrorReason::motion_admission_closed, ErrorCode::kInvalidStateTransition);
  }
  if (!resolved.ok()) {
    return Result<OperationAcceptedDTO>::Err(resolved.error());
  }
  // Manual work has no run; Program work names the run the Kernel holds.
  if (resolved.value().intrinsic_direct_control == intent.program_run_id.has_value()) {
    return reject<OperationAcceptedDTO>(ErrorReason::direct_control_product_mismatch);
  }
  auto* engine = resolved.value().engine;
  if (engine == nullptr) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_participant_engine_missing, ErrorCode::kInvariantViolation);
  }
  bool engine_already_in_use{};
  {
    std::lock_guard state_lock(state_mutex_);
    engine_already_in_use = std::any_of(
        active_operations_.begin(), active_operations_.end(),
        [&](const auto& item) { return item.second->participant_for(engine) != nullptr; });
    if (engine_already_in_use && (resolved.value().intrinsic_direct_control ||
                                  !intent.participants.front().execution_scope ||
                                  !std::holds_alternative<MotionParticipantIntentDTO>(
                                      intent.participants.front().payload))) {
      return reject<OperationAcceptedDTO>(ErrorReason::participant_engine_busy);
    }
  }
  if (next_operation_id_ == 0U || next_operation_id_ == std::numeric_limits<std::uint64_t>::max()) {
    return reject<OperationAcceptedDTO>(ErrorReason::operation_id_exhausted, ErrorCode::kInternalError);
  }

  const auto& binding = resolved.value().binding.value();
  if (!binding.control_path.has_value()) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_participant_control_path_missing, ErrorCode::kMissingReference);
  }
  const auto* control = &*binding.control_path;
  if (runtime_route_configuration_publication_required_.contains(control->control_domain_id)) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_route_publication_required, ErrorCode::kInvalidStateTransition);
  }
  const auto route_readback =
      runtime_route_configuration_readbacks_.find(control->control_domain_id);
  if (route_readback != runtime_route_configuration_readbacks_.end() &&
      (!route_readback->second.operation_admission_open ||
       route_readback->second.active_configuration.active_control_configuration_id !=
           control->active_control_configuration_id ||
       route_readback->second.active_configuration.active_control_configuration_generation !=
           control->active_control_configuration_generation)) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_route_configuration_not_ready, ErrorCode::kInvalidStateTransition);
  }
  if (auto refusal = component_command_refusal_locked(resolved.value()); refusal.has_value()) {
    return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
  }
  if (!resolved.value().stop_readiness.has_value()) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_participant_stop_readiness_missing, ErrorCode::kMissingReference);
  }
  std::vector<ResourceId> resources;
  resources.reserve(binding.resources.size());
  for (const auto& resource : binding.resources) {
    resources.push_back(resource.resource_id);
  }
  const auto exact_identity = runtime_participant_binding_identity(binding);
  if (!exact_identity.ok()) return Result<OperationAcceptedDTO>::Err(exact_identity.error());
  const auto operation_id = OperationNumber(next_operation_id_++);
  std::shared_ptr<const ResolvedManualProgramHandover> manual_handover;
  if (intent.manual_handover) {
    if (!resolved.value().intrinsic_direct_control) {
      return reject<OperationAcceptedDTO>(ErrorReason::direct_control_product_mismatch);
    }
    auto held = resolve_manual_program_handover(intent);
    if (!held.ok()) return Result<OperationAcceptedDTO>::Err(held.error());
    if (!held.value()) {
      return reject<OperationAcceptedDTO>(ErrorReason::manual_handover_scope_stale);
    }
    const auto& capture = held.value()->capture;
    const ManualProgramHandoverContextDTO current_context{
        capture.program_run_id, capture.claim_generation,
        held.value()->hold_revision};
    if (current_context != *intent.manual_handover) {
      return reject<OperationAcceptedDTO>(ErrorReason::manual_handover_scope_stale);
    }
    manual_handover =
        std::make_shared<const ResolvedManualProgramHandover>(std::move(*held.value()));
  }
  if (resolved.value().intrinsic_direct_control) {
    if (intent.participants.front().execution_scope.has_value()) {
      return reject<OperationAcceptedDTO>(ErrorReason::direct_control_product_mismatch);
    }
    auto claim_resources = resources;
    std::sort(claim_resources.begin(), claim_resources.end());
    using content_identity::CanonicalValue;
    const auto digest = content_identity::sha256_digest(
        content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
            {"schema", CanonicalValue("manyforge.manual_operation_admission.v2")},
            {"operation_id", CanonicalValue(std::to_string(operation_id.value()))},
            {"program_binding_id", CanonicalValue(intent.program_binding_id.value())},
        })));
    std::lock_guard admission_lock(admission_lock_);
    const auto current = cell_admission_owner_->GetAuthoringAdmission();
    CellAdmissionClaimIntentDTO claim_intent{
        CellAdmissionClaimKindDTO::kManualOperation,
        ApplicationRole::kManualOperationOwner,
        CellAdmissionOwnerTransactionId(operation_id),
        intent.request_context.request_key,
        current.admission_generation,
        {std::move(claim_resources),
         std::vector<CellAdmissionConfigurationScopeDTO>{
             {control->control_domain_id, control->active_control_configuration_id,
              control->active_control_configuration_generation}}},
        std::nullopt,
        std::nullopt};
    if (manual_handover) {
      const auto& context = *intent.manual_handover;
      const auto offer_digest = content_identity::sha256_digest(
          content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
              {"schema", CanonicalValue("manyforge.manual_program_handover.v2")},
              {"operation_digest", CanonicalValue(digest)},
              {"program_run_id",
               CanonicalValue(static_cast<double>(context.program_run_id.value()))},
              {"claim_generation",
               CanonicalValue(static_cast<double>(context.claim_generation.value()))},
              {"hold_revision",
               CanonicalValue(static_cast<double>(context.hold_revision))},
          })));
      claim_intent.intervention_evidence = CellAdmissionInterventionEvidenceDTO{
          ApplicationRole::kManualOperationOwner, CellAdmissionOwnerTransactionId(operation_id),
          ContentDigest(offer_digest),
          context.claim_generation};
    }
    const auto claim =
        manual_handover
            ? cell_admission_owner_->AcquireManualCellAdmissionClaim(
                  claim_intent,
                  [&](const auto&, const auto& parent) -> Result<void> {
                    if (!parent ||
                        parent->claim_generation != manual_handover->capture.claim_generation)
                      return reject<void>(ErrorReason::manual_handover_scope_stale);
                    std::lock_guard state_lock(state_mutex_);
                    return validate_manual_program_handover_locked(*manual_handover);
                  })
            : cell_admission_owner_->AcquireCellAdmissionClaim(claim_intent);
    if (!claim.ok()) return Result<OperationAcceptedDTO>::Err(claim.error());
    // A manual claim leaves the Program claim as recorded: no fence fact changes.
    refresh_execution_claims();
    manual_claim_acquired = true;
  }
  const OperationParticipantId participant_id{operation_id, 1U};
  const ControllerGoalId controller_goal_id{operation_id, 1U, 1U};
  const OperationRevision operation_revision(1U);
  const auto payload_kind =
      std::holds_alternative<MotionParticipantIntentDTO>(intent.participants.front().payload)
          ? OperationParticipantPayloadKind::kMotion
          : OperationParticipantPayloadKind::kCapabilityCommand;
  if (payload_kind == OperationParticipantPayloadKind::kMotion &&
      !resolved.value().participant_policy.has_value()) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_participant_policy_missing, ErrorCode::kMissingReference);
  }
  if (resolved.value().prepared_motion_engine == nullptr) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_participant_prepared_engine_missing, ErrorCode::kMissingReference);
  }
  ResourceSlotOwnerDTO slot_owner{operation_id,
                                  operation_revision,
                                  participant_id,
                                  control->control_domain_id,
                                  control->control_domain_revision,
                                  control->control_binding_id,
                                  control->control_binding_revision,
                                  control->controller_topology_id,
                                  control->topology_revision,
                                  control->control_route_id,
                                  control->active_control_configuration_id,
                                  control->active_control_configuration_generation,
                                  control->containment_granularity};
  std::optional<ExecuteRequestDTO> motion_request;
  std::optional<double> requested_tcp_linear_speed_mps;
  std::optional<GripperCommandRequestDTO> command_request;
  auto gripper_actuation = GripperActuationKind::kPositionCommanded;
  auto gripper_output = GripperOutputMode::kCommanded;
  if (payload_kind == OperationParticipantPayloadKind::kMotion) {
    const auto& motion = std::get<MotionParticipantIntentDTO>(intent.participants.front().payload);
    requested_tcp_linear_speed_mps = motion.speed_profile.max_tcp_linear_speed_mps;
    if (control->runtime_scale_qualification.has_value() &&
        runtime_scale_availability_of(engine) ==
            RuntimeScaleMechanismAvailability::kControllerNotListening) {
      return reject<OperationAcceptedDTO>(ErrorReason::runtime_scale_controller_not_listening,
                                  ErrorCode::kUnsupportedCapability);
    }
    // A placeholder: the seed and its order are read in the section that
    // inserts the operation (reseed_runtime_scale), so a speed change either
    // lands before it and seeds it, or selects the resident operation
    // (OD-72). A takeover candidate is parked before that section and keeps
    // the value read here.
    double initial_runtime_scale = 1.0;
    std::uint64_t initial_runtime_scale_sequence = 0U;
    if (engine_already_in_use) {
      std::lock_guard state_lock(state_mutex_);
      initial_runtime_scale = runtime_scale_setting_for_binding_locked(binding);
      initial_runtime_scale_sequence = next_runtime_scale_value_sequence();
    }
    auto built =
        build_motion_request(intent, intent.participants.front(), motion, binding, operation_id,
                             operation_revision, participant_id, controller_goal_id, resolved.value(), initial_runtime_scale,
                             initial_runtime_scale_sequence);
    if (!built.ok()) {
      return Result<OperationAcceptedDTO>::Err(built.error());
    }
    motion_request = std::move(built.value());
    motion_request->trajectory_relative_timeout = resolved.value().intrinsic_direct_control;
  } else {
    const auto& command = std::get<CapabilityCommandIntentDTO>(intent.participants.front().payload);
    gripper_actuation = engine->gripper_actuation_kind(binding.command_target_id.value());
    gripper_output = engine->gripper_output_mode(binding.command_target_id.value());
    auto built = build_command_request(command, binding, gripper_actuation, gripper_output);
    if (!built.ok()) {
      return Result<OperationAcceptedDTO>::Err(built.error());
    }
    command_request = std::move(built.value());
    auto private_validation = engine->validate_gripper_command(*command_request);
    if (!private_validation.ok()) {
      return Result<OperationAcceptedDTO>::Err(private_validation.error());
    }
  }
  const auto accepted_at_ns = clock_.now();
  const OperationAcceptedDTO accepted{intent.request_context.request_key,
                                      RequestReplayStatusDTO::kAcceptedNew,
                                      operation_id,
                                      operation_revision,
                                      {OperationParticipantAssignmentDTO{0U, participant_id}},
                                      accepted_at_ns};
  std::optional<RuntimeScaleStatusDTO> initial_runtime_scale_status;
  if (payload_kind == OperationParticipantPayloadKind::kMotion &&
      motion_request->initial_runtime_scale.has_value()) {
    const auto initial_runtime_scale = motion_request->initial_runtime_scale->requested_scale;
    initial_runtime_scale_status =
        RuntimeScaleStatusDTO{operation_id,
                              operation_revision,
                              RuntimeScaleGeneration(0U),
                              initial_runtime_scale,
                              initial_runtime_scale,
                              {initial_scale_status(*motion_request->initial_runtime_scale,
                                                    control->provider_runtime_epoch)},
                              RuntimeScaleApplicationState::kPending,
                              accepted_at_ns};
  }
  OperationParticipantStateDTO participant_state{participant_id,
                                                 controller_goal_id,
                                                 binding.controllable_component_id,
                                                 binding.command_target_id,
                                                 binding.capability_id,
                                                 exact_identity.value(),
                                                 payload_kind,
                                                 OperationStateKind::kResolving,
                                                 0.0,
                                                 resources,
                                                 std::nullopt,
                                                 intent.participants.front().execution_scope};
  OperationStateDTO operation_state_dto{operation_id,
                                        operation_revision,
                                        intent.program_binding_id,
                                        intent.program_run_id,
                                        OperationStateKind::kResolving,
                                        {std::move(participant_state)},
                                        accepted_at_ns,
                                        std::nullopt,
                                        std::nullopt};
  if (initial_runtime_scale_status.has_value()) {
    operation_state_dto.runtime_scale_generation = RuntimeScaleGeneration(0U);
  }

  PreparedParticipantStopPlanContextDTO stop_context{
      operation_id,
      operation_revision,
      participant_id,
      intent.program_revision,
      intent.program_binding_id,
      intent.program_run_id,
      payload_kind == OperationParticipantPayloadKind::kMotion
          ? resolved.value().default_operator_stop_profile
          : std::optional<MotionInterruptStopProfileDTO>{},
      payload_kind == OperationParticipantPayloadKind::kMotion &&
              resolved.value().default_operator_stop_profile.has_value()
          ? ParticipantStopProfilePurposeDTO::kOperator
          : ParticipantStopProfilePurposeDTO::kOrdinary,
      std::nullopt,
      resolved.value().stop_node_category};
  auto made_ordinary_stop_plan = MakePreparedParticipantStopPlan(
      resolved.value().stop_readiness->value().resolved_stop_base_plan, std::move(stop_context),
      binding.resources, resolved.value().retained_default_stop_limits);
  if (!made_ordinary_stop_plan.ok()) {
    return Result<OperationAcceptedDTO>::Err(made_ordinary_stop_plan.error());
  }
  if (payload_kind == OperationParticipantPayloadKind::kMotion &&
      !resolved.value().default_fault_stop_profile.has_value() &&
      controller_goal_cancel_stage_index(*made_ordinary_stop_plan.value()) ==
          made_ordinary_stop_plan.value()->stage_commands.size()) {
    return reject<OperationAcceptedDTO>(ErrorReason::runtime_collision_cancel_unqualified, ErrorCode::kUnsupportedCapability);
  }
  auto made_fault_stop_plan = make_runtime_fault_stop_plan(
      *resolved.value().stop_readiness,
      payload_kind == OperationParticipantPayloadKind::kMotion
          ? resolved.value().default_fault_stop_profile
          : std::optional<MotionInterruptStopProfileDTO>{},
      binding, resolved.value().retained_default_stop_limits, resolved.value().stop_node_category,
      operation_id, operation_revision, participant_id, intent.program_revision,
      intent.program_binding_id, intent.program_run_id);
  if (!made_fault_stop_plan.ok()) {
    return Result<OperationAcceptedDTO>::Err(made_fault_stop_plan.error());
  }

  auto ordinary_stop_plan = std::move(made_ordinary_stop_plan.value());
  auto fault_stop_plan = std::move(made_fault_stop_plan.value());

  std::optional<PreparedOperationParticipantDTO> prepared_command_product;
  if (payload_kind == OperationParticipantPayloadKind::kCapabilityCommand) {
    auto made = build_prepared_capability_command_participant(
        intent, std::get<CapabilityCommandIntentDTO>(intent.participants.front().payload),
        resolved.value().binding, *resolved.value().stop_readiness, operation_id,
        operation_revision, participant_id, ordinary_stop_plan);
    if (!made.ok()) {
      return Result<OperationAcceptedDTO>::Err(made.error());
    }
    prepared_command_product = std::move(made.value());
  }

  std::shared_ptr<const PreparedOperationParticipantDTO> retained_command_product;
  std::map<OperationNumber, std::unique_ptr<ActiveOperation>>::node_type prepared_operation;
  std::shared_ptr<const detail::MotionResumeIntent> continuation;
  ReplayEntry prepared_replay{intent, accepted};
  bool dispatch_allowed = false;
  try {
    if (prepared_command_product.has_value()) {
      retained_command_product = std::make_shared<const PreparedOperationParticipantDTO>(
          std::move(*prepared_command_product));
    }
    std::map<OperationNumber, std::unique_ptr<ActiveOperation>> staging;
    staging.emplace(operation_id,
                    std::make_unique<ActiveOperation>(ActiveOperation{
                        .intent = intent,
                        .accepted = accepted,
                        .participants = {ActiveOperationParticipant{resolved.value().binding,
                                                    resolved.value().stop_readiness,
                                                    resolved.value().retained_default_stop_limits,
                                                    resolved.value().stop_node_category,
                                                    resolved.value().default_operator_stop_profile,
                                                    ordinary_stop_plan,
                                                    resolved.value().default_fault_stop_profile,
                                                    fault_stop_plan,
                                                    std::nullopt,
                                                    engine,
                                                    resolved.value().prepared_motion_engine,
                                                    resolved.value().stop_execution_port,
                                                    slot_owner,
                                                    resources,
                                                    payload_kind,
                                                    ResourceSlotState::kReserved,
                                                    0U,
                                                    0U,
                                                    0U,
                                                    false,
                                                    false,
                                                    false,
                                                    false,
                                                    false,
                                                    false,
                                                    false,
                                                    false,
                                                    std::nullopt,
                                                    motion_request}},
                        .state = operation_state_dto,
                        .pending_control = std::nullopt,
                        .runtime_scale_status = std::move(initial_runtime_scale_status)}));
    staging.at(operation_id)->participants.front().engine_subscription_id =
        resolved.value().engine_subscription_id;
    staging.at(operation_id)->participants.front().engine_slot = resolved.value().speculation;
    staging.at(operation_id)->participants.front().io_motion_rule_policies =
        resolved.value().io_motion_rule_policies;
    if (payload_kind == OperationParticipantPayloadKind::kCapabilityCommand) {
      auto& participant = staging.at(operation_id)->participants.front();
      participant.gripper_actuation = gripper_actuation;
      participant.gripper_output = gripper_output;
    }
    // Not active yet and no state lock held: only its first capture order. Its
    // insertion below notes the change and marks its assessment.
    operation_state_dto.journal_capture_order = ++staging.at(operation_id)->last_capture_order;
    staging.at(operation_id)->manual_handover = manual_handover;
    staging.at(operation_id)->manual = resolved.value().intrinsic_direct_control;
    staging.at(operation_id)->state = operation_state_dto;
    if (payload_kind == OperationParticipantPayloadKind::kMotion && engine_already_in_use) {
      auto& participant = staging.at(operation_id)->participants.front();
      participant.takeover_preparation.emplace(ResolvedPreparedMotionExecutionRequestDTO{
          *motion_request, operation_revision, resolved.value().binding,
          *resolved.value().stop_readiness, requested_tcp_linear_speed_mps,
          *resolved.value().deployment_maximum_tcp_linear_speed_mps,
          resolved.value().retained_default_stop_limits, resolved.value().stop_node_category,
          ordinary_stop_plan, fault_stop_plan, continuation});
      participant.takeover_preparation->motion_effects = motion_effects;
      // A replacement that watches a signal carries its rule's actions, as
      // an ordinary start does (OD-223).
      if (!motion_request->motion_interrupt_scopes.empty()) {
        if (const auto actions = add_interrupt_scope_actions(
                *participant.takeover_preparation, resolved.value().io_motion_rule_policies);
            !actions.ok())
          return Result<OperationAcceptedDTO>::Err(actions.error());
      }
      participant.takeover_preparation_budget_ns =
          motion_takeover_budget_ns(resolved.value().motion_takeover_preparation_budget_s);
      participant.takeover_planning_budget_ns =
          motion_takeover_planning_budget_ns(resolved.value().motion_takeover_planning_budget_s,
                                             resolved.value().motion_takeover_preparation_budget_s);
    }
    prepared_operation = staging.extract(operation_id);
  } catch (...) {
    return reject<OperationAcceptedDTO>(ErrorReason::operation_admission_capacity_unavailable, ErrorCode::kInternalError);
  }

  if (token) {
    {
      std::lock_guard admission_lock(admission_lock_);
      std::lock_guard lock(state_mutex_);
      auto* owner = find_active_operation_locked(predecessor);
      auto* physical = owner ? owner->participant_for(engine) : nullptr;
      auto& slot = *resolved.value().speculation;
      auto& candidate = *prepared_operation.mapped();
      auto& next = candidate.participants.front();
      if (!slot.ready || slot.request != *prepared_request_id ||
          slot.predecessor != predecessor || slot.run != intent.program_run_id ||
          token->state() == ExecutionDispatchToken::State::kAdmitted)
        return reject<OperationAcceptedDTO>(ErrorReason::prepared_execution_stale);
      if (!physical || owner->participants.size() != 1U || !next.takeover_preparation ||
          owner->state.state != OperationStateKind::kExecuting ||
          owner->state.preemption || owner->state.stop_event_id || owner->pending_control ||
          owner->stop_effect_in_flight || owner->recovery_effect_in_flight ||
          owner->state.program_run_id != intent.program_run_id ||
          !owner->pending_motion_takeover.empty() || !owner->next_motion_takeover.empty() ||
          physical->slot_state != ResourceSlotState::kDispatched ||
          physical->stop_owns_reconciliation() || !physical->prepared_dispatch_released ||
          !physical->motion_request || physical->resources != next.resources ||
          !program_cycle_claim_run_ || !program_cycle_claim_run_->capture)
        return reject<OperationAcceptedDTO>(ErrorReason::participant_engine_busy);
      if (auto refusal = component_command_refusal_locked(resolved.value()))
        return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
      if (motion_admission_closed_locked() || cell_latched_locked())
        return reject<OperationAcceptedDTO>(ErrorReason::motion_admission_closed, ErrorCode::kInvalidStateTransition);
      if (auto valid = validate_program_execution_scope_locked(intent, false, false); !valid.ok())
        return Result<OperationAcceptedDTO>::Err(valid.error());
      if (auto refusal = operator_alarm_attention_refusal_locked(resources))
        return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
      const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
      if (slot.node >= nodes.size() || nodes[slot.node].instance_id !=
              intent.participants.front().execution_scope->node_instance_id ||
          (slot.node < program_cycle_claim_run_->motion_continuations.size() &&
           program_cycle_claim_run_->motion_continuations[slot.node]))
        return reject<OperationAcceptedDTO>(ErrorReason::prepared_motion_authority_mismatch,
                                            ErrorCode::kInvalidRequest);
      // OD-652: B's joined path is no longer ready for this arm.
      if (!slot.joined) (void)token->Fence(ErrorReason::motion_replacement_not_ready);
      next.takeover_preparation->prepared_request_id = prepared_request_id;
      auto identity = next.slot_owner;
      identity.operation_id = physical->slot_owner.operation_id;
      identity.operation_revision = physical->slot_owner.operation_revision;
      identity.participant_id = physical->slot_owner.participant_id;
      if (identity != physical->slot_owner)
        return reject<OperationAcceptedDTO>(ErrorReason::resource_transfer_binding_mismatch);
      candidate.blend_acceptance = candidate.state;
      candidate.blend_token = std::move(token);
      // The arm reserves the exact B identity. Stop, discard and A failure
      // can still invalidate it before a rejected join releases it for Start.
      slot.ready = false;
      slot.joined = false;
      owner->pending_motion_takeover = std::move(prepared_operation);
      mark_recovery_assessment_locked(*owner);
    }
    end_admission();
    (void)advance_motion_takeover(predecessor);
    return Result<OperationAcceptedDTO>::Ok(accepted);
  }
  const auto takeover = try_accept_motion_takeover(prepared_operation, prepared_replay,
                                                   resolved.value(), end_admission);
  if (!takeover.ok()) return Result<OperationAcceptedDTO>::Err(takeover.error());
  if (takeover.value()) return Result<OperationAcceptedDTO>::Ok(*takeover.value());

  {
    // This is the only Execute/Stop ordering section: publish the reserved
    // pending operation before any ordinary journal or provider call. A Stop
    // can now cancel/fence it without waiting for those calls.
    // Acquire durable admission ordering before Kernel state. A pending
    // authoring claim may delay new Execute, but it must not make Execute hold
    // state while waiting and thereby delay recognized Stop.
    std::lock_guard admission_lock(admission_lock_);
    std::lock_guard state_lock(state_mutex_);
    // Close may retire command eligibility after this Execute's preflight.
    // Repeat the existing component check at the actual admission barrier,
    // before any resource reservation, journal write or provider effect.
    if (auto refusal = component_command_refusal_locked(resolved.value())) {
      return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
    }
    if (motion_admission_closed_locked()) {
      return reject<OperationAcceptedDTO>(ErrorReason::motion_admission_closed, ErrorCode::kInvalidStateTransition);
    }
    if (const auto scope = validate_program_execution_scope_locked(
            intent, prepared_operation.mapped()->participants.front().non_motion_transaction(),
            resolved.value().intrinsic_direct_control);
        !scope.ok()) {
      return Result<OperationAcceptedDTO>::Err(scope.error());
    }
    // Ordinary Run work only; Manual Robot Control is not attention-gated,
    // except while the disk cannot keep ManyForge's records (OD-215, 1.i).
    if (!resolved.value().intrinsic_direct_control) {
      if (auto refusal = operator_alarm_attention_refusal_locked(resources)) {
        return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
      }
    } else if (auto refusal = disk_cannot_keep_records_refusal_locked(
                   ErrorReason::manual_move_disk_cannot_keep_records)) {
      return Result<OperationAcceptedDTO>::Err(std::move(*refusal));
    }
    if (manual_handover) {
      const auto current_hold =
          validate_manual_program_handover_locked(*manual_handover);
      if (!current_hold.ok()) return Result<OperationAcceptedDTO>::Err(current_hold.error());
    }
    const bool engine_in_use =
        immediate_step_engines_.contains(engine) ||
        std::any_of(active_operations_.begin(), active_operations_.end(),
                    [&](const auto& item) { return item.second->participant_for(engine) != nullptr; });
    if (replay_ledger_.contains(intent.request_context.request_key)) {
      return Result<OperationAcceptedDTO>::Err(
          MakeError("request_id_conflict", ErrorReason::request_id_conflict));
    }
    if (engine_in_use) {
      return reject<OperationAcceptedDTO>(ErrorReason::participant_engine_busy);
    }
    if (!make_operation_admission_capacity_locked()) {
      return Result<OperationAcceptedDTO>::Err(
          MakeError("operation_capacity_full", ErrorReason::operation_capacity_full));
    }
    if (program_cycle_claim_run_ && program_cycle_claim_run_->capture &&
        program_cycle_claim_run_->program_run_id == intent.program_run_id &&
        intent.participants.front().execution_scope) {
      const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
      const auto& scope = *intent.participants.front().execution_scope;
      const auto node =
          std::lower_bound(nodes.begin(), nodes.end(), scope.node_instance_id,
                           [](const auto& row, const auto& id) { return row.instance_id < id; });
      const auto index = static_cast<std::size_t>(node - nodes.begin());
      if (prepared_request_id && resolved.value().speculation->node != index) prepared_request_id.reset();
      if (index < program_cycle_claim_run_->motion_continuations.size()) {
        const auto& pending = program_cycle_claim_run_->motion_continuations[index];
        if (pending) {
          if (node->owner_api != "kernel.operation" ||
              payload_kind != OperationParticipantPayloadKind::kMotion || !motion_request ||
              !pending->continued_by(scope, resolved.value().binding.value(), *motion_request))
            return reject<OperationAcceptedDTO>(ErrorReason::program_motion_continuation_mismatch, ErrorCode::kInvalidRequest);
          continuation = pending->intent;
          auto& participant = prepared_operation.mapped()->participants.front();
          participant.continuation = continuation;
          participant.continuation_node_index = index;
        }
      }
    }
    auto reservation =
        config_.operation_admission_gate != nullptr
            ? config_.operation_admission_gate->reserve(*resource_slots_, slot_owner, resources)
            : resource_slots_->reserve(slot_owner, resources);
    if (!reservation.ok()) {
      return Result<OperationAcceptedDTO>::Err(reservation.error());
    }
    if (motion_request.has_value() && motion_request->initial_runtime_scale.has_value()) {
      // The seed and its order are taken together with the insert: a speed
      // change after this section selects the resident operation (OD-72).
      const auto seed = runtime_scale_setting_for_binding_locked(binding);
      const auto seed_sequence = next_runtime_scale_value_sequence();
      auto& operation = *prepared_operation.mapped();
      reseed_runtime_scale(motion_request, seed, seed_sequence);
      reseed_runtime_scale(operation.participants.front().motion_request, seed, seed_sequence);
      reseed_runtime_scale_status(operation.runtime_scale_status, seed);
    }
    const auto inserted = active_operations_.insert(std::move(prepared_operation));
    if (!inserted.inserted) {
      const auto released = resource_slots_->release(slot_owner, resources);
      if (!released.ok()) {
        return Result<OperationAcceptedDTO>::Err(released.error());
      }
      return reject<OperationAcceptedDTO>(ErrorReason::operation_id_conflict, ErrorCode::kInvariantViolation);
    }
    mark_recovery_assessment_locked(*inserted.position->second);
    // Accepted in this section: recorded, replayable, then dispatched.
    post_journal_record_locked(
        JournalRecord{JournalOperationAccepted{intent, accepted, operation_state_dto},
                      "operation_accepted", intent.request_context.request_key});
    replay_ledger_.push_back(std::move(prepared_replay));
    auto& participant = inserted.position->second->participants.front();
    dispatch_allowed = !participant.stop_owns_reconciliation() &&
                       participant.slot_state == ResourceSlotState::kReserved;
    if (dispatch_allowed) {
      if (payload_kind == OperationParticipantPayloadKind::kMotion) {
        auto& slot = *resolved.value().speculation;
        if (continuation || slot.run != intent.program_run_id || !prepared_request_id ||
            !slot.ready || slot.request != *prepared_request_id || slot.request == 0U)
          prepared_request_id.reset();
        slot.request = 0U;
      }
      participant.prepare_in_flight = true;
    }
  }

  if (!dispatch_allowed) {
    return Result<OperationAcceptedDTO>::Ok(accepted);
  }

  if (payload_kind == OperationParticipantPayloadKind::kMotion) {
    // The motion is resident (registered and reserved above, so Apply and
    // Reset settled-work checks see it): release submission ordering before
    // its subordinate Prepare and dispatch (point 5). A speed change from
    // here on reaches its participant's ramp target, which the motion reads
    // when it registers its ramp (OD-72).
    end_admission();
    auto prepare = std::make_shared<MotionPrepareContinuation>(MotionPrepareContinuation{
        operation_id,
        engine,
        resolved.value().prepared_motion_engine,
        resolved.value().io_motion_rule_policies,
        ResolvedPreparedMotionExecutionRequestDTO{
            *motion_request,
            operation_revision,
            resolved.value().binding,
            *resolved.value().stop_readiness,
            requested_tcp_linear_speed_mps,
            *resolved.value().deployment_maximum_tcp_linear_speed_mps,
            resolved.value().retained_default_stop_limits,
            resolved.value().stop_node_category,
            ordinary_stop_plan,
            fault_stop_plan,
            continuation}});
    prepare->request.prepared_request_id = prepared_request_id;
    prepare->request.motion_effects = motion_effects;
    // OD-418 (1): `accepted` is the answer once the operation is admitted;
    // planning admission and planning follow on the host's planning pool.
    // The participant keeps `prepare_in_flight` (set above) until the
    // Prepare has returned, as on the caller before.
    if (const auto pool = planning_pool_.load(std::memory_order_acquire)) {
      const auto& target = prepare->request.binding.value();
      const bool posted = pool->Post(
          PlanningPoolElement{target.controllable_component_id, target.command_target_id},
          [ingress = engine_event_ingress_, prepare]() {
            auto entered = ingress->Enter();
            if (entered.owner() == nullptr) return;  // the Kernel is closing
            entered.owner()->prepare_admitted_motion(std::move(*prepare));
          });
      if (!posted) {
        finish_subordinate_admission(
            operation_id,
            Result<void>::Err(MakeError(ErrorCode::kExecutionRejected, ErrorReason::planning_pool_closed)));
      }
      return Result<OperationAcceptedDTO>::Ok(accepted);
    }
    prepare_admitted_motion(std::move(*prepare));
    return Result<OperationAcceptedDTO>::Ok(accepted);
  }
  Result<void> dispatch_result = Result<void>::Ok();
  {
    ResolvedPreparedCapabilityCommandExecutionRequestDTO prepare_request{
        retained_command_product,
        resolved.value().binding,
        *resolved.value().stop_readiness,
        resolved.value().retained_default_stop_limits,
        resolved.value().stop_node_category,
        *command_request};
    auto prepared_execution = resolved.value().prepared_motion_engine->PrepareCapabilityCommand(
        std::move(prepare_request));
    if (!prepared_execution.ok()) {
      dispatch_result = Result<void>::Err(prepared_execution.error());
    } else {
      bool cancel_preparation = false;
      {
        std::lock_guard state_lock(state_mutex_);
        auto* active_operation = find_active_operation_locked(operation_id);
        if (active_operation == nullptr) {
          cancel_preparation = true;
          dispatch_result = Result<void>::Err(MakeError(ErrorCode::kInvariantViolation, ErrorReason::active_operation_lost));
        } else {
          auto& participant = active_operation->participants.front();
          cancel_preparation = participant.stop_owns_reconciliation() &&
                               active_operation->terminal_stop_result().has_value();
          participant.prepare_in_flight = cancel_preparation;
          if (!cancel_preparation) NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
          if (!cancel_preparation) wake_stop_after_preparation_borrow_locked(operation_id);
          if (participant.subordinate_id != 0U &&
              participant.subordinate_id != prepared_execution.value()) {
            dispatch_result =
                Result<void>::Err(MakeError(ErrorCode::kInvariantViolation, ErrorReason::prepared_command_identity_mismatch));
          } else {
            participant.subordinate_id = prepared_execution.value();
            participant.preparation_id = prepared_execution.value();
          }
        }
      }
      if (cancel_preparation) {
        const auto cancelled =
            resolved.value().prepared_motion_engine->CancelPreparedCapabilityCommand(
                prepared_execution.value());
        if (!cancelled.ok()) {
          dispatch_result = Result<void>::Err(cancelled.error());
        }
      }
    }
    if (dispatch_result.ok()) {
      // Release submission ordering before the provider command (the gripper
      // publish or goal send) (OD-67).
      end_admission();
      dispatch_result = advance_prepared_capability_command(operation_id, engine);
    }
  }
  finish_subordinate_admission(operation_id, std::move(dispatch_result));
  return Result<OperationAcceptedDTO>::Ok(accepted);
}

void ResourceAddressedExecutionKernel::prepare_admitted_motion(
    MotionPrepareContinuation continuation) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  const auto& operation_id = continuation.operation_id;
  auto* const engine = continuation.engine;
  Result<void> dispatch_result = Result<void>::Ok();
  bool superseded_while_queued = false;
  {
    // A Stop that reached the operation while its Prepare was queued owns it:
    // nothing is planned, and the Stop's wait for this borrow ends here.
    std::lock_guard state_lock(state_mutex_);
    auto* operation = find_active_operation_locked(operation_id);
    if (operation == nullptr ||
        operation->participants.front().stop_owns_reconciliation() ||
        operation->state.stop_event_id.has_value() || operation->ended()) {
      if (operation != nullptr) {
        operation->participants.front().prepare_in_flight = false;
        NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
        settle_completed_control_locked(operation_id);
        wake_stop_after_preparation_borrow_locked(operation_id);
        note_completed_retirement_locked(*operation);
      }
      return;
    }
    // OD-420 (C): a program take-over superseded this motion while its
    // Prepare was queued. Today the Prepare ran before the take-over was
    // admitted, and the take-over then cancelled the unsent preparation;
    // here nothing is planned, and the take-over continues at once on this
    // robot's pool line with the same outcome (`advance_unsent_motion_takeover`).
    auto& participant = operation->participants.front();
    if (!operation->pending_motion_takeover.empty() && operation->state.preemption &&
        operation->state.preemption->kind == OperationPreemptionKind::kSupersededUnsent &&
        participant.preparation_id == 0U && participant.subordinate_id == 0U &&
        !participant.prepared_dispatch_released) {
      participant.superseded_before_prepare = true;
      participant.prepare_in_flight = false;
      NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
      settle_completed_control_locked(operation_id);
      wake_stop_after_preparation_borrow_locked(operation_id);
      superseded_while_queued = true;
    }
  }
  if (superseded_while_queued) {
    // No lock held: the take-over's step that today followed this Prepare.
    static_cast<void>(advance_motion_takeover(operation_id));
    return;
  }
  {
    auto& prepare_request = continuation.request;
    auto prepared_execution = [&]() -> Result<std::uint64_t> {
      if (const auto actions = add_interrupt_scope_actions(
              prepare_request, continuation.io_motion_rule_policies);
          !actions.ok())
        return Result<std::uint64_t>::Err(actions.error());
      return continuation.prepared_motion_engine->PrepareMotion(std::move(prepare_request));
    }();
    if (!prepared_execution.ok()) {
      dispatch_result = Result<void>::Err(prepared_execution.error());
    } else {
      bool cancel_preparation = false;
      {
        OperationCommitGuard commit(*this, operation_id);
        std::unique_lock state_lock(state_mutex_);
        auto* active_operation = find_active_operation_locked(operation_id);
        if (active_operation == nullptr) {
          cancel_preparation = true;
          dispatch_result =
              Result<void>::Err(MakeError(ErrorCode::kInvariantViolation, ErrorReason::active_operation_lost));
        } else {
          cancel_preparation = active_operation->terminal_stop_result().has_value();
          // A timed-out Stop keeps this call's borrow until its late product
          // has been disposed of. The ended Stop cannot do cleanup.
          active_operation->participants.front().prepare_in_flight = cancel_preparation;
          if (!cancel_preparation) NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
          if (!cancel_preparation) wake_stop_after_preparation_borrow_locked(operation_id);
        }
        auto* participant =
            active_operation == nullptr ? nullptr : &active_operation->participants.front();
        if (participant != nullptr && participant->subordinate_id != 0U &&
            participant->subordinate_id != prepared_execution.value()) {
          dispatch_result =
              Result<void>::Err(MakeError(ErrorCode::kInvariantViolation, ErrorReason::subordinate_execution_id_mismatch));
        } else if (participant != nullptr) {
          participant->subordinate_id = prepared_execution.value();
          participant->preparation_id = prepared_execution.value();
          if (active_operation->state.state == OperationStateKind::kResolving) {
            auto planning_state = active_operation->state;
            planning_state.state = OperationStateKind::kPlanning;
            planning_state.participants.front().state = OperationStateKind::kPlanning;
            planning_state.updated_at_ns = clock_.now();
            auto durable_state =
                record_operation_state_locked(planning_state,
                                              active_operation->runtime_scale_status.has_value()
                                                  ? &*active_operation->runtime_scale_status
                                                  : nullptr,
                                              "subordinate_motion_admitted");
            if (durable_state.ok() && durable_state.value()) {
              active_operation->state = std::move(planning_state);
            } else if (!durable_state.ok()) {
              dispatch_result = Result<void>::Err(durable_state.error());
            }
          }
        }
      }
      if (cancel_preparation) {
        const auto cancelled = continuation.prepared_motion_engine->CancelPreparedMotion(
            prepared_execution.value());
        if (!cancelled.ok()) {
          dispatch_result = Result<void>::Err(cancelled.error());
        }
      }
    }
    if (dispatch_result.ok()) {
      dispatch_result = advance_prepared_motion(operation_id, engine);
    }
  }
  finish_subordinate_admission(operation_id, std::move(dispatch_result));
  // OD-420 (C): a take-over admitted while this Prepare ran waited for its
  // borrow ("the original Prepare borrow has not returned"); it continues
  // now, on this robot's pool line, as it did right after the Prepare when
  // both Starts shared one lane, instead of on the next reconcile pass.
  bool takeover_pending = false;
  {
    std::lock_guard state_lock(state_mutex_);
    const auto* operation = find_active_operation_locked(operation_id);
    takeover_pending = operation != nullptr && !operation->pending_motion_takeover.empty();
  }
  if (takeover_pending) static_cast<void>(advance_motion_takeover(operation_id));
}

void ResourceAddressedExecutionKernel::finish_subordinate_admission(
    const OperationNumber& operation_id, Result<void> dispatch_result) {
  // OD-450: completions this call recorded or released are retired after its locks.
  const ScopeExit retire_completed([this] { retire_completed_operations(); });
  {
    std::lock_guard state_lock(state_mutex_);
    if (auto* operation = find_active_operation_locked(operation_id)) {
      operation->participants.front().prepare_in_flight = false;
      NotifyExecutionEventChange();  // OD-499 (57) F11: the reconcile lane retries
      settle_completed_control_locked(operation_id);
      wake_stop_after_preparation_borrow_locked(operation_id);
    }
  }
  if (!dispatch_result.ok()) {
    OperationCommitGuard commit(*this, operation_id);
    std::unique_lock state_lock(state_mutex_);
    auto* active_operation = find_active_operation_locked(operation_id);
    if (active_operation != nullptr) {
      auto& participant = active_operation->participants.front();
      participant.dispatch_effect_in_flight = false;
      mark_recovery_assessment_locked(*active_operation);
      state_mutex_.owe_change_signal();  // the dispatch effect ended (settlement waiters)
      if (participant.stop_owns_reconciliation()) {
        participant.last_subordinate_error = dispatch_result.error();
        return;
      }
      auto failed_state = active_operation->state;
      failed_state.state = OperationStateKind::kInterventionRequired;
      failed_state.participants.front().state = OperationStateKind::kInterventionRequired;
      failed_state.participants.front().terminal_error = dispatch_result.error();
      failed_state.updated_at_ns = clock_.now();
      auto durable_failure =
          record_operation_state_locked(failed_state,
                                        active_operation->runtime_scale_status.has_value()
                                            ? &*active_operation->runtime_scale_status
                                            : nullptr,
                                        "subordinate_dispatch_failed_after_acceptance");
      if (durable_failure.ok() && durable_failure.value()) {
        if (participant.slot_state != ResourceSlotState::kTerminal) {
          const auto transition = resource_slots_->transition(
              participant.slot_owner, participant.resources, ResourceSlotState::kTerminal);
          if (transition.ok()) {
            participant.slot_state = ResourceSlotState::kTerminal;
          }
        }
        active_operation->state = std::move(failed_state);
      }
    }
  }
}

Result<OperationControlAcceptedDTO> ResourceAddressedExecutionKernel::reset(
    const OperationControlRequestDTO& request) {
  return apply_control(request, OperationControlKind::kReset);
}

namespace {

[[nodiscard]] ErrorDTO manual_release_failed(const OperationNumber& operation_id,
                                             std::optional<ErrorDTO> cause) {
  link::ErrorDetailsOperationStopT details;
  details.operation_id = operation_id.value();
  auto error = MakeError("operation_reset_failed", ErrorReason::operation_still_resident,
                         std::move(details));
  if (cause) SetCause(error, std::move(*cause));
  return error;
}

}  // namespace

Result<std::vector<OperationNumber>>
ResourceAddressedExecutionKernel::release_ended_manual_operations(
    const PublicRequestContextDTO& context) {
  using Released = Result<std::vector<OperationNumber>>;
  std::vector<OperationNumber> releasing;
  std::vector<std::pair<OperationNumber, OperationRevision>> resets;
  {
    std::lock_guard submission_lock(submission_mutex_);
    std::unique_lock state_lock(state_mutex_);
    for (const auto& [id, operation] : active_operations_) {
      if (!operation->manual || !terminal(operation->state.state) ||
          (operation->state.stop_event_id.has_value() &&
           !operation->terminal_stop_result().has_value()))
        continue;
      releasing.push_back(id);
      // OD-450: the Kernel retires these itself; a control in progress ends
      // the operation or fails on its own.
      if (operation->state.state != OperationStateKind::kCompleted &&
          !operation->pneumatic_final_failure() && !operation->pending_control.has_value())
        resets.emplace_back(id, operation->state.operation_revision);
    }
    // Retired, its manual claim not released yet.
    if (manual_operation_claim_) {
      const auto claimed = manual_claim_operation(manual_operation_claim_->intent.owner_transaction_id);
      if (claimed && !active_operations_.contains(*claimed) &&
          historical_operations_.contains(*claimed))
        releasing.push_back(*claimed);
    }
    state_lock.unlock();
    // Its Stop's cancel still in flight: still stopping, left to the Kernel.
    std::erase_if(releasing, [this](const auto& id) { return stopped_gripper_cancel_pending(id); });
    std::erase_if(resets, [&releasing](const auto& reset) {
      return std::find(releasing.begin(), releasing.end(), reset.first) == releasing.end();
    });
  }
  for (const auto& [id, revision] : resets) {
    const auto reset = apply_control(
        {context, id, revision, "Program Reset releases the ended manual operation", {}},
        OperationControlKind::kReset);
    // A retirement or another Reset may have taken the operation since the read.
    if (!reset.ok() && !manual_operation_released(id).ok())
      return Released::Err(manual_release_failed(id, reset.error()));
  }
  return Released::Ok(std::move(releasing));
}

Result<bool> ResourceAddressedExecutionKernel::manual_operation_released(
    const OperationNumber& operation_id) const {
  std::lock_guard state_lock(state_mutex_);
  if (const auto* operation = find_active_operation_locked(operation_id)) {
    if (operation->pending_control.has_value() ||
        operation->state.state == OperationStateKind::kCompleted ||
        operation->pneumatic_final_failure())
      return Result<bool>::Ok(false);
    const auto& rows = operation->state.participants;
    const auto failed = std::find_if(rows.begin(), rows.end(), [](const auto& row) {
      return row.terminal_error.has_value();
    });
    return Result<bool>::Err(manual_release_failed(
        operation_id, failed != rows.end() ? failed->terminal_error : std::nullopt));
  }
  return Result<bool>::Ok(
      !manual_operation_claim_ ||
      manual_claim_operation(manual_operation_claim_->intent.owner_transaction_id) != operation_id);
}

Result<OperationControlAcceptedDTO> ResourceAddressedExecutionKernel::apply_control(
    const OperationControlRequestDTO& request, OperationControlKind control,
    const bool automatic_manual_retirement, const bool completion_settlement) {
  struct ControlTarget final {
    OperationParticipantId participant_id;
    IResolvedParticipantExecutionEngine* engine{};
    std::uint64_t subordinate_id{};
    OperationParticipantPayloadKind payload_kind{OperationParticipantPayloadKind::kMotion};
    std::string command_target;
    std::uint64_t subordinate_generation{};
  };
  if (operation_control_request_field_error(request).has_value()) {
    return reject<OperationControlAcceptedDTO>(ErrorReason::operation_control_request_invalid, ErrorCode::kInvalidRequest);
  }

  // OD-450: the Kernel's own settlement never waits for the commit gate; a
  // held gate retires the operation at its release.
  std::optional<OperationCommitGuard> commit_gate;
  if (completion_settlement)
    commit_gate.emplace(*this, request.operation_id, std::try_to_lock);
  else
    commit_gate.emplace(*this, request.operation_id);
  auto& commit = *commit_gate;
  if (completion_settlement && !commit.claimed()) {
    // OD-499 (57) F11: the Kernel's own settlement is retried by a later
    // reconcile pass (manual settlement) or at the gate's release
    // (retirement); the release owes that pass.
    std::lock_guard state_lock(state_mutex_);
    if (auto* operation = find_active_operation_locked(request.operation_id)) {
      // A gate clears its claim before it unlocks. A try in between used up
      // the retirement mark and no release marks the operation again (a
      // blend's source has no reconcile pass that would): keep the mark.
      note_completed_retirement_locked(*operation);
      operation->owe_reconcile_at_commit_release();
    }
    return reject<OperationControlAcceptedDTO>(ErrorReason::operation_control_busy);
  }
  std::vector<ControlTarget> targets;
  bool reset_already_terminal = false;
  bool no_effect_preparation_retirement = false;
  std::optional<OperationStateDTO> accepted_state;
  OperationControlAcceptedDTO accepted{RequestKey{},
                                       RequestReplayStatusDTO::kAcceptedNew,
                                       OperationNumber(0U),
                                       OperationRevision(0U),
                                       control,
                                       OperationRevision(0U),
                                       0};
  std::optional<StopOperationTargetDTO> reset_stop;
  bool settle_without_effect = false;
  bool defer_effects_to_stop = false;
  {
    std::lock_guard state_lock(state_mutex_);
    if (operation_control_reconfiguration_in_progress_) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_control_reconfiguration_in_progress, ErrorCode::kInvalidStateTransition);
    }
    const auto replay = control_replay_ledger_.find(request.request_context.request_key);
    if (replay != control_replay_ledger_.end()) {
      if (!SameRequestIgnoringClientAddress(replay->request, request) ||
          replay->accepted.control != control) {
        return Result<OperationControlAcceptedDTO>::Err(MakeError("request_id_conflict", ErrorReason::request_id_conflict));
      }
      auto accepted = replay->accepted;
      accepted.replay_status = RequestReplayStatusDTO::kReplayedExact;
      return Result<OperationControlAcceptedDTO>::Ok(std::move(accepted));
    }
    auto* active_operation = find_active_operation_locked(request.operation_id);
    if (active_operation == nullptr) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_not_resident, ErrorCode::kMissingReference);
    }
    if (automatic_manual_retirement &&
        (!manual_operation_claim_.has_value() ||
         manual_operation_claim_->intent.owner_transaction_id !=
             CellAdmissionOwnerTransactionId(request.operation_id) ||
         (active_operation->state.state != OperationStateKind::kCompleted &&
          active_operation->state.state != OperationStateKind::kStopped &&
          active_operation->state.state != OperationStateKind::kCancelledPreDispatch) ||
         // The Program-requested Stop's typed cause is no fault to hold.
         (!active_operation->ordinary_program_stop() &&
          std::any_of(active_operation->state.participants.begin(),
                      active_operation->state.participants.end(),
                      [](const auto& row) { return row.terminal_error.has_value(); })))) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::manual_operation_not_clean_terminal);
    }
    // Like Stop, control resolves to the operation's current revision; the
    // caller's expected revision is informational.
    const auto current_revision = active_operation->state.operation_revision;
    if (!control_admissible(control, active_operation->state.state) &&
        !(control == OperationControlKind::kAcknowledgeCompleted &&
          active_operation->pneumatic_final_failure())) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_control_state_invalid,
                                                 ErrorCode::kInvalidStateTransition);
    }
    if (active_operation->blend_successor || active_operation->blend_source ||
        active_operation->pending_control.has_value() ||
        active_operation->recovery_effect_in_flight ||
        active_operation->pre_dispatch_cancellation_in_flight) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_control_busy);
    }
    if ((control == OperationControlKind::kAcknowledgeCompleted ||
         control == OperationControlKind::kReset) &&
        (active_operation->has_pending_io_rule_response() ||
         active_operation->dispatch_effect_in_flight() ||
         active_operation->reconciliation_in_flight() ||
         active_operation->stop_effect_in_flight ||
         (terminal(active_operation->state.state) &&
          std::any_of(active_operation->participants.begin(), active_operation->participants.end(),
                      [](const auto& participant) {
                        return participant.preparation_borrow_in_flight();
                      })))) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_effect_in_flight);
    }
    if ((control == OperationControlKind::kAcknowledgeCompleted ||
         control == OperationControlKind::kReset) &&
        active_operation->state.stop_event_id.has_value() &&
        !active_operation->terminal_stop_result().has_value()) {
      // A participant may already be at rest while the containing Stop is
      // still settling another participant. The end of every participant's
      // Stop attempt, not that early local observation, is the cleanup
      // authority.
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_effect_in_flight);
    }
    if (control == OperationControlKind::kReset &&
        active_operation->cancelled_pneumatic_preparation_shape()) {
      if (!active_operation->permanent_preparation_no_effect())
        return reject<OperationControlAcceptedDTO>(ErrorReason::operation_effect_in_flight);
      const auto retained = retained_owner_rows(active_operation->participants, resource_slots_->coherent_snapshot());
      if (!retained.ok()) return Result<OperationControlAcceptedDTO>::Err(retained.error());
      if (retained.value().size() != active_operation->participants.size())
        return reject<OperationControlAcceptedDTO>(ErrorReason::resource_owner_mismatch);
      no_effect_preparation_retirement = true;
    }
    if (control == OperationControlKind::kReset) {
      for (const auto& participant : active_operation->participants)
        if (participant.non_motion_transaction() && participant.stop_cancelled_pre_dispatch &&
            !participant.permanent_preparation_no_effect())
          return reject<OperationControlAcceptedDTO>(ErrorReason::operation_effect_in_flight);
    }
    reset_already_terminal = terminal(active_operation->state.state);
    // OD-370 (A): a held failure that never crossed the dispatch barrier
    // (e.g. pre-dispatch collision validation rejected it) still owns each
    // motion participant's prepared inner execution. Reset retires it through
    // the same no-motion certified reset as a Stop-cancelled preparation.
    const bool failed_preparation_retirement =
        control == OperationControlKind::kReset && active_operation->held_without_physical_effect();
    if (current_revision.value() >= kMaximumKernelJsonInteger) {
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_revision_exhausted, ErrorCode::kInternalError);
    }
    const OperationRevision next_revision(current_revision.value() + 1U);
    targets.reserve(active_operation->participants.size());
    for (std::size_t index = 0U; index < active_operation->participants.size(); ++index) {
      const auto& participant = active_operation->participants[index];
      const auto& participant_state = active_operation->state.participants[index];
      if (control == OperationControlKind::kAcknowledgeCompleted && !participant.completion_cleaned &&
          (participant.payload_kind == OperationParticipantPayloadKind::kMotion ||
           participant.finishes_current_gripper_transaction())) {
        targets.push_back(ControlTarget{participant_state.participant_id,
                                        participant.engine,
                                        participant.finishes_current_gripper_transaction()
                                            ? participant.preparation_id : participant.subordinate_id,
                                        participant.payload_kind,
                                        participant.binding.value().command_target_id.value(),
                                        participant.subordinate_generation});
      } else if (control == OperationControlKind::kReset && !no_effect_preparation_retirement &&
                 !participant.permanent_preparation_no_effect() && participant.subordinate_id != 0U &&
                 (participant.prepared_dispatch_released ||
                  (participant.payload_kind == OperationParticipantPayloadKind::kMotion &&
                   ((participant.stop_cancelled_pre_dispatch &&
                     active_operation->state.stop_event_id.has_value()) ||
                    failed_preparation_retirement)))) {
        targets.push_back(ControlTarget{participant_state.participant_id,
                                        participant.engine,
                                        participant.subordinate_id,
                                        participant.payload_kind,
                                        participant.binding.value().command_target_id.value(),
                                        participant.subordinate_generation});
      }
    }
    if (no_effect_preparation_retirement && !targets.empty())
      return reject<OperationControlAcceptedDTO>(ErrorReason::operation_effect_in_flight);
    const auto accepted_at_ns = clock_.now();
    accepted = OperationControlAcceptedDTO{request.request_context.request_key,
                                           RequestReplayStatusDTO::kAcceptedNew,
                                           request.operation_id,
                                           current_revision,
                                           control,
                                           next_revision,
                                           accepted_at_ns};
    accepted_state = active_operation->state;
    accepted_state->operation_revision = next_revision;
    accepted_state->updated_at_ns = accepted_at_ns;
    stamp_operation_capture_locked(*active_operation, *accepted_state);
    active_operation->pending_control = PendingOperationControl{
        accepted, targets.size(), 0U, std::nullopt, false, false, request.execution_scope};
    control_replay_ledger_.erase_if([&](const ControlReplayEntry& entry) {
      return entry.accepted.operation_id == request.operation_id;
    });
    control_replay_ledger_.push_back(ControlReplayEntry{request, accepted});
    // Accepted in this section: recorded, applied, then its effects follow.
    post_journal_record_locked(
        JournalRecord{JournalControlAccepted{request, accepted, *accepted_state},
                      "control_accepted", request.request_context.request_key});
    const auto terminal_stop_result = active_operation->terminal_stop_result();
    auto owner_rows =
        retained_owner_rows(active_operation->participants, resource_slots_->coherent_snapshot());
    if (!owner_rows.ok()) {
      active_operation->pending_control.reset();
      return Result<OperationControlAcceptedDTO>::Ok(accepted);
    }
    auto revised =
        owner_rows.value().empty()
            ? Result<std::vector<ResourceSlotOwnerDTO>>::Ok(std::vector<ResourceSlotOwnerDTO>{})
            : resource_slots_->revise_owner_batch(owner_rows.value(),
                                                  accepted.operation_revision_after_acceptance);
    if (!revised.ok()) {
      active_operation->state.state = OperationStateKind::kInterventionRequired;
      active_operation->state.updated_at_ns = clock_.now();
      active_operation->pending_control.reset();
      return Result<OperationControlAcceptedDTO>::Ok(accepted);
    }
    for (const auto& revised_owner : revised.value()) {
      const auto participant = std::find_if(
          active_operation->participants.begin(), active_operation->participants.end(),
          [&](const auto& candidate) {
            return candidate.slot_owner.participant_id == revised_owner.participant_id;
          });
      if (participant == active_operation->participants.end()) {
        continue;
      }
      participant->slot_owner = revised_owner;
    }
    active_operation->state = *accepted_state;
    if (active_operation->runtime_scale_status.has_value()) {
      active_operation->runtime_scale_status->operation_revision =
          accepted.operation_revision_after_acceptance;
      active_operation->runtime_scale_status->updated_at_ns = accepted.accepted_at_ns;
    }
    if (control == OperationControlKind::kReset) {
      if (reset_already_terminal || terminal_stop_result.has_value()) {
        // Any terminal Stop outcome is reset the same way (as `main`).
        active_operation->pending_control->superseded_by_stop = false;
        settle_without_effect = targets.empty();
      } else if (active_operation->state.stop_event_id.has_value()) {
        active_operation->pending_control->superseded_by_stop = true;
        defer_effects_to_stop = true;
      } else {
        reset_stop = StopOperationTargetDTO{active_operation->state.operation_id,
                                            active_operation->state.operation_revision};
      }
    } else if (control == OperationControlKind::kAcknowledgeCompleted && targets.empty()) {
      settle_without_effect = true;
    }
    // A control without effects has dispatched all (none) of them: releasing
    // the commit guard settles it, or the end of the work still in flight does.
    if (!defer_effects_to_stop && !reset_stop.has_value()) {
      active_operation->pending_control->effects_dispatched = true;
    }
  }

  commit.release();
  if (defer_effects_to_stop || settle_without_effect) {
    return Result<OperationControlAcceptedDTO>::Ok(accepted);
  }
  if (reset_stop.has_value()) {
    // S15: the Reset's Stop of its own operation. A Stop is never refused.
    StopRequest stop_request;
    stop_request.request_key = mint_kernel_request_key();
    stop_request.kind = StopKind::kOperationReset;
    stop_request.selector = StopSelectorKind::kOperations;
    stop_request.operations = std::span<const StopOperationTargetDTO>(&*reset_stop, 1U);
    stop_request.source_label = "kernel.operation_control";
    stop_request.reason = "operation_reset";
    stop_request.attribution_rank = StopAttribution{StopAttributionClass::kOperator, 0, 0U};
    (void)submit_stop(stop_request);
    return Result<OperationControlAcceptedDTO>::Ok(accepted);
  }

  for (const auto& target : targets) {
    auto started = operation_control_executor_->TryStart(OperationControlEffectRequest{
        target.engine, request.operation_id, target.participant_id,
        accepted.operation_revision_after_acceptance, control, target.subordinate_id,
        target.payload_kind, target.command_target, target.subordinate_generation});
    if (started.status == OperationControlEffectStartStatus::kStarted) {
      continue;
    }
    CompleteOperationControlEffect(OperationControlEffectResult{
        request.operation_id, target.participant_id, accepted.operation_revision_after_acceptance,
        control, false,
        MakeError(ErrorCode::kInvariantViolation, ErrorReason::operation_control_effect_handoff_failed)});
  }
  return Result<OperationControlAcceptedDTO>::Ok(accepted);
}

void ResourceAddressedExecutionKernel::note_completed_retirement_locked(
    ActiveOperation& operation) noexcept {
  // OD-450: the controller-reported completion (or a pneumatic final
  // failure, consumed without Reset) is settled by the Kernel itself. The
  // settlement's own gates (an effect, I/O-rule response, reconciliation or
  // Stop still in flight) decide when; each site that clears one of them
  // marks the operation again.
  if (operation.pending_control.has_value() || operation.retirement_due) return;
  if (operation.state.state != OperationStateKind::kCompleted && !operation.pneumatic_final_failure() &&
      !operation.stopped_before_subordinate_preparation())
    return;
  operation.retirement_due = true;
}

void ResourceAddressedExecutionKernel::retire_completed_operations() noexcept {
  // One pass per thread at a time: a settlement's own gate release lands
  // here again and leaves the rest to the running pass.
  thread_local bool retiring = false;
  if (retiring) return;
  retiring = true;
  const ScopeExit done([] { retiring = false; });
  {
    std::uint64_t pass{};
    {
      std::lock_guard state_lock(state_mutex_);
      pass = ++retirement_pass_counter_;
    }
    for (;;) {
      std::optional<OperationNumber> operation_id;
      OperationRevision revision{0U};
      RequestKey key{};
      bool manual = false;
      OperationControlKind control = OperationControlKind::kAcknowledgeCompleted;
      {
        std::lock_guard state_lock(state_mutex_);
        for (auto& [id, operation] : active_operations_) {
          if (!operation->retirement_due) continue;
          // A gate held on this thread or another: its release marks the
          // operation again and retires it.
          if (operation->ordinary_commit_in_flight) continue;
          // Tried once per pass. A try refused for a gate still in flight is
          // marked again by its own commit gate's release; trying it again in
          // this pass would spin, e.g. while this thread's caller holds the
          // reconciliation claim that refused it. A later pass (after the
          // gate clears) retires it.
          if (operation->retirement_pass == pass) continue;
          operation->retirement_pass = pass;
          operation->retirement_due = false;
          const bool stopped_unprepared = operation->stopped_before_subordinate_preparation();
          if (operation->pending_control.has_value() ||
              (operation->state.state != OperationStateKind::kCompleted &&
               !operation->pneumatic_final_failure() && !stopped_unprepared))
            continue;
          operation_id = id;
          revision = operation->state.operation_revision;
          key = owned_kernel_request_key(operation->manual_settlement_key, revision);
          manual = operation->manual;
          control = stopped_unprepared ? OperationControlKind::kReset
                                       : OperationControlKind::kAcknowledgeCompleted;
          break;
        }
      }
      if (!operation_id.has_value()) break;
      const OperationControlRequestDTO request{
          {key, manual ? "kernel.manual_settlement" : "kernel.completion_settlement"},
          *operation_id,
          revision,
          control == OperationControlKind::kReset
              ? "retire the pre-preparation stopped operation"
              : "retire the controller-completed operation",
          {}};
      // A refusal leaves the operation marked (a try without the commit gate
      // and the gate's release both mark it) for a later pass: the site that clears its gate
      // (effect, I/O-rule response, reconciliation or Stop in flight) runs one.
      static_cast<void>(apply_control(request, control, manual, true));
    }
  }
}

void ResourceAddressedExecutionKernel::settle_completed_control_locked(
    const OperationNumber& operation_id) {
  auto* operation = find_active_operation_locked(operation_id);
  if (operation == nullptr) return;
  // A claim cleared: an ended operation's assessment may be decided now. A
  // running one's is published only if it changed under the claim: the
  // reconcile pass claims it on every pass, and must not start the next one.
  if (terminal(operation->state.state) || operation->recovery_assessment_changed)
    mark_recovery_assessment_locked(*operation);
  if (!operation->pending_control.has_value()) {
    // OD-450: a gate that held a completed operation's settlement cleared.
    note_completed_retirement_locked(*operation);
    return;
  }
  const auto& pending = *operation->pending_control;
  if (pending.effects_dispatched &&
      pending.completed_effects == pending.expected_effects && !pending.first_failure.has_value() &&
      (pending.accepted.control == OperationControlKind::kReset ||
       pending.accepted.control == OperationControlKind::kAcknowledgeCompleted)) {
    (void)settle_control_operation_locked(operation_id, pending.accepted.control);
  }
}

void ResourceAddressedExecutionKernel::wake_stop_after_preparation_borrow_locked(
    const OperationNumber& operation_id) noexcept {
  // A Stop pass that observed a Prepare call or prepared read still in flight
  // armed only its outer deadline and waits for that borrow to end. Each
  // borrow release wakes the owning Stop in the same lock hold, so a wakeup
  // published while the borrow was still held cannot be its last one.
  const auto* operation = find_active_operation_locked(operation_id);
  if (operation == nullptr || !operation->state.stop_event_id.has_value()) return;
  for (const auto& participant : operation->participants)
    (void)wake_participant_stop_locked(participant);
}

OperationStateDTO ResourceAddressedExecutionKernel::capture_control_failure_locked(
    ActiveOperation& operation) {
  operation.state.state = OperationStateKind::kInterventionRequired;
  operation.state.updated_at_ns = clock_.now();
  for (const auto& participant : operation.participants) {
    if (!participant.last_subordinate_error.has_value()) continue;
    for (auto& row : operation.state.participants) {
      if (row.participant_id == participant.slot_owner.participant_id) {
        row.state = OperationStateKind::kInterventionRequired;
        row.terminal_error = participant.last_subordinate_error;
        break;
      }
    }
  }
  stamp_operation_capture_locked(operation, operation.state);
  return operation.state;
}

void ResourceAddressedExecutionKernel::clear_motion_continuation_locked(
    const ActiveOperation& operation) {
  if (!program_cycle_claim_run_ ||
      program_cycle_claim_run_->program_run_id != operation.state.program_run_id)
    return;
  for (const auto& participant : operation.participants) {
    if (!participant.continuation || participant.continuation_node_index >=
                                         program_cycle_claim_run_->motion_continuations.size())
      continue;
    auto& slot =
        program_cycle_claim_run_->motion_continuations[participant.continuation_node_index];
    if (slot && slot->intent == participant.continuation) slot.reset();
  }
}

Result<void> ResourceAddressedExecutionKernel::settle_control_operation_locked(
    const OperationNumber& operation_id, const OperationControlKind control) {
  auto* operation = find_active_operation_locked(operation_id);
  if (operation == nullptr || !operation->pending_control.has_value() ||
      operation->pending_control->accepted.control != control) {
    return reject<void>(ErrorReason::operation_control_settlement_missing, ErrorCode::kInvariantViolation);
  }
  if (operation->has_pending_io_rule_response() ||
      operation->blend_successor || operation->takeover_advance_in_flight || !operation->pending_motion_takeover.empty() ||
      !operation->next_motion_takeover.empty() || operation->ordinary_commit_in_flight ||
      operation->pre_dispatch_cancellation_in_flight ||
      operation->dispatch_effect_in_flight() || operation->reconciliation_in_flight() ||
      std::any_of(operation->participants.begin(), operation->participants.end(),
                  [](const auto& participant) {
                    return participant.preparation_borrow_in_flight();
                  })) {
    return Result<void>::Ok();
  }
  if (control == OperationControlKind::kAcknowledgeCompleted &&
      operation->state.state != OperationStateKind::kCompleted &&
      !operation->pneumatic_final_failure()) {
    return reject<void>(ErrorReason::operation_acknowledgement_state_changed, ErrorCode::kInvalidStateTransition);
  }
  if (control != OperationControlKind::kAcknowledgeCompleted &&
      control != OperationControlKind::kReset) {
    return reject<void>(ErrorReason::operation_control_settlement_kind_invalid, ErrorCode::kInvalidRequest);
  }
  if (operation->state.stop_event_id.has_value()) {
    const auto terminal_stop = operation->terminal_stop_result();
    if (!terminal_stop.has_value()) {
      // Terminal provider feedback alone cannot release Stop-owned resources.
      return Result<void>::Ok();
    }
    const auto outcome = *terminal_stop;
    // A Reset completes after any terminal Stop outcome (its effect has
    // hard-stopped and retired the execution, as `main`).
    if (control != OperationControlKind::kReset &&
        outcome == StopEventResult::kSomeFailed) {
      // Consume the exact cleanup result, but never use it to release a
      // resource whose newer Stop still requires containment/reconciliation.
      operation->state.state = OperationStateKind::kInterventionRequired;
      operation->pending_control.reset();
      mark_recovery_assessment_locked(*operation);
      note_operation_change_locked();
      return Result<void>::Ok();
    }
  }
  return retire_operation_ownership_locked(operation_id, true);
}

Result<void> ResourceAddressedExecutionKernel::retire_operation_ownership_locked(
    const OperationNumber& operation_id, const bool clear_continuation,
    const bool discard_node_continuations,
    std::shared_ptr<const OperationRecoveryProjectionDTO> recovery) {
  auto* operation = find_active_operation_locked(operation_id);
  if (!operation)
    return reject<void>(ErrorReason::operation_not_resident, ErrorCode::kMissingReference);
  if (operation->has_pending_io_rule_response() ||
      operation->blend_successor || operation->takeover_advance_in_flight || !operation->pending_motion_takeover.empty() ||
      !operation->next_motion_takeover.empty())
    return reject<void>(ErrorReason::operation_effect_in_flight, ErrorCode::kInvalidStateTransition);
  const auto rules_retired = retire_io_rules_locked(*operation);
  if (!rules_retired.ok()) return rules_retired;
  auto owner_rows =
      retained_owner_rows(operation->participants, resource_slots_->coherent_snapshot());
  if (!owner_rows.ok()) {
    return Result<void>::Err(owner_rows.error());
  }
  if (!owner_rows.value().empty()) {
    auto released = resource_slots_->release_batch(owner_rows.value());
    if (!released.ok()) {
      return released;
    }
  }
  operation->pending_control.reset();
  if (!recovery && operation->state.stop_event_id)
    recovery = retirement_recovery_locked(*operation);
  if (clear_continuation) clear_motion_continuation_locked(*operation);
  if (discard_node_continuations && program_cycle_claim_run_ && program_cycle_claim_run_->capture &&
      program_cycle_claim_run_->program_run_id == operation->state.program_run_id) {
    const auto& table = *program_cycle_claim_run_->capture->table;
    for (const auto& participant : operation->state.participants) {
      if (!participant.execution_scope) continue;
      const auto node = std::lower_bound(
          table.nodes.begin(), table.nodes.end(), participant.execution_scope->node_instance_id,
          [](const auto& row, const auto& id) { return row.instance_id < id; });
      if (node == table.nodes.end() ||
          node->instance_id != participant.execution_scope->node_instance_id)
        continue;
      const auto index = static_cast<std::size_t>(node - table.nodes.begin());
      if (index < program_cycle_claim_run_->motion_continuations.size()) {
        auto& slot = program_cycle_claim_run_->motion_continuations[index];
        if (slot &&
            (slot->operation_id == operation_id || slot->origin == *participant.execution_scope))
          slot.reset();
      }
    }
  }
  // §4.2: an uncontained participant leaves its node's `failed` counter
  // with the operation (Reset or Recover clear the uncontained mark).
  for (const auto& participant : operation->participants)
    if (participant.stop.phase == StopPhase::kFailed)
      count_participant_phase_locked(participant, StopPhase::kFailed, std::nullopt);
  {
    auto retained = operation->state;
    fill_participant_stop_observations(operation->participants, retained);
    if (recovery && (recovery->operation_revision != retained.operation_revision ||
                     recovery->stop_event_id != retained.stop_event_id))
      recovery.reset();
    retain_historical_operation_locked(std::move(retained), std::move(recovery));
  }
  active_operations_.erase(operation_id);
  note_operation_change_locked();
  return Result<void>::Ok();
}

void ResourceAddressedExecutionKernel::OperationControlEffectCompleted(
    BoundedOperationControlExecutor& executor, const OperationControlEffectHandle handle) noexcept {
  try {
    auto taken = executor.TryTake(handle);
    if (taken.status == OperationControlEffectTakeStatus::kCompleted ||
        taken.status == OperationControlEffectTakeStatus::kInfrastructureFailure) {
      // The moved result no longer needs its bounded worker slot. Make that
      // lane reusable before publishing free resources or retry eligibility.
      if (executor.Release(handle) != OperationControlEffectReleaseStatus::kReleased ||
          !taken.result.has_value()) {
        return;
      }
      CompleteOperationControlEffect(std::move(*taken.result));
    }
  } catch (...) {
  }
}

OperationStateDTO ResourceAddressedExecutionKernel::publish_settlement_fault_locked(
    ActiveOperation& operation) {
  // A cleanup fault is a successor current state, not a replacement of the
  // immutable physical Stop outcome. Reuse the existing operation revision
  // so delayed durable projections have a causal order even at equal clocks.
  auto owners = retained_owner_rows(operation.participants, resource_slots_->coherent_snapshot());
  if (owners.ok() && operation.state.operation_revision.value() < kMaximumKernelJsonInteger) {
    const OperationRevision next(operation.state.operation_revision.value() + 1U);
    auto revised = owners.value().empty()
                       ? Result<std::vector<ResourceSlotOwnerDTO>>::Ok({})
                       : resource_slots_->revise_owner_batch(owners.value(), next);
    if (revised.ok()) {
      for (const auto& owner : revised.value()) {
        const auto participant = std::find_if(
            operation.participants.begin(), operation.participants.end(),
            [&](const auto& row) { return row.slot_owner.participant_id == owner.participant_id; });
        if (participant != operation.participants.end()) participant->slot_owner = owner;
      }
      operation.state.operation_revision = next;
      if (operation.runtime_scale_status.has_value())
        operation.runtime_scale_status->operation_revision = next;
    }
  }
  operation.state.state = OperationStateKind::kInterventionRequired;
  operation.state.updated_at_ns = clock_.now();
  operation.pending_control.reset();
  stamp_operation_capture_locked(operation, operation.state);
  return operation.state;
}

void ResourceAddressedExecutionKernel::CompleteOperationControlEffect(
    OperationControlEffectResult result) noexcept {
  const char* const failure_reason = result.control == OperationControlKind::kReset
                                         ? "operation_reset_failed"
                                         : "operation_acknowledge_completed_failed";
  // The settlement fault is applied and posted in the section that makes it.
  const auto publish_settlement_failure = [&](ActiveOperation& operation) {
    post_operation_state_locked(
        operation,
        JournalOperationState{publish_settlement_fault_locked(operation), std::nullopt,
                              failure_reason, {}},
        failure_reason);
  };
  try {
    [&] {
      std::lock_guard state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(result.operation_id);
      if (operation == nullptr || !operation->pending_control.has_value() ||
          operation->pending_control->accepted.control != result.control ||
          operation->pending_control->accepted.operation_revision_after_acceptance !=
              result.operation_revision) {
        return;
      }
      auto& pending = *operation->pending_control;
      const auto participant = std::find_if(
          operation->participants.begin(), operation->participants.end(), [&](const auto& value) {
            return value.slot_owner.participant_id == result.participant_id;
          });
      if (participant == operation->participants.end() ||
          pending.completed_effects >= pending.expected_effects) {
        return;
      }
      // OD-450 (2): a cleanup refused only for now is started again on the
      // operation's next state change, never turned into a fault.
      // Retryable for now: a pneumatic command not yet final, or the
      // engine's completed evidence still being published.
      const auto retryable = [&] {
        if (result.control != OperationControlKind::kAcknowledgeCompleted || !result.error) return false;
        return HasReason(*result.error, ErrorReason::pneumatic_command_not_final) ||
               HasReason(*result.error, ErrorReason::terminal_publication_in_progress);
      };
      if (result.accepted && result.control == OperationControlKind::kAcknowledgeCompleted)
        participant->completion_cleaned = true;
      if (!result.accepted && retryable()) {
        pending.retry_refused = true;
      } else if (!result.accepted) {
        const auto failure = result.error.value_or(
            MakeError(ErrorCode::kExecutionRejected, ErrorReason::subordinate_control_rejected));
        participant->last_subordinate_error = failure;
        const auto public_participant = std::find_if(
            operation->state.participants.begin(), operation->state.participants.end(),
            [&](const auto& row) { return row.participant_id == result.participant_id; });
        if (public_participant != operation->state.participants.end()) {
          public_participant->terminal_error = failure;
          public_participant->state = OperationStateKind::kInterventionRequired;
          stamp_operation_capture_locked(*operation, operation->state);
          note_operation_change_locked();
        }
        if (!pending.first_failure.has_value()) {
          pending.first_failure = failure;
        }
      }
      if (result.accepted && result.retirement_recovery && operation->state.stop_event_id)
        participant->stop_work.retirement_recovery = *result.retirement_recovery;
      ++pending.completed_effects;
      const bool ordinary_ack = result.control == OperationControlKind::kAcknowledgeCompleted &&
                                operation->ordinary_pneumatic_acknowledgement();
      const bool awaiting_stop = operation->state.stop_event_id.has_value() &&
                                 !operation->terminal_stop_result().has_value();
      const bool superseded_by_stop =
          (pending.superseded_by_stop || operation->state.stop_event_id.has_value()) &&
          (!ordinary_ack || awaiting_stop);
      if (superseded_by_stop && result.control != OperationControlKind::kReset) {
        // Retain the exact control failure until the Stop terminal handoff.
        // No provider call runs under the state lock.
        if (operation->terminal_stop_result().has_value() &&
            pending.completed_effects == pending.expected_effects) {
          operation->pending_control.reset();
          mark_recovery_assessment_locked(*operation);
          note_operation_change_locked();
        }
      } else if (pending.completed_effects != pending.expected_effects) {
        // Terminal Reset/ACK cleanup waits for every effect.
        return;
      } else if (result.control == OperationControlKind::kReset) {
        if (pending.first_failure.has_value()) {
          if (operation->state.stop_event_id.has_value() &&
              !operation->terminal_stop_result().has_value()) {
            // The end of the operation's Stop will publish this completed fault;
            // do not race its same-revision intermediate state with a write.
            return;
          }
          // Persist the failure in the existing owner state. A clean terminal
          // state would let an automatic owner repeatedly retry settlement.
          publish_settlement_failure(*operation);
        } else {
          (void)settle_control_operation_locked(result.operation_id, result.control);
        }
        return;
      } else if (!pending.first_failure.has_value() && pending.retry_refused) {
        // OD-450 (2): the operation stays Completed and resident; its next
        // state change marks it for the Kernel's settlement again.
        operation->pending_control.reset();
        mark_recovery_assessment_locked(*operation);
        note_operation_change_locked();
        return;
      } else if (!pending.first_failure.has_value()) {
        (void)settle_control_operation_locked(result.operation_id, result.control);
        return;
      } else if (!superseded_by_stop) {
        // This known operation retains its exact resource reservation until
        // explicit owner reconciliation. Do not turn a scoped settlement
        // failure into the permanent cell-wide invariant-failure latch.
        publish_settlement_failure(*operation);
      }
    }();
  } catch (...) {
  }
}

Result<std::optional<ResolvedManualProgramHandover>>
ResourceAddressedExecutionKernel::get_manual_program_handover(const OperationIntentDTO& intent) {
  // Stabilize the physical registration inventory without taking Stop's lock
  // across resolution, allocation or the potentially large captured table.
  std::lock_guard submission_lock(submission_mutex_);
  return resolve_manual_program_handover(intent);
}

Result<ResolvedManualControlAvailability>
ResourceAddressedExecutionKernel::get_manual_control_availability(
    const OperationIntentDTO& intent) {
  using Reply = Result<ResolvedManualControlAvailability>;
  std::lock_guard submission_lock(submission_mutex_);
  const auto valid = validate_operation_intent(intent);
  if (!valid.ok()) return Reply::Err(valid.error());
  if (intent.participants.front().execution_scope)
    return reject<ResolvedManualControlAvailability>(ErrorReason::manual_handover_intent_invalid);
  const auto found = resolve_registration(intent, 0U);
  if (!found.ok()) return Reply::Err(found.error());
  if (!found.value().intrinsic_direct_control)
    return reject<ResolvedManualControlAvailability>(ErrorReason::direct_control_product_mismatch);
  ResolvedManualControlAvailability result;
  const auto unavailable = [&](const ErrorDTO& error) {
    result.unavailable_reason =
        error.reason ? std::string(link::EnumNameErrorReason(*error.reason)) : error.code;
    result.cleanup_required = false;
    return Reply::Ok(std::move(result));
  };
  auto resolved = resolve_manual_program_handover(found.value());
  if (!resolved.ok()) return unavailable(resolved.error());
  result.handover = std::move(resolved.value());
  auto& handover = result.handover;
  std::optional<CellAdmissionClaimGeneration> parent;
  if (handover) parent = handover->capture.claim_generation;
  // Keep the same admission -> state ordering as actual claim acquisition.
  // Stop bypasses this ordinary read just as it bypasses the claim write.
  std::lock_guard admission_lock(admission_lock_);
  const auto ready = cell_admission_owner_->CheckManualCellAdmissionReadiness(parent);
  if (!ready.ok()) return unavailable(ready.error());
  const auto& binding = found.value().binding.value();
  if (!binding.control_path || !found.value().stop_readiness)
    return unavailable(MakeError("manual_control_not_ready"));
  const auto& control = *binding.control_path;
  const auto route = runtime_route_configuration_readbacks_.find(control.control_domain_id);
  if (runtime_route_configuration_publication_required_.contains(control.control_domain_id) ||
      (route != runtime_route_configuration_readbacks_.end() &&
       (!route->second.operation_admission_open ||
        route->second.active_configuration.active_control_configuration_id !=
            control.active_control_configuration_id ||
        route->second.active_configuration.active_control_configuration_generation !=
            control.active_control_configuration_generation)))
    return unavailable(MakeError("runtime_route_configuration_not_ready"));
  if (auto refusal = component_command_refusal_locked(found.value()); refusal.has_value())
    return unavailable(*refusal);
  std::vector<ResourceId> resources;
  resources.reserve(binding.resources.size());
  for (const auto& resource : binding.resources) resources.push_back(resource.resource_id);
  std::sort(resources.begin(), resources.end());
  std::lock_guard state_lock(state_mutex_);
  if (motion_admission_closed_locked())
    return unavailable(MakeError("motion_admission_closed"));
  if (handover) {
    const auto held = validate_manual_program_handover_locked(*handover);
    if (!held.ok()) return unavailable(held.error());
  } else if (program_cycle_claim_run_) {
    return unavailable(MakeError("manual_handover_scope_stale"));
  }
  for (const auto& [id, operation] : active_operations_) {
    (void)id;
    const bool overlaps =
        std::any_of(operation->participants.begin(), operation->participants.end(),
                    [&](const auto& participant) {
                      return participant.engine == found.value().engine ||
                             std::any_of(participant.resources.begin(), participant.resources.end(),
                                         [&](const auto& resource) {
                                           return std::binary_search(resources.begin(),
                                                                     resources.end(), resource);
                                         });
                    });
    if (!overlaps) continue;
    const bool settled =
        operation->terminal_stop_result() == StopEventResult::kStopped ||
        // A non-motion-only operation's Stop raised only its revision (base).
        operation->terminal_stop_result() == StopEventResult::kNoEffect ||
        operation->state.state == OperationStateKind::kCompleted ||
        operation->state.state == OperationStateKind::kCancelledPreDispatch;
    if (!handover || operation->intent.program_run_id != handover->capture.program_run_id ||
        !settled || operation->dispatch_effect_in_flight() ||
        operation->recovery_effect_in_flight || operation->pending_control ||
        operation->stop_effect_in_flight)
      return unavailable(MakeError("manual_control_target_busy"));
    result.cleanup_required = true;
  }
  result.available = true;
  return Reply::Ok(std::move(result));
}

Result<std::optional<ResolvedManualProgramHandover>>
ResourceAddressedExecutionKernel::resolve_manual_program_handover(
    const OperationIntentDTO& intent) {
  using Reply = Result<std::optional<ResolvedManualProgramHandover>>;
  const auto valid = validate_operation_intent(intent);
  if (!valid.ok()) return Reply::Err(valid.error());
  if (intent.participants.front().execution_scope) {
    return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::manual_handover_intent_invalid);
  }
  auto manual = resolve_registration(intent, 0U);
  if (!manual.ok()) return Reply::Err(manual.error());
  if (!manual.value().intrinsic_direct_control) {
    return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::direct_control_product_mismatch);
  }
  return resolve_manual_program_handover(manual.value());
}

Result<std::optional<ResolvedManualProgramHandover>>
ResourceAddressedExecutionKernel::resolve_manual_program_handover(
    const RuntimeParticipantExecutionRegistration& registration) {
  using Reply = Result<std::optional<ResolvedManualProgramHandover>>;
  std::optional<ResolvedManualProgramHandover> captured;
  {
    std::lock_guard lock(state_mutex_);
    if (motion_admission_closed_locked()) {
      return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::motion_admission_closed);
    }
    if (!program_cycle_claim_run_) return Reply::Ok(std::nullopt);
    const auto& parent = *program_cycle_claim_run_;
    if (!parent.capture || !parent.capture->binding) {
      return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::manual_handover_capture_unavailable);
    }
    // L8: no manual handover while the claimed run is frozen (Halt, runner
    // loss, Forced Program End) until Execute or Reset.
    if (!manual_handover_allowed_locked()) {
      return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::manual_handover_program_halted);
    }
    captured.emplace(ResolvedManualProgramHandover{*parent.capture, hold_revision_, {}});
  }
  auto& result = *captured;

  std::map<ProgramTargetReferenceDTO, bool> conflicts;
  const auto& targets = result.capture.binding->target_bindings;
  const auto& nodes = result.capture.table->nodes;
  const auto& manual_resources = registration.binding.value().resources;
  for (std::size_t index = 0U; index < nodes.size(); ++index) {
    bool selected = false;
    for (const auto& effect : nodes[index].target_effects) {
      if (!effect.effectful) continue;
      auto cached = conflicts.find(effect.target);
      if (cached == conflicts.end()) {
        const auto target = std::lower_bound(
            targets.begin(), targets.end(), effect.target,
            [](const auto& row, const auto& id) { return row.target < id; });
        if (target == targets.end() || target->target != effect.target) {
          return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::manual_handover_target_unresolved);
        }
        bool found = false;
        bool overlap = false;
        for (const auto& registration : registrations_) {
          const auto& binding = registration.binding.value();
          if (binding.controllable_component_id != target->target.component_id ||
              binding.command_target_id != target->target.command_target_id)
            continue;
          found = true;
          overlap =
              overlap ||
              std::any_of(
                  binding.resources.begin(), binding.resources.end(), [&](const auto& resource) {
                    return std::any_of(manual_resources.begin(), manual_resources.end(),
                                       [&](const auto& manual_resource) {
                                         return resource.resource_id == manual_resource.resource_id;
                                       });
                  });
        }
        if (!found) {
          return reject<std::optional<ResolvedManualProgramHandover>>(ErrorReason::manual_handover_target_unresolved);
        }
        cached = conflicts.emplace(effect.target, overlap).first;
      }
      selected = selected || cached->second;
    }
    if (selected) result.producer_node_indices.push_back(static_cast<std::uint32_t>(index));
  }

  {
    std::lock_guard lock(state_mutex_);
    const auto valid_hold = validate_manual_program_handover_locked(result);
    if (!valid_hold.ok()) return Reply::Err(valid_hold.error());
  }
  return Reply::Ok(std::move(result));
}

Result<void> ResourceAddressedExecutionKernel::validate_manual_program_handover_locked(
    const ResolvedManualProgramHandover& result) const {
  if (motion_admission_closed_locked() ||
      !program_cycle_claim_run_ ||
      program_cycle_claim_run_->claim_generation != result.capture.claim_generation ||
      !program_cycle_claim_run_->capture ||
      program_cycle_claim_run_->capture->table != result.capture.table ||
      program_cycle_claim_run_->capture->binding != result.capture.binding) {
    return reject<void>(ErrorReason::manual_handover_scope_stale);
  }
  // L8 (APPROVED O2): refused while the claimed run is frozen.
  if (!manual_handover_allowed_locked()) {
    return reject<void>(ErrorReason::manual_handover_program_halted);
  }
  if (hold_revision_ != result.hold_revision) {
    return reject<void>(ErrorReason::manual_handover_scope_stale);
  }
  const auto& run = *program_cycle_claim_run_;
  for (const auto index : result.producer_node_indices) {
    if (index >= run.hold.node_hold.size())
      return reject<void>(ErrorReason::manual_handover_producer_not_held);
    // Ready producers never started, so they are as quiet as Held ones.
    const auto state = node_display_state_locked(run, index);
    if (state == ProgramNodeHoldStateDTO::kStopping)
      return reject<void>(ErrorReason::manual_handover_stop_unsettled);
    if (state != ProgramNodeHoldStateDTO::kHeld && state != ProgramNodeHoldStateDTO::kReady)
      return reject<void>(ErrorReason::manual_handover_producer_not_held);
  }
  return Result<void>::Ok();
}

namespace {
void prepare_scope_groups(ProgramExecutionScopeStateDTO& scope, const ProgramExecutionTableDTO& table) {
  scope.group_release_block_reasons.reserve(table.named_selections.size());
  for (const auto& group : table.named_selections)
    scope.group_release_block_reasons.push_back({group.group_id, std::nullopt});
}
}  // namespace

Result<void> ResourceAddressedExecutionKernel::register_program_run_capture(
    ProgramRunExecutionCaptureDTO capture) {
  const auto bounded = [](const auto& id) {
    return !id.empty() && id.value().size() <= 128U && id.value().find('\0') == std::string::npos;
  };
  if (!capture.program_run_id.nonzero() ||
      !bounded(capture.program_revision) || !bounded(capture.program_binding_id) ||
      !bounded(capture.retained_bundle_id) || !bounded(capture.graph_revision) ||
      !capture.claim_generation.nonzero() || capture.table == nullptr || !capture.binding ||
      capture.table->nodes.empty() || capture.table->nodes.size() > kMaxProgramTreeNodes ||
      capture.table->named_selections.size() > kMaxProgramExecutionGroups) {
    return reject<void>(ErrorReason::program_execution_capture_invalid, ErrorCode::kInvalidRequest);
  }
  if (capture.binding->program_binding_id != capture.program_binding_id ||
      capture.binding->program_revision != capture.program_revision ||
      capture.binding->retained_bundle_id != capture.retained_bundle_id ||
      capture.binding->graph_revision != capture.graph_revision) {
    return reject<void>(ErrorReason::program_execution_capture_binding_mismatch, ErrorCode::kInvalidRequest);
  }
  // This validates a trusted composition input once, outside Stop/admission
  // ordering. Artifact provenance remains the sealed Program/Binding owner's
  // responsibility; a public client never supplies this table.
  std::size_t effect_count = 0U;
  for (std::size_t index = 0U; index < capture.table->nodes.size(); ++index) {
    const auto& node = capture.table->nodes[index];
    if (!bounded(node.instance_id) || node.owner_api.empty() || node.owner_api.size() > 128U ||
        node.preemption_priority > 100U ||
        (index > 0U && !(capture.table->nodes[index - 1U].instance_id < node.instance_id)) ||
        node.target_effects.size() > kMaxProgramTargetEffects - effect_count) {
      return reject<void>(ErrorReason::program_execution_capture_nodes_invalid, ErrorCode::kInvalidRequest);
    }
    if ((node.effective_operator_stop_policy != ProgramOperatorStopPolicy::kHold &&
         node.effective_operator_stop_policy != ProgramOperatorStopPolicy::kContinue) ||
        (node.parent_node_index && *node.parent_node_index >= capture.table->nodes.size()))
      return reject<void>(ErrorReason::program_execution_capture_nodes_invalid, ErrorCode::kInvalidRequest);
    effect_count += node.target_effects.size();
    for (std::size_t effect = 0U; effect < node.target_effects.size(); ++effect) {
      const auto& value = node.target_effects[effect];
      if (!bounded(value.target.component_id) || !bounded(value.target.command_target_id) || !bounded(value.capability_id) ||
          (effect > 0U && !(std::tie(node.target_effects[effect - 1U].target,
                                     node.target_effects[effect - 1U].capability_id) <
                            std::tie(value.target, value.capability_id)))) {
        return reject<void>(ErrorReason::program_execution_capture_effects_invalid, ErrorCode::kInvalidRequest);
      }
    }
  }
  std::vector<std::size_t> child_counts(capture.table->nodes.size(), 0U);
  std::vector<std::uint32_t> leaves;
  leaves.reserve(capture.table->nodes.size());
  for (const auto& node : capture.table->nodes)
    if (node.parent_node_index) ++child_counts[*node.parent_node_index];
  for (std::size_t index = 0U; index < child_counts.size(); ++index)
    if (child_counts[index] == 0U) leaves.push_back(static_cast<std::uint32_t>(index));
  for (std::size_t cursor = 0U; cursor < leaves.size(); ++cursor)
    if (const auto parent = capture.table->nodes[leaves[cursor]].parent_node_index)
      if (--child_counts[*parent] == 0U) leaves.push_back(*parent);
  if (leaves.size() != capture.table->nodes.size())
    return reject<void>(ErrorReason::program_execution_capture_nodes_invalid, ErrorCode::kInvalidRequest);
  std::size_t membership_count = 0U;
  for (std::size_t index = 0U; index < capture.table->named_selections.size(); ++index) {
    const auto& selection = capture.table->named_selections[index];
    if (!valid_program_execution_group(selection.group_id) || selection.group_id == "all" ||
        (index > 0U &&
         capture.table->named_selections[index - 1U].group_id >= selection.group_id) ||
        selection.node_indices.empty() ||
        selection.node_indices.size() > kMaxProgramExecutionMemberships - membership_count ||
        !std::is_sorted(selection.node_indices.begin(), selection.node_indices.end()) ||
        std::adjacent_find(selection.node_indices.begin(), selection.node_indices.end()) !=
            selection.node_indices.end() ||
        selection.node_indices.back() >= capture.table->nodes.size()) {
      return reject<void>(ErrorReason::program_execution_capture_selections_invalid, ErrorCode::kInvalidRequest);
    }
    membership_count += selection.node_indices.size();
  }

  const auto coordinates_current = [&](const ProgramRunExecutionCaptureDTO& capture) {
    return capture.graph_revision == stop_graph_revision_ &&
           capture.retained_bundle_id == stop_retained_bundle_id_ &&
           program_cycle_claim_run_.has_value() &&
           program_cycle_claim_run_->claim_generation == capture.claim_generation &&
           program_cycle_claim_run_->program_run_id == capture.program_run_id &&
           program_cycle_claim_run_->program_revision == capture.program_revision;
  };
  std::shared_ptr<const ProgramRunExecutionCaptureDTO> previous;
  // L6: the hold arrays are allocated here, before the lock, and moved in.
  const auto node_count = capture.table->nodes.size();
  // Only the ordinary socket needs the whole scope. The urgent reader
  // keeps one bit per named group; the built-in all group has its own flag.
  ProgramCycleClaimRun::SelectionBuffers selection_buffers;
  selection_buffers.indices.reserve(node_count);
  selection_buffers.scope.held_nodes.reserve(node_count);
  selection_buffers.scope.ending_nodes.reserve(node_count);
  selection_buffers.scope.program_held_nodes.reserve(node_count);
  prepare_scope_groups(selection_buffers.scope, *capture.table);
  selection_buffers.mask.resize((capture.table->named_selections.size() + 7U) / 8U);
  std::vector<RunNodeHold> node_hold;
  node_hold.reserve(node_count);
  for (const auto& node : capture.table->nodes) {
    const bool effectful = std::any_of(
        node.target_effects.begin(), node.target_effects.end(),
        [](const auto& effect) { return effect.effectful; });
    node_hold.push_back(effectful ? RunNodeHold::kReady : RunNodeHold::kRunning);
  }
  std::vector<std::uint16_t> stopping(node_count, 0U);
  std::vector<std::uint16_t> failed(node_count, 0U);
  std::vector<std::uint32_t> held_by_program_node(node_count, 0U);
  std::vector<std::uint64_t> selected_nodes((node_count + 63U) / 64U, 0U);
  std::vector<std::uint64_t> subtree_marks((node_count + 63U) / 64U, 0U);
  // OD-526 (1): the Stop records' group buffers for this run, swapped in
  // under the lock; the replaced ones are freed after it.
  auto stop_group_buffers =
      prepare_stop_event_group_buffers(capture.table->named_selections.size());
  auto shared_capture = std::make_shared<const ProgramRunExecutionCaptureDTO>(std::move(capture));
  std::vector<std::shared_ptr<const ProgramCycleClaimRun::MotionContinuation>> continuations(
      node_count);
  // The new node holds are a fact for the runner: raised once, after
  // state_lock is released.
  bool fence_facts_changed = false;
  const ScopeExit notify([&] {
    if (fence_facts_changed) NotifyExecutionChange(kKernelFactMarks);
  });
  {
    std::lock_guard state_lock(state_mutex_);
    if (!coordinates_current(*shared_capture)) {
      return reject<void>(ErrorReason::program_execution_capture_stale, ErrorCode::kInvalidStateTransition);
    }
    auto& run = *program_cycle_claim_run_;
    if (!run.capture) {
      if (pending_program_run_admission_ == shared_capture->program_run_id ||
          std::any_of(active_operations_.begin(), active_operations_.end(), [&](const auto& item) {
            return item.second->state.program_run_id == shared_capture->program_run_id;
          })) {
        return reject<void>(ErrorReason::program_execution_capture_late, ErrorCode::kInvalidStateTransition);
      }
      // L6: a Stop that arrived after the claim and before the capture set
      // the all-groups flag. It acts as a Stop just after the capture does
      // (G3 join): a running node becomes held, a ready node stays ready.
      if (run.hold.all_groups_held) {
        std::replace(node_hold.begin(), node_hold.end(), RunNodeHold::kRunning,
                     RunNodeHold::kHeld);
        run.hold.all_groups_held = false;
      }
      run.hold.node_hold = std::move(node_hold);
      run.selection_buffers = std::move(selection_buffers);
      run.hold.stopping = std::move(stopping);
      run.hold.failed = std::move(failed);
      run.hold.held_by_program_node = std::move(held_by_program_node);
      run.hold.selected_nodes = std::move(selected_nodes);
      // The previous run's scratch is freed after the lock (moved out).
      hold_subtree_scratch_.swap(subtree_marks);
      run.motion_continuations = std::move(continuations);
      swap_stop_event_group_buffers_locked(stop_group_buffers);
      run.capture = std::move(shared_capture);
      ++hold_revision_;
      fence_facts_changed = true;
      return Result<void>::Ok();
    }
    previous = run.capture;
  }
  // Large immutable tables are compared and released outside Stop ordering.
  const auto& candidate = *shared_capture;
  if (previous->program_binding_id != candidate.program_binding_id ||
      (previous->binding != candidate.binding &&
       (!previous->binding || !candidate.binding || *previous->binding != *candidate.binding)) ||
      (previous->table != candidate.table && *previous->table != *candidate.table)) {
    return reject<void>(ErrorReason::program_execution_capture_rebound, ErrorCode::kInvalidStateTransition);
  }
  std::lock_guard state_lock(state_mutex_);
  if (!coordinates_current(candidate) || !program_cycle_claim_run_->capture ||
      program_cycle_claim_run_->capture->table != previous->table) {
    return reject<void>(ErrorReason::program_execution_capture_stale, ErrorCode::kInvalidStateTransition);
  }
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::validate_program_node_claim(
    const ProgramNodeAdmissionEvidenceDTO& evidence) const {
  std::lock_guard state_lock(state_mutex_);
  if (motion_admission_closed_locked() ||
      !program_cycle_claim_run_.has_value() || !program_cycle_claim_run_->capture ||
      program_cycle_claim_run_->program_run_id != evidence.program_run_id ||
      program_cycle_claim_run_->claim_generation !=
          evidence.parent_program_cycle_claim_generation) {
    return reject<void>(ErrorReason::program_node_parent_not_current, ErrorCode::kInvalidStateTransition);
  }
  const auto& nodes = program_cycle_claim_run_->capture->table->nodes;
  const auto node = std::lower_bound(
      nodes.begin(), nodes.end(), evidence.node_instance_id,
      [](const auto& row, const auto& id) { return row.instance_id.value() < id; });
  if (node == nodes.end() || node->instance_id.value() != evidence.node_instance_id ||
      node->owner_api != evidence.owner_api) {
    return reject<void>(ErrorReason::program_execution_scope_unknown, ErrorCode::kInvalidRequest);
  }
  const auto& hold = program_cycle_claim_run_->hold;
  const auto index = static_cast<std::size_t>(node - nodes.begin());
  if (index >= hold.node_hold.size()) {
    return reject<void>(ErrorReason::program_execution_scope_unknown, ErrorCode::kInvalidStateTransition);
  }
  if (!program_node_effectively_running_locked(evidence.program_run_id, index) ||
      ((hold.frozen != RunFrozenLevel::kNone ||
        node_display_state_locked(*program_cycle_claim_run_, static_cast<std::uint32_t>(index)) !=
            ProgramNodeHoldStateDTO::kRunning) &&
       !program_node_non_motion_locked(evidence.program_run_id, index))) {
    // OD-448: the fence's own typed code.
    link::ErrorDetailsPreemptionT details;
    details.hold_revision = static_cast<std::int64_t>(hold_revision_);
    return Result<void>::Err(
        MakeError(error_codes::kProgramNodeStopFenceActive, std::move(details)));
  }
  return Result<void>::Ok();
}

bool ResourceAddressedExecutionKernel::program_node_effectively_running_locked(
    const ProgramRunNumber& run, const std::size_t index) const {
  if (!program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != run ||
      !program_cycle_claim_run_->capture || !program_cycle_claim_run_->capture->table) return false;
  const auto& claim = *program_cycle_claim_run_;
  const auto& nodes = claim.capture->table->nodes;
  if (index >= nodes.size() || claim.hold.node_hold.size() != nodes.size()) return false;
  const auto state = node_display_state_locked(claim, static_cast<std::uint32_t>(index));
  if (state != ProgramNodeHoldStateDTO::kRunning && state != ProgramNodeHoldStateDTO::kHeld)
    return false;
  // Match Behavior's actual selected held-subtree closure in one bounded
  // bottom-up traversal, independent of canonical ID order and tree depth.
  std::vector<std::size_t> remaining_children(nodes.size(), 0U);
  std::vector<bool> wholly_held(nodes.size(), false);
  std::vector<std::uint32_t> ready;
  ready.reserve(nodes.size());
  for (std::size_t child = 0U; child < nodes.size(); ++child) {
    wholly_held[child] = node_display_state_locked(claim, static_cast<std::uint32_t>(child)) !=
                         ProgramNodeHoldStateDTO::kRunning;
    if (nodes[child].parent_node_index) ++remaining_children[*nodes[child].parent_node_index];
  }
  for (std::size_t child = 0U; child < nodes.size(); ++child)
    if (remaining_children[child] == 0U) ready.push_back(static_cast<std::uint32_t>(child));
  for (std::size_t cursor = 0U; cursor < ready.size(); ++cursor) {
    const auto child = ready[cursor];
    if (const auto parent = nodes[child].parent_node_index) {
      wholly_held[*parent] = wholly_held[*parent] && wholly_held[child];
      if (--remaining_children[*parent] == 0U) ready.push_back(*parent);
    }
  }
  if (ready.size() != nodes.size()) return false;
  auto current = std::optional<std::uint32_t>(static_cast<std::uint32_t>(index));
  while (current) {
    if (nodes[*current].effective_operator_stop_policy == ProgramOperatorStopPolicy::kHold &&
        wholly_held[*current]) return false;
    current = nodes[*current].parent_node_index;
  }
  return true;
}

bool ResourceAddressedExecutionKernel::program_node_non_motion_locked(
    const ProgramRunNumber& run, const std::size_t index) const {
  if (!program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != run ||
      !program_cycle_claim_run_->capture || !program_cycle_claim_run_->capture->binding ||
      !program_cycle_claim_run_->capture->table ||
      index >= program_cycle_claim_run_->capture->table->nodes.size()) return false;
  const auto& capture = *program_cycle_claim_run_->capture;
  const auto& node = capture.table->nodes[index];
  if (node.owner_api != "kernel.command_target") return false;
  bool found_effect = false;
  for (const auto& effect : node.target_effects) {
    if (!effect.effectful) continue;
    found_effect = true;
    const auto& targets = capture.binding->target_bindings;
    const auto target = std::find_if(targets.begin(), targets.end(),
        [&](const auto& row) { return row.target == effect.target; });
    if (target == targets.end()) return false;
    const auto registration = std::find_if(registrations_.begin(), registrations_.end(),
        [&](const auto& row) {
          const auto& binding = row.binding.value();
          return binding.controllable_component_id == target->target.component_id &&
                 binding.command_target_id == target->target.command_target_id &&
                 binding.capability_id == effect.capability_id;
        });
    if (registration == registrations_.end() || !non_motion_registration(*registration)) return false;
  }
  return found_effect;
}

bool ResourceAddressedExecutionKernel::pneumatic_logical_record_locked(
    const OperationParticipantIntentDTO& participant) const {
  // The identity of `ActiveOperationParticipant::pneumatic_logical_record`
  // read at admission: the captured target's registration for the
  // participant's capability is a pneumatic gripper command
  // (`non_motion_registration`) whose target has no gripper output.
  if (!program_cycle_claim_run_ || !program_cycle_claim_run_->capture ||
      !program_cycle_claim_run_->capture->binding)
    return false;
  const auto& targets = program_cycle_claim_run_->capture->binding->target_bindings;
  const auto target = std::find_if(targets.begin(), targets.end(),
      [&](const auto& row) { return row.target == participant.target; });
  if (target == targets.end()) return false;
  const auto registration = std::find_if(registrations_.begin(), registrations_.end(),
      [&](const auto& row) {
        const auto& binding = row.binding.value();
        return binding.controllable_component_id == target->target.component_id &&
               binding.command_target_id == target->target.command_target_id &&
               binding.capability_id == participant.required_capability_id;
      });
  return registration != registrations_.end() && non_motion_registration(*registration) &&
         registration->engine->gripper_output_mode(
             registration->binding.value().command_target_id.value()) == GripperOutputMode::kNone;
}

void ResourceAddressedExecutionKernel::fence_held_prepared_program_commands_locked(
    const std::optional<ProgramRunNumber>& run, StopHandoff& handoff) noexcept {
  if (!run || !program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != *run ||
      !program_cycle_claim_run_->capture || !program_cycle_claim_run_->capture->table) return;
  const auto& claim = *program_cycle_claim_run_;
  const auto& nodes = claim.capture->table->nodes;
  // The held-subtree closure of `program_node_effectively_running_locked`
  // without allocation (E11 runs on the Stop path): mark every node whose
  // subtree contains a running node, walking up from each running node and
  // stopping at the first marked ancestor, so each node is marked once.
  auto& marks = hold_subtree_scratch_;
  std::fill(marks.begin(), marks.end(), 0U);
  const auto marked = [&](const std::size_t index) {
    return (marks[index / 64U] >> (index % 64U)) & 1U;
  };
  for (std::size_t index = 0U; index < nodes.size(); ++index) {
    if (node_display_state_locked(claim, static_cast<std::uint32_t>(index)) !=
        ProgramNodeHoldStateDTO::kRunning)
      continue;
    auto current = std::optional<std::uint32_t>(static_cast<std::uint32_t>(index));
    while (current && !marked(*current)) {
      marks[*current / 64U] |= std::uint64_t{1U} << (*current % 64U);
      current = nodes[*current].parent_node_index;
    }
  }
  const auto effectively_running = [&](const std::size_t index) {
    const auto state = node_display_state_locked(claim, static_cast<std::uint32_t>(index));
    if (state != ProgramNodeHoldStateDTO::kRunning && state != ProgramNodeHoldStateDTO::kHeld)
      return false;
    for (auto current = std::optional<std::uint32_t>(static_cast<std::uint32_t>(index)); current;
         current = nodes[*current].parent_node_index)
      if (nodes[*current].effective_operator_stop_policy == ProgramOperatorStopPolicy::kHold &&
          !marked(*current))
        return false;
    return true;
  };
  for (auto& [id, operation] : active_operations_) {
    if (operation->state.program_run_id != run) continue;
    for (auto& participant : operation->participants) {
      if (!participant.non_motion_transaction() || participant.pneumatic_logical_record() ||
          !participant.engine || participant.preparation_id == 0U) continue;
      const auto assignment = std::find_if(operation->accepted.participant_assignments.begin(),
          operation->accepted.participant_assignments.end(), [&](const auto& row) {
            return row.participant_id == participant.slot_owner.participant_id;
          });
      if (assignment == operation->accepted.participant_assignments.end() ||
          assignment->input_index >= operation->intent.participants.size()) continue;
      const auto& intent = operation->intent.participants[assignment->input_index];
      if (!intent.execution_scope) continue;
      const auto node = std::lower_bound(nodes.begin(), nodes.end(), intent.execution_scope->node_instance_id,
          [](const auto& row, const auto& value) { return row.instance_id < value; });
      if (node == nodes.end() || node->instance_id != intent.execution_scope->node_instance_id ||
          effectively_running(static_cast<std::size_t>(node - nodes.begin()))) continue;
      // Call (1) under the lock: the engine's linearising gate fence. The
      // rest of the fence (call (2)) runs after the unlock from the hand-off.
      const auto fenced = participant.engine->fence_addressed_participant_stop(participant.preparation_id);
      if (fenced.disposition == AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch)
        participant.stop_cancelled_pre_dispatch = true;
      if (fenced.closed_gates != 0U &&
          handoff.fence_completion_count < handoff.fence_completions.size())
        handoff.fence_completions[handoff.fence_completion_count++] = StopEngineFenceCompletion{
            participant.engine, participant.preparation_id, fenced.closed_gates};
    }
  }
}

Result<void> ResourceAddressedExecutionKernel::validate_program_execution_scope_locked(
    const OperationIntentDTO& intent, const std::optional<bool> non_motion_only,
    const bool intrinsic_direct_control, const ProgramNodeInstanceId* prepared_node) const {
  // Captured Program work names the run the Kernel holds; manual work none.
  const auto* claim = intent.program_run_id && program_cycle_claim_run_.has_value() &&
                              program_cycle_claim_run_->program_run_id == *intent.program_run_id
                          ? &*program_cycle_claim_run_
                          : nullptr;
  // Run equality (rule from the run-number change): a present run must equal
  // the run the Kernel holds, for every Program-binding operation, scoped or
  // not. Manual work has no run, so no run hold applies to it.
  if (intent.program_run_id && claim == nullptr)
    return reject<void>(ErrorReason::program_execution_capture_stale, ErrorCode::kInvalidStateTransition);
  // L9: the frozen run admits no motion. The first pass precedes product
  // resolution; the reservation pass repeats this check with independently
  // resolved kind/readiness for every participant.
  const bool run_frozen = claim != nullptr && claim->hold.frozen != RunFrozenLevel::kNone;
  if (run_frozen && non_motion_only.has_value() && !*non_motion_only)
    return Result<void>::Err(MakeError(error_codes::kProgramRunStopFenceActive));
  const bool scoped = std::any_of(intent.participants.begin(), intent.participants.end(),
                                  [](const auto& row) { return row.execution_scope.has_value(); });
  if (!scoped && claim == nullptr) {
    // Intrinsic direct-control admission is still independently verified by
    // the product-backed resolver. A diagnostic label is not an exemption.
    (void)intrinsic_direct_control;
    return Result<void>::Ok();
  }
  if (claim == nullptr || !claim->capture) {
    return reject<void>(ErrorReason::program_execution_capture_missing, ErrorCode::kInvalidStateTransition);
  }
  const auto& capture = *claim->capture;
  if (capture.program_revision != intent.program_revision ||
      capture.program_binding_id != intent.program_binding_id ||
      capture.graph_revision != intent.expected_graph_revision ||
      capture.retained_bundle_id != intent.expected_retained_bundle_id) {
    return reject<void>(ErrorReason::program_execution_capture_mismatch, ErrorCode::kInvalidRequest);
  }
  std::vector<std::uint32_t> scoped_node_indices;
  scoped_node_indices.reserve(intent.participants.size());
  for (const auto& participant : intent.participants) {
    if (!prepared_node && !participant.execution_scope.has_value()) {
      return reject<void>(ErrorReason::program_execution_scope_missing, ErrorCode::kInvalidRequest);
    }
    const auto& node_id = prepared_node ? *prepared_node : participant.execution_scope->node_instance_id;
    const auto node = std::lower_bound(
        capture.table->nodes.begin(), capture.table->nodes.end(), node_id,
        [](const auto& row, const auto& id) { return row.instance_id < id; });
    if (node == capture.table->nodes.end() || node->instance_id != node_id ||
        (node->owner_api != "kernel.operation" && node->owner_api != "kernel.command_target")) {
      return reject<void>(ErrorReason::program_execution_scope_unknown, ErrorCode::kInvalidRequest);
    }
    const auto index = static_cast<std::size_t>(node - capture.table->nodes.begin());
    scoped_node_indices.push_back(static_cast<std::uint32_t>(index));
    // OD-434, OD-446: a pneumatic logical position record is submitted only
    // after its node wrote the valves; it completes by itself, so the Stop
    // fence of its held node does not refuse it.
    if (index >= claim->hold.node_hold.size() ||
        (!pneumatic_logical_record_locked(participant) &&
         (!program_node_effectively_running_locked(*intent.program_run_id, index) ||
          (node_display_state_locked(*claim, static_cast<std::uint32_t>(index)) !=
               ProgramNodeHoldStateDTO::kRunning &&
           non_motion_only.has_value() && !*non_motion_only)))) {
      return Result<void>::Err(MakeError(error_codes::kProgramNodeStopFenceActive));
    }
    const auto key = std::tie(participant.target, participant.required_capability_id);
    const auto effect =
        std::lower_bound(node->target_effects.begin(), node->target_effects.end(), key,
                         [](const auto& row, const auto& value) {
                           return std::tie(row.target, row.capability_id) < value;
                         });
    if (effect == node->target_effects.end() ||
        std::tie(effect->target, effect->capability_id) != key || !effect->effectful) {
      return reject<void>(ErrorReason::program_execution_scope_effect_mismatch, ErrorCode::kInvalidRequest);
    }
  }
  std::sort(scoped_node_indices.begin(), scoped_node_indices.end());
  if (std::adjacent_find(scoped_node_indices.begin(), scoped_node_indices.end()) !=
      scoped_node_indices.end()) {
    return reject<void>(ErrorReason::program_execution_scope_duplicate, ErrorCode::kInvalidRequest);
  }
  return Result<void>::Ok();
}

Result<std::vector<std::uint32_t>>
ResourceAddressedExecutionKernel::resolve_program_selection_locked(
    const ProgramExecutionSelectionRequestDTO& request, const bool allow_node_release) const {
  using Indices = std::vector<std::uint32_t>;
  if (!program_cycle_claim_run_.has_value() || !program_cycle_claim_run_->capture ||
      !program_cycle_claim_run_->capture->table ||
      request.program_run_id != program_cycle_claim_run_->program_run_id) {
    return reject<Indices>(ErrorReason::program_selection_stale, ErrorCode::kInvalidStateTransition);
  }
  const auto& table = *program_cycle_claim_run_->capture->table;
  if (request.node_instance_id.has_value()) {
    if (!allow_node_release || !request.group_ids.empty()) {
      return reject<Indices>(ErrorReason::program_selection_invalid, ErrorCode::kInvalidRequest);
    }
    const auto node = std::lower_bound(
        table.nodes.begin(), table.nodes.end(), *request.node_instance_id,
        [](const auto& row, const auto& id) { return row.instance_id < id; });
    if (node == table.nodes.end() || node->instance_id != *request.node_instance_id) {
      return reject<Indices>(ErrorReason::program_selection_unknown, ErrorCode::kInvalidRequest);
    }
    return Result<Indices>::Ok({static_cast<std::uint32_t>(node - table.nodes.begin())});
  }
  if (request.group_ids.empty() || request.group_ids.size() > kMaxProgramExecutionGroups) {
    return reject<Indices>(ErrorReason::program_selection_invalid, ErrorCode::kInvalidRequest);
  }
  std::vector<bool> selected(table.nodes.size(), false);
  for (const auto& group : request.group_ids) {
    if (group == "all") {
      std::fill(selected.begin(), selected.end(), true);
      continue;
    }
    const auto found =
        std::lower_bound(table.named_selections.begin(), table.named_selections.end(), group,
                         [](const auto& row, const auto& id) { return row.group_id < id; });
    if (found == table.named_selections.end() || found->group_id != group) {
      return reject<Indices>(ErrorReason::program_selection_unknown, ErrorCode::kInvalidRequest);
    }
    for (const auto index : found->node_indices) selected[index] = true;
  }
  Indices indices;
  for (std::size_t index = 0; index < selected.size(); ++index)
    if (selected[index]) indices.push_back(static_cast<std::uint32_t>(index));
  return Result<Indices>::Ok(std::move(indices));
}

// ==== Holds and releases (stop state model §2.3, §3.4, §4; slice K2) ====

namespace {

/// Index of a captured node by instance id; `nodes.size()` when absent.
template <typename Nodes>
[[nodiscard]] std::size_t captured_node_index(const Nodes& nodes,
                                              const ProgramNodeInstanceId& instance_id) noexcept {
  const auto node =
      std::lower_bound(nodes.begin(), nodes.end(), instance_id,
                       [](const auto& row, const auto& id) { return row.instance_id < id; });
  if (node == nodes.end() || node->instance_id != instance_id) return nodes.size();
  return static_cast<std::size_t>(node - nodes.begin());
}

[[nodiscard]] bool node_bit(std::span<const std::uint64_t> bits, const std::size_t index) noexcept {
  return index / 64U < bits.size() && ((bits[index / 64U] >> (index % 64U)) & 1U) != 0U;
}

void set_node_bit(std::span<std::uint64_t> bits, const std::size_t index) noexcept {
  if (index / 64U < bits.size()) bits[index / 64U] |= std::uint64_t{1U} << (index % 64U);
}

/// The freeze a Stop kind applies to a claimed run (§3.2 S3, S10, S11, S16,
/// S17, S18); none for the other kinds.
[[nodiscard]] RunFrozenLevel stop_freeze_level(const StopKind applied) noexcept {
  switch (applied) {
    case StopKind::kHalt:
    case StopKind::kInternalFault:
    case StopKind::kPlannedStop:
    case StopKind::kStopFailedHalt:
      return RunFrozenLevel::kHalt;
    case StopKind::kRunnerLoss:
      return RunFrozenLevel::kRunnerLoss;
    case StopKind::kProgramEnd:
      return RunFrozenLevel::kProgramEnd;
    default:
      return RunFrozenLevel::kNone;
  }
}

/// Whether a Stop kind holds every node of a claimed run (Stop all's hold).
[[nodiscard]] bool stop_holds_every_group(const StopKind applied) noexcept {
  return applied == StopKind::kStopAll || applied == StopKind::kRuleHold ||
         stop_freeze_level(applied) != RunFrozenLevel::kNone;
}

[[nodiscard]] ErrorDTO release_block_error(const ProgramSelectionReleaseBlockReasonDTO blocker) {
  using Typed = link::ErrorDetailsStateMismatchSelectionReleaseBlockReason;
  link::ErrorDetailsStateMismatchT details;
  switch (blocker) {
    case ProgramSelectionReleaseBlockReasonDTO::kCellMotionAdmissionClosed:
      details.selection_release_block_reason = Typed::cell_motion_admission_closed;
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kProgramRunAdmissionPending:
      details.selection_release_block_reason = Typed::program_run_admission_pending;
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kProgramHaltActive:
      details.selection_release_block_reason = Typed::program_halt_active;
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kStopping:
      details.selection_release_block_reason = Typed::stopping;
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kStopUncontained:
      details.selection_release_block_reason = Typed::stop_uncontained;
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kOperationResident:
      details.selection_release_block_reason = Typed::operation_resident;
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kManualOperationActive:
      details.selection_release_block_reason = Typed::manual_operation_active;
      break;
  }
  return MakeError(ErrorCode::kInvalidStateTransition,
                   ErrorReason::program_selection_not_releasable, std::move(details));
}

}  // namespace

void ResourceAddressedExecutionKernel::count_participant_phase_locked(
    const ActiveOperationParticipant& participant, const StopPhase from,
    const std::optional<StopPhase> to) noexcept {
  if (!program_cycle_claim_run_ || !program_cycle_claim_run_->capture) return;
  auto& run = *program_cycle_claim_run_;
  const auto& participant_id = participant.slot_owner.participant_id;
  const auto* operation = find_active_operation_locked(participant_id.operation_id);
  if (operation == nullptr || operation->state.program_run_id != run.program_run_id) return;
  const auto row = std::find_if(
      operation->state.participants.begin(), operation->state.participants.end(),
      [&](const auto& candidate) { return candidate.participant_id == participant_id; });
  if (row == operation->state.participants.end() || !row->execution_scope) return;
  const auto index =
      captured_node_index(run.capture->table->nodes, row->execution_scope->node_instance_id);
  if (index >= run.hold.stopping.size()) return;
  const auto counter = [&](const StopPhase phase) -> std::uint16_t* {
    if (phase == StopPhase::kStopping) return &run.hold.stopping[index];
    if (phase == StopPhase::kFailed) return &run.hold.failed[index];
    return nullptr;
  };
  if (auto* value = counter(from); value != nullptr && *value > 0U) --*value;
  if (to)
    if (auto* value = counter(*to); value != nullptr) ++*value;
}

ProgramNodeHoldStateDTO ResourceAddressedExecutionKernel::node_display_state_locked(
    const ProgramCycleClaimRun& run, const std::uint32_t node_index) const noexcept {
  const auto& hold = run.hold;
  if (node_index < hold.failed.size() && hold.failed[node_index] > 0U)
    return ProgramNodeHoldStateDTO::kFaulted;
  if (node_index < hold.stopping.size() && hold.stopping[node_index] > 0U)
    return ProgramNodeHoldStateDTO::kStopping;
  if (node_index >= hold.node_hold.size()) return ProgramNodeHoldStateDTO::kHeld;
  switch (hold.node_hold[node_index]) {
    case RunNodeHold::kReady:
      return ProgramNodeHoldStateDTO::kReady;
    case RunNodeHold::kRunning:
      return ProgramNodeHoldStateDTO::kRunning;
    case RunNodeHold::kHeld:
      return ProgramNodeHoldStateDTO::kHeld;
  }
  return ProgramNodeHoldStateDTO::kHeld;
}

bool ResourceAddressedExecutionKernel::node_move_ending_locked(
    const ProgramCycleClaimRun& run, const std::uint32_t node_index) const noexcept {
  if (!run.capture || node_index >= run.hold.node_hold.size() ||
      run.hold.node_hold[node_index] != RunNodeHold::kRunning)
    return false;
  const auto& node_id = run.capture->table->nodes[node_index].instance_id;
  bool ending = false;
  for (const auto& [id, operation] : active_operations_) {
    (void)id;
    if (operation->state.program_run_id != run.program_run_id) continue;
    for (const auto& participant : operation->participants) {
      if (participant.stop.phase != StopPhase::kStopping) continue;
      const auto row = std::find_if(
          operation->state.participants.begin(), operation->state.participants.end(),
          [&](const auto& candidate) {
            return candidate.participant_id == participant.slot_owner.participant_id;
          });
      if (row == operation->state.participants.end() || !row->execution_scope ||
          row->execution_scope->node_instance_id != node_id)
        continue;
      if (!participant.stop_work.ends_move) return false;
      ending = true;
    }
  }
  return ending;
}

bool ResourceAddressedExecutionKernel::manual_handover_allowed_locked() const noexcept {
  return !program_cycle_claim_run_ ||
         program_cycle_claim_run_->hold.frozen == RunFrozenLevel::kNone;
}

namespace {
/// As in the event record, the index past the last named group means all.
template <typename Visit>
bool visit_stop_groups(const ProgramExecutionTableDTO& table, const StopGroupIds& group_ids,
                       Visit visit) noexcept {
  if (group_ids.size() == 0U || group_ids.size() > kMaxProgramExecutionGroups) return false;
  for (std::size_t i = 0U; i < group_ids.size(); ++i) {
    const auto group = group_ids[i];
    if (group == "all") {
      visit(table.named_selections.size());
      continue;
    }
    const auto found =
        std::lower_bound(table.named_selections.begin(), table.named_selections.end(), group,
                         [](const auto& row, const auto& id) { return row.group_id < id; });
    if (found == table.named_selections.end() || found->group_id != group) return false;
    visit(static_cast<std::size_t>(found - table.named_selections.begin()));
  }
  return true;
}

void mark_stop_group(const ProgramExecutionTableDTO& table, std::size_t group,
                     std::span<std::uint64_t> selected) noexcept {
  if (group == table.named_selections.size()) {
    for (std::size_t i = 0U; i < table.nodes.size(); ++i) set_node_bit(selected, i);
  } else {
    for (const auto index : table.named_selections[group].node_indices) set_node_bit(selected, index);
  }
}

void append_stop_indices(std::span<const std::uint64_t> selected, std::size_t nodes,
                         std::vector<std::uint32_t>& indices) {
  for (std::size_t i = 0U; i < nodes; ++i)
    if (node_bit(selected, i)) indices.push_back(static_cast<std::uint32_t>(i));
}
}  // namespace

bool ResourceAddressedExecutionKernel::select_program_groups_locked(
    ProgramCycleClaimRun& run, const StopGroupIds& group_ids) noexcept {
  auto& selected = run.hold.selected_nodes;
  std::fill(selected.begin(), selected.end(), 0U);
  if (!run.capture) return true;
  const auto& table = *run.capture->table;
  return visit_stop_groups(table, group_ids, [&](std::size_t group) {
    mark_stop_group(table, group, selected);
  });
}

void ProgramSelectionSnapshot::expand(std::span<std::uint64_t> bits,
                                      std::vector<std::uint32_t>& indices) const {
  indices.clear();
  if (!capture || (!all && groups.empty())) return;
  const auto& table = *capture->table;
  std::fill(bits.begin(), bits.end(), 0U);
  if (all) {
    mark_stop_group(table, table.named_selections.size(), bits);
  } else {
    for (std::size_t i = 0U; i < table.named_selections.size(); ++i)
      if (groups[i / 8U] & (1U << (i % 8U))) mark_stop_group(table, i, bits);
  }
  append_stop_indices(bits, table.nodes.size(), indices);
}

bool ResourceAddressedExecutionKernel::apply_stop_hold_locked(const StopRequest& request,
                                                              const StopKind applied,
                                                              StopEventRecord& record,
                                                              StopHandoff& handoff) noexcept {
  if (!program_cycle_claim_run_) return false;
  auto& run = *program_cycle_claim_run_;
  // S1, S10 and S16 name a run: they act only on the current claim. The
  // other hold kinds act on whatever run is claimed (a widened group Stop
  // is Stop all and names none in effect).
  const bool names_run = applied == StopKind::kGroups || applied == StopKind::kRunnerLoss ||
                         applied == StopKind::kProgramEnd;
  if (names_run && request.program_run_id != run.program_run_id) return false;
  const bool groups = applied == StopKind::kGroups;
  const bool every_group = stop_holds_every_group(applied);
  if (!groups && !every_group) return false;
  auto& hold = run.hold;
  std::uint8_t change = 0U;
  if (run.capture) {
    // OD-342: a Program node's own group Stop names it on the holds it
    // raises (stopped_by: program), as a rule's `hold` names the rule.
    std::uint32_t program_holder = 0U;
    if (groups && request.held_by_program_node != nullptr) {
      const auto& nodes = run.capture->table->nodes;
      const auto requester = captured_node_index(nodes, *request.held_by_program_node);
      if (requester < nodes.size()) program_holder = static_cast<std::uint32_t>(requester + 1U);
    }
    // G3 join: a node only rises from running to held; ready stays ready.
    for (std::size_t index = 0U; index < hold.node_hold.size(); ++index) {
      if (hold.node_hold[index] != RunNodeHold::kRunning) continue;
      if (groups && !node_bit(hold.selected_nodes, index)) continue;
      hold.node_hold[index] = RunNodeHold::kHeld;
      if (index < hold.held_by_program_node.size())
        hold.held_by_program_node[index] = program_holder;
      change |= static_cast<std::uint8_t>(StopHoldChange::kNodes);
    }
    if (applied == StopKind::kRuleHold && request.held_by_rule != nullptr &&
        hold.held_by_rule != *request.held_by_rule) {
      hold.held_by_rule = *request.held_by_rule;
      change |= static_cast<std::uint8_t>(StopHoldChange::kRule);
    }
  } else if (applied != StopKind::kRuleHold && !hold.all_groups_held) {
    // Before capture (APPROVED): the Stop holds every group, applied at the
    // capture as a Stop just after it. Rules never hold before capture (S7).
    hold.all_groups_held = true;
    change |= static_cast<std::uint8_t>(StopHoldChange::kAllGroups);
  }
  const auto freeze = stop_freeze_level(applied);
  if (freeze > hold.frozen) {
    hold.frozen = freeze;
    hold.frozen_by = record.event_id;
    change |= static_cast<std::uint8_t>(StopHoldChange::kFrozen);
  }
  if ((change & (static_cast<std::uint8_t>(StopHoldChange::kNodes) |
                 static_cast<std::uint8_t>(StopHoldChange::kFrozen))) != 0U)
    fence_held_prepared_program_commands_locked(run.program_run_id, handoff);  // E11 call (1)
  record.hold_change |= change;
  if (change != 0U) handoff.fence_changed = true;
  // G6: the hold changed, or a release could lower what the Stop asks now:
  // a freeze always (Execute), a node hold only while the run is not frozen
  // (while frozen Resume is refused and Execute keeps node holds).
  return change != 0U || freeze != RunFrozenLevel::kNone || hold.frozen == RunFrozenLevel::kNone;
}

std::optional<ErrorDTO> ResourceAddressedExecutionKernel::program_release_refusal_locked(
    const ProgramCycleClaimRun& run, const std::span<const std::uint32_t> scope_nodes,
    const std::uint64_t expected_hold_revision, const bool halt_release) const {
  // C1 Revision.
  if (expected_hold_revision != hold_revision_) {
    if (halt_release)
      return MakeError(error_codes::kProgramHaltReleaseStale, ErrorReason::program_halt_release_stale);
    return MakeError(error_codes::kProgramSelectionRevisionStale, ErrorReason::program_selection_revision_stale);
  }
  const auto blocker = program_release_blocker_locked(run, scope_nodes, halt_release);
  if (!blocker.has_value()) return std::nullopt;
  // Each blocker keeps its refusal (unchanged codes and reasons).
  const auto invalid = std::string(to_string(ErrorCode::kInvalidStateTransition));
  switch (*blocker) {
    case ProgramSelectionReleaseBlockReasonDTO::kProgramRunAdmissionPending:
      if (halt_release)
        return MakeError(invalid, ErrorReason::program_run_admission_in_flight);
      break;
    case ProgramSelectionReleaseBlockReasonDTO::kStopUncontained:
      return MakeError(invalid, ErrorReason::program_selection_recovery_required);
    case ProgramSelectionReleaseBlockReasonDTO::kOperationResident:
      return MakeError(invalid, ErrorReason::program_selection_recovery_required);
    case ProgramSelectionReleaseBlockReasonDTO::kManualOperationActive:
      return MakeError(invalid, ErrorReason::program_selection_manual_operation_active);
    default:
      break;
  }
  return release_block_error(*blocker);
}

bool ResourceAddressedExecutionKernel::program_admission_pending_in_scope_locked(
    const ProgramCycleClaimRun& run, const std::span<const std::uint32_t> scope_nodes) const {
  if (pending_program_run_admission_ != run.program_run_id) return false;
  if (!pending_program_run_admission_node_.has_value() || !run.capture || !run.capture->table)
    return true;
  const auto admitting = *pending_program_run_admission_node_;
  const auto in = [](const std::vector<std::uint32_t>& sorted, const std::uint32_t index) {
    return std::binary_search(sorted.begin(), sorted.end(), index);
  };
  if (std::find(scope_nodes.begin(), scope_nodes.end(), admitting) != scope_nodes.end()) return true;
  for (const auto& group : run.capture->table->named_selections) {
    if (!in(group.node_indices, admitting)) continue;
    if (std::any_of(scope_nodes.begin(), scope_nodes.end(),
                    [&](const std::uint32_t index) { return in(group.node_indices, index); }))
      return true;
  }
  return false;
}

std::optional<ProgramSelectionReleaseBlockReasonDTO>
ResourceAddressedExecutionKernel::program_release_blocker_locked(
    const ProgramCycleClaimRun& run, const std::span<const std::uint32_t> scope_nodes,
    const bool halt_release, const bool advisory) const {
  // OD-446: the one predicate of the release check (§4.1) and of the scope
  // read's advisory block reason, in this order. The advisory leaves out C3':
  // a Resume recovers or retires the resident operation before its release.
  // Existing clauses. Execute after Halt keeps only the draining admission.
  if (!halt_release && motion_admission_closed_locked())
    return ProgramSelectionReleaseBlockReasonDTO::kCellMotionAdmissionClosed;
  // OD-451: only an admission for a node of the released groups blocks.
  if (program_admission_pending_in_scope_locked(run, scope_nodes))
    return ProgramSelectionReleaseBlockReasonDTO::kProgramRunAdmissionPending;
  if (!halt_release && run.hold.frozen != RunFrozenLevel::kNone)
    return ProgramSelectionReleaseBlockReasonDTO::kProgramHaltActive;
  // C2 Nothing stopping (§4.2 counters, and a handover participant of the
  // run stopping), C3 nothing uncontained.
  const auto any_counted = [&](const auto& counters) {
    return std::any_of(scope_nodes.begin(), scope_nodes.end(), [&](const auto index) {
      return index < counters.size() && counters[index] > 0U;
    });
  };
  if (any_counted(run.hold.stopping)) return ProgramSelectionReleaseBlockReasonDTO::kStopping;
  for (const auto& [id, operation] : active_operations_) {
    (void)id;
    if (operation->manual_handover &&
        operation->manual_handover->capture.program_run_id == run.program_run_id &&
        std::any_of(operation->participants.begin(), operation->participants.end(),
                    [](const auto& row) { return row.stop.phase == StopPhase::kStopping; }))
      return ProgramSelectionReleaseBlockReasonDTO::kStopping;
  }
  if (any_counted(run.hold.failed)) return ProgramSelectionReleaseBlockReasonDTO::kStopUncontained;
  if (scope_nodes.empty()) return std::nullopt;
  // C3' No resident operation in scope (group Resume and Run only).
  const auto& nodes = run.capture->table->nodes;
  if (!halt_release && !advisory) {
    for (const auto& [id, operation] : active_operations_) {
      (void)id;
      if (operation->state.program_run_id != run.program_run_id) continue;
      for (const auto& participant : operation->intent.participants) {
        if (!participant.execution_scope.has_value()) continue;
        const auto index = static_cast<std::uint32_t>(
            captured_node_index(nodes, participant.execution_scope->node_instance_id));
        if (std::find(scope_nodes.begin(), scope_nodes.end(), index) != scope_nodes.end())
          return ProgramSelectionReleaseBlockReasonDTO::kOperationResident;
      }
    }
  }
  // C4 No manual operation on the robots being released (PD-7): manual
  // operations and manual handovers carry no run.
  if (program_selection_has_manual_operation_locked(scope_nodes))
    return ProgramSelectionReleaseBlockReasonDTO::kManualOperationActive;
  return std::nullopt;
}

ProgramExecutionScopeStateDTO ResourceAddressedExecutionKernel::program_execution_scope_locked(
    const ProgramCycleClaimRun& run) const {
  ProgramExecutionScopeStateDTO result;
  if (run.capture && run.capture->table) prepare_scope_groups(result, *run.capture->table);
  std::vector<std::uint32_t> indices;
  program_execution_scope_into_locked(run, result, indices);
  return result;
}

void ResourceAddressedExecutionKernel::program_execution_scope_into_locked(
    const ProgramCycleClaimRun& run, ProgramExecutionScopeStateDTO& result,
    std::vector<std::uint32_t>& releasable) const {
  result.claim_generation = run.claim_generation;
  result.program_run_id = run.program_run_id;
  result.hold_revision = hold_revision_;
  if (run.hold.held_by_rule) result.stopped_by_rule_id = run.hold.held_by_rule->value();
  result.frozen = run.hold.frozen;
  result.frozen_by.reset();
  if (run.hold.frozen_by.nonzero()) result.frozen_by = run.hold.frozen_by;
  result.all_groups_held = run.hold.all_groups_held;
  // node_hold is allocated at capture: empty without one.
  result.held_nodes.clear();
  result.ending_nodes.clear();
  result.program_held_nodes.clear();
  for (std::size_t index = 0U; index < run.hold.node_hold.size(); ++index) {
    const auto state = node_display_state_locked(run, static_cast<std::uint32_t>(index));
    if (state != ProgramNodeHoldStateDTO::kRunning) {
      releasable.push_back(static_cast<std::uint32_t>(index));
      result.held_nodes.push_back({static_cast<std::uint32_t>(index), state});
      if (state == ProgramNodeHoldStateDTO::kStopping &&
          node_move_ending_locked(run, static_cast<std::uint32_t>(index)))
        result.ending_nodes.push_back(static_cast<std::uint32_t>(index));
      const auto holder = index < run.hold.held_by_program_node.size()
                              ? run.hold.held_by_program_node[index]
                              : 0U;
      if (holder != 0U)
        result.program_held_nodes.push_back({static_cast<std::uint32_t>(index), holder - 1U});
    }
  }
  // OD-446: the release check itself, over the nodes a Resume releases
  // (every node not running), so Resume is offered exactly when the Resume
  // (recovery, then release) of those nodes is accepted.
  result.selection_release_block_reason =
      program_release_blocker_locked(run, releasable, false, true);
  // The same check per captured group, over the group's releasable nodes:
  // one group's block never withholds another group's Resume.
  if (run.capture && run.capture->table) {
    const auto& selections = run.capture->table->named_selections;
    for (std::size_t i = 0U; i < selections.size(); ++i) {
      releasable.clear();
      for (const auto index : selections[i].node_indices)
        if (node_display_state_locked(run, index) != ProgramNodeHoldStateDTO::kRunning)
          releasable.push_back(index);
      result.group_release_block_reasons[i].reason =
          program_release_blocker_locked(run, releasable, false, true);
    }
  }
  // The selection reply can now use these same indices for its final list.
  releasable.clear();
}

Result<ProgramExecutionScopeStateDTO> ResourceAddressedExecutionKernel::get_program_execution_scope(
    const ProgramRunNumber& program_run_id) const {
  std::lock_guard state_lock(state_mutex_);
  if (!program_cycle_claim_run_.has_value() || !program_cycle_claim_run_->capture ||
      program_cycle_claim_run_->program_run_id != program_run_id) {
    return reject<ProgramExecutionScopeStateDTO>(ErrorReason::program_execution_scope_unavailable, ErrorCode::kInvalidStateTransition);
  }
  return Result<ProgramExecutionScopeStateDTO>::Ok(
      program_execution_scope_locked(*program_cycle_claim_run_));
}

StopStreamFactsDTO ResourceAddressedExecutionKernel::get_stop_stream_facts() const {
  // Runs on the reader's thread (event-stream writer, `events` command lane).
  // The freezing event's kind and source label are looked up in the event
  // ring here, never copied at Stop acceptance: under the lock only a fixed
  // copy of the label bytes; its string is built after the unlock.
  StopStreamFactsDTO facts;
  std::optional<StopKind> frozen_kind;
  std::array<char, kStopEventSourceLabelBytes> label{};
  std::size_t label_length{};
  {
    std::lock_guard state_lock(state_mutex_);
    if (program_cycle_claim_run_) {
      const auto& run = *program_cycle_claim_run_;
      facts.program_run_hold = ProgramRunHoldFactsDTO{
          run.program_run_id, hold_revision_, run.hold.frozen,
          run.hold.frozen_by.nonzero() ? std::optional<StopEventId>(run.hold.frozen_by)
                                       : std::nullopt,
          run.hold.all_groups_held, run.hold.held_by_rule};
      // Event n is written at ring index (n - 1) mod R (as `read_stop`).
      const auto& records = stop_events_.records;
      if (run.hold.frozen != RunFrozenLevel::kNone && run.hold.frozen_by.nonzero() &&
          !records.empty()) {
        const auto& record = records[(run.hold.frozen_by.value() - 1U) % records.size()];
        if (record.event_id == run.hold.frozen_by) {
          // The requested kind names the cause (a failed-stop Halt applies
          // `halt` but was requested as `stop_failed_halt`).
          frozen_kind = record.requested;
          const auto text = record.source_label.view();
          label_length = std::min(text.size(), label.size());
          std::copy_n(text.data(), label_length, label.data());
        }
      }
    }
    if (last_stop_event_id_.nonzero()) facts.last_stop_event_id = last_stop_event_id_;
    facts.stop_progress_sequence = stop_progress_sequence_;
  }
  if (frozen_kind && facts.program_run_hold) {
    facts.program_run_hold->frozen_kind = frozen_kind;
    facts.program_run_hold->frozen_source_label = std::string(label.data(), label_length);
  }
  return facts;
}

ProgramExecutionSelectionAcceptedDTO ResourceAddressedExecutionKernel::stop_program_selection(
    const ProgramExecutionSelectionRequestDTO& request) {
  ProgramExecutionSelectionAcceptedDTO accepted;
  stop_program_selection_into(request, accepted);
  return accepted;
}

void ResourceAddressedExecutionKernel::stop_program_selection_into(
    const ProgramExecutionSelectionRequestDTO& request,
    ProgramExecutionSelectionAcceptedDTO& accepted) {
  submit_program_selection(request, request.group_ids, accepted, nullptr);
}

void ResourceAddressedExecutionKernel::stop_program_selection_into(
    const ProgramExecutionSelectionRequestDTO& request, std::span<const std::string_view> groups,
    UrgentProgramSelection& selection) {
  submit_program_selection(request, groups, selection.accepted, &selection);
}

void ResourceAddressedExecutionKernel::submit_program_selection(
    const ProgramExecutionSelectionRequestDTO& request, const StopGroupIds groups,
    ProgramExecutionSelectionAcceptedDTO& accepted, UrgentProgramSelection* scratch) {
  // S1. The Stop core classifies the run (current, ended, above every run
  // started) and the groups; a body the selection grammar refuses is
  // malformed (PD-1: Stop all).
  StopRequest stop_request;
  stop_request.request_key = request.request_context.request_key;
  stop_request.kind = StopKind::kGroups;
  stop_request.selector = StopSelectorKind::kProgramGroups;
  stop_request.program_run_id = request.program_run_id;
  stop_request.group_ids = groups;
  stop_request.attribution = ViewStopAttribution(request.attribution);
  stop_request.source_label = request.request_context.source_label;
  stop_request.reason = "Program node selection";
  stop_request.attribution_rank = StopAttribution{StopAttributionClass::kOperator, 0, 0U};
  if (request.stopped_by_node_instance_id.has_value())
    stop_request.held_by_program_node = &*request.stopped_by_node_instance_id;
  if (request.node_instance_id.has_value() || groups.size() == 0U ||
      groups.size() > kMaxProgramExecutionGroups)
    stop_request.preset_widen = StopWidenReason::kMalformed;
  submit_stop(stop_request, &accepted.stop);
  const bool urgent = scratch && scratch->reader_ == UrgentProgramSelection::Reader::kUrgent;
  if (urgent) {
    // A request without a matching capture has an absent scope. Park the
    // last pin until it can be returned with the previous reader buffers.
    if (scratch->snapshot.capture)
      scratch->parked_capture_ = std::move(scratch->snapshot.capture);
    scratch->snapshot = {};
  }
  if (scratch && accepted.state) {
    auto& rule = accepted.state->stopped_by_rule_id;
    if (rule) {
      rule->swap(scratch->rule_id_);
      rule.reset();
    }
    scratch->scope_ = std::move(*accepted.state);
  }
  accepted.state.reset();
  accepted.selected_node_indices.clear();
  // C12: the scope is a read after the Stop. Publish the fence and wake
  // the Stop lanes before taking this snapshot, including on replay.
  std::lock_guard state_lock(state_mutex_);
  if (!program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != request.program_run_id ||
      !program_cycle_claim_run_->capture)
    return;
  auto& run = *program_cycle_claim_run_;
  auto& buffers = run.selection_buffers;
  if (urgent) {
    if (buffers.urgent_pending) {
      buffers.previous_capture = std::move(scratch->parked_capture_);
      buffers.mask.swap(scratch->mask_);
      buffers.urgent_pending = false;
    }
    auto& snapshot = scratch->snapshot;
    snapshot.capture = run.capture;
    scratch->parked_capture_.reset();  // the current run still owns it
    snapshot.hold_revision = hold_revision_;
    if (accepted.stop.applied != StopKind::kGroups || request.node_instance_id) return;
    auto& mask = scratch->mask_;
    std::fill(mask.begin(), mask.end(), 0U);
    const auto& table = *run.capture->table;
    const bool resolved = visit_stop_groups(table, groups, [&](std::size_t i) {
      if (i == table.named_selections.size())
        snapshot.all = true;
      else
        mask[i / 8U] |= static_cast<std::uint8_t>(1U << (i % 8U));
    });
    if (resolved) snapshot.groups = mask;
    else snapshot.all = false;
    return;
  }
  if (scratch) {
    if (buffers.ordinary_pending) {
      // Transfer ownership: retiring this run cannot invalidate the reader's
      // reply. The previous buffers leave with the run, off the Stop path.
      std::swap(scratch->scope_, buffers.scope);
      accepted.selected_node_indices.swap(buffers.indices);
      buffers.ordinary_pending = false;
    }
    accepted.state.emplace(std::move(scratch->scope_));
    if (run.hold.held_by_rule)
      accepted.state->stopped_by_rule_id.emplace().swap(scratch->rule_id_);
    program_execution_scope_into_locked(run, *accepted.state, accepted.selected_node_indices);
  } else {
    accepted.state = program_execution_scope_locked(run);
  }
  // Re-resolve under this lock: another Stop can have reused the captured
  // selection bits since the effect, and an exact replay has no new effect.
  if (accepted.stop.applied != StopKind::kGroups || request.node_instance_id ||
      !select_program_groups_locked(run, groups))
    return;
  append_stop_indices(run.hold.selected_nodes, run.capture->table->nodes.size(),
                      accepted.selected_node_indices);
}

Result<ProgramExecutionScopeStateDTO> ResourceAddressedExecutionKernel::start_program_selection(
    const ProgramExecutionSelectionRequestDTO& request,
    const std::uint64_t expected_hold_revision) {
  if (request.node_instance_id.has_value()) {
    return reject<ProgramExecutionScopeStateDTO>(ErrorReason::program_selection_invalid, ErrorCode::kInvalidRequest);
  }
  // L2: Run is the same release as Resume (see release_program_selection).
  return release_program_selection(request, expected_hold_revision);
}

namespace {

/// The unsettled children of the current Program-cycle claim of `run`
/// (snapshot under the admission lock, before the state lock; unchanged).
[[nodiscard]] std::vector<std::string> unsettled_children_of_run(
    KernelCellAdmissionOwner& owner, const ProgramRunNumber& run) {
  const auto parent = owner.held_claim(CellAdmissionClaimKindDTO::kProgramCycle);
  if (!parent.has_value() || parent->intent.owner_transaction_id != CellAdmissionOwnerTransactionId(run))
    return {};
  return owner.unsettled_program_child_nodes(parent->claim_generation);
}

}  // namespace

Result<ProgramExecutionScopeStateDTO> ResourceAddressedExecutionKernel::release_program_selection(
    const ProgramExecutionSelectionRequestDTO& request,
    const std::uint64_t expected_hold_revision) {
  // L1 (and L2). The hold revision is a hold fact: the change signal is
  // raised once, after both locks are released.
  bool fence_facts_changed = false;
  const ScopeExit notify([&] {
    if (fence_facts_changed) NotifyExecutionChange(kKernelFactMarks);
  });
  // Run/Resume waits for an in-flight ordinary admission instead of refusing
  // a timing collision: the admitted child is then visible to the snapshot
  // below. Same admission -> state order as Execute; Stop never takes it.
  std::lock_guard admission_lock(admission_lock_);
  const auto child_nodes = unsettled_children_of_run(*cell_admission_owner_, request.program_run_id);
  std::lock_guard state_lock(state_mutex_);
  // A cell latch refuses Program run and resume.
  if (auto refusal = cell_latch_refusal_locked())
    return Result<ProgramExecutionScopeStateDTO>::Err(std::move(*refusal));
  // Resume waits while a rule holds the Program's scope (`rule_holds`
  // with its `rule_id`), here as in readiness.
  if (auto hold = global_io_rule_program_refusal_locked())
    return Result<ProgramExecutionScopeStateDTO>::Err(std::move(*hold));
  auto selection = resolve_program_selection_locked(request, true);
  if (!selection.ok()) return Result<ProgramExecutionScopeStateDTO>::Err(selection.error());
  auto& run = *program_cycle_claim_run_;
  // Resume releases only current holds. An overlapping selection can also
  // contain a branch already resumed and executing a fresh operation; that
  // work is neither a release target nor a reason to block the remaining
  // held branches.
  const bool selected_any = !selection.value().empty();
  std::erase_if(selection.value(), [&](const auto index) {
    return run.hold.node_hold[index] == RunNodeHold::kRunning;
  });
  // OD-420 (D): a Run or Resume naming several groups (or `all`) whose
  // selected work is all running already succeeds: the running groups are
  // left undisturbed and nothing is released. One running group alone stays
  // gated (refused below, as today).
  const bool several_groups =
      request.group_ids.size() > 1U ||
      std::find(request.group_ids.begin(), request.group_ids.end(), "all") !=
          request.group_ids.end();
  const bool all_running = selected_any && selection.value().empty() && several_groups;
  // OD-420 (D), OD-396: in a Run or Resume naming several groups, work whose
  // Stop is still settling waits (the engine shows "waiting for stop to
  // settle" and sends its release once the facts show it settled); the held
  // or never-started work is released now. When only settling work is
  // selected, the request is refused `stopping` below, as today.
  if (several_groups) {
    const auto settling = [&](const std::uint32_t index) {
      return index < run.hold.stopping.size() && run.hold.stopping[index] > 0U;
    };
    if (!std::all_of(selection.value().begin(), selection.value().end(), settling))
      std::erase_if(selection.value(), settling);
  }
  const auto& nodes = run.capture->table->nodes;
  for (const auto& child : child_nodes) {
    const auto node = std::lower_bound(
        nodes.begin(), nodes.end(), child,
        [](const auto& row, const auto& id) { return row.instance_id.value() < id; });
    if (child.empty() || node == nodes.end() || node->instance_id.value() != child ||
        std::binary_search(selection.value().begin(), selection.value().end(),
                           static_cast<std::uint32_t>(node - nodes.begin()))) {
      return reject<ProgramExecutionScopeStateDTO>(ErrorReason::program_children_unsettled, ErrorCode::kInvalidStateTransition);
    }
  }
  // §4.1 C1-C4 (with the existing block reasons; frozen refuses Resume).
  if (auto refusal =
          program_release_refusal_locked(run, selection.value(), expected_hold_revision, false))
    return Result<ProgramExecutionScopeStateDTO>::Err(std::move(*refusal));
  if (all_running) return Result<ProgramExecutionScopeStateDTO>::Ok(program_execution_scope_locked(run));
  if (selection.value().empty()) {
    return reject<ProgramExecutionScopeStateDTO>(ErrorReason::program_selection_not_releasable, ErrorCode::kInvalidStateTransition);
  }
  // Ordinary Run/Resume: the released nodes' bound resources are the
  // candidate scope; each later operation is rechecked at its own admission.
  if (auto refusal = operator_alarm_attention_refusal_locked(
          program_selection_resources_locked(selection.value()))) {
    return Result<ProgramExecutionScopeStateDTO>::Err(std::move(*refusal));
  }
  // Run and Resume are one release: Ready and Held nodes become running.
  for (const auto index : selection.value()) {
    run.hold.node_hold[index] = RunNodeHold::kRunning;
    // A released node is no longer the Program's Stop (OD-342).
    if (index < run.hold.held_by_program_node.size()) run.hold.held_by_program_node[index] = 0U;
  }
  run.hold.held_by_rule.reset();
  ++hold_revision_;
  fence_facts_changed = true;
  return Result<ProgramExecutionScopeStateDTO>::Ok(program_execution_scope_locked(run));
}

Result<std::optional<ProgramExecutionScopeStateDTO>> ResourceAddressedExecutionKernel::release_halt(
    const ProgramRunNumber& program_run_id, const std::uint64_t expected_hold_revision) {
  // L3 Execute after Halt: lowers `frozen` from Halt or runner loss; node
  // holds stay until Resume (APPROVED).
  bool fence_facts_changed = false;
  const ScopeExit notify([&] {
    if (fence_facts_changed) NotifyExecutionChange(kKernelFactMarks);
  });
  // Wait for an in-flight ordinary admission (bounded, no Stop dependency):
  // its child is then visible to the unsettled-child check below. Stop never
  // takes this lock, so waiting here cannot delay it.
  std::lock_guard admission_lock(admission_lock_);
  if (!unsettled_children_of_run(*cell_admission_owner_, program_run_id).empty()) {
    return reject<std::optional<ProgramExecutionScopeStateDTO>>(ErrorReason::program_children_unsettled, ErrorCode::kInvalidStateTransition);
  }
  std::lock_guard state_lock(state_mutex_);
  // A cell latch refuses Program resume.
  if (auto refusal = cell_latch_refusal_locked())
    return Result<std::optional<ProgramExecutionScopeStateDTO>>::Err(std::move(*refusal));
  // A run that is not the current claim (it ended, K-7): no effect.
  if (!program_cycle_claim_run_ || program_cycle_claim_run_->program_run_id != program_run_id ||
      !program_cycle_claim_run_->capture)
    return Result<std::optional<ProgramExecutionScopeStateDTO>>::Ok(std::nullopt);
  auto& run = *program_cycle_claim_run_;
  std::vector<std::uint32_t> every_node(run.hold.node_hold.size());
  for (std::size_t index = 0U; index < every_node.size(); ++index)
    every_node[index] = static_cast<std::uint32_t>(index);
  if (auto refusal = program_release_refusal_locked(run, every_node, expected_hold_revision, true))
    return Result<std::optional<ProgramExecutionScopeStateDTO>>::Err(std::move(*refusal));
  // Not frozen: nothing to release. Forced Program End is never released by
  // Execute: the run is ending.
  if (run.hold.frozen == RunFrozenLevel::kNone)
    return Result<std::optional<ProgramExecutionScopeStateDTO>>::Ok(program_execution_scope_locked(run));
  if (run.hold.frozen == RunFrozenLevel::kProgramEnd)
    return Result<std::optional<ProgramExecutionScopeStateDTO>>::Err(
        release_block_error(ProgramSelectionReleaseBlockReasonDTO::kProgramHaltActive));
  run.hold.frozen = RunFrozenLevel::kNone;
  run.hold.frozen_by = StopEventId(0U);
  ++hold_revision_;
  fence_facts_changed = true;
  return Result<std::optional<ProgramExecutionScopeStateDTO>>::Ok(program_execution_scope_locked(run));
}

Result<RuntimeScaleAcceptedDTO> ResourceAddressedExecutionKernel::set_runtime_scale_impl(
    OperationCommitGuard& commit, const RuntimeScaleRequestDTO& request,
    const std::uint64_t value_sequence, const std::optional<RequestKey>& control_request_id_if_sole) {
  if (request.request_context.source_label.empty() || !request.operation_id.nonzero() ||
      !request.expected_operation_revision.nonzero() || !std::isfinite(request.scale) ||
      request.scale < 0.0 || request.scale > 1.0 || !request.attribution.locally_valid()) {
    return reject<RuntimeScaleAcceptedDTO>(ErrorReason::runtime_scale_request_invalid, ErrorCode::kInvalidRequest);
  }

  struct ScaleEffectTarget final {
    IResolvedParticipantExecutionEngine* engine{};
    ResolvedRuntimeScaleCommandDTO command;
  };
  std::vector<ScaleEffectTarget> effect_targets;
  RuntimeScaleAcceptedDTO accepted{request.request_context.request_key,
                                   RequestReplayStatusDTO::kAcceptedNew,
                                   request.operation_id,
                                   request.expected_operation_revision,
                                   request.scale,
                                   RuntimeScaleGeneration(0U),
                                   0};
  {
    // The caller holds this operation's commit guard (try-locked).
    std::unique_lock state_lock(state_mutex_);
    if (auto* operation = find_active_operation_locked(request.operation_id);
        operation != nullptr && operation->pending_runtime_scale.has_value() &&
        operation->pending_runtime_scale->value_sequence == value_sequence) {
      // Taken: a newer value has a later sequence and stays pending.
      operation->pending_runtime_scale->request.reset();
      operation->pending_runtime_scale->control_request_id_if_sole.reset();
      if (!operation->pending_runtime_scale->failure.has_value())
        operation->pending_runtime_scale.reset();
    }
    auto* active_operation = find_active_operation_locked(request.operation_id);
    if (active_operation == nullptr) {
      return reject<RuntimeScaleAcceptedDTO>(ErrorReason::operation_not_resident, ErrorCode::kMissingReference);
    }
    // Like Stop, runtime scale resolves to the operation's current revision;
    // the caller's expected revision is informational.
    if (!active_operation->runtime_scale_status.has_value() ||
        std::any_of(active_operation->participants.begin(), active_operation->participants.end(),
                    [](const auto& participant) {
                      return participant.payload_kind != OperationParticipantPayloadKind::kMotion ||
                             !participant.binding.value().control_path ||
                             !participant.binding.value().control_path->runtime_scale_qualification;
                    })) {
      return reject<RuntimeScaleAcceptedDTO>(ErrorReason::runtime_scale_unsupported, ErrorCode::kUnsupportedCapability);
    }
    for (const auto& participant : active_operation->participants) {
      const auto availability = runtime_scale_availability_of(participant.engine);
      if (availability == RuntimeScaleMechanismAvailability::kLaneUnsupported) {
        return reject<RuntimeScaleAcceptedDTO>(ErrorReason::runtime_scale_unsupported, ErrorCode::kUnsupportedCapability);
      }
      if (availability == RuntimeScaleMechanismAvailability::kControllerNotListening) {
        return reject<RuntimeScaleAcceptedDTO>(ErrorReason::runtime_scale_controller_not_listening,
                                  ErrorCode::kUnsupportedCapability);
      }
    }
    // OD-72: latest value wins. A speed change is never refused as busy or
    // stale: the caller's expected generation is informational, and this
    // operation's commit guard orders the acceptances (and their journal
    // rows) by generation; the value sequence orders their effects at the
    // participant.
    const auto current_generation =
        active_operation->runtime_scale_status->runtime_scale_generation;
    const auto state = active_operation->state.state;
    if (state != OperationStateKind::kPlanning && state != OperationStateKind::kValidating &&
        state != OperationStateKind::kPrepared && state != OperationStateKind::kDispatching &&
        state != OperationStateKind::kExecuting) {
      return reject<RuntimeScaleAcceptedDTO>(ErrorReason::runtime_scale_state_invalid, ErrorCode::kInvalidStateTransition);
    }
    if (current_generation.value() == std::numeric_limits<std::uint64_t>::max()) {
      return reject<RuntimeScaleAcceptedDTO>(ErrorReason::runtime_scale_generation_exhausted, ErrorCode::kInternalError);
    }

    const RuntimeScaleGeneration next_generation(current_generation.value() + 1U);
    accepted = RuntimeScaleAcceptedDTO{request.request_context.request_key,
                                       RequestReplayStatusDTO::kAcceptedNew,
                                       request.operation_id,
                                       active_operation->state.operation_revision,
                                       request.scale,
                                       next_generation,
                                       clock_.now()};
    auto accepted_status = *active_operation->runtime_scale_status;
    accepted_status.runtime_scale_generation = next_generation;
    accepted_status.requested_scale = request.scale;
    accepted_status.state = RuntimeScaleApplicationState::kPending;
    accepted_status.updated_at_ns = accepted.accepted_at_ns;
    for (auto& participant : accepted_status.participants) {
      participant.accepted_generation = next_generation;
      participant.commanded_scale = request.scale;
      participant.state = RuntimeScaleApplicationState::kPending;
      participant.error.reset();
    }
    auto accepted_state = active_operation->state;
    accepted_state.runtime_scale_generation = next_generation;
    accepted_state.updated_at_ns = accepted.accepted_at_ns;
    stamp_operation_capture_locked(*active_operation, accepted_state);
    // OD-149: the row goes through the journal queue in this section, like
    // every other Kernel row (the writer writes it later); a row that cannot
    // be written is counted and alarmed by the queue and never holds the
    // status. Nothing here touches the disk.
    post_journal_record_locked(JournalRecord{
        JournalRuntimeScaleAccepted{request, accepted, accepted_state, accepted_status},
        "runtime_scale_accepted", request.request_context.request_key});
    if (control_request_id_if_sole.has_value()) {
      // The sole live operation of its control request: an exact replay
      // reports it (the reply itself names no operation).
      const auto replay = runtime_scale_control_replay_ledger_.find(*control_request_id_if_sole);
      if (replay != runtime_scale_control_replay_ledger_.end()) {
        replay->accepted.active_operation_id = accepted.operation_id;
        replay->accepted.active_operation_revision = accepted.operation_revision;
        replay->accepted.active_operation_scale_generation = accepted.runtime_scale_generation;
      }
    }
    // Applied in the same section as its posted row (the post noted the
    // change): no window in which the operation could have moved on.
    active_operation->state = std::move(accepted_state);
    active_operation->runtime_scale_status = std::move(accepted_status);
    effect_targets.reserve(active_operation->participants.size());
    for (std::size_t index = 0U; index < active_operation->participants.size(); ++index) {
      const auto& current_participant = active_operation->participants[index];
      const auto& binding = current_participant.binding.value();
      const auto& control = *binding.control_path;
      const auto& qualification = *control.runtime_scale_qualification;
      const auto& operation_participant = active_operation->state.participants[index];
      effect_targets.push_back(ScaleEffectTarget{
          current_participant.engine,
          ResolvedRuntimeScaleCommandDTO{request.operation_id,
                                         accepted.operation_revision,
                                         operation_participant.participant_id,
                                         binding.controllable_component_id,
                                         binding.command_target_id,
                                         binding.capability_id,
                                         control.control_domain_id,
                                         control.control_domain_revision,
                                         control.control_binding_id,
                                         control.control_binding_revision,
                                         operation_participant.command_id,
                                         control.controller_topology_id,
                                         control.topology_revision,
                                         control.control_route_id,
                                         qualification.scaling_domain_id,
                                         current_participant.resources,
                                         control.active_control_configuration_id,
                                         control.active_control_configuration_generation,
                                         current_generation,
                                         next_generation,
                                         request.scale,
                                         value_sequence}});
    }
    // Lifetime borrow of the captured engines until their calls return.
    if (!effect_targets.empty()) ++runtime_scale_effect_calls_in_flight_;
    state_lock.unlock();
    commit.release();
  }
  const ScopeExit release_effect_borrow([&] {
    if (effect_targets.empty()) return;
    std::lock_guard state_lock(state_mutex_);
    --runtime_scale_effect_calls_in_flight_;
  });

  // No blocking guard on this thread: a refused or mismatched effect is kept
  // as the operation's pending failure and recorded by the host's next
  // reconcile pass (OD-149), which the kept failure wakes (OD-499 (57) F11).
  const auto mark_failed = [&](IResolvedParticipantExecutionEngine* engine, ErrorDTO failure,
                               const char* reason) {
    std::lock_guard state_lock(state_mutex_);
    auto* active_operation = find_active_operation_locked(request.operation_id);
    if (active_operation == nullptr || !active_operation->runtime_scale_status.has_value() ||
        active_operation->state.operation_revision != accepted.operation_revision ||
        active_operation->runtime_scale_status->runtime_scale_generation !=
            accepted.runtime_scale_generation)
      return;
    if (!active_operation->pending_runtime_scale.has_value())
      active_operation->pending_runtime_scale.emplace();
    active_operation->pending_runtime_scale->failure = ActiveOperation::PendingRuntimeScaleFailure{
        engine, accepted.operation_revision, accepted.runtime_scale_generation,
        std::move(failure), reason};
    // OD-499 (57) F11: the pending failure wakes the reconcile lane.
    NotifyExecutionEventChange();
  };
  for (const auto& target : effect_targets) {
    const auto commanded = [&]() -> Result<ResolvedRuntimeScaleAcceptedDTO> {
      try {
        return target.engine->set_runtime_scale(target.command);
      } catch (...) {
        return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
            MakeError(ErrorCode::kInvariantViolation, ErrorReason::runtime_scale_effect_outcome_unknown));
      }
    }();
    if (!commanded.ok()) {
      mark_failed(target.engine, commanded.error(), "runtime_scale_effect_rejected");
      continue;
    }
    const auto& exact = commanded.value();
    const auto& resolved_command = target.command;
    const bool acceptance_matches =
        exact.operation_id == resolved_command.operation_id &&
        exact.operation_revision == resolved_command.operation_revision &&
        exact.participant_id == resolved_command.participant_id &&
        exact.controllable_component_id == resolved_command.controllable_component_id &&
        exact.command_target_id == resolved_command.command_target_id &&
        exact.capability_id == resolved_command.capability_id &&
        exact.control_domain_id == resolved_command.control_domain_id &&
        exact.control_domain_revision == resolved_command.control_domain_revision &&
        exact.control_binding_id == resolved_command.control_binding_id &&
        exact.control_binding_revision == resolved_command.control_binding_revision &&
        exact.controller_goal_id == resolved_command.controller_goal_id &&
        exact.controller_topology_id == resolved_command.controller_topology_id &&
        exact.topology_revision == resolved_command.topology_revision &&
        exact.control_route_id == resolved_command.control_route_id &&
        exact.scaling_domain_id == resolved_command.scaling_domain_id &&
        exact.resources == resolved_command.resources &&
        exact.active_control_configuration_id == resolved_command.active_control_configuration_id &&
        exact.active_control_configuration_generation ==
            resolved_command.active_control_configuration_generation &&
        exact.accepted_generation == resolved_command.requested_runtime_scale_generation &&
        std::abs(exact.commanded_scale - resolved_command.requested_scale) <= 1e-12;
    if (!acceptance_matches) {
      mark_failed(target.engine,
                  MakeError(ErrorCode::kInvariantViolation, ErrorReason::runtime_scale_acceptance_mismatch),
                  "runtime_scale_acceptance_mismatch");
    }
    // Status follows from the reconcile poll (apply_runtime_scale_status).
  }
  return Result<RuntimeScaleAcceptedDTO>::Ok(std::move(accepted));
}

Result<RuntimeScaleControlAcceptedDTO> ResourceAddressedExecutionKernel::set_runtime_scale_control(
    const RuntimeScaleControlRequestDTO& request) {
  if (request.request_context.source_label.empty() || request.selector.program_binding_id.empty() ||
      (request.selector.group_targets.empty() &&
       (request.selector.component_id.empty() || request.selector.command_target_id.empty())) ||
      !std::isfinite(request.scale) || request.scale < 0.0 || request.scale > 1.0 ||
      !request.attribution.locally_valid()) {
    return reject<RuntimeScaleControlAcceptedDTO>(ErrorReason::runtime_scale_control_request_invalid, ErrorCode::kInvalidRequest);
  }

  // Lock scope: state_mutex_ only, one section. Execute reads the setting
  // (with its value sequence) in the same section that inserts its
  // operation, so an operation is either inserted later and seeded with the
  // new setting, or is already resident and selected below; either way every
  // participant reaches the latest value, ordered by the value sequence
  // (latest value wins, OD-72). The setting stores, the per-operation
  // speed steps (run_runtime_scale_step) and the SetScale publishes run
  // without it. Neither submission_mutex_ nor a journal write is on this
  // path; emergency Stop never waits for it.
  RuntimeScaleControlAcceptedDTO accepted{
      request.request_context.request_key,
      RequestReplayStatusDTO::kAcceptedNew,
      request.selector,
      request.scale,
      RuntimeScaleControlGeneration(0U),  // the next generation, below
      std::nullopt,
      std::nullopt,
      std::nullopt,
      0};
  // OD-72: every participant of the scope gets the value as its ramp target,
  // idle or moving (a starting motion reads it when it registers its ramp).
  std::vector<IResolvedParticipantExecutionEngine*> setting_targets;
  std::uint64_t value_sequence = 0U;
  std::vector<OperationNumber> pending_operations;
  {
    std::lock_guard state_lock(state_mutex_);
    const auto replay =
        runtime_scale_control_replay_ledger_.find(request.request_context.request_key);
    if (replay != runtime_scale_control_replay_ledger_.end()) {
      if (!SameRequestIgnoringClientAddress(replay->request, request)) {
        return Result<RuntimeScaleControlAcceptedDTO>::Err(
            MakeError("request_id_conflict", ErrorReason::request_id_conflict));
      }
      auto accepted = replay->accepted;
      accepted.replay_status = RequestReplayStatusDTO::kReplayedExact;
      return Result<RuntimeScaleControlAcceptedDTO>::Ok(std::move(accepted));
    }
    const auto resolved = resolve_runtime_scale_control_locked(request.selector);
    if (!resolved.ok()) {
      return Result<RuntimeScaleControlAcceptedDTO>::Err(resolved.error());
    }
    const auto setting =
        std::find_if(runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
                     [&](const RuntimeScaleControlSetting& candidate) {
                       return candidate.resolution.same_control_scope(resolved.value());
                     });
    // OD-72: latest value wins; the caller's expected generation is
    // informational and never refuses a speed change.
    const auto current_generation = setting == runtime_scale_control_settings_.end()
                                        ? RuntimeScaleControlGeneration(0U)
                                        : setting->generation;
    if (current_generation.value() == std::numeric_limits<std::uint64_t>::max()) {
      return reject<RuntimeScaleControlAcceptedDTO>(ErrorReason::runtime_scale_control_generation_exhausted, ErrorCode::kInternalError);
    }

    // Validate the exact scope setting plus the per-member effective settings
    // as one bounded atomic update. Aggregate selectors retain their own
    // generation for replay while writing through to the singular settings
    // used to seed later independent motions.
    std::vector<RuntimeScaleControlScope> target_settings;
    target_settings.reserve(resolved.value().members.size() + 1U);
    target_settings.push_back(resolved.value());
    if (resolved.value().members.size() > 1U) {
      for (const auto& member : resolved.value().members) {
        target_settings.push_back(RuntimeScaleControlScope{member.selector, {member}});
      }
    }
    auto projected_setting_count = runtime_scale_control_settings_.size();
    auto projected_memberships = std::accumulate(
        runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
        std::size_t{0U}, [](const std::size_t total, const RuntimeScaleControlSetting& retained) {
          return total + retained.resolution.members.size();
        });
    for (const auto& target : target_settings) {
      const auto same_scope = std::find_if(
          runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
          [&](const RuntimeScaleControlSetting& retained) {
            return retained.resolution.same_control_scope(target);
          });
      if (same_scope != runtime_scale_control_settings_.end()) {
        if (target.members.size() == 1U &&
            same_scope->generation.value() == std::numeric_limits<std::uint64_t>::max()) {
          return reject<RuntimeScaleControlAcceptedDTO>(ErrorReason::runtime_scale_control_generation_exhausted, ErrorCode::kInternalError);
        }
        continue;
      }
      const auto same_selector = std::find_if(
          runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
          [&](const RuntimeScaleControlSetting& retained) {
            return retained.resolution.selector == target.selector;
          });
      if (same_selector == runtime_scale_control_settings_.end()) {
        ++projected_setting_count;
      } else {
        projected_memberships -= same_selector->resolution.members.size();
      }
      projected_memberships += target.members.size();
    }
    if (projected_setting_count > registrations_.size() + kMaxProgramExecutionGroups ||
        projected_memberships > kMaxProgramExecutionMemberships) {
      return reject<RuntimeScaleControlAcceptedDTO>(ErrorReason::runtime_scale_control_capacity_exhausted, ErrorCode::kInvalidStateTransition);
    }
    const auto projected = runtime_scale_control_locked(request.selector, false);
    if (!projected.ok()) {
      return Result<RuntimeScaleControlAcceptedDTO>::Err(projected.error());
    }
    if (!projected.value().supported || projected.value().frozen) {
      return Result<RuntimeScaleControlAcceptedDTO>::Err(projected.value().reason.value_or(MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_scale_control_unavailable)));
    }
    accepted.accepted_at_ns = clock_.now();
    accepted.control_generation = RuntimeScaleControlGeneration(current_generation.value() + 1U);
    value_sequence = next_runtime_scale_value_sequence();
    const auto upsert_setting = [&](RuntimeScaleControlScope resolution,
                                    const RuntimeScaleControlGeneration generation) {
      auto retained = std::find_if(
          runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
          [&](const RuntimeScaleControlSetting& candidate) {
            return candidate.resolution.same_control_scope(resolution);
          });
      if (retained == runtime_scale_control_settings_.end()) {
        // A portable selector replaces a stale route resolution instead of
        // accumulating aliases as control configurations change.
        std::erase_if(runtime_scale_control_settings_, [&](const auto& candidate) {
          return candidate.resolution.selector == resolution.selector;
        });
        runtime_scale_control_settings_.push_back(
            RuntimeScaleControlSetting{std::move(resolution), generation, request.scale});
      } else {
        retained->resolution = std::move(resolution);
        retained->generation = generation;
        retained->requested_scale = request.scale;
      }
    };
    upsert_setting(resolved.value(), accepted.control_generation);
    if (resolved.value().members.size() > 1U) {
      for (const auto& member : resolved.value().members) {
        RuntimeScaleControlScope singular{member.selector, {member}};
        const auto retained = std::find_if(
            runtime_scale_control_settings_.begin(), runtime_scale_control_settings_.end(),
            [&](const RuntimeScaleControlSetting& candidate) {
              return candidate.resolution.same_control_scope(singular);
            });
        const auto generation = retained == runtime_scale_control_settings_.end()
                                    ? RuntimeScaleControlGeneration(1U)
                                    : RuntimeScaleControlGeneration(retained->generation.value() + 1U);
        upsert_setting(std::move(singular), generation);
      }
    }
    const auto matches_scope = [&](const RuntimeParticipantBindingDTO& binding) {
      if (!binding.control_path || !binding.control_path->runtime_scale_qualification) return false;
      const auto& control = *binding.control_path;
      const auto& qualification = *control.runtime_scale_qualification;
      return std::any_of(
          resolved.value().members.begin(), resolved.value().members.end(),
          [&](const auto& member) {
            return control.control_domain_id == member.control_domain_id &&
                   control.control_domain_revision == member.control_domain_revision &&
                   control.control_binding_id == member.control_binding_id &&
                   control.control_binding_revision == member.control_binding_revision &&
                   qualification.scaling_domain_id == member.scaling_domain_id &&
                   control.active_control_configuration_id ==
                       member.active_control_configuration_id &&
                   control.active_control_configuration_generation ==
                       member.active_control_configuration_generation;
          });
    };
    for (const auto& registration : registrations_) {
      if (registration.engine == nullptr || !matches_scope(registration.binding.value()) ||
          std::find(setting_targets.begin(), setting_targets.end(), registration.engine) !=
              setting_targets.end())
        continue;
      setting_targets.push_back(registration.engine);
    }
    // Lifetime borrow of these engines until the store calls below return.
    if (!setting_targets.empty()) ++runtime_scale_setting_stores_in_flight_;
    // Per-operation speed step, run below on this thread (or by the next
    // reconcile pass when the commit guard is busy): the latest value
    // overwrites a pending one.
    const auto selected_live = [&](const ActiveOperation& operation) {
      return !operation.ended() && !operation.move_ending() &&
             operation.runtime_scale_status.has_value() &&
             std::any_of(operation.participants.begin(), operation.participants.end(),
                         [&](const auto& participant) {
                           return participant.payload_kind ==
                                      OperationParticipantPayloadKind::kMotion &&
                                  matches_scope(participant.binding.value());
                         });
    };
    // A speed change never withdraws a blend: the participant holds its ramp
    // while the blend's send is open. An already accepted blend transfers
    // first, so the step below addresses the motion that now runs.
    for (auto& [id, operation] : active_operations_) {
      if (!selected_live(*operation)) continue;
      if (!operation->pending_motion_takeover.empty() &&
          operation->pending_motion_takeover.mapped()->blend_token)
        (void)transfer_accepted_blend_locked(*operation);
    }
    const auto live_count =
        std::count_if(active_operations_.begin(), active_operations_.end(),
                      [&](const auto& item) { return selected_live(*item.second); });
    for (auto& [operation_id, operation] : active_operations_) {
      if (!selected_live(*operation)) continue;
      auto context = request.request_context;
      // Each member operation's scale request is a Kernel action of its own.
      context.request_key = mint_kernel_request_key();
      if (!operation->pending_runtime_scale.has_value()) operation->pending_runtime_scale.emplace();
      auto& pending = *operation->pending_runtime_scale;
      pending.request = RuntimeScaleRequestDTO{
          std::move(context), operation_id, operation->state.operation_revision,
          operation->runtime_scale_status->runtime_scale_generation, request.scale,
          request.attribution};
      pending.value_sequence = value_sequence;
      pending.control_request_id_if_sole =
          live_count == 1 ? std::optional<RequestKey>(request.request_context.request_key)
                          : std::nullopt;
      pending_operations.push_back(operation_id);
    }
    runtime_scale_control_replay_ledger_.erase_if(
        [&](const RuntimeScaleControlReplayEntry& entry) {
          return entry.accepted.selector == request.selector ||
                 entry.scope.same_control_scope(resolved.value());
        });
    // At most request_replay_capacity entries; the oldest leaves first, as in
    // the Stop ledger. A replay of an evicted id is a new request.
    if (runtime_scale_control_replay_ledger_.size() >= config_.request_replay_capacity)
      runtime_scale_control_replay_ledger_.pop_front();
    runtime_scale_control_replay_ledger_.push_back(
        RuntimeScaleControlReplayEntry{request, accepted, resolved.value()});
  }
  if (!setting_targets.empty()) {
    const ScopeExit release_setting_borrow([&] {
      std::lock_guard state_lock(state_mutex_);
      --runtime_scale_setting_stores_in_flight_;
    });
    for (auto* engine : setting_targets)
      engine->store_runtime_scale_setting(request.scale, value_sequence);
  }
  // OD-149: each live operation's speed step runs here, on the speed-scale
  // thread, after the stores, so a live operation's engine acknowledgement
  // never precedes its setting. A busy commit guard leaves the step pending
  // for the host's next reconcile pass; this thread never waits for it.
  for (const auto& operation_id : pending_operations) run_runtime_scale_step(operation_id);
  return Result<RuntimeScaleControlAcceptedDTO>::Ok(std::move(accepted));
}

void ResourceAddressedExecutionKernel::run_runtime_scale_step(
    const OperationNumber& operation_id) noexcept {
  // OD-149: one operation's speed step, on the speed-scale thread or the
  // host's reconcile pass. Never waits for the commit guard: a busy guard
  // leaves the step pending for the next reconcile pass. Under the guard only
  // memory work (the row is posted to the journal queue); the engine call
  // follows the guard's release (set_runtime_scale_impl).
  try {
    OperationCommitGuard commit(*this, operation_id, std::try_to_lock);
    if (!commit.claimed()) {
      // OD-499 (57) F11: the step stays pending; the gate's release owes the
      // next reconcile pass.
      std::lock_guard state_lock(state_mutex_);
      if (auto* operation = find_active_operation_locked(operation_id);
          operation != nullptr && operation->pending_runtime_scale.has_value())
        operation->owe_reconcile_at_commit_release();
      return;
    }
    std::optional<ActiveOperation::PendingRuntimeScale> entry;
    {
      std::unique_lock state_lock(state_mutex_);
      auto* operation = find_active_operation_locked(operation_id);
      if (operation == nullptr || !operation->pending_runtime_scale.has_value()) return;
      // A candidate between its hand-over's "decide" and "close" steps
      // (OD-175 D3, gate 4): the step stays pending, as for a busy commit
      // guard, and the host's next reconcile pass after the close runs it.
      // Other operations' steps are not held up.
      if (std::any_of(operation->participants.begin(), operation->participants.end(),
                      [](const auto& row) { return row.handover_source_execution_id != 0U; }))
        return;
      // A recorded failure first, then the latest value (if any).
      auto failure = std::move(operation->pending_runtime_scale->failure);
      operation->pending_runtime_scale->failure.reset();
      if (!operation->pending_runtime_scale->request.has_value())
        operation->pending_runtime_scale.reset();
      else
        entry = *operation->pending_runtime_scale;
      if (failure.has_value() && operation->runtime_scale_status.has_value() &&
          operation->state.operation_revision == failure->revision &&
          operation->runtime_scale_status->runtime_scale_generation == failure->generation) {
        auto status = *operation->runtime_scale_status;
        status.state = RuntimeScaleApplicationState::kFailed;
        status.updated_at_ns = clock_.now();
        const auto* participant = operation->participant_for(failure->engine);
        const auto row = std::find_if(
            status.participants.begin(), status.participants.end(), [&](const auto& candidate) {
              return participant != nullptr &&
                     candidate.participant_id == participant->slot_owner.participant_id;
            });
        if (row != status.participants.end()) {
          row->state = RuntimeScaleApplicationState::kFailed;
          row->error = std::move(failure->error);
        }
        (void)retain_runtime_scale_observation_locked(*operation, std::move(status),
                                                      failure->reason);
      }
    }
    if (entry.has_value())
      (void)set_runtime_scale_impl(commit, *entry->request, entry->value_sequence,
                                   entry->control_request_id_if_sole);
  } catch (...) {
  }
}

Result<void> ResourceAddressedExecutionKernel::retain_runtime_scale_observation_locked(
    ActiveOperation& operation, RuntimeScaleStatusDTO status, const char* reason) {
  const auto& prior = *operation.runtime_scale_status;
  // Freshness and virtual time are live observations, not journal events.
  // Keep every current sample but persist only a change of scale/application
  // or fault. Exact identity/generation checks precede this owner-local call.
  const bool unchanged =
      prior.operation_id == status.operation_id &&
      prior.operation_revision == status.operation_revision &&
      prior.runtime_scale_generation == status.runtime_scale_generation &&
      prior.requested_scale == status.requested_scale &&
      prior.effective_scale == status.effective_scale && prior.state == status.state &&
      std::equal(prior.participants.begin(), prior.participants.end(), status.participants.begin(),
                 status.participants.end(), [](const auto& left, const auto& right) {
                   return left.accepted_generation == right.accepted_generation &&
                          left.commanded_scale == right.commanded_scale &&
                          left.applied_scale == right.applied_scale &&
                          left.supported == right.supported && left.state == right.state &&
                          same_error(left.error, right.error);
                 });
  // The terminal transition records the end. A failed or rejected speed
  // status or a change in its errors is a separate fact.
  if (!unchanged && terminal(operation.state.state) &&
      status.state != RuntimeScaleApplicationState::kFailed &&
      status.state != RuntimeScaleApplicationState::kRejected &&
      std::equal(prior.participants.begin(), prior.participants.end(),
                 status.participants.begin(), status.participants.end(),
                 [](const auto& left, const auto& right) {
                   return same_error(left.error, right.error);
                 })) {
    note_operation_change_locked(true);
  } else if (!unchanged) {
    auto captured = operation.state;
    auto durable = record_operation_state_locked(captured, &status, reason, {}, std::nullopt,
                                                 /*runtime_scale_observation=*/true);
    if (!durable.ok()) {
      return Result<void>::Err(durable.error());
    }
    if (!durable.value()) return Result<void>::Ok();
    operation.state = std::move(captured);
  }
  operation.runtime_scale_status = std::move(status);
  return Result<void>::Ok();
}

Result<void> ResourceAddressedExecutionKernel::apply_runtime_scale_status(
    IResolvedParticipantExecutionEngine* engine,
    const ResolvedRuntimeScaleStatusDTO& resolved_status) {
  OperationCommitGuard commit(*this, resolved_status.operation_id);
  std::unique_lock state_lock(state_mutex_);
  auto* active_operation = find_active_operation_locked(resolved_status.operation_id);
  if (active_operation == nullptr || active_operation->recovery_effect_in_flight ||
      !active_operation->runtime_scale_status.has_value()) {
    return Result<void>::Ok();
  }
  const auto* active_participant = active_operation->participant_for(engine);
  if (active_participant == nullptr ||
      resolved_status.operation_revision < active_operation->state.operation_revision) {
    return Result<void>::Ok();
  }
  auto status = *active_operation->runtime_scale_status;
  const auto row =
      std::find_if(status.participants.begin(), status.participants.end(), [&](const auto& item) {
        return item.participant_id == active_participant->slot_owner.participant_id;
      });
  if (row == status.participants.end()) return Result<void>::Ok();
  auto& participant = *row;
  const auto& binding = active_participant->binding.value();
  const auto& control = *binding.control_path;
  const auto& qualification = *control.runtime_scale_qualification;
  const bool exact_target_matches =
      resolved_status.operation_id == status.operation_id &&
      resolved_status.operation_revision == status.operation_revision &&
      resolved_status.participant_id == participant.participant_id &&
      resolved_status.controllable_component_id == participant.controllable_component_id &&
      resolved_status.command_target_id == participant.command_target_id &&
      resolved_status.capability_id == participant.capability_id &&
      resolved_status.control_domain_id == participant.control_domain_id &&
      resolved_status.control_domain_revision == participant.control_domain_revision &&
      resolved_status.control_binding_id == participant.control_binding_id &&
      resolved_status.control_binding_revision == participant.control_binding_revision &&
      resolved_status.controller_goal_id == participant.controller_goal_id &&
      resolved_status.controller_topology_id == participant.controller_topology_id &&
      resolved_status.topology_revision == participant.topology_revision &&
      resolved_status.control_route_id == participant.control_route_id &&
      resolved_status.scaling_domain_id == participant.scaling_domain_id &&
      resolved_status.resources == participant.resources &&
      resolved_status.active_control_configuration_id ==
          participant.active_control_configuration_id &&
      resolved_status.active_control_configuration_generation ==
          participant.active_control_configuration_generation &&
      resolved_status.acknowledgement_source_epoch == control.provider_runtime_epoch;
  if (!exact_target_matches) {
    participant.state = RuntimeScaleApplicationState::kFailed;
    status.state = RuntimeScaleApplicationState::kFailed;
    participant.error =
        MakeError(ErrorCode::kInvariantViolation, ErrorReason::runtime_scale_status_identity_mismatch);
    status.updated_at_ns = clock_.now();
    return retain_runtime_scale_observation_locked(*active_operation, std::move(status),
                                                   "runtime_scale_status_identity_mismatch");
  }
  if (resolved_status.accepted_generation < status.runtime_scale_generation) {
    return Result<void>::Ok();
  }
  if (resolved_status.accepted_generation != status.runtime_scale_generation) {
    participant.state = RuntimeScaleApplicationState::kFailed;
    status.state = RuntimeScaleApplicationState::kFailed;
    participant.error = MakeError(ErrorCode::kInvariantViolation, ErrorReason::runtime_scale_status_generation_mismatch);
    status.updated_at_ns = clock_.now();
    return retain_runtime_scale_observation_locked(*active_operation, std::move(status),
                                                   "runtime_scale_status_generation_mismatch");
  }
  const auto valid_scale = [](const double scale) {
    return std::isfinite(scale) && scale >= 0.0 && scale <= 1.0;
  };
  const auto observed_state = resolved_status.state;
  if (resolved_status.acknowledgement_timestamp_ns < 0 ||
      resolved_status.acknowledgement_sequence > 9'007'199'254'740'991ULL ||
      !std::isfinite(resolved_status.virtual_trajectory_time_s) ||
      resolved_status.virtual_trajectory_time_s < 0.0 ||
      !valid_scale(resolved_status.commanded_scale) ||
      !valid_scale(resolved_status.applied_scale) ||
      (observed_state != RuntimeScaleApplicationState::kPending &&
       observed_state != RuntimeScaleApplicationState::kApplied &&
       observed_state != RuntimeScaleApplicationState::kRejected &&
       observed_state != RuntimeScaleApplicationState::kFailed)) {
    // Unchanged observations skip serialization, not validation. Never put
    // invalid provider scalars into the live owner projection.
    participant.state = RuntimeScaleApplicationState::kFailed;
    status.state = RuntimeScaleApplicationState::kFailed;
    participant.error = MakeError(ErrorCode::kInvariantViolation, ErrorReason::runtime_scale_status_invalid);
    status.updated_at_ns = clock_.now();
    return retain_runtime_scale_observation_locked(*active_operation, std::move(status),
                                                   "runtime_scale_status_invalid");
  }
  participant.commanded_scale = resolved_status.commanded_scale;
  participant.applied_scale = resolved_status.applied_scale;
  participant.virtual_trajectory_time_s = resolved_status.virtual_trajectory_time_s;
  participant.acknowledgement_source_epoch = resolved_status.acknowledgement_source_epoch;
  participant.acknowledgement_sequence = resolved_status.acknowledgement_sequence;
  participant.acknowledgement_timestamp_ns = resolved_status.acknowledgement_timestamp_ns;
  participant.supported = resolved_status.state != RuntimeScaleApplicationState::kRejected;
  participant.error = resolved_status.error;
  status.updated_at_ns = clock_.now();

  const bool stale = resolved_status.acknowledgement_timestamp_ns > 0 &&
                     status.updated_at_ns > resolved_status.acknowledgement_timestamp_ns &&
                     status.updated_at_ns - resolved_status.acknowledgement_timestamp_ns >
                         qualification.freshness_budget_ns;
  if (resolved_status.error.has_value() || stale) {
    participant.state = RuntimeScaleApplicationState::kFailed;
    status.state = RuntimeScaleApplicationState::kFailed;
    if (stale && !participant.error.has_value()) {
      participant.error = MakeError(ErrorCode::kExecutionRejected, ErrorReason::runtime_scale_acknowledgement_stale);
    }
  } else {
    participant.state = resolved_status.state;
  }
  status.effective_scale = std::min_element(status.participants.begin(), status.participants.end(),
                                            [](const auto& left, const auto& right) {
                                              return left.applied_scale < right.applied_scale;
                                            })
                               ->applied_scale;
  status.state = RuntimeScaleApplicationState::kApplied;
  for (const auto& item : status.participants) {
    if (item.state == RuntimeScaleApplicationState::kFailed ||
        item.state == RuntimeScaleApplicationState::kRejected) {
      status.state = item.state;
      break;
    }
    if (item.state != RuntimeScaleApplicationState::kApplied ||
        std::abs(item.commanded_scale - status.requested_scale) > 1e-12 ||
        std::abs(item.applied_scale - status.requested_scale) > 1e-12)
      status.state = RuntimeScaleApplicationState::kPending;
  }
  return retain_runtime_scale_observation_locked(*active_operation, std::move(status),
                                                 "runtime_scale_status_observed");
}

Result<RuntimeScaleStatusDTO> ResourceAddressedExecutionKernel::get_runtime_scale(
    const OperationNumber& operation_id) const {
  if (!operation_id.nonzero()) {
    return reject<RuntimeScaleStatusDTO>(ErrorReason::operation_id_empty, ErrorCode::kInvalidRequest);
  }
  std::lock_guard state_lock(state_mutex_);
  const auto* active_operation = find_active_operation_locked(operation_id);
  if (active_operation == nullptr) {
    return reject<RuntimeScaleStatusDTO>(ErrorReason::operation_not_resident, ErrorCode::kMissingReference);
  }
  if (!active_operation->runtime_scale_status.has_value()) {
    return reject<RuntimeScaleStatusDTO>(ErrorReason::runtime_scale_unsupported, ErrorCode::kUnsupportedCapability);
  }
  return Result<RuntimeScaleStatusDTO>::Ok(*active_operation->runtime_scale_status);
}

}  // namespace manyforge::core
