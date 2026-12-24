#include <manyforge_roboplan/geometric_contact_input_provider.hpp>

#include <gtest/gtest.h>
#include <manyforge_core/io_signal_ingress.hpp>
#include <manyforge_core/io_signal_subsystem.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>

#include <algorithm>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {
const core::InterruptSourceId kSource("geometric.contact");
const core::IoSourceIncarnation kIncarnation("activation.1");
const core::IoSignalId kSignal{core::ControllableComponentId("sensor.contact"),
                               "contact"};
const core::CollisionBodyId kEndpoint(
    "component/robot.arm/model/arm/body/tool/collision/0");
const core::CollisionBodyId kRobotBody(
    "component/robot.arm/model/arm/body/flange/collision/0");
const core::CollisionBodyId kTarget("scene/fixture.target/shape/0");

core::IoSignalDescriptorDTO descriptor(core::Duration age = 25) {
  return {kSignal, kSource, core::IoSignalValueType::kBoolean,
          core::IoSignalDirection::kInput, core::IoSignalUpdateMode::kSampled,
          core::IoTransitionCapability::kSampledOnly,
          {core::IoFreshnessMode::kSampleAge, age}, std::nullopt,
          core::IoSignalLivenessMode::kPeriodic};
}

core::CollisionPairId pair(const core::CollisionBodyId &endpoint = kEndpoint) {
  return kTarget < endpoint ? core::CollisionPairId{kTarget, endpoint}
                            : core::CollisionPairId{endpoint, kTarget};
}

class Publisher final : public core::ICollisionWorldSnapshotPublisher {
public:
  explicit Publisher(core::RuntimeCollisionQueryBundlePtr value)
      : value_(std::move(value)) {}
  core::CollisionWorldSnapshotPtr snapshot() const override {
    return value_->world;
  }
  core::RuntimeCollisionQueryBundlePtr
  published_runtime_collision_query_bundle() const override {
    return value_;
  }
private:
  core::RuntimeCollisionQueryBundlePtr value_;
};

class Engine final : public core::ICollisionQueryEngine {
public:
  explicit Engine(const core::CollisionBodyId &endpoint = kEndpoint) {
    capability_.runtime_query_max_joints = 8;
    capability_.runtime_query_max_world_bodies = 8;
    capability_.runtime_query_max_collision_pairs = 16;
    pair_ = pair(endpoint);
    observation_.pair = &pair_;
  }
  const core::CollisionEngineCapabilityDescriptor &capability() const override {
    return capability_;
  }
  core::CollisionResult check(const core::CollisionWorldSnapshot &,
                              const core::CollisionQuery &,
                              const core::CollisionPolicySnapshot &,
                              const core::CollisionCancellationToken &) override {
    return {};
  }
  core::RuntimeCollisionQueryPrepareStatus prepare_runtime_query(
      std::span<const std::string> names) noexcept override {
    prepared_names.assign(names.begin(), names.end());
    return core::RuntimeCollisionQueryPrepareStatus::kReady;
  }
  core::RuntimeCollisionQueryPrepareStatus prepare_runtime_snapshot(
      const core::CollisionWorldSnapshot &) noexcept override {
    return snapshot_ready ? core::RuntimeCollisionQueryPrepareStatus::kReady
                          : core::RuntimeCollisionQueryPrepareStatus::kEngineError;
  }
  core::RuntimeCollisionQueryResultView check_runtime(
      const core::CollisionWorldSnapshot &,
      const core::RuntimeCollisionQueryRequest &request) noexcept override {
    positions.assign(request.positions_rad.begin(), request.positions_rad.end());
    state_time = request.state_time_ns;
    distance_mode = request.distance_request_mode;
    distance_pairs.assign(request.selected_distance_pairs.begin(),
                          request.selected_distance_pairs.end());
    observation_.signed_clearance_m = signed_clearance;
    ++queries;
    {
      std::unique_lock lock(block_mutex);
      entered = true;
      block_cv.notify_all();
      block_cv.wait(lock, [&] { return !block; });
    }
    if (clock && duration > 0)
      clock->advance(duration);
    return {status,
            failure,
            failure == core::RuntimeCollisionQueryFailureReason::kNone
                ? core::CollisionEngineStatus::kOk
                : core::CollisionEngineStatus::kDiagnosticIncomplete,
            duration,
            status == core::RuntimeCollisionQueryStatus::kCollision
                ? std::span<const core::RuntimeCollisionPairObservation>(
                      &observation_, 1)
                : std::span<const core::RuntimeCollisionPairObservation>{},
            {},
            std::nullopt,
            {}};
  }
  std::string engine_id() const override { return "test"; }
  std::string engine_version() const override { return "1"; }

