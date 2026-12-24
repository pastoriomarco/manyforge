#include <gtest/gtest.h>
#include <manyforge_core/types/typed_error.hpp>

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/prepared_motion_evidence_codec.hpp>

namespace manyforge::core {
namespace {

[[nodiscard]] std::string Digest(char value) {
  return "sha256:" + std::string(64U, value);
}

[[nodiscard]] TrajectoryDTO Trajectory() {
  return {{ResourceId("joint.1")}, {"joint_1"}, {{0.0, {0.0}, {}, {}}, {1.0, {0.5}, {0.0}, {0.0}}}};
}

[[nodiscard]] ProjectionRevisionDTO Projection() {
  return {RetainedBundleId(Digest('1')), GraphRevision(Digest('2')),
          SceneRevision{SceneId(Digest('3')), 4U, ContentDigest(Digest('4'))}};
}

[[nodiscard]] PreparedMotionPlanningEvidenceDTO Planning() {
  return {PlanResultDTO{Trajectory(), std::nullopt, Projection()}, 2U,
          PlannerCapabilityBindingDTO{
              CapabilityId("planning.motion.joint_goal"), CapabilityDefinitionRevision(Digest('5')),
              CapabilityProviderBindingId(Digest('6')),
              CapabilityProviderBindingRevision(Digest('7')), ProviderInstanceId("planner.1"),
              ProviderManifestId("planner.manifest"), ProviderManifestRevision(Digest('9')),
              RuntimeUnitId("planner.runtime"), RuntimeEpoch("planner.epoch")}};
}

[[nodiscard]] PreparedMotionValidationEvidenceDTO Validation() {
  const CollisionWorldRevision world{3U, Digest('a')};
  CollisionDecision decision;
  decision.accepted = true;
  decision.severity = CollisionDecisionSeverity::kNone;
  decision.action = CollisionDecisionAction::kDispatch;
  decision.collision_world_revision = world;
  return {ValidationRevision("validation.3"),
          ValidationResultDTO{true, std::nullopt,
                              TrajectoryValidationMetricsDTO{1.0, {0.5}, {0.0}, 0.02}},
          world, CollisionPolicyRevision{5U, Digest('b')}, std::move(decision)};
}

[[nodiscard]] bool Contains(const std::string& bytes, const std::string& text) {
  return bytes.find(text) != std::string::npos;
}

TEST(PreparedMotionEvidenceCodecTest, EmbeddedValuesEqualTheirParsedText) {
  // The participant digest embeds these values directly (it used their
  // parsed text); the bytes must be the same.
  const auto planning = PreparedMotionPlanningEvidenceValue(Planning());
  const auto planning_text = EncodePreparedMotionPlanningEvidence(Planning());
  const auto validation = PreparedMotionValidationEvidenceValue(Validation());
  const auto validation_text = EncodePreparedMotionValidationEvidence(Validation());
  ASSERT_TRUE(planning.ok() && planning_text.ok() && validation.ok() && validation_text.ok());
  EXPECT_EQ(content_identity::canonical_json(planning.value()), planning_text.value());
  EXPECT_EQ(content_identity::parse_canonical_json(planning_text.value()), planning.value());
  EXPECT_EQ(content_identity::canonical_json(validation.value()), validation_text.value());
  EXPECT_EQ(content_identity::parse_canonical_json(validation_text.value()), validation.value());
  auto failed = Planning();
  failed.planning_result = PlanResultDTO{std::nullopt, MakeError("planning_failed"), {}};
  EXPECT_FALSE(PreparedMotionPlanningEvidenceValue(failed).ok());
}

TEST(PreparedMotionEvidenceCodecTest, EncodesAcceptedPlanningAndValidationEvidence) {
  const auto planning = EncodePreparedMotionPlanningEvidence(Planning());
  ASSERT_TRUE(planning.ok()) << ErrorJson(planning.error());
  EXPECT_TRUE(Contains(planning.value(), "\"planning_attempt_index\":2"));
  EXPECT_TRUE(Contains(planning.value(), "\"provider_manifest_id\":\"planner.manifest\""));
  EXPECT_EQ(EncodePreparedMotionPlanningEvidence(Planning()).value(), planning.value());

  auto failed = Planning();
  failed.planning_result = PlanResultDTO{std::nullopt, MakeError("planning_failed"), {}};
  EXPECT_FALSE(EncodePreparedMotionPlanningEvidence(failed).ok());

  const auto validation = EncodePreparedMotionValidationEvidence(Validation());
  ASSERT_TRUE(validation.ok()) << ErrorJson(validation.error());
  EXPECT_TRUE(Contains(validation.value(), "\"peak_abs_joint_velocity_rad_s\":[0.5]"));
  EXPECT_TRUE(Contains(validation.value(), "\"peak_abs_joint_acceleration_rad_s2\":[0]"));
  EXPECT_TRUE(Contains(validation.value(), "\"peak_tcp_linear_speed_mps\":0.02"));
  EXPECT_EQ(EncodePreparedMotionValidationEvidence(Validation()).value(), validation.value());
}

TEST(PreparedMotionEvidenceCodecTest,
     EncodesAcceptedCartesianFidelityDiagnosticsWithoutChangingLegacyShape) {
  auto cartesian = Validation();
  auto& metrics = *cartesian.noncollision_result.trajectory_metrics;
  metrics.cartesian_fidelity_metrics = CartesianFidelityMetricsDTO{
      0.005, 0.05, 0.001, 0.01, 0.0005, 0.002, 0.0015, 0.012};
  const auto encoded = EncodePreparedMotionValidationEvidence(cartesian);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_TRUE(Contains(encoded.value(), "\"cartesian_fidelity_metrics\":{"));

  const auto legacy = EncodePreparedMotionValidationEvidence(Validation());
  ASSERT_TRUE(legacy.ok());
  EXPECT_EQ(legacy.value().find("cartesian_fidelity_metrics"), std::string::npos);
}

// OD-649: the validation records the occupancy map revision it was pinned to,
// never the map; a world without a map encodes as before.
TEST(PreparedMotionEvidenceCodecTest, RecordsThePinnedOccupancyMapRevisionOnly) {
  auto mapped = Validation();
  mapped.collision_decision.occupancy_map_revision = 12U;
  const auto encoded = EncodePreparedMotionValidationEvidence(mapped);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_TRUE(Contains(encoded.value(), "\"occupancy_map_revision\":12"));
  const auto plain = EncodePreparedMotionValidationEvidence(Validation());
  ASSERT_TRUE(plain.ok());
  EXPECT_EQ(plain.value().find("occupancy_map"), std::string::npos);
}

TEST(PreparedMotionEvidenceCodecTest, RejectsFailureEvidence) {
  auto invalid = Validation();
  invalid.collision_decision.failure_archive_id = "archive.1";
  EXPECT_FALSE(EncodePreparedMotionValidationEvidence(invalid).ok());

  auto mismatched = Validation();
  mismatched.collision_decision.collision_world_revision->revision_id += 1U;
  EXPECT_FALSE(EncodePreparedMotionValidationEvidence(mismatched).ok());

  auto missing_metrics = Validation();
  missing_metrics.noncollision_result.trajectory_metrics.reset();
  EXPECT_FALSE(EncodePreparedMotionValidationEvidence(missing_metrics).ok());

  auto invalid_world_digest = Validation();
  invalid_world_digest.collision_world_revision.content_hash = "logical.revision";
  invalid_world_digest.collision_decision.collision_world_revision->content_hash =
      "logical.revision";
  const auto refused = EncodePreparedMotionValidationEvidence(invalid_world_digest);
  ASSERT_FALSE(refused.ok());
  EXPECT_TRUE(HasReason(refused.error(), ErrorReason::collision_world_content_hash_invalid));
}

TEST(PreparedMotionEvidenceCodecTest, EncodesOneNestedMovingPairAndRejectsMalformedMetrics) {
  auto evidence = Validation();
  evidence.noncollision_result.moving_replacement = MovingReplacementValidationEvidenceDTO{
      TrajectoryValidationMetricsDTO{0.25, {0.3}, {0.0}, 0.02},
      TrajectoryValidationMetricsDTO{0.75, {0.5}, {0.0}, 0.01}};
  const auto encoded = EncodePreparedMotionValidationEvidence(evidence);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_TRUE(Contains(encoded.value(), "\"moving_replacement\":{\"changed_future\":{"));
  EXPECT_TRUE(Contains(encoded.value(), "\"unchanged_prefix\":{"));
  const auto valid = evidence;
  evidence.noncollision_result.moving_replacement->changed_future.peak_abs_joint_velocity_rad_s[0] =
      -0.1;
  EXPECT_FALSE(EncodePreparedMotionValidationEvidence(evidence).ok());
  const CartesianFidelityMetricsDTO fidelity{0.005,  0.05,  0.001, 0.01,
                                             0.0005, 0.002, 0.0015, 0.012};
  for (const bool prefix : {true, false}) {
    SCOPED_TRACE(prefix);
    auto invalid = valid;
    auto& pair = *invalid.noncollision_result.moving_replacement;
    (prefix ? pair.unchanged_prefix : pair.changed_future).cartesian_fidelity_metrics = fidelity;
    const auto refused = EncodePreparedMotionValidationEvidence(invalid);
    ASSERT_FALSE(refused.ok());
    EXPECT_TRUE(HasReason(refused.error(), ErrorReason::moving_replacement_piece_fidelity_forbidden));
  }
  const auto ordinary = EncodePreparedMotionValidationEvidence(Validation());
  ASSERT_TRUE(ordinary.ok());
  EXPECT_EQ(ordinary.value().find("moving_replacement"), std::string::npos);
}

}  // namespace
}  // namespace manyforge::core
