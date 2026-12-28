#include <gtest/gtest.h>

#include "occupancy_test_support.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <cerrno>
#include <ctime>

namespace manyforge::occupancy_monitor {
namespace {

using test::kMillisecond;
using test::kSecond;

std::size_t Index(const FrameDrop reason) { return static_cast<std::size_t>(reason); }

/// A monitor with its binding active, integrating, with a complete mask.
struct Rig {
  explicit Rig(OccupancyMapSettings settings = test::Settings(), std::size_t readers = test::kReaders) {
    auto created = OccupancyMonitor::Create(std::move(settings), test::Ports(clocks, drops), readers);
    monitor = std::move(std::get<std::unique_ptr<OccupancyMonitor>>(created));
    binding = monitor->inbox()->ReserveBinding();
    monitor->inbox()->ActivateBinding(binding);
    clocks->Advance(10 * kMillisecond);
    monitor->SetIntegrating(true);
    EXPECT_EQ(monitor->SetMask(0, test::Checked(test::Mask())), roboplan_backend::OccupancyMaskRefusal::kNone);
    for (std::size_t camera = 0; camera != monitor->settings().cameras.size(); ++camera)
      monitor->inbox()->OfferCameraInfo(binding, camera, test::Info());
    clocks->Advance(10 * kMillisecond);
  }
  /// An image stamped now (stamp clock), offered and stepped.
  std::optional<std::int64_t> Offer(std::size_t camera = 0, std::uint16_t millimetres = 1000) {
    monitor->inbox()->OfferDepth(binding, camera,
                                 test::Frame(clocks->stamp_ns, transforms, millimetres));
    return monitor->Step();
  }
  CameraCounters Camera(std::size_t camera = 0) const {
    return monitor->Status().cameras[camera];
  }

  std::shared_ptr<test::FakeClocks> clocks = std::make_shared<test::FakeClocks>();
  std::shared_ptr<test::Drops> drops = std::make_shared<test::Drops>();
  std::shared_ptr<test::FakeTransforms> transforms = test::Transforms();
  std::unique_ptr<OccupancyMonitor> monitor;
  std::uint64_t binding{};
};

TEST(OccupancyMonitor, MapsSettingsOntoTheCoreConfig) {
  auto settings = test::Settings();
  settings.retention_s = 2.5;
  settings.evict_oldest_at_capacity = false;
  settings.prob_hit = 0.8;
  settings.clear_robot_volume = false;
  const auto config = MapConfig(settings, 4);
  EXPECT_EQ(config.max_snapshots, 6U);
  EXPECT_EQ(config.publish_period_ns, 500 * kMillisecond);
  EXPECT_EQ(config.expire_after_ns, 2'500 * kMillisecond);
  EXPECT_EQ(config.capacity_policy, occupancy_map::CapacityPolicy::kRefuse);
  EXPECT_DOUBLE_EQ(config.prob_hit, 0.8);
  EXPECT_FALSE(config.clear_robot_volume);
}

TEST(OccupancyMonitor, TheViewerShowsTheBoxsVoxelsUpToTheTransportCeiling) {
  // A 4 m box at 0.05 m: 80^3 voxels, over the Composer's 200000 points.
  auto settings = test::Settings();
  EXPECT_EQ(ViewerMaxVoxels(settings), kViewerTransportMaxPoints);
  EXPECT_EQ(kViewerTransportMaxPoints, 200'000U);
  // 2 cm across zero at 5 cm: two keys per axis.
  settings.min_m = {-0.01, -0.01, -0.01};
  settings.max_m = {0.01, 0.01, 0.01};
  EXPECT_EQ(ViewerMaxVoxels(settings), 8U);
  // The host's budget and the two the map always keeps.
  EXPECT_EQ(MapConfig(settings, 7).max_snapshots, 9U);
}

TEST(OccupancyMonitor, IntegratesAndPublishesTheFirstImageAtOnce) {
  Rig rig;
  const auto before = rig.monitor->Read().snapshot->revision;
  rig.Offer();
  const auto snapshot = rig.monitor->Read().snapshot;
  EXPECT_GT(snapshot->revision, before);
  EXPECT_NE(snapshot->collision, nullptr);
  const auto status = rig.monitor->Status();
  EXPECT_EQ(status.cameras[0].integrated, 1U);
  EXPECT_EQ(status.publications, 1U);
  EXPECT_EQ(status.cameras[0].last_integrated_stamp_ns, rig.clocks->stamp_ns);
}

TEST(OccupancyMonitor, SceneMaskSettingControlsClearingOfPreviouslyMappedParts) {
  for (const bool enabled : {false, true}) {
    auto settings = test::Settings();
    settings.mask_scene_objects = enabled;
    settings.clear_robot_volume = false;
    Rig rig(settings);
    rig.Offer();
    ASSERT_NE(rig.monitor->Read().snapshot->collision, nullptr);
    auto mask = test::Mask(2);
    mask->required_ids.push_back("scene/part");
    mask->bodies.push_back({"scene/part", roboplan_backend::OccupancyMaskRole::kSceneObject,
                            "world", {{0, 0, 1}, {}}, roboplan_backend::OccupancyMaskBox{{1, 1, 0.2}}});
    ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(mask)), roboplan_backend::OccupancyMaskRefusal::kNone);
    const auto before = rig.monitor->Read().snapshot;
    rig.monitor->Step();  // No new frame or clock tick.
    const auto after = rig.monitor->Read().snapshot;
    EXPECT_EQ(after->revision, before->revision + (enabled ? 1U : 0U));
    EXPECT_EQ(after->stamp_ns, before->stamp_ns);
    EXPECT_EQ(after->collision == nullptr, enabled);
    EXPECT_EQ(rig.Camera().integrated, 1U);
    EXPECT_NE(before->collision, nullptr);
    rig.clocks->Advance(500 * kMillisecond);
    // The new camera hits are elsewhere. No endpoint clears the old layer.
    rig.Offer(0, 500);
    ASSERT_EQ(rig.Camera().integrated, 2U);
    const auto snapshot = rig.monitor->Read().snapshot;
    bool old_layer = false;
    for (auto it = snapshot->tree->begin_leafs(); it != snapshot->tree->end_leafs(); ++it)
      if (it.getZ() > 0.9 && snapshot->tree->isNodeOccupied(*it)) old_layer = true;
    EXPECT_EQ(old_layer, !enabled);
    EXPECT_NE(snapshot->collision, nullptr);
  }
}

TEST(OccupancyMonitor, WaitsForTheAbsolutePublicationDueTimeAndIdlesAfter) {
  Rig rig;
  rig.Offer();  // published at once
  rig.clocks->Advance(100 * kMillisecond);
  const auto deadline = rig.Offer();  // pending: due 0.5 s after the first
  ASSERT_TRUE(deadline.has_value());
  EXPECT_EQ(*deadline, rig.clocks->steady_ns + 400 * kMillisecond);
  const auto revision = rig.monitor->Read().snapshot->revision;
  rig.clocks->Advance(400 * kMillisecond);
  EXPECT_FALSE(rig.monitor->Step().has_value());  // published; nothing pending: idle
  EXPECT_GT(rig.monitor->Read().snapshot->revision, revision);
  EXPECT_EQ(rig.monitor->Status().publications, 2U);
}

TEST(OccupancyMonitor, TransformMissesAreCountedPerLookupStage) {
  auto settings = test::Settings();
  settings.cameras[0].moving_mount = true;
  settings.cameras[0].max_speed_m_s = 0.2;
  Rig rig(settings);
  rig.transforms->at = [&](const std::string &source, std::int64_t stamp)
      -> std::optional<core::Pose3DTO> {
    if (source == "link") return core::Pose3DTO{{1.5, 1.5, -1.5}, {}};
    return core::Pose3DTO{{static_cast<double>(stamp - 100 * kSecond) * 1e-9, 0.0, 0.0}, {}};
  };
  for (int image = 0; image != 9; ++image) {  // 1 m/s: gated, after both lookups
    rig.Offer();
    rig.clocks->Advance(40 * kMillisecond);
  }
  rig.transforms->at = nullptr;
  rig.transforms->poses.erase("cam_optical");
  rig.Offer();
  const auto camera = rig.Camera();
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kCameraMoving)], 9U);
  EXPECT_EQ(camera.pose_attempts, 10U);
  EXPECT_EQ(camera.pose_misses, 1U);  // 10 %, not 100 %
  EXPECT_EQ(camera.motion_attempts, 9U);
  EXPECT_EQ(camera.motion_misses, 0U);
  EXPECT_EQ(camera.mask_attempts, 0U);
}

