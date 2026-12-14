#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

#include <manyforge_content_identity/content_identity.hpp>

#include "manyforge_headless/scene_runtime_state_owner.hpp"

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

SceneRuntimeIdentity RuntimeIdentity(const std::uint64_t generation) {
  return {
      "bundle-" + std::to_string(generation),
      "graph-" + std::to_string(generation),
      generation,
      generation,
      generation,
  };
}

PoseSourceObservation Observation(const std::uint64_t sequence,
                                  const std::int64_t observed_at_ns,
                                  const std::int64_t expires_at_ns,
                                  std::string value = "pose",
                                  std::string source_epoch = "source-epoch-1",
                                  const std::uint64_t source_epoch_order = 1U,
                                  std::string object_id = "object-1") {
  return {
      PoseObservationKey{"source-1", std::move(object_id), "continuous"},
      std::move(source_epoch),
      source_epoch_order,
      sequence,
      observed_at_ns,
      expires_at_ns,
      PoseSourceQuality::kGood,
      true,
      CanonicalValue(CanonicalValue::Object{
          {"value", CanonicalValue(std::move(value))},
      }),
  };
}

TEST(SceneRuntimeStateOwner,
     DeploymentPolicyControlsAcceptanceWithoutChangingSourceKey) {
  SceneRuntimeStateOwner owner([] { return 10; },
                               [] { return "policy-token"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(1U), 1U, "bootstrap");
  auto observed = Observation(1U, 10, 100);
  observed.key.policy_id = "before_planning";
  EXPECT_EQ(owner.ObservePose(observed, "continuous").disposition,
            PoseObservationDisposition::kApplyNow);
  ASSERT_EQ(owner.Snapshot().pose_sources.size(), 1U);
  EXPECT_EQ(owner.Snapshot().pose_sources.front().observation.key.policy_id,
            "before_planning");
  observed.source_sequence = 2U;
  EXPECT_EQ(owner.ObservePose(observed, "observe_only").disposition,
            PoseObservationDisposition::kObservedOnly);
  const auto token =
      owner.BeginInitialization(RuntimeIdentity(2U), false, "next");
  observed.source_sequence = 3U;
  EXPECT_EQ(owner.ObservePose(observed, "continuous").disposition,
            PoseObservationDisposition::kBuffered);
  owner.PrepareReset(token, "reset");
  owner.MarkSeeded(token);
  const auto batch = owner.BeginReplay(token);
  ASSERT_EQ(batch.observations.size(), 1U);
  EXPECT_EQ(batch.observations.front(), observed);
  owner.FailReplay(batch, "apply failed");
  owner.PrepareReset(token, "retry");
  owner.MarkSeeded(token);
  const auto retry = owner.BeginReplay(token);
  EXPECT_EQ(retry.observations, batch.observations);
  owner.CompleteReplay(retry, 1U);
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kOpen);
}

TEST(SceneRuntimeStateOwner, ExactRetirementErasesOnlyThatSource) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token"; });
  const auto identity = RuntimeIdentity(4U);
  owner.EstablishOpenRuntime(identity, 4U, "bootstrap");
  static_cast<void>(
      owner.ObservePose(Observation(1U, 10, 100, "old", "old-base.1")));
  auto other = Observation(1U, 10, 100, "unrelated");
  other.key.source_id = "other-source";
  static_cast<void>(owner.ObservePose(other));
  owner.RetirePoseSource(identity, "source-1");
  ASSERT_EQ(owner.Snapshot().pose_sources.size(), 1U);
  EXPECT_EQ(owner.Snapshot().pose_sources.front().observation, other);
  EXPECT_TRUE(
      owner.ObservePose(Observation(1U, 10, 100, "new", "new-base.1")).fresh);
}

TEST(SceneRuntimeStateOwner, CarriedObjectLossEventsArePublishedAndBounded) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(4U), 4U, "bootstrap");
  EXPECT_EQ(SceneRuntimeStateValue(owner.Snapshot())
                .find_object_member("carried_object_losses"),
            nullptr);
  auto loss_error = core::MakeError("carried_object_lost",
                                    link::ErrorReason::carried_object_lost);
  loss_error.producer = "component_manager";
  owner.RecordCarriedObjectLoss(
      {"event-0", "box", loss_error, "attachment.1", "robot.1", "gripper",
       core::GraspLostResponseDTO{false, true, "part_lost", false}});
  const auto serialized = content_identity::canonical_json(
      SceneRuntimeStateValue(owner.Snapshot()));
  EXPECT_NE(serialized.find(R"("event_id":"event-0")"), std::string::npos);
  EXPECT_NE(serialized.find(R"("code":"carried_object_lost")"),
            std::string::npos);
  // An alarm without the Stop is refused.
  EXPECT_THROW(owner.RecordCarriedObjectLoss(
                   {"event-x", "box", loss_error, "attachment.1", "robot.1",
                    "gripper",
                    core::GraspLostResponseDTO{true, false, std::nullopt, true}}),
               SceneRuntimeStateError);
  for (std::size_t index = 1U; index <= kMaximumCarriedObjectLossEvents; ++index) {
    owner.RecordCarriedObjectLoss({"event-" + std::to_string(index), "box",
                                   loss_error, "attachment.1", "robot.1",
                                   "gripper", core::GraspLostResponseDTO{}});
  }
  const auto losses = owner.Snapshot().carried_object_losses;
  ASSERT_EQ(losses.size(), kMaximumCarriedObjectLossEvents);
  EXPECT_EQ(losses.front().event_id, "event-1");
  EXPECT_EQ(losses.back().event_id,
            "event-" + std::to_string(kMaximumCarriedObjectLossEvents));
}

