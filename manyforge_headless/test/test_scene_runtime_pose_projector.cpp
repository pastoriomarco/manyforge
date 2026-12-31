#include "manyforge_headless/scene_runtime_pose_projector.hpp"

#include <manyforge_core/types/carried_object_lost.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless {
namespace {

namespace content_identity = manyforge::content_identity;
namespace core = manyforge::core;

using content_identity::CanonicalValue;

std::string Digest(const char value) {
  return "sha256:" + std::string(64U, value);
}

core::ProjectionRevisionDTO Projection(const std::uint64_t revision = 1U) {
  return {
      core::RetainedBundleId(Digest('a')),
      core::GraphRevision(Digest('b')),
      core::SceneRevision{
          core::SceneId(Digest('c')),
          revision,
          core::ContentDigest(content_identity::sha256_digest(
              "scene-" + std::to_string(revision))),
      },
  };
}

core::CapabilityProviderBindingDTO Provider(const core::CellId &cell_id) {
  return {
      core::CapabilityProviderBindingId("cell.logical-scene.pose"),
      core::CapabilityProviderBindingRevision(Digest('d')),
      core::CapabilityId("scene.edit.update_pose"),
      core::CapabilityDefinitionRevision(Digest('e')),
      core::CapabilityScope::kCellGlobal,
      core::CellGlobalCapabilityProviderTargetDTO{cell_id},
      core::ProviderInstanceId("cell.logical_scene"),
      core::ProviderManifestId("manyforge.provider.logical_scene"),
      core::ProviderManifestRevision(Digest('f')),
      {},
  };
}

CanonicalValue PosePayload(const double x = 0.25,
                           const double quaternion_w = 1.0,
                           const std::int64_t source_stamp_ns = 1250000000,
                           const double quaternion_z = 0.0) {
  return CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.ros_pose_observation.v2")},
      {"kind", CanonicalValue("simulation_entity_pose")},
      {"pose", CanonicalValue(CanonicalValue::Object{
                   {"frame_id", CanonicalValue("universe")},
                   {"frame_kind", CanonicalValue("cell_frame")},
                   {"orientation_xyzw", CanonicalValue(CanonicalValue::Array{
                                            CanonicalValue(0.0),
                                            CanonicalValue(0.0),
                                            CanonicalValue(quaternion_z),
                                            CanonicalValue(quaternion_w),
                                        })},
                   {"position_m", CanonicalValue(CanonicalValue::Array{
                                      CanonicalValue(x),
                                      CanonicalValue(-0.5),
                                      CanonicalValue(0.75),
                                  })},
                   {"source_stamp_ns", content_identity::nonnegative_int64_value(source_stamp_ns)},
               })},
      {"source", CanonicalValue(CanonicalValue::Object{
                     {"entity", CanonicalValue("/box")},
                 })},
  });
}

PoseSourceObservation
Observation(const CanonicalValue &payload = PosePayload()) {
  return {
      {"isaac.observer", "box", "continuous_unattached"},
      "source-epoch.1",
      1U,
      2U,
      100,
      1000,
      PoseSourceQuality::kGood,
      true,
      payload,
  };
}

core::RequestKey Key(const std::uint64_t sequence) {
  return core::RequestKey::Make(
      core::RequestKeyClass::kInternal, 0U,
      static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), sequence);
}

// The Manager's key counter, from 1, as the daemon injects it.
SceneRuntimeRequestKeyMinter Keys() {
  return [next = std::uint64_t{0U}]() mutable { return Key(++next); };
}