TEST(OccupancyMonitor, AlternatingDropReasonsAreReportedOncePerInterval) {
  Rig rig;
  for (int image = 0; image != 6; ++image) {
    rig.clocks->Advance(40 * kMillisecond);
    rig.monitor->inbox()->OfferDepth(
        rig.binding, 0,
        test::Frame(rig.clocks->stamp_ns, rig.transforms, 1000,
                    image % 2 == 0 ? "other_frame" : "cam_optical"));
    if (image % 2 == 1) rig.transforms->poses.erase("cam_optical");
    rig.monitor->Step();
  }
  EXPECT_EQ(rig.drops->logged.size(), 2U);
}

TEST(OccupancyMonitor, ATransformMissDropsTheImageAndLogsTheReasonOnce) {
  Rig rig;
  rig.transforms->poses.erase("cam_optical");
  rig.Offer();
  rig.clocks->Advance(50 * kMillisecond);
  rig.Offer();
  const auto camera = rig.Camera();
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kPoseUnavailable)], 2U);
  EXPECT_EQ(camera.integrated, 0U);
  EXPECT_EQ(std::count(rig.drops->logged.begin(), rig.drops->logged.end(),
                       FrameDrop::kPoseUnavailable),
            1);
}

TEST(OccupancyMonitor, AnImageAheadOfItsTransformsWaitsForThemWithoutBlocking) {
  Rig rig;
  // The camera pose's transforms reach only 30 ms before the image.
  rig.transforms->poses.erase("cam_optical");
  rig.transforms->newest = rig.clocks->stamp_ns - 30 * kMillisecond;
  const auto deadline = rig.Offer();
  ASSERT_TRUE(deadline.has_value());  // looked at again soon, not waited for
  EXPECT_LE(*deadline, rig.clocks->steady_ns + 5 * kMillisecond);
  EXPECT_EQ(rig.Camera().integrated, 0U);
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kPoseUnavailable)], 0U);
  // They arrive: the same image is integrated at the retry.
  rig.transforms->poses["cam_optical"] = core::Pose3DTO{};
  rig.transforms->newest.reset();
  rig.clocks->Advance(5 * kMillisecond);
  rig.monitor->Step();
  const auto camera = rig.Camera();
  EXPECT_EQ(camera.integrated, 1U);
  EXPECT_EQ(camera.pose_misses, 0U);
  EXPECT_TRUE(rig.drops->logged.empty());
}

TEST(OccupancyMonitor, AnImageReplacedWhileAwaitingItsTransformsHadNoPose) {
  Rig rig;
  rig.transforms->poses.erase("cam_optical");
  rig.transforms->newest = 1;  // the arm's transforms stopped long ago
  rig.Offer();
  rig.clocks->Advance(33 * kMillisecond);
  rig.Offer();  // replaces the waiting one, then waits itself
  const auto camera = rig.Camera();
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kPoseUnavailable)], 1U);
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kReplaced)], 0U);
  EXPECT_EQ(camera.integrated, 0U);
}

TEST(OccupancyMonitor, MaskOrderingComesBeforeValidityInBothOrders) {
  using roboplan_backend::OccupancyMaskRefusal;
  auto invalid = [](std::uint64_t revision) {
    auto mask = test::Mask(revision);
    mask->required_ids.push_back("link/1");
    return mask;
  };
  {
    // A valid newer world, then an invalid older one: stale, whatever its
    // validity; the newer mask stays.
    Rig rig;
    ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(3))), OccupancyMaskRefusal::kNone);
    EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(invalid(2))), OccupancyMaskRefusal::kStale);
    EXPECT_TRUE(rig.monitor->Status().masked);
    EXPECT_EQ(rig.monitor->Status().mask_world_revision, 3U);
    EXPECT_TRUE(rig.drops->mask_refusals.empty());  // a stale one is not reported
  }
  {
    // An invalid newer world, then a valid older one: the refusal keeps
    // its revision as the floor, so the older mask cannot reopen the map.
    Rig rig;
    EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(invalid(3))), OccupancyMaskRefusal::kIncomplete);
    EXPECT_FALSE(rig.monitor->Status().masked);
    EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2))), OccupancyMaskRefusal::kStale);
    EXPECT_FALSE(rig.monitor->Status().masked);
    EXPECT_TRUE(rig.drops->mask_refusals.empty());  // never on SetMask's caller
    rig.monitor->Step();                             // the owner reports it
    ASSERT_EQ(rig.drops->mask_refusals.size(), 1U);  // reported once
    EXPECT_EQ(rig.drops->mask_refusals[0].first, OccupancyMaskRefusal::kIncomplete);
    EXPECT_EQ(rig.drops->mask_refusals[0].second, 3U);
    EXPECT_EQ(rig.monitor->Status().last_mask_refusal, OccupancyMaskRefusal::kStale);
    // The same world's valid mask is taken; only a Load resets the floor.
    EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(3))), OccupancyMaskRefusal::kNone);
    rig.monitor->ResetForLoad();
    EXPECT_EQ(rig.monitor->SetMask(1, test::Checked(test::Mask(1))), OccupancyMaskRefusal::kNone);
  }
}

