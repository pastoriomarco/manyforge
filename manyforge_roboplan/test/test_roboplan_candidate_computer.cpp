#include <gtest/gtest.h>

#include <coal/collision.h>
#include <coal/distance.h>
#include "../src/worker_scene_meshes.hpp"

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <algorithm>
#include <cmath>
#include <limits>
#include <filesystem>
#include <functional>
#include <map>
#include <manyforge_core/motion_interrupt/soft_on_path_stop_planner.hpp>
#include <manyforge_core/trajectory/trajectory_sampler.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/detail/cartesian_path_densification.hpp>
#include <manyforge_roboplan/detail/cartesian_trajectory_contract.hpp>
#include <manyforge_roboplan/roboplan_candidate_computer.hpp>
#include <manyforge_roboplan/roboplan_planner_options.hpp>
#include <memory>
#include <optional>
#include <regex>
#include <roboplan/core/geometry_wrappers.hpp>
#include <roboplan/core/scene.hpp>
#include <roboplan_example_models/resources.hpp>
#include <roboplan_toppra/toppra.hpp>
#include <iostream>
#include <sstream>
#include <yaml-cpp/yaml.h>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using namespace manyforge::core;

struct CandidateFixture final {
  std::shared_ptr<roboplan::Scene> scene;
  RoboPlanCandidateBindingDTO binding;
  Eigen::VectorXd start;
  Eigen::VectorXd goal;
  std::string group{"arm"};
  std::string tcp{"tool0"};
  std::string base{"base"};
};

[[nodiscard]] std::vector<double> values(const Eigen::VectorXd& vector) {
  return {vector.data(), vector.data() + vector.size()};
}

[[nodiscard]] Pose3DTO pose(const Eigen::Matrix4d& transform) {
  const Eigen::Quaterniond orientation(transform.block<3, 3>(0, 0));
  return Pose3DTO{
      Vector3DTO{transform(0, 3), transform(1, 3), transform(2, 3)},
      QuaternionDTO{orientation.x(), orientation.y(), orientation.z(),
                    orientation.w()}};
}

[[nodiscard]] CandidateFixture make_fixture(
    std::string component = "component-a",
    std::string model = "model-a") {
  const auto models = roboplan::example_models::get_package_models_dir();
  const auto package_share =
      roboplan::example_models::get_package_share_dir();
  auto scene = std::make_shared<roboplan::Scene>(
      "candidate-scene", roboplan::loadUrdfSceneDescription(
                             models / "ur_robot_model/ur5_gripper.urdf",
                             {package_share}));
  scene->importJointLimitsFromConfig(roboplan::loadJointLimitsConfig(
      models / "ur_robot_model/ur5_config.yaml"));
  if (const auto imported = scene->importSrdf(roboplan::loadTextFile(
          models / "ur_robot_model/ur5_gripper.srdf"));
      !imported.has_value()) {
    throw std::runtime_error(imported.error());
  }
  const auto group = scene->getJointGroupInfo("arm");
  if (!group.has_value()) {
    throw std::runtime_error(group.error());
  }
  scene->setRngSeed(0x5a17U);
  const auto start = scene->randomCollisionFreePositions();
  const auto goal = scene->randomCollisionFreePositions();
  if (!start.has_value() || !goal.has_value()) {
    throw std::runtime_error("could not construct collision-free fixture");
  }
  std::vector<ResourceId> resources;
  resources.reserve(group->joint_names.size());
  for (const auto& joint : group->joint_names) {
    resources.emplace_back("resource/" + joint);
  }
  const ControllableComponentId component_id(std::move(component));
  const ModelInstanceId model_id(std::move(model));
  const ModelRevision model_revision("model-revision-a");
  const ResolvedFrameDTO base = ResolvedComponentModelFrameDTO{
      component_id, model_id, FrameRoleId("base"), "base",
      model_revision};
  const ResolvedFrameDTO tcp = ResolvedComponentModelFrameDTO{
      component_id, model_id, FrameRoleId("tcp"), "tool0",
      model_revision};
  return CandidateFixture{
      scene,
      RoboPlanCandidateBindingDTO{
          component_id, CommandTargetId("arm-target"), model_id,
          model_revision, "arm", resources, group->joint_names, {base, tcp}},
      start.value(), goal.value()};
}

const auto marker_path = std::filesystem::path(MANYFORGE_TEST_REPOSITORY_ROOT) /
                         "manyforge_example_models/models/markers/marker_capped.obj";

TEST(WorkerSceneMeshes, TenBodiesBuildOneMeshAndKeepSeparatePlacements) {
  const auto fixture = make_fixture();
  const auto& model = fixture.scene->getCollisionModel();
  const auto first = model.geometryObjects.size();
  const auto pairs = model.collisionPairs.size();
  const auto scale = Eigen::Vector3d::Ones();
  {
    WorkerSceneMeshes meshes;
    unsigned builds = 0;
    for (int i = 0; i < 10; ++i) {
      const auto [mesh, built] = meshes.load("marker", scale, marker_path);
      if (built) ++builds;
      Eigen::Matrix4d pose = Eigen::Matrix4d::Identity();
      pose(1, 3) = 0.03 * i;
      ASSERT_TRUE(fixture.scene->addMeshGeometry(
          "marker_" + std::to_string(i), fixture.base, mesh, pose,
          Eigen::Vector4d::Ones()).has_value());
    }
    EXPECT_EQ(builds, 1U);
    EXPECT_TRUE(meshes.load("marker", Eigen::Vector3d(1, 1, 0.5), marker_path).second);
    EXPECT_TRUE(meshes.load("other", scale, marker_path).second);
  }
  // Pinocchio holds the geometry after the temporary lookup has been destroyed.
  ASSERT_EQ(model.geometryObjects.size(), first + 10U);
  EXPECT_EQ(model.collisionPairs.size(), pairs + 10U * first + 45U);
  const auto& initial = model.geometryObjects[first];
  ASSERT_NE(initial.geometry, nullptr);
  for (std::size_t i = 0; i < 10; ++i) {
    const auto& body = model.geometryObjects[first + i];
    EXPECT_EQ(body.name, "marker_" + std::to_string(i));
    EXPECT_EQ(body.geometry.get(), initial.geometry.get());
    EXPECT_NEAR((body.placement.translation() - initial.placement.translation()).norm(),
                0.03 * static_cast<double>(i), 1e-12);
  }
}

TEST(WorkerSceneMeshes, SharedAndIndependentMeshesGiveSameContactsAndDistances) {
  WorkerSceneMeshes meshes;
  const auto scale = Eigen::Vector3d::Ones();
  const auto& a = meshes.load("marker", scale, marker_path).first;
  const auto& b = meshes.load("marker", scale, marker_path).first;
  const roboplan::Mesh independent(marker_path, scale);
  ASSERT_EQ(a.geom_ptr, b.geom_ptr);
  ASSERT_NE(a.geom_ptr, independent.geom_ptr);
  const auto origin = coal::Transform3s::Identity();
  for (const double offset : {0.2, 0.03, 0.016, 0.012, 0.007}) {
    SCOPED_TRACE(offset);
    const coal::Transform3s pose(Eigen::Matrix3d::Identity(), Eigen::Vector3d(0, offset, 0));
    const auto query = [&](const roboplan::Mesh& other) {
      coal::CollisionResult collision;
      coal::DistanceResult distance;
      coal::collide(a.geom_ptr.get(), origin, other.geom_ptr.get(), pose,
                    coal::CollisionRequest{}, collision);
      coal::distance(a.geom_ptr.get(), origin, other.geom_ptr.get(), pose,
                     coal::DistanceRequest{}, distance);
      return std::pair{collision.isCollision(), distance.min_distance};
    };
    const auto shared = query(b);
    const auto separate = query(independent);
    EXPECT_EQ(shared.first, offset < 0.015);
    EXPECT_EQ(shared.first, separate.first);
    EXPECT_NEAR(shared.second, separate.second, 1e-12);
  }
}

[[nodiscard]] ControlledStateDTO controlled_state(
    const RoboPlanCandidateBindingDTO& binding,
    const Eigen::VectorXd& positions) {
  std::vector<CoordinatePositionDTO> coordinates;
  coordinates.reserve(static_cast<std::size_t>(positions.size()));
  for (Eigen::Index index = 0; index < positions.size(); ++index) {
    coordinates.emplace_back(AngularPositionDTO{positions[index]});
  }
  return ControlledStateDTO{
      .controllable_component_id = binding.controllable_component_id,
      .command_target_id = binding.command_target_id,
      .control_domain_id = ControlDomainId("domain-a"),
      .control_domain_revision = ControlDomainRevision("domain-revision-a"),
      .control_binding_id = ControlBindingId("binding-a"),
      .control_binding_revision =
          ControlBindingRevision("binding-revision-a"),
      .controller_topology_id = ControllerTopologyId("topology-a"),
      .topology_revision = TopologyRevision("topology-revision-a"),
      .control_route_id = ControlRouteId("route-a"),
      .active_control_configuration_id =
          ActiveControlConfigurationId("configuration-a"),
      .active_control_configuration_generation =
          ActiveControlConfigurationGeneration(1U),
      .resources = binding.resources,
      .joint_names = binding.compiled_joint_names,
      .positions = std::move(coordinates),
      .velocities = std::nullopt};
}

[[nodiscard]] RoboPlanCandidateRequestDTO request(
    const CandidateFixture& fixture, ResolvedMotionSpecDTO motion,
    const Eigen::VectorXd* start = nullptr) {
  return RoboPlanCandidateRequestDTO{
      .controllable_component_id =
          fixture.binding.controllable_component_id,
      .command_target_id = fixture.binding.command_target_id,
      .model_instance_id = fixture.binding.model_instance_id,
      .model_revision = fixture.binding.model_revision,
      .resources = fixture.binding.resources,
      .base_frame = fixture.binding.permitted_frames[0],
      .tcp_frame = fixture.binding.permitted_frames[1],
      .start_state = controlled_state(
          fixture.binding, start == nullptr ? fixture.start : *start),
      .motion = std::move(motion),
      .tolerances = TolerancesDTO{1.0e-4, 5.0e-3, 1.0e-2},
      .speed_profile = SpeedProfileDTO{0.5, 0.5, 0.1},
      .planner = {},
      .dynamics_limits = {},
      .planning_timeout_s = 3.0,
      .planning_attempt_index = 0U,
      .action_span = std::nullopt};
}

[[nodiscard]] ResolvedJointGoalDTO joint_goal(
    const CandidateFixture& fixture) {
  return ResolvedJointGoalDTO{fixture.binding.resources,
                              fixture.binding.compiled_joint_names,
                              values(fixture.goal)};
}

// A small fixed prefix around a collision-free captured start, with moving
// P/V/A. It represents the Kernel's already retained source; no old
// certificates are transmitted or reused when the new candidate is measured.
[[nodiscard]] RoboPlanCandidateRequestDTO
moving_request(CandidateFixture &fixture) {
  const Eigen::VectorXd direction = (fixture.goal - fixture.start).normalized();
  fixture.goal = fixture.start + 0.02 * direction;
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  const Eigen::VectorXd velocity = 0.001 * direction;
  const Eigen::VectorXd acceleration = 0.0001 * direction;
  constexpr double divergence = 0.125;
  auto prefix_point = [&](double time) {
    return TrajectoryWaypointDTO{time,
                                 values(fixture.start + time * velocity +
                                        0.5 * time * time * acceleration),
                                 values(velocity + time * acceleration),
                                 values(acceleration)};
  };
  TrajectoryDTO prefix{fixture.binding.resources,
                       fixture.binding.compiled_joint_names,
                       {prefix_point(0.0), prefix_point(divergence / 2.0),
                        prefix_point(divergence)}};
  input.start_state.velocities = std::vector<CoordinateVelocityDTO>{};
  for (double value : values(velocity))
    input.start_state.velocities->push_back(AngularVelocityDTO{value});
  auto seed = controlled_state(
      fixture.binding, fixture.start + divergence * velocity +
                           0.5 * divergence * divergence * acceleration);
  input.moving_replacement = MovingReplacementInputDTO{
      ControllerGoalId{OperationNumber(901U), 1U, 11U},
      ExecutionBindingEpoch(7U),
      1.0,
      std::move(prefix),
      1.0 + divergence,
      std::move(seed),
      input.base_frame,
      input.tcp_frame,
      input.speed_profile,
      input.dynamics_limits,
      30.0};
  return input;
}

// The cut is A's zone entry (here half of A) and the only one offered.
TEST(RoboPlanCandidateComputerTest, BlendKeepsPrefixAndCutsOnceAtTheZoneEntry) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65536U, 0.01});
  // Constant first-axis speed gives circular TCP travel about the base.
  Eigen::VectorXd velocity = Eigen::VectorXd::Zero(fixture.start.size());
  velocity[0] = fixture.goal[0] > fixture.start[0] ? 0.01 : -0.01;
  const Eigen::VectorXd corner = fixture.start + velocity;
  fixture.goal = corner + velocity;
  auto input = request(fixture, joint_goal(fixture), &corner);
  const auto segment = [&](const Eigen::VectorXd &origin) {
    TrajectoryDTO curve;
    curve.resources = fixture.binding.resources;
    curve.joint_names = fixture.binding.compiled_joint_names;
    curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0};
    for (int i = 0; i <= 8; ++i) {
      const double t = i / 8.0;
      curve.waypoints.push_back({
          t, values(origin + t * velocity), values(velocity),
          std::vector<double>(curve.joint_names.size(), 0.0)});
    }
    return curve;
  };
  input.blend = BlendInputDTO{segment(fixture.start), segment(corner), 1.0,
                              input.speed_profile, input.dynamics_limits};
  std::optional<core::BlendSplitDTO> cut;
  auto joined = computer.compute(input, {}, nullptr, &cut);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(cut) << "joined without a reported cut and switch";
  EXPECT_GE(cut->cut_s, 0.5 - 1e-8);
  EXPECT_LT(cut->cut_s, 1.0);
  ASSERT_TRUE(joined.value().runtime_scale_bounds);
  EXPECT_EQ(joined.value().waypoints.front().positions_rad, values(fixture.start));
  EXPECT_EQ(joined.value().waypoints.back().positions_rad, values(fixture.goal));
  const auto inlet = sample_trajectory(joined.value(), cut->cut_s);
  const auto original = sample_trajectory(input.blend->active, cut->cut_s);
  ASSERT_TRUE(inlet.ok());
  ASSERT_TRUE(original.ok());
  EXPECT_EQ(inlet.value().positions_rad, original.value().positions_rad);
  EXPECT_EQ(inlet.value().velocities_rad_s, original.value().velocities_rad_s);
  EXPECT_EQ(inlet.value().accelerations_rad_s2, original.value().accelerations_rad_s2);

  input.blend->minimum_cut_s = cut->cut_s;
  EXPECT_FALSE(computer.compute(input, {}, nullptr, &cut).ok());
  EXPECT_FALSE(cut);
  input.blend->minimum_cut_s = 1.0;
  EXPECT_FALSE(computer.compute(input, {}, nullptr, &cut).ok());
  EXPECT_FALSE(cut);

  input.blend->minimum_cut_s = 0.0;
  input.blend->blend_zone_m = 1e-15;
  // B goes on along A at A's speed: even a vanishing corner passes at speed.
  const auto straight = computer.compute(input, {}, nullptr, &cut);
  ASSERT_TRUE(straight.ok()) << core::ErrorJson(straight.error());
  for (const auto &point : straight.value().waypoints)
    for (Eigen::Index j = 0; j < velocity.size(); ++j)
      EXPECT_NEAR(point.velocities_rad_s[static_cast<std::size_t>(j)], velocity[j], 1e-6);
  input.blend->blend_zone_m = 1.0;
  velocity.setZero();
  input.blend->active = segment(corner);
  const auto stationary = computer.compute(input, {}, nullptr, &cut);
  ASSERT_FALSE(stationary.ok());
  const auto *zero = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(stationary.error());
  ASSERT_TRUE(zero && zero->join_failure);
  EXPECT_EQ(*zero->join_failure, link::ErrorDetailsPlanningFailureJoinFailure::zero_translation);
  EXPECT_FALSE(cut);
}

TEST(RoboPlanCandidateComputerTest, BlendReportsPureRotationAtTheTcp) {
  // The TCP is at the revolute joint origin, so the curve changes only orientation.
  const std::string urdf = R"(<robot name="rotation_only">
        <link name="base"/>
        <link name="rotor"/>
        <joint name="spin" type="revolute">
          <parent link="base"/><child link="rotor"/><axis xyz="0 0 1"/>
          <limit lower="-1" upper="1" effort="1" velocity="1"/>
        </joint>
      </robot>)";
  auto scene = std::make_shared<roboplan::Scene>(
      "rotation-only", roboplan::loadUrdfSceneDescriptionFromXml(urdf, {}));
  const auto group = scene->importSrdf(
      R"(<robot name="rotation_only"><group name="arm"><joint name="spin"/></group></robot>)");
  ASSERT_TRUE(group.has_value()) << group.error();
  const ControllableComponentId component("rotation-component");
  const ModelInstanceId model("rotation-model");
  const ModelRevision revision("rotation-revision");
  const CandidateFixture fixture{
      scene,
      RoboPlanCandidateBindingDTO{
          component, CommandTargetId("arm-target"), model, revision, "arm",
          {ResourceId("resource/spin")}, {"spin"},
          {ResolvedComponentModelFrameDTO{component, model, FrameRoleId("base"), "base", revision},
           ResolvedComponentModelFrameDTO{component, model, FrameRoleId("tcp"), "rotor", revision}}},
      Eigen::VectorXd::Constant(1, 0.0), Eigen::VectorXd::Constant(1, 0.4)};
  const Eigen::VectorXd corner = Eigen::VectorXd::Constant(1, 0.2);
  auto input = request(fixture, joint_goal(fixture), &corner);
  const auto segment = [&](double origin) {
    TrajectoryDTO curve;
    curve.resources = fixture.binding.resources;
    curve.joint_names = fixture.binding.compiled_joint_names;
    curve.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{1.0, 1.0};
    for (int i = 0; i <= 8; ++i) {
      const double t = i / 8.0;
      curve.waypoints.push_back({t, {origin + 0.2 * t}, {0.2}, {0.0}});
    }
    return curve;
  };
  input.blend = BlendInputDTO{segment(0.0), segment(0.2), 0.1,
                              input.speed_profile, input.dynamics_limits};
  RoboPlanCandidateComputer computer(scene, fixture.binding, {0x1234U, 65536U, 0.01});
  std::optional<core::BlendSplitDTO> cut;
  const auto result = computer.compute(input, {}, nullptr, &cut);
  ASSERT_FALSE(result.ok());
  const auto* details = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(result.error());
  ASSERT_TRUE(details && details->join_failure);
  EXPECT_EQ(*details->join_failure, link::ErrorDetailsPlanningFailureJoinFailure::pure_rotation);
  EXPECT_FALSE(cut);
}

// -- Blends of planned moves: one corner timed with both moves ---------------

// A UR5 pose with room for 0.2 m moves in every direction used below.
[[nodiscard]] Eigen::VectorXd ready_positions(const CandidateFixture &fixture) {
  Eigen::VectorXd positions(6);
  positions << 0.0, -1.0, 1.4, -1.97, -1.57, 0.0;
  EXPECT_EQ(fixture.start.size(), positions.size());
  EXPECT_FALSE(fixture.scene->hasCollisions(
      fixture.scene->toFullJointPositions("arm", positions)));
  return positions;
}

[[nodiscard]] Eigen::VectorXd end_of(const TrajectoryDTO &trajectory) {
  const auto &positions = trajectory.waypoints.back().positions_rad;
  return Eigen::Map<const Eigen::VectorXd>(
      positions.data(), static_cast<Eigen::Index>(positions.size()));
}

[[nodiscard]] Eigen::Vector3d tcp_of(const CandidateFixture &fixture,
                                     const std::vector<double> &positions) {
  const auto q = Eigen::Map<const Eigen::VectorXd>(
      positions.data(), static_cast<Eigen::Index>(positions.size()));
  return fixture.scene
      ->forwardKinematics(fixture.scene->toFullJointPositions(fixture.group, q),
                          fixture.tcp, fixture.base)
      .block<3, 1>(0, 3);
}

[[nodiscard]] ResolvedMotionSpecDTO linear_to(const Eigen::Matrix4d &goal) {
  return PoseGoalDTO{pose(goal), LinearPoseMotionDTO{}};
}

[[nodiscard]] core::Result<TrajectoryDTO>
plan_from(RoboPlanCandidateComputer &computer, const CandidateFixture &fixture,
          ResolvedMotionSpecDTO motion, const Eigen::VectorXd &from,
          const SpeedProfileDTO &speed) {
  auto input = request(fixture, std::move(motion), &from);
  input.speed_profile = speed;
  return computer.compute(input);
}

// The successor's request, carrying the blend with its active move.
[[nodiscard]] RoboPlanCandidateRequestDTO
blend_request(const CandidateFixture &fixture, ResolvedMotionSpecDTO motion,
              const TrajectoryDTO &active, const TrajectoryDTO &successor,
              double zone_m, const SpeedProfileDTO &active_speed,
              const SpeedProfileDTO &speed) {
  const Eigen::VectorXd corner = end_of(active);
  auto input = request(fixture, std::move(motion), &corner);
  input.speed_profile = speed;
  input.blend = BlendInputDTO{active, successor, zone_m, active_speed, {}};
  return input;
}

// Central-difference TCP speed at knot `index`.
[[nodiscard]] double tcp_speed_at(const CandidateFixture &fixture,
                                  const TrajectoryDTO &trajectory,
                                  std::size_t index) {
  const auto &before = trajectory.waypoints[index - 1U];
  const auto &after = trajectory.waypoints[index + 1U];
  return (tcp_of(fixture, after.positions_rad) -
          tcp_of(fixture, before.positions_rad))
             .norm() /
         (after.time_from_start_s - before.time_from_start_s);
}

// B's share of the limits at joined knot `k`: 0 up to the cut, 1 from the
// rejoin on.
[[nodiscard]] double b_share_at(const TrajectoryDTO &joined,
                                const core::BlendSplitDTO &split, std::size_t k) {
  std::size_t cut = 0U;
  while (joined.waypoints[cut].time_from_start_s < split.cut_s)
    ++cut;
  return k < cut ? 0.0 : k - cut < split.b_share.size() ? split.b_share[k - cut] : 1.0;
}

