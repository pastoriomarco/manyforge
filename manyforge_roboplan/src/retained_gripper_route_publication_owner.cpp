#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <manyforge_roboplan/retained_gripper_route_publication_owner.hpp>
#include <manyforge_roboplan/retained_execution_host.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <set>
#include <utility>

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

template <typename Value>
[[nodiscard]] core::Result<Value> route_publication_error(
    const core::ErrorReason reason,
    const core::ErrorCode code = core::ErrorCode::kInvariantViolation) {
  return core::Result<Value>::Err(core::MakeError(code, reason));
}

/// The refusal with a peer's typed error as its cause (C18): an inner
/// refusal that was copied into the message becomes the cause.
template <typename Value>
[[nodiscard]] core::Result<Value> route_publication_cause_error(
    const core::ErrorReason reason, core::ErrorDTO cause,
    const core::ErrorCode code = core::ErrorCode::kInvariantViolation) {
  auto error = core::MakeError(code, reason);
  core::SetCause(error, std::move(cause));
  return core::Result<Value>::Err(std::move(error));
}

}  // namespace

RetainedGripperRoutePublicationOwner::
    RetainedGripperRoutePublicationOwner(
        std::shared_ptr<RetainedGripperRuntime> gripper,
        std::shared_ptr<core::IClock> clock,
        core::ResourceAddressedExecutionKernel& kernel,
        CellKernelCandidateBuilder cell_candidate_builder, RetainedCellRuntime* cell_owner)
    : gripper_(std::move(gripper)), clock_(std::move(clock)), kernel_(kernel),
      cell_candidate_builder_(std::move(cell_candidate_builder)), cell_owner_(cell_owner) {
  if (!clock_)
    throw core::ProblemError("native_gripper_route_publication.clock",
                             core::ProblemKind::incomplete);
  if (cell_owner_ && &cell_owner_->addressed_kernel() != &kernel_)
    throw core::ProblemError("native_gripper_route_publication.cell_kernel",
                             core::ProblemKind::mismatch);
  if (gripper_ == nullptr || gripper_->participant_engine() == nullptr) {
    throw core::ProblemError("native_gripper_route_publication.gripper",
                             core::ProblemKind::missing);
  }
  const auto binding = gripper_->binding();
  const auto registration = gripper_->registration();
  if (!binding.value().control_path.has_value() ||
      binding.value().resources.empty() || registration.engine == nullptr ||
      registration.engine != gripper_->participant_engine() ||
      registration.binding.value() != binding.value()) {
    throw core::ProblemError("native_gripper_route_publication.participant",
                             core::ProblemKind::mismatch);
  }
}

void RetainedGripperRoutePublicationOwner::BindParticipantPeers(
    const std::shared_ptr<RetainedGripperRoutePublicationOwner>& root,
    std::map<core::ControlDomainId,
        std::shared_ptr<RetainedGripperRoutePublicationOwner>> peers) {
  if (root.get() != this || !participant_peers_.empty() ||
      transition_mutex_ != &mutex_)
    throw core::ProblemError("native_gripper_route_publication.peer_map",
                             core::ProblemKind::mismatch);
  const auto own = gripper_->binding();
  for (const auto& [domain, peer] : peers) {
    if (!peer || peer.get() == this || &peer->kernel_ != &kernel_ ||
        peer->clock_.get() != clock_.get() ||
        peer->cell_owner_ != cell_owner_ ||
        !peer->participant_peers_.empty() || peer->transition_mutex_ != &peer->mutex_)
      throw core::ProblemError("native_gripper_route_publication.peer_map.owner",
                               core::ProblemKind::mismatch);
    const auto binding = peer->gripper_->binding();
    if (!binding.value().control_path ||
        binding.value().control_path->control_domain_id != domain ||
        (own.value().control_path && own.value().control_path->control_domain_id == domain))
      throw core::ProblemError("native_gripper_route_publication.peer_map.domain",
                               core::ProblemKind::duplicate);
  }
  for (const auto& [domain, peer] : peers) {
    static_cast<void>(domain);
    peer->transition_owner_ = root;
    peer->transition_mutex_ = &mutex_;
  }
  participant_peers_.swap(peers);
}

core::Result<std::shared_ptr<void>>
RetainedGripperRoutePublicationOwner::PinTransitionOwner() const {
  if (transition_mutex_ == &mutex_)
    return core::Result<std::shared_ptr<void>>::Ok({});
  auto owner = transition_owner_.lock();
  if (!owner)
    return route_publication_error<std::shared_ptr<void>>(
        core::ErrorReason::route_publication_cell_owner_missing,
        core::ErrorCode::kMissingReference);
  return core::Result<std::shared_ptr<void>>::Ok(std::move(owner));
}