TEST(OccupancyMonitor, AStaleMaskChangesNothingAndAnInvalidOneFailsClosed) {
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2))), OccupancyMaskRefusal::kNone);
  EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(1))), OccupancyMaskRefusal::kStale);
  EXPECT_EQ(rig.monitor->Status().mask_world_revision, 2U);  // kept
  auto incomplete = test::Mask(3);
  incomplete->required_ids.push_back("link/1");
  EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(incomplete)), OccupancyMaskRefusal::kIncomplete);
  EXPECT_FALSE(rig.monitor->Status().masked);  // removed: nothing integrates
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kMaskUnavailable)], 1U);
  EXPECT_EQ(rig.monitor->Status().mask_refusals, 2U);
}

TEST(OccupancyMonitor, AMaskDelayedAcrossALoadIsStale) {
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  rig.monitor->ResetForLoad();  // incarnation 1; drops the mask
  // The old world's mask, set late for incarnation 0.
  EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(9))), OccupancyMaskRefusal::kStale);
  EXPECT_FALSE(rig.monitor->Status().masked);
  const auto incarnation = rig.monitor->Read().incarnation;
  EXPECT_EQ(incarnation, 1U);
  EXPECT_EQ(rig.monitor->SetMask(incarnation, test::Checked(test::Mask(1))), OccupancyMaskRefusal::kNone);
  rig.monitor->Step();
  rig.clocks->Advance(10 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 1U);
}

TEST(OccupancyMonitor, AnImageAdmittedBeforeAMaskChangeOrRebindIsNotInserted) {
  Rig rig;
  // The change lands while the owner integrates the image (during its mask
  // transform lookup).
  std::function<void()> change;
  rig.transforms->at = [&](const std::string &source,
                           std::int64_t) -> std::optional<core::Pose3DTO> {
    if (source != "link") return core::Pose3DTO{};
    if (change) std::exchange(change, nullptr)();
    return core::Pose3DTO{{1.5, 1.5, -1.5}, {}};
  };
  change = [&] { EXPECT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2))),
                           roboplan_backend::OccupancyMaskRefusal::kNone); };
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 1U);
  change = [&] { rig.monitor->inbox()->ActivateBinding(rig.monitor->inbox()->ReserveBinding()); };
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 2U);
  EXPECT_EQ(rig.Camera().integrated, 0U);
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
}

TEST(OccupancyMonitor, AMaskFrameWithoutAPoseDropsTheImage) {
  Rig rig;
  rig.transforms->poses.erase("link");
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kMaskUnavailable)], 1U);
}

TEST(OccupancyMonitor, ImagesTakenBeforeTheCellChangedAreSuperseded) {
  Rig rig;
  const auto stamp = rig.clocks->stamp_ns;
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2, stamp + 5 * kMillisecond))),
            roboplan_backend::OccupancyMaskRefusal::kNone);
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 1U);
  // Past the camera's next admission (30 Hz: one image per 33 ms is taken,
  // a dropped one too).
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 1U);
}

TEST(OccupancyMonitor, TheLatestImageWins) {
  Rig rig;
  for (int image = 0; image != 3; ++image) {
    rig.monitor->inbox()->OfferDepth(rig.binding, 0,
                                     test::Frame(rig.clocks->stamp_ns, rig.transforms));
    rig.clocks->Advance(kMillisecond);
  }
  rig.monitor->Step();
  const auto camera = rig.Camera();
  EXPECT_EQ(camera.received, 3U);
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kReplaced)], 2U);
  EXPECT_EQ(camera.integrated, 1U);
}

TEST(OccupancyMonitor, DisableDropsQueuedImagesAndReEnableReplaysNothing) {
  Rig rig;
  const auto old_stamp = rig.clocks->stamp_ns;
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(old_stamp, rig.transforms));
  rig.monitor->SetIntegrating(false);
  rig.monitor->Step();
  EXPECT_EQ(rig.Camera().integrated, 0U);
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(old_stamp, rig.transforms));
  EXPECT_EQ(rig.Camera().received, 2U);  // counted, not queued while off
  rig.clocks->Advance(10 * kMillisecond);
  rig.monitor->SetIntegrating(true);
  // An image stamped before the switch (delivered late) is not replayed.
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(old_stamp, rig.transforms));
  rig.monitor->Step();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 1U);
  EXPECT_EQ(rig.Camera().integrated, 0U);
}

TEST(OccupancyMonitor, EveryRefusedImageHasItsTypedReason) {
  Rig rig;
  const auto offer = [&](DepthFrame frame) {
    rig.clocks->Advance(40 * kMillisecond);
    rig.monitor->inbox()->OfferDepth(rig.binding, 0, std::move(frame));
    rig.monitor->Step();
  };
  const auto now = [&] { return rig.clocks->stamp_ns + 40 * kMillisecond; };
  offer(test::Frame(now(), rig.transforms, 1000, "other_frame"));
  auto encoding = test::Frame(now(), rig.transforms);
  encoding.encoding = "rgb8";
  offer(std::move(encoding));
  auto device = test::Frame(now(), rig.transforms);
  device.payload = std::make_shared<test::FakePayload>(nullptr, 32);
  offer(std::move(device));
  auto huge = test::Frame(now(), rig.transforms);
  huge.payload = std::make_shared<test::FakePayload>(nullptr, kMaxDepthImageBytes + 1);
  offer(std::move(huge));
  offer(test::Frame(now() + 5 * kSecond, rig.transforms));   // ahead of the clock
  offer(test::Frame(now() - 20 * kSecond, rig.transforms));  // older than TF keeps
  offer(test::Frame(0, rig.transforms));                     // malformed
  const auto camera = rig.Camera();
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kFrameMismatch)], 1U);
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kInvalidImage)], 2U);
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kDeviceCopyFailed)], 1U);
  EXPECT_EQ(camera.dropped[Index(FrameDrop::kInvalidStamp)], 3U);
  EXPECT_EQ(camera.integrated, 0U);
}

TEST(OccupancyMonitor, CameraInfoMustDescribeTheOpticalFrameAsAMonocularProjection) {
  Rig rig;
  rig.monitor->inbox()->OfferCameraInfo(rig.binding, 0, test::Info("cam_color_optical"));
  rig.Offer();
  auto stereo = test::Info();
  stereo.monocular = false;
  rig.monitor->inbox()->OfferCameraInfo(rig.binding, 0, stereo);
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kCameraInfoMismatch)], 2U);
}

TEST(OccupancyMonitor, AnUntrustedCameraIntegratesNothing) {
  auto settings = test::Settings();
  settings.cameras[0].pose_trusted = false;
  Rig rig(settings);
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kPoseNotCalibrated)], 1U);
}