  core::CollisionEngineCapabilityDescriptor capability_;
  core::RuntimeCollisionQueryStatus status{
      core::RuntimeCollisionQueryStatus::kCollision};
  core::RuntimeCollisionQueryFailureReason failure{
      core::RuntimeCollisionQueryFailureReason::kNone};
  bool snapshot_ready{true};
  core::FakeClock *clock{};
  core::Duration duration{};
  std::vector<std::string> prepared_names;
  std::vector<double> positions;
  core::TimePoint state_time{};
  core::CollisionDistanceRequestMode distance_mode{};
  std::vector<core::CollisionPairId> distance_pairs;
  std::optional<double> signed_clearance;
  std::size_t queries{};
  std::mutex block_mutex;
  std::condition_variable block_cv;
  bool block{};
  bool entered{};
private:
  core::CollisionPairId pair_;
  core::RuntimeCollisionPairObservation observation_;
};

class GeometricContactInputProviderTest : public ::testing::Test {
protected:
  void Build(bool gripper_sample = true, std::size_t depth = 8,
             core::Duration age = 25) {
    clock->set(100);
    motion = publication("arm_joint", "motion", 90, 0.4);
    gripper = publication("finger_joint", "gripper", 95, 0.2,
                          gripper_sample);
    publisher_ = make_publisher(kEndpoint);
    engine = std::make_shared<Engine>();
    auto subsystem = core::IoSignalSubsystem::Create(
        {1, {descriptor(age)}, {}},
        {1, 1, depth, 4, 128}, *clock);
    ASSERT_TRUE(subsystem.ok()) << subsystem.error().code;
    signals = std::shared_ptr<core::IoSignalSubsystem>(
        std::move(subsystem.value()));
    ASSERT_TRUE(signals->InstallSource(kSource, kIncarnation, std::nullopt).ok());
    auto queued = core::IoSignalIngress::Create(signals);
    ASSERT_TRUE(queued.ok());
    ingress = std::shared_ptr<core::IoSignalIngress>(std::move(queued.value()));
    auto binding = make_binding(kIncarnation, kEndpoint, publisher_, engine,
                                {motion, gripper}, age);
    binding.read_contact_bodies = [this] {
      if (selection_error) return core::Result<std::vector<core::CollisionBodyId>>::Err(*selection_error);
      return core::Result<std::vector<core::CollisionBodyId>>::Ok(selected_bodies);
    };
    if (customize) customize(binding);
    auto made = GeometricContactInputProvider::Create(
        ingress, clock, scheduler, std::move(binding), 1U);
    ASSERT_TRUE(made.ok()) << made.error().code;
    provider = std::move(made.value());
  }

  std::shared_ptr<core::ObservedRobotStatePublication>
  publication(std::string joint, std::string source, core::TimePoint at,
              double position, bool publish = true) {
    auto result = std::make_shared<core::ObservedRobotStatePublication>(
        std::vector<std::string>{joint},
        std::vector<core::ObservedRobotStateSourceConfig>{{
            core::ObservedRobotStateSourceKind::kJointState, std::move(source),
            core::ObservedRobotStateAuthorityProfile::kMeasured, 50}});
    if (publish) {
      const std::vector<std::string> names{joint};
      const std::vector<double> positions{position};
      const std::vector<double> velocities{0.0};
      EXPECT_TRUE(result->publish(core::ObservedRobotStateSourceKind::kJointState,
                                  names, positions, velocities, at, at)
                      .published);
    }
    return result;
  }