TEST(SceneRuntimeStateOwner, ALossSettlesItsSignalAndStopFacts) {
  // OD-499 (53) W2-1, W2-2: the signal's answer and a carrier Stop that
  // never reached the Kernel become the loss's typed facts; a failed signal
  // fails closed (alarm and Stop).
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(4U), 4U, "bootstrap");
  auto loss_error = core::MakeError("carried_object_lost",
                                    link::ErrorReason::carried_object_lost);
  loss_error.producer = "component_manager";
  CarriedObjectLossEvent event{"event-0", "box", loss_error, "attachment.1",
                               "robot.1", "gripper", core::GraspLostResponseDTO{}};
  event.signal = CarriedObjectLossSignal::kSent;
  owner.RecordCarriedObjectLoss(std::move(event));
  EXPECT_FALSE(owner.SettleCarriedObjectLoss("unknown", {}));
  ASSERT_TRUE(owner.SettleCarriedObjectLoss(
      "event-0", {CarriedObjectLossSignal::kFailed, "io_signal_service_unavailable",
                  "carrier_stop_refused"}));
  const auto loss = owner.Snapshot().carried_object_losses.front();
  EXPECT_EQ(loss.signal, CarriedObjectLossSignal::kFailed);
  EXPECT_EQ(loss.signal_error, "io_signal_service_unavailable");
  EXPECT_EQ(loss.stop_error, "carrier_stop_refused");
  EXPECT_TRUE(loss.on_grasp_lost.raise_alarm);
  EXPECT_TRUE(loss.on_grasp_lost.stop_motion);
  const auto text =
      content_identity::canonical_json(SceneRuntimeStateValue(owner.Snapshot()));
  EXPECT_NE(text.find(R"("signal":"failed","signal_error":"io_signal_service_unavailable")"),
            std::string::npos);
  EXPECT_NE(text.find(R"("stop_error":"carrier_stop_refused")"), std::string::npos);
  ASSERT_TRUE(owner.SettleCarriedObjectLoss(
      "event-0", {CarriedObjectLossSignal::kNotApplicable, std::nullopt, std::nullopt}));
  EXPECT_EQ(owner.Snapshot().carried_object_losses.front().signal,
            CarriedObjectLossSignal::kNotApplicable);
}

TEST(SceneRuntimeStateOwner,
     FencesResetSeedAndLatestReplayBeforeOpeningTheCandidate) {
  std::int64_t now = 10;
  std::uint64_t token_serial = 0U;
  SceneRuntimeStateOwner owner(
      [&] { return now; },
      [&] { return "scene-init-" + std::to_string(++token_serial); });
  owner.EstablishOpenRuntime(RuntimeIdentity(4U), 4U, "durable_bootstrap");

  const auto token =
      owner.BeginInitialization(RuntimeIdentity(5U), true, "program_load");
  EXPECT_EQ(token, "scene-init-1");
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kClosed);
  EXPECT_TRUE(owner.Snapshot().deferred);
  EXPECT_THROW(owner.MarkSeeded(token), SceneRuntimeStateConflictError);

  now = 20;
  EXPECT_EQ(owner.ObservePose(Observation(1U, 20, 100)).disposition,
            PoseObservationDisposition::kBuffered);
  EXPECT_EQ(owner.ObservePose(Observation(2U, 21, 101, "newest")).disposition,
            PoseObservationDisposition::kReplacedBuffered);

  owner.PrepareReset(token, "deferred_reset");
  owner.MarkSeeded(token);
  const auto first_batch = owner.BeginReplay(token);
  ASSERT_EQ(first_batch.observations.size(), 1U);
  EXPECT_EQ(first_batch.observations.front().source_sequence, 2U);

  now = 30;
  EXPECT_EQ(
      owner.ObservePose(Observation(3U, 30, 110, "during-replay")).disposition,
      PoseObservationDisposition::kBuffered);
  owner.CompleteReplay(first_batch, 1U);
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kReplaying);

  const auto second_batch = owner.BeginReplay(token);
  ASSERT_EQ(second_batch.observations.size(), 1U);
  EXPECT_EQ(second_batch.observations.front().source_sequence, 3U);
  owner.CompleteReplay(second_batch, 1U);
  const auto opened = owner.Snapshot();
  EXPECT_EQ(opened.state, SceneInitializationState::kOpen);
  EXPECT_FALSE(opened.deferred);
  EXPECT_EQ(opened.initialization_generation, 5U);
  EXPECT_EQ(opened.counters.closed, 1U);
  EXPECT_EQ(opened.counters.buffered, 3U);
  EXPECT_EQ(opened.counters.buffer_replaced, 1U);
  EXPECT_EQ(opened.counters.replayed, 2U);
  EXPECT_EQ(opened.counters.opened, 1U);

  now = 40;
  EXPECT_EQ(owner.ObservePose(Observation(4U, 40, 120)).disposition,
            PoseObservationDisposition::kApplyNow);
  EXPECT_FALSE(owner.Snapshot().pose_sources.front().buffered);
}