// The knot from `from_s` on whose TCP is closest to `point`.
[[nodiscard]] std::size_t closest_knot(const CandidateFixture &fixture,
                                       const TrajectoryDTO &trajectory,
                                       const Eigen::Vector3d &point,
                                       double from_s) {
  std::size_t closest = 0U;
  double distance = std::numeric_limits<double>::infinity();
  for (std::size_t k = 0U; k < trajectory.waypoints.size(); ++k) {
    if (trajectory.waypoints[k].time_from_start_s < from_s)
      continue;
    const double here =
        (tcp_of(fixture, trajectory.waypoints[k].positions_rad) - point).norm();
    if (here < distance) {
      distance = here;
      closest = k;
    }
  }
  return closest;
}

// The knots around `index` as a failing assertion prints them: time, step
// to the next knot, TCP chord speed over that step and joint speed (norm).
// A uniform time multiplier shows as steps longer than the sample period.
[[nodiscard]] std::string knots_around(const CandidateFixture &fixture,
                                       const TrajectoryDTO &trajectory,
                                       std::size_t index) {
  std::ostringstream text;
  const auto &points = trajectory.waypoints;
  const std::size_t first = index > 4U ? index - 4U : 0U;
  const std::size_t last = std::min(points.size(), index + 5U);
  for (std::size_t k = first; k < last; ++k) {
    text << "\n  k=" << k << (k == index ? "*" : "") << " t=" << points[k].time_from_start_s;
    if (k + 1U < points.size()) {
      const double step = points[k + 1U].time_from_start_s - points[k].time_from_start_s;
      text << " dt=" << step << " tcp="
           << (tcp_of(fixture, points[k + 1U].positions_rad) -
               tcp_of(fixture, points[k].positions_rad))
                      .norm() /
                  step;
    }
    double speed = 0.0;
    for (const double v : points[k].velocities_rad_s)
      speed += v * v;
    text << " |qd|=" << std::sqrt(speed);
  }
  return text.str();
}

[[nodiscard]] double segment_distance(const Eigen::Vector3d &point,
                                      const Eigen::Vector3d &a,
                                      const Eigen::Vector3d &b) {
  const double s =
      std::clamp((point - a).dot(b - a) / (b - a).squaredNorm(), 0.0, 1.0);
  return (point - (a + s * (b - a))).norm();
}

// Two linear moves at a right angle, each `leg_m` long: +y, then -z.
struct RightAngle final {
  Eigen::Vector3d start;
  Eigen::Vector3d corner;
  Eigen::Vector3d goal;
  RoboPlanCandidateRequestDTO input;
};

[[nodiscard]] std::optional<RightAngle>
right_angle(RoboPlanCandidateComputer &computer,
            const CandidateFixture &fixture, double leg_m, double zone_m,
            const SpeedProfileDTO &active_speed, const SpeedProfileDTO &speed) {
  const Eigen::VectorXd ready = ready_positions(fixture);
  const Eigen::Matrix4d start =
      fixture.scene->forwardKinematics(
          fixture.scene->toFullJointPositions("arm", ready), "tool0", "base");
  Eigen::Matrix4d target = start;
  target(1, 3) += leg_m;
  Eigen::Matrix4d goal = target;
  goal(2, 3) -= leg_m;
  const auto active =
      plan_from(computer, fixture, linear_to(target), ready, active_speed);
  EXPECT_TRUE(active.ok()) << core::ErrorJson(active.error());
  if (!active.ok())
    return std::nullopt;
  const auto successor = plan_from(computer, fixture, linear_to(goal),
                                   end_of(active.value()), speed);
  EXPECT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
  if (!successor.ok())
    return std::nullopt;
  return RightAngle{start.block<3, 1>(0, 3),
                    tcp_of(fixture, active.value().waypoints.back().positions_rad),
                    goal.block<3, 1>(0, 3),
                    blend_request(fixture, linear_to(goal), active.value(),
                                  successor.value(), zone_m, active_speed,
                                  speed)};
}

// A 90 degree corner with a 0.1 m zone: from the cut the TCP keeps to the
// lines outside the zone, rounds the corner inside it, and passes the corner
// at a speed set by its curvature, far above the stop ramp's.
TEST(RoboPlanCandidateComputerTest,
     LinearBlendRoundsARightAngleWithinTheZoneAtCurvatureSpeed) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.5};
  constexpr double zone = 0.1;
  const auto corner = right_angle(computer, fixture, 0.2, zone, speed, speed);
  ASSERT_TRUE(corner);
  std::optional<core::BlendSplitDTO> cut;
  const auto joined = computer.compute(corner->input, {}, nullptr, &cut);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(cut) << "joined without a reported cut and switch";
  const double tolerance = corner->input.tolerances.translation_tol_m;
  // The cut is at or before the zone entry.
  const auto at_cut = sample_trajectory(joined.value(), cut->cut_s);
  ASSERT_TRUE(at_cut.ok());
  EXPECT_GE((tcp_of(fixture, at_cut.value().positions_rad) - corner->corner).norm(),
            zone - tolerance);
  for (const auto &waypoint : joined.value().waypoints) {
    if (waypoint.time_from_start_s < cut->cut_s)
      continue;
    const Eigen::Vector3d p = tcp_of(fixture, waypoint.positions_rad);
    const double off_lines =
        std::min(segment_distance(p, corner->start, corner->corner),
                 segment_distance(p, corner->corner, corner->goal));
    if ((p - corner->corner).norm() > zone + tolerance) {
      EXPECT_LE(off_lines, tolerance) << "t=" << waypoint.time_from_start_s;
    } else {
      EXPECT_LE(off_lines, zone) << "t=" << waypoint.time_from_start_s;
    }
  }
  const auto middle = closest_knot(fixture, joined.value(), corner->corner, cut->cut_s);
  ASSERT_GT(middle, 0U);
  ASSERT_LT(middle + 1U, joined.value().waypoints.size());
  // Rounded: the path does not pass through the target.
  EXPECT_GT((tcp_of(fixture, joined.value().waypoints[middle].positions_rad) -
             corner->corner)
                .norm(),
            tolerance);
  // The arc radius of a 90 degree corner is the zone (zone / tan(45 deg)).
  // The corner runs at least at sqrt(a r) for a TCP acceleration well below
  // what the UR5's joints give here, or at the TCP target where that is
  // lower. Stopping and restarting at the target gave about sqrt(2 a 1 mm).
  constexpr double kLowTcpAcceleration = 0.25;
  const double expected =
      std::min(detail::kTcpSpeedTargetFraction *
                   *speed.max_tcp_linear_speed_mps * speed.velocity_scale,
               std::sqrt(kLowTcpAcceleration * zone));
  EXPECT_GE(tcp_speed_at(fixture, joined.value(), middle), 0.5 * expected)
      << "cut " << cut->cut_s << " rejoin " << cut->rejoin_s
      << knots_around(fixture, joined.value(), middle);
  EXPECT_EQ(joined.value().waypoints.front().positions_rad,
            corner->input.blend->active.waypoints.front().positions_rad);
}

// Two linear moves along one line: the joined path keeps its cruise speed
// through the shared target.
TEST(RoboPlanCandidateComputerTest,
     LinearBlendCarriesAStraightContinuationAtCruiseSpeed) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.2};
  const Eigen::VectorXd ready = ready_positions(fixture);
  const Eigen::Matrix4d start =
      fixture.scene->forwardKinematics(
          fixture.scene->toFullJointPositions("arm", ready), "tool0", "base");
  Eigen::Matrix4d target = start;
  target(1, 3) += 0.1;
  Eigen::Matrix4d goal = target;
  goal(1, 3) += 0.1;
  const auto active = plan_from(computer, fixture, linear_to(target), ready, speed);
  ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
  const auto successor = plan_from(computer, fixture, linear_to(goal),
                                   end_of(active.value()), speed);
  ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
  const auto input = blend_request(fixture, linear_to(goal), active.value(),
                                   successor.value(), 0.05, speed, speed);
  std::optional<core::BlendSplitDTO> cut;
  const auto joined = computer.compute(input, {}, nullptr, &cut);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(cut) << "joined without a reported cut and switch";
  double cruise = 0.0;
  for (std::size_t k = 1U; k + 1U < active.value().waypoints.size(); ++k)
    cruise = std::max(cruise, tcp_speed_at(fixture, active.value(), k));
  const auto middle = closest_knot(
      fixture, joined.value(),
      tcp_of(fixture, active.value().waypoints.back().positions_rad), cut->cut_s);
  ASSERT_GT(middle, 0U);
  ASSERT_LT(middle + 1U, joined.value().waypoints.size());
  EXPECT_GE(tcp_speed_at(fixture, joined.value(), middle), 0.9 * cruise)
      << "cut " << cut->cut_s << " rejoin " << cut->rejoin_s << " knot "
      << joined.value().waypoints[middle].time_from_start_s << " cruise " << cruise
      << knots_around(fixture, joined.value(), middle);
}

// Without a zone there is no blend, and the linear move keeps its strict line
// tolerance from end to end.
TEST(RoboPlanCandidateComputerTest, LinearMoveWithoutAZoneKeepsItsStrictLine) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.5};
  auto corner = right_angle(computer, fixture, 0.2, 0.1, speed, speed);
  ASSERT_TRUE(corner);
  auto input = corner->input;
  input.blend->blend_zone_m = 0.0;
  std::optional<core::BlendSplitDTO> cut;
  const auto refused = computer.compute(input, {}, nullptr, &cut);
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, std::string(kErrorInvalidRequest));
  EXPECT_FALSE(cut);
  const auto &successor = corner->input.blend->successor;
  for (const auto &waypoint : successor.waypoints)
    EXPECT_LE(segment_distance(tcp_of(fixture, waypoint.positions_rad),
                               corner->corner, corner->goal),
              input.tolerances.translation_tol_m);
}

// Two joint moves still blend: the joined path rounds the shared target in
// joint space without stopping there.
TEST(RoboPlanCandidateComputerTest, JointBlendStillBlends) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.5};
  const Eigen::VectorXd ready = ready_positions(fixture);
  Eigen::VectorXd target = ready;
  target[0] += 0.4;
  Eigen::VectorXd goal = target;
  goal[1] += 0.3;
  const auto joint_to = [&](const Eigen::VectorXd &positions) {
    return ResolvedMotionSpecDTO{ResolvedJointGoalDTO{
        fixture.binding.resources, fixture.binding.compiled_joint_names,
        values(positions)}};
  };
  const auto active = plan_from(computer, fixture, joint_to(target), ready, speed);
  ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
  const auto successor =
      plan_from(computer, fixture, joint_to(goal), end_of(active.value()), speed);
  ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
  const auto input = blend_request(fixture, joint_to(goal), active.value(),
                                   successor.value(), 0.05, speed, speed);
  std::optional<core::BlendSplitDTO> cut;
  const auto joined = computer.compute(input, {}, nullptr, &cut);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(cut) << "joined without a reported cut and switch";
  EXPECT_EQ(joined.value().waypoints.back().positions_rad,
            successor.value().waypoints.back().positions_rad);
  double peak = 0.0;
  for (const auto &waypoint : active.value().waypoints)
    peak = std::max(peak, Eigen::Map<const Eigen::VectorXd>(
                              waypoint.velocities_rad_s.data(),
                              static_cast<Eigen::Index>(
                                  waypoint.velocities_rad_s.size()))
                              .norm());
  double slowest = std::numeric_limits<double>::infinity();
  for (const auto &waypoint : joined.value().waypoints)
    if (waypoint.time_from_start_s > cut->cut_s &&
        waypoint.time_from_start_s <
            joined.value().waypoints.back().time_from_start_s -
                successor.value().waypoints.back().time_from_start_s / 2.0)
      slowest = std::min(slowest, Eigen::Map<const Eigen::VectorXd>(
                                      waypoint.velocities_rad_s.data(),
                                      static_cast<Eigen::Index>(
                                          waypoint.velocities_rad_s.size()))
                                      .norm());
  EXPECT_GT(slowest, 0.2 * peak);
}

// A fast move blended into a slow one: over the corner the limits pass from
// the fast move's to the slow move's along the blend's own S curve, and the
// joined path stays within the mixed limits at every knot.
TEST(RoboPlanCandidateComputerTest, BlendKeepsTheLimitsMixedAlongTheCorner) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO fast{1.0, 1.0, 0.5};
  const SpeedProfileDTO slow{0.3, 0.3, 0.5};
  const auto corner = right_angle(computer, fixture, 0.2, 0.1, fast, slow);
  ASSERT_TRUE(corner);
  std::optional<core::BlendSplitDTO> cut;
  const auto joined = computer.compute(corner->input, {}, nullptr, &cut);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(cut) << "joined without a reported cut and switch";
  const auto model_v = fixture.scene->getVelocityLimitVectors("arm");
  ASSERT_TRUE(model_v);
  const auto &waypoints = joined.value().waypoints;
  const auto mix = [](double a, double b, double share) { return a + share * (b - a); };
  double corner_peak = 0.0;
  for (std::size_t k = 1U; k + 1U < waypoints.size(); ++k) {
    if (waypoints[k].time_from_start_s < cut->cut_s)
      continue;
    const double share = b_share_at(joined.value(), *cut, k);
    const double velocity_scale = mix(fast.velocity_scale, slow.velocity_scale, share);
    for (std::size_t j = 0U; j < waypoints[k].velocities_rad_s.size(); ++j)
      EXPECT_LE(std::abs(waypoints[k].velocities_rad_s[j]),
                model_v->second[static_cast<Eigen::Index>(j)] * velocity_scale + 1e-9)
          << "k=" << k << " joint " << j;
    // Chord speeds span two knots: the larger share-side cap holds them.
    const double before = b_share_at(joined.value(), *cut, k - 1U);
    const double tcp_speed = tcp_speed_at(fixture, joined.value(), k);
    EXPECT_LE(tcp_speed, mix(*fast.max_tcp_linear_speed_mps * fast.velocity_scale,
                             *slow.max_tcp_linear_speed_mps * slow.velocity_scale, before) *
                             1.01)
        << "k=" << k << " share " << share;
    if (share > 0.0)
      corner_peak = std::max(corner_peak, tcp_speed);
  }
  EXPECT_GT(corner_peak, *slow.max_tcp_linear_speed_mps * slow.velocity_scale)
      << "cut " << cut->cut_s << " rejoin " << cut->rejoin_s;
}

// The TCP cap passes from A's to B's over the corner, chord by chord as final
// validation measures it: a segment keeps the larger mixed cap of its ends. A
// need not slow to B's cap before the corner.
void expect_caps_mixed_along_the_corner(RoboPlanCandidateComputer &computer,
                                    const CandidateFixture &fixture,
                                    const RoboPlanCandidateRequestDTO &input,
                                    const SpeedProfileDTO &fast,
                                    const SpeedProfileDTO &slow) {
  std::optional<core::BlendSplitDTO> split;
  const auto joined = computer.compute(input, {}, nullptr, &split);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(split);
  EXPECT_TRUE(split->valid());
  const auto &waypoints = joined.value().waypoints;
  // One share per joined knot from the cut to the rejoin.
  std::size_t cut_knot = 0U;
  while (waypoints[cut_knot].time_from_start_s < split->cut_s)
    ++cut_knot;
  EXPECT_EQ(waypoints[cut_knot].time_from_start_s, split->cut_s);
  ASSERT_LT(cut_knot + split->b_share.size() - 1U, waypoints.size());
  EXPECT_EQ(waypoints[cut_knot + split->b_share.size() - 1U].time_from_start_s, split->rejoin_s);
  const double fast_cap = *fast.max_tcp_linear_speed_mps * fast.velocity_scale;
  const double slow_cap = *slow.max_tcp_linear_speed_mps * slow.velocity_scale;
  const auto cap = [&](std::size_t k) {
    return fast_cap + b_share_at(joined.value(), *split, k) * (slow_cap - fast_cap);
  };
  double corner_peak = 0.0;
  for (std::size_t k = cut_knot + 1U; k < waypoints.size(); ++k) {
    const double speed =
        (tcp_of(fixture, waypoints[k].positions_rad) -
         tcp_of(fixture, waypoints[k - 1U].positions_rad))
            .norm() /
        (waypoints[k].time_from_start_s - waypoints[k - 1U].time_from_start_s);
    EXPECT_LE(speed, std::max(cap(k - 1U), cap(k)) + 1e-9)
        << "t=" << waypoints[k].time_from_start_s << knots_around(fixture, joined.value(), k);
    if (b_share_at(joined.value(), *split, k) > 0.0)
      corner_peak = std::max(corner_peak, speed);
  }
  EXPECT_GT(corner_peak, 1.5 * slow_cap)
      << "cut " << split->cut_s << " rejoin " << split->rejoin_s;
  // The prefix up to the cut is A's own.
  const auto &active = input.blend->active.waypoints;
  for (std::size_t k = 0U; k < active.size() && active[k].time_from_start_s < split->cut_s; ++k)
    EXPECT_EQ(waypoints[k].positions_rad, active[k].positions_rad);
}

TEST(RoboPlanCandidateComputerTest, LinearBlendIntoASlowerCapPassesTheCapAlongTheCorner) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO fast{0.8, 0.4, 0.45};
  const SpeedProfileDTO slow{0.4, 0.2, 0.1};
  const auto corner = right_angle(computer, fixture, 0.2, 0.05, fast, slow);
  ASSERT_TRUE(corner);
  expect_caps_mixed_along_the_corner(computer, fixture, corner->input, fast, slow);
}

// A vanishing right-angle corner cannot be taken at speed.
TEST(RoboPlanCandidateComputerTest, VanishingRightAngleCornerIsRefused) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.8, 0.4, 0.45};
  auto corner = right_angle(computer, fixture, 0.2, 0.05, speed, speed);
  ASSERT_TRUE(corner);
  corner->input.blend->blend_zone_m = 1e-15;
  std::optional<core::BlendSplitDTO> cut;
  const auto joined = computer.compute(corner->input, {}, nullptr, &cut);
  ASSERT_FALSE(joined.ok());
  const auto *missing = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(joined.error());
  ASSERT_TRUE(missing && missing->join_failure);
  // Rounding in the 1e-15 m corner decides which check refuses first.
  EXPECT_TRUE(*missing->join_failure == link::ErrorDetailsPlanningFailureJoinFailure::limit ||
              *missing->join_failure == link::ErrorDetailsPlanningFailureJoinFailure::connector);
  EXPECT_FALSE(cut);
}

// pick_1_approach in P05: a joint move with a high TCP cap into a slow
// linear move.
TEST(RoboPlanCandidateComputerTest, JointIntoSlowerLinearBlendPassesTheCapAlongTheCorner) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO fast{0.8, 0.4, 0.45};
  const SpeedProfileDTO slow{0.4, 0.2, 0.1};
  const Eigen::VectorXd ready = ready_positions(fixture);
  Eigen::VectorXd target = ready;
  target[0] += 0.4;
  const auto active = plan_from(
      computer, fixture,
      ResolvedMotionSpecDTO{ResolvedJointGoalDTO{
          fixture.binding.resources, fixture.binding.compiled_joint_names,
          values(target)}},
      ready, fast);
  ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
  Eigen::Matrix4d goal = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", end_of(active.value())),
      "tool0", "base");
  goal(2, 3) -= 0.1;
  const auto successor = plan_from(computer, fixture, linear_to(goal),
                                   end_of(active.value()), slow);
  ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
  expect_caps_mixed_along_the_corner(
      computer, fixture,
      blend_request(fixture, linear_to(goal), active.value(), successor.value(),
                    0.05, fast, slow),
      fast, slow);
}

// The joined path never moves backward (live P05: robot_1 reversed at every
// blend while its connector was held longer than the path it bridged). From
// the cut on, sampled every 2 ms: each TCP step keeps the direction of the
// one before within a right angle (a corner turns at most that far between
// two steps), and within the connector no joint reverses where both its ends
// move the same way.
void expect_no_backward_motion(const CandidateFixture &fixture,
                               const RoboPlanCandidateRequestDTO &input,
                               const std::string &label) {
  SCOPED_TRACE(label);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  std::optional<core::BlendSplitDTO> split;
  const auto joined = computer.compute(input, {}, nullptr, &split);
  ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
  ASSERT_TRUE(split);
  const auto &points = joined.value().waypoints;
  const auto landing = std::find_if(points.begin(), points.end(), [&](const auto &point) {
    return point.time_from_start_s > split->cut_s;
  });
  ASSERT_NE(landing, points.end());
  const double connector_end = landing->time_from_start_s;
  const double end = points.back().time_from_start_s;
  constexpr double kStep = 0.002;
  std::optional<Eigen::Vector3d> previous_tcp;
  std::optional<Eigen::Vector3d> previous_step;
  const auto cut_state = sample_trajectory(joined.value(), split->cut_s);
  const auto landing_state = sample_trajectory(joined.value(), connector_end);
  ASSERT_TRUE(cut_state.ok());
  ASSERT_TRUE(landing_state.ok());
  for (double t = split->cut_s; t <= end; t += kStep) {
    const auto state = sample_trajectory(joined.value(), t);
    ASSERT_TRUE(state.ok()) << "t=" << t;
    const Eigen::Vector3d tcp = tcp_of(fixture, state.value().positions_rad);
    if (previous_tcp) {
      const Eigen::Vector3d step = tcp - *previous_tcp;
      if (previous_step && step.norm() > 1e-9 && previous_step->norm() > 1e-9) {
        EXPECT_GE(step.dot(*previous_step), -1e-12 * step.norm() * previous_step->norm())
            << "TCP reverses at t=" << t << " (cut " << split->cut_s << ", landing "
            << connector_end << ")";
      }
      if (step.norm() > 1e-9)
        previous_step = step;
    }
    previous_tcp = tcp;
    if (t < connector_end) {
      const auto &v = state.value().velocities_rad_s;
      for (std::size_t j = 0U; j < v.size(); ++j) {
        const double from = cut_state.value().velocities_rad_s[j];
        const double to = landing_state.value().velocities_rad_s[j];
        if (from * to > 0.0) {
          EXPECT_GE(v[j] * from, -1e-12)
              << "joint " << j << " reverses in the connector at t=" << t;
        }
      }
    }
  }
}

TEST(RoboPlanCandidateComputerTest, LinearBlendNeverMovesBackward) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.5};
  // A and B are 0.2 m: zones below and above half a move (the arc keeps to
  // half of either line).
  for (const double zone : {0.05, 0.15}) {
    const auto corner = right_angle(computer, fixture, 0.2, zone, speed, speed);
    ASSERT_TRUE(corner);
    expect_no_backward_motion(fixture, corner->input,
                              "linear A, zone " + std::to_string(zone));
  }
}