  std::shared_ptr<Publisher>
  make_publisher(const core::CollisionBodyId &endpoint_body_id) {
    auto world = std::make_shared<core::CollisionWorldSnapshot>();
    core::CollisionWorldBody endpoint_body{};
    endpoint_body.body_id = endpoint_body_id;
    endpoint_body.owner_kind = core::CollisionOwnerKind::kComponentModelBody;
    core::CollisionWorldBody target_body{};
    target_body.body_id = kTarget;
    target_body.owner_kind = core::CollisionOwnerKind::kSceneResource;
    core::CollisionWorldBody robot_body{};
    robot_body.body_id = kRobotBody;
    robot_body.owner_kind = core::CollisionOwnerKind::kComponentModelBody;
    world->bodies = {std::move(endpoint_body), std::move(target_body)};
    if (endpoint_body_id != kRobotBody) world->bodies.push_back(std::move(robot_body));
    std::sort(world->bodies.begin(), world->bodies.end(),
              [](const auto &a, const auto &b) { return a.body_id < b.body_id; });
    auto bundle = std::make_shared<core::RuntimeCollisionQueryBundle>();
    bundle->world = world;
    bundle->lookup_order_valid = true;
    return std::make_shared<Publisher>(std::move(bundle));
  }

  GeometricContactInputBinding make_binding(
      core::IoSourceIncarnation incarnation,
      const core::CollisionBodyId &endpoint_body_id,
      std::shared_ptr<Publisher> selected_publisher,
      std::shared_ptr<Engine> selected_engine,
      std::vector<std::shared_ptr<const core::ObservedRobotStatePublication>>
          observed,
      core::Duration age = 25) {
    return {kSource,
            std::move(incarnation),
            {descriptor(age)},
            [endpoint_body_id] {
              return core::Result<std::vector<core::CollisionBodyId>>::Ok({endpoint_body_id});
            },
            core::SceneResourceId("fixture.target"),
            std::move(observed),
            std::move(selected_publisher),
            std::move(selected_engine),
            std::shared_ptr<core::IScheduler>(&scheduler,
                                              [](core::IScheduler *) {}),
            10,
            5,
            [this](const core::CollisionWorldSnapshot &,
                   const core::CollisionBodyId &body) -> std::optional<bool> {
              const auto found = body_classes.find(body);
              return found == body_classes.end() ? std::optional<bool>(false)
                                                 : found->second;
            }};
  }

  void Successor(
      const core::IoSourceIncarnation &incarnation,
      std::shared_ptr<core::IoSignalSubsystem> &next_signals,
      std::shared_ptr<core::IoSignalIngress> &next_ingress) {
    auto created = core::IoSignalSubsystem::Create(
        {2, {descriptor()}, {}},
        {1, 1, 8, 4, 128}, *clock);
    ASSERT_TRUE(created.ok()) << created.error().code;
    next_signals = std::shared_ptr<core::IoSignalSubsystem>(
        std::move(created.value()));
    ASSERT_TRUE(next_signals->InstallSource(kSource, incarnation, std::nullopt)
                    .ok());
    auto queued = core::IoSignalIngress::Create(next_signals);
    ASSERT_TRUE(queued.ok());
    next_ingress =
        std::shared_ptr<core::IoSignalIngress>(std::move(queued.value()));
  }

  std::shared_ptr<core::FakeClock> clock = std::make_shared<core::FakeClock>();
  core::ManualScheduler scheduler;
  std::vector<core::CollisionBodyId> selected_bodies{kEndpoint};
  std::optional<core::ErrorDTO> selection_error;
  std::map<core::CollisionBodyId, std::optional<bool>> body_classes;
  std::shared_ptr<core::ObservedRobotStatePublication> motion, gripper;
  std::shared_ptr<Publisher> publisher_;
  std::shared_ptr<Engine> engine;
  std::shared_ptr<core::IoSignalSubsystem> signals;
  std::shared_ptr<core::IoSignalIngress> ingress;
  std::unique_ptr<GeometricContactInputProvider> provider;
  std::function<void(GeometricContactInputBinding &)> customize;
};

std::optional<bool> sample_value(core::IoSignalSubsystem &signals) {
  const auto observed = signals.ReadSignal(kSignal).value();
  if (!observed.latest_sample) return std::nullopt;
  return observed.latest_sample->publication.value;
}