class FakeSceneAuthority final : public core::ISceneAuthority {
public:
  core::SceneCommitResultDTO
  Commit(const core::SceneTransactionRequestDTO &request) override {
    ++commit_count;
    last_request = request;
    if (failure.has_value()) {
      return {
          request.request_context.request_key,
          core::RequestReplayStatusDTO::kAcceptedNew,
          false,
          failure,
          std::nullopt,
          std::nullopt,
          core::SceneProjectionCommitStatusDTO::kRejectedRollbackProven,
          std::nullopt,
      };
    }
    if (const auto *detach =
            std::get_if<core::DetachCarriedObjectRequestDTO>(&request.operation)) {
      if (detach_refusals > 0U) {
        --detach_refusals;
        return {request.request_context.request_key,
                core::RequestReplayStatusDTO::kAcceptedNew, false,
                core::MakeError("scene_object_state_conflict"),
                std::nullopt, std::nullopt,
                core::SceneProjectionCommitStatusDTO::kRejectedRollbackProven,
                std::nullopt};
      }
      // Detach at the given cell pose.
      detached_at = detach->pose;
      state.attached = false;
      state.carried_object_attachment_id.reset();
      pose = detach->pose;
      projection = Projection(projection.scene_revision.revision_id + 1U);
      return {request.request_context.request_key,
              core::RequestReplayStatusDTO::kAcceptedNew, true, std::nullopt,
              static_cast<std::uint64_t>(commit_count), projection,
              core::SceneProjectionCommitStatusDTO::kCommitted,
              core::SceneUpdateStatusDTO::kGeometryChanged};
    }
    const auto &update =
        std::get<core::UpdateObjectPoseRequestDTO>(request.operation);
    pose = update.pose;
    state.provider_evidence = update.provider_evidence;
    projection = Projection(projection.scene_revision.revision_id + 1U);
    return {
        request.request_context.request_key,
        core::RequestReplayStatusDTO::kAcceptedNew,
        true,
        std::nullopt,
        static_cast<std::uint64_t>(commit_count),
        projection,
        core::SceneProjectionCommitStatusDTO::kCommitted,
        core::SceneUpdateStatusDTO::kGeometryChanged,
    };
  }

  core::ProjectionRevisionDTO CurrentProjectionRevision() const override {
    return projection;
  }

  std::shared_ptr<const core::LogicalSceneSnapshotDTO>
  LogicalSnapshot() const override {
    return snapshot;
  }

  std::vector<core::SceneObjectSnapshotDTO> GetSceneObjects() const override {
    return {};
  }

  core::SceneObjectStateDTO GetObjectState(
      const core::SceneResourceId &scene_resource_id) const override {
    auto result = state;
    result.scene_resource_id = scene_resource_id;
    return result;
  }

  core::Result<core::Pose3DTO>
  GetObjectPose(const core::SceneResourceId &) const override {
    if (!state.exists) {
      return core::Result<core::Pose3DTO>::Err(
          core::MakeError("object_not_found"));
    }
    return core::Result<core::Pose3DTO>::Ok(pose);
  }

  core::ProjectionRevisionDTO projection{Projection()};
  core::SceneObjectStateDTO state{core::SceneResourceId("box"), true, false,
                                  std::nullopt, std::nullopt};
  core::Pose3DTO pose{};
  std::shared_ptr<const core::LogicalSceneSnapshotDTO> snapshot;
  std::optional<core::ErrorDTO> failure;
  std::optional<core::SceneTransactionRequestDTO> last_request;
  std::optional<core::Pose3DTO> detached_at;
  std::size_t commit_count{};
  std::size_t detach_refusals{};
};

PoseSourceObservation Newer(PoseSourceObservation observation,
                            const std::uint64_t sequence) {
  const auto budget = observation.expires_at_ns - observation.observed_at_ns;
  observation.source_sequence = sequence;
  observation.observed_at_ns += 250;
  observation.expires_at_ns = observation.observed_at_ns + budget;
  return observation;
}

core::Result<SceneRuntimePoseApplicationResult>
ApplyTo(SceneRuntimePoseProjector &projector, const FakeSceneAuthority &scene,
        const std::vector<core::CapabilityProviderBindingDTO> &providers,
        const PoseSourceObservation &observation,
        const std::optional<SceneRuntimePoseApplicationResult> &prior =
            std::nullopt) {
  return projector.Apply(providers, scene.projection.retained_bundle_id,
                         scene.projection.graph_revision, observation, prior);
}

