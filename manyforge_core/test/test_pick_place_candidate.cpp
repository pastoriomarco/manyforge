#include <manyforge_core/testing/request_key_fixture.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <manyforge_core/pick_place_candidate.hpp>
#include <manyforge_core/pick_place_planning_owner.hpp>
#include <manyforge_core/ports/iplanning_scene_synchronizer.hpp>
#include <manyforge_core/testing/addressed_request_fixtures.hpp>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::core {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr char kDigest3[] =
    "sha256:3333333333333333333333333333333333333333333333333333333333333333";
constexpr char kDigest4[] =
    "sha256:4444444444444444444444444444444444444444444444444444444444444444";
constexpr char kDigest5[] =
    "sha256:5555555555555555555555555555555555555555555555555555555555555555";

[[nodiscard]] QuaternionDTO yaw_quaternion(const double radians) {
  return {0.0, 0.0, std::sin(radians / 2.0), std::cos(radians / 2.0)};
}

[[nodiscard]] SceneObjectSnapshotDTO box_object(const Vector3DTO dimensions = {0.2, 0.3, 0.4}) {
  return {SceneResourceId("workpiece"),
          {BoxShapeDTO{dimensions}},
          CellFixedSceneObjectPlacementDTO{CellId("cell:test"), Pose3DTO{}},
          std::nullopt,
          {}};
}

[[nodiscard]] PickCandidateSynthesisConfigDTO config() {
  PickCandidateSynthesisConfigDTO value;
  value.translation_step_m = 0.01;
  value.rotation_step_deg = 15.0;
  value.maximum_candidate_count = 128U;
  return value;
}

[[nodiscard]] CollisionWorldLeaseInventory predecessor_projection() {
  auto binding = testing::make_test_projection_binding();
  auto logical_scene = *testing::make_test_logical_scene(binding);
  logical_scene.objects.push_back(box_object());
  auto world = std::make_shared<CollisionWorldSnapshot>();
  world->publisher_id = "pick-candidate-test";
  world->revision = {1U, kDigest3};
  return {binding,
          std::make_shared<const LogicalSceneSnapshotDTO>(std::move(logical_scene)),
          10,
          {std::move(world),
           testing::make_test_logical_scene(binding)->configured_collision_policy},
          {}};
}

[[nodiscard]] CollisionWorldLeaseInventory successor_projection(
    CollisionWorldLeaseInventory predecessor) {
  auto revision = predecessor.projection_binding.projection_revision;
  ++revision.scene_revision.revision_id;
  revision.scene_revision.content_hash = ContentDigest(kDigest5);
  predecessor.projection_binding.projection_revision = revision;
  auto logical_scene = *predecessor.logical_scene;
  logical_scene.revision = revision.scene_revision;
  predecessor.logical_scene =
      std::make_shared<const LogicalSceneSnapshotDTO>(std::move(logical_scene));
  auto world = std::make_shared<CollisionWorldSnapshot>(*predecessor.bundle.world);
  world->revision = {2U, kDigest5};
  predecessor.bundle.world = std::move(world);
  return predecessor;
}

[[nodiscard]] CollisionWorldLeaseInventory carried_predecessor_projection() {
  auto predecessor = predecessor_projection();
  auto logical_scene = *predecessor.logical_scene;
  const CarriedObjectAttachmentId attachment_id("attachment:workpiece");
  const CarriedObjectAttachmentRevision attachment_revision("attachment-revision:1");
  logical_scene.objects.front().placement =
      CarriedSceneObjectPlacementDTO{attachment_id, attachment_revision};
  logical_scene.carried_object_attachments = {CarriedObjectAttachmentDTO{
      attachment_id,
      attachment_revision,
      SceneResourceId("workpiece"),
      ControllableComponentId("component:test"),
      CommandTargetId("target:test"),
      ComponentSceneFrameRefDTO{ControllableComponentId("component:test"),
                                ModelInstanceId("model:test"), FrameRoleId("frame-role:tcp")},
      Pose3DTO{{0.0, 0.0, 0.2}, {}},
      {CollisionBodyRoleId("collision-body-role:tool")}}};
  predecessor.logical_scene =
      std::make_shared<const LogicalSceneSnapshotDTO>(std::move(logical_scene));
  return predecessor;
}

