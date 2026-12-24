#include "logical_scene_owner_impl.hpp"

namespace manyforge::scene {

ProjectionAggregateHealthDTO
LogicalSceneOwner::ActiveProjectionHealth() const {
  const auto state = [&] {
    std::lock_guard lock(impl_->mutex_);
    return impl_->ReadSceneCommitState().durable_state;
  }();
  if (!state.active_projection.has_value() ||
      !state.active_scene_snapshot.has_value() || !state.accepted.has_value()) {
    throw LogicalSceneOwnerConflictError(core::ErrorReason::scene_active_native_projection_health_requires_finalized_bootstrap);
  }
  core::RequiredNativeProjectionSetSourceDTO source =
      [&]() -> core::RequiredNativeProjectionSetSourceDTO {
    if (const auto *maintenance = state.LatestMaintenanceInitialization();
        maintenance != nullptr &&
        maintenance->publication_receipt.has_value()) {
      return MaintenanceProjectionSetSourceDTO{
          maintenance->apply_id, maintenance->apply_generation,
          *state.active_projection};
    }
    return BootstrapProjectionSetSourceDTO{state.accepted->bootstrap_id,
                                           state.accepted->bootstrap_generation,
                                           state.accepted->target};
  }();

  const auto bindings = ActiveExecutionHostBindings(state);
  std::vector<core::ProjectionHealthDTO> health;
  health.reserve(bindings.size());
  std::optional<ErrorDTO> aggregate_error;
  const auto access = AccessStatus(state);
  for (const auto &binding : bindings) {
    try {
      auto observed =
          ResolveRequiredProjection(
            binding, impl_->projection_resolver_, *state.active_projection);
      if (!observed.preflight_health->healthy_for_target(
              *state.active_projection)) {
        throw LogicalSceneOwnerConflictError(core::ErrorReason::scene_native_projection_is_not_healthy_at_the_active_revision);
      }
      health.push_back(std::move(*observed.preflight_health));
    } catch (const std::exception &error) {
      const auto unavailable = core::CauseOf(
          error, "active_native_projection_unavailable", "scene");
      health.push_back(core::ProjectionHealthDTO{
          binding,
          1U,
          ProjectionHealthState::kUnavailable,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          unavailable,
      });
      aggregate_error = std::move(unavailable);
    } catch (...) {
      const auto unavailable =
          core::MakeError("active_native_projection_unavailable");
      health.push_back(core::ProjectionHealthDTO{
          binding,
          1U,
          ProjectionHealthState::kUnavailable,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          unavailable,
      });
      aggregate_error = std::move(unavailable);
    }
  }
  if (!access.scene_writes_open || !access.projection_leases_open) {
    aggregate_error =
        core::MakeError("active_native_projection_initialization_pending");
  }
  ProjectionAggregateHealthDTO aggregate{
      std::move(source),
      aggregate_error.has_value() ? ProjectionHealthState::kUnavailable
                                  : ProjectionHealthState::kHealthy,
      std::move(health),
      std::move(aggregate_error),
  };
  if (!aggregate.valid()) {
    throw LogicalSceneOwnerIntegrityError(core::ErrorReason::scene_active_native_projection_set_cannot_form_aggregate_health);
  }
  return aggregate;
}

ProjectionRevisionDTO
LogicalSceneOwner::CurrentProjectionRevision() const {
  std::lock_guard lock(impl_->mutex_);
  const auto state = impl_->ReadSceneCommitState().durable_state;
  if (!AccessStatus(state).projection_leases_open ||
      !state.active_projection.has_value()) {
    throw LogicalSceneOwnerConflictError(core::ErrorReason::scene_live_logical_scene_projection_is_unavailable);
  }
  return *state.active_projection;
}

std::shared_ptr<const LogicalSceneSnapshotDTO>
LogicalSceneOwner::LogicalSnapshot() const {
  std::lock_guard lock(impl_->mutex_);
  const auto state = impl_->ReadSceneCommitState().durable_state;
  if (!AccessStatus(state).projection_leases_open ||
      !state.active_scene_snapshot.has_value()) {
    throw LogicalSceneOwnerConflictError(core::ErrorReason::scene_live_logical_scene_snapshot_is_unavailable);
  }
  return std::make_shared<const LogicalSceneSnapshotDTO>(
      *state.active_scene_snapshot);
}

std::vector<SceneObjectSnapshotDTO>
LogicalSceneOwner::GetSceneObjects() const {
  return LogicalSnapshot()->objects;
}

SceneObjectStateDTO LogicalSceneOwner::GetObjectState(
    const core::SceneResourceId &scene_resource_id) const {
  ValidateBoundedIdentity(scene_resource_id.value(), "scene_resource_id");
  const auto snapshot = LogicalSnapshot();
  const auto found = std::lower_bound(
      snapshot->objects.begin(), snapshot->objects.end(), scene_resource_id,
      [](const SceneObjectSnapshotDTO &object,
         const core::SceneResourceId &id) {
        return object.scene_resource_id < id;
      });
  if (found == snapshot->objects.end() ||
      found->scene_resource_id != scene_resource_id) {
    return {scene_resource_id, false, false, std::nullopt, std::nullopt};
  }
  const auto *carried =
      std::get_if<core::CarriedSceneObjectPlacementDTO>(&found->placement);
  return {
      scene_resource_id,
      true,
      carried != nullptr,
      carried == nullptr ? std::nullopt
                         : std::optional<core::CarriedObjectAttachmentId>(
                               carried->carried_object_attachment_id),
      found->provider_evidence,
  };
}

core::Result<core::Pose3DTO> LogicalSceneOwner::GetObjectPose(
    const core::SceneResourceId &scene_resource_id) const {
  ValidateBoundedIdentity(scene_resource_id.value(), "scene_resource_id");
  // Read under the lock; the native frame resolution below runs without it.
  const auto state = [&] {
    std::lock_guard lock(impl_->mutex_);
    return impl_->ReadSceneCommitState().durable_state;
  }();
  if (!AccessStatus(state).projection_leases_open ||
      !state.active_projection.has_value() ||
      !state.active_scene_snapshot.has_value()) {
    return core::Result<core::Pose3DTO>::Err(
        SceneError("live_scene_snapshot_unavailable",
                   core::ErrorReason::scene_candidate_snapshot_unavailable));
  }
  const auto snapshot = std::make_shared<const LogicalSceneSnapshotDTO>(
      *state.active_scene_snapshot);
  const auto found = std::lower_bound(
      snapshot->objects.begin(), snapshot->objects.end(), scene_resource_id,
      [](const SceneObjectSnapshotDTO &object,
         const core::SceneResourceId &id) {
        return object.scene_resource_id < id;
      });
  if (found == snapshot->objects.end() ||
      found->scene_resource_id != scene_resource_id) {
    return core::Result<core::Pose3DTO>::Err(
        SceneObjectError("object_not_found", scene_resource_id));
  }
  const auto *fixed =
      std::get_if<core::CellFixedSceneObjectPlacementDTO>(&found->placement);
  if (fixed != nullptr) {
    return core::Result<core::Pose3DTO>::Ok(fixed->pose_in_cell);
  }
  const auto *carried =
      std::get_if<core::CarriedSceneObjectPlacementDTO>(&found->placement);
  if (carried == nullptr) {
    return core::Result<core::Pose3DTO>::Err(
        SceneObjectError("scene_object_state_conflict", scene_resource_id,
                         core::ErrorReason::scene_object_placement_state_invalid));
  }
  const auto attachment =
      std::lower_bound(snapshot->carried_object_attachments.begin(),
                       snapshot->carried_object_attachments.end(),
                       carried->carried_object_attachment_id,
                       [](const core::CarriedObjectAttachmentDTO &candidate,
                          const core::CarriedObjectAttachmentId &id) {
                         return candidate.carried_object_attachment_id < id;
                       });
  if (attachment == snapshot->carried_object_attachments.end() ||
      attachment->carried_object_attachment_id !=
          carried->carried_object_attachment_id ||
      attachment->carried_object_attachment_revision !=
          carried->carried_object_attachment_revision) {
    return core::Result<core::Pose3DTO>::Err(
        SceneObjectError("scene_object_state_conflict", scene_resource_id,
                         core::ErrorReason::scene_carried_attachment_missing));
  }

  std::vector<RequiredSceneProjection> projections;
  try {
    const auto bindings = ActiveExecutionHostBindings(state);
    projections.reserve(bindings.size());
    for (const auto &binding : bindings) {
      auto projection =
          ResolveRequiredProjection(
            binding, impl_->projection_resolver_, *state.active_projection);
      if (!projection.preflight_health->healthy_for_target(
              *state.active_projection)) {
        throw LogicalSceneOwnerConflictError(core::ErrorReason::scene_native_projection_is_not_healthy_at_the_carried_object_revision);
      }
      projections.push_back(std::move(projection));
    }
    const auto resolution = ResolveFrameAcrossProjections(
        core::SceneFrameResolutionSelectorDTO{attachment->carrier_frame_ref},
        *state.active_projection, projections,
        "object-pose-" + scene_resource_id.value());
    if (!resolution.has_value()) {
      throw LogicalSceneOwnerIntegrityError(core::ErrorReason::scene_carried_object_frame_resolution_returned_no_receipt);
    }
    return core::Result<core::Pose3DTO>::Ok(core::multiply_poses(
        resolution->frame_pose_in_cell, attachment->pose_in_carrier_frame));
  } catch (const SceneRequestRejectionError &error) {
    return core::Result<core::Pose3DTO>::Err(error.error());
  } catch (const core::TypedError &error) {
    // The boundary's code names the object it was asked about; the inner
    // typed failure is its cause.
    auto unavailable =
        SceneObjectError("live_scene_snapshot_unavailable", scene_resource_id);
    unavailable.producer = "scene";
    core::SetCause(unavailable, error.error());
    return core::Result<core::Pose3DTO>::Err(std::move(unavailable));
  } catch (const std::exception &error) {
    auto unavailable = core::CauseOf(error, "live_scene_snapshot_unavailable", "scene");
    if (auto *arm = core::DetailsOf<link::ErrorDetailsSceneObjectT>(unavailable)) {
      arm->scene_resource_id = scene_resource_id.value();
    }
    return core::Result<core::Pose3DTO>::Err(std::move(unavailable));
  }
}

namespace {

CanonicalEmptySceneAccessStatus
ValidAccessStatus(const logical_scene_owner_detail::DurableState &state) {
  auto status = AccessStatus(state);
  if (!status.valid()) {
    throw LogicalSceneOwnerIntegrityError(core::ErrorReason::scene_durable_state_cannot_form_a_valid_access_gate_status);
  }
  return status;
}

std::optional<LogicalSceneSnapshotRoot>
ActiveSnapshot(const logical_scene_owner_detail::DurableState &state,
               const ProjectionBootstrapPrerequisiteQueryDTO &fixed_query) {
  if (!state.active_projection.has_value() ||
      !state.active_scene_snapshot.has_value()) {
    return std::nullopt;
  }
  if (state.active_scene_snapshot->revision !=
          state.active_projection->scene_revision ||
      state.active_scene_snapshot->cell_id != fixed_query.cell_id) {
    throw LogicalSceneOwnerIntegrityError(core::ErrorReason::scene_active_projection_does_not_identify_the_durable_logical_scene_snapshot);
  }
  return LogicalSceneSnapshotRoot(
      std::make_shared<const LogicalSceneSnapshotDTO>(
          *state.active_scene_snapshot));
}

} // namespace

CanonicalEmptySceneAccessStatus
LogicalSceneOwner::ReadAccessStatus() const {
  std::lock_guard lock(impl_->mutex_);
  return ValidAccessStatus(impl_->ReadSceneCommitState().durable_state);
}

std::optional<LogicalSceneSnapshotRoot>
LogicalSceneOwner::ReadActiveSnapshot() const {
  std::lock_guard lock(impl_->mutex_);
  return ActiveSnapshot(impl_->ReadSceneCommitState().durable_state,
                        impl_->fixed_query_);
}

LogicalScenePublicationRead LogicalSceneOwner::ReadPublication() const {
  std::lock_guard lock(impl_->mutex_);
  const auto &state = impl_->ReadSceneCommitState().durable_state;
  auto access = ValidAccessStatus(state);
  auto snapshot = ActiveSnapshot(state, impl_->fixed_query_);
  return {++impl_->publication_read_sequence_, std::move(access),
          std::move(snapshot)};
}

} // namespace manyforge::scene