TEST(SceneRuntimePoseProjector,
     CommitsProviderIdentityEvidenceAndRecognizesReplay) {
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  SceneRuntimePoseProjector projector(scene, cell_id, Keys());
  const std::vector providers{Provider(cell_id)};
  const auto observation = Observation();

  const auto committed =
      projector.Apply(providers, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, observation);

  ASSERT_TRUE(committed.ok()) << core::ErrorJson(committed.error());
  ASSERT_TRUE(committed.value().valid());
  EXPECT_EQ(committed.value().status,
            SceneRuntimePoseApplicationStatus::kCommitted);
  EXPECT_EQ(scene.commit_count, 1U);
  ASSERT_TRUE(scene.last_request.has_value());
  EXPECT_EQ(scene.last_request->request_context.source_label,
            "scene_runtime_pose_source");
  // A Manager class 1 key from the injected minter (contract 1.4).
  EXPECT_EQ(scene.last_request->request_context.request_key, Key(1U));
  EXPECT_EQ(committed.value().scene_request_key, Key(1U));
  const auto &update =
      std::get<core::UpdateObjectPoseRequestDTO>(scene.last_request->operation);
  EXPECT_EQ(update.scene_resource_id.value(), "box");
  EXPECT_EQ(update.expected_attached, false);
  const auto *frame =
      std::get_if<core::CellSceneFrameRefDTO>(&update.frame_ref);
  ASSERT_NE(frame, nullptr);
  EXPECT_EQ(frame->cell_id, cell_id);
  EXPECT_DOUBLE_EQ(update.pose.position_m.x_m, 0.25);
  EXPECT_DOUBLE_EQ(update.pose.position_m.y_m, -0.5);
  EXPECT_DOUBLE_EQ(update.pose.position_m.z_m, 0.75);
  ASSERT_TRUE(update.provider_evidence.has_value());
  EXPECT_EQ(update.provider_evidence->provider_instance_id.value(),
            "cell.logical_scene");
  EXPECT_EQ(update.provider_evidence->provider_manifest_id.value(),
            "manyforge.provider.logical_scene");
  EXPECT_TRUE(content_identity::is_sha256_digest(
      update.provider_evidence->provider_source_epoch));

  // A replay of the committed observation is an unchanged same-origin sample.
  const auto replay =
      projector.Apply(providers, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, observation);
  ASSERT_TRUE(replay.ok()) << core::ErrorJson(replay.error());
  EXPECT_EQ(replay.value().status,
            SceneRuntimePoseApplicationStatus::kUnchanged);
  EXPECT_EQ(scene.commit_count, 1U);
}

TEST(SceneRuntimePoseProjector, LongServicePoseEvidenceRemainsIdempotent) {
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  SceneRuntimePoseProjector projector(scene, cell_id, Keys());
  const std::vector providers{Provider(cell_id)};
  constexpr std::int64_t years31 = 31LL * 366 * 86400 * 1000000000;
  auto observation = Observation(PosePayload(0.25, 1.0, years31 - 1));
  observation.observed_at_ns = years31;
  observation.expires_at_ns = observation.observed_at_ns + 900;
  const auto applied = projector.Apply(providers, scene.projection.retained_bundle_id,
                                        scene.projection.graph_revision, observation);
  ASSERT_TRUE(applied.ok()) << core::ErrorJson(applied.error());
  ASSERT_TRUE(scene.last_request.has_value());
  const auto &update = std::get<core::UpdateObjectPoseRequestDTO>(scene.last_request->operation);
  ASSERT_TRUE(update.provider_evidence.has_value());
  const auto replay = projector.Apply(providers, scene.projection.retained_bundle_id,
                                       scene.projection.graph_revision, observation);
  ASSERT_TRUE(replay.ok()) << core::ErrorJson(replay.error());
  EXPECT_EQ(scene.commit_count, 1U);
}

TEST(SceneRuntimePoseProjector, SkipsAttachedObjectsWithoutChangingScene) {
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  scene.state.attached = true;
  scene.state.carried_object_attachment_id =
      core::CarriedObjectAttachmentId("attachment.1");
  SceneRuntimePoseProjector projector(scene, cell_id, Keys());
  const std::vector providers{Provider(cell_id)};

  const auto result =
      projector.Apply(providers, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, Observation());

  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(result.value().status,
            SceneRuntimePoseApplicationStatus::kSkippedAttached);
  EXPECT_EQ(scene.commit_count, 0U);
}

TEST(SceneRuntimePoseProjector, UnchangedSameOriginSampleDoesNotCommit) {
  for (const auto *policy : {"continuous_unattached", "continuous",
                             "before_planning", "between_nodes"}) {
    const core::CellId cell_id("cell.1");
    FakeSceneAuthority scene;
    SceneRuntimePoseProjector projector(scene, cell_id, Keys());
    const std::vector providers{Provider(cell_id)};
    const auto apply = [&](const PoseSourceObservation &observation) {
      return projector.Apply(providers, scene.projection.retained_bundle_id,
                             scene.projection.graph_revision, observation,
                             std::nullopt, policy);
    };
    ASSERT_TRUE(apply(Observation()).ok());
    ASSERT_EQ(scene.commit_count, 1U);
    const auto committed_projection = scene.projection;

    // A newer same-origin sample of the bit-identical pose; its source
    // timestamp differs and is irrelevant.
    const auto newer =
        Newer(Observation(PosePayload(0.25, 1.0, 1500000000)), 3U);
    const auto unchanged = apply(newer);
    ASSERT_TRUE(unchanged.ok()) << core::ErrorJson(unchanged.error());
    ASSERT_TRUE(unchanged.value().valid());
    EXPECT_EQ(unchanged.value().status,
              SceneRuntimePoseApplicationStatus::kUnchanged);
    EXPECT_EQ(ToString(unchanged.value().status), "unchanged");
    EXPECT_EQ(unchanged.value().projection_revision, committed_projection);
    EXPECT_FALSE(unchanged.value().update_status.has_value());
    EXPECT_EQ(scene.commit_count, 1U);
    EXPECT_EQ(scene.projection, committed_projection);
    EXPECT_TRUE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
        unchanged.value().status));
  }
}