[[nodiscard]] RuntimeParticipantBindingDTO arm_runtime_binding() {
  std::vector<ProgramFrameBindingDTO> frames{
      ProgramFrameBindingDTO{{ControllableComponentId("component:test"), FrameRoleId("frame-role:base")}, ModelInstanceId("model:test"),
                                 ModelRevision("model-revision:test"), "base"},
      ProgramFrameBindingDTO{{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")}, ModelInstanceId("model:test"),
                                 ModelRevision("model-revision:test"), "tcp"}};
  std::vector<ProgramCollisionBodyBindingDTO> collision_bodies{
      ProgramCollisionBodyBindingDTO{{ControllableComponentId("component:test"), CollisionBodyRoleId("collision-body-role:tool")},
                                         ModelInstanceId("model:test"),
                                         ModelRevision("model-revision:test"),
                                         {"tcp"}}};
  std::vector<ProgramCollisionRuleBodyBindingDTO> collision_rule_bodies{
      ProgramCollisionRuleBodyBindingDTO{{ControllableComponentId("component:test"), CollisionBodyRoleId("collision-body-role:tool")},
                                         ModelRoleId("tool"),
                                         ModelInstanceId("model:test"),
                                         ModelRevision("model-revision:test"),
                                         {CollisionBodyId("body:tool")}}};
  auto value = RuntimeParticipantBindingDTO{ProgramRevision("program-revision:test"),
                                      ProgramBindingId("program-binding:test"),
                                      RetainedBundleId("bundle:test"),
                                      GraphRevision("graph:test"),
                                      ControllableComponentId("component:test"),
                                      ComponentTypeId("component-type:test"),
                                      ComponentTypeRevision("component-type-revision:test"),
                                      CommandTargetId("target:test"),
                                      CapabilityId("execution.trajectory.execute"),
                                      CapabilityDefinitionRevision("capability-revision:test"),
                                      std::nullopt,
                                      {},
                                      {},
                                      std::move(frames),
                                      {},
                                      std::move(collision_bodies),
                                      std::nullopt,
                                      std::nullopt,
                                      {},
                                      {},
                                      std::move(collision_rule_bodies)};
  value.motion_endpoint = RuntimeMotionEndpointBindingDTO{
      {value.controllable_component_id, value.command_target_id}, value.frame_bindings.back(), {}};
  return value;
}

[[nodiscard]] RuntimeParticipantBindingDTO carrier_runtime_binding() {
  auto value = arm_runtime_binding();
  value.capability_id = CapabilityId("tool.gripper.command");
  value.motion_endpoint.reset();
  return value;
}

class FakeMotionPreview final : public IAddressedMotionPreviewSession {
 public:
  explicit FakeMotionPreview(const bool fail_first = false,
                             std::size_t* reference_resolution_count = nullptr,
                             const RuntimeParticipantBindingDTO* motion_binding = nullptr,
                             const RuntimeParticipantBindingDTO* carrier_binding = nullptr)
      : fail_first_with_start_collision(fail_first),
        reference_resolution_count_(reference_resolution_count),
        motion_binding_(motion_binding),
        carrier_binding_(carrier_binding) {}

  bool pneumatic_tool{};
  Result<RuntimeParticipantBindingDTO> resolve_binding(
      const OperationIntentDTO& operation, bool* pneumatic) const override {
    if (pneumatic) *pneumatic = pneumatic_tool;
    if (operation.participants.size() != 1U) {
      return Result<RuntimeParticipantBindingDTO>::Err(MakeError("invalid_request"));
    }
    return Result<RuntimeParticipantBindingDTO>::Ok(
        std::holds_alternative<CapabilityCommandIntentDTO>(operation.participants.front().payload)
            ? (carrier_binding_ ? *carrier_binding_ : carrier_runtime_binding())
            : (motion_binding_ ? *motion_binding_ : arm_runtime_binding()));
  }

  Result<ExecuteRequestDTO> prepare_motion(const OperationIntentDTO& operation) override {
    if (operation.participants.size() != 1U) {
      return Result<ExecuteRequestDTO>::Err(MakeError("invalid_request"));
    }
    const auto* motion =
        std::get_if<MotionParticipantIntentDTO>(&operation.participants.front().payload);
    if (motion == nullptr) {
      return Result<ExecuteRequestDTO>::Err(MakeError("invalid_request"));
    }
    auto request =
        testing::make_test_execute_request({"joint1", "joint2"}, operation.program_run_id);
    const auto binding = motion_binding_ ? *motion_binding_ : arm_runtime_binding();
    if (!binding.motion_endpoint) {
      return Result<ExecuteRequestDTO>::Err(MakeError("invalid_request"));
    }
    {
      const auto& endpoint = *binding.motion_endpoint;
      if (!tcp_selector_admits(motion->tcp_endpoint, endpoint, std::nullopt))
        return Result<ExecuteRequestDTO>::Err(MakeError("invalid_request"));
      request.binding.tcp_frame = ResolvedComponentModelFrameDTO{
          binding.controllable_component_id, endpoint.frame.model_instance_id,
          endpoint.frame.reference.frame_id, endpoint.frame.compiled_frame_name,
          endpoint.frame.model_revision};
    }
    request.move_id = motion->move_id.value();
    request.tolerances = motion->tolerances;
    request.speed_profile = motion->speed_profile;
    request.timeouts = motion->timeouts;
    request.cache_mode = motion->cache_mode;
    request.planner = motion->planner;
    request.target_mode = motion->target_mode;
    request.target_reference = motion->target_reference;
    request.offset_reference = motion->offset_reference;
    request.runtime_object_bindings = motion->runtime_object_bindings;
    if (const auto* pose = std::get_if<PoseGoalDTO>(&motion->motion)) {
      request.motion = *pose;
    } else if (const auto* path = std::get_if<CartesianPathDTO>(&motion->motion)) {
      request.motion = *path;
    } else {
      return Result<ExecuteRequestDTO>::Err(MakeError("invalid_request"));
    }
    // The fixture admits a rule the way the kernel does: bodies become ids.
    for (const auto& rule : motion->collision_rules) {
      CollisionRule admitted{rule.rule_id, {}, {}, rule.value};
      for (const auto& [authored, selections] :
           {std::pair{&rule.a, &admitted.a}, std::pair{&rule.b, &admitted.b}}) {
        for (const auto& selection : *authored) {
          if (const auto* object = std::get_if<CollisionRuleSceneObjectSelection>(&selection)) {
            selections->push_back(*object);
          } else if (std::holds_alternative<CollisionRuleSceneObjectsSelection>(selection)) {
            selections->emplace_back(CollisionRuleSceneObjectsSelection{});
          } else {
            selections->push_back(
                CollisionRuleResolvedBodiesSelection{{CollisionBodyId("body:tool")}});
          }
        }
      }
      request.collision_rules.push_back(std::move(admitted));
    }
    return Result<ExecuteRequestDTO>::Ok(std::move(request));
  }

  Result<RobotStateDTO> current_state() const override {
    return Result<RobotStateDTO>::Ok(RobotStateDTO{{"joint1", "joint2"}, {0.0, 0.0}, {}});
  }

  Result<std::vector<Pose3DTO>> resolve_reference_poses(
      const OperationIntentDTO&, std::vector<ReferenceDTO> references,
      const CollisionWorldLeaseInventory&, const RobotStateDTO&,
      std::vector<RuntimeObjectReferenceBindingDTO>) override {
    if (reference_resolution_count_ != nullptr) {
      ++*reference_resolution_count_;
    }
    std::vector<Pose3DTO> resolved;
    resolved.reserve(references.size());
    for (const auto& reference : references) {
      resolved.push_back(reference.pose.value_or(
          Pose3DTO{{}, QuaternionDTO{0.0, 0.0, 0.7071067811865475, 0.7071067811865476}}));
    }
    return Result<std::vector<Pose3DTO>>::Ok(std::move(resolved));
  }

  Result<MotionPreviewResultDTO> preview_motion(OperationIntentDTO operation,
                                                CollisionWorldLeaseInventory projection_inventory,
                                                RobotStateDTO start_state,
                                                const std::uint32_t planning_attempt_index,
                                                std::stop_token,
                                                std::optional<MotionPathPreview>* path_preview) override {
    EXPECT_EQ(path_preview, nullptr) << "pick/place must not request manual preview diagnostics";
    if (path_preview != nullptr) path_preview->reset();
    if (!operation.expected_scene_revision.has_value() ||
        *operation.expected_scene_revision !=
            projection_inventory.projection_binding.projection_revision.scene_revision) {
      return Result<MotionPreviewResultDTO>::Err(MakeError(
          "scene_changed_during_validation", ErrorReason::motion_preview_scene_revision_mismatch));
    }
    auto prepared = prepare_motion(operation);
    if (!prepared.ok()) {
      return Result<MotionPreviewResultDTO>::Err(prepared.error());
    }
    auto request = std::move(prepared.value());
    if (openings) openings->push_back(projection_inventory.preview_tool_position);
    requests.push_back(request);
    start_states.push_back(start_state);
    projection_bindings.push_back(projection_inventory.projection_binding);
    expected_scene_revisions.push_back(*operation.expected_scene_revision);
    planning_attempt_indices.push_back(planning_attempt_index);
    if (fail_first_with_start_collision && requests.size() == 1U) {
      // The planner's start-state collision refusal (planning_failed, stage start_state).
      link::ErrorDetailsPlanningFailureT details;
      details.failure_stage = "start_state";
      return Result<MotionPreviewResultDTO>::Err(
          MakeError(kErrorPlanningFailed, std::move(details)));
    }

    std::vector<double> final_positions(start_state.positions_rad.size(),
                                        static_cast<double>(requests.size()));
    RobotStateDTO final_state{start_state.joint_names, final_positions, {}};
    TrajectoryDTO trajectory{request.binding.resources,
                             start_state.joint_names,
                             {{0.0, start_state.positions_rad, {}, {}},
                              {static_cast<double>(requests.size()), final_positions, {}, {}}}};
    return Result<MotionPreviewResultDTO>::Ok(MotionPreviewResultDTO{
        std::move(trajectory), std::move(start_state), final_state,
        testing::make_test_controlled_state(request.binding, final_positions),
        Pose3DTO{{0.0, 0.0, static_cast<double>(requests.size())}, {}},
        projection_inventory.projection_binding, projection_inventory.bundle.world->revision, 0U});
  }

  bool fail_first_with_start_collision{};
  std::vector<std::optional<PreviewToolPosition>>* openings{};
  std::vector<ExecuteRequestDTO> requests;
  std::vector<RobotStateDTO> start_states;
  std::vector<ProjectionLeaseBindingDTO> projection_bindings;
  std::vector<SceneRevision> expected_scene_revisions;
  std::vector<std::uint32_t> planning_attempt_indices;

 private:
  std::size_t* reference_resolution_count_{};
  const RuntimeParticipantBindingDTO* motion_binding_{};
  const RuntimeParticipantBindingDTO* carrier_binding_{};
};

class FakeMotionPreviewOwner final : public IAddressedMotionPreviewOwner {
 public:
  Result<std::unique_ptr<IAddressedMotionPreviewSession>> begin_motion_preview_session(
      const OperationIntentDTO&) override {
    ++begin_count;
    auto session = std::make_unique<FakeMotionPreview>(
        fail_first_with_start_collision, &reference_resolution_count,
        motion_binding ? &*motion_binding : nullptr, carrier_binding ? &*carrier_binding : nullptr);
    session->openings = &openings;
    session->pneumatic_tool = pneumatic_tool;
    return Result<std::unique_ptr<IAddressedMotionPreviewSession>>::Ok(std::move(session));
  }

  bool pneumatic_tool{};
  std::vector<std::optional<PreviewToolPosition>> openings;
  std::size_t begin_count{};
  bool fail_first_with_start_collision{};
  std::size_t reference_resolution_count{};
  std::optional<RuntimeParticipantBindingDTO> motion_binding;
  std::optional<RuntimeParticipantBindingDTO> carrier_binding;
};

/// The descend leg's contact rule of the pick fixtures: `bodies` may touch
/// `object` in the last fifth of the leg, at most 1 mm deep.
[[nodiscard]] std::vector<CollisionRuleDTO> pick_contact_rules(
    CollisionRuleSelectionDTO bodies = CollisionRuleCollisionBodySelection{
        {ControllableComponentId("component:test"),
         CollisionBodyRoleId("collision-body-role:tool")}},
    const char* object = "workpiece") {
  return {CollisionRuleDTO{"pick.contact",
                           {std::move(bodies)},
                           {CollisionRuleSceneObjectSelection{SceneResourceId(object)}},
                           CollisionContactRule{0.001, 0.8, std::nullopt}}};
}

[[nodiscard]] OperationIntentDTO motion_operation(
    std::string request_id, std::string move_id, MotionSpecDTO motion,
    std::vector<CollisionRuleDTO> collision_rules = {},
    std::vector<RuntimeObjectReferenceBindingDTO> runtime_objects = {}) {
  return OperationIntentDTO{
      PublicRequestContextDTO{TestRequestKey(std::move(request_id)), "pick_candidate_test"},
      ProgramRevision("program-revision:test"),
      ProgramBindingId("program-binding:test"),
      ProgramRunNumber(114U),
      GraphRevision("graph:test"),
      RetainedBundleId("bundle:test"),
      testing::make_test_projection_binding().projection_revision.scene_revision,
      {OperationParticipantIntentDTO{{ControllableComponentId("component:test"), CommandTargetId("target:test")},
                                     CapabilityId("execution.trajectory.execute"), std::nullopt,
                                     MotionParticipantIntentDTO{MoveId(std::move(move_id)),
                                                                {ControllableComponentId("component:test"), FrameRoleId("frame-role:base")},
                                                                CurrentTcpDTO{},
                                                                TolerancesDTO{},
                                                                SpeedProfileDTO{},
                                                                TimeoutsDTO{1.0, 1.0},
                                                                CacheMode::kDefault,
                                                                PlannerOverrideDTO{},
                                                                MotionTargetModeDTO::kAbsolute,
                                                                std::nullopt,
                                                                std::nullopt,
                                                                std::move(motion),
                                                                {},
                                                                {},
                                                                std::move(runtime_objects),
                                                                std::nullopt,
                                                                std::move(collision_rules)}}}};
}

[[nodiscard]] OperationIntentDTO tool_operation(std::string request_id, double position_m) {
  auto operation = motion_operation(std::move(request_id), "unused", PoseGoalDTO{Pose3DTO{}});
  operation.participants.front() = OperationParticipantIntentDTO{
      {ControllableComponentId("component:test"), CommandTargetId("target:test")},
      CapabilityId("tool.gripper.command"), std::nullopt,
      CapabilityCommandIntentDTO{
          CommandSchemaId(std::string(kGripperPositionCommandSchemaId)),
          CommandSchemaRevision(std::string(kGripperPositionCommandSchemaRevision)),
          GripperPositionCommandValueDTO{LinearPositionDTO{position_m}, LinearEffortDTO{8.0}},
          2.0,
          {}}};
  return operation;
}

class FakeSceneCandidatePreview final : public ISceneCandidatePreview, public ISceneAuthority {
 public:
  explicit FakeSceneCandidatePreview(CollisionWorldLeaseInventory predecessor)
      : predecessor_(std::move(predecessor)) {}

  Result<SceneCandidatePreviewDTO> PreviewResolvedSceneCandidate(
      const ResolvedSceneCandidatePreviewRequestDTO& request,
      const CollisionWorldLeaseInventory&) const override {
    ++call_count;
    last_request = request;
    const auto* attach = std::get_if<AttachCarriedObjectRequestDTO>(&request.request.operation);
    const auto* detach = std::get_if<DetachCarriedObjectRequestDTO>(&request.request.operation);
    if ((attach == nullptr) == (detach == nullptr) || !request.frame_resolution.has_value()) {
      return Result<SceneCandidatePreviewDTO>::Err(MakeError("invalid_request"));
    }

    auto logical_scene = *predecessor_.logical_scene;
    auto proposed = predecessor_.projection_binding.projection_revision;
    ++proposed.scene_revision.revision_id;
    proposed.scene_revision.content_hash = ContentDigest(kDigest4);
    logical_scene.revision = proposed.scene_revision;
    ++logical_scene.transaction_sequence;
    ++logical_scene.topology_epoch;
    auto& selected = logical_scene.objects.front();
    std::optional<ResolvedSceneOperationDTO> resolved_operation;
    if (attach != nullptr) {
      const CarriedObjectAttachmentRevision attachment_revision("attachment-revision:1");
      selected.placement =
          CarriedSceneObjectPlacementDTO{attach->carried_object_attachment_id, attachment_revision};
      const auto& resolved =
          std::get<ResolvedComponentModelFrameDTO>(request.frame_resolution->resolved_frame);
      CarriedObjectAttachmentDTO attachment{
          attach->carried_object_attachment_id,
          attachment_revision,
          attach->scene_resource_id,
          attach->controllable_component_id,
          attach->command_target_id,
          ComponentSceneFrameRefDTO{attach->controllable_component_id, resolved.model_instance_id,
                                    attach->frame_role_id},
          Pose3DTO{},
          attach->touch_body_roles};
      logical_scene.carried_object_attachments = {attachment};
      resolved_operation.emplace(ResolvedAttachCarriedObjectDTO{selected, std::move(attachment)});
    } else {
      const auto attachment = logical_scene.carried_object_attachments.front();
      selected.placement = CellFixedSceneObjectPlacementDTO{logical_scene.cell_id, Pose3DTO{}};
      logical_scene.carried_object_attachments.clear();
      resolved_operation.emplace(
          ResolvedDetachCarriedObjectDTO{selected, detach->carried_object_attachment_id,
                                         attachment.carried_object_attachment_revision});
    }
    auto snapshot = std::make_shared<const LogicalSceneSnapshotDTO>(std::move(logical_scene));
    SceneCandidatePreviewDTO candidate{ContentDigest(kDigest3),
                                       predecessor_.projection_binding.projection_revision,
                                       proposed,
                                       std::move(snapshot),
                                       std::move(*resolved_operation),
                                       predecessor_.bundle.policy.value(),
                                       SceneUpdateStatusDTO::kGeometryChanged,
                                       ContentDigest(kDigest5)};
    if (!candidate.valid()) {
      return Result<SceneCandidatePreviewDTO>::Err(MakeError("invariant_violation"));
    }
    return Result<SceneCandidatePreviewDTO>::Ok(std::move(candidate));
  }

  SceneCommitResultDTO Commit(const SceneTransactionRequestDTO&) override {
    ++commit_count;
    throw std::logic_error("fixture scene commit must not be called");
  }

  ProjectionRevisionDTO CurrentProjectionRevision() const override {
    return predecessor_.projection_binding.projection_revision;
  }

  std::shared_ptr<const LogicalSceneSnapshotDTO> LogicalSnapshot() const override {
    return predecessor_.logical_scene;
  }

  std::vector<SceneObjectSnapshotDTO> GetSceneObjects() const override {
    return predecessor_.logical_scene->objects;
  }

  SceneObjectStateDTO GetObjectState(const SceneResourceId& id) const override {
    const auto found = std::find_if(
        predecessor_.logical_scene->objects.begin(), predecessor_.logical_scene->objects.end(),
        [&](const auto& object) { return object.scene_resource_id == id; });
    if (found == predecessor_.logical_scene->objects.end()) {
      return {id, false, false, std::nullopt, std::nullopt};
    }
    const auto* carried = std::get_if<CarriedSceneObjectPlacementDTO>(&found->placement);
    return {id, true, carried != nullptr,
            carried == nullptr
                ? std::optional<CarriedObjectAttachmentId>{}
                : std::optional<CarriedObjectAttachmentId>{carried->carried_object_attachment_id},
            std::nullopt};
  }

  Result<Pose3DTO> GetObjectPose(const SceneResourceId& id) const override {
    const auto found = std::find_if(
        predecessor_.logical_scene->objects.begin(), predecessor_.logical_scene->objects.end(),
        [&](const auto& object) { return object.scene_resource_id == id; });
    if (found == predecessor_.logical_scene->objects.end()) {
      return Result<Pose3DTO>::Err(MakeError("object_not_found"));
    }
    if (const auto* fixed = std::get_if<CellFixedSceneObjectPlacementDTO>(&found->placement)) {
      return Result<Pose3DTO>::Ok(fixed->pose_in_cell);
    }
    return Result<Pose3DTO>::Ok(Pose3DTO{});
  }

  void SetPredecessor(CollisionWorldLeaseInventory predecessor) {
    predecessor_ = std::move(predecessor);
  }

  mutable std::size_t call_count{};
  std::size_t commit_count{};
  mutable std::optional<ResolvedSceneCandidatePreviewRequestDTO> last_request;

 private:
  CollisionWorldLeaseInventory predecessor_;
};

class FakeSceneCandidateProjection final : public IPlannerSceneProjection {
 public:
  explicit FakeSceneCandidateProjection(CollisionWorldLeaseInventory predecessor)
      : predecessor_(std::move(predecessor)) {}

  ProjectionCommitResultDTO ApplyTransaction(const SceneTransactionDTO&) override {
    throw std::logic_error("fixture projection commit is unavailable");
  }

  Result<CollisionWorldLeaseInventory> RetainProjection(const ProjectionRevisionDTO& revision,
                                                        ProjectionLeaseId lease_id) override {
    ++retain_call_count;
    if (revision != predecessor_.projection_binding.projection_revision) {
      return Result<CollisionWorldLeaseInventory>::Err(MakeError("stale_revision"));
    }
    auto retained = predecessor_;
    retained.projection_binding.projection_lease_id = std::move(lease_id);
    retained_lease = retained.projection_binding.projection_lease_id;
    return Result<CollisionWorldLeaseInventory>::Ok(std::move(retained));
  }

  Result<CollisionWorldLeaseInventory> RetainCurrentProjection(
      ProjectionLeaseId lease_id) override {
    return RetainProjection(predecessor_.projection_binding.projection_revision,
                            std::move(lease_id));
  }

  void ReleaseProjection(const ProjectionLeaseId& lease_id) override {
    ++release_call_count;
    if (retained_lease == std::optional(lease_id)) {
      retained_lease.reset();
    }
  }

  ProjectionHealthDTO ProjectionHealth() const override {
    throw std::logic_error("fixture projection health is unavailable");
  }

  ProjectionCommitResultDTO RebuildProjection(const NativeProjectionRebuildDTO&) override {
    throw std::logic_error("fixture projection rebuild is unavailable");
  }

  NativeProjectionBootstrapRebuildResultDTO RebuildBootstrapProjection(
      const NativeProjectionBootstrapRebuildDTO&) override {
    throw std::logic_error("fixture bootstrap projection is unavailable");
  }

  NativeProjectionBootstrapStatusDTO BootstrapProjectionStatus(
      const NativeProjectionBootstrapStatusQueryDTO&) const override {
    throw std::logic_error("fixture bootstrap status is unavailable");
  }

  Result<SceneFrameResolutionReceiptDTO> ResolveSceneFrame(
      const SceneFrameResolutionQueryDTO& query) const override {
    ++current_frame_call_count;
    if (!query.valid()) {
      return Result<SceneFrameResolutionReceiptDTO>::Err(MakeError("invalid_request"));
    }
    const auto& selector = std::get<TargetCarrierSceneFrameRefDTO>(query.selector);
    return Result<SceneFrameResolutionReceiptDTO>::Ok(SceneFrameResolutionReceiptDTO{
        ResolvedComponentModelFrameDTO{
            selector.controllable_component_id, ModelInstanceId("model:test"),
            selector.frame_role_id,
            selector.frame_role_id == FrameRoleId("frame-role:base") ? "base" : "tcp",
            ModelRevision("model-revision:test")},
        Pose3DTO{},
        {},
        query.projection_binding,
        std::nullopt,
        ContentDigest(kDigest5)});
  }

  Result<SceneFrameResolutionReceiptDTO> ResolveCandidateSceneFrame(
      const CandidateSceneFrameResolutionQueryDTO& query) const override {
    ++frame_call_count;
    last_frame_query = query;
    const auto& selector = std::get<TargetCarrierSceneFrameRefDTO>(query.selector);
    return Result<SceneFrameResolutionReceiptDTO>::Ok(SceneFrameResolutionReceiptDTO{
        ResolvedComponentModelFrameDTO{selector.controllable_component_id,
                                       ModelInstanceId("model:test"), selector.frame_role_id, "tcp",
                                       ModelRevision("model-revision:test")},
        Pose3DTO{},
        {},
        query.projection_binding,
        ContentDigest(kDigest4),
        ContentDigest(kDigest5)});
  }

  Result<CollisionWorldLeaseInventory> ProjectSceneCandidate(
      const SceneCandidatePreviewDTO& candidate,
      const ProjectionLeaseBindingDTO& predecessor_binding,
      ProjectionLeaseId candidate_lease_id) const override {
    ++projection_call_count;
    last_predecessor_binding = predecessor_binding;
    last_candidate_lease_id = candidate_lease_id;
    if (!candidate.valid()) {
      return Result<CollisionWorldLeaseInventory>::Err(MakeError("invalid_request"));
    }
    auto projected = predecessor_;
    projected.projection_binding = {candidate.proposed_projection_revision,
                                    std::move(candidate_lease_id)};
    projected.logical_scene = candidate.logical_scene;
    projected.bundle.policy = candidate.effective_collision_policy;
    return Result<CollisionWorldLeaseInventory>::Ok(std::move(projected));
  }

  void SetPredecessor(CollisionWorldLeaseInventory predecessor) {
    predecessor_ = std::move(predecessor);
  }

  mutable std::size_t frame_call_count{};
  mutable std::size_t current_frame_call_count{};
  mutable std::size_t projection_call_count{};
  std::size_t retain_call_count{};
  std::size_t release_call_count{};
  std::optional<ProjectionLeaseId> retained_lease;
  mutable std::optional<CandidateSceneFrameResolutionQueryDTO> last_frame_query;
  mutable std::optional<ProjectionLeaseBindingDTO> last_predecessor_binding;
  mutable std::optional<ProjectionLeaseId> last_candidate_lease_id;

 private:
  CollisionWorldLeaseInventory predecessor_;
};

class ReplacingPlanningSceneSynchronizer final : public IPlanningSceneSynchronizer {
 public:
  ReplacingPlanningSceneSynchronizer(FakeSceneCandidatePreview& scene,
                                     FakeSceneCandidateProjection& projection,
                                     CollisionWorldLeaseInventory successor,
                                     std::optional<ProjectionRevisionDTO> returned_floor =
                                         std::nullopt)
      : scene_(scene), projection_(projection), successor_(std::move(successor)),
        returned_floor_(std::move(returned_floor)) {}

  Result<ProjectionRevisionDTO> SynchronizeBeforePlanning(std::span<const SceneResourceId> = {}) override {
    ++call_count;
    scene_.SetPredecessor(successor_);
    projection_.SetPredecessor(successor_);
    return Result<ProjectionRevisionDTO>::Ok(
        returned_floor_.value_or(successor_.projection_binding.projection_revision));
  }

  std::size_t call_count{};

 private:
  FakeSceneCandidatePreview& scene_;
  FakeSceneCandidateProjection& projection_;
  CollisionWorldLeaseInventory successor_;
  std::optional<ProjectionRevisionDTO> returned_floor_;
};

[[nodiscard]] PickCandidatePlanningRequestDTO pick_request(
    PickCandidateGrid grid, CollisionWorldLeaseInventory predecessor) {
  auto approach = motion_operation("pick.approach", "approach", PoseGoalDTO{Pose3DTO{}});
  auto descend = motion_operation(
      "pick.descend", "descend", CartesianPathDTO{}, pick_contact_rules(),
      {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                        SceneResourceId("workpiece")}});
  auto retreat = motion_operation("pick.retreat", "retreat", CartesianPathDTO{});
  const TargetCarrierSceneFrameRefDTO carrier{ControllableComponentId("component:test"),
                                              CommandTargetId("target:test"),
                                              FrameRoleId("frame-role:tcp")};
  return PickCandidatePlanningRequestDTO{
      std::move(grid),
      std::move(approach),
      std::move(descend),
      std::move(retreat),
      RobotStateDTO{{"joint1", "joint2"}, {0.0, 0.0}, {}},
      predecessor,
      ResolvedSceneCandidatePreviewRequestDTO{
          SceneTransactionRequestDTO{
              PublicRequestContextDTO{TestRequestKey("pick.candidate.attach"), "pick_candidate_test"},
              {},
              predecessor.projection_binding.projection_revision,
              AttachCarriedObjectRequestDTO{CarriedObjectAttachmentId("attachment:workpiece"),
                                            SceneResourceId("workpiece"),
                                            carrier.controllable_component_id,
                                            carrier.command_target_id,
                                            carrier.frame_role_id,
                                            {CollisionBodyRoleId("collision-body-role:tool")},
                                            {}},
              std::nullopt},
          std::nullopt},
      carrier,
      "pick.candidate"};
}