core::Result<std::vector<core::RuntimeParticipantBinding>>
RetainedGripperRoutePublicationOwner::ReadCurrentPhysicalParticipants(
    const core::ActiveControlConfigurationDTO& configuration) const {
  if (!configuration.locally_valid() ||
      configuration.state !=
          core::ActiveControlConfigurationStateDTO::kReconciled) {
    return route_publication_error<
        std::vector<core::RuntimeParticipantBinding>>(
        core::ErrorReason::route_publication_configuration_invalid,
        core::ErrorCode::kInvalidRequest);
  }
  if (configuration.binding_routes.empty()) {
    return route_publication_error<
        std::vector<core::RuntimeParticipantBinding>>(
        core::ErrorReason::route_publication_gripper_scope_invalid,
        core::ErrorCode::kInvalidRequest);
  }

  const auto owner_binding = gripper_->binding();
  if (owner_binding.value().control_path &&
      owner_binding.value().control_path->control_domain_id != configuration.control_domain_id) {
    const auto peer = participant_peers_.find(configuration.control_domain_id);
    if (peer != participant_peers_.end())
      return peer->second->ReadCurrentPhysicalParticipants(configuration);
  }
  // Root transition -> scalar-local -> actual gripper mutex. Delegation above
  // never holds the shared nonrecursive mutex while the peer acquires it.
  const auto transition_owner = PinTransitionOwner();
  if (!transition_owner.ok()) return core::Result<std::vector<core::RuntimeParticipantBinding>>::Err(transition_owner.error());
  std::unique_lock transition_lock(*transition_mutex_);
  std::unique_lock local_lock(mutex_, std::defer_lock);
  if (transition_mutex_ != &mutex_) local_lock.lock();
  const auto installed_owner = ValidateInstalledOwner(transition_owner.value());
  if (!installed_owner.ok()) return core::Result<std::vector<core::RuntimeParticipantBinding>>::Err(installed_owner.error());
  if (configuration.binding_routes.size() != gripper_->registrations().size())
    return route_publication_error<std::vector<core::RuntimeParticipantBinding>> (
        core::ErrorReason::route_publication_gripper_scope_invalid,
        core::ErrorCode::kInvalidRequest);
  const auto binding = gripper_->binding();
  const auto& value = binding.value();
  if (!value.control_path.has_value()) {
    return route_publication_error<
        std::vector<core::RuntimeParticipantBinding>>(
        core::ErrorReason::route_publication_gripper_binding_missing,
        core::ErrorCode::kMissingReference);
  }
  std::vector<core::RuntimeParticipantBinding> representatives;
  for (const auto& registration : gripper_->registrations()) {
    const auto& current = registration.binding.value();
    if (!current.control_path)
      return route_publication_error<std::vector<core::RuntimeParticipantBinding>>(
          core::ErrorReason::route_publication_physical_binding_missing);
    const auto& route_path = *current.control_path;
    const auto selected = std::find_if(configuration.binding_routes.begin(), configuration.binding_routes.end(),
        [&](const auto& row) { return row.control_binding_id == route_path.control_binding_id; });
    if (route_path.control_domain_id != configuration.control_domain_id ||
        selected == configuration.binding_routes.end() ||
        route_path.control_binding_revision != selected->control_binding_revision)
      return route_publication_error<std::vector<core::RuntimeParticipantBinding>>(
          core::ErrorReason::route_publication_physical_binding_missing);
    representatives.push_back(registration.binding);
  }
  return core::Result<std::vector<core::RuntimeParticipantBinding>>::Ok(std::move(representatives));
}

