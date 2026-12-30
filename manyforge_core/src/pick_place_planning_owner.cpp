#include <algorithm>
#include <manyforge_core/geometry/pose_math.hpp>
#include <manyforge_core/pick_place_planning_owner.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::core {
namespace {

[[nodiscard]] bool same_state(const RobotStateDTO& left, const RobotStateDTO& right) noexcept {
  return left.joint_names == right.joint_names && left.positions_rad == right.positions_rad &&
         left.velocities_rad_s == right.velocities_rad_s;
}

[[nodiscard]] bool exact_preview_chain(const MotionPreviewResultDTO& approach,
                                       const MotionPreviewResultDTO& descend,
                                       const MotionPreviewResultDTO& retreat,
                                       const ProjectionRevisionDTO& predecessor,
                                       const ProjectionRevisionDTO& successor) noexcept {
  return approach.projection_binding.projection_revision == predecessor &&
         descend.projection_binding.projection_revision == predecessor &&
         retreat.projection_binding.projection_revision == successor &&
         same_state(approach.final_state, descend.start_state) &&
         same_state(descend.final_state, retreat.start_state);
}

template <typename T>
[[nodiscard]] Result<T> planning_error(const ErrorReason reason,
                                       const ErrorCode code = ErrorCode::kInvalidRequest) {
  return Result<T>::Err(MakeError(code, reason));
}

[[nodiscard]] const MotionParticipantIntentDTO* motion_payload(
    const OperationIntentDTO& operation) noexcept {
  if (operation.participants.size() != 1U) {
    return nullptr;
  }
  return std::get_if<MotionParticipantIntentDTO>(&operation.participants.front().payload);
}

[[nodiscard]] bool command_payload(const OperationIntentDTO& operation) noexcept {
  return operation.participants.size() == 1U &&
         std::holds_alternative<CapabilityCommandIntentDTO>(operation.participants.front().payload);
}

[[nodiscard]] bool same_program_context(const OperationIntentDTO& left,
                                        const OperationIntentDTO& right) {
  return left.program_revision == right.program_revision &&
         left.program_binding_id == right.program_binding_id &&
         left.program_run_id == right.program_run_id &&
         left.expected_graph_revision == right.expected_graph_revision &&
         left.expected_retained_bundle_id == right.expected_retained_bundle_id &&
         left.expected_scene_revision == right.expected_scene_revision;
}

[[nodiscard]] bool same_motion_target(const OperationIntentDTO& left,
                                      const OperationIntentDTO& right) {
  if (left.participants.size() != 1U || right.participants.size() != 1U) {
    return false;
  }
  const auto* lhs = motion_payload(left);
  const auto* rhs = motion_payload(right);
  return lhs != nullptr && rhs != nullptr &&
         left.participants.front().target == right.participants.front().target &&
         left.participants.front().required_capability_id ==
             right.participants.front().required_capability_id &&
         lhs->base_frame == rhs->base_frame &&
         lhs->tcp_endpoint == rhs->tcp_endpoint;
}

[[nodiscard]] Result<void> validate_common(
    const std::string& sequence_id, const SceneResourceId& selected_object_id,
    const ProgramFrameReferenceDTO& carrier_frame, const OperationIntentDTO& approach,
    const OperationIntentDTO& descend, const OperationIntentDTO& tool,
    const OperationIntentDTO& retreat, const ProjectionRevisionDTO& current_projection) {
  if (sequence_id.empty() || sequence_id.size() > kMaxPickPlaceSequenceIdBytes ||
      selected_object_id.empty() || carrier_frame.component_id.empty() || carrier_frame.frame_id.empty() ||
      motion_payload(approach) == nullptr || motion_payload(descend) == nullptr ||
      !command_payload(tool) || motion_payload(retreat) == nullptr ||
      !same_program_context(approach, descend) || !same_program_context(approach, tool) ||
      !same_program_context(approach, retreat) || !same_motion_target(approach, descend) ||
      !same_motion_target(approach, retreat) ||
      approach.expected_graph_revision != current_projection.graph_revision ||
      approach.expected_retained_bundle_id != current_projection.retained_bundle_id) {
    return planning_error<void>(ErrorReason::pick_place_public_intent_invalid);
  }
  std::set<RequestKey> request_keys{
      approach.request_context.request_key, descend.request_context.request_key,
      tool.request_context.request_key, retreat.request_context.request_key};
  if (request_keys.size() != 4U) {
    return planning_error<void>(ErrorReason::pick_place_request_id_duplicate);
  }
  return Result<void>::Ok();
}

[[nodiscard]] const SceneObjectSnapshotDTO* find_object(const LogicalSceneSnapshotDTO& scene,
                                                        const SceneResourceId& id) noexcept {
  const auto found = std::lower_bound(
      scene.objects.begin(), scene.objects.end(), id,
      [](const SceneObjectSnapshotDTO& candidate, const SceneResourceId& selected) {
        return candidate.scene_resource_id < selected;
      });
  return found == scene.objects.end() || found->scene_resource_id != id ? nullptr : &*found;
}

[[nodiscard]] const CarriedObjectAttachmentDTO* find_attachment(
    const LogicalSceneSnapshotDTO& scene, const SceneResourceId& id) noexcept {
  const auto found =
      std::find_if(scene.carried_object_attachments.begin(), scene.carried_object_attachments.end(),
                   [&](const auto& candidate) { return candidate.scene_resource_id == id; });
  return found == scene.carried_object_attachments.end() ? nullptr : &*found;
}

[[nodiscard]] const ProgramFrameBindingDTO* find_frame(
    const RuntimeParticipantBindingDTO& binding, const ProgramFrameReferenceDTO& reference) noexcept {
  const auto found = std::find_if(binding.frame_bindings.begin(), binding.frame_bindings.end(),
      [&](const auto& candidate) { return candidate.reference == reference; });
  return found == binding.frame_bindings.end() ? nullptr : &*found;
}

/// The carrier frame is a frame role of the tool target: an unresolved one is
/// named with that target's role, so it never reads as a frame of the arm.
template <typename T>
[[nodiscard]] Result<T> carrier_frame_unresolved(const ErrorReason reason,
                                                 const RuntimeParticipantBindingDTO& carrier,
                                                 const ProgramFrameReferenceDTO& carrier_frame) {
  link::ErrorDetailsStateMismatchT details;
  details.reference_type = "frame_role";
  details.reference_id = carrier_frame.frame_id.value();
  details.component_id = carrier_frame.component_id.value();
  details.command_target_id = carrier.command_target_id.value();
  return Result<T>::Err(MakeError(ErrorCode::kMissingReference, reason, std::move(details)));
}

[[nodiscard]] bool exact_frame_receipt(const SceneFrameResolutionReceiptDTO& receipt,
                                       const ProjectionLeaseBindingDTO& projection_binding,
                                       const RuntimeParticipantBindingDTO& binding,
                                       const ProgramFrameReferenceDTO& frame) noexcept {
  const auto* expected = find_frame(binding, frame);
  const auto* resolved = std::get_if<ResolvedComponentModelFrameDTO>(&receipt.resolved_frame);
  // The query already selected the portable target frame role. The resolved
  // frame carries the model asset's role, which may have a different name.
  return expected != nullptr && resolved != nullptr && receipt.valid() &&
         receipt.projection_binding == projection_binding &&
         resolved->controllable_component_id == frame.component_id &&
         resolved->model_instance_id == expected->model_instance_id &&
         resolved->compiled_frame_name == expected->compiled_frame_name &&
         resolved->model_revision == expected->model_revision;
}

[[nodiscard]] bool exact_predecessor(const CollisionWorldLeaseInventory& predecessor,
                                     const ProjectionRevisionDTO& revision,
                                     const ProjectionLeaseId& lease_id) noexcept {
  return predecessor.projection_binding == ProjectionLeaseBindingDTO{revision, lease_id} &&
         predecessor.logical_scene && predecessor.logical_scene->locally_valid() &&
         predecessor.logical_scene->revision == revision.scene_revision &&
         predecessor.bundle.world && predecessor.bundle.policy.has_value();
}

/// The carrier's collision bodies that touch the picked object while it is
/// carried during planning: the bodies the descend leg's contact rules pair
/// with the selected object. Without such a rule there are none: the planned
/// pick allows no contact between the carrier and the object.
[[nodiscard]] Result<std::vector<CollisionBodyRoleId>> touch_roles(
    const RuntimeParticipantBindingDTO& arm_binding,
    const RuntimeParticipantBindingDTO& carrier_binding,
    const MotionParticipantIntentDTO& descend_motion, const SceneResourceId& selected_object_id) {
  using Roles = Result<std::vector<CollisionBodyRoleId>>;
  std::vector<CollisionBodyRoleId> roles;
  bool stale = false;
  // A touch body is a collision body of the exact carrier binding.
  const auto add = [&](const ProgramCollisionBodyReferenceDTO& body,
                       const ProgramCollisionRuleBodyBindingDTO* bound) {
    if (body.component_id != carrier_binding.controllable_component_id) {
      return;
    }
    const auto exact = std::lower_bound(
        carrier_binding.collision_body_bindings.begin(),
        carrier_binding.collision_body_bindings.end(), body,
        [](const ProgramCollisionBodyBindingDTO& candidate,
           const ProgramCollisionBodyReferenceDTO& selected) {
          return candidate.reference < selected;
        });
    if (exact == carrier_binding.collision_body_bindings.end() || exact->reference != body ||
        (bound != nullptr && (exact->model_instance_id != bound->model_instance_id ||
                              exact->model_revision != bound->model_revision))) {
      stale = true;
      return;
    }
    roles.push_back(body.collision_body_id);
  };
  const auto add_tcp_contact_bodies = [&] {
    if (!arm_binding.motion_endpoint) {
      return;
    }
    for (const auto& body : arm_binding.motion_endpoint->contact_body_bindings) {
      add(body.body, &body);
    }
  };
  const auto selects_object = [&](const std::vector<CollisionRuleSelectionDTO>& side) {
    return std::any_of(side.begin(), side.end(), [&](const CollisionRuleSelectionDTO& selection) {
      // The selected part is a detached Scene object during descent.
      if (std::holds_alternative<CollisionRuleSceneObjectsSelection>(selection)) return true;
      const auto* object = std::get_if<CollisionRuleSceneObjectSelection>(&selection);
      return object != nullptr && object->scene_resource_id == selected_object_id;
    });
  };
  for (const auto& rule : descend_motion.collision_rules) {
    if (!std::holds_alternative<CollisionContactRule>(rule.value)) {
      continue;
    }
    for (const auto& [object_side, body_side] :
         {std::pair{&rule.a, &rule.b}, std::pair{&rule.b, &rule.a}}) {
      if (!selects_object(*object_side)) {
        continue;
      }
      for (const auto& selection : *body_side) {
        if (const auto* body = std::get_if<CollisionRuleCollisionBodySelection>(&selection)) {
          add(body->body, nullptr);
        } else if (std::holds_alternative<CollisionRuleActiveTcpContactBodiesSelection>(
                       selection)) {
          add_tcp_contact_bodies();
        }
      }
    }
  }
  if (stale) {
    return planning_error<std::vector<CollisionBodyRoleId>>(
        ErrorReason::pick_touch_body_binding_stale, ErrorCode::kInvariantViolation);
  }
  std::sort(roles.begin(), roles.end());
  roles.erase(std::unique(roles.begin(), roles.end()), roles.end());
  return Roles::Ok(std::move(roles));
}

struct ProjectionLeaseGuard final {
  IPlannerSceneProjection& projection;
  ProjectionLeaseId lease_id;
  ~ProjectionLeaseGuard() { projection.ReleaseProjection(lease_id); }
};

struct ResolvedPickOffsetBases final {
  PickOffsetBasisDTO pick;
  PickOffsetBasisDTO approach;
};

[[nodiscard]] Result<ResolvedPickOffsetBases> resolve_pick_offset_bases(
    IAddressedMotionPreviewSession& session, const PickSequencePlanningIntentDTO& intent,
    const CollisionWorldLeaseInventory& predecessor, const RobotStateDTO& start_state,
    const RuntimeParticipantBindingDTO& arm_binding) {
  ResolvedPickOffsetBases bases;
  // Without an approach offset reference the approach offsets follow the
  // candidate grasp's approach frame (the base frame for the default grasp).
  bases.approach.use_grasp_approach_frame = !intent.synthesis.approach_offset_reference.has_value();
  std::vector<ReferenceDTO> references;
  std::optional<std::size_t> pick_index;
  std::optional<std::size_t> approach_index;
  bool requires_runtime_object_binding = false;

  const auto collect = [&](const std::optional<ReferenceDTO>& selected, PickOffsetBasisDTO& basis,
                           std::optional<std::size_t>& index) -> Result<void> {
    if (!selected.has_value()) {
      return Result<void>::Ok();
    }
    if (!reference_identity_matches_type(*selected) ||
        (selected->type == ReferenceDTO::Type::kPose) != selected->pose.has_value()) {
      return planning_error<void>(ErrorReason::pick_offset_reference_invalid);
    }
    // C-P7 (G7): the candidate TCP's orientation is kept when the reference is
    // the move's exact TCP frame, whether
    // that entry is the arm's own or a mounted tool's.
    const bool candidate_tcp =
        selected->type == ReferenceDTO::Type::kComponentFrame && arm_binding.motion_endpoint &&
        std::get<ProgramFrameReferenceDTO>(selected->id) == arm_binding.motion_endpoint->frame.reference;
    if (candidate_tcp) {
      if (selected->vertical_alignment)
        return Result<void>::Err(MakeError(ErrorCode::kInvalidRequest,
                                           ErrorReason::pick_offset_candidate_alignment));
      basis.use_candidate_tcp_orientation = true;
      return Result<void>::Ok();
    }
    if (selected->type == ReferenceDTO::Type::kRuntimeObject) {
      if (std::get<RuntimeObjectId>(selected->id) != intent.selected_runtime_object_id) {
        link::ErrorDetailsStateMismatchT details;
        details.reference_type = "runtime_object";
        details.reference_id = std::get<RuntimeObjectId>(selected->id).value();
        return Result<void>::Err(MakeError(ErrorCode::kMissingReference,
                                           ErrorReason::pick_offset_runtime_object_unbound,
                                           std::move(details)));
      }
      requires_runtime_object_binding = true;
    }
    index = references.size();
    references.push_back(*selected);
    return Result<void>::Ok();
  };

  auto pick = collect(intent.synthesis.pick_offset_reference, bases.pick, pick_index);
  if (!pick.ok()) {
    return Result<ResolvedPickOffsetBases>::Err(pick.error());
  }
  auto approach =
      collect(intent.synthesis.approach_offset_reference, bases.approach, approach_index);
  if (!approach.ok()) {
    return Result<ResolvedPickOffsetBases>::Err(approach.error());
  }
  if (references.empty()) {
    return Result<ResolvedPickOffsetBases>::Ok(std::move(bases));
  }

  std::vector<RuntimeObjectReferenceBindingDTO> runtime_objects;
  if (requires_runtime_object_binding) {
    runtime_objects.push_back({intent.selected_runtime_object_id, intent.selected_object_id});
  }
  auto resolved =
      session.resolve_reference_poses(intent.approach_operation, std::move(references), predecessor,
                                      start_state, std::move(runtime_objects));
  if (!resolved.ok()) {
    return Result<ResolvedPickOffsetBases>::Err(resolved.error());
  }
  const auto apply = [&](const std::optional<std::size_t> index,
                         PickOffsetBasisDTO& basis) -> bool {
    if (!index.has_value()) {
      return true;
    }
    if (*index >= resolved.value().size()) {
      return false;
    }
    basis.resolved_orientation_in_base = resolved.value()[*index].orientation;
    return true;
  };
  if (!apply(pick_index, bases.pick) || !apply(approach_index, bases.approach)) {
    return planning_error<ResolvedPickOffsetBases>(
        ErrorReason::pick_offset_reference_result_incomplete, ErrorCode::kInvariantViolation);
  }
  return Result<ResolvedPickOffsetBases>::Ok(std::move(bases));
}

[[nodiscard]] SceneTransactionRequestDTO attach_request(
    const PickSequencePlanningIntentDTO& intent, const ProjectionRevisionDTO& projection_revision,
    const RuntimeParticipantBindingDTO& carrier_binding, std::vector<CollisionBodyRoleId> roles,
    std::vector<ComponentAttachmentRevision> structural_revisions) {
  // The attach is a further action of the sequence's approach request (part
  // 1, contract 1.4 fan-out), so a resent sequence derives the same key.
  return SceneTransactionRequestDTO{
      PublicRequestContextDTO{intent.approach_operation.request_context.request_key.WithPart(1U),
                              "pick_place_planning_owner"},
      intent.approach_operation.attribution, projection_revision,
      AttachCarriedObjectRequestDTO{
          CarriedObjectAttachmentId("carried:" + intent.sequence_id), intent.selected_object_id,
          carrier_binding.controllable_component_id, carrier_binding.command_target_id,
          intent.carrier_frame.frame_id, std::move(roles), std::move(structural_revisions)},
      std::nullopt};
}

[[nodiscard]] SceneTransactionRequestDTO detach_request(
    const PlaceSequencePlanningIntentDTO& intent, const ProjectionRevisionDTO& projection_revision,
    const CarriedObjectAttachmentDTO& attachment) {
  // The detach is a further action of the place approach request (part 1).
  return SceneTransactionRequestDTO{
      PublicRequestContextDTO{intent.approach_operation.request_context.request_key.WithPart(1U),
                              "pick_place_planning_owner"},
      intent.approach_operation.attribution, projection_revision,
      DetachCarriedObjectRequestDTO{attachment.carried_object_attachment_id,
                                    attachment.carried_object_attachment_revision, Pose3DTO{},
                                    ToSceneTransactionFrameRef(attachment.carrier_frame_ref)},
      std::nullopt};
}

[[nodiscard]] Result<PickPlacePlanDTO> make_pick_plan(const PlannedPickCandidateDTO& planned) {
  const auto* attach =
      std::get_if<AttachCarriedObjectRequestDTO>(&planned.attach_request.operation);
  const auto* resolved =
      std::get_if<ResolvedAttachCarriedObjectDTO>(&planned.attached_scene.resolved_operation);
  const auto& predecessor = planned.approach_preview.projection_binding.projection_revision;
  const auto& successor = planned.attached_scene.proposed_projection_revision;
  if (attach == nullptr || resolved == nullptr || !planned.attached_scene.valid() ||
      planned.attached_scene.prior_projection_revision != predecessor ||
      planned.attach_request.expected_projection_revision != predecessor ||
      resolved->object.scene_resource_id != attach->scene_resource_id ||
      resolved->attachment.scene_resource_id != attach->scene_resource_id ||
      !exact_preview_chain(planned.approach_preview, planned.descend_preview,
                           planned.retreat_preview, predecessor, successor)) {
    return planning_error<PickPlacePlanDTO>(ErrorReason::pick_execution_plan_invalid);
  }
  return Result<PickPlacePlanDTO>::Ok(
      PickPlacePlanDTO{PickPlaceExecutionKindDTO::kPick, attach->scene_resource_id, predecessor,
                       successor, PoseGoalDTO{planned.candidate.approach_pose},
                       planned.candidate.descend_path, planned.candidate.retreat_path});
}

[[nodiscard]] Result<PickPlacePlanDTO> make_place_plan(const PlannedPlaceDTO& planned,
                                                       const SceneResourceId& selected_object_id) {
  const auto* detach =
      std::get_if<DetachCarriedObjectRequestDTO>(&planned.detach_request.operation);
  const auto* resolved =
      std::get_if<ResolvedDetachCarriedObjectDTO>(&planned.detached_scene.resolved_operation);
  const auto& predecessor = planned.approach_preview.projection_binding.projection_revision;
  const auto& successor = planned.detached_scene.proposed_projection_revision;
  if (selected_object_id.empty() || detach == nullptr || resolved == nullptr ||
      !planned.detached_scene.valid() ||
      planned.detached_scene.prior_projection_revision != predecessor ||
      planned.detach_request.expected_projection_revision != predecessor ||
      resolved->object.scene_resource_id != selected_object_id ||
      !exact_preview_chain(planned.approach_preview, planned.descend_preview,
                           planned.retreat_preview, predecessor, successor)) {
    return planning_error<PickPlacePlanDTO>(ErrorReason::place_execution_plan_invalid);
  }
  return Result<PickPlacePlanDTO>::Ok(PickPlacePlanDTO{
      PickPlaceExecutionKindDTO::kPlace, selected_object_id, predecessor, successor,
      planned.approach_motion, planned.descend_motion, planned.retreat_motion});
}

}  // namespace