[[nodiscard]] PlacePlanningRequestDTO place_request(CollisionWorldLeaseInventory predecessor) {
  auto approach = motion_operation("place.approach", "place.approach",
                                   PoseGoalDTO{Pose3DTO{{0.0, 0.0, 0.3}, {}}});
  auto descend = motion_operation(
      "place.descend", "place.descend",
      CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.3}, {}}, Pose3DTO{{0.0, 0.0, 0.2}, {}}}});
  auto retreat = motion_operation(
      "place.retreat", "place.retreat",
      CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.2}, {}}, Pose3DTO{{0.0, 0.0, 0.3}, {}}}});
  const TargetCarrierSceneFrameRefDTO carrier{ControllableComponentId("component:test"),
                                              CommandTargetId("target:test"),
                                              FrameRoleId("frame-role:tcp")};
  return PlacePlanningRequestDTO{
      SceneResourceId("workpiece"),
      std::move(approach),
      std::move(descend),
      std::move(retreat),
      RobotStateDTO{{"joint1", "joint2"}, {0.0, 0.0}, {}},
      predecessor,
      ResolvedSceneCandidatePreviewRequestDTO{
          SceneTransactionRequestDTO{PublicRequestContextDTO{TestRequestKey("place.candidate.detach"),
                                                             "place_candidate_test"},
                                     {},
                                     predecessor.projection_binding.projection_revision,
                                     DetachCarriedObjectRequestDTO{
                                         CarriedObjectAttachmentId("attachment:workpiece"),
                                         CarriedObjectAttachmentRevision("attachment-revision:1"),
                                         Pose3DTO{}, CellSceneFrameRefDTO{CellId("cell:test")}},
                                     std::nullopt},
          std::nullopt},
      carrier,
      "place.candidate"};
}

TEST(PickCandidateGrid, PreservesDeterministicPickThenApproachOrdering) {
  auto value = config();
  value.pick_offset_envelope.position_min_m = {-0.01, 0.0, 0.0};
  value.pick_offset_envelope.position_max_m = {0.01, 0.0, 0.0};
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.06};
  const Pose3DTO object_pose{{1.0, 2.0, 0.5}, {0.0, 0.0, 0.0, 1.0}};

  auto grid = PickCandidateGrid::Create(box_object(), object_pose, value);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_EQ(grid.value().size(), 6U);
  auto first = grid.value().candidate(0U);
  auto second = grid.value().candidate(1U);
  auto third = grid.value().candidate(2U);
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(third.ok());
  EXPECT_EQ(first.value().candidate_index, 1U);
  EXPECT_NEAR(first.value().pick_pose.position_m.x_m, 0.99, 1e-12);
  EXPECT_NEAR(first.value().pick_pose.position_m.z_m, 0.7, 1e-12);
  EXPECT_NEAR(first.value().approach_pose.position_m.z_m, 0.75, 1e-12);
  EXPECT_NEAR(second.value().pick_pose.position_m.x_m, 0.99, 1e-12);
  EXPECT_NEAR(second.value().approach_pose.position_m.z_m, 0.76, 1e-12);
  EXPECT_NEAR(third.value().pick_pose.position_m.x_m, 1.0, 1e-12);
  ASSERT_EQ(first.value().descend_path.waypoints.size(), 2U);
  ASSERT_EQ(first.value().retreat_path.waypoints.size(), 2U);
  EXPECT_EQ(first.value().descend_path.waypoints.front(), first.value().approach_pose);
  EXPECT_EQ(first.value().descend_path.waypoints.back(), first.value().pick_pose);
  EXPECT_EQ(first.value().retreat_path.waypoints.front(), first.value().pick_pose);
  EXPECT_EQ(first.value().retreat_path.waypoints.back(), first.value().retreat_pose);
}

TEST(PickCandidateGrid, DefaultApproachEnvelopePreservesHistoricalFiveToTenCentimetres) {
  auto value = config();

  auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_EQ(grid.value().size(), 6U);
  auto first = grid.value().candidate(0U);
  auto last = grid.value().candidate(5U);
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(last.ok());
  EXPECT_NEAR(first.value().approach_pose.position_m.z_m - first.value().pick_pose.position_m.z_m,
              0.05, 1e-12);
  EXPECT_NEAR(last.value().approach_pose.position_m.z_m - last.value().pick_pose.position_m.z_m,
              0.10, 1e-12);
}

TEST(PickCandidateGrid, VerticalPickPreservesObjectHeadingAndIgnoresRpyGrid) {
  auto value = config();
  value.force_vertical_pick = true;
  value.pick_offset_envelope.orientation_rpy_min_deg = {-90.0, -45.0, -30.0};
  value.pick_offset_envelope.orientation_rpy_max_deg = {90.0, 45.0, 30.0};
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  const Pose3DTO object_pose{{0.0, 0.0, 0.4}, yaw_quaternion(kPi / 3.0)};

  auto grid = PickCandidateGrid::Create(box_object(), object_pose, value);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_EQ(grid.value().size(), 1U);
  auto candidate = grid.value().candidate(0U);
  ASSERT_TRUE(candidate.ok()) << candidate.error().code;
  const auto& orientation = candidate.value().pick_pose.orientation;
  const auto rotate = [&](const std::array<double, 3U>& vector) {
    const double xx = orientation.x * orientation.x;
    const double yy = orientation.y * orientation.y;
    const double zz = orientation.z * orientation.z;
    const double xy = orientation.x * orientation.y;
    const double xz = orientation.x * orientation.z;
    const double yz = orientation.y * orientation.z;
    const double wx = orientation.w * orientation.x;
    const double wy = orientation.w * orientation.y;
    const double wz = orientation.w * orientation.z;
    return std::array<double, 3U>{(1.0 - 2.0 * (yy + zz)) * vector[0] +
                                      2.0 * (xy - wz) * vector[1] + 2.0 * (xz + wy) * vector[2],
                                  2.0 * (xy + wz) * vector[0] +
                                      (1.0 - 2.0 * (xx + zz)) * vector[1] +
                                      2.0 * (yz - wx) * vector[2],
                                  2.0 * (xz - wy) * vector[0] + 2.0 * (yz + wx) * vector[1] +
                                      (1.0 - 2.0 * (xx + yy)) * vector[2]};
  };
  const auto tool_x = rotate({1.0, 0.0, 0.0});
  const auto tool_z = rotate({0.0, 0.0, 1.0});
  EXPECT_NEAR(tool_x[0], std::cos(kPi / 3.0), 1e-12);
  EXPECT_NEAR(tool_x[1], std::sin(kPi / 3.0), 1e-12);
  EXPECT_NEAR(tool_x[2], 0.0, 1e-12);
  EXPECT_NEAR(tool_z[0], 0.0, 1e-12);
  EXPECT_NEAR(tool_z[1], 0.0, 1e-12);
  EXPECT_NEAR(tool_z[2], -1.0, 1e-12);
  EXPECT_EQ(candidate.value().approach_pose.orientation, candidate.value().pick_pose.orientation);
}

TEST(PickCandidateGrid, AppliesMinimumTcpHeightToEveryLinkedPose) {
  auto value = config();
  value.min_tcp_z_m = 0.8;
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};

  auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{{0.0, 0.0, 0.1}, {}}, value);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  auto candidate = grid.value().candidate(0U);
  ASSERT_TRUE(candidate.ok()) << candidate.error().code;
  EXPECT_TRUE(candidate.value().min_tcp_z_applied);
  EXPECT_DOUBLE_EQ(candidate.value().pick_pose.position_m.z_m, 0.8);
  EXPECT_DOUBLE_EQ(candidate.value().approach_pose.position_m.z_m, 0.85);
  EXPECT_DOUBLE_EQ(candidate.value().descend_path.waypoints.front().position_m.z_m, 0.85);
  EXPECT_DOUBLE_EQ(candidate.value().descend_path.waypoints.back().position_m.z_m, 0.8);
}

TEST(PickCandidateGrid, UsesTheDeclaredResolvedOrCandidateTcpOffsetBasis) {
  auto resolved = config();
  resolved.base_tool_orientation_rpy_deg = {0.0, 0.0, 0.0};
  resolved.pick_offset_envelope.position_min_m = {0.1, 0.0, 0.0};
  resolved.pick_offset_envelope.position_max_m = {0.1, 0.0, 0.0};
  resolved.approach_offset_envelope.position_min_m = {};
  resolved.approach_offset_envelope.position_max_m = {};
  resolved.pick_offset_basis.resolved_orientation_in_base = yaw_quaternion(kPi / 2.0);
  auto candidate_tcp = resolved;
  candidate_tcp.pick_offset_basis.use_candidate_tcp_orientation = true;

  auto resolved_grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, resolved);
  auto candidate_grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, candidate_tcp);

  ASSERT_TRUE(resolved_grid.ok()) << resolved_grid.error().code;
  ASSERT_TRUE(candidate_grid.ok()) << candidate_grid.error().code;
  auto resolved_pose = resolved_grid.value().candidate(0U);
  auto candidate_pose = candidate_grid.value().candidate(0U);
  ASSERT_TRUE(resolved_pose.ok());
  ASSERT_TRUE(candidate_pose.ok());
  EXPECT_NEAR(resolved_pose.value().pick_pose.position_m.x_m, 0.0, 1e-12);
  EXPECT_NEAR(resolved_pose.value().pick_pose.position_m.y_m, 0.1, 1e-12);
  EXPECT_NEAR(candidate_pose.value().pick_pose.position_m.x_m, 0.1, 1e-12);
  EXPECT_NEAR(candidate_pose.value().pick_pose.position_m.y_m, 0.0, 1e-12);
}

TEST(PickCandidateGrid, RejectsInvalidOrOversizedGridsBeforePlanning) {
  auto reversed = config();
  reversed.pick_offset_envelope.position_min_m = {1.0, 0.0, 0.0};
  reversed.pick_offset_envelope.position_max_m = {0.0, 0.0, 0.0};
  auto invalid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, reversed);
  ASSERT_FALSE(invalid.ok());
  EXPECT_TRUE(HasReason(invalid.error(), ErrorReason::pick_candidate_grid_axis_reversed));

  auto oversized = config();
  oversized.maximum_candidate_count = 100U;
  oversized.pick_offset_envelope.position_max_m = {0.1, 0.1, 0.0};
  oversized.approach_offset_envelope.position_min_m = {};
  oversized.approach_offset_envelope.position_max_m = {};
  auto rejected = PickCandidateGrid::Create(box_object(), Pose3DTO{}, oversized);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(HasReason(rejected.error(), ErrorReason::pick_candidate_count_exceeded));
}

// OD-469 P2-6: grasp set x symmetry x the offset grid.