// OD-356: two selections (the robot's bodies against the target) with a
// trip depth: true only while a selected pair penetrates deeper than it.
TEST_F(GeometricContactInputProviderTest, SelectionsWithTripDepthFollowThePenetration) {
  customize = [](GeometricContactInputBinding &binding) {
    binding.contact_a = {core::CollisionRuleComponentSelection{
        core::ControllableComponentId("robot.arm")}};
    binding.contact_b = {core::CollisionRuleSceneObjectSelection{
        core::SceneResourceId("fixture.target")}};
    binding.trip_depth_m = 0.004;
    binding.read_contact_bodies = nullptr;
    binding.target_scene_resource_id = core::SceneResourceId(std::string{});
  };
  Build();
  engine->signed_clearance = -0.003;
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(sample_value(*signals), std::optional<bool>(false));
  EXPECT_EQ(engine->distance_mode, core::CollisionDistanceRequestMode::kSelectedCollidingPairs);
  // The robot's tool and flange bodies against the target.
  EXPECT_EQ(engine->distance_pairs.size(), 2U);

  engine->signed_clearance = -0.005;
  clock->set(110);
  scheduler.advance_to(110, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(sample_value(*signals), std::optional<bool>(true));

  // A colliding pair without a depth: unavailable, never false.
  engine->signed_clearance.reset();
  clock->set(120);
  scheduler.advance_to(120, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  const auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
}

// OD-363: a trip depth between two meshes the engine cannot measure is
// unavailable with the engine's typed reason.
TEST_F(GeometricContactInputProviderTest, MeshDepthFailuresAreUnavailableWithTheirReason) {
  customize = [](GeometricContactInputBinding &binding) {
    binding.contact_a = {core::CollisionRuleComponentSelection{
        core::ControllableComponentId("robot.arm")}};
    binding.contact_b = {core::CollisionRuleSceneObjectSelection{
        core::SceneResourceId("fixture.target")}};
    binding.trip_depth_m = 0.004;
    binding.read_contact_bodies = nullptr;
    binding.target_scene_resource_id = core::SceneResourceId(std::string{});
  };
  Build();
  engine->status = core::RuntimeCollisionQueryStatus::kInconclusive;
  engine->failure = core::RuntimeCollisionQueryFailureReason::kMeshNotClosed;
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error, core::ErrorReason::mesh_not_closed));

  engine->failure = core::RuntimeCollisionQueryFailureReason::kMeshDepthVertexCapReached;
  clock->set(110);
  scheduler.advance_to(110, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error, core::ErrorReason::mesh_depth_vertex_cap_reached));
}

// OD-360: with a release depth the input has hysteresis like a real sensor:
// true above the trip depth, still true between release and trip, false
// only below the release depth.
TEST_F(GeometricContactInputProviderTest, ReleaseDepthHoldsTheInputUntilBelowIt) {
  customize = [](GeometricContactInputBinding &binding) {
    binding.contact_a = {core::CollisionRuleComponentSelection{
        core::ControllableComponentId("robot.arm")}};
    binding.contact_b = {core::CollisionRuleSceneObjectSelection{
        core::SceneResourceId("fixture.target")}};
    binding.trip_depth_m = 0.004;
    binding.release_depth_m = 0.002;
    binding.read_contact_bodies = nullptr;
    binding.target_scene_resource_id = core::SceneResourceId(std::string{});
  };
  Build();
  core::TimePoint now = 100;
  const auto sample_at = [&](double signed_clearance_m) {
    engine->signed_clearance = signed_clearance_m;
    now += 10;
    // Keep the observed state fresh (the fixture's limit is 25).
    const std::vector<std::string> arm{"arm_joint"}, finger{"finger_joint"};
    const std::vector<double> arm_position{0.4}, finger_position{0.2}, velocity{0.0};
    EXPECT_TRUE(motion->publish(core::ObservedRobotStateSourceKind::kJointState,
                                arm, arm_position, velocity, now, now).published);
    EXPECT_TRUE(gripper->publish(core::ObservedRobotStateSourceKind::kJointState,
                                 finger, finger_position, velocity, now, now).published);
    clock->set(now);
    scheduler.advance_to(now, core::SchedulerPriority::Monitoring);
    EXPECT_TRUE(ingress->Drain(8).ok());
    return sample_value(*signals);
  };
  // Between release and trip before tripping: false.
  engine->signed_clearance = -0.003;
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(sample_value(*signals), std::optional<bool>(false));
  EXPECT_EQ(sample_at(-0.005), std::optional<bool>(true));   // above trip
  EXPECT_EQ(sample_at(-0.003), std::optional<bool>(true));   // between: held
  EXPECT_EQ(sample_at(-0.0025), std::optional<bool>(true));  // still held
  EXPECT_EQ(sample_at(-0.001), std::optional<bool>(false));  // below release
  EXPECT_EQ(sample_at(-0.003), std::optional<bool>(false));  // between: stays
  EXPECT_EQ(sample_at(-0.005), std::optional<bool>(true));
}