TEST(SceneRuntimePoseProjector, ContinuousUpdatesAttachedPoseThroughAuthority) {
  for (const auto *policy : {"continuous", "between_nodes"}) {
    const core::CellId cell_id("cell.1");
    FakeSceneAuthority scene;
    scene.state.attached = true;
    SceneRuntimePoseProjector projector(scene, cell_id, Keys());
    const std::vector providers{Provider(cell_id)};
    const auto result = projector.Apply(
        providers, scene.projection.retained_bundle_id,
        scene.projection.graph_revision, Observation(), std::nullopt, policy);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    EXPECT_EQ(result.value().status,
              SceneRuntimePoseApplicationStatus::kCommitted);
    ASSERT_EQ(scene.commit_count, 1U);
    const auto &update = std::get<core::UpdateObjectPoseRequestDTO>(
        scene.last_request->operation);
    EXPECT_FALSE(update.expected_attached.has_value());
    EXPECT_DOUBLE_EQ(update.pose.position_m.x_m, 0.25);
    const auto replay = projector.Apply(
        providers, scene.projection.retained_bundle_id,
        scene.projection.graph_revision, Observation(), result.value(), policy);
    ASSERT_TRUE(replay.ok()) << core::ErrorJson(replay.error());
    EXPECT_EQ(replay.value().status,
              SceneRuntimePoseApplicationStatus::kAlreadyApplied);
    EXPECT_EQ(scene.commit_count, 1U);
    // A cell-frame update of an attached object has no unchanged shortcut.
    const auto newer = projector.Apply(
        providers, scene.projection.retained_bundle_id,
        scene.projection.graph_revision, Newer(Observation(), 3U),
        std::nullopt, policy);
    ASSERT_TRUE(newer.ok()) << core::ErrorJson(newer.error());
    EXPECT_EQ(newer.value().status,
              SceneRuntimePoseApplicationStatus::kCommitted);
    EXPECT_EQ(scene.commit_count, 2U);
  }
}

TEST(SceneRuntimePoseProjector,
     RejectsMissingObjectsMalformedPayloadAndProviderAmbiguity) {
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  SceneRuntimePoseProjector projector(scene, cell_id, Keys());
  const std::vector providers{Provider(cell_id)};

  scene.state.exists = false;
  const auto missing =
      projector.Apply(providers, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, Observation());
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, "scene_runtime_pose_object_missing");

  scene.state.exists = true;
  const auto malformed = projector.Apply(
      providers, scene.projection.retained_bundle_id,
      scene.projection.graph_revision, Observation(PosePayload(0.25, 0.5)));
  ASSERT_FALSE(malformed.ok());
  EXPECT_EQ(malformed.error().code, "scene_runtime_pose_payload_invalid");

  const std::vector<core::CapabilityProviderBindingDTO> absent;
  const auto no_provider =
      projector.Apply(absent, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, Observation());
  ASSERT_FALSE(no_provider.ok());
  EXPECT_EQ(no_provider.error().code, "scene_runtime_pose_provider_invalid");

  const std::vector duplicate{Provider(cell_id), Provider(cell_id)};
  const auto ambiguous =
      projector.Apply(duplicate, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, Observation());
  ASSERT_FALSE(ambiguous.ok());
  EXPECT_EQ(ambiguous.error().code, "scene_runtime_pose_provider_invalid");
}