[[nodiscard]] QuaternionDTO multiply(const QuaternionDTO& left, const QuaternionDTO& right) {
  return {left.w * right.x + left.x * right.w + left.y * right.z - left.z * right.y,
          left.w * right.y - left.x * right.z + left.y * right.w + left.z * right.x,
          left.w * right.z + left.x * right.y - left.y * right.x + left.z * right.w,
          left.w * right.w - left.x * right.x - left.y * right.y - left.z * right.z};
}

[[nodiscard]] std::array<double, 3U> rotate(const QuaternionDTO& q,
                                            const std::array<double, 3U>& v) {
  const auto r = multiply(multiply(q, QuaternionDTO{v[0], v[1], v[2], 0.0}),
                          QuaternionDTO{-q.x, -q.y, -q.z, q.w});
  return {r.x, r.y, r.z};
}

[[nodiscard]] QuaternionDTO axis_rotation(const std::array<double, 3U>& axis,
                                          const double radians) {
  const double s = std::sin(radians / 2.0);
  return {axis[0] * s, axis[1] * s, axis[2] * s, std::cos(radians / 2.0)};
}

void expect_direction(const std::array<double, 3U>& actual,
                      const std::array<double, 3U>& expected, const double tolerance = 1e-9) {
  EXPECT_NEAR(actual[0], expected[0], tolerance);
  EXPECT_NEAR(actual[1], expected[1], tolerance);
  EXPECT_NEAR(actual[2], expected[2], tolerance);
}

// A Giotto-marker-like part: x along the axis, a fingers grasp across the
// barrel from the part's +z side (TCP x along the part axis, TCP z = -part z).
[[nodiscard]] PartGraspModelDTO marker_model() {
  PartGraspModelDTO model;
  model.grasps.push_back({Pose3DTO{{0.0, 0.0, 0.0}, {1.0, 0.0, 0.0, 0.0}}, {0.0, 0.0, 1.0}});
  model.discrete_rotations.push_back({});
  model.continuous_axes.push_back({1.0, 0.0, 0.0});
  return model;
}

TEST(PickCandidateGrid, MissingGraspModelIsTheOneDefaultGraspOfTheBaseToolOrientation) {
  auto value = config();
  value.base_tool_orientation_rpy_deg = {180.0, 0.0, 30.0};
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.08};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.08};
  // The base tool orientation stays in the base frame: a turned and tilted
  // object changes neither the orientation nor the approach direction.
  const Pose3DTO object_pose{{0.3, -0.1, 0.05}, axis_rotation({0.6, 0.0, 0.8}, 1.0)};
  auto with_flag = value;
  with_flag.approach_offset_basis.use_grasp_approach_frame = true;

  auto grid = PickCandidateGrid::Create(box_object(), object_pose, value);
  auto flagged = PickCandidateGrid::Create(box_object(), object_pose, with_flag);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_TRUE(flagged.ok()) << flagged.error().code;
  ASSERT_EQ(grid.value().size(), 1U);
  ASSERT_EQ(flagged.value().size(), 1U);
  const auto candidate = grid.value().candidate(0U);
  const auto same = flagged.value().candidate(0U);
  ASSERT_TRUE(candidate.ok());
  ASSERT_TRUE(same.ok());
  EXPECT_EQ(candidate.value().pick_pose, same.value().pick_pose);
  EXPECT_EQ(candidate.value().approach_pose, same.value().approach_pose);
  const double s = std::sin(kPi / 12.0);
  const double c = std::cos(kPi / 12.0);
  // rpy (180, 0, 30) = yaw 30 deg x roll 180 deg.
  const auto expected = multiply(QuaternionDTO{0.0, 0.0, s, c}, QuaternionDTO{1.0, 0.0, 0.0, 0.0});
  EXPECT_NEAR(candidate.value().pick_pose.orientation.x, expected.x, 1e-12);
  EXPECT_NEAR(candidate.value().pick_pose.orientation.y, expected.y, 1e-12);
  EXPECT_NEAR(candidate.value().pick_pose.orientation.z, expected.z, 1e-12);
  EXPECT_NEAR(candidate.value().pick_pose.orientation.w, expected.w, 1e-12);
  EXPECT_NEAR(candidate.value().pick_pose.position_m.x_m, 0.3, 1e-12);
  EXPECT_NEAR(candidate.value().approach_pose.position_m.x_m, 0.3, 1e-12);
  EXPECT_NEAR(candidate.value().approach_pose.position_m.z_m -
                  candidate.value().pick_pose.position_m.z_m,
              0.08, 1e-12);
}

TEST(PickCandidateGrid, VerticalPlaneKeepsGraspStationAndTriesBothJawsAtEachAngle) {
  auto value = config();
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.08};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.08};
  value.approach_offset_basis.use_grasp_approach_frame = true;
  value.vertical_plane = VerticalPlaneDTO{true, 5.0, 5.0};
  auto model = marker_model();
  model.grasps.front().tcp_pose_in_part.position_m = {0.02, 0.0, 0.008};
  auto reverse = model.grasps.front();
  reverse.tcp_pose_in_part.orientation = {0.0, 1.0, 0.0, 0.0};
  model.grasps.push_back(reverse);
  const double slope = kPi / 6.0;
  const auto orientation = multiply(axis_rotation({0.0, 1.0, 0.0}, slope),
                                    axis_rotation({1.0, 0.0, 0.0}, 0.83));
  const Pose3DTO pose{{0.25, 0.0, 0.1}, orientation};
  auto grid = PickCandidateGrid::Create(box_object(), pose, value, {}, {}, &model);
  ASSERT_TRUE(grid.ok());
  ASSERT_EQ(grid.value().size(), 8U);
  for (std::size_t i = 0; i < 8U; ++i) {
    const auto candidate = grid.value().candidate(i);
    ASSERT_TRUE(candidate.ok());
    const auto& pick = candidate.value().pick_pose;
    const auto& back = candidate.value().approach_pose.position_m;
    const auto pitch = i / 2U == 1U ? 0.0 : slope;
    const auto roll = (i < 4U ? 0.0 : (i < 6U ? -5.0 : 5.0)) * kPi / 180.0;
    const std::array<double, 3U> down{-std::sin(pitch) * std::cos(roll), std::sin(roll),
                                      -std::cos(pitch) * std::cos(roll)};
    expect_direction(rotate(pick.orientation, {0.0, 0.0, 1.0}), down);
    EXPECT_NEAR(rotate(pick.orientation, {1.0, 0.0, 0.0})[0],
                (i % 2U ? -1.0 : 1.0) * std::cos(pitch), 1e-9);
    EXPECT_NEAR(back.x_m, 0.25 + 0.02 * std::cos(slope) - 0.088 * down[0], 1e-9);
    EXPECT_NEAR(back.y_m, -0.088 * down[1], 1e-9);
    EXPECT_NEAR(back.z_m, 0.1 - 0.02 * std::sin(slope) - 0.088 * down[2], 1e-9);
  }
}

TEST(PickCandidateGrid, VerticalPlaneBoundsAndUndefinedHeading) {
  auto model = marker_model();
  auto value = config();
  value.approach_offset_envelope.position_max_m = value.approach_offset_envelope.position_min_m;
  const auto make = [&](double limit, double step, double pitch = 0.0) {
    value.vertical_plane = VerticalPlaneDTO{true, limit, step};
    return PickCandidateGrid::Create(box_object(), {{}, axis_rotation({0.0, 1.0, 0.0}, pitch)},
                                     value, {}, {}, &model);
  };
  EXPECT_EQ(make(0, 5).value().size(), 1U);
  EXPECT_EQ(make(0, 5, 0.2).value().size(), 2U);
  EXPECT_EQ(make(10, 2).value().size(), 11U);
  EXPECT_EQ(make(10, 3).value().size(), 7U);
  EXPECT_EQ(make(180, 90).value().size(), 4U);
  EXPECT_TRUE(HasReason(make(10, 0).error(), ErrorReason::pick_candidate_grid_axis_invalid));
  EXPECT_TRUE(HasReason(make(181, 1).error(), ErrorReason::pick_candidate_grid_axis_invalid));
  EXPECT_TRUE(HasReason(make(10, 1e-12).error(), ErrorReason::pick_candidate_count_exceeded));
  EXPECT_TRUE(HasReason(make(5, 5, kPi / 2).error(), ErrorReason::pick_vertical_plane_axis_undefined));
  model.continuous_axes.clear();
  EXPECT_TRUE(HasReason(make(0, 5).error(), ErrorReason::pick_vertical_plane_axis_undefined));
}

TEST(PickCandidateGrid, ContinuousSymmetryStartsAtTheStraightDownGraspAndStepsTheRoll) {
  auto value = config();
  value.force_vertical_pick = true;
  value.pick_offset_envelope.orientation_rpy_min_deg = {-15.0, 0.0, 0.0};
  value.pick_offset_envelope.orientation_rpy_max_deg = {15.0, 0.0, 0.0};
  value.approach_offset_envelope.orientation_rpy_min_deg = {0.0, 0.0, -15.0};
  value.approach_offset_envelope.orientation_rpy_max_deg = {0.0, 0.0, 15.0};
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.08};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.08};
  value.approach_offset_basis.use_grasp_approach_frame = true;
  // A marker lying in the bin: yawed 50 deg and rolled 70 deg about its own
  // axis (the estimator's roll of a round part is arbitrary).
  const auto object_orientation =
      multiply(yaw_quaternion(50.0 * kPi / 180.0), axis_rotation({1.0, 0.0, 0.0}, 70.0 * kPi / 180.0));
  const Pose3DTO object_pose{{0.25, -0.05, 0.0075}, object_orientation};
  const auto model = marker_model();

  auto grid = PickCandidateGrid::Create(box_object(), object_pose, value, {}, {}, &model);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_EQ(grid.value().size(), 24U);  // 360 / 15 rolls x 1 grasp x 1 x 1 offsets.
  const auto first = grid.value().candidate(0U);
  ASSERT_TRUE(first.ok()) << first.error().code;
  const auto& pick = first.value().pick_pose;
  // Straight down, closing across the marker, TCP on the part axis.
  expect_direction(rotate(pick.orientation, {0.0, 0.0, 1.0}), {0.0, 0.0, -1.0});
  const auto axis = rotate(object_orientation, {1.0, 0.0, 0.0});
  const auto tool_x = rotate(pick.orientation, {1.0, 0.0, 0.0});
  EXPECT_NEAR(std::abs(tool_x[0] * axis[0] + tool_x[1] * axis[1] + tool_x[2] * axis[2]), 1.0, 1e-9);
  EXPECT_NEAR(pick.position_m.x_m, 0.25, 1e-12);
  EXPECT_NEAR(pick.position_m.y_m, -0.05, 1e-12);
  EXPECT_NEAR(pick.position_m.z_m, 0.0075, 1e-12);
  // The approach lies back along the grasp's approach direction: straight up.
  EXPECT_NEAR(first.value().approach_pose.position_m.x_m, 0.25, 1e-12);
  EXPECT_NEAR(first.value().approach_pose.position_m.z_m, 0.0875, 1e-12);
  EXPECT_EQ(first.value().approach_pose.orientation, pick.orientation);
  // The next grasps are 15 deg rolls about the marker axis, least tilted first.
  const auto second = grid.value().candidate(1U);
  const auto third = grid.value().candidate(2U);
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(third.ok());
  const auto down_angle = [](const Pose3DTO& pose) {
    const auto z = rotate(pose.orientation, {0.0, 0.0, 1.0});
    return std::acos(std::clamp(-z[2], -1.0, 1.0)) * 180.0 / kPi;
  };
  EXPECT_NEAR(down_angle(second.value().pick_pose), 15.0, 1e-6);
  EXPECT_NEAR(down_angle(third.value().pick_pose), 15.0, 1e-6);
  const auto last = grid.value().candidate(23U);
  ASSERT_TRUE(last.ok());
  EXPECT_NEAR(down_angle(last.value().pick_pose), 180.0, 1e-6);
  // A tilted grasp approaches along its own axis: approach - pick = 0.08 x
  // (-approach direction).
  const auto tilted = second.value();
  const auto back = rotate(tilted.pick_pose.orientation, {0.0, 0.0, -0.08});
  EXPECT_NEAR(tilted.approach_pose.position_m.x_m - tilted.pick_pose.position_m.x_m, back[0], 1e-12);
  EXPECT_NEAR(tilted.approach_pose.position_m.y_m - tilted.pick_pose.position_m.y_m, back[1], 1e-12);
  EXPECT_NEAR(tilted.approach_pose.position_m.z_m - tilted.pick_pose.position_m.z_m, back[2], 1e-12);
}

TEST(PickCandidateGrid, DiscreteSymmetryTimesGraspsIsGraspMajorOverTheOffsetGrid) {
  auto value = config();
  value.pick_offset_envelope.position_min_m = {0.0, 0.0, -0.01};
  value.pick_offset_envelope.position_max_m = {0.0, 0.0, 0.0};
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  // A bar with a half-turn symmetry about z; one grasp 3 cm along x, straight
  // down, and one from the side (approach along part +y), tilted 90 deg.
  PartGraspModelDTO model;
  model.grasps.push_back({Pose3DTO{{0.03, 0.0, 0.01}, {1.0, 0.0, 0.0, 0.0}}, {0.0, 0.0, 1.0}});
  model.grasps.push_back(
      {Pose3DTO{{0.0, -0.02, 0.0}, axis_rotation({1.0, 0.0, 0.0}, -kPi / 2.0)}, {0.0, 0.0, 1.0}});
  model.discrete_rotations = {QuaternionDTO{}, QuaternionDTO{0.0, 0.0, 1.0, 0.0}};
  const Pose3DTO object_pose{{0.5, 0.0, 0.1}, yaw_quaternion(kPi / 2.0)};

  auto grid = PickCandidateGrid::Create(box_object(), object_pose, value, {}, {}, &model);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_EQ(grid.value().size(), 8U);  // 2 grasps x 2 rotations x 2 pick x 1 approach.
  std::vector<PickPoseCandidateDTO> candidates;
  for (std::size_t index = 0U; index < grid.value().size(); ++index) {
    auto candidate = grid.value().candidate(index);
    ASSERT_TRUE(candidate.ok());
    EXPECT_EQ(candidate.value().candidate_index, index + 1U);
    candidates.push_back(candidate.value());
  }
  // Straight-down grasps first (grasp 0 under the identity, then under the
  // half turn), each over its two pick offsets; the side grasps last.
  EXPECT_NEAR(candidates[0].pick_pose.position_m.x_m, 0.5, 1e-12);
  EXPECT_NEAR(candidates[0].pick_pose.position_m.y_m, 0.03, 1e-12);
  EXPECT_NEAR(candidates[0].pick_pose.position_m.z_m, 0.10, 1e-12);
  EXPECT_NEAR(candidates[1].pick_pose.position_m.y_m, 0.03, 1e-12);
  EXPECT_NEAR(candidates[1].pick_pose.position_m.z_m, 0.11, 1e-12);
  EXPECT_NEAR(candidates[2].pick_pose.position_m.y_m, -0.03, 1e-12);
  EXPECT_NEAR(candidates[3].pick_pose.position_m.y_m, -0.03, 1e-12);
  for (std::size_t index = 0U; index < 4U; ++index) {
    expect_direction(rotate(candidates[index].pick_pose.orientation, {0.0, 0.0, 1.0}),
                     {0.0, 0.0, -1.0});
  }
  for (std::size_t index = 4U; index < 8U; ++index) {
    EXPECT_NEAR(rotate(candidates[index].pick_pose.orientation, {0.0, 0.0, 1.0})[2], 0.0, 1e-9);
  }
  // Pick offsets are in the base frame (no reference): the side grasp's
  // pick pose moves along base z, its approach (base frame, no flag) too.
  EXPECT_NEAR(candidates[5].pick_pose.position_m.z_m - candidates[4].pick_pose.position_m.z_m,
              0.01, 1e-12);
  EXPECT_NEAR(candidates[4].approach_pose.position_m.z_m - candidates[4].pick_pose.position_m.z_m,
              0.05, 1e-12);
}