AddressedPickPlacePlanningOwner::AddressedPickPlacePlanningOwner(
    IAddressedMotionPreviewOwner& motion, ISceneAuthority& scene,
    ISceneCandidatePreview& scene_candidates, IPlannerSceneProjection& projection,
    std::vector<PerceptionGraspModelDTO> grasp_models)
    : motion_(motion),
      scene_(scene),
      scene_candidates_(scene_candidates),
      projection_(projection),
      grasp_models_(std::move(grasp_models)) {
  std::sort(grasp_models_.begin(), grasp_models_.end(), [](const auto& left, const auto& right) {
    return std::tie(left.perception_component_id, left.mesh_index) <
           std::tie(right.perception_component_id, right.mesh_index);
  });
}

Result<ProjectionRevisionDTO> AddressedPickPlacePlanningOwner::SynchronizePlanningProjection(
    OperationIntentDTO& approach, OperationIntentDTO& descend, OperationIntentDTO& tool,
    OperationIntentDTO& retreat, const ProjectionRevisionDTO& predecessor,
    const std::optional<ProjectionRevisionDTO>& latched_scene) {
  if (!latched_scene.has_value()) {
    return Result<ProjectionRevisionDTO>::Ok(predecessor);
  }
  // OD-420 (A): the latch ran first, so the projection read after it must
  // include its revision (same or forward in lineage).
  if (!ProjectionIsSameOrForwardInLineage(predecessor, *latched_scene)) {
    return planning_error<ProjectionRevisionDTO>(ErrorReason::planning_scene_synchronization_raced,
                                                 ErrorCode::kSceneChangedDuringValidation);
  }
  for (auto* const operation : {&approach, &descend, &tool, &retreat}) {
    operation->expected_scene_revision = latched_scene->scene_revision;
  }
  return Result<ProjectionRevisionDTO>::Ok(*latched_scene);
}