TEST(OccupancyMonitor, AMovingMountIsSkippedWhileFasterThanItsLimits) {
  auto settings = test::Settings();
  settings.cameras[0].moving_mount = true;
  settings.cameras[0].max_speed_m_s = 0.2;
  Rig rig(settings);
  double speed = 1.0;  // m/s along x
  rig.transforms->at = [&](const std::string &source, std::int64_t stamp)
      -> std::optional<core::Pose3DTO> {
    if (source == "link") return core::Pose3DTO{{1.5, 1.5, -1.5}, {}};
    return core::Pose3DTO{
        {speed * static_cast<double>(stamp - 100 * kSecond) * 1e-9, 0.0, 0.0}, {}};
  };
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kCameraMoving)], 1U);
  speed = 0.1;
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 1U);
}

TEST(OccupancyMonitor, ClearEmptiesTheMapAndFencesOlderImages) {
  Rig rig;
  rig.Offer();
  ASSERT_NE(rig.monitor->Read().snapshot->collision, nullptr);
  const auto taken = rig.clocks->stamp_ns;
  rig.clocks->Advance(10 * kMillisecond);
  EXPECT_EQ(rig.monitor->RequestClear(), 1U);
  EXPECT_EQ(rig.monitor->AppliedClear(), 0U);  // accepted, not yet applied
  // An image taken before the Clear but delivered after it.
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(taken, rig.transforms));
  rig.monitor->Step();
  EXPECT_EQ(rig.monitor->AppliedClear(), 1U);
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kCleared)], 1U);
  EXPECT_EQ(rig.drops->state_changes, 2);  // the publication and the Clear
  // Past the camera's next admission (30 Hz: one image per 33 ms is taken,
  // a dropped one too).
  rig.clocks->Advance(30 * kMillisecond);
  rig.Offer();  // after the Clear: published at once again
  EXPECT_NE(rig.monitor->Read().snapshot->collision, nullptr);
}

TEST(OccupancyMonitor, AClearBeforeTheFirstImageFencesDelayedImages) {
  Rig rig;
  const auto taken = rig.clocks->stamp_ns;
  rig.clocks->Advance(10 * kMillisecond);
  rig.monitor->RequestClear();
  rig.monitor->Step();
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(taken, rig.transforms));
  rig.monitor->Step();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kCleared)], 1U);
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
}

TEST(OccupancyMonitor, ARefusedClearAppliesOnThePinReleaseNotOnATimer) {
  // Current and next only: a reader pinning the old revision blocks a Clear.
  Rig rig(test::Settings(), 0);
  auto pinned = rig.monitor->Read().snapshot;  // revision 0
  rig.Offer();                              // revision 1 (current)
  rig.clocks->Advance(100 * kMillisecond);
  rig.Offer();  // pending, unpublished
  const auto revision = rig.monitor->Read().snapshot->revision;
  rig.monitor->RequestClear();
  EXPECT_FALSE(rig.monitor->Step().has_value());  // no timer: waits for a release
  EXPECT_EQ(rig.monitor->Status().clear_refusals, 1U);
  EXPECT_EQ(rig.monitor->AppliedClear(), 0U);
  // Past the publication period: the pending input still is not published,
  // and a newer image waits.
  rig.clocks->Advance(kSecond);
  rig.Offer();
  EXPECT_EQ(rig.monitor->Read().snapshot->revision, revision);
  EXPECT_EQ(rig.monitor->AppliedClear(), 0U);
  EXPECT_EQ(rig.Camera().integrated, 2U);
  // The reader releases its pin: that wakes the owner (no time passes),
  // whose next pass applies the Clear, drops the waiting image, and the
  // next image publishes at once.
  const auto armed = rig.monitor->WakeSequence();
  pinned.reset();
  EXPECT_NE(rig.monitor->WakeSequence(), armed);
  rig.monitor->Step();
  EXPECT_EQ(rig.monitor->AppliedClear(), 1U);
  // No capacity wait any more: a later release wakes nobody.
  auto later = rig.monitor->Read().snapshot;
  const auto idle = rig.monitor->WakeSequence();
  later.reset();
  EXPECT_EQ(rig.monitor->WakeSequence(), idle);
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kCleared)], 1U);
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
  rig.clocks->Advance(10 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 3U);
  EXPECT_NE(rig.monitor->Read().snapshot->collision, nullptr);
}

/// A refused PublishDue: the old revision pinned with pool size two.
struct RefusedPublication {
  RefusedPublication() : rig(test::Settings(), 0) {
    pinned = rig.monitor->Read().snapshot;  // revision 0
    rig.Offer();                            // revision 1, stamp t
    rig.clocks->Advance(100 * kMillisecond);
    rig.Offer();  // pending
    rig.clocks->Advance(500 * kMillisecond);
    // Due at t + 0.5 s: refused; no timer, it waits for a pin release.
    EXPECT_FALSE(rig.monitor->Step().has_value());
    EXPECT_EQ(rig.monitor->Status().publish_refusals, 1U);
  }
  Rig rig;
  occupancy_map::SnapshotPin pinned;
};

TEST(OccupancyMonitor, ABlockedOwnerNeverWakesItself) {
  // DX-4830 (2): a refused publication waits for a release; the owner's own
  // passes look at the map without pins, so they move no wake word.
  RefusedPublication refused;
  auto &rig = refused.rig;
  const auto armed = rig.monitor->WakeSequence();
  EXPECT_FALSE(rig.monitor->Step().has_value());
  EXPECT_FALSE(rig.monitor->Step().has_value());
  EXPECT_EQ(rig.monitor->WakeSequence(), armed);
  EXPECT_EQ(rig.monitor->Status().publish_refusals, 3U);
}

TEST(OccupancyMonitor, CommandsUnderTheHostsLocksMakeNoSyscall) {
  // DX-4830 (4): Install's ResetForLoad and SetMask only change memory;
  // the host wakes the owner after its locks.
  Rig rig;
  const auto armed = rig.monitor->WakeSequence();
  rig.monitor->ResetForLoad();
  ASSERT_EQ(rig.monitor->SetMask(1, test::Checked(test::Mask(1))),
            roboplan_backend::OccupancyMaskRefusal::kNone);
  EXPECT_EQ(rig.monitor->WakeSequence(), armed);
  rig.monitor->WakeOwner();
  EXPECT_NE(rig.monitor->WakeSequence(), armed);
}