TEST(SceneRuntimePoseProjector, FailsClosedOnSceneOwnerRejection) {
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  SceneRuntimePoseProjector projector(scene, cell_id, Keys());
  const std::vector providers{Provider(cell_id)};
  const auto observation = Observation();
  const auto initial =
      projector.Apply(providers, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, observation);
  ASSERT_TRUE(initial.ok());

  scene.state.provider_evidence.reset();
  scene.failure = core::MakeError("native_projection_failed");
  auto next = observation;
  next.source_sequence = 4U;
  const auto failed =
      projector.Apply(providers, scene.projection.retained_bundle_id,
                      scene.projection.graph_revision, next);
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "scene_runtime_pose_commit_failed");
  EXPECT_EQ(core::DetailsOf<link::ErrorDetailsScenePoseT>(failed.error())
                ->scene_error_code,
            "native_projection_failed");
}

TEST(SceneRuntimePoseProjector, PlanningEvidenceRuleIsStatusSensitive) {
  EXPECT_TRUE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kCommitted));
  EXPECT_TRUE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kAlreadyApplied));
  EXPECT_TRUE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kUnchanged));
  EXPECT_FALSE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kNotRequested));
  EXPECT_FALSE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kDeferredBeforePlanning));
  EXPECT_FALSE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kBuffered));
  EXPECT_FALSE(SceneRuntimePoseApplicationRetainsPlanningEvidence(
      SceneRuntimePoseApplicationStatus::kSkippedAttached));
}

TEST(SceneRuntimePoseProjector, CommitsChangedPoseOrOtherOrigin) {
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  SceneRuntimePoseProjector projector(scene, cell_id, Keys());
  const std::vector providers{Provider(cell_id)};
  ASSERT_TRUE(ApplyTo(projector, scene, providers, Observation()).ok());

  const auto moved = ApplyTo(projector, scene, providers,
                             Newer(Observation(PosePayload(0.5)), 3U));
  ASSERT_TRUE(moved.ok()) << core::ErrorJson(moved.error());
  EXPECT_EQ(moved.value().status,
            SceneRuntimePoseApplicationStatus::kCommitted);
  EXPECT_EQ(scene.commit_count, 2U);
  EXPECT_DOUBLE_EQ(scene.pose.position_m.x_m, 0.5);

  // No deadband: the smallest representable change commits.
  const auto nudged =
      ApplyTo(projector, scene, providers,
              Newer(Observation(PosePayload(std::nextafter(0.5, 1.0))), 4U));
  ASSERT_TRUE(nudged.ok()) << core::ErrorJson(nudged.error());
  EXPECT_EQ(nudged.value().status,
            SceneRuntimePoseApplicationStatus::kCommitted);
  EXPECT_EQ(scene.commit_count, 3U);

  // A different provider origin with the identical pose commits.
  auto other_epoch =
      Newer(Observation(PosePayload(std::nextafter(0.5, 1.0))), 5U);
  other_epoch.source_epoch = "source-epoch.2";
  const auto origin = ApplyTo(projector, scene, providers, other_epoch);
  ASSERT_TRUE(origin.ok()) << core::ErrorJson(origin.error());
  EXPECT_EQ(origin.value().status,
            SceneRuntimePoseApplicationStatus::kCommitted);
  EXPECT_EQ(scene.commit_count, 4U);
}

const core::ComponentSceneFrameRefDTO kCarrier{
    core::ControllableComponentId("robot"), core::ModelInstanceId("robot.model"),
    core::FrameRoleId("gripper_tcp")};

void AttachInSnapshot(FakeSceneAuthority &scene,
                      const core::Pose3DTO &pose_in_carrier = {},
                      const std::optional<core::GraspLostResponseDTO>
                          &response = std::nullopt) {
  scene.state.attached = true;
  scene.state.carried_object_attachment_id =
      core::CarriedObjectAttachmentId("attachment.1");
  scene.snapshot = std::make_shared<core::LogicalSceneSnapshotDTO>(
      core::LogicalSceneSnapshotDTO{
          scene.projection.scene_revision,
          core::CellId("cell.1"),
          1U,
          1U,
          1U,
          {},
          {},
          {core::CarriedObjectAttachmentDTO{
              core::CarriedObjectAttachmentId("attachment.1"),
              core::CarriedObjectAttachmentRevision(Digest('9')),
              core::SceneResourceId("box"), kCarrier.controllable_component_id,
              core::CommandTargetId("arm"), kCarrier, pose_in_carrier, {},
              response}},
      });
}