// A release depth not below the trip depth, not above 0, or without a trip
// depth is refused.
TEST_F(GeometricContactInputProviderTest, ReleaseDepthMustBeBelowTheTripDepth) {
  Build();
  for (const auto &[trip, release] :
       std::vector<std::pair<std::optional<double>, double>>{
           {0.004, 0.004}, {0.004, 0.005}, {0.004, 0.0}, {std::nullopt, 0.002}}) {
    auto binding = make_binding(kIncarnation, kEndpoint, publisher_, engine,
                                {motion, gripper}, 25);
    binding.trip_depth_m = trip;
    binding.release_depth_m = release;
    const auto made = GeometricContactInputProvider::Create(
        ingress, clock, scheduler, std::move(binding), 1U);
    ASSERT_FALSE(made.ok()) << release;
    EXPECT_TRUE(core::HasReason(made.error(), core::ErrorReason::configuration_invalid));
  }
}

// An attached-object selection with nothing carried holds no pair: false.
TEST_F(GeometricContactInputProviderTest, NothingCarriedIsFalse) {
  customize = [](GeometricContactInputBinding &binding) {
    binding.contact_a = {core::CollisionRuleAttachedObjectSelection{
        core::ControllableComponentId("robot.arm")}};
    binding.contact_b = {core::CollisionRuleSceneObjectSelection{
        core::SceneResourceId("fixture.target")}};
  };
  Build();
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(sample_value(*signals), std::optional<bool>(false));
  EXPECT_EQ(engine->queries, 0U);
}

// OD-371: a collision body by its role, and only the objects that body
// carries (a spring slider and its load), are resolved in the world.
TEST_F(GeometricContactInputProviderTest, ACollisionBodyAndWhatItCarriesResolveInTheWorld) {
  const core::CollisionBodyId tube("scene/tube/shape/0");
  const core::CollisionBodyId cap("scene/cap/shape/0");
  customize = [&](GeometricContactInputBinding &binding) {
    auto world = std::make_shared<core::CollisionWorldSnapshot>(
        *binding.collision_publisher->snapshot());
    for (const auto &[body_id, parent] : {std::pair{tube, kEndpoint}, std::pair{cap, kRobotBody}}) {
      core::CollisionWorldBody carried{};
      carried.body_id = body_id;
      carried.owner_kind = core::CollisionOwnerKind::kSceneResource;
      carried.parent_body_id = parent;
      world->bodies.push_back(std::move(carried));
    }
    std::sort(world->bodies.begin(), world->bodies.end(),
              [](const auto &a, const auto &b) { return a.body_id < b.body_id; });
    auto bundle = std::make_shared<core::RuntimeCollisionQueryBundle>();
    bundle->world = world;
    bundle->lookup_order_valid = true;
    binding.collision_publisher = std::make_shared<Publisher>(std::move(bundle));
    const core::ControllableComponentId arm("robot.arm");
    binding.contact_a = {
        core::CollisionRuleCollisionBodySelection{{arm, core::CollisionBodyRoleId("tool")}},
        core::CollisionRuleAttachedObjectSelection{arm, std::string("tool")}};
    binding.contact_b = {core::CollisionRuleSceneObjectSelection{
        core::SceneResourceId("fixture.target")}};
    binding.trip_depth_m = 0.004;
    binding.read_contact_bodies = nullptr;
    binding.target_scene_resource_id = core::SceneResourceId(std::string{});
  };
  Build();
  engine->signed_clearance = -0.005;
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(sample_value(*signals), std::optional<bool>(true));
  // The tool body and the tube it carries against the target; not the
  // flange or the cap the flange carries.
  ASSERT_EQ(engine->distance_pairs.size(), 2U);
  for (const auto &expected : {pair(kEndpoint), pair(tube)})
    EXPECT_NE(std::find(engine->distance_pairs.begin(), engine->distance_pairs.end(), expected),
              engine->distance_pairs.end());
}

TEST_F(GeometricContactInputProviderTest, ImmediateContactUsesBothReportedStatesAndAuthoredAge) {
  Build();
  const auto baseline = provider->Resume(2);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  const auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.value, true);
  EXPECT_EQ(observed.latest_sample->publication.source_sequence,
            baseline.value().source_sequence);
  EXPECT_EQ(engine->prepared_names,
            (std::vector<std::string>{"arm_joint", "finger_joint"}));
  EXPECT_EQ(engine->positions, (std::vector<double>{0.4, 0.2}));
  EXPECT_EQ(engine->state_time, 90);
  clock->set(126);
  EXPECT_EQ(signals->ReadSignal(kSignal).value().availability,
            core::IoSignalAvailability::kStale);
}