TEST(OccupancyMonitor, MaskOnlyUpdatesWhileIdleRetainNothingButTheLatest) {
  // DX-4831: cameras off, no expiry, no other command; the world owner
  // commits masks (and a stale one) and wakes the owner after its locks.
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  rig.monitor->SetIntegrating(false);
  rig.monitor->Start();
  std::vector<std::weak_ptr<const roboplan_backend::OccupancyMask>> committed;
  std::weak_ptr<const roboplan_backend::OccupancyMask> stale;
  for (std::uint64_t revision = 2; revision != 12; ++revision) {
    auto mask = test::Mask(revision);
    committed.push_back(mask);
    ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(std::move(mask))),
              OccupancyMaskRefusal::kNone);
    rig.monitor->WakeOwner();  // IOccupancyMapControl::AfterCommit
    if (revision == 6) {
      auto old = test::Mask(1);
      stale = old;
      ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(std::move(old))),
                OccupancyMaskRefusal::kStale);
      rig.monitor->WakeOwner();
    }
  }
  const auto released = [&] {
    if (!stale.expired()) return false;
    for (std::size_t index = 0; index + 1 < committed.size(); ++index)
      if (!committed[index].expired()) return false;
    return true;
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!released() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  EXPECT_TRUE(released());
  EXPECT_FALSE(committed.back().expired());  // the mask in force
  rig.monitor->Stop();
}

TEST(OccupancyMonitor, AStaleMaskIsReleasedByTheOwnerNotTheCaller) {
  // No owner thread: the stale mask's last owner is the inbox until the
  // owner's next pass.
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(5))), OccupancyMaskRefusal::kNone);
  std::weak_ptr<const roboplan_backend::OccupancyMask> stale;
  {
    auto old = test::Mask(2);
    stale = old;
    ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(std::move(old))),
              OccupancyMaskRefusal::kStale);
  }
  EXPECT_FALSE(stale.expired());  // not destroyed on SetMask's caller
  rig.monitor->Step();
  EXPECT_TRUE(stale.expired());
}

TEST(OccupancyMonitor, ARefusedMaskIsReportedOnTheWakeAloneWhileIdle) {
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  rig.monitor->SetIntegrating(false);
  rig.monitor->Start();
  auto incomplete = test::Mask(3);
  incomplete->required_ids.push_back("link/1");
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(std::move(incomplete))),
            OccupancyMaskRefusal::kIncomplete);
  rig.monitor->WakeOwner();
  rig.monitor->Stop();  // joins after the owner's pass
  ASSERT_EQ(rig.drops->mask_refusals.size(), 1U);
  EXPECT_EQ(rig.drops->mask_refusals[0].second, 3U);
}

TEST(OccupancyMonitor, APublishingInsertRetiresTheRefusedPublicationsRetry) {
  RefusedPublication refused;
  auto &rig = refused.rig;
  refused.pinned.reset();
  rig.clocks->Advance(kMillisecond);
  // Due by its stamp: the Insert publishes; nothing is left to retry.
  const auto deadline = rig.Offer();
  EXPECT_EQ(rig.monitor->Status().publications, 2U);
  EXPECT_FALSE(deadline.has_value());
  rig.clocks->Advance(10 * kMillisecond);
  EXPECT_FALSE(rig.monitor->Step().has_value());
}

TEST(OccupancyMonitor, ARefusedPublicationIsRetriedOnThePinReleaseWithoutANewImage) {
  RefusedPublication refused;
  auto &rig = refused.rig;
  rig.clocks->steady_ns += kSecond;  // time alone retries nothing
  EXPECT_FALSE(rig.monitor->Step().has_value());
  EXPECT_EQ(rig.monitor->Status().publish_refusals, 2U);
  const auto armed = rig.monitor->WakeSequence();
  refused.pinned.reset();
  EXPECT_NE(rig.monitor->WakeSequence(), armed);
  EXPECT_FALSE(rig.monitor->Step().has_value());  // published: nothing pending
  EXPECT_EQ(rig.monitor->Status().publications, 2U);
  EXPECT_EQ(rig.monitor->Status().publish_refusals, 2U);
}

TEST(OccupancyMonitor, OneStampSampleDecidesDueAndTheNextWake) {
  Rig rig;
  rig.Offer();  // published at t
  const auto published = rig.monitor->Status().cameras[0].last_integrated_stamp_ns;
  rig.clocks->Advance(100 * kMillisecond);
  rig.Offer();  // pending, due at t + 0.5 s
  // No further input; the stamp clock crosses the due time right after the
  // pass's one sample (no Clear pending: publication's only).
  rig.clocks->stamp_ns = published + 500 * kMillisecond - 1;
  rig.clocks->stamp_step_ns = 1;
  const auto deadline = rig.monitor->Step();
  ASSERT_TRUE(deadline.has_value());  // never lost
  EXPECT_LE(*deadline, rig.clocks->steady_ns + kMillisecond);
  rig.clocks->stamp_step_ns = 0;
  rig.monitor->Step();
  EXPECT_EQ(rig.monitor->Status().publications, 2U);
}

TEST(OccupancyMonitor, ARefusedPublicationWaitsForItsDueTimeAfterTheClockStepsBack) {
  RefusedPublication refused;
  auto &rig = refused.rig;
  // The stamp clock steps back 0.2 s (not due any more); the retry time
  // passes on the steady clock.
  rig.clocks->stamp_ns -= 200 * kMillisecond;
  rig.clocks->steady_ns += 10 * kMillisecond;
  const auto deadline = rig.monitor->Step();
  ASSERT_TRUE(deadline.has_value());
  // Due again 0.1 s from now by the stamp clock: no wake before.
  EXPECT_EQ(*deadline, rig.clocks->steady_ns + 100 * kMillisecond);
  EXPECT_EQ(rig.monitor->Status().publish_refusals, 1U);
}

TEST(OccupancyMonitor, ExpiryChecksBackOffWhileTheStampClockStandsStill) {
  auto settings = test::Settings();
  settings.retention_s = 5.0;
  Rig rig(settings);
  rig.Offer();  // occupied
  std::int64_t wait = 0;
  for (int step = 0; step != 4; ++step) {
    rig.clocks->steady_ns += 500 * kMillisecond;  // a paused simulation
    const auto deadline = rig.monitor->Step();
    ASSERT_TRUE(deadline.has_value());
    EXPECT_GE(*deadline - rig.clocks->steady_ns, wait);
    wait = *deadline - rig.clocks->steady_ns;
  }
  EXPECT_EQ(wait, kSecond);
}

TEST(OccupancyMonitor, ALoadExposesAnEmptyMapAtOnce) {
  Rig rig;
  rig.Offer();
  ASSERT_NE(rig.monitor->Read().snapshot->collision, nullptr);
  rig.clocks->Advance(10 * kMillisecond);
  rig.monitor->ResetForLoad();
  // Before the owner runs: empty, and the mask is gone.
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
  EXPECT_EQ(rig.monitor->Read().snapshot->revision, 0U);
  EXPECT_EQ(rig.monitor->Read().incarnation, 1U);
  EXPECT_EQ(rig.monitor->Read().snapshot, rig.monitor->Empty());
  EXPECT_FALSE(rig.monitor->Status().masked);
  rig.monitor->Step();
  EXPECT_GT(rig.monitor->Read().snapshot->revision, 0U);  // the owner's empty revision
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
}