// Live P05 drop_2 (UF850, both cycles): a fast linear move (approach_drop_2,
// cartesian_max) blended with a 0.2 m zone into a short slow linear move
// (drop_2, cartesian_mid), so the corner takes all of B's first half and the
// window rejoins B at its half while B slows. The joined path arrived at B's
// rejoin knot about 20 ms early and the controller's reference stepped back
// along the path. No knot of the window may lie past the rejoin knot along
// B, and the sampled path never reverses.
void expect_fast_into_short_slow_rejoins_without_reversal(const SpeedProfileDTO &slow) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO fast{0.8, 0.4, 0.45};
  const Eigen::VectorXd ready = ready_positions(fixture);
  const Eigen::Matrix4d start = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", ready), "tool0", "base");
  for (const double b_leg : {0.08, 0.12}) {
    Eigen::Matrix4d target = start;
    target(2, 3) -= 0.2;
    Eigen::Matrix4d goal = target;
    goal(1, 3) += b_leg;
    const auto active = plan_from(computer, fixture, linear_to(target), ready, fast);
    ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
    const auto successor =
        plan_from(computer, fixture, linear_to(goal), end_of(active.value()), slow);
    ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
    for (const double zone : {0.05, 0.2}) {
      const std::string label =
          "B " + std::to_string(b_leg) + " m, zone " + std::to_string(zone);
      SCOPED_TRACE(label);
      const auto input = blend_request(fixture, linear_to(goal), active.value(),
                                       successor.value(), zone, fast, slow);
      std::optional<core::BlendSplitDTO> split;
      const auto joined = computer.compute(input, {}, nullptr, &split);
      ASSERT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
      ASSERT_TRUE(split);
      const auto &points = joined.value().waypoints;
      const auto rejoin = std::find_if(points.begin(), points.end(), [&](const auto &point) {
        return point.time_from_start_s == split->rejoin_s;
      });
      ASSERT_NE(rejoin, points.end());
      const auto r = static_cast<std::size_t>(rejoin - points.begin());
      ASSERT_LT(r + 1U, points.size());
      const Eigen::Vector3d at_rejoin = tcp_of(fixture, points[r].positions_rad);
      const Eigen::Vector3d along =
          (goal.block<3, 1>(0, 3) - target.block<3, 1>(0, 3)).normalized();
      for (std::size_t k = 0U; k < r; ++k) {
        if (b_share_at(joined.value(), *split, k) < 0.5)
          continue;
        EXPECT_LE((tcp_of(fixture, points[k].positions_rad) - at_rejoin).dot(along), 1e-6)
            << "window knot k=" << k << " lies past the rejoin knot k=" << r << " |qdd| at rejoin "
            << Eigen::Map<const Eigen::VectorXd>(points[r].accelerations_rad_s2.data(),
                                                 static_cast<Eigen::Index>(points[r].accelerations_rad_s2.size()))
                   .norm()
            << " cut " << split->cut_s << " rejoin " << split->rejoin_s
            << knots_around(fixture, joined.value(), r);
      }
      expect_no_backward_motion(fixture, input, label);
    }
  }
}

TEST(RoboPlanCandidateComputerTest, FastLinearIntoShortSlowLinearRejoinsWithoutReversal) {
  expect_fast_into_short_slow_rejoins_without_reversal({0.4, 0.2, 0.25});
}

// The UF850 of live P05 with its tube holder (TCP 0.26 m off the flange),
// the xArm joint acceleration limit (10 rad/s^2) or, as the live model
// (its URDF declares none), no acceleration limit, with or without a jerk
// limit.
[[nodiscard]] CandidateFixture make_uf850_fixture(std::optional<double> jerk,
                                                  std::optional<double> acceleration = 10.0) {
  const auto root = std::filesystem::path(MANYFORGE_TEST_REPOSITORY_ROOT);
  const auto models = root / "manyforge_example_models/models/uf850";
  auto urdf = roboplan::loadTextFile(models / "uf850.urdf");
  // Without an acceleration the model is the one before the vendor limit was
  // recorded in the URDF: the live goals replayed below were planned on it.
  if (!acceleration)
    urdf = std::regex_replace(urdf, std::regex(R"( acceleration="[^"]*")"), "");
  const auto end = urdf.rfind("</robot>");
  urdf.insert(end, "<link name=\"tcp\"/><joint name=\"joint_tcp\" type=\"fixed\">"
                   "<origin rpy=\"0 0 0\" xyz=\"0 0 0.26\"/><parent link=\"link_eef\"/>"
                   "<child link=\"tcp\"/></joint>\n");
  auto scene = std::make_shared<roboplan::Scene>(
      "uf850-scene", roboplan::loadUrdfSceneDescriptionFromXml(urdf, {root}));
  YAML::Node limits(YAML::NodeType::Map);
  for (int j = 1; j <= 6; ++j) {
    YAML::Node row(YAML::NodeType::Map);
    if (acceleration)
      row["max_acceleration"].push_back(*acceleration);
    if (jerk)
      row["max_jerk"].push_back(*jerk);
    if (row.size() > 0U)
      limits["joint" + std::to_string(j)] = row;
  }
  YAML::Node config(YAML::NodeType::Map);
  config["joint_limits"] = limits;
  scene->importJointLimitsFromConfig(config);
  if (const auto imported = scene->importSrdf(roboplan::loadTextFile(models / "uf850.srdf"));
      !imported.has_value())
    throw std::runtime_error(imported.error());
  const auto group = scene->getJointGroupInfo("uf850");
  if (!group.has_value())
    throw std::runtime_error(group.error());
  std::vector<ResourceId> resources;
  for (const auto &joint : group->joint_names)
    resources.emplace_back("resource/" + joint);
  const ControllableComponentId component_id("uf850_arm");
  const ModelInstanceId model_id("uf850-model");
  const ModelRevision model_revision("model-revision-a");
  const ResolvedFrameDTO base = ResolvedComponentModelFrameDTO{
      component_id, model_id, FrameRoleId("base"), "link_base", model_revision};
  const ResolvedFrameDTO tcp = ResolvedComponentModelFrameDTO{
      component_id, model_id, FrameRoleId("tcp"), "tcp", model_revision};
  Eigen::VectorXd zero = Eigen::VectorXd::Zero(6);
  return CandidateFixture{
      scene,
      RoboPlanCandidateBindingDTO{component_id, CommandTargetId("arm-target"), model_id,
                                  model_revision, "uf850", resources, group->joint_names,
                                  {base, tcp}},
      zero, zero, "uf850", "tcp", "link_base"};
}

// No window knot lies past B's rejoin knot along B, and the sampled path
// never reverses; false once a check failed or the join was refused.
bool expect_rejoin_without_reversal(const CandidateFixture &fixture,
                                    const RoboPlanCandidateRequestDTO &input,
                                    const Eigen::Vector3d &along, const std::string &label,
                                    std::optional<core::BlendSplitDTO> &split) {
  SCOPED_TRACE(label);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const auto joined = computer.compute(input, {}, nullptr, &split);
  if (!joined.ok() || !split)
    return false;
  const auto &points = joined.value().waypoints;
  const auto rejoin = std::find_if(points.begin(), points.end(), [&](const auto &point) {
    return point.time_from_start_s == split->rejoin_s;
  });
  EXPECT_NE(rejoin, points.end());
  if (rejoin == points.end())
    return false;
  const auto r = static_cast<std::size_t>(rejoin - points.begin());
  const Eigen::Vector3d at_rejoin = tcp_of(fixture, points[r].positions_rad);
  bool clean = true;
  for (std::size_t k = 0U; k < r; ++k) {
    if (b_share_at(joined.value(), *split, k) < 0.5)
      continue;
    const double past = (tcp_of(fixture, points[k].positions_rad) - at_rejoin).dot(along);
    EXPECT_LE(past, 1e-6) << "window knot k=" << k << " lies " << past
                          << " m past the rejoin knot k=" << r << " cut " << split->cut_s
                          << " rejoin " << split->rejoin_s
                          << knots_around(fixture, joined.value(), r);
    clean = clean && past <= 1e-6;
  }
  return clean;
}

// Live P05 drop_2 on the UF850, the whole chain: relative_retract
// (cartesian_mid, zone 0.02) joined into approach_drop_2 (cartesian_max,
// zone 0.2), that join (its own move from its rejoin on) joined into drop_2
// (cartesian_mid, along the tool's y and slightly its z). Joint states and
// poses around the live run's (Mock, controller reference), with the cut
// moved later as the Kernel does when a cut has passed (minimum_cut_s). Live,
// the joined path's last window knots lay 20 ms of B past B's rejoin knot.
TEST(RoboPlanCandidateComputerTest, Uf850DropTwoChainRejoinsWithoutReversal) {
  int joins = 0;
  for (const std::optional<double> jerk : {std::optional<double>{}, std::optional<double>{10.0}}) {
    auto fixture = make_uf850_fixture(jerk);
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
    const SpeedProfileDTO mid{0.4, 0.2, 0.25};
    const SpeedProfileDTO max{0.8, 0.4, 0.45};
    Eigen::VectorXd retract_start(6), drop_end(6);
    retract_start << -0.348257, -0.169036, -1.50209, 1.486367, 1.208093, 0.252821;
    drop_end << 0.155488, -0.164209, -1.244292, 1.645252, 1.707429, 0.497468;
    const Eigen::Matrix4d goal = fixture.scene->forwardKinematics(
        fixture.scene->toFullJointPositions("uf850", drop_end), "tcp", "link_base");
    for (const double b_leg : {0.10, 0.12, 0.14}) {
      Eigen::Matrix4d target = goal;
      target.block<3, 1>(0, 3) +=
          goal.block<3, 3>(0, 0) * (b_leg / 0.12) * Eigen::Vector3d(0.0, -0.12, -0.01);
      const Eigen::Vector3d along =
          (goal.block<3, 1>(0, 3) - target.block<3, 1>(0, 3)).normalized();
      for (const double retract_y : {-0.47, -0.455, -0.43}) {
        Eigen::Matrix4d retract = goal;
        retract.block<3, 1>(0, 3) = Eigen::Vector3d(0.48, retract_y, 0.80);
        const auto retracting =
            plan_from(computer, fixture, linear_to(retract), retract_start, mid);
        ASSERT_TRUE(retracting.ok()) << core::ErrorJson(retracting.error());
        const auto approach =
            plan_from(computer, fixture, linear_to(target), end_of(retracting.value()), max);
        ASSERT_TRUE(approach.ok()) << core::ErrorJson(approach.error());
        auto first_input = blend_request(fixture, linear_to(target), retracting.value(),
                                         approach.value(), 0.02, mid, max);
        std::optional<core::BlendSplitDTO> first_split;
        const auto active = computer.compute(first_input, {}, nullptr, &first_split);
        ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
        ASSERT_TRUE(first_split);
        const auto successor =
            plan_from(computer, fixture, linear_to(goal), end_of(active.value()), mid);
        ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
        auto input = blend_request(fixture, linear_to(goal), active.value(), successor.value(),
                                   0.2, max, mid);
        input.blend->active_start_s = first_split->rejoin_s;
        for (int attempt = 0; attempt < 8; ++attempt) {
          std::ostringstream label;
          label << (jerk ? "jerk 10" : "no jerk") << ", B " << b_leg << " m, retract y "
                << retract_y << ", minimum cut " << input.blend->minimum_cut_s;
          std::optional<core::BlendSplitDTO> split;
          const bool clean = expect_rejoin_without_reversal(fixture, input, along, label.str(), split);
          if (!split)
            break;
          ++joins;
          if (!clean)
            break;
          // The next cut the Kernel may ask for: 10 to 40 ms later.
          input.blend->minimum_cut_s = split->cut_s + 0.01 * (attempt % 4 + 1);
        }
      }
    }
  }
  EXPECT_GT(joins, 0);
  std::cout << "UF850 drop_2 joins checked: " << joins << std::endl;
}

// Live P05 drop_2 from the goals Mock was sent: A is approach_drop_2 as sent
// (itself joined, op 21), B is drop_2 planned again from A's end to the end
// of the sent joined goal (op 22). Live, op 22's last window knots lay 20 ms
// of B past its rejoin knot and the controller reference stepped back there.
TEST(RoboPlanCandidateComputerTest, Uf850LiveDropTwoGoalRejoinsWithoutReversal) {
  const auto data = YAML::LoadFile(
      (std::filesystem::path(MANYFORGE_TEST_REPOSITORY_ROOT) /
       "manyforge_roboplan/test/data/uf850_drop2_live_goals.yaml")
          .string());
  const auto knots = [](const YAML::Node &rows) {
    std::vector<core::TrajectoryWaypointDTO> points;
    for (const auto &row : rows)
      points.push_back({row[0].as<double>(), row[1].as<std::vector<double>>(),
                        row[2].as<std::vector<double>>(), row[3].as<std::vector<double>>()});
    return points;
  };
  const auto live = knots(data["joined"]);
  const double live_cut = data["live_cut_s"].as<double>();
  const SpeedProfileDTO mid{0.4, 0.2, 0.25};
  const SpeedProfileDTO max{0.8, 0.4, 0.45};
  int joins = 0;
  int live_cuts = 0;
  for (const std::optional<double> acceleration : {std::optional<double>{}, std::optional<double>{10.0}})
  for (const std::optional<double> jerk : {std::optional<double>{}, std::optional<double>{10.0}}) {
    auto fixture = make_uf850_fixture(jerk, acceleration);
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
    TrajectoryDTO active;
    active.resources = fixture.binding.resources;
    active.joint_names = fixture.binding.compiled_joint_names;
    active.waypoints = knots(data["active"]);
    const auto &end = live.back().positions_rad;
    const Eigen::Matrix4d goal = fixture.scene->forwardKinematics(
        fixture.scene->toFullJointPositions(
            "uf850", Eigen::Map<const Eigen::VectorXd>(end.data(), 6)),
        "tcp", "link_base");
    const auto successor = plan_from(computer, fixture, linear_to(goal), end_of(active), mid);
    ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
    active.runtime_scale_bounds = successor.value().runtime_scale_bounds;
    // B again as live: its knot at the live rejoin and every later one.
    const auto &b = successor.value().waypoints;
    std::size_t match = 0U;
    double nearest = std::numeric_limits<double>::infinity();
    for (std::size_t k = 0U; k < b.size(); ++k) {
      double gap = 0.0;
      for (std::size_t j = 0U; j < 6U; ++j)
        gap = std::max(gap, std::abs(b[k].positions_rad[j] - live[114].positions_rad[j]));
      if (gap < nearest) {
        nearest = gap;
        match = k;
      }
    }
    double b_gap = 0.0;
    for (std::size_t k = match; k < b.size() && 114U + k - match < live.size(); ++k)
      for (std::size_t j = 0U; j < 6U; ++j)
        b_gap = std::max(b_gap, std::abs(b[k].positions_rad[j] -
                                         live[114U + k - match].positions_rad[j]));
    std::cout << (acceleration ? "acceleration 10, " : "no acceleration, ")
              << (jerk ? "jerk 10" : "no jerk") << ": B knot " << match << " of " << b.size()
              << " at the live rejoin, B's largest joint gap to live " << b_gap << " rad"
              << std::endl;
    // B planned again is the live B.
    EXPECT_LT(b_gap, 1e-4);
    const Eigen::Vector3d along =
        (goal.block<3, 1>(0, 3) - tcp_of(fixture, b.front().positions_rad)).normalized();
    auto input = blend_request(fixture, linear_to(goal), active, successor.value(), 0.2, max, mid);
    input.blend->active_start_s = data["active_rejoin_s"].as<double>();
    // The Kernel's first ask (no lower bound), then every cut up to the live
    // one, 5 ms apart. A refusal prints its reason.
    for (double minimum = live_cut - 0.105; minimum < live_cut; minimum += 0.005) {
      input.blend->minimum_cut_s = minimum < live_cut - 0.1 ? 0.0 : minimum;
      {
        RoboPlanCandidateComputer probe(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
        std::optional<core::BlendSplitDTO> probe_split;
        const auto probed = probe.compute(input, {}, nullptr, &probe_split);
        if (!probed.ok())
          std::cout << (acceleration ? "acceleration 10, " : "no acceleration, ")
                    << (jerk ? "jerk 10" : "no jerk") << ", minimum cut "
                    << input.blend->minimum_cut_s << " refused: " << core::ErrorJson(probed.error())
                    << std::endl;
      }
      std::ostringstream label;
      label << (acceleration ? "acceleration 10, " : "no acceleration, ")
            << (jerk ? "jerk 10" : "no jerk") << ", minimum cut " << input.blend->minimum_cut_s;
      std::optional<core::BlendSplitDTO> split;
      expect_rejoin_without_reversal(fixture, input, along, label.str(), split);
      if (!split)
        continue;
      ++joins;
      if (std::abs(split->cut_s - live_cut) < 1e-6)
        ++live_cuts;
    }
  }
  EXPECT_GT(joins, 0);
  // The live join itself is made on the model the live goals were planned on
  // (no acceleration limit).
  EXPECT_GT(live_cuts, 0);
  std::cout << "UF850 live drop_2 joins checked: " << joins << ", at the live cut: " << live_cuts
            << std::endl;
}

TEST(RoboPlanCandidateComputerTest, JointIntoLinearBlendNeverMovesBackward) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.25};
  const Eigen::VectorXd ready = ready_positions(fixture);
  Eigen::VectorXd target = ready;
  target[0] += 0.4;
  const auto active = plan_from(
      computer, fixture,
      ResolvedMotionSpecDTO{ResolvedJointGoalDTO{
          fixture.binding.resources, fixture.binding.compiled_joint_names,
          values(target)}},
      ready, speed);
  ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
  Eigen::Matrix4d goal = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", end_of(active.value())),
      "tool0", "base");
  goal(2, 3) -= 0.1;
  const auto successor = plan_from(computer, fixture, linear_to(goal),
                                   end_of(active.value()), speed);
  ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
  // B is 0.1 m: zones below and above half of it.
  for (const double zone : {0.03, 0.08})
    expect_no_backward_motion(
        fixture,
        blend_request(fixture, linear_to(goal), active.value(), successor.value(),
                      zone, speed, speed),
        "joint A, zone " + std::to_string(zone));
}

[[nodiscard]] roboplan::JointTrajectory native_trajectory(
    const TrajectoryDTO &trajectory);

TEST(RoboPlanCandidateComputerTest, QualifiedTargetEvidenceRequiresFiniteInLimitGoal) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65536U, 0.01});
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  int checks = 0;
  RoboPlanCandidateControl control;
  control.deadline_expired = [&checks] { return ++checks >= 3; };
  std::optional<ControlledStateDTO> target;
  const auto result = computer.compute(input, control, &target);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(target);
  ASSERT_EQ(target->resources, fixture.binding.resources);
  EXPECT_EQ(target->joint_names, fixture.binding.compiled_joint_names);
  const auto projected = angular_position_projection(*target);
  ASSERT_TRUE(projected.ok());
  EXPECT_EQ(projected.value(), values(fixture.goal));
  EXPECT_FALSE(target->velocities);

  auto invalid = joint_goal(fixture);
  invalid.positions_rad[0] = 1e9;
  input.motion = invalid;
  checks = 0;
  target.reset();
  static_cast<void>(computer.compute(input, control, &target));
  EXPECT_FALSE(target);
  auto invalid_target = controlled_state(fixture.binding, fixture.goal);
  invalid_target.positions[0] = AngularPositionDTO{1e9};
  input.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  input.diagnostic_qualified_target = invalid_target;
  const auto rejected = computer.compute(input);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(core::HasReason(rejected.error(), core::ErrorReason::native_diagnostic_target_invalid));
}