TEST(SceneRuntimeStateOwner,
     AdoptsOnlyMonotonicFinalizedOpenRuntimeWithoutInitializationEffects) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token-1"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(4U), 4U, "durable_bootstrap");
  static_cast<void>(owner.ObservePose(Observation(1U, 10, 100)));
  ASSERT_EQ(owner.Snapshot().pose_sources.size(), 1U);

  EXPECT_FALSE(owner.AdoptFinalizedOpenRuntime(RuntimeIdentity(4U), 4U,
                                               "durable_apply_finalized"));
  now = 20;
  EXPECT_TRUE(owner.AdoptFinalizedOpenRuntime(RuntimeIdentity(6U), 6U,
                                              "durable_apply_finalized"));
  const auto adopted = owner.Snapshot();
  ASSERT_TRUE(adopted.runtime_identity.has_value());
  EXPECT_EQ(*adopted.runtime_identity, RuntimeIdentity(6U));
  EXPECT_EQ(adopted.initialization_generation, 6U);
  EXPECT_EQ(adopted.state, SceneInitializationState::kOpen);
  EXPECT_FALSE(adopted.initialization_token.has_value());
  EXPECT_TRUE(adopted.pose_sources.empty());
  EXPECT_EQ(adopted.counters.closed, 0U);
  EXPECT_EQ(adopted.counters.opened, 0U);

  EXPECT_THROW(static_cast<void>(owner.AdoptFinalizedOpenRuntime(
                   RuntimeIdentity(5U), 5U, "stale_apply")),
               SceneRuntimeStateConflictError);
  EXPECT_THROW(static_cast<void>(owner.AdoptFinalizedOpenRuntime(
                   RuntimeIdentity(7U), 6U, "conflicting_apply")),
               SceneRuntimeStateConflictError);

  static_cast<void>(
      owner.BeginInitialization(RuntimeIdentity(7U), false, "program_load"));
  EXPECT_THROW(static_cast<void>(owner.AdoptFinalizedOpenRuntime(
                   RuntimeIdentity(8U), 8U, "concurrent_apply")),
               SceneRuntimeStateConflictError);
}

TEST(SceneRuntimeStateOwner,
     RetiresOnlyOldSourceBeforeSameSourceReopensWithANewEpoch) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token-1"; });
  const auto identity = RuntimeIdentity(4U);
  owner.EstablishOpenRuntime(identity, 4U, "durable_bootstrap");
  static_cast<void>(owner.ObservePose(Observation(1U, 10, 100)));
  auto peer = Observation(1U, 10, 100, "peer");
  peer.key.source_id = "peer-source";
  peer.source_epoch = "peer-epoch";
  static_cast<void>(owner.ObservePose(peer));
  const auto before = owner.Snapshot();
  owner.RetirePoseSource(identity, "source-1");
  const auto cleared = owner.Snapshot();
  ASSERT_EQ(cleared.pose_sources.size(), 1U);
  EXPECT_EQ(cleared.pose_sources.front().observation, peer);
  EXPECT_EQ(cleared.runtime_identity, before.runtime_identity);
  EXPECT_EQ(cleared.initialization_generation,
            before.initialization_generation);
  EXPECT_EQ(cleared.state, before.state);
  EXPECT_EQ(cleared.updated_at_ns, before.updated_at_ns);
  EXPECT_EQ(content_identity::canonical_json(SceneRuntimeStateValue(cleared))
                .find("source-epoch-1"),
            std::string::npos);
  EXPECT_EQ(cleared.counters.retired, before.counters.retired);
  // Erasure removes the old source's sequence/epoch ordering as well. The
  // replacement starts from its own exact new epoch, with no old pose reused.
  auto replacement = Observation(1U, 10, 100, "new", "new-base.1");
  EXPECT_EQ(owner.ObservePose(replacement).disposition,
            PoseObservationDisposition::kApplyNow);
  const auto after = owner.Snapshot();
  ASSERT_EQ(after.pose_sources.size(), 2U);
  EXPECT_EQ(after.pose_sources.back().observation, replacement);
}