// A new Active TCP changes the endpoint body set on the next sample while
// the provider remains enabled. The engine keeps reporting the same gripper
// collision, so only the selected body set changes the observed level.
TEST_F(GeometricContactInputProviderTest, ActiveTcpChangeSelectsCurrentBodiesEverySample) {
  Build();
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.latest_sample->publication.value, std::optional<bool>(true));

  selected_bodies = {kRobotBody};
  clock->set(110);
  scheduler.advance_to(110, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.value, std::optional<bool>(false));
  EXPECT_EQ(engine->queries, 2U);

  selected_bodies = {kEndpoint};
  clock->set(120);
  scheduler.advance_to(120, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.latest_sample->publication.value, std::optional<bool>(true));
  EXPECT_EQ(engine->queries, 3U);
}

TEST_F(GeometricContactInputProviderTest, StaticAndUnknownBodiesAreUnavailableThenMovingResumes) {
  Build();
  body_classes[kEndpoint] = true;
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_FALSE(observed.latest_sample->publication.value.has_value());
  ASSERT_TRUE(observed.latest_sample->publication.error);
  EXPECT_EQ(observed.latest_sample->publication.error->code, "io_source_unavailable");
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error, core::ErrorReason::contact_bodies_static));
  EXPECT_EQ(engine->queries, 0U);

  body_classes[kEndpoint] = std::nullopt;
  clock->set(110);
  scheduler.advance_to(110, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  ASSERT_TRUE(observed.latest_sample->publication.error);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error, core::ErrorReason::collision_geometry_unresolved));
  EXPECT_EQ(engine->queries, 0U);

  body_classes[kEndpoint] = false;
  clock->set(120);
  scheduler.advance_to(120, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.value, std::optional<bool>(true));
  EXPECT_EQ(engine->queries, 1U);

  selected_bodies = {kEndpoint, kRobotBody};
  body_classes[kRobotBody] = true;
  clock->set(130);
  scheduler.advance_to(130, core::SchedulerPriority::Monitoring);
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  ASSERT_TRUE(observed.latest_sample->publication.error);
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error, core::ErrorReason::contact_bodies_static));
  EXPECT_EQ(engine->queries, 1U);
}