TEST(
    RoboPlanCandidateComputerTest,
    MovingCandidatePreservesPrefixAndEntersAMovingSuffixWithoutGlobalRetiming) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  const ResolvedFrameDTO source_tcp = ResolvedComponentModelFrameDTO{
      fixture.binding.controllable_component_id,
      fixture.binding.model_instance_id, FrameRoleId("source-tcp"),
      "wrist_3_link", fixture.binding.model_revision};
  ASSERT_TRUE(fixture.scene->getFrameId("wrist_3_link"));
  fixture.binding.permitted_frames.push_back(source_tcp);
  input.moving_replacement->source_tcp_frame = source_tcp;
  for (std::size_t index = 0; index < fixture.binding.resources.size(); ++index)
    input.dynamics_limits.push_back(
        {fixture.binding.resources[index],
         fixture.binding.compiled_joint_names[index],
         JointDynamicsLimitDTO{std::nullopt, std::nullopt, 10.0}});
  input.moving_replacement->source_per_resource_dynamics_limits =
      input.dynamics_limits;
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});

  const auto result = computer.compute(input);

  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &curve = result.value();
  const auto &prefix = input.moving_replacement->source_prefix_trajectory;
  ASSERT_GT(curve.waypoints.size(), prefix.waypoints.size());
  for (std::size_t index = 0; index < prefix.waypoints.size(); ++index) {
    EXPECT_EQ(curve.waypoints[index].time_from_start_s,
              prefix.waypoints[index].time_from_start_s);
    EXPECT_EQ(curve.waypoints[index].positions_rad,
              prefix.waypoints[index].positions_rad);
    EXPECT_EQ(curve.waypoints[index].velocities_rad_s,
              prefix.waypoints[index].velocities_rad_s);
    EXPECT_EQ(curve.waypoints[index].accelerations_rad_s2,
              prefix.waypoints[index].accelerations_rad_s2);
  }
  const auto &entry = curve.waypoints[prefix.waypoints.size()];
  EXPECT_TRUE(std::any_of(entry.velocities_rad_s.begin(),
                          entry.velocities_rad_s.end(),
                          [](double value) { return value != 0.0; }));
  EXPECT_GT(entry.time_from_start_s, prefix.waypoints.back().time_from_start_s);
  EXPECT_EQ(curve.waypoints.back().positions_rad, values(fixture.goal));
  for (const double velocity : curve.waypoints.back().velocities_rad_s)
    EXPECT_EQ(velocity, 0.0);
  for (const double acceleration : curve.waypoints.back().accelerations_rad_s2)
    EXPECT_EQ(acceleration, 0.0);
  ASSERT_TRUE(curve.runtime_scale_bounds);
  EXPECT_GT(curve.runtime_scale_bounds->max_rate_per_s, 0.0);
  EXPECT_GT(curve.runtime_scale_bounds->max_rate_change_per_s2, 0.0);
  EXPECT_GE(curve.runtime_scale_bounds->max_stop_path_rate, 1.0);
  // Measure only the new connector and its seam with the retained prefix.
  // The prefix is checked against its own source TCP above and is never retimed.
  auto suffix = curve;
  suffix.waypoints.erase(suffix.waypoints.begin(),
                         suffix.waypoints.begin() + prefix.waypoints.size() - 1);
  const detail::CartesianTrajectoryContractInput tcp_contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const auto chord = detail::measure_tcp_chord_speed_ratio(
      tcp_contract, fixture.scene, native_trajectory(suffix), {});
  ASSERT_TRUE(chord.ok()) << core::ErrorJson(chord.error());
  EXPECT_LE(chord.value(), 1.0 + 1e-9);
  // Independently measure the delivered connector alone. Its fixed P/V/A
  // must retain ordinary planning's nominal acceleration and enabled jerk
  // reserve, rather than merely remaining infinitesimally below physical caps.
  roboplan::JointTrajectory connector;
  connector.joint_names = curve.joint_names;
  for (const auto index : {prefix.waypoints.size() - 1U, prefix.waypoints.size()}) {
    const auto& point = curve.waypoints[index];
    connector.times.push_back(point.time_from_start_s);
    connector.positions.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        point.positions_rad.data(), point.positions_rad.size()));
    connector.velocities.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        point.velocities_rad_s.data(), point.velocities_rad_s.size()));
    connector.accelerations.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        point.accelerations_rad_s2.data(), point.accelerations_rad_s2.size()));
  }
  const auto model_v = fixture.scene->getVelocityLimitVectors("arm");
  const auto model_a = fixture.scene->getAccelerationLimitVectors("arm");
  ASSERT_TRUE(model_v && model_a);
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const auto measured = detail::measure_cartesian_joint_dynamics_envelope(
      contract, connector, values(model_v->second), values(model_a->second),
      {});
  ASSERT_TRUE(measured.ok());
  ASSERT_TRUE(measured.value().complete);
  for (std::size_t index = 0; index < measured.value().joint_derivatives.size();
       ++index) {
    const auto &derivative = measured.value().joint_derivatives[index];
    EXPECT_LE(derivative.acceleration,
              0.8 * model_a->second[static_cast<Eigen::Index>(index)] *
                      input.speed_profile.acceleration_scale +
                  1e-9);
    EXPECT_LE(derivative.jerk, 8.0 + 1e-6);
  }
  EXPECT_FALSE(curve.runtime_scale_bounds->nominal_time_multiplier);
  EXPECT_FALSE(curve.cartesian_fidelity_metrics);
  EXPECT_TRUE(curve.cartesian_waypoint_times_s.empty());
  EXPECT_EQ(input.start_state.velocities->size(),
            fixture.binding.resources.size());
  EXPECT_FALSE(
      input.moving_replacement->source_prefix_trajectory.runtime_scale_bounds);
}

// A moving replacement's connector never reverses a joint that moves the
// same way at both of its ends (as a blend's; live P05 reversals).
TEST(RoboPlanCandidateComputerTest, MovingReplacementConnectorNeverReverses) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &prefix = input.moving_replacement->source_prefix_trajectory;
  const auto &points = result.value().waypoints;
  ASSERT_GT(points.size(), prefix.waypoints.size());
  const double from_s = prefix.waypoints.back().time_from_start_s;
  const double to_s = points[prefix.waypoints.size()].time_from_start_s;
  const auto start = sample_trajectory(result.value(), from_s);
  const auto landing = sample_trajectory(result.value(), to_s);
  ASSERT_TRUE(start.ok());
  ASSERT_TRUE(landing.ok());
  for (double t = from_s; t <= to_s; t += 0.001) {
    const auto state = sample_trajectory(result.value(), t);
    ASSERT_TRUE(state.ok()) << "t=" << t;
    for (std::size_t j = 0U; j < state.value().velocities_rad_s.size(); ++j) {
      const double begin = start.value().velocities_rad_s[j];
      const double end = landing.value().velocities_rad_s[j];
      if (begin * end > 0.0) {
        EXPECT_GE(state.value().velocities_rad_s[j] * begin, -1e-12)
            << "joint " << j << " reverses in the connector at t=" << t
            << " (connector " << from_s << " to " << to_s << ")";
      }
    }
  }
}

TEST(RoboPlanCandidateComputerTest,
     StateInsideTheCollisionClearanceIsRefusedAsClearance) {
  // A 10 m margin on every scene pair puts the collision-free start inside
  // the clearance: the refusal names the pair and classifies it as
  // clearance, with its positive distance (not "in collision").
  auto fixture = make_fixture();
  const auto pairs = fixture.scene->getCollisionModel().collisionPairs.size();
  ASSERT_GT(pairs, 0U);
  ASSERT_TRUE(fixture.scene
                  ->setCollisionPairMargins(std::vector<double>(pairs, 10.0))
                  .has_value());
  const auto collision_results = [&] {
    const auto& model = fixture.scene->getCollisionModel();
    const auto& data = fixture.scene->getCollisionData();
    std::ostringstream out;
    for (std::size_t index = 0; index < model.collisionPairs.size() &&
                                index < data.collisionResults.size(); ++index) {
      if (!data.collisionResults[index].isCollision()) continue;
      const auto& pair = model.collisionPairs[index];
      out << " [pair=" << index << ", bodies="
          << model.geometryObjects[pair.first].name << "/"
          << model.geometryObjects[pair.second].name;
      if (index < data.distanceResults.size())
        out << ", distance=" << data.distanceResults[index].min_distance;
      if (index < data.collisionRequests.size())
        out << ", margin=" << data.collisionRequests[index].security_margin;
      out << "]";
    }
    return out.str();
  };
  const auto prior_collision_results = collision_results();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(request(fixture, joint_goal(fixture)));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, "planning_failed");
  EXPECT_TRUE(core::HasReason(result.error(),
                              core::ErrorReason::native_start_state_collision))
      << core::ErrorJson(result.error())
      << "; collision results before compute:" << prior_collision_results
      << "; collision results after compute:" << collision_results();
  // CHANGED-BY: sx-3045 (typed errors): the start-state refusal carries its
  // reason only; the classification/body/distance members and the message text
  // the old map read are not emitted (handback proposal).
}

TEST(RoboPlanCandidateComputerTest, MeasuresSceneDistanceAndInactivePairBehavior) {
  auto fixture = make_fixture();
  auto& scene = *fixture.scene;
  const auto full_start = scene.toFullJointPositions("arm", fixture.start);
  const Eigen::Vector4d color(0.2, 0.4, 0.8, 1.0);
  auto added = scene.addSphereGeometry("measure_link_sphere", "forearm_link",
                                       roboplan::Sphere(0.1),
                                       Eigen::Matrix4d::Identity(), color);
  ASSERT_TRUE(added.has_value()) << added.error();
  Eigen::Matrix4d world_pose = Eigen::Matrix4d::Identity();
  world_pose(0, 3) = 100.0;
  added = scene.addSphereGeometry("measure_world_sphere", "universe",
                                  roboplan::Sphere(0.1), world_pose, color);
  ASSERT_TRUE(added.has_value()) << added.error();
  const auto link_ids = scene.getCollisionGeometryIds("measure_link_sphere");
  const auto world_ids = scene.getCollisionGeometryIds("measure_world_sphere");
  ASSERT_TRUE(link_ids.has_value());
  ASSERT_TRUE(world_ids.has_value());
  ASSERT_EQ(link_ids->size(), 1U);
  ASSERT_EQ(world_ids->size(), 1U);
  const auto& model = scene.getCollisionModel();
  const auto pair_it = std::find_if(model.collisionPairs.begin(), model.collisionPairs.end(),
      [&](const auto& pair) {
        return (pair.first == link_ids->front() && pair.second == world_ids->front()) ||
               (pair.second == link_ids->front() && pair.first == world_ids->front());
      });
  ASSERT_NE(pair_it, model.collisionPairs.end());
  const auto pair_index = static_cast<std::size_t>(pair_it - model.collisionPairs.begin());
  scene.computeCollisionDistances(full_start);
  const auto center = scene.getCollisionData().oMg[link_ids->front()].translation().eval();
  auto place = [&](double offset) {
    world_pose.block<3, 1>(0, 3) = center + Eigen::Vector3d(offset, 0, 0);
    return scene.updateGeometryPlacement("measure_world_sphere", "universe", world_pose);
  };
  ASSERT_TRUE(place(0.25).has_value());
  std::vector<double> margins(model.collisionPairs.size(), 0.0);
  margins[pair_index] = 0.1;
  ASSERT_TRUE(scene.setCollisionPairMargins(margins).has_value());
  scene.computeCollisionDistances(full_start);
  const double separated = scene.getCollisionData().distanceResults[pair_index].min_distance;
  EXPECT_NEAR(separated, 0.05, 1e-6);
  EXPECT_GT(separated, 0.0);
  EXPECT_LT(separated, margins[pair_index]);

  ASSERT_TRUE(place(0.2).has_value());
  scene.computeCollisionDistances(full_start);
  const double touching = scene.getCollisionData().distanceResults[pair_index].min_distance;
  EXPECT_NEAR(touching, 0.0, 1e-6);
  ASSERT_TRUE(place(0.15).has_value());
  scene.computeCollisionDistances(full_start);
  const double penetrating = scene.getCollisionData().distanceResults[pair_index].min_distance;
  EXPECT_LE(penetrating, 0.0);
  RecordProperty("separated_distance_m", std::to_string(separated));
  RecordProperty("touching_distance_m", std::to_string(touching));
  RecordProperty("penetrating_distance_m", std::to_string(penetrating));

  // Use the Scene's own scratch: the production diagnostic reads this same
  // distanceResults array. Toggle only this pair, then restore it afterwards.
  auto& data = const_cast<pinocchio::GeometryData&>(scene.getCollisionData());
  ASSERT_TRUE(place(0.25).has_value());
  scene.computeCollisionDistances(full_start);
  const double prior = data.distanceResults[pair_index].min_distance;
  ASSERT_NEAR(prior, 0.05, 1e-6);
  ASSERT_TRUE(data.activeCollisionPairs[pair_index]);
  data.activeCollisionPairs[pair_index] = false;
  ASSERT_TRUE(place(0.15).has_value());
  scene.computeCollisionDistances(full_start);
  EXPECT_FALSE(data.activeCollisionPairs[pair_index]);
  EXPECT_DOUBLE_EQ(data.distanceResults[pair_index].min_distance, prior);
  // These are the clearance-loop distance and margin conditions used by the
  // production diagnostic; no active-pair check precedes that loop.
  const auto stale = data.distanceResults[pair_index].min_distance;
  const auto margin = data.collisionRequests[pair_index].security_margin;
  EXPECT_GT(stale, 0.0);
  EXPECT_LT(stale, margin);
  data.activeCollisionPairs[pair_index] = true;
  scene.computeCollisionDistances(full_start);
  ASSERT_LT(data.distanceResults[pair_index].min_distance, 0.0);
  // Keep a measured positive pair as a competing clearance and suppress all
  // other pairs, so the diagnostic must choose between these two.
  std::size_t competitor = model.collisionPairs.size();
  for (std::size_t i = 0; i < model.collisionPairs.size(); ++i) {
    const auto d = data.distanceResults[i].min_distance;
    if (i != pair_index && data.activeCollisionPairs[i] && d > 0.0 && d < 10.0) {
      competitor = i;
      break;
    }
  }
  ASSERT_LT(competitor, model.collisionPairs.size());
  margins.assign(model.collisionPairs.size(), 0.0);
  margins[competitor] = 10.0;
  ASSERT_TRUE(scene.setCollisionPairMargins(margins).has_value());
  for (std::size_t i = 0; i < model.collisionPairs.size(); ++i) {
    data.activeCollisionPairs[i] = (i == pair_index || i == competitor);
    if (!data.activeCollisionPairs[i]) data.distanceResults[i].min_distance = 1000.0;
  }
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto first = computer.compute(request(fixture, joint_goal(fixture)));
  ASSERT_FALSE(first.ok());
  EXPECT_EQ(first.error().code, "planning_failed");
  EXPECT_TRUE(core::HasReason(first.error(),
                              core::ErrorReason::native_start_state_collision));
  // CHANGED-BY: sx-3045 (typed errors): the old map's failure_stage,
  // classification absence, collision_body_a/b and signed distance are not
  // emitted by the start-state refusal (handback proposal).
  ASSERT_TRUE(data.activeCollisionPairs[competitor]);
  ASSERT_GT(data.distanceResults[competitor].min_distance, 0.0);
  ASSERT_LT(data.distanceResults[competitor].min_distance, margins[competitor]);
  const auto stale_contact = data.distanceResults[pair_index].min_distance;
  ASSERT_LT(stale_contact, 0.0);
  data.activeCollisionPairs[pair_index] = false;
  const auto second = computer.compute(request(fixture, joint_goal(fixture)));
  ASSERT_FALSE(second.ok());
  ASSERT_FALSE(data.activeCollisionPairs[pair_index]);
  ASSERT_DOUBLE_EQ(data.distanceResults[pair_index].min_distance, stale_contact);
  for (std::size_t i = 0; i < pair_index; ++i)
    ASSERT_GT(data.distanceResults[i].min_distance, 0.0);
  EXPECT_EQ(second.error().code, "planning_failed");
  EXPECT_TRUE(core::HasReason(second.error(),
                              core::ErrorReason::native_start_state_collision));
  // CHANGED-BY: sx-3045 (typed errors): failure_stage, classification and the
  // signed distance are not emitted by the start-state refusal.
}

// A refused goal that is only closer than the clearance is named as that, a
// goal in contact is not: the preview shows contacts without the clearance.
TEST(RoboPlanCandidateComputerTest, RefusedGoalTellsAClearanceFromAContact) {
  auto fixture = make_fixture();
  auto& scene = *fixture.scene;
  const auto full_start = scene.toFullJointPositions("arm", fixture.start);
  const auto full_goal = scene.toFullJointPositions("arm", fixture.goal);
  const Eigen::Vector3d tool =
      scene.forwardKinematics(full_goal, "tool0").block<3, 1>(0, 3);
  Eigen::Matrix4d pose = Eigen::Matrix4d::Identity();
  pose(0, 3) = 100.0;
  ASSERT_TRUE(scene.addSphereGeometry("near_goal", "universe", roboplan::Sphere(0.01), pose,
                                      Eigen::Vector4d(0.2, 0.4, 0.8, 1.0)).has_value());
  const auto ids = scene.getCollisionGeometryIds("near_goal");
  ASSERT_TRUE(ids.has_value());
  const auto& model = scene.getCollisionModel();
  std::vector<std::size_t> pairs;
  for (std::size_t i = 0; i < model.collisionPairs.size(); ++i)
    if (model.collisionPairs[i].first == ids->front() || model.collisionPairs[i].second == ids->front())
      pairs.push_back(i);
  ASSERT_FALSE(pairs.empty());
  const auto nearest = [&](const Eigen::VectorXd& state) {
    scene.computeCollisionDistances(state);
    double distance = std::numeric_limits<double>::infinity();
    for (const auto i : pairs)
      distance = std::min(distance, scene.getCollisionData().distanceResults[i].min_distance);
    return distance;
  };
  // From outside towards the tool at the goal until the sphere is this near.
  const Eigen::Vector3d outward = Eigen::Vector3d(tool.x(), tool.y(), 0.0).normalized();
  const auto approach = [&](double below) {
    for (double offset = 1.0; offset >= 0.0; offset -= 0.002) {
      pose.block<3, 1>(0, 3) = tool + offset * outward;
      EXPECT_TRUE(scene.updateGeometryPlacement("near_goal", "universe", pose).has_value());
      if (nearest(full_goal) < below) return;
    }
  };
  constexpr double kClearance = 0.02;
  std::vector<double> margins(model.collisionPairs.size(), 0.0);
  for (const auto i : pairs) margins[i] = kClearance;
  ASSERT_TRUE(scene.setCollisionPairMargins(margins).has_value());
  const auto refused = [&] {
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
    const auto result = computer.compute(request(fixture, joint_goal(fixture)));
    EXPECT_FALSE(result.ok());
    if (result.ok()) return manyforge::link::ErrorDetailsPlanningFailureT{};
    EXPECT_TRUE(HasReason(result.error(), ErrorReason::native_goal_state_collision))
        << ErrorJson(result.error());
    const auto* details =
        DetailsOf<manyforge::link::ErrorDetailsPlanningFailureT>(result.error());
    EXPECT_NE(details, nullptr);
    return details == nullptr ? manyforge::link::ErrorDetailsPlanningFailureT{} : *details;
  };

  approach(kClearance / 2);
  ASSERT_GT(nearest(full_goal), 0.0);
  ASSERT_GT(nearest(full_start), kClearance);
  const auto near = refused();
  EXPECT_EQ(near.component_id, fixture.binding.controllable_component_id.value());
  EXPECT_EQ(near.rejected_joint_names, fixture.binding.compiled_joint_names);
  EXPECT_EQ(near.rejected_positions_rad, values(fixture.goal));
  EXPECT_EQ(near.classification, "clearance");
  EXPECT_FALSE(near.collision_body_a.empty());
  EXPECT_FALSE(near.collision_clearance_m.empty());

  approach(-1e-4);
  ASSERT_LT(nearest(full_goal), 0.0);
  ASSERT_GT(nearest(full_start), kClearance);
  const auto contact = refused();
  EXPECT_TRUE(contact.classification.empty());
  EXPECT_FALSE(contact.collision_body_a.empty());
}

TEST(RoboPlanCandidateComputerTest, CollisionCheckStepMustBePositive) {
  auto fixture = make_fixture();
  // CHANGED-BY: sx-3045 (typed ctor refusal): a failed binding validation is
  // the typed invalid_request, not a prose std::invalid_argument.
  try {
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                       {0x1234U, 65'536U, 0.01, 0.0});
    FAIL() << "a zero collision-check step must be refused";
  } catch (const TypedError &error) {
    EXPECT_EQ(error.error().code, "invalid_request");
    EXPECT_TRUE(core::HasReason(error.error(),
                                core::ErrorReason::native_candidate_binding_invalid));
  }
  EXPECT_NO_THROW(RoboPlanCandidateComputer(fixture.scene, fixture.binding,
                                            {0x1234U, 65'536U, 0.01, 0.02}));
}

TEST(RoboPlanCandidateComputerTest,
     MovingPoseGoalKeepsItsAuthoredPoseAfterTheInteriorJoin) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  const auto target =
      fixture.scene->forwardKinematics(fixture.goal, "tool0", "base");
  input.motion = PoseGoalDTO{pose(target)};
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  const auto &final = result.value().waypoints.back().positions_rad;
  const Eigen::VectorXd positions =
      Eigen::Map<const Eigen::VectorXd>(final.data(), final.size());
  const auto reached = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", positions), "tool0", "base");
  EXPECT_LE((reached.block<3, 1>(0, 3) - target.block<3, 1>(0, 3)).norm(),
            input.tolerances.translation_tol_m);
  EXPECT_LE(Eigen::AngleAxisd(reached.block<3, 3>(0, 0).transpose() *
                              target.block<3, 3>(0, 0))
                .angle(),
            input.tolerances.rotation_tol_rad);
  EXPECT_FALSE(result.value().cartesian_fidelity_metrics);
}

TEST(RoboPlanCandidateComputerTest,
     MovingPreparationAllowsAnActuallyRestingSource) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  input.start_state.velocities.reset();
  input.moving_replacement->suffix_start_state = input.start_state;
  for (auto &point :
       input.moving_replacement->source_prefix_trajectory.waypoints) {
    point.positions_rad = values(fixture.start);
    point.velocities_rad_s.assign(fixture.binding.resources.size(), 0.0);
    point.accelerations_rad_s2.assign(fixture.binding.resources.size(), 0.0);
  }
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(result.value().waypoints.back().positions_rad,
            values(fixture.goal));
}

TEST(RoboPlanCandidateComputerTest,
     ZeroVelocityWithNonzeroAccelerationCannotSelectARestSuffixEntry) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  input.start_state.velocities = std::vector<CoordinateVelocityDTO>(
      fixture.binding.resources.size(), AngularVelocityDTO{0.0});
  input.moving_replacement->suffix_start_state = input.start_state;
  input.motion = ResolvedJointGoalDTO{fixture.binding.resources,
                                      fixture.binding.compiled_joint_names,
                                      values(fixture.start)};
  for (auto &point :
       input.moving_replacement->source_prefix_trajectory.waypoints) {
    point.positions_rad = values(fixture.start);
    point.velocities_rad_s.assign(fixture.binding.resources.size(), 0.0);
  }
  ASSERT_TRUE(std::any_of(
      input.moving_replacement->source_prefix_trajectory.waypoints.back()
          .accelerations_rad_s2.begin(),
      input.moving_replacement->source_prefix_trajectory.waypoints.back()
          .accelerations_rad_s2.end(),
      [](double value) { return value != 0.0; }));
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(result.error(),
                              core::ErrorReason::native_moving_connector_unqualified));
}

TEST(RoboPlanCandidateComputerTest,
     MovingSourcePositionOvershootCannotBeHiddenBySuffixCertificates) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  const auto positions = fixture.scene->getPositionLimitVectors("arm", false);
  ASSERT_TRUE(positions);
  input.moving_replacement->source_prefix_trajectory.waypoints[1]
      .positions_rad[0] = positions->second[0] + 1.0;
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(result.error(),
                              core::ErrorReason::native_moving_position_bounds_unqualified));
}

TEST(RoboPlanCandidateComputerTest,
     MovingPartialJointGoalRetainsOriginalCapturedUnselectedTargets) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  const auto index = fixture.binding.resources.size() - 1U;
  input.motion =
      ResolvedJointGoalDTO{{fixture.binding.resources[index]},
                           {fixture.binding.compiled_joint_names[index]},
                           {fixture.goal[static_cast<Eigen::Index>(index)]}};
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});

  const auto result = computer.compute(input);

  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  auto expected = values(fixture.start);
  expected[index] = fixture.goal[static_cast<Eigen::Index>(index)];
  EXPECT_EQ(result.value().waypoints.back().positions_rad, expected);
  const auto seed =
      angular_position_projection(input.moving_replacement->suffix_start_state);
  ASSERT_TRUE(seed.ok());
  EXPECT_NE(seed.value(), values(fixture.start));
}