TEST(SceneRuntimeStateOwner,
     SourceRetirementRefusesInvalidStaleOrReplayingStateWithoutChanges) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token-1"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(4U), 4U, "durable_bootstrap");
  static_cast<void>(owner.ObservePose(Observation(1U, 10, 100)));
  const auto snapshot_bytes = [&] {
    return content_identity::canonical_json(
        SceneRuntimeStateValue(owner.Snapshot()));
  };
  const auto before = snapshot_bytes();
  EXPECT_THROW(owner.RetirePoseSource(RuntimeIdentity(5U), "source-1"),
               SceneRuntimeStateConflictError);
  EXPECT_THROW(owner.RetirePoseSource(RuntimeIdentity(4U), ""),
               SceneRuntimeStateError);
  EXPECT_THROW(
      owner.RetirePoseSource(RuntimeIdentity(4U), std::string(257U, 'x')),
      SceneRuntimeStateError);
  EXPECT_EQ(snapshot_bytes(), before);
  const auto token =
      owner.BeginInitialization(RuntimeIdentity(5U), false, "load");
  const auto closed = snapshot_bytes();
  EXPECT_THROW(owner.RetirePoseSource(RuntimeIdentity(5U), "source-1"),
               SceneRuntimeStateConflictError);
  EXPECT_EQ(snapshot_bytes(), closed);
  static_cast<void>(owner.ObservePose(Observation(2U, 10, 100)));
  owner.PrepareReset(token, "reset");
  owner.MarkSeeded(token);
  const auto batch = owner.BeginReplay(token);
  const auto replaying = snapshot_bytes();
  EXPECT_THROW(owner.RetirePoseSource(RuntimeIdentity(5U), "source-1"),
               SceneRuntimeStateConflictError);
  EXPECT_EQ(snapshot_bytes(), replaying);
  // The refused retirement did not change the existing exact replay protocol.
  owner.CompleteReplay(batch, batch.observations.size());
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kOpen);
}

TEST(SceneRuntimeStateOwner,
     SupersessionAndFailedReplayCannotOpenWithStaleCompletion) {
  std::int64_t now = 10;
  std::uint64_t token_serial = 0U;
  SceneRuntimeStateOwner owner(
      [&] { return now; },
      [&] { return "scene-init-" + std::to_string(++token_serial); });
  owner.EstablishOpenRuntime(RuntimeIdentity(1U), 1U, "bootstrap");

  const auto first =
      owner.BeginInitialization(RuntimeIdentity(2U), false, "first");
  static_cast<void>(owner.ObservePose(Observation(1U, 10, 100)));
  owner.PrepareReset(first, "reset");
  owner.MarkSeeded(first);
  const auto stale_batch = owner.BeginReplay(first);

  const auto second =
      owner.BeginInitialization(RuntimeIdentity(3U), false, "superseding");
  EXPECT_THROW(owner.CompleteReplay(stale_batch, 1U),
               SceneRuntimeStateConflictError);
  auto snapshot = owner.Snapshot();
  EXPECT_EQ(snapshot.state, SceneInitializationState::kClosed);
  EXPECT_EQ(snapshot.initialization_generation, 3U);
  EXPECT_EQ(snapshot.counters.stale_completion_rejected, 1U);

  static_cast<void>(owner.ObservePose(Observation(2U, 10, 100, "second")));
  owner.PrepareReset(second, "reset");
  owner.MarkSeeded(second);
  const auto failed_batch = owner.BeginReplay(second);
  auto altered_batch = failed_batch;
  ASSERT_FALSE(altered_batch.observations.empty());
  altered_batch.observations.front().payload =
      CanonicalValue(CanonicalValue::Object{
          {"value", CanonicalValue("altered")},
      });
  EXPECT_THROW(
      owner.CompleteReplay(altered_batch, altered_batch.observations.size()),
      SceneRuntimeStateConflictError);
  altered_batch = failed_batch;
  altered_batch.observations.front().payload_quality = PoseSourceQuality::kUnknown;
  EXPECT_THROW(
      owner.CompleteReplay(altered_batch, altered_batch.observations.size()),
      SceneRuntimeStateConflictError);
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kReplaying);
  owner.FailReplay(failed_batch, "backend apply failed");
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kFailed);
  EXPECT_EQ(owner.Snapshot().counters.failed, 1U);

  owner.PrepareReset(second, "retry");
  owner.MarkSeeded(second);
  const auto retry_batch = owner.BeginReplay(second);
  owner.CompleteReplay(retry_batch, retry_batch.observations.size());
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kOpen);

  const auto third =
      owner.BeginInitialization(RuntimeIdentity(4U), true, "retire-me");
  owner.Retire(third, "replacement_selected");
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kRetired);
  EXPECT_THROW(owner.PrepareReset(first, "stale"),
               SceneRuntimeStateConflictError);
}