TEST(PickCandidateGrid, AddsRotationOffsetsToTheGraspRollPitchYaw) {
  auto value = config();
  value.approach_offset_envelope.position_min_m = {};
  value.approach_offset_envelope.position_max_m = {};
  value.pick_offset_envelope.orientation_rpy_min_deg = {0.0, 0.0, 30.0};
  value.pick_offset_envelope.orientation_rpy_max_deg = {0.0, 0.0, 30.0};
  PartGraspModelDTO model;
  model.grasps.push_back({Pose3DTO{{}, {1.0, 0.0, 0.0, 0.0}}, {0.0, 0.0, 1.0}});
  model.discrete_rotations.push_back({});

  auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);

  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_EQ(grid.value().size(), 1U);
  const auto candidate = grid.value().candidate(0U);
  ASSERT_TRUE(candidate.ok());
  // Grasp rpy (180, 0, 0) + (0, 0, 30): the same rule as for the base tool
  // orientation.
  const auto expected = multiply(yaw_quaternion(kPi / 6.0), QuaternionDTO{1.0, 0.0, 0.0, 0.0});
  const auto& actual = candidate.value().pick_pose.orientation;
  const double sign = actual.x * expected.x + actual.y * expected.y + actual.z * expected.z +
                                  actual.w * expected.w <
                              0.0
                          ? -1.0
                          : 1.0;
  EXPECT_NEAR(sign * actual.x, expected.x, 1e-12);
  EXPECT_NEAR(sign * actual.y, expected.y, 1e-12);
  EXPECT_NEAR(sign * actual.z, expected.z, 1e-12);
  EXPECT_NEAR(sign * actual.w, expected.w, 1e-12);
}

TEST(PickCandidateGrid, NonzeroModelDirectionsAreIndependentOfMagnitude) {
  auto value = config();
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = value.approach_offset_envelope.position_min_m;
  value.approach_offset_basis.use_grasp_approach_frame = true;
  auto model = marker_model();
  model.continuous_axes.clear();
  model.grasps.front().tcp_pose_in_part.orientation.x = 1.0e-200;
  model.grasps.front().approach_direction = {0.0, 0.0, 1.0e-200};
  model.discrete_rotations.front().w = 1.0e200;
  const auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);
  ASSERT_TRUE(grid.ok()) << grid.error().code;
  const auto candidate = grid.value().candidate(0U);
  ASSERT_TRUE(candidate.ok());
  EXPECT_NEAR(candidate.value().approach_pose.position_m.z_m, 0.05, 1e-12);
  expect_direction(rotate(candidate.value().pick_pose.orientation, {0.0, 0.0, 1.0}),
                   {0.0, 0.0, -1.0});
}

TEST(PickCandidateGrid, AlmostUpwardApproachPreservesTheSmallHorizontalComponent) {
  auto value = config();
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.1};
  value.approach_offset_envelope.position_max_m = value.approach_offset_envelope.position_min_m;
  value.approach_offset_basis.use_grasp_approach_frame = true;
  auto model = marker_model();
  model.continuous_axes.clear();
  model.grasps.front().approach_direction = {1.0e-6, 0.0, -1.0};
  const auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);
  ASSERT_TRUE(grid.ok()) << grid.error().code;
  const auto candidate = grid.value().candidate(0U);
  ASSERT_TRUE(candidate.ok());
  EXPECT_NEAR(candidate.value().approach_pose.position_m.x_m, -1.0e-7, 1.0e-12);
  EXPECT_NEAR(candidate.value().approach_pose.position_m.z_m, -0.1, 1.0e-12);
}

TEST(PickCandidateGrid, BoundsGraspsTimesSymmetryTimesOffsetsByTheCandidateCount) {
  auto value = config();
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.06};  // 2 approach offsets.
  auto model = marker_model();
  model.grasps.push_back(model.grasps.front());  // 2 grasps x 24 rolls x 2 = 96.
  value.maximum_candidate_count = 96U;
  auto exact = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);
  ASSERT_TRUE(exact.ok()) << exact.error().code;
  EXPECT_EQ(exact.value().size(), 96U);

  value.maximum_candidate_count = 95U;
  auto over = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);
  ASSERT_FALSE(over.ok());
  EXPECT_TRUE(HasReason(over.error(), ErrorReason::pick_candidate_count_exceeded));

  // Per-axis rolls multiply, so another continuous axis overflows a
  // bound that still fits the original axis.
  model.continuous_axes.push_back({0.0, 1.0, 0.0});
  value.maximum_candidate_count = 96U;
  const auto two_axes = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);
  ASSERT_FALSE(two_axes.ok());
  EXPECT_TRUE(HasReason(two_axes.error(), ErrorReason::pick_candidate_count_exceeded));
  model.continuous_axes.pop_back();

  // A tiny roll step is refused before any grasp is built.
  value.maximum_candidate_count = 4096U;
  value.rotation_step_deg = 1.0e-6;
  auto tiny = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value, {}, {}, &model);
  ASSERT_FALSE(tiny.ok());
  EXPECT_TRUE(HasReason(tiny.error(), ErrorReason::pick_candidate_count_exceeded));
}

TEST(AddressedPickCandidatePlanner,
     ChainsExactStatesAndUsesContactOnlyForDescendAndAttachedRetreat) {
  auto predecessor = predecessor_projection();
  FakeMotionPreview motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickCandidatePlanner planner(motion, scene, projection);
  auto value = config();
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value);
  ASSERT_TRUE(grid.ok()) << grid.error().code;

  auto result = planner.Search(pick_request(std::move(grid.value()), std::move(predecessor)));

  ASSERT_TRUE(result.ok()) << result.error().code;
  ASSERT_TRUE(result.value().selected.has_value());
  EXPECT_EQ(result.value().attempted_candidate_count, 1U);
  ASSERT_EQ(motion.requests.size(), 3U);
  // Each leg keeps its own rules: only the descend carries the contact rule.
  EXPECT_TRUE(motion.requests[0].collision_rules.empty());
  ASSERT_EQ(motion.requests[1].collision_rules.size(), 1U);
  EXPECT_EQ(motion.requests[1].collision_rules.front().rule_id, "pick.contact");
  EXPECT_TRUE(motion.requests[2].collision_rules.empty());
  EXPECT_EQ(motion.start_states[0].positions_rad, std::vector<double>({0.0, 0.0}));
  EXPECT_EQ(motion.start_states[1].positions_rad, std::vector<double>({1.0, 1.0}));
  EXPECT_EQ(motion.start_states[2].positions_rad, std::vector<double>({2.0, 2.0}));
  EXPECT_EQ(motion.projection_bindings[0], motion.projection_bindings[1]);
  EXPECT_NE(motion.projection_bindings[1], motion.projection_bindings[2]);
  ASSERT_EQ(motion.expected_scene_revisions.size(), 3U);
  EXPECT_EQ(motion.expected_scene_revisions[2],
            motion.projection_bindings[2].projection_revision.scene_revision);
  EXPECT_EQ(scene.call_count, 1U);
  ASSERT_TRUE(scene.last_request.has_value());
  EXPECT_TRUE(scene.last_request->frame_resolution.has_value());
  EXPECT_EQ(projection.frame_call_count, 1U);
  EXPECT_EQ(projection.projection_call_count, 1U);
  ASSERT_TRUE(projection.last_frame_query.has_value());
  EXPECT_EQ(projection.last_frame_query->predicted_state.positions,
            testing::make_test_controlled_state(motion.requests[1].binding, {2.0, 2.0}).positions);
}

TEST(AddressedPickCandidatePlanner, StopsTheGridOnRoboPlanStartStateCollisionEvidence) {
  auto predecessor = predecessor_projection();
  FakeMotionPreview motion;
  motion.fail_first_with_start_collision = true;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickCandidatePlanner planner(motion, scene, projection);
  auto value = config();
  value.pick_offset_envelope.position_min_m = {-0.01, 0.0, 0.0};
  value.pick_offset_envelope.position_max_m = {0.01, 0.0, 0.0};
  value.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  value.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  auto grid = PickCandidateGrid::Create(box_object(), Pose3DTO{}, value);
  ASSERT_TRUE(grid.ok()) << grid.error().code;
  ASSERT_GT(grid.value().size(), 1U);

  auto result = planner.Search(pick_request(std::move(grid.value()), std::move(predecessor)));

  ASSERT_TRUE(result.ok()) << result.error().code;
  EXPECT_FALSE(result.value().selected.has_value());
  EXPECT_TRUE(result.value().stopped_on_invariant_failure);
  EXPECT_EQ(result.value().attempted_candidate_count, 1U);
  EXPECT_EQ(motion.requests.size(), 1U);
  EXPECT_EQ(scene.call_count, 0U);
  EXPECT_EQ(projection.frame_call_count, 0U);
  EXPECT_EQ(projection.projection_call_count, 0U);
}

TEST(AddressedPlacePlanner,
     KeepsTheObjectCarriedUntilDetachThenRetreatsAgainstTheDetachedSuccessor) {
  auto predecessor = carried_predecessor_projection();
  FakeMotionPreview motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPlacePlanner planner(motion, scene, projection);

  auto result = planner.Plan(place_request(std::move(predecessor)));

  ASSERT_TRUE(result.ok()) << result.error().code;
  ASSERT_TRUE(result.value().selected.has_value());
  ASSERT_EQ(motion.requests.size(), 3U);
  EXPECT_EQ(motion.start_states[0].positions_rad, std::vector<double>({0.0, 0.0}));
  EXPECT_EQ(motion.start_states[1].positions_rad, std::vector<double>({1.0, 1.0}));
  EXPECT_EQ(motion.start_states[2].positions_rad, std::vector<double>({2.0, 2.0}));
  EXPECT_EQ(motion.projection_bindings[0], motion.projection_bindings[1]);
  EXPECT_NE(motion.projection_bindings[1], motion.projection_bindings[2]);
  ASSERT_EQ(motion.expected_scene_revisions.size(), 3U);
  EXPECT_EQ(motion.expected_scene_revisions[2],
            motion.projection_bindings[2].projection_revision.scene_revision);
  EXPECT_EQ(scene.call_count, 1U);
  ASSERT_TRUE(scene.last_request.has_value());
  ASSERT_TRUE(scene.last_request->frame_resolution.has_value());
  const auto* detach =
      std::get_if<DetachCarriedObjectRequestDTO>(&scene.last_request->request.operation);
  ASSERT_NE(detach, nullptr);
  EXPECT_TRUE(std::holds_alternative<ComponentSceneFrameRefDTO>(detach->frame_ref));
  const Pose3DTO expected_release_pose{{0.0, 0.0, 0.2}, {}};
  EXPECT_EQ(detach->pose, expected_release_pose);
  EXPECT_EQ(projection.frame_call_count, 1U);
  EXPECT_EQ(projection.projection_call_count, 1U);
  ASSERT_TRUE(projection.last_frame_query.has_value());
  EXPECT_EQ(projection.last_frame_query->predicted_state.positions,
            testing::make_test_controlled_state(motion.requests[1].binding, {2.0, 2.0}).positions);
  EXPECT_TRUE(std::holds_alternative<PoseGoalDTO>(result.value().selected->approach_motion));
  EXPECT_TRUE(std::holds_alternative<CartesianPathDTO>(result.value().selected->descend_motion));
  EXPECT_TRUE(std::holds_alternative<CartesianPathDTO>(result.value().selected->retreat_motion));
}

TEST(AddressedPickPlacePlanningOwner,
     ResolvesPublicPickIntentWithoutCommittingOrDispatchingEffects) {
  auto predecessor = predecessor_projection();
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  auto synthesis = PickCandidateSynthesisIntentDTO{};
  synthesis.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  synthesis.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  auto approach = motion_operation("public.pick.approach", "approach", PoseGoalDTO{Pose3DTO{}});
  auto descend = motion_operation(
      "public.pick.descend", "descend", CartesianPathDTO{}, pick_contact_rules(),
      {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                        SceneResourceId("workpiece")}});
  auto retreat = motion_operation("public.pick.retreat", "retreat", CartesianPathDTO{});
  auto tool = tool_operation("public.pick.tool", 0.0);
  // Callers name no Scene revision; planning uses the latest Scene.
  for (auto* const operation : {&approach, &descend, &tool, &retreat}) {
    operation->expected_scene_revision = std::nullopt;
  }

  const PickSequencePlanningIntentDTO request{"public-pick-1",
                                              SceneResourceId("workpiece"),
                                              RuntimeObjectId("selected_object"),
                                              ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
                                              synthesis,
                                              std::move(approach),
                                              std::move(descend),
                                              std::move(tool),
                                              std::move(retreat)};
  auto result = owner.PlanPick(request);
  auto repeated = owner.PlanPick(request);

  ASSERT_TRUE(result.ok()) << result.error().code;
  ASSERT_TRUE(repeated.ok()) << repeated.error().code;
  EXPECT_EQ(result.value().status, PickPlacePlanningStatusDTO::kPlanned);
  EXPECT_EQ(repeated.value().status, PickPlacePlanningStatusDTO::kPlanned);
  ASSERT_TRUE(result.value().plan.has_value());
  ASSERT_TRUE(repeated.value().plan.has_value());
  EXPECT_EQ(result.value().attempted_candidate_count, 1U);
  EXPECT_EQ(motion.begin_count, 2U);
  EXPECT_EQ(scene.commit_count, 0U);
  EXPECT_EQ(scene.call_count, 2U);
  EXPECT_EQ(projection.retain_call_count, 2U);
  EXPECT_EQ(projection.release_call_count, 2U);
  EXPECT_EQ(projection.current_frame_call_count, 4U);
  EXPECT_EQ(result.value().plan->approach_motion, repeated.value().plan->approach_motion);
  EXPECT_EQ(result.value().plan->descend_motion, repeated.value().plan->descend_motion);
  EXPECT_EQ(result.value().plan->retreat_motion, repeated.value().plan->retreat_motion);
  EXPECT_EQ(result.value().plan->predecessor_projection_revision,
            repeated.value().plan->predecessor_projection_revision);
  EXPECT_EQ(result.value().plan->preview_successor_projection_revision,
            repeated.value().plan->preview_successor_projection_revision);
  EXPECT_EQ(result.value().plan->selected_object_id.value(), "workpiece");
  EXPECT_EQ(result.value().plan->kind, PickPlaceExecutionKindDTO::kPick);
  EXPECT_TRUE(std::holds_alternative<PoseGoalDTO>(result.value().plan->approach_motion));
  EXPECT_TRUE(std::holds_alternative<CartesianPathDTO>(result.value().plan->descend_motion));
  EXPECT_TRUE(std::holds_alternative<CartesianPathDTO>(result.value().plan->retreat_motion));

  auto missing = request;
  missing.sequence_id = "public-pick-missing";
  missing.selected_object_id = SceneResourceId("missing-workpiece");
  std::get<MotionParticipantIntentDTO>(missing.descend_operation.participants.front().payload)
      .runtime_object_bindings.front().scene_resource_id = missing.selected_object_id;
  const auto refused = owner.PlanPick(missing);
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::pick_selected_object_not_detached));
  const auto* details = DetailsOf<link::ErrorDetailsSceneObjectT>(refused.error());
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->scene_resource_id, "missing-workpiece");
}