TEST(RoboPlanCandidateComputerTest,
     MovingIncomingLimitViolationCannotBeRepairedByDurationSearch) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  for (std::size_t index = 0; index < fixture.binding.resources.size(); ++index)
    input.dynamics_limits.push_back(
        {fixture.binding.resources[index],
         fixture.binding.compiled_joint_names[index],
         JointDynamicsLimitDTO{0.00001, std::nullopt, std::nullopt}});
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(result.error(),
                              core::ErrorReason::native_moving_incoming_limits_violated));
}

TEST(RoboPlanCandidateComputerTest,
     MovingSourceIdentitySeedAndDerivedEvidenceMutationsAreRefused) {
  auto fixture = make_fixture();
  const auto input = moving_request(fixture);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  auto changed = input;
  changed.moving_replacement->source_binding_epoch = ExecutionBindingEpoch(0U);
  EXPECT_FALSE(computer.compute(changed).ok());
  changed = input;
  changed.moving_replacement->source_prefix_trajectory.runtime_scale_bounds =
      TrajectoryRuntimeScaleBoundsDTO{-4.0, 16.0, 1.0};
  EXPECT_FALSE(computer.compute(changed).ok());
  changed = input;
  changed.moving_replacement->suffix_start_state.positions[0] =
      AngularPositionDTO{0.0};
  EXPECT_FALSE(computer.compute(changed).ok());
  changed = input;
  changed.moving_replacement->source_prefix_trajectory.waypoints[1]
      .accelerations_rad_s2.clear();
  EXPECT_FALSE(computer.compute(changed).ok());
}

TEST(RoboPlanCandidateComputerTest,
     MovingRetainedDynamicsEvidenceComposesWithChangedBoundaryBounds) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  input.start_state.velocities.reset();
  input.moving_replacement->suffix_start_state = input.start_state;
  auto &prefix = input.moving_replacement->source_prefix_trajectory;
  for (auto &point : prefix.waypoints) {
    point.positions_rad = values(fixture.start);
    point.velocities_rad_s.assign(fixture.binding.resources.size(), 0.0);
    point.accelerations_rad_s2.assign(fixture.binding.resources.size(), 0.0);
  }
  // Known stationary incumbent: retain its already-selected conservative box.
  prefix.runtime_scale_bounds =
      TrajectoryRuntimeScaleBoundsDTO{0.05, 0.2, 1.01};
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  const auto &bounds = *result.value().runtime_scale_bounds;
  EXPECT_GT(bounds.max_rate_per_s, 0.0);
  EXPECT_LE(bounds.max_rate_per_s, prefix.runtime_scale_bounds->max_rate_per_s);
  EXPECT_GT(bounds.max_rate_change_per_s2, 0.0);
  EXPECT_LE(bounds.max_rate_change_per_s2,
            prefix.runtime_scale_bounds->max_rate_change_per_s2);
  EXPECT_GE(bounds.max_stop_path_rate, 1.0);
  EXPECT_LE(bounds.max_stop_path_rate,
            prefix.runtime_scale_bounds->max_stop_path_rate);
  EXPECT_EQ(result.value().waypoints.back().positions_rad,
            values(fixture.goal));
  EXPECT_EQ(prefix.waypoints.front().positions_rad,
            result.value().waypoints.front().positions_rad);
}

TEST(
    RoboPlanCandidateComputerTest,
    MovingCartesianDeclaresTheUnqualifiedBlendConstraintWithoutFabricatingEvidence) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  input.motion = CartesianPathDTO{};
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(
      result.error(), core::ErrorReason::native_moving_cartesian_blend_proof_unavailable));
}

TEST(RoboPlanCandidateComputerTest, CancellationStopsInsideRrtAndShortcutting) {
  // OD-603: the cancel check is RoboPlan's stop request inside the RRT and
  // shortcut loops (patch 0020), so a cancel ends a running search within
  // one iteration and is answered with the stage it stopped in. A sphere at
  // the tool's middle position blocks the direct path, so RRT iterates and
  // its path has corners for the shortcutter.
  auto fixture = make_fixture();
  const Eigen::VectorXd middle = 0.5 * (fixture.start + fixture.goal);
  Eigen::Matrix4d at_middle = fixture.scene->forwardKinematics(middle, "tool0");
  const auto added = fixture.scene->addSphereGeometry(
      "blocking_sphere", "universe", roboplan::Sphere(0.05), at_middle,
      Eigen::Vector4d(0.5, 0.5, 0.5, 1.0));
  ASSERT_TRUE(added.has_value()) << added.error();
  ASSERT_FALSE(fixture.scene->hasCollisions(fixture.start));
  ASSERT_FALSE(fixture.scene->hasCollisions(fixture.goal));
  ASSERT_TRUE(fixture.scene->hasCollisions(middle));
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  // Trip the control from poll `trip` on: the stage the request stopped in.
  const auto stopped_at = [&](std::size_t trip) {
    std::size_t polls = 0U;
    const auto result = computer.compute(
        input, RoboPlanCandidateControl{[&polls, trip] { return ++polls >= trip; }, {}});
    if (result.ok()) return std::string("completed");
    EXPECT_TRUE(core::HasReason(result.error(),
                                core::ErrorReason::planning_cancelled_by_interrupt));
    const auto* details =
        core::DetailsOf<link::ErrorDetailsPlanningFailureT>(result.error());
    return details != nullptr ? details->failure_stage : std::string{};
  };
  // Stages follow each other as `trip` grows. Without the stop request each
  // of the two stages is reached by exactly one poll, its own checkpoint.
  std::map<std::string, std::size_t> polls_per_stage;
  for (std::size_t trip = 1U; polls_per_stage["shortcut"] < 2U; ++trip) {
    const auto stage = stopped_at(trip);
    ASSERT_NE(stage, "completed") << "shortcutting was never stopped inside";
    ++polls_per_stage[stage];
  }
  EXPECT_GT(polls_per_stage["rrt"], 1U);
  EXPECT_GE(polls_per_stage["shortcut"], 2U);
}

TEST(RoboPlanCandidateComputerTest,
     MovingPreparationHonorsCancellationAndItsSingleWholeDeadline) {
  auto fixture = make_fixture();
  const auto input = moving_request(fixture);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto cancelled = computer.compute(input, {[] { return true; }, {}});
  ASSERT_FALSE(cancelled.ok());
  EXPECT_TRUE(core::HasReason(cancelled.error(),
                              core::ErrorReason::planning_cancelled_by_interrupt));
  const auto expired = computer.compute(input, {{}, [] { return true; }});
  ASSERT_FALSE(expired.ok());
  EXPECT_TRUE(core::HasReason(expired.error(), core::ErrorReason::planning_timeout));
}

TEST(RoboPlanCandidateComputerTest,
     JointGoalReturnsTheExactAddressedPortableTrajectory) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01});

  const auto result = computer.compute(
      request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)}));

  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  ASSERT_TRUE(result.value().runtime_scale_bounds->nominal_time_multiplier);
  EXPECT_GE(*result.value().runtime_scale_bounds->nominal_time_multiplier, 1.0);
  EXPECT_EQ(result.value().resources, fixture.binding.resources);
  EXPECT_EQ(result.value().joint_names,
            fixture.binding.compiled_joint_names);
  ASSERT_GE(result.value().waypoints.size(), 2U);
  EXPECT_EQ(result.value().waypoints.front().positions_rad,
            values(fixture.start));
  EXPECT_EQ(result.value().waypoints.back().positions_rad,
            values(fixture.goal));
}

TEST(RoboPlanCandidateComputerTest,
     FinalInterpolantJerkCapReservesLiveScalingHeadroom) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  for (std::size_t index = 0; index < fixture.binding.resources.size();
       ++index) {
    JointDynamicsLimitDTO limit;
    limit.max_jerk_rad_s3 = 10.0;
    input.dynamics_limits.push_back(
        {fixture.binding.resources[index],
         fixture.binding.compiled_joint_names[index], limit});
  }
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  roboplan::JointTrajectory native;
  native.joint_names = result.value().joint_names;
  for (const auto &waypoint : result.value().waypoints) {
    native.times.push_back(waypoint.time_from_start_s);
    native.positions.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.positions_rad.data(), waypoint.positions_rad.size()));
    native.velocities.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.velocities_rad_s.data(), waypoint.velocities_rad_s.size()));
    native.accelerations.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.accelerations_rad_s2.data(),
        waypoint.accelerations_rad_s2.size()));
  }
  const auto model_v = fixture.scene->getVelocityLimitVectors("arm");
  const auto model_a = fixture.scene->getAccelerationLimitVectors("arm");
  ASSERT_TRUE(model_v && model_a);
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const auto measured = detail::measure_cartesian_joint_dynamics_envelope(
      contract, native, values(model_v->second), values(model_a->second), {});
  ASSERT_TRUE(measured.ok());
  ASSERT_TRUE(measured.value().complete);
  const auto &bounds = *result.value().runtime_scale_bounds;
  EXPECT_GE(bounds.max_stop_path_rate, 1.0);
  for (std::size_t i = 0; i < measured.value().joint_derivatives.size(); ++i) {
    EXPECT_LE(measured.value().joint_derivatives[i].velocity *
                  bounds.max_stop_path_rate,
              model_v->second[static_cast<Eigen::Index>(i)] *
                      input.speed_profile.velocity_scale +
                  1e-9);
  }
  core::detail::RuntimeScaleGovernor scale(
      1.0, {bounds.max_rate_per_s, bounds.max_rate_change_per_s2});
  ASSERT_TRUE(scale.retarget(0.2));
  RecordProperty(
      "trajectory_duration_s",
      std::to_string(result.value().waypoints.back().time_from_start_s));
  RecordProperty("scale_100_to_20_percent_s",
                 std::to_string(scale.remaining_transition_s()));
  for (const auto &derivative : measured.value().joint_derivatives) {
    EXPECT_LE(derivative.jerk, 8.0 + 1e-6);
    EXPECT_LE(derivative.jerk +
                  3.0 * derivative.acceleration * bounds.max_rate_per_s +
                  derivative.velocity * bounds.max_rate_change_per_s2,
              10.0 + 1e-6);
  }
}

TEST(RoboPlanCandidateComputerTest,
     JointMoveStopHeadroomIncludesItsTcpSpeedCap) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  input.speed_profile.max_tcp_linear_speed_mps = 0.05;
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  const double rate = result.value().runtime_scale_bounds->max_stop_path_rate;
  ASSERT_GE(rate, 1.0);
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  // Re-measure the delivered samples, at nominal speed and traversed at the
  // maximum Stop rate. This exercises the complete producer, not just a
  // hand-written DTO.
  roboplan::JointTrajectory native;
  native.joint_names = result.value().joint_names;
  for (const auto &waypoint : result.value().waypoints) {
    native.times.push_back(waypoint.time_from_start_s / rate);
    native.positions.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.positions_rad.data(), waypoint.positions_rad.size()));
    native.velocities.emplace_back(
        rate *
        Eigen::Map<const Eigen::VectorXd>(waypoint.velocities_rad_s.data(),
                                          waypoint.velocities_rad_s.size()));
    native.accelerations.emplace_back(
        rate * rate *
        Eigen::Map<const Eigen::VectorXd>(
            waypoint.accelerations_rad_s2.data(),
            waypoint.accelerations_rad_s2.size()));
  }
  const auto at_stop_rate =
      detail::measure_tcp_sample_speed_ratio(contract, nullptr, fixture.scene,
                                             native);
  ASSERT_TRUE(at_stop_rate.has_value());
  EXPECT_LE(*at_stop_rate, 1.0 + 1e-9);
  for (auto &velocity : native.velocities)
    velocity /= rate;
  const auto nominal =
      detail::measure_tcp_sample_speed_ratio(contract, nullptr, fixture.scene,
                                             native);
  ASSERT_TRUE(nominal.has_value());
  EXPECT_LE(*nominal, 1.0 + 1e-9);
}

// The TCP bound inside TOPP-RA holds the 0.98 target at the samples and
// slows only where the cap binds, so without jerk it is never slower than
// timing within the joint limits and stretching uniformly to the same target.
TEST(RoboPlanCandidateComputerTest,
     TcpSpeedBoundInsideToppraHoldsTargetAndBeatsUniformStretch) {
  auto fixture = make_fixture();
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", SpeedProfileDTO{1.0, 1.0, 0.25}, {}};
  roboplan::PathParameterizerTOPPRA toppra(fixture.scene, "arm");
  const roboplan::JointPath path{fixture.binding.compiled_joint_names,
                                 {fixture.start, fixture.goal}};
  roboplan::TOPPRAOptions options;
  const auto unbounded = toppra.generate(path, options);
  ASSERT_TRUE(unbounded.has_value()) << unbounded.error();
  const auto unbounded_ratio = detail::measure_tcp_sample_speed_ratio(
      contract, nullptr, fixture.scene, *unbounded);
  ASSERT_TRUE(unbounded_ratio.has_value());
  ASSERT_GT(*unbounded_ratio, 1.0);  // the cap binds

  auto bound = detail::make_tcp_speed_path_velocity_bound(contract, nullptr,
                                                          fixture.scene);
  ASSERT_TRUE(bound.has_value());
  options.max_path_velocity = std::move(*bound);
  const auto bounded = toppra.generate(path, options);
  ASSERT_TRUE(bounded.has_value()) << bounded.error();
  const auto bounded_ratio = detail::measure_tcp_sample_speed_ratio(
      contract, nullptr, fixture.scene, *bounded);
  ASSERT_TRUE(bounded_ratio.has_value());
  EXPECT_LE(*bounded_ratio, 1.0);
  EXPECT_GE(*bounded_ratio, 0.9 * detail::kTcpSpeedTargetFraction);
  const double uniform_stretch =
      unbounded->times.back() * *unbounded_ratio /
      detail::kTcpSpeedTargetFraction;
  // Up to grid error.
  EXPECT_LE(bounded->times.back(), uniform_stretch * (1.0 + 1e-2));
}

// Motion timing fast: TOPP-RA times joint moves within the nominal
// acceleration share (0.8 of the limit), so the live-scaling headroom costs
// no extra uniform stretch: the nominal multiplier stays near one (it was >=
// sqrt(1/0.8) whenever the acceleration limit bound) and the delivered
// samples keep the headroom.
TEST(RoboPlanCandidateComputerTest,
     FastJointMoveKeepsAccelerationHeadroomWithoutAUniformStretch) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputerConfig config{0x1234U, 65'536U, 0.01};
  config.motion_timing = MotionTimingDTO::kFast;
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, config);
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  input.speed_profile.max_tcp_linear_speed_mps = 100.0;  // never binds
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  const auto &bounds = *result.value().runtime_scale_bounds;
  ASSERT_TRUE(bounds.nominal_time_multiplier);
  EXPECT_LT(*bounds.nominal_time_multiplier, 1.1);
  const Eigen::VectorXd model_acceleration =
      fixture.scene->getAccelerationLimitVectors("arm")->second.cwiseAbs();
  double ratio = 0.0;
  for (const auto &waypoint : result.value().waypoints)
    for (std::size_t joint = 0; joint < waypoint.accelerations_rad_s2.size();
         ++joint)
      ratio = std::max(
          ratio, std::abs(waypoint.accelerations_rad_s2[joint]) /
                     (input.speed_profile.acceleration_scale *
                      model_acceleration[static_cast<Eigen::Index>(joint)]));
  EXPECT_LE(ratio, 0.8 * 1.02);
  EXPECT_GE(ratio, 0.7);  // the acceleration limit binds
}

[[nodiscard]] roboplan::JointTrajectory native_trajectory(
    const TrajectoryDTO &trajectory) {
  roboplan::JointTrajectory native;
  native.joint_names = trajectory.joint_names;
  for (const auto &waypoint : trajectory.waypoints) {
    native.times.push_back(waypoint.time_from_start_s);
    native.positions.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.positions_rad.data(), waypoint.positions_rad.size()));
    native.velocities.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.velocities_rad_s.data(), waypoint.velocities_rad_s.size()));
    native.accelerations.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.accelerations_rad_s2.data(),
        waypoint.accelerations_rad_s2.size()));
  }
  return native;
}

TEST(RoboPlanCandidateComputerTest, TcpChordFindsMotionBetweenZeroVelocitySamples) {
  auto fixture = make_fixture();
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  const detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const auto tcp_position = [&](const Eigen::VectorXd &q) {
    return fixture.scene->forwardKinematics(
        fixture.scene->toFullJointPositions("arm", q), "tool0", "base")
        .block<3, 1>(0, 3).eval();
  };
  const auto start = tcp_position(fixture.start);
  Eigen::VectorXd end = fixture.start;
  double displacement = 0.0;
  for (Eigen::Index joint = 0; joint < end.size(); ++joint) {
    auto candidate = fixture.start;
    candidate[joint] += 0.01;
    const double distance = (tcp_position(candidate) - start).norm();
    if (distance > displacement) {
      end = candidate;
      displacement = distance;
    }
  }
  ASSERT_GT(displacement, 1e-6);
  roboplan::JointTrajectory trajectory;
  trajectory.joint_names = fixture.binding.compiled_joint_names;
  trajectory.times = {0.0, 0.001};
  trajectory.positions = {fixture.start, end};
  trajectory.velocities = {Eigen::VectorXd::Zero(end.size()), Eigen::VectorXd::Zero(end.size())};
  trajectory.accelerations = {Eigen::VectorXd::Zero(end.size()), Eigen::VectorXd::Zero(end.size())};
  const auto sampled = detail::measure_tcp_sample_speed_ratio(contract, nullptr, fixture.scene, trajectory);
  const auto chord = detail::measure_tcp_chord_speed_ratio(contract, fixture.scene, trajectory, {});
  ASSERT_TRUE(sampled);
  ASSERT_TRUE(chord.ok()) << core::ErrorJson(chord.error());
  EXPECT_NEAR(*sampled, 0.0, 1e-12);
  const double cap = *input.speed_profile.max_tcp_linear_speed_mps * input.speed_profile.velocity_scale;
  EXPECT_NEAR(chord.value(), displacement / (0.001 * cap), 1e-8);
  ASSERT_GT(chord.value(), 1.0);
  auto tcp_as_base = contract;
  tcp_as_base.compiled_base_frame = "tool0";
  const auto relative_to_itself = detail::measure_tcp_chord_speed_ratio(
      tcp_as_base, fixture.scene, trajectory, {});
  ASSERT_TRUE(relative_to_itself.ok()) << core::ErrorJson(relative_to_itself.error());
  EXPECT_NEAR(relative_to_itself.value(), 0.0, 1e-9);

  // The validator compares absolute m/s to its admitted cap with 1e-8
  // tolerance; the preparation helper must report that absolute speed even
  // when the request's velocity scale is fractional.
  const double validator_cap = *input.speed_profile.max_tcp_linear_speed_mps;
  for (const double delta : {-2e-8, 0.5e-8, 2e-8}) {
    auto at_threshold = trajectory;
    at_threshold.times = {0.0, displacement / (validator_cap + delta)};
    const auto speed = detail::measure_tcp_chord_speed_mps(
        contract, fixture.scene, at_threshold, {}, 1.0);
    ASSERT_TRUE(speed.ok()) << core::ErrorJson(speed.error());
    EXPECT_NEAR(speed.value(), validator_cap + delta, 1e-12);
    EXPECT_EQ(speed.value() > validator_cap + 1e-8, delta > 1e-8);
  }
  auto late = trajectory;
  late.times = {100000000.0, 100000000.25};
  constexpr double multiplier = 1.3;
  const auto rounded = detail::measure_tcp_chord_speed_mps(
      contract, fixture.scene, late, {}, multiplier);
  ASSERT_TRUE(rounded.ok()) << core::ErrorJson(rounded.error());
  const volatile double later_time = late.times[1] * multiplier;
  const volatile double earlier_time = late.times[0] * multiplier;
  EXPECT_DOUBLE_EQ(rounded.value(), displacement / (later_time - earlier_time));

  // A single stretch by the stricter peak yields the approved 0.98 target.
  trajectory.times.back() *= std::max(*sampled, chord.value()) / detail::kTcpSpeedTargetFraction;
  const auto stretched = detail::measure_tcp_chord_speed_ratio(contract, fixture.scene, trajectory, {});
  ASSERT_TRUE(stretched.ok()) << core::ErrorJson(stretched.error());
  EXPECT_NEAR(stretched.value(), detail::kTcpSpeedTargetFraction, 1e-9);
}

// Peak joint jerk between consecutive samples (finite difference).
[[nodiscard]] double peak_sample_jerk(const TrajectoryDTO &trajectory) {
  double peak = 0.0;
  for (std::size_t k = 1U; k < trajectory.waypoints.size(); ++k) {
    const auto &a = trajectory.waypoints[k - 1U];
    const auto &b = trajectory.waypoints[k];
    const double dt = b.time_from_start_s - a.time_from_start_s;
    for (std::size_t j = 0U; j < a.accelerations_rad_s2.size(); ++j)
      peak = std::max(peak, std::abs(b.accelerations_rad_s2[j] -
                                     a.accelerations_rad_s2[j]) / dt);
  }
  return peak;
}

// The Deployment default is smooth (robot_defaults.tsv).
TEST(RoboPlanCandidateComputerTest, MotionTimingDefaultsToSmooth) {
  EXPECT_EQ(kDefaultMotionTimingName, "smooth");
  EXPECT_EQ(kDefaultMotionTiming, MotionTimingDTO::kSmooth);
  EXPECT_EQ(RoboPlanCandidateComputerConfig{}.motion_timing,
            MotionTimingDTO::kSmooth);
  EXPECT_EQ(parse_motion_timing("fast"), MotionTimingDTO::kFast);
  EXPECT_FALSE(parse_motion_timing("rp3"));
}