TEST(SceneRuntimeStateOwner,
     OrdersPoseLifetimesRejectsConflictsAndContainsCapacity) {
  std::int64_t now = 50;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token-1"; },
                               1U);
  owner.EstablishOpenRuntime(RuntimeIdentity(1U), 1U, "bootstrap");
  const auto token =
      owner.BeginInitialization(RuntimeIdentity(2U), false, "load");

  const auto expired = Observation(1U, 10, 20);
  EXPECT_EQ(owner.ObservePose(expired).disposition,
            PoseObservationDisposition::kObservedOnly);
  EXPECT_FALSE(owner.Snapshot().pose_sources.front().fresh);
  EXPECT_EQ(owner.ObservePose(expired).disposition,
            PoseObservationDisposition::kDuplicate);
  EXPECT_THROW(
      static_cast<void>(owner.ObservePose(Observation(1U, 10, 20, "conflict"))),
      SceneRuntimeStateConflictError);
  EXPECT_THROW(static_cast<void>(owner.ObservePose(Observation(0U, 9, 20))),
               SceneRuntimeStateConflictError);
  EXPECT_THROW(static_cast<void>(owner.ObservePose(Observation(
                   2U, 30, 100, "epoch-conflict", "other-epoch", 1U))),
               SceneRuntimeStateConflictError);

  EXPECT_EQ(owner
                .ObservePose(
                    Observation(0U, 50, 100, "new-epoch", "source-epoch-2", 2U))
                .disposition,
            PoseObservationDisposition::kBuffered);
  EXPECT_THROW(
      static_cast<void>(owner.ObservePose(Observation(
          1U, 50, 100, "second-key", "source-epoch-1", 1U, "object-2"))),
      SceneRuntimeStateCapacityError);

  owner.PrepareReset(token, "reset");
  owner.MarkSeeded(token);
  const auto batch = owner.BeginReplay(token);
  ASSERT_EQ(batch.observations.size(), 1U);
  EXPECT_EQ(batch.observations.front().source_epoch, "source-epoch-2");
}

TEST(SceneRuntimeStateOwner,
     RetainsBeforePlanningPoseWithoutApplyingOrBarrierReplay) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token-1"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(1U), 1U, "bootstrap");

  auto observation = Observation(1U, 10, 100);
  observation.key.policy_id = "before_planning";
  EXPECT_EQ(owner.ObservePose(observation).disposition,
            PoseObservationDisposition::kObservedOnly);
  ASSERT_EQ(owner.Snapshot().pose_sources.size(), 1U);
  EXPECT_FALSE(owner.Snapshot().pose_sources.front().buffered);

  const auto token =
      owner.BeginInitialization(RuntimeIdentity(2U), false, "load");
  observation.source_sequence = 2U;
  observation.observed_at_ns = 20;
  observation.expires_at_ns = 120;
  now = 20;
  EXPECT_EQ(owner.ObservePose(observation).disposition,
            PoseObservationDisposition::kObservedOnly);
  EXPECT_FALSE(owner.Snapshot().pose_sources.front().buffered);
  owner.PrepareReset(token, "reset");
  owner.MarkSeeded(token);
  const auto batch = owner.BeginReplay(token);
  EXPECT_TRUE(batch.observations.empty());
  owner.CompleteReplay(batch, 0U);
  EXPECT_EQ(owner.Snapshot().state, SceneInitializationState::kOpen);
}

TEST(SceneRuntimeStateOwner, EmitsOneClosedCanonicalProjection) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token-1"; });
  owner.EstablishOpenRuntime(RuntimeIdentity(1U), 1U, "bootstrap");
  static_cast<void>(
      owner.BeginInitialization(RuntimeIdentity(2U), true, "program_load"));
  static_cast<void>(owner.ObservePose(Observation(1U, 10, 100)));

  const auto bytes = content_identity::canonical_json(
      SceneRuntimeStateValue(owner.Snapshot()));
  EXPECT_NE(bytes.find("\"api_version\":\"manyforge.scene_runtime_state.v2\""),
            std::string::npos);
  EXPECT_NE(bytes.find("\"state\":\"closed\""), std::string::npos);
  EXPECT_NE(bytes.find("\"initialization_token\":\"token-1\""),
            std::string::npos);
  EXPECT_NE(bytes.find("\"buffered\":true"), std::string::npos);
  EXPECT_NE(bytes.find("\"payload_quality\":\"good\""), std::string::npos);
  EXPECT_EQ(bytes.find("\"quality\""), std::string::npos);
}