// A grasp-lost Stop names the holder and every component it is
// mounted on, in the Stop selector's id order. On lite6 + lite_gripper a loss
// at the gripper also stops the arm (before: the gripper alone, so an arm
// move was not stopped: kAlreadyTerminalNoEffect).
TEST(SceneRuntimePoseProjector, CarrierStopScopesTheHolderAndEverythingItIsMountedOn) {
  // The graph DTOs hold strong ids without default constructors.
  const auto component = [](const char *id) {
    return core::ControllableComponentDTO{core::ControllableComponentId(id),
                                          core::ComponentTypeId("type"),
                                          core::ComponentTypeRevision("1"),
                                          {},
                                          {},
                                          std::nullopt,
                                          std::nullopt};
  };
  const auto mount = [](const char *id, const char *parent, const char *child) {
    return core::ComponentAttachmentEdgeDTO{
        core::ComponentAttachmentId(id),
        core::ComponentAttachmentRevision("1"),
        {core::ControllableComponentId(parent), core::AttachmentInterfaceId("flange")},
        {core::ControllableComponentId(child), core::AttachmentInterfaceId("mount")},
        {},
        false};
  };
  core::CellGraphDTO graph{"manyforge.cell_graph.v2",
                           core::GraphRevision("graph-1"),
                           core::CellId("cell"),
                           {},
                           {},
                           {component("lite6_robot"), component("lite_gripper"),
                            component("ur5_robot")},
                           {},
                           {},
                           {mount("lite6_flange", "lite6_robot", "lite_gripper")}};
  using Ids = std::vector<core::ControllableComponentId>;
  EXPECT_EQ(SceneRuntimeCarrierStopComponents(graph, core::ControllableComponentId("lite_gripper")),
            (Ids{core::ControllableComponentId("lite6_robot"),
                 core::ControllableComponentId("lite_gripper")}));
  // A holder mounted on nothing (a fixed gripper, or the arm itself) stops alone.
  EXPECT_EQ(SceneRuntimeCarrierStopComponents(graph, core::ControllableComponentId("ur5_robot")),
            (Ids{core::ControllableComponentId("ur5_robot")}));
  EXPECT_EQ(SceneRuntimeCarrierStopComponents(graph, core::ControllableComponentId("lite6_robot")),
            (Ids{core::ControllableComponentId("lite6_robot")}));
  // A chained mount stops the whole chain.
  graph.controllable_components.push_back(component("a_nozzle"));
  graph.component_attachments.push_back(mount("gripper_tip", "lite_gripper", "a_nozzle"));
  EXPECT_EQ(SceneRuntimeCarrierStopComponents(graph, core::ControllableComponentId("a_nozzle")),
            (Ids{core::ControllableComponentId("a_nozzle"),
                 core::ControllableComponentId("lite6_robot"),
                 core::ControllableComponentId("lite_gripper")}));
}

struct StopRecorder final {
  std::vector<SceneRuntimeCarriedObjectLoss> requests;
  std::vector<std::size_t> commits_before;
  std::optional<core::ErrorDTO> not_sent;
  SceneRuntimeCarrierStopRequester Requester(const FakeSceneAuthority &scene) {
    return [this, &scene](const SceneRuntimeCarriedObjectLoss &loss) {
      requests.push_back(loss);
      commits_before.push_back(scene.commit_count);
      return not_sent;
    };
  }
};

struct SignalRecorder final {
  std::vector<SceneRuntimeCarriedObjectLoss> published;
  SceneRuntimeCarriedObjectLostSignalPublisher Publisher() {
    return [this](const SceneRuntimeCarriedObjectLoss &loss) {
      published.push_back(loss);
      return std::optional<core::ErrorDTO>{};
    };
  }
};

TEST(SceneRuntimePoseProjector, OpeningLossWithDefaultAndExplicitResponse) {
  for (const bool configured : {false, true}) {
    FakeSceneAuthority scene;
    if (configured)
      AttachInSnapshot(scene, {}, core::GraspLostResponseDTO{false, false, "lost", true});
    else
      AttachInSnapshot(scene);
    StopRecorder stops;
    SignalRecorder signals;
    SceneRuntimePoseProjector projector(scene, core::CellId("cell.1"), Keys(),
                                        stops.Requester(scene), signals.Publisher());
    const auto lost = projector.GripperOpeningLost(
        scene.snapshot->carried_object_attachments.front(), scene.projection, .18, .11, .17);
    ASSERT_FALSE(lost.ok());
    const auto json = core::ErrorJson(lost.error());
    EXPECT_NE(json.find("gripper_left_held_range"), std::string::npos);
    EXPECT_NE(json.find("actual_position"), std::string::npos);
    EXPECT_EQ(json.find("translation_m"), std::string::npos);
    EXPECT_FALSE(scene.detached_at);
    EXPECT_EQ(stops.requests.size(), configured ? 0U : 1U);
    ASSERT_EQ(signals.published.size(), 1U);
    const auto event = projector.TakeLastCarriedObjectLoss();
    ASSERT_TRUE(event);
    EXPECT_FALSE(event->detach);
    EXPECT_EQ(event->raise_alarm, !configured);
    EXPECT_EQ(event->set_key.has_value(), configured);
  }
}