core::Result<core::RuntimeRouteConfigurationReadbackDTO>
RetainedGripperRoutePublicationOwner::
    PublishAndReadBackRouteConfiguration(
        const core::ActiveControlConfigurationDTO& configuration,
        std::vector<RouteReadinessParticipant> participants) {
  if (!configuration.locally_valid()) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_configuration_invalid,
        core::ErrorCode::kInvalidRequest);
  }
  if (configuration.binding_routes.empty()) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_gripper_scope_invalid,
        core::ErrorCode::kInvalidRequest);
  }

  const auto owner_binding = gripper_->binding();
  if (owner_binding.value().control_path &&
      owner_binding.value().control_path->control_domain_id != configuration.control_domain_id) {
    const auto peer = participant_peers_.find(configuration.control_domain_id);
    if (peer != participant_peers_.end())
      return peer->second->PublishAndReadBackRouteConfiguration(configuration, std::move(participants));
  }
  // Root transition -> scalar-local -> actual gripper mutex. Delegation above
  // never holds the shared nonrecursive mutex while the peer acquires it.
  const auto transition_owner = PinTransitionOwner();
  if (!transition_owner.ok()) return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(transition_owner.error());
  std::unique_lock transition_lock(*transition_mutex_);
  std::unique_lock local_lock(mutex_, std::defer_lock);
  if (transition_mutex_ != &mutex_) local_lock.lock();
  const auto installed_owner = ValidateInstalledOwner(transition_owner.value());
  if (!installed_owner.ok()) return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(installed_owner.error());
  if (configuration.binding_routes.size() != gripper_->registrations().size())
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO> (
        core::ErrorReason::route_publication_gripper_scope_invalid,
        core::ErrorCode::kInvalidRequest);
  const auto old_binding = gripper_->binding();
  const auto old_readiness = gripper_->stop_readiness();
  const auto old_channel = gripper_->state_channel();
  if (!old_binding.value().control_path.has_value() ||
      old_binding.value().control_path->control_domain_id !=
          configuration.control_domain_id) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_gripper_domain_mismatch,
        core::ErrorCode::kInvalidRequest);
  }

  if (configuration.state ==
      core::ActiveControlConfigurationStateDTO::kExternalOrUnknownUnreconciled) {
    if (!participants.empty()) {
      return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_unreconciled_participants_present,
          core::ErrorCode::kInvalidRequest);
    }
    const auto published =
        kernel_.publish_runtime_route_configuration(configuration);
    if (!published.ok()) {
      return published;
    }
    const auto readback = kernel_.runtime_route_configuration_readback(
        configuration.control_domain_id,
        configuration.active_control_configuration_id,
        configuration.active_control_configuration_generation);
    if (!readback.ok()) {
      return readback;
    }
    if (readback.value() != published.value() ||
        readback.value().active_configuration != configuration ||
        !readback.value().readiness_rows.empty() ||
        readback.value().operation_admission_open) {
      return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_unreconciled_readback_mismatch);
    }
    return readback;
  }
  if (configuration.state !=
      core::ActiveControlConfigurationStateDTO::kReconciled) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_configuration_invalid,
        core::ErrorCode::kInvalidRequest);
  }
  if (!cell_candidate_builder_) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_gripper_cell_builder_missing,
        core::ErrorCode::kInvalidRequest);
  }
  if (participants.size() != configuration.binding_routes.size()) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_participant_set_invalid,
        core::ErrorCode::kInvalidRequest);
  }

  const auto primary = std::find_if(participants.begin(), participants.end(), [&](const auto& row) {
    return row.participant_binding.value().control_path &&
        row.participant_binding.value().control_path->control_binding_id == old_binding.value().control_path->control_binding_id;
  });
  if (primary == participants.end())
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_participant_set_invalid);
  std::vector<core::RuntimeParticipantBinding> representatives;
  std::vector<std::optional<core::RuntimeParticipantStopReadiness>> readiness;
  std::vector<core::RouteReadinessPublicationRowDTO> expected_rows;
  std::set<core::ControlBindingId> selected_ids;
  for (const auto& row : participants) {
    const auto& value = row.participant_binding.value();
    if (!value.control_path)
      return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_participant_referent_mismatch);
    const auto& path = *value.control_path;
    const auto route = std::find_if(configuration.binding_routes.begin(), configuration.binding_routes.end(),
        [&](const auto& item) { return item.control_binding_id == path.control_binding_id; });
    const auto& qualified = row.stop_readiness.value();
    if (!selected_ids.insert(path.control_binding_id).second || route == configuration.binding_routes.end() ||
        path.control_binding_revision != route->control_binding_revision || path.control_route_id != route->control_route_id ||
        path.control_domain_id != configuration.control_domain_id || path.control_domain_revision != configuration.control_domain_revision ||
        path.controller_topology_id != configuration.controller_topology_id || path.topology_revision != configuration.topology_revision ||
        path.activation_set_id != configuration.activation_set_id || path.active_control_configuration_id != configuration.active_control_configuration_id ||
        path.active_control_configuration_generation != configuration.active_control_configuration_generation ||
        path.provider_runtime_unit_id != configuration.source_runtime_unit_id || path.provider_runtime_epoch != configuration.source_runtime_epoch ||
        row.readiness_row.controllable_component_id != value.controllable_component_id ||
        row.readiness_row.component_lifecycle_generation != qualified.component_lifecycle_generation ||
        row.readiness_row.control_binding_id != path.control_binding_id || row.readiness_row.control_binding_revision != path.control_binding_revision ||
        row.readiness_row.resolved_stop_base_plan_id != qualified.resolved_stop_base_plan.resolved_stop_base_plan_id)
      return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_participant_referent_mismatch);
    representatives.push_back(row.participant_binding);
    readiness.push_back(row.stop_readiness);
    expected_rows.push_back(row.readiness_row);
  }
  auto prepared_registrations = gripper_->PrepareRegistrations(representatives, readiness);
  if (!prepared_registrations.ok())
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(prepared_registrations.error());
  std::sort(expected_rows.begin(), expected_rows.end(), core::CanonicalRouteReadinessPublicationRowLess);
  const auto& verified = *primary;
  const auto& candidate_binding = verified.participant_binding;
  const auto& candidate_value = candidate_binding.value();
  const auto& candidate_path = *candidate_value.control_path;
  const auto selected_route = std::find_if(configuration.binding_routes.begin(), configuration.binding_routes.end(),
      [&](const auto& row) { return row.control_binding_id == candidate_path.control_binding_id; });
  const auto& selected = *selected_route;
  const auto& readiness_value = verified.stop_readiness.value();
  if (candidate_path.control_domain_id != configuration.control_domain_id ||
      candidate_path.control_domain_revision !=
          configuration.control_domain_revision ||
      candidate_path.control_binding_id != selected.control_binding_id ||
      candidate_path.control_binding_revision !=
          selected.control_binding_revision ||
      candidate_path.control_route_id != selected.control_route_id ||
      candidate_path.activation_set_id != configuration.activation_set_id ||
      candidate_path.active_control_configuration_id !=
          configuration.active_control_configuration_id ||
      candidate_path.active_control_configuration_generation !=
          configuration.active_control_configuration_generation ||
      candidate_path.controller_topology_id !=
          configuration.controller_topology_id ||
      candidate_path.topology_revision != configuration.topology_revision ||
      candidate_path.provider_runtime_unit_id !=
          configuration.source_runtime_unit_id ||
      verified.readiness_row.controllable_component_id !=
          candidate_value.controllable_component_id ||
      verified.readiness_row.component_lifecycle_generation !=
          readiness_value.component_lifecycle_generation ||
      verified.readiness_row.control_binding_id !=
          candidate_path.control_binding_id ||
      verified.readiness_row.control_binding_revision !=
          candidate_path.control_binding_revision ||
      verified.readiness_row.resolved_stop_base_plan_id !=
          readiness_value.resolved_stop_base_plan.resolved_stop_base_plan_id ||
      readiness_value.controllable_component_id !=
          candidate_value.controllable_component_id ||
      readiness_value.expected_controller_domain.control_domain_id !=
          configuration.control_domain_id ||
      readiness_value.expected_controller_domain.control_domain_revision !=
          configuration.control_domain_revision) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_participant_referent_mismatch,
        core::ErrorCode::kInvalidRequest);
  }
  const auto expected_domain = core::verify_controller_lifecycle_expected_domain(
      readiness_value.expected_controller_domain);
  if (!expected_domain.ok()) {
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        expected_domain.error());
  }
  const auto readiness_check = core::verify_runtime_participant_stop_readiness(
      readiness_value, candidate_binding, expected_domain.value());
  if (!readiness_check.ok()) {
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        readiness_check.error());
  }

  auto* const concrete_channel =
      dynamic_cast<RetainedObservedStateChannel*>(old_channel.get());
  if (concrete_channel == nullptr) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_gripper_state_channel_unavailable,
        core::ErrorCode::kMissingReference);
  }

  const auto close_route = [&]() -> core::Result<void> {
    auto closed_configuration = configuration;
    closed_configuration.state = core::ActiveControlConfigurationStateDTO::
        kExternalOrUnknownUnreconciled;
    const auto closed = kernel_.publish_runtime_route_configuration(
        std::move(closed_configuration));
    if (!closed.ok()) {
      return core::Result<void>::Err(closed.error());
    }
    const auto closed_readback = kernel_.runtime_route_configuration_readback(
        configuration.control_domain_id,
        configuration.active_control_configuration_id,
        configuration.active_control_configuration_generation);
    if (!closed_readback.ok()) {
      return core::Result<void>::Err(closed_readback.error());
    }
    if (closed_readback.value() != closed.value() ||
        closed_readback.value().active_configuration.state !=
            core::ActiveControlConfigurationStateDTO::
                kExternalOrUnknownUnreconciled ||
        !closed_readback.value().readiness_rows.empty() ||
        closed_readback.value().operation_admission_open) {
      return core::Result<void>::Err(core::MakeError(
          core::error_codes::kInvariantViolation,
          core::ErrorReason::route_publication_gripper_fail_closed_readback_mismatch));
    }
    return core::Result<void>::Ok();
  };

  const auto rollback_physical_route = [&](const bool channel_rebound,
                                           const bool gripper_rebound)
      -> core::Result<void> {
    if (channel_rebound) {
      const auto channel_rollback =
          concrete_channel->RebindRoute(old_binding, clock_->now());
      if (!channel_rollback.ok()) {
        return channel_rollback;
      }
    }
    if (gripper_rebound) {
      const auto gripper_rollback = gripper_->RebindRoute(
          old_binding, old_channel, old_readiness);
      if (!gripper_rollback.ok()) {
        return gripper_rollback;
      }
    }
    const auto restored_binding = gripper_->binding();
    const auto restored_channel = gripper_->state_channel();
    const auto restored_readiness = gripper_->stop_readiness();
    if (restored_binding.value() != old_binding.value() ||
        restored_channel != old_channel ||
        restored_readiness.has_value() != old_readiness.has_value() ||
        (restored_readiness.has_value() &&
         restored_readiness->value() != old_readiness->value())) {
      return core::Result<void>::Err(core::MakeError(
          core::error_codes::kInvariantViolation,
          core::ErrorReason::route_publication_gripper_rollback_mismatch));
    }
    return core::Result<void>::Ok();
  };

  const auto transition_time_ns = clock_->now();
  const auto channel_rebind =
      concrete_channel->RebindRoute(candidate_binding, transition_time_ns);
  if (!channel_rebind.ok()) {
    return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_gripper_state_rebind_failed,
        channel_rebind.error());
  }
  const auto gripper_rebind = gripper_->RebindRoute(
      candidate_binding, old_channel, verified.stop_readiness);
  if (!gripper_rebind.ok()) {
    const auto rollback = rollback_physical_route(true, false);
    const auto closed = close_route();
    if (!rollback.ok()) {
      return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_rollback_failed,
          rollback.error());
    }
    if (!closed.ok()) {
      return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_fail_closed_recovery_failed,
          closed.error());
    }
    return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_gripper_backend_rebind_failed,
        gripper_rebind.error());
  }

  const auto gripper_registration = gripper_->registration();
  const auto& gripper_registrations = prepared_registrations.value();
  core::Result<KernelCandidate> cell_candidate = core::Result<KernelCandidate>::Err(
      core::MakeError(core::error_codes::kInvariantViolation,
                      core::ErrorReason::route_publication_gripper_cell_builder_failed));
  try {
    cell_candidate = cell_candidate_builder_(configuration,
                                              gripper_registrations);
  } catch (const std::exception& exception) {
    cell_candidate = core::Result<KernelCandidate>::Err(core::CauseOf(
        exception, core::error_codes::kInvariantViolation, "kernel",
        core::ErrorReason::route_publication_gripper_cell_builder_failed));
  } catch (...) {
    cell_candidate = core::Result<KernelCandidate>::Err(
        core::MakeError(core::error_codes::kInvariantViolation,
                        core::ErrorReason::route_publication_gripper_cell_builder_failed));
  }
  if (!cell_candidate.ok()) {
    const auto rollback = rollback_physical_route(true, true);
    if (!rollback.ok()) {
      const auto closed = close_route();
      return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_rollback_failed,
          rollback.error());
    }
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        cell_candidate.error());
  }

  if (cell_candidate.value().registrations.empty()) {
    const auto rollback = rollback_physical_route(true, true);
    if (!rollback.ok()) {
      const auto closed = close_route();
      return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_rollback_failed,
          rollback.error());
    }
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_cell_registration_set_invalid,
        core::ErrorCode::kInvalidRequest);
  }
  std::size_t exact_gripper_registrations = 0U;
  for (const auto& registration : cell_candidate.value().registrations) {
    if (registration.binding.value() != gripper_registration.binding.value()) {
      continue;
    }
    ++exact_gripper_registrations;
    const bool readiness_matches =
        registration.stop_readiness.has_value() &&
        registration.stop_readiness->value() == verified.stop_readiness.value();
    if (registration.engine != gripper_registration.engine ||
        registration.stop_execution_port !=
            gripper_registration.stop_execution_port ||
        !readiness_matches ||
        registration.retained_default_stop_limits !=
            gripper_registration.retained_default_stop_limits ||
        registration.stop_node_category !=
            gripper_registration.stop_node_category ||
        registration.intrinsic_direct_control !=
            gripper_registration.intrinsic_direct_control) {
      exact_gripper_registrations = 0U;
      break;
    }
  }
  for (const auto& expected : gripper_registrations) {
    const auto matches = std::count_if(cell_candidate.value().registrations.begin(), cell_candidate.value().registrations.end(),
        [&](const auto& row) {
          return row.binding.value() == expected.binding.value() && row.engine == expected.engine &&
              row.stop_execution_port == expected.stop_execution_port && row.stop_readiness.has_value() == expected.stop_readiness.has_value() &&
              (!row.stop_readiness || row.stop_readiness->value() == expected.stop_readiness->value()) &&
              row.intrinsic_direct_control == expected.intrinsic_direct_control &&
              row.retained_default_stop_limits == expected.retained_default_stop_limits;
        });
    if (matches != 1) exact_gripper_registrations = 0;
  }
  if (exact_gripper_registrations != 1U) {
    const auto rollback = rollback_physical_route(true, true);
    if (!rollback.ok()) {
      const auto closed = close_route();
      return route_publication_cause_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_publication_gripper_rollback_failed,
          rollback.error());
    }
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_publication_cell_gripper_registration_mismatch,
        core::ErrorCode::kInvalidRequest);
  }

  auto adopted_registrations = cell_candidate.value().registrations;
  auto adopted_resolver = cell_candidate.value().participant_resolver;
  const auto published = kernel_.publish_runtime_route_configuration(
      configuration, std::move(cell_candidate.value().registrations),
      std::move(cell_candidate.value().participant_resolver));
  if (!published.ok()) {
    const auto rollback = rollback_physical_route(true, true);
    const auto closed = close_route();
    if (!rollback.ok() || !closed.ok()) {
      auto error = core::MakeError(
          core::error_codes::kInvariantViolation,
          core::ErrorReason::route_publication_gripper_fail_closed_recovery_failed);
      core::SetCause(error, rollback.ok() ? closed.error() : rollback.error());
      return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
          std::move(error));
    }
    return published;
  }

  const auto readback = kernel_.runtime_route_configuration_readback(
      configuration.control_domain_id,
      configuration.active_control_configuration_id,
      configuration.active_control_configuration_generation);
  if (!readback.ok() || readback.value() != published.value() ||
      readback.value().active_configuration != configuration ||
      readback.value().readiness_rows != expected_rows ||
      !readback.value().operation_admission_open) {
    const auto closed = close_route();
    const auto rollback = rollback_physical_route(true, true);
    auto error = core::MakeError(
        core::error_codes::kInvariantViolation,
        core::ErrorReason::route_publication_gripper_independent_readback_mismatch);
    if (!readback.ok()) core::SetCause(error, readback.error());
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        std::move(error));
  }
  gripper_->AdoptVerifiedRegistrations(std::move(prepared_registrations.value()));
  if (cell_owner_)
    cell_owner_->AdoptVerifiedComponentReadinessSnapshot(
        std::move(adopted_registrations), std::move(adopted_resolver));
  if (cell_candidate.value().adopt_component_owners)
    cell_candidate.value().adopt_component_owners();
  return readback;
}