Result<PickPlacePlanningResultDTO> AddressedPickPlacePlanningOwner::PlanPick(
    PickSequencePlanningIntentDTO intent, const std::stop_token stop_token,
    const std::optional<ProjectionRevisionDTO> latched_scene) {
  if (stop_token.stop_requested()) {
    return planning_error<PickPlacePlanningResultDTO>(ErrorReason::pick_planning_cancelled,
                                                      ErrorCode::kExecutionAborted);
  }
  const auto current_projection = scene_.CurrentProjectionRevision();
  auto common =
      validate_common(intent.sequence_id, intent.selected_object_id, intent.carrier_frame,
                      intent.approach_operation, intent.descend_operation, intent.tool_operation,
                      intent.retreat_operation, current_projection);
  const auto* approach_motion = motion_payload(intent.approach_operation);
  const auto* descend_motion = motion_payload(intent.descend_operation);
  const auto* retreat_motion = motion_payload(intent.retreat_operation);
  // The descend leg binds the selected runtime object when the intent names
  // one; no other leg binds a runtime object.
  const auto descend_runtime_objects =
      intent.selected_runtime_object_id.empty()
          ? std::vector<RuntimeObjectReferenceBindingDTO>{}
          : std::vector<RuntimeObjectReferenceBindingDTO>{
                {intent.selected_runtime_object_id, intent.selected_object_id}};
  if (!common.ok() || approach_motion == nullptr || descend_motion == nullptr ||
      retreat_motion == nullptr || !approach_motion->runtime_object_bindings.empty() ||
      descend_motion->runtime_object_bindings != descend_runtime_objects ||
      !retreat_motion->runtime_object_bindings.empty()) {
    return common.ok() ? planning_error<PickPlacePlanningResultDTO>(
                             ErrorReason::pick_public_phase_contract_invalid)
                       : Result<PickPlacePlanningResultDTO>::Err(common.error());
  }

  auto synchronized = SynchronizePlanningProjection(intent.approach_operation,
                                                    intent.descend_operation, intent.tool_operation,
                                                    intent.retreat_operation, current_projection,
                                                    latched_scene);
  if (!synchronized.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(synchronized.error());
  }
  const ProjectionLeaseId predecessor_lease("pick-place:" + intent.sequence_id + ":predecessor");
  auto predecessor = projection_.RetainCurrentProjection(predecessor_lease);
  if (!predecessor.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(predecessor.error());
  }
  ProjectionLeaseGuard release{projection_, predecessor_lease};
  const auto planning_projection = predecessor.value().projection_binding.projection_revision;
  if (!ProjectionIsSameOrForwardInLineage(planning_projection, synchronized.value()) ||
      !exact_predecessor(predecessor.value(), planning_projection, predecessor_lease)) {
    return planning_error<PickPlacePlanningResultDTO>(
        ErrorReason::pick_predecessor_projection_stale, ErrorCode::kSceneChangedDuringValidation);
  }
  for (auto* const operation : {&intent.approach_operation, &intent.descend_operation,
                                 &intent.tool_operation, &intent.retreat_operation}) {
    operation->expected_scene_revision = planning_projection.scene_revision;
  }
  common =
      validate_common(intent.sequence_id, intent.selected_object_id, intent.carrier_frame,
                      intent.approach_operation, intent.descend_operation, intent.tool_operation,
                      intent.retreat_operation, planning_projection);
  if (!common.ok()) {
    return planning_error<PickPlacePlanningResultDTO>(
        ErrorReason::planning_scene_synchronization_invalid, ErrorCode::kInvariantViolation);
  }

  auto session = motion_.begin_motion_preview_session(intent.approach_operation);
  if (!session.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(session.error());
  }
  auto prepared = session.value()->prepare_motion(intent.approach_operation);
  auto arm = session.value()->resolve_binding(intent.approach_operation);
  bool pneumatic = false;
  auto carrier = session.value()->resolve_binding(intent.tool_operation, &pneumatic);
  if (!prepared.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(prepared.error());
  }
  if (!arm.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(arm.error());
  }
  if (!carrier.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(carrier.error());
  }
  const auto& requested_carrier = intent.tool_operation.participants.front().target;
  if (carrier.value().controllable_component_id != requested_carrier.component_id ||
      carrier.value().command_target_id != requested_carrier.command_target_id) {
    return planning_error<PickPlacePlanningResultDTO>(
        ErrorReason::pick_carrier_touch_roles_unresolved, ErrorCode::kMissingReference);
  }
  if (find_frame(carrier.value(), intent.carrier_frame) == nullptr) {
    return carrier_frame_unresolved<PickPlacePlanningResultDTO>(
        ErrorReason::pick_carrier_frame_unresolved, carrier.value(), intent.carrier_frame);
  }
  auto roles =
      touch_roles(arm.value(), carrier.value(), *descend_motion, intent.selected_object_id);
  if (!roles.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(roles.error());
  }

  const auto* selected = find_object(*predecessor.value().logical_scene, intent.selected_object_id);
  if (selected == nullptr ||
      !std::holds_alternative<CellFixedSceneObjectPlacementDTO>(selected->placement)) {
    link::ErrorDetailsSceneObjectT details;
    details.scene_resource_id = intent.selected_object_id.value();
    return Result<PickPlacePlanningResultDTO>::Err(MakeError(
        ErrorCode::kSceneObjectStateConflict, ErrorReason::pick_selected_object_not_detached,
        std::move(details)));
  }

  const auto& arm_binding = prepared.value().binding;
  const TargetCarrierSceneFrameRefDTO base_selector{arm_binding.controllable_component_id,
                                                    arm_binding.command_target_id,
                                                    approach_motion->base_frame.frame_id};
  auto base = projection_.ResolveSceneFrame(
      SceneFrameResolutionQueryDTO{base_selector, predecessor.value().projection_binding});
  const TargetCarrierSceneFrameRefDTO carrier_selector{carrier.value().controllable_component_id,
                                                       carrier.value().command_target_id,
                                                       intent.carrier_frame.frame_id};
  auto carrier_frame = projection_.ResolveSceneFrame(
      SceneFrameResolutionQueryDTO{carrier_selector, predecessor.value().projection_binding});
  if (!base.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(base.error());
  }
  if (!carrier_frame.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(carrier_frame.error());
  }
  if (!exact_frame_receipt(base.value(), predecessor.value().projection_binding, arm.value(),
                           approach_motion->base_frame) ||
      !exact_frame_receipt(carrier_frame.value(), predecessor.value().projection_binding,
                           carrier.value(), intent.carrier_frame)) {
    return planning_error<PickPlacePlanningResultDTO>(
        ErrorReason::pick_frame_resolution_receipt_invalid, ErrorCode::kInvariantViolation);
  }
  const auto& fixed = std::get<CellFixedSceneObjectPlacementDTO>(selected->placement);
  const Pose3DTO object_in_base =
      multiply_poses(inverse_pose(base.value().frame_pose_in_cell), fixed.pose_in_cell);

  auto state = session.value()->current_state();
  if (!state.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(state.error());
  }
  auto offset_bases = resolve_pick_offset_bases(*session.value(), intent, predecessor.value(),
                                                state.value(), arm.value());
  if (!offset_bases.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(offset_bases.error());
  }

  PickCandidateSynthesisConfigDTO synthesis{intent.synthesis.pick_offset_envelope,
                                            intent.synthesis.approach_offset_envelope,
                                            offset_bases.value().pick,
                                            offset_bases.value().approach,
                                            intent.synthesis.base_tool_orientation_rpy_deg,
                                            intent.synthesis.translation_step_m,
                                            intent.synthesis.rotation_step_deg,
                                            intent.synthesis.force_vertical_pick,
                                            intent.synthesis.min_tcp_z_m,
                                            intent.synthesis.maximum_candidate_count,
                                            intent.synthesis.search_strategy,
                                            intent.synthesis.vertical_plane};
  // The selected part's grasp set and symmetry, when it is in a perception
  // component's observed set and its workpiece mesh has one (OD-469 P2-5,
  // P2-6); otherwise the one default grasp.
  const PartGraspModelDTO* grasp_model = nullptr;
  if (selected->observed_set.has_value()) {
    const auto key = std::tie(selected->observed_set->perception_component_id,
                              selected->observed_set->mesh_index);
    const auto found = std::lower_bound(
        grasp_models_.begin(), grasp_models_.end(), key,
        [](const PerceptionGraspModelDTO& row, const auto& wanted) {
          return std::tie(row.perception_component_id, row.mesh_index) < wanted;
        });
    if (found != grasp_models_.end() &&
        std::tie(found->perception_component_id, found->mesh_index) == key) {
      grasp_model = &found->model;
    }
  }
  auto grid = PickCandidateGrid::Create(*selected, object_in_base, std::move(synthesis), {}, {},
                                        grasp_model);
  if (!grid.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(grid.error());
  }
  auto attach = attach_request(
      intent, planning_projection, carrier.value(), std::move(roles.value()),
      carrier_frame.value().component_attachment_revisions);
  std::optional<PreviewToolPosition> opening;
  const auto& tool = std::get<CapabilityCommandIntentDTO>(
      intent.tool_operation.participants.front().payload).command_value;
  if (tool.part_held) {
    const auto& resources = carrier.value().resources;
    if (pneumatic || resources.size() != 1U || !resources.front().source_joint_name ||
        coordinate_kind(tool.position) != resources.front().coordinate_kind)
      return planning_error<PickPlacePlanningResultDTO>(
          ErrorReason::gripper_command_coordinate_kind_mismatch);
    opening = PreviewToolPosition{carrier.value().controllable_component_id,
                                  resources.front().compiled_resource_name, tool.part_held->expected_position};
  }
  AddressedPickCandidatePlanner planner(*session.value(), scene_candidates_, projection_);
  const auto scene = predecessor.value().logical_scene;
  const auto candidate_count = grid.value().size();
  auto outcome = planner.Search(
      PickCandidatePlanningRequestDTO{
          std::move(grid.value()), intent.approach_operation, intent.descend_operation,
          intent.retreat_operation, std::move(state.value()), std::move(predecessor.value()),
          ResolvedSceneCandidatePreviewRequestDTO{std::move(attach), std::nullopt},
          carrier_selector, "pick-place:" + intent.sequence_id + ":candidate", opening},
      stop_token);
  if (!outcome.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(outcome.error());
  }
  PickPlacePlanningResultDTO result{
      PickPlacePlanningStatusDTO::kNoFeasibleCandidate,    intent.selected_object_id,
      outcome.value().attempted_candidate_count,           std::move(outcome.value().reports),
      std::move(outcome.value().last_attempted_candidate), std::nullopt};
  if (!outcome.value().selected.has_value()) {
    result.failed_pick_scene = scene;
    result.candidate_count = candidate_count;
    return Result<PickPlacePlanningResultDTO>::Ok(std::move(result));
  }
  auto plan = make_pick_plan(*outcome.value().selected);
  if (!plan.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(plan.error());
  }
  result.status = PickPlacePlanningStatusDTO::kPlanned;
  result.plan = std::move(plan.value());
  return Result<PickPlacePlanningResultDTO>::Ok(std::move(result));
}