TEST(OccupancyMonitor, AStampClockBehindTheMapKeepsItAndRefusesImagesUntilAClear) {
  Rig rig;
  rig.Offer();
  ASSERT_NE(rig.monitor->Read().snapshot->collision, nullptr);
  rig.clocks->stamp_ns = 3 * kSecond;  // a simulation reset
  // Past the camera's next admission (30 Hz: one image per 33 ms is taken,
  // a dropped one too).
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kInvalidStamp)], 1U);
  EXPECT_NE(rig.monitor->Read().snapshot->collision, nullptr);  // kept
  rig.monitor->RequestClear();  // the operator's Clear
  rig.monitor->Step();
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 2U);
}

TEST(OccupancyMonitor, ALoadRetainingTheMapAtALowerStampIntegratesAgain) {
  Rig rig;
  rig.Offer();
  rig.clocks->stamp_ns = 3 * kSecond;  // the simulation restarted
  rig.monitor->ResetForLoad();         // the retained map's Load
  const auto incarnation = rig.monitor->Read().incarnation;
  ASSERT_EQ(rig.monitor->SetMask(incarnation, test::Checked(test::Mask(1, rig.clocks->stamp_ns))),
            roboplan_backend::OccupancyMaskRefusal::kNone);
  rig.monitor->Step();  // applies the Load's emptying at 3 s
  // Past the camera's next admission (30 Hz: one image per 33 ms is taken,
  // a dropped one too).
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  // Integration on restarts at the new epoch (not superseded by the old
  // `integrating since`).
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 0U);
  EXPECT_EQ(rig.Camera().integrated, 2U);
}

TEST(OccupancyMonitor, AClearAfterTheClockRanBackDropsAMaskOfTheOldDomain) {
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2, rig.clocks->stamp_ns))),
            OccupancyMaskRefusal::kNone);
  rig.clocks->Advance(10 * kMillisecond);
  rig.Offer();
  rig.clocks->stamp_ns = 3 * kSecond;  // a simulation reset
  rig.monitor->RequestClear();
  rig.monitor->Step();
  // Valid only from 100 s: never re-dated, dropped (reported as stale).
  EXPECT_FALSE(rig.monitor->Status().masked);
  ASSERT_EQ(rig.drops->mask_refusals.size(), 1U);
  EXPECT_EQ(rig.drops->mask_refusals[0].first, OccupancyMaskRefusal::kStale);
  EXPECT_EQ(rig.drops->mask_refusals[0].second, 2U);
  // The world's mask set again for the new domain: images integrate.
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2, rig.clocks->stamp_ns))),
            OccupancyMaskRefusal::kNone);
  // Past the camera's next admission (30 Hz: one image per 33 ms is taken,
  // a dropped one too).
  rig.clocks->Advance(40 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 2U);
}

TEST(OccupancyMonitor, ADroppedOldDomainMaskAsksTheWorldOwnerToReissueIt) {
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  int requests = 0;
  rig.monitor->SetMaskRequest([&] { ++requests; });
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2, rig.clocks->stamp_ns))),
            OccupancyMaskRefusal::kNone);
  rig.monitor->Step();
  EXPECT_EQ(requests, 0);
  rig.clocks->stamp_ns = 3 * kSecond;  // a simulation reset
  rig.monitor->RequestClear();
  rig.monitor->Step();
  EXPECT_FALSE(rig.monitor->Status().masked);
  EXPECT_EQ(requests, 1);  // on the owner, after the stale report
  // A Clear that keeps the mask asks for nothing.
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2, rig.clocks->stamp_ns))),
            OccupancyMaskRefusal::kNone);
  rig.monitor->RequestClear();
  rig.monitor->Step();
  EXPECT_EQ(requests, 1);
}

TEST(OccupancyMonitor, AnOldClearOverlappingANewLoadLeavesTheNewWorldToItsOwnClear) {
  using roboplan_backend::OccupancyMaskRefusal;
  // The old world runs on a clock at 3 s; the new Load (a restarted
  // simulation on another clock) at 100 s, with its mask valid from then.
  Rig rig;
  rig.clocks->stamp_ns = 3 * kSecond;
  rig.monitor->RequestClear();
  rig.monitor->Step();
  ASSERT_EQ(rig.monitor->Read().incarnation, 0U);
  int requests = 0;
  rig.monitor->SetMaskRequest([&] { ++requests; });
  rig.monitor->RequestClear();
  // The Load and its mask land after the old Clear captured incarnation 0,
  // as it samples its stamp.
  rig.clocks->before_stamp = [&] {
    rig.clocks->stamp_ns = 3 * kSecond + 10 * kMillisecond;
    const auto old_stamp = rig.clocks->stamp_ns;
    rig.monitor->ResetForLoad();
    ASSERT_EQ(rig.monitor->SetMask(1, test::Checked(test::Mask(7, 100 * kSecond))),
              OccupancyMaskRefusal::kNone);
    rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(100 * kSecond, rig.transforms));
    // The old Clear reads the old clock; the new world's own Clear the new.
    rig.clocks->before_stamp = [&] { rig.clocks->stamp_ns = 100 * kSecond; };
    rig.clocks->stamp_ns = old_stamp;
  };
  rig.monitor->Step();
  // The new mask is not dropped against the old stamp, nothing is
  // re-asked, and Read serves the new incarnation's emptied map.
  const auto status = rig.monitor->Status();
  EXPECT_TRUE(status.masked);
  EXPECT_EQ(status.mask_world_revision, 7U);
  EXPECT_EQ(status.clear_applied, status.clear_requested);
  EXPECT_EQ(requests, 0);
  EXPECT_TRUE(rig.drops->mask_refusals.empty());
  EXPECT_EQ(rig.monitor->Read().incarnation, 1U);
  EXPECT_NE(rig.monitor->Read().snapshot, rig.monitor->Empty());
  // The new world integrates on its clock.
  rig.clocks->stamp_ns = 100 * kSecond + 20 * kMillisecond;
  rig.clocks->steady_ns += kSecond;
  rig.Offer();
  EXPECT_EQ(rig.Camera().integrated, 1U);
}

