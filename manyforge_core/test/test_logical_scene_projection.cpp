#include <manyforge_core/testing/request_key_fixture.hpp>
#include <gtest/gtest.h>

#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/logical_scene_projection.hpp>
#include <manyforge_core/types/observed_set.hpp>
#include <memory>
#include <string>

namespace manyforge::core {
namespace {

constexpr std::string_view kZeroDigest =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";

LogicalSceneSnapshotDTO EmptyScene() {
  CollisionPolicySnapshot policy;
  policy.revision = {1U, std::string(kCanonicalEmptyCollisionPolicyDigest)};
  LogicalSceneSnapshotDTO scene{
      {logical_scene_identity::MintSceneId(
           {CellId("cell"), BootstrapId("bootstrap"), BootstrapGeneration(1U)}),
       1U, ContentDigest(std::string(kZeroDigest))},
      CellId("cell"),
      0U,
      0U,
      0U,
      std::move(policy),
      {},
      {}};
  scene.revision.content_hash = logical_scene_identity::ComputeLogicalSceneContentHash(scene);
  return scene;
}

SceneObjectSnapshotDTO DetachedObject() {
  return {SceneResourceId("part"),
          {BoxShapeDTO{{0.1, 0.1, 0.1}}},
          CellFixedSceneObjectPlacementDTO{CellId("cell"), {{0.2, 0.0, 0.1}, {0.0, 0.0, 0.0, 1.0}}},
          std::nullopt,
          {}};
}

ProjectionRevisionDTO Projection(const LogicalSceneSnapshotDTO& scene) {
  return {RetainedBundleId("bundle"), GraphRevision("graph"), scene.revision};
}

SceneTransactionDTO Transaction(const LogicalSceneSnapshotDTO& previous,
                                const LogicalSceneSnapshotDTO& candidate,
                                ResolvedSceneOperationDTO operation) {
  const bool resolution_evidence_required =
      !std::holds_alternative<ResolvedRemoveSceneObjectDTO>(operation) &&
      !std::holds_alternative<ResolvedCollisionPolicyDTO>(operation);
  return {TestRequestKey("request-" + std::to_string(candidate.transaction_sequence)),
          {},
          candidate.transaction_sequence,
          Projection(previous),
          Projection(candidate),
          ContentDigest(std::string(kZeroDigest)),
          std::move(operation),
          resolution_evidence_required
              ? std::optional<ContentDigest>(
                    ContentDigest(std::string(kZeroDigest)))
              : std::nullopt};
}

void SealSuccessor(LogicalSceneSnapshotDTO& scene, const std::uint64_t revision_id) {
  scene.revision.revision_id = revision_id;
  scene.revision.content_hash = logical_scene_identity::ComputeLogicalSceneContentHash(scene);
  ASSERT_TRUE(scene.locally_valid());
}

TEST(LogicalSceneProjection, ReconstructsUpsertAndExactNoOp) {
  const auto empty = EmptyScene();
  auto added = empty;
  added.transaction_sequence = 1U;
  added.topology_epoch = 1U;
  added.objects.push_back(DetachedObject());
  SealSuccessor(added, 2U);

  const auto add = ApplyResolvedSceneTransaction(
      empty, Transaction(empty, added, ResolvedUpsertSceneObjectDTO{added.objects.front()}));
  ASSERT_TRUE(add.ok()) << add.error().code;
  EXPECT_EQ(add.value(), added);

  auto no_op = added;
  no_op.transaction_sequence = 2U;
  const auto repeated = ApplyResolvedSceneTransaction(
      added, Transaction(added, no_op, ResolvedUpsertSceneObjectDTO{added.objects.front()}));
  ASSERT_TRUE(repeated.ok()) << repeated.error().code;
  EXPECT_EQ(repeated.value(), no_op);
  EXPECT_EQ(repeated.value().revision, added.revision);
  EXPECT_EQ(repeated.value().topology_epoch, added.topology_epoch);
}

TEST(LogicalSceneProjection,
     AcceptsAForwardSequenceGapAfterAClosedFailedWrite) {
  const auto empty = EmptyScene();
  auto added = empty;
  // Sequence 1 was assigned to an accepted write whose native effect failed
  // and was recovered back to this exact predecessor.
  added.transaction_sequence = 2U;
  added.topology_epoch = 1U;
  added.objects.push_back(DetachedObject());
  SealSuccessor(added, 2U);

  const auto advanced = ApplyResolvedSceneTransaction(
      empty,
      Transaction(empty, added,
                  ResolvedUpsertSceneObjectDTO{added.objects.front()}));
  ASSERT_TRUE(advanced.ok()) << advanced.error().code;
  EXPECT_EQ(advanced.value(), added);

  auto old_sequence = added;
  old_sequence.transaction_sequence = 1U;
  const auto rejected = ApplyResolvedSceneTransaction(
      added,
      Transaction(added, old_sequence,
                  ResolvedUpsertSceneObjectDTO{added.objects.front()}));
  EXPECT_FALSE(rejected.ok());
}

TEST(LogicalSceneProjection, DistinguishesFreshnessFromTopology) {
  auto current = EmptyScene();
  current.objects.push_back(DetachedObject());
  current.transaction_sequence = 1U;
  current.topology_epoch = 1U;
  SealSuccessor(current, 2U);

  auto freshness = current;
  freshness.transaction_sequence = 2U;
  freshness.objects.front().provider_evidence =
      SceneObjectProviderEvidenceDTO{ProviderInstanceId("camera"),
                                     ProviderManifestId("camera-manifest"),
                                     ProviderManifestRevision(std::string(kZeroDigest)),
                                     "camera-epoch"};
  SealSuccessor(freshness, 3U);
  const auto refreshed = ApplyResolvedSceneTransaction(
      current,
      Transaction(current, freshness, ResolvedUpsertSceneObjectDTO{freshness.objects.front()}));
  ASSERT_TRUE(refreshed.ok()) << refreshed.error().code;
  EXPECT_EQ(refreshed.value(), freshness);
  EXPECT_EQ(refreshed.value().topology_epoch, current.topology_epoch);

  auto moved = freshness;
  moved.transaction_sequence = 3U;
  std::get<CellFixedSceneObjectPlacementDTO>(moved.objects.front().placement)
      .pose_in_cell.position_m.x_m = 0.3;
  moved.topology_epoch = 2U;
  SealSuccessor(moved, 4U);
  const auto projected_move = ApplyResolvedSceneTransaction(
      freshness,
      Transaction(freshness, moved, ResolvedUpsertSceneObjectDTO{moved.objects.front()}));
  ASSERT_TRUE(projected_move.ok()) << projected_move.error().code;
  EXPECT_EQ(projected_move.value(), moved);
}

TEST(LogicalSceneProjection, ReconstructsAttachAndDetach) {
  auto detached = EmptyScene();
  detached.objects.push_back(DetachedObject());
  detached.transaction_sequence = 1U;
  detached.topology_epoch = 1U;
  SealSuccessor(detached, 2U);

  CarriedObjectAttachmentDTO attachment{
      CarriedObjectAttachmentId("part-attachment"),
      CarriedObjectAttachmentRevision(std::string(kZeroDigest)),
      SceneResourceId("part"),
      ControllableComponentId("robot"),
      CommandTargetId("arm"),
      ComponentSceneFrameRefDTO{ControllableComponentId("robot"), ModelInstanceId("robot-model"),
                                FrameRoleId("tcp")},
      {{0.0, 0.0, 0.02}, {0.0, 0.0, 0.0, 1.0}},
      {CollisionBodyRoleId("gripper")}};
  attachment.carried_object_attachment_revision =
      logical_scene_identity::ComputeCarriedObjectAttachmentRevision(attachment);
  auto carried_object = detached.objects.front();
  carried_object.placement = CarriedSceneObjectPlacementDTO{
      attachment.carried_object_attachment_id, attachment.carried_object_attachment_revision};
  auto attached = detached;
  attached.transaction_sequence = 2U;
  attached.topology_epoch = 2U;
  attached.policy_epoch = 1U;
  attached.objects.front() = carried_object;
  attached.carried_object_attachments.push_back(attachment);
  SealSuccessor(attached, 3U);

  const auto projected_attach = ApplyResolvedSceneTransaction(
      detached,
      Transaction(detached, attached, ResolvedAttachCarriedObjectDTO{carried_object, attachment}));
  ASSERT_TRUE(projected_attach.ok()) << projected_attach.error().code;
  EXPECT_EQ(projected_attach.value(), attached);

  auto final_object = DetachedObject();
  std::get<CellFixedSceneObjectPlacementDTO>(final_object.placement).pose_in_cell.position_m.z_m =
      0.0;
  auto final_scene = attached;
  final_scene.transaction_sequence = 3U;
  final_scene.topology_epoch = 3U;
  final_scene.policy_epoch = 2U;
  final_scene.objects.front() = final_object;
  final_scene.carried_object_attachments.clear();
  SealSuccessor(final_scene, 4U);
  const auto projected_detach = ApplyResolvedSceneTransaction(
      attached, Transaction(attached, final_scene,
                            ResolvedDetachCarriedObjectDTO{
                                final_object, attachment.carried_object_attachment_id,
                                attachment.carried_object_attachment_revision}));
  ASSERT_TRUE(projected_detach.ok()) << projected_detach.error().code;
  EXPECT_EQ(projected_detach.value(), final_scene);
}

TEST(LogicalSceneProjection, TrustsTheOwnersProposedDigest) {
  const auto empty = EmptyScene();
  auto added = empty;
  added.transaction_sequence = 1U;
  added.topology_epoch = 1U;
  added.objects.push_back(DetachedObject());
  SealSuccessor(added, 2U);

  auto transaction =
      Transaction(empty, added, ResolvedUpsertSceneObjectDTO{added.objects.front()});
  transaction.proposed_projection_revision.scene_revision.content_hash =
      ContentDigest(std::string(kZeroDigest));
  const auto applied = ApplyResolvedSceneTransaction(empty, transaction);
  ASSERT_TRUE(applied.ok()) << applied.error().code;
  EXPECT_EQ(applied.value().revision,
            transaction.proposed_projection_revision.scene_revision);
  EXPECT_EQ(applied.value().revision.content_hash.value(), kZeroDigest);
  EXPECT_EQ(applied.value().objects, added.objects);
}

TEST(LogicalSceneProjection, AppliesTheOwnersResolvedPolicy) {
  const auto current = EmptyScene();
  auto candidate = current;
  candidate.transaction_sequence = 1U;
  candidate.policy_epoch = 1U;
  candidate.configured_collision_policy.policy_id = "reduced-diagnostics";
  candidate.configured_collision_policy.require_full_diagnostics = false;
  candidate.configured_collision_policy.revision.revision_id = 2U;
  candidate.configured_collision_policy.revision.content_hash =
      logical_scene_identity::ComputeCollisionPolicyContentDigest(
          candidate.configured_collision_policy)
          .value();
  SealSuccessor(candidate, 2U);

  const auto applied = ApplyResolvedSceneTransaction(
      current, Transaction(current, candidate,
                           ResolvedCollisionPolicyDTO{candidate.configured_collision_policy,
                                                      candidate.configured_collision_policy}));
  ASSERT_TRUE(applied.ok()) << applied.error().code;
  EXPECT_EQ(applied.value(), candidate);
}

// Spec 210 §3.9.3: one observed-set replacement removes the component's
// members and adds its new rows in one revision; a removed row that is not
// a member, or an added row that exists, does not apply.
SceneObjectSnapshotDTO ObservedObject(const std::string& id) {
  auto object = DetachedObject();
  object.scene_resource_id = SceneResourceId(id);
  object.observed_set = ObservedSetMembershipDTO{ControllableComponentId("camera")};
  return object;
}

TEST(LogicalSceneProjection, ReplacesAnObservedSetAsAWhole) {
  auto current = EmptyScene();
  current.objects = {ObservedObject("camera.part.1.0"), DetachedObject()};
  current.transaction_sequence = 1U;
  current.topology_epoch = 1U;
  SealSuccessor(current, 2U);

  auto replaced = current;
  replaced.transaction_sequence = 2U;
  replaced.topology_epoch = 2U;
  replaced.objects = {ObservedObject("camera.part.2.0"), ObservedObject("camera.part.2.1"),
                      DetachedObject()};
  SealSuccessor(replaced, 3U);
  const ResolvedReplaceObservedSetDTO operation{
      ControllableComponentId("camera"),
      {SceneResourceId("camera.part.1.0")},
      {ObservedObject("camera.part.2.0"), ObservedObject("camera.part.2.1")}};
  const auto applied =
      ApplyResolvedSceneTransaction(current, Transaction(current, replaced, operation));
  ASSERT_TRUE(applied.ok()) << applied.error().code;
  EXPECT_EQ(applied.value(), replaced);

  // "part" is not a member: it cannot be removed as one.
  auto foreign = operation;
  foreign.removed = {SceneResourceId("part")};
  EXPECT_FALSE(
      ApplyResolvedSceneTransaction(current, Transaction(current, replaced, foreign)).ok());
  // An added row that already exists does not apply.
  auto duplicate = operation;
  duplicate.removed.clear();
  duplicate.added = {ObservedObject("camera.part.1.0")};
  EXPECT_FALSE(
      ApplyResolvedSceneTransaction(current, Transaction(current, replaced, duplicate)).ok());
}

TEST(LogicalSceneProjection, AnEmptyObservedSetReplacementIsANoOp) {
  const auto empty = EmptyScene();
  auto same = empty;
  same.transaction_sequence = 1U;
  const auto applied = ApplyResolvedSceneTransaction(
      empty, Transaction(empty, same,
                         ResolvedReplaceObservedSetDTO{ControllableComponentId("camera"), {}, {}}));
  ASSERT_TRUE(applied.ok()) << applied.error().code;
  EXPECT_EQ(applied.value().revision, empty.revision);
  EXPECT_EQ(applied.value().topology_epoch, empty.topology_epoch);
}

TEST(LogicalSceneProjection, ObservedSetMembershipIsOmittedFromIdentityWhenAbsent) {
  // Rows outside a set keep their content hash; membership changes it.
  auto plain = EmptyScene();
  plain.objects = {DetachedObject()};
  SealSuccessor(plain, 2U);
  auto member = plain;
  member.objects.front().observed_set =
      ObservedSetMembershipDTO{ControllableComponentId("camera")};
  SealSuccessor(member, 2U);
  EXPECT_NE(plain.revision.content_hash, member.revision.content_hash);
  // Only a cell-fixed row is a member.
  auto carried = member.objects.front();
  carried.placement = CarriedSceneObjectPlacementDTO{CarriedObjectAttachmentId("attachment"),
                                                     CarriedObjectAttachmentRevision("revision")};
  EXPECT_FALSE(carried.locally_valid());
}

TEST(LogicalSceneProjection, ZeroWorkpieceMeshKeepsLegacyObservedSetContentHash) {
  auto scene = EmptyScene();
  scene.objects = {DetachedObject()};
  scene.objects.front().observed_set =
      ObservedSetMembershipDTO{ControllableComponentId("camera"), 0U};
  SealSuccessor(scene, 2U);
  // The canonical scene content used before mesh indices contained just the
  // perception component id in this membership.
  EXPECT_EQ(scene.revision.content_hash.value(),
            "sha256:7fd9c2aeb4462a2c14bbfeebf73dccca6b7df99f0cc58b57e9585a6e9d182048");
  const auto legacy_digest = scene.revision.content_hash;
  scene.objects.front().observed_set->mesh_index = 1U;
  SealSuccessor(scene, 2U);
  EXPECT_NE(scene.revision.content_hash, legacy_digest);
}

TEST(ObservedSetIds, FollowTheComponentPatternAndGiveTheHighestObservation) {
  const ControllableComponentId camera("camera");
  EXPECT_EQ(ObservedObjectId(camera, 12U, 3U), SceneResourceId("camera.part.12.3"));
  EXPECT_EQ(ParseObservedObjectId(SceneResourceId("camera.part.12.3"), camera),
            (ObservedObjectIdParts{12U, 3U}));
  for (const auto* id : {"camera.part.0.1", "camera.part.01.1", "camera.part.1.01",
                         "camera.part.1", "camera.part.1.x", "camera.part..1",
                         "other.part.1.0", "camera.parts.1.0", "camera.part.1.0.0"}) {
    EXPECT_FALSE(ParseObservedObjectId(SceneResourceId(id), camera).has_value()) << id;
  }
  auto scene = EmptyScene();
  EXPECT_EQ(HighestObservationNumber(scene, camera), 0U);
  // An attached or placed part keeps its id and its number counts.
  scene.objects = {ObservedObject("camera.part.2.0"), DetachedObject()};
  scene.objects.back().scene_resource_id = SceneResourceId("camera.part.9.4");
  scene.objects.push_back(DetachedObject());
  scene.objects.back().scene_resource_id = SceneResourceId("other.part.40.0");
  EXPECT_EQ(HighestObservationNumber(scene, camera), 9U);
}

}  // namespace
}  // namespace manyforge::core