Result<PickPlacePlanningResultDTO> AddressedPickPlacePlanningOwner::PlanPlace(
    PlaceSequencePlanningIntentDTO intent, const std::stop_token stop_token,
    const std::optional<ProjectionRevisionDTO> latched_scene) {
  if (stop_token.stop_requested()) {
    return planning_error<PickPlacePlanningResultDTO>(ErrorReason::place_planning_cancelled,
                                                      ErrorCode::kExecutionAborted);
  }
  const auto current_projection = scene_.CurrentProjectionRevision();
  auto common =
      validate_common(intent.sequence_id, intent.selected_object_id, intent.carrier_frame,
                      intent.approach_operation, intent.descend_operation, intent.tool_operation,
                      intent.retreat_operation, current_projection);
  const auto* approach_motion = motion_payload(intent.approach_operation);
  const auto* descend_motion = motion_payload(intent.descend_operation);
  const auto* retreat_motion = motion_payload(intent.retreat_operation);
  if (!common.ok() || approach_motion == nullptr || descend_motion == nullptr ||
      retreat_motion == nullptr || !approach_motion->runtime_object_bindings.empty() ||
      !descend_motion->runtime_object_bindings.empty() ||
      !retreat_motion->runtime_object_bindings.empty()) {
    return common.ok() ? planning_error<PickPlacePlanningResultDTO>(
                             ErrorReason::place_public_phase_contract_invalid)
                       : Result<PickPlacePlanningResultDTO>::Err(common.error());
  }

  auto synchronized = SynchronizePlanningProjection(intent.approach_operation,
                                                    intent.descend_operation, intent.tool_operation,
                                                    intent.retreat_operation, current_projection,
                                                    latched_scene);
  if (!synchronized.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(synchronized.error());
  }
  const ProjectionLeaseId predecessor_lease("pick-place:" + intent.sequence_id + ":predecessor");
  auto predecessor = projection_.RetainCurrentProjection(predecessor_lease);
  if (!predecessor.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(predecessor.error());
  }
  ProjectionLeaseGuard release{projection_, predecessor_lease};
  const auto planning_projection = predecessor.value().projection_binding.projection_revision;
  if (!ProjectionIsSameOrForwardInLineage(planning_projection, synchronized.value()) ||
      !exact_predecessor(predecessor.value(), planning_projection, predecessor_lease)) {
    return planning_error<PickPlacePlanningResultDTO>(
        ErrorReason::place_predecessor_projection_stale, ErrorCode::kSceneChangedDuringValidation);
  }
  for (auto* const operation : {&intent.approach_operation, &intent.descend_operation,
                                 &intent.tool_operation, &intent.retreat_operation}) {
    operation->expected_scene_revision = planning_projection.scene_revision;
  }
  common =
      validate_common(intent.sequence_id, intent.selected_object_id, intent.carrier_frame,
                      intent.approach_operation, intent.descend_operation, intent.tool_operation,
                      intent.retreat_operation, planning_projection);
  if (!common.ok()) {
    return planning_error<PickPlacePlanningResultDTO>(
        ErrorReason::planning_scene_synchronization_invalid, ErrorCode::kInvariantViolation);
  }

  auto session = motion_.begin_motion_preview_session(intent.approach_operation);
  if (!session.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(session.error());
  }
  bool pneumatic = false;
  auto carrier = session.value()->resolve_binding(intent.tool_operation, &pneumatic);
  if (!carrier.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(carrier.error());
  }
  if (find_frame(carrier.value(), intent.carrier_frame) == nullptr) {
    return carrier_frame_unresolved<PickPlacePlanningResultDTO>(
        ErrorReason::place_carrier_frame_unresolved, carrier.value(), intent.carrier_frame);
  }

  const auto* selected = find_object(*predecessor.value().logical_scene, intent.selected_object_id);
  const auto* attachment =
      find_attachment(*predecessor.value().logical_scene, intent.selected_object_id);
  if (selected == nullptr || attachment == nullptr ||
      !std::holds_alternative<CarriedSceneObjectPlacementDTO>(selected->placement) ||
      attachment->controllable_component_id != carrier.value().controllable_component_id ||
      attachment->command_target_id != carrier.value().command_target_id) {
    link::ErrorDetailsSceneObjectT details;
    details.scene_resource_id = intent.selected_object_id.value();
    return Result<PickPlacePlanningResultDTO>::Err(MakeError(
        ErrorCode::kSceneObjectStateConflict, ErrorReason::place_selected_attachment_unresolved,
        std::move(details)));
  }
  auto state = session.value()->current_state();
  if (!state.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(state.error());
  }
  const TargetCarrierSceneFrameRefDTO carrier_selector{carrier.value().controllable_component_id,
                                                       carrier.value().command_target_id,
                                                       intent.carrier_frame.frame_id};
  auto detach =
      detach_request(intent, planning_projection, *attachment);
  std::optional<PreviewToolPosition> opening;
  const auto& resources = carrier.value().resources;
  if (!pneumatic && resources.size() == 1U && resources.front().source_joint_name) {
    const auto& position = std::get<CapabilityCommandIntentDTO>(
        intent.tool_operation.participants.front().payload).command_value.position;
    if (coordinate_kind(position) != resources.front().coordinate_kind)
      return planning_error<PickPlacePlanningResultDTO>(
          ErrorReason::gripper_command_coordinate_kind_mismatch);
    opening = PreviewToolPosition{carrier.value().controllable_component_id,
                                  resources.front().compiled_resource_name, position_in_si(position)};
  }
  AddressedPlacePlanner planner(*session.value(), scene_candidates_, projection_);
  auto outcome = planner.Plan(
      PlacePlanningRequestDTO{
          intent.selected_object_id, intent.approach_operation, intent.descend_operation,
          intent.retreat_operation, std::move(state.value()), std::move(predecessor.value()),
          ResolvedSceneCandidatePreviewRequestDTO{std::move(detach), std::nullopt},
          carrier_selector, "pick-place:" + intent.sequence_id + ":candidate", std::move(opening)},
      stop_token);
  if (!outcome.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(outcome.error());
  }
  PickPlacePlanningResultDTO result{PickPlacePlanningStatusDTO::kNoFeasibleCandidate,
                                    intent.selected_object_id,
                                    1U,
                                    {std::move(outcome.value().report)},
                                    std::nullopt,
                                    std::nullopt};
  if (!outcome.value().selected.has_value()) {
    return Result<PickPlacePlanningResultDTO>::Ok(std::move(result));
  }
  auto plan = make_place_plan(*outcome.value().selected, intent.selected_object_id);
  if (!plan.ok()) {
    return Result<PickPlacePlanningResultDTO>::Err(plan.error());
  }
  result.status = PickPlacePlanningStatusDTO::kPlanned;
  result.plan = std::move(plan.value());
  return Result<PickPlacePlanningResultDTO>::Ok(std::move(result));
}

}  // namespace manyforge::core