TEST_F(GeometricContactInputProviderTest, UnavailableSelectionNeverPublishesFalse) {
  Build();
  selection_error =
      core::MakeError("io_source_unavailable", core::ErrorReason::active_tcp_unavailable);
  ASSERT_TRUE(provider->Resume(2).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  auto initial = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(initial.latest_sample);
  EXPECT_EQ(initial.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_FALSE(initial.latest_sample->publication.value.has_value());
  ASSERT_TRUE(initial.latest_sample->publication.error);
  EXPECT_EQ(initial.latest_sample->publication.error->code, "io_source_unavailable");
  EXPECT_TRUE(core::HasReason(*initial.latest_sample->publication.error,
                              core::ErrorReason::active_tcp_contact_bodies_unavailable));
  ASSERT_TRUE(initial.latest_sample->publication.error->cause);
  EXPECT_EQ(initial.latest_sample->publication.error->cause->code, "io_source_unavailable");
  EXPECT_EQ(initial.latest_sample->publication.error->cause->reason,
            core::ErrorReason::active_tcp_unavailable);
  ASSERT_TRUE(provider->Pause(3));
  ASSERT_TRUE(ingress->Drain(8).ok());
  selection_error = core::MakeError("execution_rejected", core::ErrorReason::tcp_tool_not_mounted);
  ASSERT_TRUE(provider->Resume(4).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_FALSE(observed.latest_sample->publication.value.has_value());
  ASSERT_TRUE(observed.latest_sample->publication.error);
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error,
                              core::ErrorReason::active_tcp_contact_bodies_unavailable));
  ASSERT_TRUE(observed.latest_sample->publication.error->cause);
  EXPECT_EQ(observed.latest_sample->publication.error->cause->code, "execution_rejected");
  EXPECT_EQ(observed.latest_sample->publication.error->cause->reason,
            core::ErrorReason::tcp_tool_not_mounted);
  ASSERT_TRUE(provider->Pause(5));
  ASSERT_TRUE(ingress->Drain(8).ok());
  selection_error.reset();
  selected_bodies.clear();
  ASSERT_TRUE(provider->Resume(6).ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_FALSE(observed.latest_sample->publication.value.has_value());
  ASSERT_TRUE(observed.latest_sample->publication.error);
  EXPECT_TRUE(core::HasReason(*observed.latest_sample->publication.error, core::ErrorReason::active_tcp_contact_bodies_unavailable));
  EXPECT_EQ(engine->queries, 0U);
}

TEST_F(GeometricContactInputProviderTest, StateReceivedAfterTheQueryClockIsCurrent) {
  Build();
  // Received after the provider's clock read (100): current
  // (received_sample_age.hpp), not missing or stale.
  const std::vector<std::string> finger{"finger_joint"};
  const std::vector<double> finger_position{0.3};
  const std::vector<double> velocity{0.0};
  ASSERT_TRUE(gripper->publish(core::ObservedRobotStateSourceKind::kJointState,
                               finger, finger_position, velocity, 105, 105)
                  .published);
  const auto baseline = provider->Resume(2);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  const auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.value, true);
  EXPECT_EQ(engine->positions, (std::vector<double>{0.4, 0.3}));
  EXPECT_EQ(engine->state_time, 90);
}

TEST_F(GeometricContactInputProviderTest, MissingStateIsExplicitUnavailableBaseline) {
  Build(false);
  const auto baseline = provider->Resume(2);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  const auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_EQ(observed.latest_sample->publication.source_sequence,
            baseline.value().source_sequence);
  EXPECT_EQ(engine->queries, 0U);
}

TEST_F(GeometricContactInputProviderTest,
       ClearQueryPublishesFalseAndInconclusiveQueryPublishesUnavailable) {
  Build();
  engine->status = core::RuntimeCollisionQueryStatus::kClear;
  auto baseline = provider->Resume(2);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.value, false);

  ASSERT_TRUE(provider->Pause(3));
  ASSERT_TRUE(ingress->Drain(8).ok());
  engine->status = core::RuntimeCollisionQueryStatus::kInconclusive;
  engine->failure = core::RuntimeCollisionQueryFailureReason::kTimeout;
  baseline = provider->Resume(4);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_EQ(observed.latest_sample->publication.source_sequence,
            baseline.value().source_sequence);
}

TEST_F(GeometricContactInputProviderTest,
       StaleReportedStateAndUnresolvedGeometryRemainUnavailable) {
  Build();
  clock->set(151);
  auto baseline = provider->Resume(2);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(signals->ReadSignal(kSignal).value().availability,
            core::IoSignalAvailability::kUnavailable);
  EXPECT_EQ(engine->queries, 0U);

  ASSERT_TRUE(provider->Pause(3));
  ASSERT_TRUE(ingress->Drain(8).ok());
  const std::vector<std::string> arm{"arm_joint"};
  const std::vector<double> arm_position{0.5};
  const std::vector<double> velocity{0.0};
  ASSERT_TRUE(motion->publish(core::ObservedRobotStateSourceKind::kJointState,
                              arm, arm_position, velocity, 151, 151)
                  .published);
  const std::vector<std::string> finger{"finger_joint"};
  const std::vector<double> finger_position{0.3};
  ASSERT_TRUE(gripper->publish(
                          core::ObservedRobotStateSourceKind::kJointState,
                          finger, finger_position, velocity, 151, 151)
                  .published);
  engine->snapshot_ready = false;
  baseline = provider->Resume(4);
  ASSERT_TRUE(baseline.ok()) << baseline.error().code;
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(signals->ReadSignal(kSignal).value().availability,
            core::IoSignalAvailability::kUnavailable);
  EXPECT_EQ(engine->queries, 0U);
}