TEST(SceneRuntimePoseProjector, OnlyOptedInExcessClosureDetachesAtLastCarriedPose) {
  const auto check_loss = [](bool enabled, bool closed, bool expect_detach) {
    FakeSceneAuthority scene;
    const core::GraspLostResponseDTO check{true, true, "lost", enabled};
    AttachInSnapshot(scene, {}, check);
    const core::Pose3DTO last{{0.25, -0.5, 0.75}, {}};
    scene.pose = last;
    StopRecorder stops;
    SignalRecorder signals;
    SceneRuntimePoseProjector projector(scene, core::CellId("cell.1"), Keys(),
                                        stops.Requester(scene), signals.Publisher());
    const auto lost = projector.GripperOpeningLost(
        scene.snapshot->carried_object_attachments.front(), scene.projection,
        closed ? .08 : .18, .09, .17, closed);
    ASSERT_FALSE(lost.ok());
    const auto reason = expect_detach ? "gripper_overclosed_detached_estimate"
                                      : "gripper_left_held_range";
    EXPECT_NE(core::ErrorJson(lost.error()).find(reason), std::string::npos);
    EXPECT_EQ(scene.detached_at.has_value(), expect_detach);
    if (scene.detached_at) {
      EXPECT_EQ(*scene.detached_at, last);
    }
    EXPECT_EQ(stops.requests.size(), 1U);
    EXPECT_EQ(signals.published.size(), 1U);
  };
  check_loss(true, true, true);
  check_loss(false, true, false);
  check_loss(true, false, false);
}

TEST(SceneRuntimePoseProjector, FailedSignalPublicationFailsClosedOncePerLoss) {
  // A loss whose `true` cannot be published (Manager transport, or
  // the host refusing it) is a component fault: the Stop is forced whatever
  // `on_grasp_lost` says; like any loss it fires once (no retry), and the
  // detach still follows its flag.
  for (const std::string code :
       {"carried_object_lost_signal_unavailable", "io_signal_service_unavailable"}) {
    for (const bool detach : {false, true}) {
      const core::CellId cell_id("cell.1");
      FakeSceneAuthority scene;
      scene.pose = core::Pose3DTO{{0.25, -0.5, 0.75}, {}};
      const core::GraspLostResponseDTO check{false, false, std::nullopt, detach};
      AttachInSnapshot(scene, {}, check);
      StopRecorder stops;
      std::size_t publications = 0U;
      SceneRuntimePoseProjector projector(
          scene, cell_id, Keys(), stops.Requester(scene),
          [&](const SceneRuntimeCarriedObjectLoss &) {
            ++publications;
            return std::optional(core::MakeError(code));
          });
      const auto lost = projector.GripperOpeningLost(
          scene.snapshot->carried_object_attachments.front(), scene.projection, .08, .11, .17, true);
      ASSERT_FALSE(lost.ok());
      EXPECT_EQ(lost.error().code, "carried_object_lost");
      EXPECT_EQ(publications, 1U);
      // Fails closed: the failed signal forces the carrier Stop.
      EXPECT_EQ(stops.requests.size(), 1U);
      EXPECT_EQ(scene.detached_at.has_value(), detach);
      const auto event = projector.TakeLastCarriedObjectLoss();
      ASSERT_TRUE(event);
      EXPECT_TRUE(event->raise_alarm);
    }
  }
}