core::Result<core::RuntimeRouteConfigurationReadbackDTO>
RetainedGripperRoutePublicationOwner::
    AdoptAndReadBackRouteConfigurationPredecessor(
        const core::ActiveControlConfigurationDTO& configuration) {
  if (!configuration.locally_valid() ||
      configuration.state !=
          core::ActiveControlConfigurationStateDTO::kReconciled ||
      configuration.binding_routes.empty() ||
      !cell_candidate_builder_) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_predecessor_gripper_input_invalid,
        core::ErrorCode::kInvalidRequest);
  }
  const auto owner_binding = gripper_->binding();
  if (owner_binding.value().control_path &&
      owner_binding.value().control_path->control_domain_id != configuration.control_domain_id) {
    const auto peer = participant_peers_.find(configuration.control_domain_id);
    if (peer != participant_peers_.end())
      return peer->second->AdoptAndReadBackRouteConfigurationPredecessor(configuration);
  }
  // Root transition -> scalar-local -> actual gripper mutex. Delegation above
  // never holds the shared nonrecursive mutex while the peer acquires it.
  const auto transition_owner = PinTransitionOwner();
  if (!transition_owner.ok()) return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(transition_owner.error());
  std::unique_lock transition_lock(*transition_mutex_);
  std::unique_lock local_lock(mutex_, std::defer_lock);
  if (transition_mutex_ != &mutex_) local_lock.lock();
  const auto installed_owner = ValidateInstalledOwner(transition_owner.value());
  if (!installed_owner.ok()) return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(installed_owner.error());
  if (configuration.binding_routes.size() != gripper_->registrations().size())
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO> (
        core::ErrorReason::route_publication_gripper_scope_invalid,
        core::ErrorCode::kInvalidRequest);
  const auto old_binding = gripper_->binding();
  const auto old_readiness = gripper_->stop_readiness();
  const auto channel = gripper_->state_channel();
  auto* const concrete_channel =
      dynamic_cast<RetainedObservedStateChannel*>(channel.get());
  if (!old_binding.value().control_path.has_value() ||
      concrete_channel == nullptr) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_predecessor_gripper_owner_missing,
        core::ErrorCode::kMissingReference);
  }
  const auto& old_path = *old_binding.value().control_path;
  const auto primary_route = std::find_if(configuration.binding_routes.begin(), configuration.binding_routes.end(),
      [&](const auto& row) { return row.control_binding_id == old_path.control_binding_id; });
  if (primary_route == configuration.binding_routes.end())
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_predecessor_gripper_binding_mismatch);
  const auto& selected = *primary_route;
  if (old_path.control_domain_id != configuration.control_domain_id ||
      old_path.control_domain_revision !=
          configuration.control_domain_revision ||
      old_path.controller_topology_id != configuration.controller_topology_id ||
      old_path.topology_revision != configuration.topology_revision ||
      old_path.provider_runtime_unit_id !=
          configuration.source_runtime_unit_id ||
      old_path.control_binding_id != selected.control_binding_id ||
      old_path.control_binding_revision !=
          selected.control_binding_revision) {
    return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
        core::ErrorReason::route_predecessor_gripper_binding_mismatch,
        core::ErrorCode::kInvalidRequest);
  }
  auto value = old_binding.value();
  value.control_path->control_route_id = selected.control_route_id;
  value.control_path->activation_set_id = configuration.activation_set_id;
  value.control_path->active_control_configuration_id =
      configuration.active_control_configuration_id;
  value.control_path->active_control_configuration_generation =
      configuration.active_control_configuration_generation;
  value.control_path->runtime_scale_qualification.reset();
  auto predecessor =
      core::verify_runtime_participant_binding(std::move(value));
  if (!predecessor.ok()) {
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        predecessor.error());
  }

  std::vector<core::RuntimeParticipantBinding> representatives;
  std::vector<std::optional<core::RuntimeParticipantStopReadiness>> cleared_readiness;
  for (const auto& row : gripper_->registrations()) {
    auto value = row.binding.value();
    if (!value.control_path)
      return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_predecessor_gripper_binding_mismatch);
    auto& path = *value.control_path;
    const auto selected = std::find_if(configuration.binding_routes.begin(), configuration.binding_routes.end(),
        [&](const auto& route) { return route.control_binding_id == path.control_binding_id; });
    if (selected == configuration.binding_routes.end() || selected->control_binding_revision != path.control_binding_revision ||
        path.control_domain_id != configuration.control_domain_id || path.control_domain_revision != configuration.control_domain_revision ||
        path.controller_topology_id != configuration.controller_topology_id || path.topology_revision != configuration.topology_revision ||
        path.provider_runtime_unit_id != configuration.source_runtime_unit_id || path.provider_runtime_epoch != old_path.provider_runtime_epoch)
      return route_publication_error<core::RuntimeRouteConfigurationReadbackDTO>(
          core::ErrorReason::route_predecessor_gripper_binding_mismatch);
    path.control_route_id = selected->control_route_id;
    path.activation_set_id = configuration.activation_set_id;
    path.active_control_configuration_id = configuration.active_control_configuration_id;
    path.active_control_configuration_generation = configuration.active_control_configuration_generation;
    path.runtime_scale_qualification.reset();
    auto sealed = core::verify_runtime_participant_binding(std::move(value));
    if (!sealed.ok()) return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(sealed.error());
    representatives.push_back(std::move(sealed.value()));
    cleared_readiness.push_back(std::nullopt);
  }
  auto prepared_registrations = gripper_->PrepareRegistrations(representatives, cleared_readiness);
  if (!prepared_registrations.ok()) {
    auto error = core::MakeError("route_predecessor_gripper_rebind_failed");
    core::SetCause(error, prepared_registrations.error());
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        std::move(error));
  }

  const auto rollback = [&]() -> core::Result<void> {
    auto reverted_channel = concrete_channel->RebindRoute(old_binding, clock_->now());
    if (!reverted_channel.ok()) return reverted_channel;
    return gripper_->RebindRoute(old_binding, channel, old_readiness);
  };
  auto rebound_channel =
      concrete_channel->RebindRoute(predecessor.value(), clock_->now());
  if (!rebound_channel.ok()) {
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        rebound_channel.error());
  }
  auto rebound_owner =
      gripper_->RebindPredecessorRoute(predecessor.value(), channel);
  if (!rebound_owner.ok()) {
    const auto reverted = rollback();
    auto error = core::MakeError(
        core::error_codes::kInvariantViolation,
        reverted.ok() ? core::ErrorReason::route_predecessor_gripper_rebind_failed
                      : core::ErrorReason::route_predecessor_gripper_rollback_failed);
    core::SetCause(error, reverted.ok() ? rebound_owner.error() : reverted.error());
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        std::move(error));
  }
  core::Result<KernelCandidate> candidate = core::Result<KernelCandidate>::Err(
      core::MakeError(core::error_codes::kInvariantViolation,
                      core::ErrorReason::route_predecessor_gripper_builder_failed));
  try {
    candidate = cell_candidate_builder_(configuration, prepared_registrations.value());
  } catch (const std::exception& error) {
    candidate = core::Result<KernelCandidate>::Err(core::CauseOf(
        error, core::error_codes::kInvariantViolation, "kernel",
        core::ErrorReason::route_predecessor_gripper_builder_failed));
  } catch (...) {
    candidate = core::Result<KernelCandidate>::Err(
        core::MakeError(core::error_codes::kInvariantViolation,
                        core::ErrorReason::route_predecessor_gripper_builder_failed));
  }
  if (!candidate.ok()) {
    const auto reverted = rollback();
    auto error = core::MakeError(
        core::error_codes::kInvariantViolation,
        reverted.ok() ? core::ErrorReason::route_predecessor_gripper_builder_failed
                      : core::ErrorReason::route_predecessor_gripper_rollback_failed);
    core::SetCause(error, reverted.ok() ? candidate.error() : reverted.error());
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        std::move(error));
  }
  auto adopted_registrations = candidate.value().registrations;
  auto adopted_resolver = candidate.value().participant_resolver;
  auto adopted = kernel_.adopt_runtime_route_configuration_predecessor(
      configuration, std::move(candidate.value().registrations),
      std::move(candidate.value().participant_resolver));
  if (!adopted.ok()) {
    const auto reverted = rollback();
    auto error = core::MakeError(
        core::error_codes::kInvariantViolation,
        reverted.ok() ? core::ErrorReason::route_predecessor_gripper_kernel_refused
                      : core::ErrorReason::route_predecessor_gripper_rollback_failed);
    core::SetCause(error, reverted.ok() ? adopted.error() : reverted.error());
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        std::move(error));
  }
  auto readback = kernel_.runtime_route_configuration_readback(
      configuration.control_domain_id,
      configuration.active_control_configuration_id,
      configuration.active_control_configuration_generation);
  if (!readback.ok() || readback.value() != adopted.value() ||
      readback.value().operation_admission_open ||
      !readback.value().readiness_rows.empty()) {
    auto error = core::MakeError(
        core::error_codes::kInvariantViolation,
        core::ErrorReason::route_predecessor_gripper_readback_mismatch);
    if (!readback.ok()) core::SetCause(error, readback.error());
    return core::Result<core::RuntimeRouteConfigurationReadbackDTO>::Err(
        std::move(error));
  }
  gripper_->AdoptVerifiedRegistrations(std::move(prepared_registrations.value()));
  if (cell_owner_)
    cell_owner_->AdoptVerifiedComponentReadinessSnapshot(
        std::move(adopted_registrations), std::move(adopted_resolver));
  if (candidate.value().adopt_component_owners)
    candidate.value().adopt_component_owners();
  return readback;
}

}  // namespace manyforge::roboplan_backend