// Smooth: TOPP-RA within the full joint limits, then one uniform
// stretch until the TCP is at its 0.98 target at the samples. Undoing the
// stretch gives back a trajectory at the full acceleration limit. Fast
// on the same path is quicker with far larger jerk; the TCP holds in
// both.
TEST(RoboPlanCandidateComputerTest,
     SmoothStretchesUniformlyToTheTcpTargetAndFastHoldsItInsideToppra) {
  auto fixture = make_fixture();
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  input.speed_profile.max_tcp_linear_speed_mps = 0.25;
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const Eigen::VectorXd model_acceleration =
      fixture.scene->getAccelerationLimitVectors("arm")->second.cwiseAbs();
  std::map<MotionTimingDTO, TrajectoryDTO> timed;
  for (const auto timing : {MotionTimingDTO::kSmooth, MotionTimingDTO::kFast}) {
    SCOPED_TRACE(static_cast<int>(timing));
    RoboPlanCandidateComputerConfig config{0x1234U, 65'536U, 0.01};
    config.motion_timing = timing;
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, config);
    const auto result = computer.compute(input);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    ASSERT_TRUE(result.value().runtime_scale_bounds);
    const auto tcp = detail::measure_tcp_sample_speed_ratio(
        contract, nullptr, fixture.scene, native_trajectory(result.value()));
    ASSERT_TRUE(tcp.has_value());
    const auto chord = detail::measure_tcp_chord_speed_ratio(
        contract, fixture.scene, native_trajectory(result.value()), {});
    ASSERT_TRUE(chord.ok()) << core::ErrorJson(chord.error());
    EXPECT_LE(*tcp, 1.0 + 1e-9);
    EXPECT_LE(chord.value(), 1.0 + 1e-9);
    const double multiplier =
        *result.value().runtime_scale_bounds->nominal_time_multiplier;
    if (timing == MotionTimingDTO::kSmooth) {
      EXPECT_NEAR(std::max(*tcp, chord.value()), detail::kTcpSpeedTargetFraction, 1e-6);
      EXPECT_GT(multiplier, 1.5);  // the TCP target binds the stretch
      double acceleration = 0.0;
      for (const auto &waypoint : result.value().waypoints)
        for (std::size_t j = 0; j < waypoint.accelerations_rad_s2.size(); ++j)
          acceleration = std::max(
              acceleration,
              std::abs(waypoint.accelerations_rad_s2[j]) * multiplier *
                  multiplier /
                  (input.speed_profile.acceleration_scale *
                   model_acceleration[static_cast<Eigen::Index>(j)]));
      EXPECT_GE(acceleration, 0.85);  // the acceleration limit binds
      EXPECT_LE(acceleration, 1.02);
    } else {
      EXPECT_LT(multiplier, 1.1);
    }
    timed.emplace(timing, result.value());
  }
  const auto &smooth = timed.at(MotionTimingDTO::kSmooth);
  const auto &fast = timed.at(MotionTimingDTO::kFast);
  EXPECT_GT(smooth.waypoints.back().time_from_start_s,
            fast.waypoints.back().time_from_start_s);
  EXPECT_LT(peak_sample_jerk(smooth), peak_sample_jerk(fast));
  RecordProperty("smooth_duration_s",
                 std::to_string(smooth.waypoints.back().time_from_start_s));
  RecordProperty("fast_duration_s",
                 std::to_string(fast.waypoints.back().time_from_start_s));
  RecordProperty("smooth_peak_jerk", std::to_string(peak_sample_jerk(smooth)));
  RecordProperty("fast_peak_jerk", std::to_string(peak_sample_jerk(fast)));
}

// Jerk limits stay one more condition of the final stretch in both
// motion timings, on top of the TCP limit.
TEST(RoboPlanCandidateComputerTest, JerkLimitsStackOnBothMotionTimings) {
  auto fixture = make_fixture();
  auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  input.speed_profile.max_tcp_linear_speed_mps = 0.25;
  for (std::size_t index = 0; index < fixture.binding.resources.size();
       ++index) {
    JointDynamicsLimitDTO limit;
    limit.max_jerk_rad_s3 = 10.0;
    input.dynamics_limits.push_back(
        {fixture.binding.resources[index],
         fixture.binding.compiled_joint_names[index], limit});
  }
  const auto model_v = fixture.scene->getVelocityLimitVectors("arm");
  const auto model_a = fixture.scene->getAccelerationLimitVectors("arm");
  ASSERT_TRUE(model_v && model_a);
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  for (const auto timing : {MotionTimingDTO::kSmooth, MotionTimingDTO::kFast}) {
    SCOPED_TRACE(static_cast<int>(timing));
    RoboPlanCandidateComputerConfig config{0x1234U, 65'536U, 0.01};
    config.motion_timing = timing;
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, config);
    const auto result = computer.compute(input);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    const auto native = native_trajectory(result.value());
    const auto measured = detail::measure_cartesian_joint_dynamics_envelope(
        contract, native, values(model_v->second), values(model_a->second),
        {});
    ASSERT_TRUE(measured.ok());
    ASSERT_TRUE(measured.value().complete);
    for (const auto &derivative : measured.value().joint_derivatives)
      EXPECT_LE(derivative.jerk, 8.0 + 1e-6);
    const auto tcp = detail::measure_tcp_sample_speed_ratio(
        contract, nullptr, fixture.scene, native);
    ASSERT_TRUE(tcp.has_value());
    EXPECT_LE(*tcp, 1.0 + 1e-9);
  }
}

TEST(RoboPlanCandidateComputerTest,
     TcpSpeedBoundIsUnavailableWithoutAResolvableTcpOrLimit) {
  auto fixture = make_fixture();
  detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "missing_frame", SpeedProfileDTO{1.0, 1.0, 0.25}, {}};
  EXPECT_FALSE(detail::make_tcp_speed_path_velocity_bound(contract, nullptr,
                                                          fixture.scene));
  contract.compiled_tcp_frame = "tool0";
  contract.speed_profile.max_tcp_linear_speed_mps.reset();
  EXPECT_FALSE(detail::make_tcp_speed_path_velocity_bound(contract, nullptr,
                                                          fixture.scene));
}

TEST(RoboPlanCandidateComputerTest,
     EarlyAndSteadyStopUseActualRoboPlanOutputWithJerkOff) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto candidate = computer.compute(
      request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)}));
  ASSERT_TRUE(candidate.ok()) << core::ErrorJson(candidate.error());
  const auto &trajectory = candidate.value();
  MotionInterruptStopProfileDTO profile;
  profile.profile_id = "test-stop";
  profile.stop_mode = MotionInterruptStopMode::kSoftOnPath;
  profile.deceleration_time_s = 1.0;
  for (const auto &joint : trajectory.joint_names)
    profile.per_joint_max_deceleration.emplace(joint,
                                               AngularAccelerationDTO{4.0});
  SoftOnPathPlannerConfig config;
  config.allow_model_velocity_fallback = true;
  config.jerk_limits_enabled = false;
  config.stop_traj_delta_s = 0.02;
  for (double fraction : {0.02, 0.4}) {
    const double cursor =
        trajectory.waypoints.back().time_from_start_s * fraction;
    const auto current = sample_trajectory(trajectory, cursor);
    ASSERT_TRUE(current.ok());
    SoftOnPathInitialStateDTO initial;
    initial.state = {trajectory.joint_names, current.value().positions_rad,
                     current.value().velocities_rad_s};
    initial.trajectory_time_from_start_s = cursor;
    initial.velocity_source = SoftOnPathStateSource::kModelDerived;
    const auto stopped =
        plan_soft_on_path_stop(trajectory, profile, initial, config);
    ASSERT_TRUE(stopped.ok())
        << "fraction=" << fraction << ": " << core::ErrorJson(stopped.error());
    EXPECT_EQ(stopped.value().jerk_limit_source, "disabled");
    for (double velocity : stopped.value()
                               .replacement_trajectory.waypoints.back()
                               .velocities_rad_s)
      EXPECT_NEAR(velocity, 0.0, 1e-10);
  }
}

// A straight constant-speed line can be stopped on its path, jerk limits on,
// anywhere in its cruise. Positions that disagree with the line's own
// velocities by only 1e-5 rad between 10 ms samples read as hundreds of
// rad/s^3 of jerk and refuse the on-path Stops (RoboPlan patch 0021).
TEST(RoboPlanCandidateComputerTest,
     StopsStayOnThePathAcrossAConstantSpeedStraightLine) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const Eigen::VectorXd ready = ready_positions(fixture);
  const Eigen::Matrix4d start = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", ready), "tool0", "base");
  Eigen::Matrix4d end = start;
  end(2, 3) -= 0.2;
  CartesianPathDTO path;
  path.waypoints = {pose(start), pose(end)};
  path.blend_radii_m = {0.0, 0.0};
  path.speed_mode = CartesianSpeedModeDTO::kConstantSpeed;
  auto input = request(fixture, path, &ready);
  // 0.05 m/s with a joint sample every 5 mm (half the tolerance). This long
  // arm bends less per millimetre than a small one, whose jerk at the default
  // 5 mm tolerance is about the same.
  input.tolerances.translation_tol_m = 0.01;
  input.speed_profile = SpeedProfileDTO{0.5, 1.0, 0.1};
  const auto candidate = computer.compute(input);
  ASSERT_TRUE(candidate.ok()) << core::ErrorJson(candidate.error());
  const auto &trajectory = candidate.value();
  const double duration = trajectory.waypoints.back().time_from_start_s;
  // Cruise only, with room for the 1 s Stop before the line's own braking.
  ASSERT_GT(duration, 4.0);

  // The largest jerk of the quintic between samples, in the middle of the
  // move: about 0.1 rad/s^3 here, about 400 without the patch. The Stop's
  // default limit below is 74 rad/s^3.
  double peak_jerk = 0.0;
  for (std::size_t i = 1U; i < trajectory.waypoints.size(); ++i) {
    const auto &from = trajectory.waypoints[i - 1U];
    const auto &to = trajectory.waypoints[i];
    if (from.time_from_start_s < 0.2 * duration ||
        to.time_from_start_s > 0.8 * duration)
      continue;
    const double h = to.time_from_start_s - from.time_from_start_s;
    for (std::size_t j = 0U; j < from.positions_rad.size(); ++j) {
      const double d = to.positions_rad[j] - from.positions_rad[j];
      const double v0 = h * from.velocities_rad_s[j];
      const double v1 = h * to.velocities_rad_s[j];
      const double a0 = h * h * from.accelerations_rad_s2[j];
      const double a1 = h * h * to.accelerations_rad_s2[j];
      const double c3 = 10.0 * d - 6.0 * v0 - 4.0 * v1 - 1.5 * a0 + 0.5 * a1;
      const double c4 = -15.0 * d + 8.0 * v0 + 7.0 * v1 + 1.5 * a0 - a1;
      const double c5 = 6.0 * d - 3.0 * v0 - 3.0 * v1 - 0.5 * a0 + 0.5 * a1;
      for (const double r : {0.0, 0.5, 1.0})
        peak_jerk = std::max(
            peak_jerk,
            std::abs(6.0 * c3 + r * (24.0 * c4 + r * 60.0 * c5)) / (h * h * h));
    }
  }
  EXPECT_LT(peak_jerk, 20.0);

  MotionInterruptStopProfileDTO profile;
  profile.profile_id = "test-stop";
  profile.stop_mode = MotionInterruptStopMode::kSoftOnPath;
  profile.deceleration_time_s = 1.0;
  for (const auto &joint : trajectory.joint_names)
    profile.per_joint_max_deceleration.emplace(joint,
                                               AngularAccelerationDTO{10.0});
  SoftOnPathPlannerConfig config;
  config.allow_model_velocity_fallback = true;
  config.jerk_limits_enabled = true;
  config.stop_traj_delta_s = 0.1;
  for (int step = 0; step <= 10; ++step) {
    const double cursor = duration * (0.15 + 0.05 * step);
    const auto current = sample_trajectory(trajectory, cursor);
    ASSERT_TRUE(current.ok());
    SoftOnPathInitialStateDTO initial;
    initial.state = {trajectory.joint_names, current.value().positions_rad,
                     current.value().velocities_rad_s};
    initial.trajectory_time_from_start_s = cursor;
    initial.velocity_source = SoftOnPathStateSource::kModelDerived;
    const auto stopped =
        plan_soft_on_path_stop(trajectory, profile, initial, config);
    if (!stopped.ok()) {
      ADD_FAILURE() << "cursor=" << cursor << ": "
                    << core::ErrorJson(stopped.error());
      continue;
    }
    EXPECT_EQ(stopped.value().jerk_limit_source, "default");
  }
}

TEST(RoboPlanCandidateComputerTest,
     JointSubsetRetainsAuthoredPairsAndUsesStartForUnselectedCoordinates) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01});
  const std::size_t last = fixture.binding.resources.size() - 1U;
  const ResolvedJointGoalDTO subset{
      {fixture.binding.resources[last], fixture.binding.resources.front()},
      {fixture.binding.compiled_joint_names[last], fixture.binding.compiled_joint_names.front()},
      {fixture.goal[static_cast<Eigen::Index>(last)], fixture.goal[0]}};

  const auto result = computer.compute(request(fixture, ResolvedMotionSpecDTO{subset}));

  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  auto expected = fixture.start;
  expected[0] = fixture.goal[0];
  expected[static_cast<Eigen::Index>(last)] = fixture.goal[static_cast<Eigen::Index>(last)];
  EXPECT_EQ(result.value().waypoints.back().positions_rad, values(expected));
  EXPECT_EQ(result.value().resources, fixture.binding.resources);
  EXPECT_EQ(result.value().joint_names, fixture.binding.compiled_joint_names);
}

TEST(RoboPlanCandidateComputerTest, ScalesAbsoluteJointCapsIndependentlyAfterResolvingCeilings) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01});
  for (const auto& [velocity_scale, acceleration_scale] :
       {std::pair{0.25, 0.8}, std::pair{0.8, 0.25}, std::pair{0.0005, 0.8}}) {
    SCOPED_TRACE(velocity_scale);
    if (velocity_scale < 0.001) {
      // A short path keeps this sub-floor regression small. Retiming must
      // reduce the model-scaled velocity to the tighter cap, never raise it.
      fixture.goal = fixture.start;
      fixture.goal[0] += 0.001;
    }
    auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
    input.speed_profile = {velocity_scale, acceleration_scale, std::nullopt};
    for (std::size_t index = 0; index < fixture.binding.resources.size(); ++index) {
      input.dynamics_limits.push_back(
          {fixture.binding.resources[index],
           fixture.binding.compiled_joint_names[index],
           {0.7, 1.2, std::nullopt}});
    }
    const auto result = computer.compute(input);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    ASSERT_TRUE(result.value().runtime_scale_bounds);
    const double stop_rate =
        result.value().runtime_scale_bounds->max_stop_path_rate;
    for (const auto &waypoint : result.value().waypoints) {
      ASSERT_EQ(waypoint.velocities_rad_s.size(),
                fixture.binding.resources.size());
      ASSERT_EQ(waypoint.accelerations_rad_s2.size(),
                fixture.binding.resources.size());
      for (const auto velocity : waypoint.velocities_rad_s)
        EXPECT_LE(std::abs(velocity), 0.7 * velocity_scale);
      for (const auto velocity : waypoint.velocities_rad_s)
        EXPECT_LE(stop_rate * std::abs(velocity), 0.7 * velocity_scale + 1e-10);
      for (const auto acceleration : waypoint.accelerations_rad_s2)
        EXPECT_LE(std::abs(acceleration), 1.2 * acceleration_scale);
    }
  }
}

TEST(RoboPlanCandidateComputerTest,
     AlreadyAtTargetUsesOrdinaryStationaryTrajectory) {
  auto fixture = make_fixture();
  fixture.goal = fixture.start;
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const auto current =
      pose(fixture.scene->forwardKinematics(fixture.start, "tool0", "base"));
  CartesianPathDTO path;
  path.waypoints = {current, current};
  for (const auto &motion : std::vector<ResolvedMotionSpecDTO>{
           joint_goal(fixture), PoseGoalDTO{current}, path}) {
    SCOPED_TRACE(motion.index());
    const auto result = computer.compute(request(fixture, motion));
    EXPECT_TRUE(result.ok()) << core::ErrorJson(result.error());
    if (!result.ok())
      continue;
    ASSERT_GE(result.value().waypoints.size(), 2U);
    const double duration = result.value().waypoints.back().time_from_start_s;
    EXPECT_GT(duration, 0.0);
    if (std::holds_alternative<CartesianPathDTO>(motion)) {
      EXPECT_EQ(result.value().cartesian_waypoint_times_s,
                (std::vector<double>{0.0, duration}));
    }
    for (const auto &waypoint : result.value().waypoints) {
      ASSERT_EQ(waypoint.positions_rad.size(),
                static_cast<std::size_t>(fixture.start.size()));
      for (std::size_t joint = 0U; joint < waypoint.positions_rad.size();
           ++joint)
        EXPECT_NEAR(waypoint.positions_rad[joint],
                    fixture.start[static_cast<Eigen::Index>(joint)], 1e-8);
    }
  }
}

TEST(RoboPlanCandidateComputerTest,
     ReturningToStartDoesNotDiscardIntermediateCartesianDestination) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const Eigen::Matrix4d start =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  Eigen::Matrix4d middle = start;
  middle(0, 3) += 0.01;
  CartesianPathDTO path;
  path.waypoints = {pose(start), pose(middle), pose(start)};
  path.max_translation_step_m = 0.005;
  path.max_rotation_step_rad = 0.05;
  const auto candidate_request = request(fixture, path);
  const auto result = computer.compute(candidate_request);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().cartesian_fidelity_metrics.has_value());
  const auto &fidelity = *result.value().cartesian_fidelity_metrics;
  EXPECT_DOUBLE_EQ(fidelity.requested_translation_tolerance_m,
                   candidate_request.tolerances.translation_tol_m);
  EXPECT_DOUBLE_EQ(fidelity.requested_rotation_tolerance_rad,
                   candidate_request.tolerances.rotation_tol_rad);
  EXPECT_LE(fidelity.certified_max_translation_error_m,
            candidate_request.tolerances.translation_tol_m);
  EXPECT_LE(fidelity.certified_max_rotation_error_rad,
            candidate_request.tolerances.rotation_tol_rad);
  ASSERT_EQ(result.value().cartesian_waypoint_times_s.size(), 3U);
  EXPECT_GT(result.value().cartesian_waypoint_times_s[1], 0.0);
  EXPECT_LT(result.value().cartesian_waypoint_times_s[1],
            result.value().cartesian_waypoint_times_s.back());
  const auto sample = sample_trajectory(
      result.value(), result.value().cartesian_waypoint_times_s[1]);
  ASSERT_TRUE(sample.ok());
  const auto positions = Eigen::Map<const Eigen::VectorXd>(
      sample.value().positions_rad.data(), sample.value().positions_rad.size());
  const auto actual = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", positions), "tool0", "base");
  EXPECT_LE((actual.block<3, 1>(0, 3) - middle.block<3, 1>(0, 3)).norm(),
            candidate_request.tolerances.translation_tol_m);
}

TEST(RoboPlanCandidateComputerTest,
     SmallPoseGoalsLandOnTargetNotAtTheRequestToleranceEdge) {
  // GUI jog tolerances (5 mm / 0.05 rad) stay the acceptance check; the
  // reached pose must not stop at their edge (or at the seed for sub-mm goals).
  auto fixture = make_fixture();
  // This configuration has free +X travel (see the Cartesian return test).
  fixture.start = fixture.goal;
  for (const double delta_m : {0.01, 0.0005}) {
    RoboPlanCandidateComputer computer(
        fixture.scene, fixture.binding,
        RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
    Eigen::Matrix4d target =
        fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
    target(0, 3) += delta_m;
    auto input =
        request(fixture, ResolvedMotionSpecDTO{PoseGoalDTO{pose(target)}});
    input.tolerances = TolerancesDTO{1.0e-4, 5.0e-3, 5.0e-2};
    const auto result = computer.compute(input);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error()) << " delta " << delta_m;
    const auto &final = result.value().waypoints.back().positions_rad;
    const Eigen::VectorXd positions =
        Eigen::Map<const Eigen::VectorXd>(final.data(), final.size());
    const auto reached = fixture.scene->forwardKinematics(
        fixture.scene->toFullJointPositions("arm", positions), "tool0",
        "base");
    EXPECT_LE((reached.block<3, 1>(0, 3) - target.block<3, 1>(0, 3)).norm(),
              1.0e-4)
        << "delta " << delta_m;
    EXPECT_LE(Eigen::AngleAxisd(reached.block<3, 3>(0, 0).transpose() *
                                target.block<3, 3>(0, 0))
                  .angle(),
              1.0e-3)
        << "delta " << delta_m;
  }
}

TEST(RoboPlanCandidateComputerTest, CartesianTrackingPreservesStopReason) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;
  const auto start =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  Eigen::Matrix4d end = start;
  end(0, 3) += 0.01;
  CartesianPathDTO line;
  line.waypoints = {pose(start), pose(end)};
  const auto input = request(fixture, line);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x4321U, 65'536U, 0.01});
  for (const bool cancel : {true, false}) {
    // Past densification and into RoboPlan, before the trajectory is timed.
    std::size_t polls = 0;
    const auto stop = [&] { return ++polls >= 30U; };
    const auto result = computer.compute(
        input, cancel ? RoboPlanCandidateControl{stop, {}}
                      : RoboPlanCandidateControl{{}, stop});
    ASSERT_FALSE(result.ok());
    if (cancel) {
      EXPECT_TRUE(core::HasReason(
          result.error(), core::ErrorReason::planning_cancelled_by_interrupt));
      const auto *details =
          core::DetailsOf<link::ErrorDetailsPlanningFailureT>(result.error());
      ASSERT_NE(details, nullptr);
      EXPECT_EQ(details->failure_stage, "cartesian_tracking");
    } else {
      EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::planning_timeout));
      const auto *details =
          core::DetailsOf<link::ErrorDetailsPlanningJobT>(result.error());
      ASSERT_NE(details, nullptr);
      EXPECT_EQ(details->failure_stage, "cartesian_tracking");
    }
  }
}