TEST(OccupancyMonitor, ARefusedOldClearKeepsTheNewLoadGatedUntilItsOwnClear) {
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig(test::Settings(), 0);
  auto pinned = rig.monitor->Read().snapshot;  // revision 0
  rig.Offer();                                // revision 1 (current)
  rig.monitor->RequestClear();
  rig.clocks->before_stamp = [&] {
    rig.monitor->ResetForLoad();
    ASSERT_EQ(rig.monitor->SetMask(1, test::Checked(test::Mask(7))), OccupancyMaskRefusal::kNone);
  };
  EXPECT_FALSE(rig.monitor->Step().has_value());  // refused: waits for a release
  EXPECT_EQ(rig.monitor->Status().clear_refusals, 1U);
  // The new Load stays gated: empty, new incarnation, its mask kept.
  EXPECT_EQ(rig.monitor->Read().snapshot, rig.monitor->Empty());
  EXPECT_EQ(rig.monitor->Read().incarnation, 1U);
  EXPECT_TRUE(rig.monitor->Status().masked);
  // Images of the new incarnation are not integrated before its Clear.
  rig.clocks->Advance(10 * kMillisecond);
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, test::Frame(rig.clocks->stamp_ns, rig.transforms));
  EXPECT_FALSE(rig.monitor->Step().has_value());
  EXPECT_EQ(rig.Camera().integrated, 1U);
  // The release applies the newest request: the new Load's Clear.
  pinned.reset();
  rig.monitor->Step();
  EXPECT_EQ(rig.monitor->AppliedClear(), 1U);
  EXPECT_EQ(rig.monitor->Status().clear_applied, rig.monitor->Status().clear_requested);
  EXPECT_NE(rig.monitor->Read().snapshot, rig.monitor->Empty());
  EXPECT_TRUE(rig.monitor->Status().masked);
}

TEST(OccupancyMonitor, IntegrationOffAndOnDuringDeprojectionSupersedesTheImage) {
  Rig rig;
  bool once = true;
  rig.transforms->at = [&](const std::string &source,
                           std::int64_t) -> std::optional<core::Pose3DTO> {
    if (source != "link") return core::Pose3DTO{};
    if (std::exchange(once, false)) {
      rig.monitor->SetIntegrating(false);
      rig.clocks->Advance(kMillisecond);
      rig.monitor->SetIntegrating(true);  // on again: a new integration start
    }
    return core::Pose3DTO{{1.5, 1.5, -1.5}, {}};
  };
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 1U);
  EXPECT_EQ(rig.Camera().integrated, 0U);
}

TEST(OccupancyMonitor, ALoadReleasesItsDroppedMaskAndImagesOnTheOwner) {
  Rig rig;
  std::weak_ptr<const roboplan_backend::OccupancyMask> mask;
  {
    auto set = test::Mask(2);
    mask = set;
    ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(std::move(set))),
              roboplan_backend::OccupancyMaskRefusal::kNone);
  }
  auto bytes = test::Millimetres(4, 4, 1000);
  std::weak_ptr<const std::vector<std::uint8_t>> payload = bytes;
  auto frame = test::Frame(rig.clocks->stamp_ns, rig.transforms);
  frame.payload = std::make_shared<test::FakePayload>(std::move(bytes));
  rig.monitor->inbox()->OfferDepth(rig.binding, 0, std::move(frame));
  rig.monitor->ResetForLoad();  // the host's Install, under its locks
  EXPECT_FALSE(mask.expired());  // not released on the caller
  EXPECT_FALSE(payload.expired());
  rig.monitor->Step();
  EXPECT_TRUE(mask.expired());  // released by the owner
  EXPECT_TRUE(payload.expired());
}

TEST(OccupancyMonitor, OnlyReleasesWakeAWaitingClearWithoutImages) {
  // The real owner thread, no camera traffic at all: a Clear refused for
  // capacity completes on the pin release alone.
  Rig rig(test::Settings(), 0);
  auto pinned = rig.monitor->Read().snapshot;
  rig.Offer();
  rig.monitor->Start();
  rig.monitor->RequestClear();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (rig.monitor->Status().clear_refusals == 0U && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  ASSERT_EQ(rig.monitor->AppliedClear(), 0U);
  pinned.reset();
  while (rig.monitor->AppliedClear() == 0U && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  EXPECT_EQ(rig.monitor->AppliedClear(), 1U);
  EXPECT_EQ(rig.monitor->Status().wake_error, 0);
  rig.monitor->Stop();
}

TEST(OccupancyMonitor, RecoverOfAFailedOwnerStartsANewOwnerWithAnEmptyMap) {
  // OD-649 D8. The world's mask and an image are in the map; the owner
  // thread fails; commands accepted meanwhile wait; the restart joins the
  // ended thread and a new owner empties the map, asks for the mask again
  // and integrates under the mask set for it.
  using roboplan_backend::OccupancyMaskRefusal;
  Rig rig;
  rig.Offer();
  ASSERT_NE(rig.monitor->Read().snapshot->collision, nullptr);
  const auto before = rig.monitor->Status();
  std::atomic<int> requests{0};
  std::atomic<std::thread::id> requested_on{};
  rig.monitor->SetMaskRequest([&] {
    requested_on.store(std::this_thread::get_id());
    ++requests;
  });
  EXPECT_FALSE(rig.monitor->RestartFailedOwner());  // a running owner is kept
  rig.monitor->Start();
  OccupancyMonitorTestAccess::FailOwner(*rig.monitor, EINVAL, 7 * kSecond);
  ASSERT_EQ(rig.monitor->Status().wake_error, EINVAL);
  // While no owner runs: a Clear and a newer world's mask are accepted and
  // wait in the inbox (the host's mask authority sends nothing meanwhile).
  EXPECT_EQ(rig.monitor->RequestClear(), 1U);
  std::weak_ptr<const roboplan_backend::OccupancyMask> waiting;
  {
    auto mask = test::Mask(2);
    waiting = mask;
    ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(std::move(mask))), OccupancyMaskRefusal::kNone);
  }
  EXPECT_EQ(rig.monitor->AppliedClear(), 0U);
  ASSERT_TRUE(rig.monitor->RestartFailedOwner());
  EXPECT_FALSE(rig.monitor->RestartFailedOwner());  // once per failure
  // The new owner applies the waiting Clear and its own, then asks for the
  // mask; the dropped mask is released there, never on this thread.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((rig.monitor->AppliedClear() != 2U || requests.load() == 0 || !waiting.expired()) &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  rig.monitor->Stop();  // the test steps by hand from here
  EXPECT_EQ(rig.monitor->AppliedClear(), 2U);
  EXPECT_EQ(requests.load(), 1);
  EXPECT_NE(requested_on.load(), std::this_thread::get_id());
  EXPECT_TRUE(waiting.expired());
  auto status = rig.monitor->Status();
  EXPECT_EQ(status.wake_error, 0);
  EXPECT_EQ(status.owner_restarts, 1U);
  EXPECT_FALSE(status.masked);  // fail closed until the mask is set again
  // The Load's incarnation stays (the host's masks and planner feed keep
  // their binding); the emptied map is a newer revision.
  EXPECT_EQ(status.incarnation, before.incarnation);
  EXPECT_GT(status.revision, before.revision);
  const auto view = rig.monitor->Read();
  EXPECT_EQ(view.incarnation, before.incarnation);
  EXPECT_EQ(view.snapshot->collision, nullptr);
  // The mask asked for (the committed world's, reissued) is set; the map
  // works again.
  ASSERT_EQ(rig.monitor->SetMask(0, test::Checked(test::Mask(2))), OccupancyMaskRefusal::kNone);
  rig.clocks->Advance(200 * kMillisecond);  // past the camera's next admission
  rig.Offer();
  status = rig.monitor->Status();
  EXPECT_TRUE(status.masked);
  EXPECT_EQ(status.cameras[0].integrated, before.cameras[0].integrated + 1U);
  EXPECT_NE(rig.monitor->Read().snapshot->collision, nullptr);
}