TEST(AddressedPickPlacePlanningOwner, QualifiedSiblingTcpKeepsTheExplicitCarrierFrameAndOwner) {
  // The endpoint's portable alias and modeled TCP differ from the tool operation's
  // carrier alias/frame. Only the exact physical carrier component/target/model
  // may authorize attachment; the TCP is never substituted for that frame.
  for (int carrier_identity = 0; carrier_identity < 3; ++carrier_identity) {
    SCOPED_TRACE(carrier_identity);
    auto predecessor = predecessor_projection();
    FakeMotionPreviewOwner motion;
    motion.motion_binding = arm_runtime_binding();
    auto& arm = *motion.motion_binding;
    auto endpoint_bodies = arm.collision_rule_bodies;
    arm.motion_endpoint =
        RuntimeMotionEndpointBindingDTO{{ControllableComponentId("component:test"), CommandTargetId("target:test")},
                                        {{ControllableComponentId("component:test"), FrameRoleId("frame-role:fingertip")},
                                         ModelInstanceId("model:test"),
                                         ModelRevision("model-revision:test"),
                                         "fingertip"},
                                        std::move(endpoint_bodies),
                                        {CollisionBodyRoleId("collision-body-role:tool")}};
    arm.collision_rule_bodies.clear();
    motion.carrier_binding = carrier_runtime_binding();
    if (carrier_identity == 1)
      motion.carrier_binding->controllable_component_id =
          ControllableComponentId("other-component");
    if (carrier_identity == 2)
      motion.carrier_binding->command_target_id = CommandTargetId("other-target");
    FakeSceneCandidatePreview scene(predecessor);
    FakeSceneCandidateProjection projection(predecessor);
    AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
    const auto qualified = [&](OperationIntentDTO operation) {
      auto& payload = std::get<MotionParticipantIntentDTO>(operation.participants.front().payload);
      payload.tcp_endpoint = tcp_entry_of(*arm.motion_endpoint, arm.controllable_component_id);
      return operation;
    };
    const PickSequencePlanningIntentDTO request{
        "qualified-endpoint-pick",
        SceneResourceId("workpiece"),
        RuntimeObjectId("selected_object"),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
        PickCandidateSynthesisIntentDTO{},
        qualified(motion_operation("qualified.approach", "approach", PoseGoalDTO{Pose3DTO{}})),
        qualified(motion_operation(
            "qualified.descend", "descend", CartesianPathDTO{},
            pick_contact_rules(CollisionRuleActiveTcpContactBodiesSelection{}),
            {{RuntimeObjectId("selected_object"), SceneResourceId("workpiece")}})),
        tool_operation("qualified.tool", 0.0),
        qualified(motion_operation("qualified.retreat", "retreat", CartesianPathDTO{}))};
    const auto result = owner.PlanPick(request);
    if (carrier_identity != 0) {
      ASSERT_FALSE(result.ok());
      EXPECT_TRUE(HasReason(result.error(), ErrorReason::pick_carrier_touch_roles_unresolved));
      EXPECT_EQ(projection.retain_call_count, 1U);
      EXPECT_EQ(projection.release_call_count, 1U);
      EXPECT_FALSE(projection.retained_lease.has_value());
      EXPECT_EQ(scene.call_count, 0U);
    } else {
      ASSERT_TRUE(result.ok()) << result.error().code;
      EXPECT_EQ(result.value().status, PickPlacePlanningStatusDTO::kPlanned);
      ASSERT_TRUE(scene.last_request);
      const auto& attach =
          std::get<AttachCarriedObjectRequestDTO>(scene.last_request->request.operation);
      EXPECT_EQ(attach.controllable_component_id, ControllableComponentId("component:test"));
      EXPECT_EQ(attach.command_target_id, CommandTargetId("target:test"));
      EXPECT_EQ(attach.frame_role_id, request.carrier_frame.frame_id);
      EXPECT_NE(attach.frame_role_id, arm.motion_endpoint->frame.reference.frame_id);
      EXPECT_EQ(
          attach.touch_body_roles,
          (std::vector<CollisionBodyRoleId>{CollisionBodyRoleId("collision-body-role:tool")}));
      ASSERT_TRUE(scene.last_request->frame_resolution);
      const auto& frame = std::get<ResolvedComponentModelFrameDTO>(
          scene.last_request->frame_resolution->resolved_frame);
      EXPECT_EQ(frame.frame_role_id, request.carrier_frame.frame_id);
      EXPECT_EQ(frame.compiled_frame_name, "tcp");
    }
    EXPECT_EQ(scene.commit_count, 0U);
  }
}

TEST(AddressedPickPlacePlanningOwner, AcceptsNewerSameLineageProjectionBeyondCaptureFloorForPick) {
  auto predecessor = predecessor_projection();
  auto successor = successor_projection(predecessor);
  const auto capture_floor = predecessor.projection_binding.projection_revision;
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  ReplacingPlanningSceneSynchronizer synchronizer(scene, projection, successor, capture_floor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  auto synthesis = PickCandidateSynthesisIntentDTO{};
  synthesis.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  synthesis.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  auto approach =
      motion_operation("synchronized.pick.approach", "approach", PoseGoalDTO{Pose3DTO{}});
  auto descend = motion_operation(
      "synchronized.pick.descend", "descend", CartesianPathDTO{}, pick_contact_rules(),
      {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                        SceneResourceId("workpiece")}});
  auto tool = tool_operation("synchronized.pick.tool", 0.0);
  auto retreat = motion_operation("synchronized.pick.retreat", "retreat", CartesianPathDTO{});
  const PickSequencePlanningIntentDTO request{"synchronized-pick-1",
                                              SceneResourceId("workpiece"),
                                              RuntimeObjectId("selected_object"),
                                              ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
                                              synthesis,
                                              std::move(approach),
                                              std::move(descend),
                                              std::move(tool),
                                              std::move(retreat)};

  // OD-420 (A): the caller latches first, with no lock held.
  const auto latched = synchronizer.SynchronizeBeforePlanning();
  ASSERT_TRUE(latched.ok());
  const auto result = owner.PlanPick(request, {}, latched.value());

  ASSERT_TRUE(result.ok()) << result.error().code;
  ASSERT_TRUE(result.value().plan.has_value());
  EXPECT_EQ(synchronizer.call_count, 1U);
  const auto& planned = *result.value().plan;
  EXPECT_EQ(planned.predecessor_projection_revision,
            successor.projection_binding.projection_revision);
  EXPECT_EQ(planned.predecessor_projection_revision.scene_revision.revision_id,
            capture_floor.scene_revision.revision_id + 1U);
  ASSERT_TRUE(scene.last_request);
  EXPECT_EQ(scene.last_request->request.expected_projection_revision,
            successor.projection_binding.projection_revision);
  EXPECT_EQ(planned.preview_successor_projection_revision.scene_revision.revision_id,
            successor.projection_binding.projection_revision.scene_revision.revision_id + 1U);
  EXPECT_EQ(planned.preview_successor_projection_revision.scene_revision.content_hash,
            ContentDigest(kDigest4));
}