TEST(RoboPlanCandidateComputerTest,
     PoseGoalRefinementNeverStartsAfterCancellationOrDeadline) {
  // A Stop or deadline that arrives while the first IK solve runs is seen
  // right after it: the request ends there and refinement never starts.
  auto fixture = make_fixture();
  fixture.start = fixture.goal;
  Eigen::Matrix4d target =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  target(0, 3) += 0.01;
  auto input =
      request(fixture, ResolvedMotionSpecDTO{PoseGoalDTO{pose(target)}});
  input.tolerances = TolerancesDTO{1.0e-4, 5.0e-3, 5.0e-2};
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  for (const bool cancel : {true, false}) {
    SCOPED_TRACE(cancel ? "cancellation" : "deadline");
    // Each stage polls the control once; trip it from poll `trip` on.
    const auto stopped_at = [&](std::size_t trip) {
      std::size_t polls = 0U;
      const std::function<bool()> tripped = [&polls, trip] {
        return ++polls >= trip;
      };
      const auto result = computer.compute(
          input, cancel ? RoboPlanCandidateControl{tripped, {}}
                        : RoboPlanCandidateControl{{}, tripped});
      if (result.ok()) return std::string("completed");
      if (cancel) {
        EXPECT_TRUE(core::HasReason(
            result.error(), core::ErrorReason::planning_cancelled_by_interrupt));
        const auto* details =
            core::DetailsOf<link::ErrorDetailsPlanningFailureT>(result.error());
        return details != nullptr ? details->failure_stage : std::string{};
      }
      EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::planning_timeout));
      const auto* details =
          core::DetailsOf<link::ErrorDetailsPlanningJobT>(result.error());
      return details != nullptr ? details->failure_stage : std::string{};
    };
    std::size_t before_ik = 0U;
    for (std::size_t trip = 1U; before_ik == 0U && trip <= 8U; ++trip) {
      if (stopped_at(trip) == "before_ik") before_ik = trip;
    }
    ASSERT_NE(before_ik, 0U);
    if (cancel) {
      // Each try of the solve polls the cancel (patch 0020): stopped there,
      // the solve reports the cancel. The first poll after its tries is the
      // refinement's.
      EXPECT_EQ(stopped_at(before_ik + 1U), "ik");
      std::size_t trip = before_ik + 2U;
      while (trip < before_ik + 60U && stopped_at(trip) == "ik") ++trip;
      EXPECT_EQ(stopped_at(trip), "before_ik_refinement");
    } else {
      // The deadline is not polled inside the solve.
      EXPECT_EQ(stopped_at(before_ik + 1U), "before_ik_refinement");
    }
  }
}

TEST(RoboPlanCandidateComputerTest,
     PoseGoalWithNoIkBudgetLeftKeepsTheAcceptedFirstSolve) {
  // The first solve accepts the seed for a 0.5 mm goal within 5 mm. With the
  // whole budget spent by then, refinement is skipped and the accepted
  // solution (the seed) is the result.
  auto fixture = make_fixture();
  fixture.start = fixture.goal;
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  Eigen::Matrix4d target =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  target(0, 3) += 0.0005;
  auto input =
      request(fixture, ResolvedMotionSpecDTO{PoseGoalDTO{pose(target)}});
  input.tolerances = TolerancesDTO{1.0e-4, 5.0e-3, 5.0e-2};
  input.planning_timeout_s = 1.0e-9;
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(result.value().waypoints.back().positions_rad,
            values(fixture.start));
}

TEST(RoboPlanCandidateComputerTest,
     PoseAndCartesianInputsUseTheSameExactProjection) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const auto goal_pose = pose(fixture.scene->forwardKinematics(
      fixture.goal, "tool0", "base"));

  const auto pose_result = computer.compute(
      request(fixture, ResolvedMotionSpecDTO{PoseGoalDTO{goal_pose}}));
  ASSERT_TRUE(pose_result.ok()) << core::ErrorJson(pose_result.error());
  EXPECT_EQ(pose_result.value().resources, fixture.binding.resources);

  const Eigen::VectorXd cartesian_start =
      fixture.scene->getCurrentJointPositions();
  const Eigen::Matrix4d start_pose =
      fixture.scene->forwardKinematics(cartesian_start, "tool0", "base");
  Eigen::Matrix4d end_pose = start_pose;
  end_pose(0, 3) += 0.01;
  Eigen::Matrix4d middle_pose = start_pose;
  middle_pose(0, 3) += 0.005;
  CartesianPathDTO path;
  path.waypoints = {pose(start_pose), pose(middle_pose), pose(end_pose)};
  path.max_translation_step_m = 0.005;
  path.max_rotation_step_rad = 0.05;
  path.max_angular_speed_rad_s = 0.25;
  path.max_linear_acceleration_mps2 = 0.25;
  path.max_angular_acceleration_rad_s2 = 1.0;
  const auto cartesian_result = computer.compute(request(
      fixture, ResolvedMotionSpecDTO{std::move(path)}, &cartesian_start));
  ASSERT_TRUE(cartesian_result.ok()) << core::ErrorJson(cartesian_result.error());
  ASSERT_TRUE(cartesian_result.value().cartesian_fidelity_metrics.has_value());
  EXPECT_EQ(cartesian_result.value().resources, fixture.binding.resources);
  EXPECT_EQ(cartesian_result.value().joint_names,
            fixture.binding.compiled_joint_names);
  const auto &milestones = cartesian_result.value().cartesian_waypoint_times_s;
  ASSERT_EQ(milestones.size(), 3U);
  EXPECT_DOUBLE_EQ(milestones.front(), 0.0);
  EXPECT_DOUBLE_EQ(milestones.back(),
                   cartesian_result.value().waypoints.back().time_from_start_s);
  ASSERT_GT(milestones[1], 0.0);
  ASSERT_LT(milestones[1], milestones.back());
  const auto sample =
      sample_trajectory(cartesian_result.value(), milestones[1]);
  ASSERT_TRUE(sample.ok());
  const auto positions = Eigen::Map<const Eigen::VectorXd>(
      sample.value().positions_rad.data(), sample.value().positions_rad.size());
  const auto actual = fixture.scene->forwardKinematics(
      fixture.scene->toFullJointPositions("arm", positions), "tool0", "base");
  EXPECT_LE((actual.block<3, 1>(0, 3) - middle_pose.block<3, 1>(0, 3)).norm(),
            5e-3);
  EXPECT_TRUE(pose_result.value().cartesian_waypoint_times_s.empty());
  EXPECT_FALSE(pose_result.value().cartesian_fidelity_metrics.has_value());
}

TEST(RoboPlanCandidateComputerTest,
     CrossInstanceAndGeneratedNameMismatchesFailBeforePlanning) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  auto mismatched =
      request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  mismatched.model_instance_id = ModelInstanceId("model-b");

  const auto model_result = computer.compute(mismatched);
  ASSERT_FALSE(model_result.ok());
  EXPECT_TRUE(core::HasReason(model_result.error(),
                              core::ErrorReason::native_candidate_request_binding_mismatch));

  mismatched = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
  auto& goal = std::get<ResolvedJointGoalDTO>(mismatched.motion);
  goal.joint_names.front() = "caller_selected_joint";
  const auto name_result = computer.compute(mismatched);
  ASSERT_FALSE(name_result.ok());
  EXPECT_TRUE(core::HasReason(name_result.error(),
                              core::ErrorReason::native_joint_goal_binding_mismatch));
}

TEST(RoboPlanCandidateComputerTest,
     UnresolvedTargetsInvalidCapsAndCancellationFailClosed) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});

  const auto named = computer.compute(request(
      fixture, ResolvedMotionSpecDTO{NamedTargetDTO{"home"}}));
  ASSERT_FALSE(named.ok());
  EXPECT_TRUE(core::HasReason(named.error(), core::ErrorReason::unresolved_named_target));

  auto capped = request(fixture,
                        ResolvedMotionSpecDTO{joint_goal(fixture)});
  JointDynamicsLimitDTO jerk;
  jerk.max_jerk_rad_s3 = -1.0;
  capped.dynamics_limits.push_back(ResolvedResourceDynamicsLimitDTO{
      fixture.binding.resources.front(),
      fixture.binding.compiled_joint_names.front(), jerk});
  const auto cap_result = computer.compute(capped);
  ASSERT_FALSE(cap_result.ok());
  EXPECT_TRUE(core::HasReason(cap_result.error(),
                              core::ErrorReason::invalid_joint_dynamics_limit));

  capped.dynamics_limits.front().limit.max_jerk_rad_s3 = 1.0;
  capped.dynamics_limits.front().compiled_joint_name = "absent_joint";
  const auto absent_joint = computer.compute(capped);
  ASSERT_FALSE(absent_joint.ok());
  EXPECT_TRUE(core::HasReason(absent_joint.error(),
                              core::ErrorReason::invalid_joint_dynamics_limit));
  capped.dynamics_limits.front().resource_id = ResourceId("absent_resource");
  const auto absent_resource = computer.compute(capped);
  ASSERT_FALSE(absent_resource.ok());
  EXPECT_TRUE(core::HasReason(absent_resource.error(),
                              core::ErrorReason::unsupported_joint_dynamics_limit));

  const RoboPlanCandidateControl cancelled{[] { return true; }, {}};
  const auto cancelled_result = computer.compute(
      request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)}), cancelled);
  ASSERT_FALSE(cancelled_result.ok());
  EXPECT_TRUE(core::HasReason(cancelled_result.error(),
                              core::ErrorReason::planning_cancelled_by_interrupt));
}

// Core supplies the stationary successor's already-clamped PlanRequest timeout;
// smooth compute additionally deducts time spent checking its moving prefix.
// These are the actual solver-option constructors used by compute, not a test
// planner. The Core request assertion and source clamp prove which cap arrives.
TEST(RoboPlanCandidateComputerTest,
     ProductionSolverOptionsPreserveTheBoundedTakeoverPlanningTimeout) {
  for (const double capped_timeout : {0.1, 0.2, 0.5}) {
    SCOPED_TRACE(capped_timeout);
    for (const auto optimize :
         {PlannerOptimizeDTO::kFirst, PlannerOptimizeDTO::kRrtStar,
          PlannerOptimizeDTO::kBestOfN}) {
      SCOPED_TRACE(static_cast<int>(optimize));
      PlannerSettingsDTO planner;
      planner.optimize = optimize;
      const auto options =
          production_rrt_options("arm", capped_timeout, 0U, planner);
      EXPECT_DOUBLE_EQ(options.max_planning_time, capped_timeout);
    }
  }
}

TEST(RoboPlanCandidateComputerTest, EveryPlannerBlockPlansTheJointGoal) {
  // Deployment default (RRT-Connect, first path) and each override mode.
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  std::vector<PlannerOverrideDTO> overrides{PlannerOverrideDTO{}};
  overrides.resize(4U);
  overrides[1].search = PlannerSearchDTO::kRrt;
  overrides[1].optimize = PlannerOptimizeDTO::kFirst;
  overrides[2].optimize = PlannerOptimizeDTO::kRrtStar;
  overrides[2].max_nodes = 500U;
  overrides[3].optimize = PlannerOptimizeDTO::kBestOfN;
  overrides[3].n = 3U;
  overrides[3].collision_check_step_rad = 0.02;
  for (const auto &planner : overrides) {
    SCOPED_TRACE(planner.optimize ? static_cast<int>(*planner.optimize) : -1);
    auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
    input.planner = planner;
    const auto result = computer.compute(input);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    EXPECT_EQ(result.value().waypoints.back().positions_rad,
              values(fixture.goal));
  }
}

TEST(RoboPlanCandidateComputerTest, OutOfRangePlannerOverrideIsRefused) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  std::vector<PlannerOverrideDTO> invalid(4U);
  invalid[0].n = 1U;
  invalid[1].n = kMaxPlannerBestOfN + 1U;
  invalid[2].max_nodes = 10U;
  invalid[3].collision_check_step_rad = 0.0;
  for (const auto &planner : invalid) {
    auto input = request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
    input.planner = planner;
    const auto result = computer.compute(input);
    ASSERT_FALSE(result.ok());
    EXPECT_TRUE(core::HasReason(result.error(),
                                core::ErrorReason::native_candidate_request_numeric_invalid));
  }
}

TEST(RoboPlanCandidateComputerTest,
     RealMovingAndStationarySuccessorCandidatesRefuseAnExpiredSourceClock) {
  for (const bool moving : {true, false}) {
    SCOPED_TRACE(moving ? "smooth moving replacement"
                        : "stationary spring successor shape");
    auto fixture = make_fixture();
    auto input =
        moving ? moving_request(fixture)
               : request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)});
    // Full B belongs to this successor. A stationary candidate receives its
    // min(P, residual B) from Core; it has no moving-prefix budget field.
    constexpr Duration preparation_budget = 500'000'000;
    if (input.moving_replacement)
      input.moving_replacement->remaining_preparation_budget_s = 0.5;
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                       {0x1234U, 65'536U, 0.01});
    for (const double capped_timeout : {0.1, 0.2, 0.5}) {
      SCOPED_TRACE(capped_timeout);
      input.planning_timeout_s = capped_timeout;
      FakeClock source_clock;
      // Exact boundary from the caller's real clock contract, no wall-clock test.
      source_clock.set(preparation_budget);
      std::size_t deadline_checks{};
      const auto deadline_expired = [&] {
        ++deadline_checks;
        return source_clock.now() >= preparation_budget;
      };
      const RoboPlanCandidateControl control{{}, deadline_expired};
      const auto expired = computer.compute(input, control);
      ASSERT_FALSE(expired.ok());
      EXPECT_TRUE(core::HasReason(expired.error(), core::ErrorReason::planning_timeout));
      EXPECT_GT(deadline_checks, 0U);
    }
  }
}

TEST(RoboPlanCandidateComputerTest, MovingPlanningDeadlineIsSuffixOnlyAndDoesNotRestartAtCompute) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  input.moving_replacement->remaining_planning_budget_s = 1.0;
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  std::size_t suffix_checks = 0U;
  const RoboPlanCandidateControl control{
      {}, [] { return false; }, [&] { ++suffix_checks; return true; }};
  const auto expired = computer.compute(input, control);
  ASSERT_FALSE(expired.ok());
  EXPECT_TRUE(core::HasReason(expired.error(), core::ErrorReason::planning_timeout));
  EXPECT_GT(suffix_checks, 0U);

  // The same private suffix callback has no authority over ordinary requests.
  const auto before = suffix_checks;
  const auto ordinary = computer.compute(
      request(fixture, ResolvedMotionSpecDTO{joint_goal(fixture)}), control);
  ASSERT_TRUE(ordinary.ok()) << core::ErrorJson(ordinary.error());
  EXPECT_EQ(suffix_checks, before);
}

TEST(RoboPlanCandidateComputerTest, MovingPlanningBudgetRejectsInvalidOrAlreadyConsumedCaps) {
  auto fixture = make_fixture();
  auto input = moving_request(fixture);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  for (const double cap : {0.0, -1.0, std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()}) {
    input.moving_replacement->remaining_planning_budget_s = cap;
    const auto result = computer.compute(input);
    ASSERT_FALSE(result.ok());
    EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::native_moving_source_invalid));
  }
  // A positive cap smaller than one clock tick expires during local setup.
  // The whole preparation budget remains available; this is the suffix cap.
  input.moving_replacement->remaining_planning_budget_s = 1e-300;
  const auto expired = computer.compute(input);
  ASSERT_FALSE(expired.ok());
  EXPECT_TRUE(core::HasReason(expired.error(), core::ErrorReason::planning_timeout));
}


// -- Corner blend radius (densification geometry) ---------------------------

[[nodiscard]] Pose3DTO planar_pose(double x, double y, double yaw = 0.0) {
  const Eigen::Quaterniond orientation(
      Eigen::AngleAxisd(yaw, Eigen::Vector3d::UnitZ()));
  return Pose3DTO{{x, y, 0.0},
                  {orientation.x(), orientation.y(), orientation.z(),
                   orientation.w()}};
}

[[nodiscard]] CartesianPathDTO corner_path(std::vector<Pose3DTO> waypoints,
                                           std::vector<double> radii) {
  CartesianPathDTO path;
  path.waypoints = std::move(waypoints);
  path.blend_radii_m = std::move(radii);
  path.max_translation_step_m = 0.005;
  path.max_rotation_step_rad = 0.05;
  return path;
}

[[nodiscard]] bool contains_position(
    const std::vector<Eigen::Matrix4d> &poses, const Eigen::Vector3d &point) {
  return std::any_of(poses.begin(), poses.end(), [&](const auto &pose) {
    return (pose.template block<3, 1>(0, 3) - point).norm() < 1e-9;
  });
}

TEST(CartesianCornerBlendTest, RoundsCornerWithArcTangentToBothSegments) {
  const auto dense = detail::densify_cartesian_path(
      corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                   planar_pose(0.1, 0.1)},
                  {0.0, 0.02, 0.0}),
      RoboPlanCandidateControl{});
  ASSERT_TRUE(dense.ok()) << core::ErrorJson(dense.error());
  const auto &poses = dense.value().poses;
  // Tangent points 0.02 m before and after the corner; the corner itself is cut.
  EXPECT_TRUE(contains_position(poses, {0.08, 0.0, 0.0}));
  EXPECT_TRUE(contains_position(poses, {0.1, 0.02, 0.0}));
  EXPECT_FALSE(contains_position(poses, {0.1, 0.0, 0.0}));
  // A 90 degree turn at tangent distance 0.02 m has radius 0.02 m about
  // (0.08, 0.02); every sample between the tangent points lies on it.
  const Eigen::Vector3d center(0.08, 0.02, 0.0);
  std::size_t on_arc = 0U;
  for (const auto &pose : poses) {
    const Eigen::Vector3d position = pose.block<3, 1>(0, 3);
    if (position.x() > 0.08 + 1e-9 && position.y() < 0.02 - 1e-9) {
      EXPECT_NEAR((position - center).norm(), 0.02, 1e-12);
      ++on_arc;
    }
  }
  EXPECT_GE(on_arc, 30U);
  // The waypoint stands for the arc middle.
  const auto &indices = dense.value().source_waypoint_dense_indices;
  ASSERT_EQ(indices.size(), 3U);
  EXPECT_EQ(indices.front(), 0U);
  EXPECT_EQ(indices.back(), poses.size() - 1U);
  const Eigen::Vector3d middle = poses[indices[1]].block<3, 1>(0, 3);
  const double half = 0.02 * std::sqrt(0.5);
  EXPECT_NEAR((middle - Eigen::Vector3d(0.08 + half, 0.02 - half, 0.0)).norm(),
              0.0, 1e-12);
  // No sample-to-sample direction change reaches RoboPlan's corner tolerance.
  for (std::size_t index = 2U; index < poses.size(); ++index) {
    const Eigen::Vector3d before = (poses[index - 1U].block<3, 1>(0, 3) -
                                    poses[index - 2U].block<3, 1>(0, 3))
                                       .normalized();
    const Eigen::Vector3d after = (poses[index].block<3, 1>(0, 3) -
                                   poses[index - 1U].block<3, 1>(0, 3))
                                      .normalized();
    EXPECT_LE(std::acos(std::clamp(before.dot(after), -1.0, 1.0)),
              detail::kCornerArcMaxTurnRad + 1e-9)
        << index;
  }
}

TEST(CartesianCornerBlendTest, ClampsRadiusToHalfOfEachAdjacentSegment) {
  const auto dense = detail::densify_cartesian_path(
      corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                   planar_pose(0.1, 0.04)},
                  {0.0, 1.0, 0.0}),
      RoboPlanCandidateControl{});
  ASSERT_TRUE(dense.ok()) << core::ErrorJson(dense.error());
  // Half of the 0.04 m segment: the arc ends where the last segment ends its
  // first half and starts 0.02 m before the corner.
  EXPECT_TRUE(contains_position(dense.value().poses, {0.08, 0.0, 0.0}));
  EXPECT_TRUE(contains_position(dense.value().poses, {0.1, 0.02, 0.0}));
  EXPECT_TRUE(contains_position(dense.value().poses, {0.1, 0.04, 0.0}));
}

// A 10 mm corner is resolved at least every 1 mm (r/20 = 0.5 mm), on the
// arc and in the tolerances RoboPlan's Bounded resolution steps by (half of
// each).
TEST(CartesianCornerBlendTest, TenMillimetreCornerIsResolvedWithinAMillimetre) {
  const auto dense = detail::densify_cartesian_path(
      corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                   planar_pose(0.1, 0.1)},
                  {0.0, 0.01, 0.0}),
      RoboPlanCandidateControl{});
  ASSERT_TRUE(dense.ok()) << core::ErrorJson(dense.error());
  EXPECT_NEAR(dense.value().smallest_corner_radius_m, 0.01, 1e-12);
  const auto &poses = dense.value().poses;
  for (std::size_t index = 1U; index < poses.size(); ++index) {
    const Eigen::Vector3d position = poses[index].block<3, 1>(0, 3);
    if (position.x() > 0.09 + 1e-9 && position.y() < 0.01 - 1e-9) {
      EXPECT_LE((position - poses[index - 1U].block<3, 1>(0, 3)).norm(),
                0.001)
          << index;
    }
  }
  const auto resolution =
      detail::cartesian_resolution_tolerances(dense.value(), 0.005, 0.01);
  EXPECT_NEAR(0.5 * resolution.translation_m, 0.0005, 1e-12);
  EXPECT_NEAR(resolution.rotation_rad / 0.01, resolution.translation_m / 0.005,
              1e-12);

  // Without a rounded corner, or with a step already fine enough, the node's
  // own tolerances apply.
  for (const auto &path :
       {corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                     planar_pose(0.1, 0.1)},
                    {0.0, 0.0, 0.0}),
        corner_path({planar_pose(0.0, 0.0), planar_pose(0.2, 0.0),
                     planar_pose(0.2, 0.2)},
                    {0.0, 0.08, 0.0})}) {
    const auto coarse =
        detail::densify_cartesian_path(path, RoboPlanCandidateControl{});
    ASSERT_TRUE(coarse.ok()) << core::ErrorJson(coarse.error());
    const auto unchanged =
        detail::cartesian_resolution_tolerances(coarse.value(), 0.005, 0.01);
    EXPECT_DOUBLE_EQ(unchanged.translation_m, 0.005);
    EXPECT_DOUBLE_EQ(unchanged.rotation_rad, 0.01);
  }
}

TEST(CartesianCornerBlendTest, ZeroRadiusAndReversalKeepTheExactCorner) {
  for (const auto &path :
       {corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                     planar_pose(0.1, 0.1)},
                    {0.0, 0.0, 0.0}),
        corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                     planar_pose(0.1, 0.1)},
                    {}),
        corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                     planar_pose(0.0, 0.0)},
                    {0.0, 0.02, 0.0})}) {
    const auto dense =
        detail::densify_cartesian_path(path, RoboPlanCandidateControl{});
    ASSERT_TRUE(dense.ok()) << core::ErrorJson(dense.error());
    const auto &corner =
        dense.value().poses[dense.value().source_waypoint_dense_indices[1]];
    EXPECT_NEAR((corner.block<3, 1>(0, 3) - Eigen::Vector3d(0.1, 0.0, 0.0))
                    .norm(),
                0.0, 1e-12);
    // Straight segments only: 0.1 m / 0.005 m steps each.
    EXPECT_EQ(dense.value().poses.size(), 41U);
  }
}