TEST(SceneRuntimePoseProjector, StopIsSentBeforeTheSignalWithoutWaiting) {
  // OD-499 (53) W2-2: the carrier Stop goes first, then the signal; the
  // signal is sent, not awaited (its answer is settled by the caller), and
  // the configured flags apply as they are.
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  scene.pose = core::Pose3DTO{{0.25, -0.5, 0.75}, {}};
  const core::GraspLostResponseDTO check{false, true, std::nullopt, false};
  AttachInSnapshot(scene, {}, check);
  std::vector<std::string> order;
  SceneRuntimePoseProjector projector(
      scene, cell_id, Keys(),
      [&](const SceneRuntimeCarriedObjectLoss &loss) {
        EXPECT_TRUE(loss.stop_requested);
        order.emplace_back("stop");
        return std::optional<core::ErrorDTO>{};
      },
      [&](const SceneRuntimeCarriedObjectLoss &loss) {
        EXPECT_TRUE(loss.stop_requested);
        EXPECT_FALSE(loss.raise_alarm);
        order.emplace_back("signal");
        return std::optional<core::ErrorDTO>{};
      });
  const auto lost = projector.GripperOpeningLost(
      scene.snapshot->carried_object_attachments.front(), scene.projection, .18, .11, .17);
  ASSERT_FALSE(lost.ok());
  EXPECT_EQ(order, (std::vector<std::string>{"stop", "signal"}));
  EXPECT_EQ(lost.error().code, "carried_object_lost");
}

TEST(SceneRuntimePoseProjector, AStopThatCouldNotBeSentStillSendsTheSignal) {
  // OD-499 (53) W2-1: a carrier Stop that never reached the Kernel is still
  // attempted before the signal, which is sent. The Stop's typed error is the
  // caller's to settle; the loss carries no details arm to hold it.
  const core::CellId cell_id("cell.1");
  FakeSceneAuthority scene;
  scene.pose = core::Pose3DTO{{0.25, -0.5, 0.75}, {}};
  AttachInSnapshot(scene);
  StopRecorder stops;
  stops.not_sent = core::MakeError("carrier_stop_unavailable");
  SignalRecorder signals;
  SceneRuntimePoseProjector projector(scene, cell_id, Keys(), stops.Requester(scene),
                                      signals.Publisher());
  const auto lost = projector.GripperOpeningLost(
      scene.snapshot->carried_object_attachments.front(), scene.projection, .18, .11, .17);
  ASSERT_FALSE(lost.ok());
  EXPECT_EQ(lost.error().code, "carried_object_lost");
  EXPECT_EQ(stops.requests.size(), 1U);
  EXPECT_EQ(signals.published.size(), 1U);
}

TEST(SceneRuntimePoseProjector, DeadbandTreatsSmallSameOriginChangesAsUnchanged) {
  struct Case final {
    SceneRuntimePoseDeadband deadband;
    CanonicalValue payload;
    SceneRuntimePoseApplicationStatus status;
  };
  const auto yaw = [](const double angle) {
    return PosePayload(0.25, std::cos(angle / 2.0), 1250000000,
                       std::sin(angle / 2.0));
  };
  const std::vector<Case> cases{
      // Default 0: any change commits, as before.
      {{}, PosePayload(0.2501), SceneRuntimePoseApplicationStatus::kCommitted},
      {{}, yaw(0.0001), SceneRuntimePoseApplicationStatus::kCommitted},
      {{0.001, 0.0}, PosePayload(0.2505),
       SceneRuntimePoseApplicationStatus::kUnchanged},
      {{0.001, 0.0}, PosePayload(0.252),
       SceneRuntimePoseApplicationStatus::kCommitted},
      // A zero rotation deadband keeps the orientation exact.
      {{0.001, 0.0}, yaw(0.0001), SceneRuntimePoseApplicationStatus::kCommitted},
      {{0.0, 0.001}, yaw(0.0005), SceneRuntimePoseApplicationStatus::kUnchanged},
      {{0.0, 0.001}, yaw(0.002), SceneRuntimePoseApplicationStatus::kCommitted},
  };
  for (const auto &entry : cases) {
    const core::CellId cell_id("cell.1");
    FakeSceneAuthority scene;
    SceneRuntimePoseProjector projector(scene, cell_id, Keys());
    const std::vector providers{Provider(cell_id)};
    const auto apply = [&](const PoseSourceObservation &observation) {
      return projector.Apply(providers, scene.projection.retained_bundle_id,
                             scene.projection.graph_revision, observation,
                             std::nullopt, "continuous_unattached",
                             entry.deadband);
    };
    ASSERT_TRUE(apply(Observation()).ok());
    ASSERT_EQ(scene.commit_count, 1U);
    const auto result = apply(Newer(Observation(entry.payload), 3U));
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    EXPECT_EQ(result.value().status, entry.status);
    EXPECT_EQ(scene.commit_count,
              entry.status == SceneRuntimePoseApplicationStatus::kCommitted
                  ? 2U
                  : 1U);
  }
}

} // namespace
} // namespace manyforge::headless