TEST(AddressedPickPlacePlanningOwner, PreservesPortableAndCandidateTcpOffsetReferenceSemantics) {
  auto predecessor = predecessor_projection();
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  auto synthesis = PickCandidateSynthesisIntentDTO{};
  synthesis.pick_offset_envelope.position_min_m = {0.02, 0.0, 0.0};
  synthesis.pick_offset_envelope.position_max_m = {0.02, 0.0, 0.0};
  synthesis.approach_offset_envelope.position_min_m = {0.05, 0.0, 0.0};
  synthesis.approach_offset_envelope.position_max_m = {0.05, 0.0, 0.0};
  synthesis.pick_offset_reference = ReferenceDTO(ReferenceDTO::Type::kSceneResource, "workpiece");
  synthesis.approach_offset_reference =
      ReferenceDTO(ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")});
  auto result = owner.PlanPick(PickSequencePlanningIntentDTO{
      "public-pick-reference", SceneResourceId("workpiece"), RuntimeObjectId("selected_object"),
      ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")}, synthesis,
      motion_operation("reference.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
      motion_operation("reference.descend", "descend", CartesianPathDTO{},
                       pick_contact_rules(),
                       {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                         SceneResourceId("workpiece")}}),
      tool_operation("reference.tool", 0.0),
      motion_operation("reference.retreat", "retreat", CartesianPathDTO{})});

  ASSERT_TRUE(result.ok()) << result.error().code;
  EXPECT_EQ(motion.reference_resolution_count, 1U);
  ASSERT_TRUE(result.value().last_attempted_pick_candidate.has_value());
  const auto& candidate = *result.value().last_attempted_pick_candidate;
  EXPECT_NEAR(candidate.pick_pose.position_m.x_m, 0.0, 1.0e-9);
  EXPECT_NEAR(candidate.pick_pose.position_m.y_m, 0.02, 1.0e-9);
  EXPECT_NEAR(candidate.pick_pose.position_m.z_m, 0.2, 1.0e-9);
  EXPECT_NEAR(candidate.approach_pose.position_m.x_m, 0.05, 1.0e-9);
  EXPECT_NEAR(candidate.approach_pose.position_m.y_m, 0.02, 1.0e-9);

  synthesis.pick_offset_reference = ReferenceDTO(ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")});
  synthesis.approach_offset_reference =
      ReferenceDTO(ProgramCollisionBodyReferenceDTO{ControllableComponentId("component:test"), CollisionBodyRoleId("body-role:wrist")});
  auto inverse_result = owner.PlanPick(PickSequencePlanningIntentDTO{
      "public-pick-reference-inverse", SceneResourceId("workpiece"),
      RuntimeObjectId("selected_object"), ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")}, synthesis,
      motion_operation("reference.inverse.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
      motion_operation("reference.inverse.descend", "descend", CartesianPathDTO{},
                       pick_contact_rules(),
                       {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                         SceneResourceId("workpiece")}}),
      tool_operation("reference.inverse.tool", 0.0),
      motion_operation("reference.inverse.retreat", "retreat", CartesianPathDTO{})});

  ASSERT_TRUE(inverse_result.ok()) << inverse_result.error().code;
  EXPECT_EQ(motion.reference_resolution_count, 2U);
  ASSERT_TRUE(inverse_result.value().last_attempted_pick_candidate.has_value());
  const auto& inverse_candidate = *inverse_result.value().last_attempted_pick_candidate;
  EXPECT_NEAR(inverse_candidate.pick_pose.position_m.x_m, 0.02, 1.0e-9);
  EXPECT_NEAR(inverse_candidate.pick_pose.position_m.y_m, 0.0, 1.0e-9);
  EXPECT_NEAR(inverse_candidate.approach_pose.position_m.x_m, 0.02, 1.0e-9);
  EXPECT_NEAR(inverse_candidate.approach_pose.position_m.y_m, 0.05, 1.0e-9);
}

// OD-469 P2-5, P2-6: a pick of an object in a perception component's
// observed set takes the grasp set of its workpiece mesh; any other object
// (another mesh, another component, not observed) keeps the one default grasp.
TEST(AddressedPickPlacePlanningOwner, PicksAnObservedPartWithItsMeshsGraspSet) {
  const auto plan = [](const std::optional<std::string>& member_of,
                       const std::uint32_t mesh_index) {
    auto predecessor = predecessor_projection();
    auto logical_scene = *predecessor.logical_scene;
    for (auto& object : logical_scene.objects) {
      if (object.scene_resource_id == SceneResourceId("workpiece") && member_of.has_value()) {
        object.observed_set = ObservedSetMembershipDTO{ControllableComponentId(*member_of)};
        object.observed_set->mesh_index = mesh_index;
      }
    }
    predecessor.logical_scene =
        std::make_shared<const LogicalSceneSnapshotDTO>(std::move(logical_scene));
    FakeMotionPreviewOwner motion;
    FakeSceneCandidatePreview scene(predecessor);
    FakeSceneCandidateProjection projection(predecessor);
    PartGraspModelDTO model;
    model.grasps.push_back({Pose3DTO{{0.0, 0.0, 0.05}, {1.0, 0.0, 0.0, 0.0}}, {0.0, 0.0, 1.0}});
    model.discrete_rotations.push_back({});
    AddressedPickPlacePlanningOwner owner(
        motion, scene, scene, projection,
        {PerceptionGraspModelDTO{ControllableComponentId("bin_camera"), 1U, std::move(model)}});
    auto synthesis = PickCandidateSynthesisIntentDTO{};
    synthesis.base_tool_orientation_rpy_deg = {180.0, 0.0, 90.0};
    synthesis.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
    synthesis.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
    auto result = owner.PlanPick(PickSequencePlanningIntentDTO{
        "public-pick-grasp-set", SceneResourceId("workpiece"), RuntimeObjectId("selected_object"),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"),
                                 FrameRoleId("frame-role:tcp")},
        synthesis, motion_operation("grasp.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
        motion_operation("grasp.descend", "descend", CartesianPathDTO{}, pick_contact_rules(),
                         {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                           SceneResourceId("workpiece")}}),
        tool_operation("grasp.tool", 0.0),
        motion_operation("grasp.retreat", "retreat", CartesianPathDTO{})});
    EXPECT_TRUE(result.ok()) << (result.ok() ? "" : result.error().code);
    return result.ok() && result.value().last_attempted_pick_candidate.has_value()
               ? std::optional(*result.value().last_attempted_pick_candidate)
               : std::nullopt;
  };

  const auto observed = plan("bin_camera", 1U);
  ASSERT_TRUE(observed.has_value());
  EXPECT_NEAR(observed->pick_pose.position_m.z_m, 0.05, 1.0e-9);
  // The grasp's orientation in the part frame (a half turn about x).
  expect_direction(rotate(observed->pick_pose.orientation, {1.0, 0.0, 0.0}), {1.0, 0.0, 0.0});
  expect_direction(rotate(observed->pick_pose.orientation, {0.0, 0.0, 1.0}), {0.0, 0.0, -1.0});
  EXPECT_NEAR(observed->approach_pose.position_m.z_m, 0.10, 1.0e-9);

  for (const auto& [member_of, mesh_index] :
       {std::pair{std::optional<std::string>{}, 1U},
        std::pair{std::optional<std::string>("other"), 1U},
        std::pair{std::optional<std::string>("bin_camera"), 0U}}) {
    const auto plain = plan(member_of, mesh_index);
    ASSERT_TRUE(plain.has_value());
    // The default grasp: the box top (0.4 / 2) and the base tool orientation.
    EXPECT_NEAR(plain->pick_pose.position_m.z_m, 0.2, 1.0e-9);
    expect_direction(rotate(plain->pick_pose.orientation, {1.0, 0.0, 0.0}), {0.0, 1.0, 0.0});
  }
}

// C-P7 (G7): an offset whose reference is the move's TCP entry keeps the
// candidate TCP's orientation also when the entry belongs to a tool mounted on
// the arm (before: only the arm's own component matched, so a tool TCP
// reference was resolved like any frame and took the start orientation). A
// different entry of the same tool is an ordinary reference.
TEST(AddressedPickPlacePlanningOwner, OffsetReferenceEqualToAToolTcpEntryUsesTheCandidateTcp) {
  auto predecessor = predecessor_projection();
  FakeMotionPreviewOwner motion;
  motion.motion_binding = arm_runtime_binding();
  auto& arm = *motion.motion_binding;
  auto endpoint_bodies = arm.collision_rule_bodies;
  arm.motion_endpoint =
      RuntimeMotionEndpointBindingDTO{{ControllableComponentId("component:test"), CommandTargetId("target:test")},
                                      {{ControllableComponentId("component:test"), FrameRoleId("frame-role:fingertip")},
                                       ModelInstanceId("model:test"),
                                       ModelRevision("model-revision:test"),
                                       "fingertip"},
                                      std::move(endpoint_bodies),
                                      {CollisionBodyRoleId("collision-body-role:tool")}};
  arm.collision_rule_bodies.clear();
  motion.carrier_binding = carrier_runtime_binding();
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  const auto qualified = [&](OperationIntentDTO operation) {
    auto& payload = std::get<MotionParticipantIntentDTO>(operation.participants.front().payload);
    payload.tcp_endpoint = tcp_entry_of(*arm.motion_endpoint, arm.controllable_component_id);
    return operation;
  };
  const auto request = [&](const std::string& id, PickCandidateSynthesisIntentDTO synthesis) {
    return PickSequencePlanningIntentDTO{
        id,
        SceneResourceId("workpiece"),
        RuntimeObjectId("selected_object"),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
        std::move(synthesis),
        qualified(motion_operation(id + ".approach", "approach", PoseGoalDTO{Pose3DTO{}})),
        qualified(motion_operation(
            id + ".descend", "descend", CartesianPathDTO{},
            pick_contact_rules(CollisionRuleActiveTcpContactBodiesSelection{}),
            {{RuntimeObjectId("selected_object"), SceneResourceId("workpiece")}})),
        tool_operation(id + ".tool", 0.0),
        qualified(motion_operation(id + ".retreat", "retreat", CartesianPathDTO{}))};
  };
  // The exact endpoint frame uses candidate TCP orientation. Another frame
  // on the same component is resolved independently.
  auto synthesis = PickCandidateSynthesisIntentDTO{};
  synthesis.pick_offset_reference = ReferenceDTO(ProgramFrameReferenceDTO{
      ControllableComponentId("component:test"), FrameRoleId("frame-role:fingertip")});
  const auto candidate = owner.PlanPick(request("tool-entry-offset", synthesis));
  ASSERT_TRUE(candidate.ok()) << candidate.error().code;
  EXPECT_EQ(motion.reference_resolution_count, 0U);

  synthesis.pick_offset_reference = ReferenceDTO(ProgramFrameReferenceDTO{
      ControllableComponentId("component:test"), FrameRoleId("frame-role:base")});
  const auto other_entry = owner.PlanPick(request("other-entry-offset", synthesis));
  ASSERT_TRUE(other_entry.ok()) << other_entry.error().code;
  EXPECT_EQ(motion.reference_resolution_count, 1U);
}

TEST(AddressedPickPlacePlanningOwner, AcceptsAnyFrameOffsetReferenceAndNamesAnUnboundObject) {
  auto predecessor = predecessor_projection();
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  const auto request = [](const std::string& id, PickCandidateSynthesisIntentDTO synthesis) {
    return PickSequencePlanningIntentDTO{
        id, SceneResourceId("workpiece"), RuntimeObjectId("selected_object"),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")}, std::move(synthesis),
        motion_operation(id + ".approach", "approach", PoseGoalDTO{Pose3DTO{}}),
        motion_operation(id + ".descend", "descend", CartesianPathDTO{},
                         pick_contact_rules(),
                         {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                           SceneResourceId("workpiece")}}),
        tool_operation(id + ".tool", 0.0),
        motion_operation(id + ".retreat", "retreat", CartesianPathDTO{})};
  };

  // The cell frame and another robot's frame are ordinary offset references:
  // both reach the one reference resolution like motion references.
  auto synthesis = PickCandidateSynthesisIntentDTO{};
  synthesis.pick_offset_reference = ReferenceDTO(ReferenceDTO::Type::kCellFrame, "");
  synthesis.approach_offset_reference =
      ReferenceDTO(ProgramFrameReferenceDTO{ControllableComponentId("observer.component"),
                                            FrameRoleId("frame-role:tcp")});
  const auto accepted = owner.PlanPick(request("any-frame-offsets", synthesis));
  ASSERT_TRUE(accepted.ok()) << accepted.error().code;
  EXPECT_EQ(motion.reference_resolution_count, 1U);

  // A runtime object other than the selected one is refused by name.
  synthesis.pick_offset_reference =
      ReferenceDTO(ReferenceDTO::Type::kRuntimeObject, "other_object");
  synthesis.approach_offset_reference.reset();
  const auto unbound = owner.PlanPick(request("unbound-offset-object", synthesis));
  ASSERT_FALSE(unbound.ok());
  EXPECT_EQ(unbound.error().code, "missing_reference");
  EXPECT_TRUE(HasReason(unbound.error(), ErrorReason::pick_offset_runtime_object_unbound));
  const auto* unbound_reference = DetailsOf<link::ErrorDetailsStateMismatchT>(unbound.error());
  ASSERT_NE(unbound_reference, nullptr);
  EXPECT_EQ(unbound_reference->reference_type, "runtime_object");
  EXPECT_EQ(unbound_reference->reference_id, "other_object");
  EXPECT_EQ(motion.reference_resolution_count, 1U);
}

TEST(AddressedPickPlacePlanningOwner, NamesAnUnresolvedCarrierFrameWithTheToolTargetRole) {
  const auto expect_carrier_named = [](const ErrorDTO& error, const ErrorReason reason) {
    EXPECT_EQ(error.code, "missing_reference");
    EXPECT_TRUE(HasReason(error, reason));
    const auto* reference = DetailsOf<link::ErrorDetailsStateMismatchT>(error);
    ASSERT_NE(reference, nullptr);
    EXPECT_EQ(reference->reference_type, "frame_role");
    EXPECT_EQ(reference->reference_id, "frame-role:absent");
    EXPECT_EQ(reference->component_id, "component:test");
    EXPECT_EQ(reference->command_target_id, "target:test");
  };
  {
    auto predecessor = predecessor_projection();
    FakeMotionPreviewOwner motion;
    FakeSceneCandidatePreview scene(predecessor);
    FakeSceneCandidateProjection projection(predecessor);
    AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
    const auto pick = owner.PlanPick(PickSequencePlanningIntentDTO{
        "absent-carrier-pick", SceneResourceId("workpiece"), RuntimeObjectId("selected_object"),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:absent")}, PickCandidateSynthesisIntentDTO{},
        motion_operation("absent-carrier-pick.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
        motion_operation("absent-carrier-pick.descend", "descend", CartesianPathDTO{},
                         pick_contact_rules(),
                         {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                           SceneResourceId("workpiece")}}),
        tool_operation("absent-carrier-pick.tool", 0.0),
        motion_operation("absent-carrier-pick.retreat", "retreat", CartesianPathDTO{})});
    ASSERT_FALSE(pick.ok());
    expect_carrier_named(pick.error(), ErrorReason::pick_carrier_frame_unresolved);
  }
  {
    auto predecessor = carried_predecessor_projection();
    FakeMotionPreviewOwner motion;
    FakeSceneCandidatePreview scene(predecessor);
    FakeSceneCandidateProjection projection(predecessor);
    AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
    const auto place = owner.PlanPlace(PlaceSequencePlanningIntentDTO{
        "absent-carrier-place", SceneResourceId("workpiece"), ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:absent")},
        motion_operation("absent-carrier-place.approach", "place.approach",
                         PoseGoalDTO{Pose3DTO{{0.0, 0.0, 0.3}, {}}}),
        motion_operation(
            "absent-carrier-place.descend", "place.descend",
            CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.3}, {}}, Pose3DTO{{0.0, 0.0, 0.2}, {}}}}),
        tool_operation("absent-carrier-place.tool", 0.04),
        motion_operation(
            "absent-carrier-place.retreat", "place.retreat",
            CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.2}, {}}, Pose3DTO{{0.0, 0.0, 0.3}, {}}}})});
    ASSERT_FALSE(place.ok());
    expect_carrier_named(place.error(), ErrorReason::place_carrier_frame_unresolved);
  }
}

TEST(AddressedPickPlacePlanningOwner, HeldRetreatUsesOnlyTheTcpPadsNamedBySceneContact) {
  for (const bool contact : {false, true}) {
    SCOPED_TRACE(contact);
    auto predecessor = predecessor_projection();
    FakeMotionPreviewOwner motion;
    motion.motion_binding = arm_runtime_binding();
    auto& arm = *motion.motion_binding;
    arm.motion_endpoint->contact_body_bindings = arm.collision_rule_bodies;
    const CollisionBodyRoleId pad("collision-body-role:tool");
    arm.motion_endpoint->contact_body_role_ids = {pad};
    motion.carrier_binding = carrier_runtime_binding();
    auto& carrier = *motion.carrier_binding;
    carrier.resources = {
        {ResourceRoleId("drive"), ResourceId("drive"), "drive", "tool_drive", CoordinateKind::kLinear}};
    // The carrier also owns a rigid jaw. The TCP does not name it.
    auto jaw = carrier.collision_body_bindings.front();
    jaw.reference.collision_body_id = CollisionBodyRoleId("collision-body-role:jaw");
    carrier.collision_body_bindings.insert(carrier.collision_body_bindings.begin(), jaw);
    auto close = tool_operation("held.tool", 0.0);
    std::get<CapabilityCommandIntentDTO>(close.participants.front().payload)
        .command_value.part_held = PartHeldRangeDTO{0.011, 0.017, 0.012};
    std::vector<CollisionRuleDTO> rules;
    if (contact) {
      rules = pick_contact_rules(CollisionRuleActiveTcpContactBodiesSelection{});
      rules.front().b = {CollisionRuleSceneObjectsSelection{}};
    }
    FakeSceneCandidatePreview scene(predecessor);
    FakeSceneCandidateProjection projection(predecessor);
    AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
    const auto result = owner.PlanPick(PickSequencePlanningIntentDTO{
        "held", SceneResourceId("workpiece"), RuntimeObjectId(""),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"),
                                 FrameRoleId("frame-role:tcp")},
        PickCandidateSynthesisIntentDTO{},
        motion_operation("held.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
        motion_operation("held.descend", "descend", CartesianPathDTO{}, std::move(rules)),
        std::move(close), motion_operation("held.retreat", "retreat", CartesianPathDTO{})});
    ASSERT_TRUE(result.ok()) << result.error().code;
    ASSERT_TRUE(scene.last_request);
    const auto& attach = std::get<AttachCarriedObjectRequestDTO>(scene.last_request->request.operation);
    EXPECT_EQ(attach.scene_resource_id, SceneResourceId("workpiece"));
    std::vector<CollisionBodyRoleId> allowed;
    if (contact) allowed.push_back(pad);
    EXPECT_EQ(attach.touch_body_roles, allowed);
    ASSERT_EQ(motion.openings.size(), 3U);
    ASSERT_TRUE(motion.openings.back());
    EXPECT_DOUBLE_EQ(motion.openings.back()->position_si, 0.012);
  }
}