TEST_F(GeometricContactInputProviderTest, ResumeRefusesAnUnenqueuedBaseline) {
  Build(true, 1);
  ASSERT_TRUE(ingress->TryEnqueue(
      {kSource, kIncarnation, 1, clock->now(),
       {{kSignal, core::IoSampleValidity::kUnavailable, std::nullopt,
         core::MakeError("io_source_unavailable")}}}));
  const auto baseline = provider->Resume(2);
  ASSERT_FALSE(baseline.ok());
  EXPECT_TRUE(core::HasReason(baseline.error(), core::ErrorReason::initial_acquisition_not_enqueued));
  EXPECT_EQ(engine->queries, 1U);
  clock->set(1'000);
  scheduler.advance_to(clock->now(), core::SchedulerPriority::Monitoring);
  EXPECT_EQ(engine->queries, 1U);
}

TEST_F(GeometricContactInputProviderTest, LateQuerySkipsCatchupDeadlines) {
  Build();
  engine->clock = clock.get();
  engine->duration = 25;
  ASSERT_TRUE(provider->Resume(2).ok());
  EXPECT_EQ(clock->now(), 125);
  scheduler.advance_to(129, core::SchedulerPriority::Monitoring);
  EXPECT_EQ(engine->queries, 1U);
  clock->set(130);
  scheduler.advance_to(130, core::SchedulerPriority::Monitoring);
  EXPECT_EQ(engine->queries, 2U);
  EXPECT_EQ(scheduler.pending_count(core::SchedulerPriority::Monitoring), 1U);
}

TEST_F(GeometricContactInputProviderTest,
       AbortDropsInflightReceiptAndStaleAbortCannotCloseNewerResume) {
  Build();
  {
    std::lock_guard lock(engine->block_mutex);
    engine->block = true;
  }
  auto old_resume = std::async(std::launch::async, [&] {
    return provider->Resume(2);
  });
  {
    std::unique_lock lock(engine->block_mutex);
    ASSERT_TRUE(engine->block_cv.wait_for(
        lock, std::chrono::seconds(2), [&] { return engine->entered; }));
  }
  ASSERT_TRUE(provider->AbortResume(2));
  {
    std::lock_guard lock(engine->block_mutex);
    engine->block = false;
  }
  engine->block_cv.notify_all();
  EXPECT_FALSE(old_resume.get().ok());
  ASSERT_TRUE(ingress->Drain(8).ok());
  EXPECT_EQ(signals->ReadSignal(kSignal).value().availability,
            core::IoSignalAvailability::kUnavailable);

  const auto current = provider->Resume(3);
  ASSERT_TRUE(current.ok()) << current.error().code;
  EXPECT_FALSE(provider->AbortResume(2));
  ASSERT_TRUE(ingress->Drain(8).ok());
  const auto observed = signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.source_sequence,
            current.value().source_sequence);
}

TEST_F(GeometricContactInputProviderTest,
       RebindAdoptsChangedResolvedEndpointAndFencesOldInflightReceipt) {
  Build();
  {
    std::lock_guard lock(engine->block_mutex);
    engine->block = true;
  }
  auto old_resume = std::async(std::launch::async, [&] {
    return provider->Resume(2);
  });
  {
    std::unique_lock lock(engine->block_mutex);
    ASSERT_TRUE(engine->block_cv.wait_for(
        lock, std::chrono::seconds(2), [&] { return engine->entered; }));
  }

  const core::IoSourceIncarnation next_incarnation("activation.2");
  std::shared_ptr<core::IoSignalSubsystem> next_signals;
  std::shared_ptr<core::IoSignalIngress> next_ingress;
  Successor(next_incarnation, next_signals, next_ingress);
  const core::CollisionBodyId projected_endpoint(
      "component/robot.arm/model/arm/body/projected_tool/collision/0");
  auto next_publisher = make_publisher(projected_endpoint);
  auto next_engine = std::make_shared<Engine>(projected_endpoint);
  auto next_binding = make_binding(next_incarnation, projected_endpoint,
                                   next_publisher, next_engine,
                                   {motion, gripper});
  const auto rebound = provider->RebindIngress(
      next_ingress, std::move(next_binding), 3);
  ASSERT_TRUE(rebound.ok()) << rebound.error().code;

  {
    std::lock_guard lock(engine->block_mutex);
    engine->block = false;
  }
  engine->block_cv.notify_all();
  EXPECT_FALSE(old_resume.get().ok());
  ASSERT_TRUE(next_ingress->Drain(8).ok());
  const auto observed = next_signals->ReadSignal(kSignal).value();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(observed.latest_sample->publication.incarnation,
            next_incarnation);
  EXPECT_EQ(observed.latest_sample->publication.source_sequence, 1U);
  EXPECT_EQ(next_engine->queries, 1U);
}

} // namespace
} // namespace manyforge::roboplan_backend