// --- Observer sessions, replays and provider origins (OD-497 (20) M6) -----

PoseObserverOpenRequest OpenRequest(const SceneRuntimeIdentity &identity,
                                    std::string source_id = "source-1",
                                    std::string epoch = "epoch-a",
                                    std::string object_id = "object-1",
                                    const bool eligible = true) {
  return {identity, std::move(source_id), std::move(epoch),
          {PoseObserverBinding{std::move(object_id), "continuous", eligible}}};
}

PoseSessionObservationRequest ObserveRequest(
    const SceneRuntimeIdentity &identity, const std::uint64_t sequence,
    std::string value = "pose", std::string epoch = "epoch-a") {
  return {identity,
          PoseObservationKey{"source-1", "object-1", "continuous"},
          std::move(epoch),
          sequence,
          50U,
          PoseSourceQuality::kGood,
          true,
          CanonicalValue(CanonicalValue::Object{
              {"value", CanonicalValue(std::move(value))}}),
          10,
          PosePolicyBundleFacts{identity.retained_bundle_id,
                                identity.graph_revision, "continuous"}};
}

TEST(SceneRuntimeStateOwnerSessions, OpenNumbersEpochsAndRefusesConflicts) {
  SceneRuntimeStateOwner owner([] { return 10; }, [] { return "token"; });
  const auto identity = RuntimeIdentity(1U);
  EXPECT_EQ(owner.OpenPoseObserver(OpenRequest(identity)).refusal,
            PoseObserverOpenRefusal::kIdentityChanged);
  const auto established =
      owner.EstablishOrAdoptFinalizedOpenRuntime(identity, 1U, "bootstrap");
  ASSERT_TRUE(established.has_value());
  EXPECT_TRUE(established->sessions.empty());

  const auto opened = owner.OpenPoseObserver(OpenRequest(identity));
  ASSERT_FALSE(opened.refusal.has_value());
  EXPECT_EQ(opened.source_epoch_order, 1U);
  EXPECT_EQ(opened.runtime_identity, identity);
  ASSERT_EQ(opened.sessions.sessions.size(), 1U);
  EXPECT_GT(opened.sessions.read_sequence, established->read_sequence);
  // The same epoch again keeps its order; changed bindings are refused.
  EXPECT_EQ(owner.OpenPoseObserver(OpenRequest(identity)).source_epoch_order,
            1U);
  EXPECT_EQ(owner.OpenPoseObserver(OpenRequest(identity, "source-1", "epoch-a",
                                               "object-2"))
                .refusal,
            PoseObserverOpenRefusal::kRequestConflict);
  // A new epoch rises.
  EXPECT_EQ(owner.OpenPoseObserver(OpenRequest(identity, "source-1", "epoch-b"))
                .source_epoch_order,
            2U);
  // Another source may not also write the same object.
  EXPECT_EQ(owner.OpenPoseObserver(OpenRequest(identity, "source-2"))
                .refusal,
            PoseObserverOpenRefusal::kWriterConflict);
  EXPECT_FALSE(owner
                   .OpenPoseObserver(OpenRequest(identity, "source-2",
                                                 "epoch-a", "object-1", false))
                   .refusal.has_value());
  EXPECT_EQ(owner.OpenPoseObserver(OpenRequest(RuntimeIdentity(2U))).refusal,
            PoseObserverOpenRefusal::kIdentityChanged);
  EXPECT_EQ(owner.ReadPoseSessions().sessions.size(), 2U);
  // Same generation and identity: nothing changes, nothing to publish.
  EXPECT_FALSE(owner.EstablishOrAdoptFinalizedOpenRuntime(identity, 1U, "again")
                   .has_value());
}