TEST(AddressedPickPlacePlanningOwner, TakesTouchBodiesOnlyFromDescendContactRules) {
  struct Planned {
    Result<PickPlacePlanningResultDTO> result;
    std::vector<CollisionBodyRoleId> touch_body_roles;
  };
  const auto plan = [](const std::string& id, std::vector<CollisionRuleDTO> descend_rules,
                       const bool tcp_contact_bodies) {
    auto predecessor = predecessor_projection();
    FakeMotionPreviewOwner motion;
    motion.motion_binding = arm_runtime_binding();
    if (tcp_contact_bodies) {
      auto& arm = *motion.motion_binding;
      arm.motion_endpoint->contact_body_bindings = arm.collision_rule_bodies;
      arm.motion_endpoint->contact_body_role_ids = {
          CollisionBodyRoleId("collision-body-role:tool")};
    }
    FakeSceneCandidatePreview scene(predecessor);
    FakeSceneCandidateProjection projection(predecessor);
    AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
    auto result = owner.PlanPick(PickSequencePlanningIntentDTO{
        id, SceneResourceId("workpiece"), RuntimeObjectId(""),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")}, PickCandidateSynthesisIntentDTO{},
        motion_operation(id + ".approach", "approach", PoseGoalDTO{Pose3DTO{}}),
        motion_operation(id + ".descend", "descend", CartesianPathDTO{}, std::move(descend_rules)),
        tool_operation(id + ".tool", 0.0),
        motion_operation(id + ".retreat", "retreat", CartesianPathDTO{})});
    std::vector<CollisionBodyRoleId> roles;
    if (scene.last_request.has_value()) {
      if (const auto* attach = std::get_if<AttachCarriedObjectRequestDTO>(
              &scene.last_request->request.operation)) {
        roles = attach->touch_body_roles;
      }
    }
    return Planned{std::move(result), std::move(roles)};
  };
  const std::vector<CollisionBodyRoleId> tool{CollisionBodyRoleId("collision-body-role:tool")};

  // A descend contact rule names the body that touches the picked object.
  const auto ruled = plan("ruled-pick", pick_contact_rules(), false);
  ASSERT_TRUE(ruled.result.ok()) << ruled.result.error().code;
  EXPECT_EQ(ruled.touch_body_roles, tool);

  // Without a descend contact rule the pick plans with no touch body, also
  // when the TCP has contact bodies.
  const auto unruled = plan("unruled-pick", {}, true);
  ASSERT_TRUE(unruled.result.ok()) << unruled.result.error().code;
  EXPECT_TRUE(unruled.touch_body_roles.empty());

  // A rule about another object names no touch body for this pick.
  const auto other_object = plan(
      "other-object-pick",
      pick_contact_rules(CollisionRuleCollisionBodySelection{
                             {ControllableComponentId("component:test"),
                              CollisionBodyRoleId("collision-body-role:tool")}},
                         "other_object"),
      false);
  ASSERT_TRUE(other_object.result.ok()) << other_object.result.error().code;
  EXPECT_TRUE(other_object.touch_body_roles.empty());

  // A release rule on the descend is not a contact allowance.
  auto release = pick_contact_rules();
  release.front().value = CollisionReleaseRule{};
  const auto released = plan("release-pick", std::move(release), false);
  ASSERT_TRUE(released.result.ok()) << released.result.error().code;
  EXPECT_TRUE(released.touch_body_roles.empty());

  // A body the carrier binding does not hold is refused.
  const auto stale = plan(
      "stale-body-pick",
      pick_contact_rules(CollisionRuleCollisionBodySelection{
          {ControllableComponentId("component:test"), CollisionBodyRoleId("body-role:absent")}}),
      false);
  ASSERT_FALSE(stale.result.ok());
  EXPECT_TRUE(HasReason(stale.result.error(), ErrorReason::pick_touch_body_binding_stale));
}

TEST(AddressedPickPlacePlanningOwner, FailedPlanningRetainsOneBoundedLinkedMotionDiagnostic) {
  auto predecessor = predecessor_projection();
  FakeMotionPreviewOwner motion;
  motion.fail_first_with_start_collision = true;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  auto synthesis = PickCandidateSynthesisIntentDTO{};
  synthesis.approach_offset_envelope.position_min_m = {0.0, 0.0, 0.05};
  synthesis.approach_offset_envelope.position_max_m = {0.0, 0.0, 0.05};
  auto result = owner.PlanPick(PickSequencePlanningIntentDTO{
      "public-pick-failed", SceneResourceId("workpiece"), RuntimeObjectId("selected_object"),
      ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")}, synthesis,
      motion_operation("failed.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
      motion_operation("failed.descend", "descend", CartesianPathDTO{},
                       pick_contact_rules(),
                       {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                         SceneResourceId("workpiece")}}),
      tool_operation("failed.tool", 0.0),
      motion_operation("failed.retreat", "retreat", CartesianPathDTO{})});

  ASSERT_TRUE(result.ok()) << result.error().code;
  EXPECT_EQ(result.value().status, PickPlacePlanningStatusDTO::kNoFeasibleCandidate);
  EXPECT_FALSE(result.value().plan.has_value());
  ASSERT_TRUE(result.value().last_attempted_pick_candidate.has_value());
  const auto& candidate = *result.value().last_attempted_pick_candidate;
  ASSERT_EQ(candidate.descend_path.waypoints.size(), 2U);
  ASSERT_EQ(candidate.retreat_path.waypoints.size(), 2U);
  EXPECT_EQ(candidate.descend_path.waypoints.front(), candidate.approach_pose);
  EXPECT_EQ(candidate.descend_path.waypoints.back(), candidate.pick_pose);
  EXPECT_EQ(candidate.retreat_path.waypoints.front(), candidate.pick_pose);
  EXPECT_EQ(candidate.retreat_path.waypoints.back(), candidate.retreat_pose);
  ASSERT_EQ(result.value().reports.size(), 1U);
  ASSERT_EQ(result.value().reports.front().stages.size(), 1U);
  EXPECT_FALSE(result.value().reports.front().stages.front().succeeded);
}

TEST(AddressedPickPlacePlanningOwner, RejectsInvalidOrCancelledPickBeforeRetainingAProjection) {
  auto predecessor = predecessor_projection();
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  const auto make_intent = [&]() {
    return PickSequencePlanningIntentDTO{
        "public-pick-2",
        SceneResourceId("workpiece"),
        RuntimeObjectId("selected_object"),
        ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
        {},
        motion_operation("public.pick2.approach", "approach", PoseGoalDTO{Pose3DTO{}}),
        motion_operation("public.pick2.descend", "descend", CartesianPathDTO{},
                         pick_contact_rules(),
                         {RuntimeObjectReferenceBindingDTO{RuntimeObjectId("selected_object"),
                                                           SceneResourceId("workpiece")}}),
        tool_operation("public.pick2.tool", 0.0),
        motion_operation("public.pick2.retreat", "retreat", CartesianPathDTO{})};
  };
  auto oversized = make_intent();
  oversized.sequence_id = std::string(kMaxPickPlaceSequenceIdBytes + 1U, 'x');
  auto oversized_result = owner.PlanPick(std::move(oversized));
  ASSERT_FALSE(oversized_result.ok());
  EXPECT_TRUE(HasReason(oversized_result.error(), ErrorReason::pick_place_public_intent_invalid));
  EXPECT_EQ(motion.begin_count, 0U);
  EXPECT_EQ(projection.retain_call_count, 0U);

  std::stop_source cancellation;
  cancellation.request_stop();
  auto cancelled = owner.PlanPick(make_intent(), cancellation.get_token());
  ASSERT_FALSE(cancelled.ok());
  EXPECT_TRUE(HasReason(cancelled.error(), ErrorReason::pick_planning_cancelled));
  EXPECT_EQ(motion.begin_count, 0U);
  EXPECT_EQ(projection.retain_call_count, 0U);
}

TEST(AddressedPickPlacePlanningOwner, ResolvesThePublicInversePlaceWithoutCommittingEffects) {
  auto predecessor = carried_predecessor_projection();
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  auto approach = motion_operation("public.place.approach", "place.approach",
                                   PoseGoalDTO{Pose3DTO{{0.0, 0.0, 0.3}, {}}});
  auto descend = motion_operation(
      "public.place.descend", "place.descend",
      CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.3}, {}}, Pose3DTO{{0.0, 0.0, 0.2}, {}}}});
  auto retreat = motion_operation(
      "public.place.retreat", "place.retreat",
      CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.2}, {}}, Pose3DTO{{0.0, 0.0, 0.3}, {}}}});

  const PlaceSequencePlanningIntentDTO request{
      "public-place-1", SceneResourceId("workpiece"), ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
      std::move(approach), std::move(descend), tool_operation("public.place.tool", 0.04),
      std::move(retreat)};
  motion.carrier_binding = carrier_runtime_binding();
  motion.carrier_binding->resources = {
      {ResourceRoleId("drive"), ResourceId("drive"), "drive", "tool_drive", CoordinateKind::kLinear}};
  auto result = owner.PlanPlace(request);

  ASSERT_TRUE(result.ok()) << result.error().code;
  ASSERT_EQ(motion.openings.size(), 3U);
  EXPECT_FALSE(motion.openings[0]);
  EXPECT_FALSE(motion.openings[1]);
  ASSERT_TRUE(motion.openings[2]);
  EXPECT_EQ(motion.openings[2]->compiled_joint_name, "tool_drive");
  EXPECT_DOUBLE_EQ(motion.openings[2]->position_si, 0.04);
  EXPECT_EQ(result.value().status, PickPlacePlanningStatusDTO::kPlanned);
  ASSERT_TRUE(result.value().plan.has_value());
  EXPECT_EQ(scene.commit_count, 0U);
  EXPECT_EQ(projection.retain_call_count, 1U);
  EXPECT_EQ(projection.release_call_count, 1U);
  EXPECT_EQ(result.value().plan->kind, PickPlaceExecutionKindDTO::kPlace);
  EXPECT_EQ(result.value().plan->selected_object_id.value(), "workpiece");
  EXPECT_TRUE(std::holds_alternative<PoseGoalDTO>(result.value().plan->approach_motion));
  EXPECT_TRUE(std::holds_alternative<CartesianPathDTO>(result.value().plan->descend_motion));
  EXPECT_TRUE(std::holds_alternative<CartesianPathDTO>(result.value().plan->retreat_motion));

  // Same model-backed finger, but a pneumatic command supplies no position.
  motion.pneumatic_tool = true;
  for (const bool joint : {true, false}) {
    if (!joint) motion.carrier_binding->resources.front().source_joint_name.reset();
    motion.openings.clear();
    auto release = request;
    release.sequence_id = joint ? "pneumatic-joint" : "pneumatic-valve";
    const auto placed = owner.PlanPlace(release);
    ASSERT_TRUE(placed.ok()) << placed.error().code;
    ASSERT_TRUE(placed.value().plan.has_value());
    ASSERT_EQ(motion.openings.size(), 3U);
    for (const auto& opening : motion.openings) EXPECT_FALSE(opening);
  }

  auto missing = request;
  missing.sequence_id = "public-place-missing";
  missing.selected_object_id = SceneResourceId("missing-workpiece");
  const auto refused = owner.PlanPlace(missing);
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::place_selected_attachment_unresolved));
  const auto* details = DetailsOf<link::ErrorDetailsSceneObjectT>(refused.error());
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->scene_resource_id, "missing-workpiece");
}

TEST(AddressedPickPlacePlanningOwner, AcceptsNewerSameLineageProjectionBeyondCaptureFloorForPlace) {
  auto predecessor = carried_predecessor_projection();
  auto successor = successor_projection(predecessor);
  const auto capture_floor = predecessor.projection_binding.projection_revision;
  FakeMotionPreviewOwner motion;
  FakeSceneCandidatePreview scene(predecessor);
  FakeSceneCandidateProjection projection(predecessor);
  ReplacingPlanningSceneSynchronizer synchronizer(scene, projection, successor, capture_floor);
  AddressedPickPlacePlanningOwner owner(motion, scene, scene, projection);
  auto approach = motion_operation("floor.place.approach", "place.approach",
                                  PoseGoalDTO{Pose3DTO{{0.0, 0.0, 0.3}, {}}});
  auto descend = motion_operation(
      "floor.place.descend", "place.descend",
      CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.3}, {}}, Pose3DTO{{0.0, 0.0, 0.2}, {}}}});
  auto retreat = motion_operation(
      "floor.place.retreat", "place.retreat",
      CartesianPathDTO{.waypoints = {Pose3DTO{{0.0, 0.0, 0.2}, {}}, Pose3DTO{{0.0, 0.0, 0.3}, {}}}});

  // OD-420 (A): the caller latches first, with no lock held.
  const auto latched = synchronizer.SynchronizeBeforePlanning();
  ASSERT_TRUE(latched.ok());
  const auto result = owner.PlanPlace(PlaceSequencePlanningIntentDTO{
      "floor-place-1", SceneResourceId("workpiece"), ProgramFrameReferenceDTO{ControllableComponentId("component:test"), FrameRoleId("frame-role:tcp")},
      std::move(approach), std::move(descend), tool_operation("floor.place.tool", 0.04),
      std::move(retreat)}, {}, latched.value());

  ASSERT_TRUE(result.ok()) << result.error().code;
  ASSERT_TRUE(result.value().plan.has_value());
  EXPECT_EQ(result.value().status, PickPlacePlanningStatusDTO::kPlanned);
  EXPECT_EQ(synchronizer.call_count, 1U);
  const auto& planned = *result.value().plan;
  EXPECT_EQ(planned.kind, PickPlaceExecutionKindDTO::kPlace);
  EXPECT_EQ(planned.predecessor_projection_revision,
            successor.projection_binding.projection_revision);
  EXPECT_EQ(planned.predecessor_projection_revision.scene_revision.revision_id,
            capture_floor.scene_revision.revision_id + 1U);
  ASSERT_TRUE(scene.last_request);
  EXPECT_EQ(scene.last_request->request.expected_projection_revision,
            successor.projection_binding.projection_revision);
  EXPECT_EQ(planned.preview_successor_projection_revision.scene_revision.revision_id,
            successor.projection_binding.projection_revision.scene_revision.revision_id + 1U);
  EXPECT_EQ(scene.commit_count, 0U);
  EXPECT_EQ(projection.retain_call_count, 1U);
  EXPECT_EQ(projection.release_call_count, 1U);
}

TEST(VerticalReference, KeepsOriginAndSlopeOrLevelsBeforeSignedRoll) {
  using A = VerticalAlignmentDTO;
  const Pose3DTO pose{{0.1, -0.2, 0.3}, {0., std::sin(0.3), 0., std::cos(0.3)}};
  const auto slope = align_vertical_reference(pose, {A::Axis::kX, A::Mode::kSlopeMatched});
  ASSERT_TRUE(slope.ok());
  EXPECT_NEAR(slope.value().orientation.y, std::sin(0.3), 1e-12);
  for (const double roll : {-5., 0., 5.}) {
    const auto level = align_vertical_reference(pose, {A::Axis::kX, A::Mode::kStraightDown, roll});
    ASSERT_TRUE(level.ok());
    EXPECT_EQ(level.value().position_m, pose.position_m);
    EXPECT_NEAR(level.value().orientation.x, std::sin(roll * kPi / 360.), 1e-12);
    EXPECT_NEAR(level.value().orientation.y, 0., 1e-12);
    EXPECT_NEAR(level.value().orientation.z, 0., 1e-12);
    EXPECT_NEAR(level.value().orientation.w, std::cos(roll * kPi / 360.), 1e-12);
  }
  const Pose3DTO upright{{}, {std::sqrt(0.5), 0., 0., std::sqrt(0.5)}};
  const auto refused = align_vertical_reference(upright, {A::Axis::kY, A::Mode::kSlopeMatched});
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::motion_reference_axis_upright));
}

}  // namespace
}  // namespace manyforge::core