TEST(OwnerWake, AFailedWaitReturnsItsErrorAtOnce) {
  OwnerWake wake;
  const auto armed = wake.Arm();
  // An invalid deadline (tv_nsec out of range): EINVAL, returned at once
  // (no retry, no sleep: the owner ends on it).
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  const auto start = static_cast<std::int64_t>(now.tv_sec) * kSecond + now.tv_nsec;
  EXPECT_EQ(wake.Wait(armed, -1), EINVAL);
  clock_gettime(CLOCK_MONOTONIC, &now);
  const auto end = static_cast<std::int64_t>(now.tv_sec) * kSecond + now.tv_nsec;
  EXPECT_LT(end - start, 50 * kMillisecond);
  // A timed-out wait is no error.
  EXPECT_EQ(wake.Wait(armed, end + kMillisecond), 0);
}

TEST(OccupancyMonitor, AnImageInFlightWhenIntegrationTurnsOffIsNotInserted) {
  Rig rig;
  bool once = true;
  rig.transforms->at = [&](const std::string &source,
                           std::int64_t) -> std::optional<core::Pose3DTO> {
    if (source != "link") return core::Pose3DTO{};
    if (std::exchange(once, false)) rig.monitor->SetIntegrating(false);
    return core::Pose3DTO{{1.5, 1.5, -1.5}, {}};
  };
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 1U);
  EXPECT_EQ(rig.Camera().integrated, 0U);
  EXPECT_EQ(rig.monitor->Read().snapshot->collision, nullptr);
}

TEST(OccupancyMonitor, TheOwnerThreadAppliesABlockedClearOnTheRelease) {
  // The real owner thread: the Clear is refused while every slot is
  // pinned, and applied on the release, with no clock moving (no timer).
  for (int round = 0; round != 20; ++round) {
    Rig rig(test::Settings(), 0);
    auto pinned = rig.monitor->Read().snapshot;
    rig.Offer();
    rig.monitor->Start();
    rig.monitor->RequestClear();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (rig.monitor->Status().clear_refusals == 0U &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    ASSERT_EQ(rig.monitor->AppliedClear(), 0U);
    // Released from another thread, at a varying point of the owner's
    // refusal-to-sleep window.
    std::thread reader([&pinned, round] {
      for (int spin = 0; spin != round * 50; ++spin) std::this_thread::yield();
      pinned.reset();
    });
    while (rig.monitor->AppliedClear() == 0U && std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    reader.join();
    EXPECT_EQ(rig.monitor->AppliedClear(), 1U) << "round " << round;
    rig.monitor->Stop();
  }
}

TEST(OccupancyMonitor, ARetiredBindingDeliversNothingAndLooksStale) {
  Rig rig;
  const auto old_binding = rig.binding;
  ASSERT_TRUE(rig.monitor->inbox()
                  ->OfferDepth(old_binding, 0, test::Frame(rig.clocks->stamp_ns, rig.transforms))
                  .accepted);
  ASSERT_TRUE(rig.Camera().last_received_ns.has_value());
  const auto binding = rig.monitor->inbox()->ReserveBinding();
  rig.monitor->inbox()->ActivateBinding(binding);  // retires the queued image and camera_info
  EXPECT_FALSE(rig.Camera().last_received_ns.has_value());  // stale until its own image
  // Late callbacks of the old binding, before the new one's first image.
  rig.monitor->inbox()->OfferCameraInfo(old_binding, 0, test::Info());
  EXPECT_FALSE(rig.monitor->inbox()
                   ->OfferDepth(old_binding, 0, test::Frame(rig.clocks->stamp_ns, rig.transforms))
                   .accepted);
  EXPECT_FALSE(rig.Camera().last_received_ns.has_value());
  EXPECT_EQ(rig.Camera().received, 1U);
  rig.monitor->Step();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kSuperseded)], 1U);
  EXPECT_EQ(rig.Camera().integrated, 0U);
  rig.binding = binding;
  rig.clocks->Advance(10 * kMillisecond);
  rig.Offer();
  EXPECT_EQ(rig.Camera().dropped[Index(FrameDrop::kNoCameraInfo)], 1U);  // retired too
}

TEST(OccupancyMonitor, CamerasAreServicedInRotatingOrderAtTheirRate) {
  auto settings = test::Settings();
  auto second = settings.cameras[0];
  second.component_id = "cam2";
  settings.cameras.push_back(second);
  settings.cameras[0].max_rate_hz = 10.0;
  Rig rig(settings);
  rig.monitor->inbox()->OfferDepth(rig.binding, 0,
                                   test::Frame(rig.clocks->stamp_ns, rig.transforms));
  rig.monitor->inbox()->OfferDepth(rig.binding, 1,
                                   test::Frame(rig.clocks->stamp_ns, rig.transforms));
  rig.monitor->Step();
  EXPECT_EQ(rig.Camera(0).integrated, 1U);
  EXPECT_EQ(rig.Camera(1).integrated, 1U);
  rig.clocks->Advance(10 * kMillisecond);
  rig.monitor->inbox()->OfferDepth(rig.binding, 0,
                                   test::Frame(rig.clocks->stamp_ns, rig.transforms));
  const auto deadline = rig.monitor->Step();
  // Camera 0 waits for its next admission (10 Hz); its image stays queued.
  EXPECT_EQ(rig.Camera(0).integrated, 1U);
  ASSERT_TRUE(deadline.has_value());
  EXPECT_LE(*deadline, rig.clocks->steady_ns + 90 * kMillisecond);
  rig.clocks->Advance(90 * kMillisecond);
  rig.monitor->Step();
  EXPECT_EQ(rig.Camera(0).integrated, 2U);
}

TEST(OccupancyMonitor, ACallbackOutlivingTheMonitorHoldsOnlyTheInbox) {
  Rig rig;
  const auto inbox = rig.monitor->inbox();
  rig.monitor->Start();
  rig.monitor.reset();  // stops and joins the owner
  inbox->OfferDepth(rig.binding, 0, test::Frame(rig.clocks->stamp_ns, rig.transforms));
  SUCCEED();
}

}  // namespace
}  // namespace manyforge::occupancy_monitor