TEST(SceneRuntimeStateOwnerSessions, ObservationsAreRetainedAndChecked) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&] { return now; }, [] { return "token"; });
  const auto identity = RuntimeIdentity(1U);
  static_cast<void>(
      owner.EstablishOrAdoptFinalizedOpenRuntime(identity, 1U, "bootstrap"));
  EXPECT_EQ(owner.ObserveSessionPose(ObserveRequest(identity, 1U)).refusal,
            PoseSessionObservationRefusal::kSessionStale);
  static_cast<void>(owner.OpenPoseObserver(OpenRequest(identity)));
  EXPECT_EQ(owner.ObserveSessionPose(ObserveRequest(RuntimeIdentity(2U), 1U))
                .refusal,
            PoseSessionObservationRefusal::kIdentityChanged);
  EXPECT_EQ(
      owner.ObserveSessionPose(ObserveRequest(identity, 1U, "pose", "epoch-x"))
          .refusal,
      PoseSessionObservationRefusal::kSessionStale);
  auto undeclared = ObserveRequest(identity, 1U);
  undeclared.key.object_id = "object-9";
  EXPECT_EQ(owner.ObserveSessionPose(undeclared).refusal,
            PoseSessionObservationRefusal::kNotDeclared);
  auto no_bundle = ObserveRequest(identity, 1U);
  no_bundle.policy_bundle.reset();
  EXPECT_EQ(owner.ObserveSessionPose(no_bundle).refusal,
            PoseSessionObservationRefusal::kPolicyBundleMismatch);
  auto expiry = ObserveRequest(identity, 1U);
  expiry.lifetime_ns = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(owner.ObserveSessionPose(expiry).refusal,
            PoseSessionObservationRefusal::kExpiryInvalid);

  const auto admitted = owner.ObserveSessionPose(ObserveRequest(identity, 1U));
  ASSERT_TRUE(admitted.replay.has_value());
  EXPECT_EQ(admitted.replay->acceptance.disposition,
            PoseObservationDisposition::kApplyNow);
  EXPECT_EQ(admitted.replay->observation.expires_at_ns, 60);
  ASSERT_EQ(owner.Snapshot().pose_sources.size(), 1U);
  // The exact repeat answers from the replay; changed intent is refused.
  auto repeat = ObserveRequest(identity, 1U);
  repeat.observed_at_ns = 30;
  EXPECT_EQ(owner.ObserveSessionPose(repeat).replay->observation,
            admitted.replay->observation);
  EXPECT_EQ(owner.ObserveSessionPose(ObserveRequest(identity, 1U, "moved"))
                .refusal,
            PoseSessionObservationRefusal::kRequestConflict);

  // A current record is written back; once the runtime changed it is not.
  auto record = *admitted.replay;
  record.publication_generation = 7U;
  EXPECT_TRUE(owner.PoseReplayIsCurrent(record));
  EXPECT_TRUE(owner.StorePoseReplayIfCurrent(record));
  EXPECT_EQ(owner.ReadPoseSessions()
                .replays.at(record.observation.key)
                .publication_generation,
            7U);
  const auto changed = owner.EstablishOrAdoptFinalizedOpenRuntime(
      RuntimeIdentity(2U), 2U, "next");
  ASSERT_TRUE(changed.has_value());
  EXPECT_TRUE(changed->sessions.empty());
  EXPECT_FALSE(owner.PoseReplayIsCurrent(record));
  EXPECT_FALSE(owner.StorePoseReplayIfCurrent(record));
  EXPECT_TRUE(owner.ReadPoseSessions().replays.empty());
}

TEST(SceneRuntimeStateOwnerSessions, ProviderOriginsFollowTheNewestConfiguration) {
  SceneRuntimeStateOwner owner([] { return 10; }, [] { return "token"; });
  const PoseObservationKey key{"source-1", "object-1", "continuous"};
  const core::SceneObjectProviderEvidenceDTO evidence{
      core::ProviderInstanceId("provider"), core::ProviderManifestId("manifest"),
      core::ProviderManifestRevision("revision"), "epoch"};
  owner.RetainPoseProviderOrigin(key, true, evidence);
  EXPECT_TRUE(owner.ReadPoseSessions().provider_origins.empty());
  owner.ConfigurePoseSources(
      2U, {{ConfiguredPoseBinding{key, true}},
           {ConfiguredJointStateSource{"source-1", "object-1", "continuous",
                                       "/joint_states"}}});
  owner.RetainPoseProviderOrigin(key, false, evidence);
  EXPECT_TRUE(owner.ReadPoseSessions().provider_origins.empty());
  owner.RetainPoseProviderOrigin(key, true, evidence);
  EXPECT_EQ(owner.ReadPoseSessions().provider_origins.at(key), evidence);
  // An older configuration is ignored; a newer one drops unconfigured
  // origins.
  owner.ConfigurePoseSources(1U, {});
  EXPECT_EQ(owner.ReadPoseSessions().provider_origins.size(), 1U);
  EXPECT_EQ(owner.ReadSceneRuntime().joint_states.size(), 1U);
  owner.ConfigurePoseSources(3U, {});
  EXPECT_TRUE(owner.ReadPoseSessions().provider_origins.empty());
  EXPECT_TRUE(owner.ReadSceneRuntime().joint_states.empty());
}