TEST(CartesianCornerBlendTest, RoundedCornerKeepsOrientationAndItsRateContinuous) {
  const auto dense = detail::densify_cartesian_path(
      corner_path({planar_pose(0.0, 0.0, 0.0), planar_pose(0.1, 0.0, 0.2),
                   planar_pose(0.1, 0.1, 0.4)},
                  {0.0, 0.02, 0.0}),
      RoboPlanCandidateControl{});
  ASSERT_TRUE(dense.ok()) << core::ErrorJson(dense.error());
  const auto &poses = dense.value().poses;
  const auto yaw = [](const Eigen::Matrix4d &pose) {
    return std::atan2(pose(1, 0), pose(0, 0));
  };
  EXPECT_NEAR(yaw(poses.front()), 0.0, 1e-12);
  EXPECT_NEAR(yaw(poses.back()), 0.4, 1e-12);
  // Rotation per metre is 2 rad/m on both segments; it may rise inside the
  // arc but changes by well under RoboPlan's 17.5 % between samples.
  double rate_before = 0.0;
  for (std::size_t index = 1U; index < poses.size(); ++index) {
    const double length = (poses[index].block<3, 1>(0, 3) -
                           poses[index - 1U].block<3, 1>(0, 3))
                              .norm();
    const double turn = yaw(poses[index]) - yaw(poses[index - 1U]);
    ASSERT_GT(length, 0.0);
    EXPECT_GT(turn, 0.0) << index;
    const double rate = turn / length;
    if (index > 1U) {
      EXPECT_LT(std::abs(rate - rate_before), 0.10 * rate_before) << index;
    }
    rate_before = rate;
  }
}

TEST(CartesianCornerBlendTest, RejectsBlendRadiiThatDoNotMatchTheWaypoints) {
  for (const auto &radii : {std::vector<double>{0.0, 0.01},
                            std::vector<double>{0.0, -0.01, 0.0},
                            std::vector<double>{
                                0.0, std::numeric_limits<double>::infinity(),
                                0.0}}) {
    const auto dense = detail::densify_cartesian_path(
        corner_path({planar_pose(0.0, 0.0), planar_pose(0.1, 0.0),
                     planar_pose(0.1, 0.1)},
                    radii),
        RoboPlanCandidateControl{});
    ASSERT_FALSE(dense.ok());
    EXPECT_TRUE(core::HasReason(dense.error(), core::ErrorReason::cartesian_request_invalid));
  }
}

TEST(RoboPlanCandidateComputerTest, JointIntoCartesianPathStartsAtTheJointTarget) {
  auto fixture = make_fixture();
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  const Eigen::VectorXd ready = ready_positions(fixture);
  Eigen::VectorXd target = ready;
  target[0] += 0.4;
  for (const auto mode : {CartesianSpeedModeDTO::kConstantSpeed,
                          CartesianSpeedModeDTO::kTimeOptimal}) {
    SCOPED_TRACE(core::cartesian_speed_mode_name(mode));
    RoboPlanCandidateComputerConfig config{0x1234U, 65'536U, 0.01};
    config.cartesian_timing = mode;
    RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, config);
    const auto active = plan_from(
        computer, fixture,
        ResolvedJointGoalDTO{fixture.binding.resources,
                             fixture.binding.compiled_joint_names, values(target)},
        ready, speed);
    ASSERT_TRUE(active.ok()) << core::ErrorJson(active.error());
    const Eigen::VectorXd corner = end_of(active.value());
    const Eigen::Matrix4d start = fixture.scene->forwardKinematics(
        fixture.scene->toFullJointPositions(fixture.group, corner),
        fixture.tcp, fixture.base);
    Eigen::Matrix4d authored = start;
    authored(0, 3) += 0.001;  // Within the request's 5 mm start tolerance.
    Eigen::Matrix4d middle = start;
    middle(2, 3) -= 0.10;
    Eigen::Matrix4d end = middle;
    end(0, 3) += 0.05;
    auto path = corner_path({pose(authored), pose(middle), pose(end)},
                            {0.0, 0.01, 0.0});
    const auto successor = plan_from(computer, fixture, path, corner, speed);
    ASSERT_TRUE(successor.ok()) << core::ErrorJson(successor.error());
    const auto &times = successor.value().cartesian_waypoint_times_s;
    ASSERT_EQ(times.size(), path.waypoints.size());
    EXPECT_EQ(times.front(), 0.0);
    EXPECT_GT(times[1], times.front());
    EXPECT_LT(times[1], times.back());
    EXPECT_TRUE(successor.value().cartesian_fidelity_metrics.has_value());
    ASSERT_FALSE(successor.value().waypoints.empty());
    const auto &first = successor.value().waypoints.front().positions_rad;
    ASSERT_EQ(first.size(), active.value().waypoints.back().positions_rad.size());
    const Eigen::Map<const Eigen::VectorXd> q(first.data(), corner.size());
    SCOPED_TRACE(::testing::Message()
                 << "max joint offset (rad) " << (q - corner).cwiseAbs().maxCoeff()
                 << ", TCP offset (m) "
                 << (tcp_of(fixture, first) - start.block<3, 1>(0, 3)).norm());
    EXPECT_EQ(first, active.value().waypoints.back().positions_rad);
    const auto input = blend_request(fixture, path, active.value(),
                                     successor.value(), 0.03, speed, speed);
    std::optional<core::BlendSplitDTO> split;
    const auto joined = computer.compute(input, {}, nullptr, &split);
    EXPECT_TRUE(joined.ok()) << core::ErrorJson(joined.error());
    EXPECT_TRUE(split.has_value());

    authored(0, 3) = start(0, 3) + 0.006;
    path.waypoints.front() = pose(authored);
    const auto outside = plan_from(computer, fixture, path, corner, speed);
    ASSERT_FALSE(outside.ok());
    EXPECT_TRUE(core::HasReason(
        outside.error(), core::ErrorReason::cartesian_start_waypoint_mismatch))
        << core::ErrorJson(outside.error());
  }
}

// -- Cartesian timing --------------------------------------------------------

TEST(RoboPlanCandidateComputerTest,
     TimeOptimalCartesianTimingFromMoveOrDeploymentDefault) {
  auto fixture = make_fixture();
  // Away from the fixture start's singular configuration.
  fixture.start = fixture.goal;
  const Eigen::Matrix4d start =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  Eigen::Matrix4d middle = start;
  middle(0, 3) += 0.005;
  Eigen::Matrix4d end = start;
  end(0, 3) += 0.01;
  CartesianPathDTO path;
  path.waypoints = {pose(start), pose(middle), pose(end)};
  path.blend_radii_m = {0.0, 0.0, 0.0};
  path.max_translation_step_m = 0.005;
  path.max_rotation_step_rad = 0.05;

  RoboPlanCandidateComputer constant_speed(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const auto bounded = constant_speed.compute(request(fixture, path));
  ASSERT_TRUE(bounded.ok()) << core::ErrorJson(bounded.error());

  auto time_optimal_path = path;
  time_optimal_path.speed_mode = CartesianSpeedModeDTO::kTimeOptimal;
  const auto from_move =
      constant_speed.compute(request(fixture, time_optimal_path));
  ASSERT_TRUE(from_move.ok()) << core::ErrorJson(from_move.error());
  ASSERT_TRUE(from_move.value().cartesian_fidelity_metrics.has_value());
  EXPECT_LE(from_move.value().cartesian_fidelity_metrics
                ->certified_max_translation_error_m,
            request(fixture, path).tolerances.translation_tol_m);
  ASSERT_EQ(from_move.value().cartesian_waypoint_times_s.size(), 3U);

  RoboPlanCandidateComputerConfig deployment_time_optimal{0x4321U, 65'536U,
                                                          0.01};
  deployment_time_optimal.cartesian_timing = CartesianSpeedModeDTO::kTimeOptimal;
  RoboPlanCandidateComputer time_optimal(fixture.scene, fixture.binding,
                                         deployment_time_optimal);
  const auto from_deployment = time_optimal.compute(request(fixture, path));
  ASSERT_TRUE(from_deployment.ok()) << core::ErrorJson(from_deployment.error());
  EXPECT_EQ(from_deployment.value().waypoints.size(),
            from_move.value().waypoints.size());
  EXPECT_DOUBLE_EQ(from_deployment.value().waypoints.back().time_from_start_s,
                   from_move.value().waypoints.back().time_from_start_s);
}

// Bounded applies the scales to the joint limits only; the computer passes
// the scaled 0.98 TCP target and the nominal acceleration share, so the
// constant-speed trapezoid needs no uniform stretch for velocity_scale 0.5 or
// the live-scaling headroom (it was >= 2 here: full TCP speed at scale 0.5).
TEST(RoboPlanCandidateComputerTest,
     ConstantSpeedCartesianTimingHoldsScaledTargetWithoutUniformStretch) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;  // away from the start's singularity
  const Eigen::Matrix4d start =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  Eigen::Matrix4d end = start;
  end(0, 3) += 0.02;
  CartesianPathDTO path;
  path.waypoints = {pose(start), pose(end)};
  path.blend_radii_m = {0.0, 0.0};
  path.max_translation_step_m = 0.005;
  path.max_rotation_step_rad = 0.05;
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const auto input = request(fixture, path);  // velocity_scale 0.5, 0.1 m/s
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  ASSERT_TRUE(result.value().runtime_scale_bounds->nominal_time_multiplier);
  // Only the quintic's acceleration overshoot between samples remains.
  EXPECT_LT(*result.value().runtime_scale_bounds->nominal_time_multiplier,
            1.5);
  const double limit = *input.speed_profile.max_tcp_linear_speed_mps *
                       input.speed_profile.velocity_scale;
  const detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const auto chord = detail::measure_tcp_chord_speed_ratio(
      contract, fixture.scene, native_trajectory(result.value()), {});
  ASSERT_TRUE(chord.ok()) << core::ErrorJson(chord.error());
  EXPECT_LE(chord.value(), 1.0 + 1e-9);
  double peak = 0.0;
  for (const auto &waypoint : result.value().waypoints) {
    const Eigen::VectorXd q = Eigen::Map<const Eigen::VectorXd>(
        waypoint.positions_rad.data(), waypoint.positions_rad.size());
    const Eigen::VectorXd v = Eigen::Map<const Eigen::VectorXd>(
        waypoint.velocities_rad_s.data(), waypoint.velocities_rad_s.size());
    const double h = 1e-7;
    const auto at = [&](const Eigen::VectorXd &positions) {
      return fixture.scene
          ->forwardKinematics(
              fixture.scene->toFullJointPositions("arm", positions), "tool0",
              "base")
          .block<3, 1>(0, 3)
          .eval();
    };
    peak = std::max(peak, (at(q + h * v) - at(q)).norm() / h);
  }
  EXPECT_LE(peak, limit * (1.0 + 1e-3));
}

// OD-341: a linear pose goal is the strict line from the request's own start
// state's TCP pose to the goal, planned as the two-waypoint Cartesian path.
TEST(RoboPlanCandidateComputerTest,
     LinearPoseGoalPlansTheStraightLineFromItsStartState) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;  // away from the start's singularity
  const Eigen::Matrix4d start =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  Eigen::Matrix4d end = start;
  end(0, 3) += 0.02;
  end(2, 3) -= 0.01;
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const auto input = request(
      fixture, ResolvedMotionSpecDTO{PoseGoalDTO{pose(end), LinearPoseMotionDTO{}}});
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().cartesian_fidelity_metrics.has_value());
  EXPECT_LE(result.value().cartesian_fidelity_metrics->certified_max_translation_error_m,
            input.tolerances.translation_tol_m);
  const auto &milestones = result.value().cartesian_waypoint_times_s;
  ASSERT_EQ(milestones.size(), 2U);
  EXPECT_DOUBLE_EQ(milestones.front(), 0.0);
  EXPECT_DOUBLE_EQ(milestones.back(),
                   result.value().waypoints.back().time_from_start_s);

  // Every sample stays on the segment start -> end within the tolerance.
  const Eigen::Vector3d a = start.block<3, 1>(0, 3);
  const Eigen::Vector3d b = end.block<3, 1>(0, 3);
  const auto tcp = [&](const std::vector<double> &positions) {
    const auto q = Eigen::Map<const Eigen::VectorXd>(
        positions.data(), static_cast<Eigen::Index>(positions.size()));
    return fixture.scene
        ->forwardKinematics(fixture.scene->toFullJointPositions("arm", q),
                            "tool0", "base")
        .eval();
  };
  for (const auto &waypoint : result.value().waypoints) {
    const Eigen::Vector3d p = tcp(waypoint.positions_rad).block<3, 1>(0, 3);
    const double s = std::clamp((p - a).dot(b - a) / (b - a).squaredNorm(), 0.0, 1.0);
    EXPECT_LE((p - (a + s * (b - a))).norm(), input.tolerances.translation_tol_m);
  }
  const auto final_tcp = tcp(result.value().waypoints.back().positions_rad);
  EXPECT_LE((final_tcp.block<3, 1>(0, 3) - b).norm(),
            input.tolerances.translation_tol_m);

  // The same line authored as a Cartesian path from the same start plans alike.
  CartesianPathDTO path;
  path.waypoints = {pose(start), pose(end)};
  const auto as_path = computer.compute(request(fixture, path));
  ASSERT_TRUE(as_path.ok()) << core::ErrorJson(as_path.error());
  EXPECT_NEAR(as_path.value().waypoints.back().time_from_start_s,
              result.value().waypoints.back().time_from_start_s, 1e-6);
}

TEST(RoboPlanCandidateComputerTest,
     LinearPoseGoalRefusesAnUnreachableLineWithACartesianErrorNotAJointPlan) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;
  Eigen::Matrix4d end =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  end(0, 3) += 5.0;  // far outside the arm's reach
  RoboPlanCandidateComputer computer(
      fixture.scene, fixture.binding,
      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01});
  const auto result = computer.compute(request(
      fixture, ResolvedMotionSpecDTO{PoseGoalDTO{pose(end), LinearPoseMotionDTO{}}}));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, std::string(kErrorCartesianIncomplete));
  // The classifier's reason (stalled, tolerance, IK, or its default
  // cartesian_path_incomplete) is one of the cartesian_* reasons.
  ASSERT_TRUE(result.error().reason.has_value());
  const std::string_view reason = link::EnumNameErrorReason(*result.error().reason);
  EXPECT_EQ(reason.rfind("cartesian_", 0), 0U) << reason;
  EXPECT_NE(result.error().code, std::string(kErrorIkFailed));
}

// A robot moving at constant joint velocity `velocity` (a 0.125 s source
// prefix from fixture.start), replaced by a linear pose goal whose line runs
// from the TCP at the divergence point by `offset` (orientation kept).
[[nodiscard]] RoboPlanCandidateRequestDTO
moving_linear_request(CandidateFixture &fixture, const Eigen::VectorXd &velocity,
                      const Eigen::Vector3d &offset) {
  constexpr double divergence = 0.125;
  const Eigen::VectorXd seed_positions = fixture.start + divergence * velocity;
  Eigen::Matrix4d goal =
      fixture.scene->forwardKinematics(seed_positions, "tool0", "base");
  goal.block<3, 1>(0, 3) += offset;
  auto input = request(
      fixture, ResolvedMotionSpecDTO{PoseGoalDTO{pose(goal), LinearPoseMotionDTO{}}});
  input.speed_profile = SpeedProfileDTO{0.5, 0.5, 1.0};
  const auto zero = Eigen::VectorXd::Zero(velocity.size());
  const auto prefix_point = [&](double time) {
    return TrajectoryWaypointDTO{time, values(fixture.start + time * velocity),
                                 values(velocity), values(zero)};
  };
  TrajectoryDTO prefix{fixture.binding.resources,
                       fixture.binding.compiled_joint_names,
                       {prefix_point(0.0), prefix_point(divergence / 2.0),
                        prefix_point(divergence)}};
  input.start_state.velocities = std::vector<CoordinateVelocityDTO>{};
  for (double value : values(velocity))
    input.start_state.velocities->push_back(AngularVelocityDTO{value});
  input.moving_replacement = MovingReplacementInputDTO{
      ControllerGoalId{OperationNumber(902U), 1U, 12U},
      ExecutionBindingEpoch(7U),
      1.0,
      std::move(prefix),
      1.0 + divergence,
      controlled_state(fixture.binding, seed_positions),
      input.base_frame,
      input.tcp_frame,
      input.speed_profile,
      input.dynamics_limits,
      30.0};
  return input;
}

// OD-341: a linear move taking over a moving robot is joined seamlessly when
// its connector is proven within the limits and onto its line.
TEST(RoboPlanCandidateComputerTest,
     MovingLinearPoseGoalAlongTheMotionJoinsSeamlesslyOnItsLineWithinLimits) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;  // away from the start's singularity
  const Eigen::VectorXd velocity =
      0.05 * Eigen::VectorXd::Ones(fixture.start.size()).normalized();
  // The line continues the TCP's current direction of travel.
  const Eigen::Matrix4d here =
      fixture.scene->forwardKinematics(fixture.start, "tool0", "base");
  const Eigen::Matrix4d ahead = fixture.scene->forwardKinematics(
      Eigen::VectorXd(fixture.start + 1e-4 * velocity), "tool0", "base");
  const Eigen::Vector3d travel =
      (ahead.block<3, 1>(0, 3) - here.block<3, 1>(0, 3)).normalized();
  const auto input = moving_linear_request(fixture, velocity, 0.03 * travel);
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  ASSERT_TRUE(result.value().runtime_scale_bounds);
  // The incumbent's prefix is kept unchanged up to the divergence.
  const auto &prefix = input.moving_replacement->source_prefix_trajectory;
  EXPECT_EQ(result.value().waypoints.front().positions_rad,
            prefix.waypoints.front().positions_rad);
  EXPECT_TRUE(result.value().cartesian_waypoint_times_s.empty());
  EXPECT_FALSE(result.value().cartesian_fidelity_metrics.has_value());

  // From the divergence on, the TCP stays within the move's tolerances of the
  // straight segment and ends at the goal.
  const Eigen::Matrix4d line_start = fixture.scene->forwardKinematics(
      Eigen::Map<const Eigen::VectorXd>(prefix.waypoints.back().positions_rad.data(),
                                        static_cast<Eigen::Index>(prefix.waypoints.back().positions_rad.size())),
      "tool0", "base");
  const Eigen::Vector3d a = line_start.block<3, 1>(0, 3);
  const Eigen::Vector3d b = a + 0.03 * travel;
  const double divergence = prefix.waypoints.back().time_from_start_s;
  for (double time = divergence;
       time <= result.value().waypoints.back().time_from_start_s; time += 0.005) {
    const auto sample = sample_trajectory(result.value(), time);
    ASSERT_TRUE(sample.ok());
    const auto q = Eigen::Map<const Eigen::VectorXd>(
        sample.value().positions_rad.data(),
        static_cast<Eigen::Index>(sample.value().positions_rad.size()));
    const Eigen::Vector3d p = fixture.scene
                                  ->forwardKinematics(
                                      fixture.scene->toFullJointPositions("arm", q),
                                      "tool0", "base")
                                  .block<3, 1>(0, 3);
    const double s = std::clamp((p - a).dot(b - a) / (b - a).squaredNorm(), 0.0, 1.0);
    EXPECT_LE((p - (a + s * (b - a))).norm(), input.tolerances.translation_tol_m)
        << "t=" << time;
  }

  // The joined motion stays within the model's joint velocity limits.
  roboplan::JointTrajectory native;
  native.joint_names = result.value().joint_names;
  for (const auto &waypoint : result.value().waypoints) {
    native.times.push_back(waypoint.time_from_start_s);
    native.positions.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.positions_rad.data(), waypoint.positions_rad.size()));
    native.velocities.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.velocities_rad_s.data(), waypoint.velocities_rad_s.size()));
    native.accelerations.emplace_back(Eigen::Map<const Eigen::VectorXd>(
        waypoint.accelerations_rad_s2.data(), waypoint.accelerations_rad_s2.size()));
  }
  const auto model_v = fixture.scene->getVelocityLimitVectors("arm");
  const auto model_a = fixture.scene->getAccelerationLimitVectors("arm");
  ASSERT_TRUE(model_v && model_a);
  const detail::CartesianTrajectoryContractInput contract{
      "arm", "base", "tool0", input.speed_profile, {}};
  const auto measured = detail::measure_cartesian_joint_dynamics_envelope(
      contract, native, values(model_v->second), values(model_a->second), {});
  ASSERT_TRUE(measured.ok());
  ASSERT_TRUE(measured.value().complete);
  for (std::size_t i = 0; i < measured.value().joint_derivatives.size(); ++i) {
    EXPECT_LE(measured.value().joint_derivatives[i].velocity,
              model_v->second[static_cast<Eigen::Index>(i)] + 1e-9);
    EXPECT_LE(measured.value().joint_derivatives[i].acceleration,
              model_a->second[static_cast<Eigen::Index>(i)] + 1e-9);
  }
}

// The robot spins its wrist while the line keeps the orientation: the
// connector's rotation away from the line exceeds the move's rotation
// tolerance, so the existing refusal returns and the caller stops first.
TEST(RoboPlanCandidateComputerTest,
     MovingLinearPoseGoalWhoseConnectorLeavesTheLineIsRefusedForStopFirst) {
  auto fixture = make_fixture();
  fixture.start = fixture.goal;
  Eigen::VectorXd velocity = Eigen::VectorXd::Zero(fixture.start.size());
  velocity[velocity.size() - 1] = 1.0;  // wrist_3: rotates tool0 about its axis
  auto input = moving_linear_request(fixture, velocity, Eigen::Vector3d(0.0, 0.0, 0.03));
  input.tolerances.rotation_tol_rad = 2.0e-3;
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding,
                                     {0x1234U, 65'536U, 0.01});
  const auto result = computer.compute(input);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(
      result.error(),
      core::ErrorReason::native_moving_cartesian_blend_proof_unavailable))
      << core::ErrorJson(result.error());
  const auto* details =
      core::DetailsOf<link::ErrorDetailsCartesianPathT>(result.error());
  ASSERT_NE(details, nullptr) << core::ErrorJson(result.error());
  ASSERT_TRUE(details->max_rotation_error_rad.has_value());
  EXPECT_GT(*details->max_rotation_error_rad, input.tolerances.rotation_tol_rad);

  // From rest (the stop-first fallback) the same line plans.
  auto from_rest = input;
  from_rest.moving_replacement.reset();
  from_rest.start_state = input.moving_replacement->suffix_start_state;
  const auto rest = computer.compute(from_rest);
  EXPECT_TRUE(rest.ok()) << core::ErrorJson(rest.error());
}

} // namespace
} // namespace manyforge::roboplan_backend