TEST(SceneRuntimeStateOwnerSessions, SceneRuntimeReadsAreNumberedWithMeasuredReplays) {
  SceneRuntimeStateOwner owner([] { return 10; }, [] { return "token"; });
  const auto identity = RuntimeIdentity(1U);
  static_cast<void>(
      owner.EstablishOrAdoptFinalizedOpenRuntime(identity, 1U, "bootstrap"));
  static_cast<void>(owner.OpenPoseObserver(OpenRequest(identity)));
  auto record = *owner.ObserveSessionPose(ObserveRequest(identity, 1U)).replay;
  const auto first = owner.ReadSceneRuntime();
  EXPECT_TRUE(first.measured_replays.empty());
  ASSERT_TRUE(first.snapshot.runtime_identity.has_value());
  record.application = SceneRuntimePoseApplicationResult{
      SceneRuntimePoseApplicationStatus::kNotRequested, std::nullopt,
      std::nullopt, std::nullopt,
      SceneRuntimePoseMeasurement{
          std::nullopt, std::string("cell frame"), std::nullopt,
          core::ComponentSceneFrameRefDTO{core::ControllableComponentId("robot"),
                                          core::ModelInstanceId("model"),
                                          core::FrameRoleId("frame")},
          {}, std::nullopt, std::nullopt}};
  ASSERT_TRUE(owner.StorePoseReplayIfCurrent(record));
  const auto second = owner.ReadSceneRuntime();
  EXPECT_GT(second.read_sequence, first.read_sequence);
  ASSERT_EQ(second.measured_replays.size(), 1U);
  EXPECT_EQ(second.measured_replays.begin()->second.observation,
            record.observation);
}

// OD-497 (20) M5: a read's change mark says when a new read would differ:
// after any mutating call, or once a fresh source's expiry passed.
TEST(SceneRuntimeStateOwnerSessions, ChangeMarkFollowsMutationsAndExpiry) {
  std::int64_t now = 10;
  SceneRuntimeStateOwner owner([&now] { return now; }, [] { return "token"; });
  const auto identity = RuntimeIdentity(1U);
  static_cast<void>(
      owner.EstablishOrAdoptFinalizedOpenRuntime(identity, 1U, "bootstrap"));
  static_cast<void>(owner.OpenPoseObserver(OpenRequest(identity)));
  ASSERT_FALSE(owner.ObserveSessionPose(ObserveRequest(identity, 1U)).refusal.has_value());
  const auto read = owner.ReadSceneRuntime();
  ASSERT_EQ(read.snapshot.pose_sources.size(), 1U);
  ASSERT_TRUE(read.snapshot.pose_sources.front().fresh);
  ASSERT_TRUE(read.change.fresh_until_ns.has_value());
  EXPECT_EQ(*read.change.fresh_until_ns,
            read.snapshot.pose_sources.front().observation.expires_at_ns);
  EXPECT_FALSE(owner.SceneRuntimeChangedSince(read.change));
  // Reads change nothing.
  static_cast<void>(owner.ReadSceneRuntime());
  static_cast<void>(owner.Snapshot());
  EXPECT_FALSE(owner.SceneRuntimeChangedSince(read.change));
  now = *read.change.fresh_until_ns;
  EXPECT_FALSE(owner.SceneRuntimeChangedSince(read.change));
  now = *read.change.fresh_until_ns + 1;
  EXPECT_TRUE(owner.SceneRuntimeChangedSince(read.change));
  // Expired: the next read has no fresh source left to expire.
  const auto expired = owner.ReadSceneRuntime();
  EXPECT_FALSE(expired.snapshot.pose_sources.front().fresh);
  EXPECT_FALSE(expired.change.fresh_until_ns.has_value());
  EXPECT_FALSE(owner.SceneRuntimeChangedSince(expired.change));
  static_cast<void>(owner.ObserveSessionPose(ObserveRequest(identity, 2U)));
  EXPECT_TRUE(owner.SceneRuntimeChangedSince(expired.change));
}

TEST(SceneRuntimeStateOwnerSessions, SessionsValueCarriesIdentityAndRows) {
  SceneRuntimeStateOwner owner([] { return 10; }, [] { return "token"; });
  const auto identity = RuntimeIdentity(1U);
  static_cast<void>(
      owner.EstablishOrAdoptFinalizedOpenRuntime(identity, 1U, "bootstrap"));
  const auto opened = owner.OpenPoseObserver(OpenRequest(identity));
  EXPECT_EQ(
      content_identity::canonical_json(PoseObserverSessionsValue(opened.sessions)),
      R"({"runtime_identity":{"deployment_generation":1,"graph_revision":"graph-1","program_generation":1,"retained_bundle_id":"bundle-1","runtime_generation":1},"sessions":[{"source_epoch":"epoch-a","source_epoch_order":1,"source_id":"source-1"}]})");
  EXPECT_EQ(content_identity::canonical_json(
                PoseObserverSessionsValue(PoseObserverSessionsView{})),
            R"({"runtime_identity":null,"sessions":[]})");
}

} // namespace
} // namespace manyforge::headless
