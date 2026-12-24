// Black-box tests of the blend corner (OD-660): A fading out while B fades
// in, timed along the corner path only. Everything goes through
// RoboPlanCandidateComputer::compute with a BlendInputDTO, as the Kernel
// requests it, and inspects the joined trajectory's interpolant, sampled
// every 2 ms from the cut to B's rejoin.
#include <gtest/gtest.h>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <algorithm>
#include <cmath>
#include <limits>
#include <manyforge_core/prepared_planning_codec.hpp>
#include <manyforge_core/trajectory/trajectory_sampler.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/roboplan_candidate_computer.hpp>
#include <memory>
#include <optional>
#include <roboplan/core/scene.hpp>
#include <roboplan_example_models/resources.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using namespace manyforge::core;

constexpr double kStep = 0.002;

// -- Fixture (copied from test_roboplan_candidate_computer.cpp) --------------

struct CandidateFixture final {
  std::shared_ptr<roboplan::Scene> scene;
  RoboPlanCandidateBindingDTO binding;
  Eigen::VectorXd start;
};

[[nodiscard]] std::vector<double> values(const Eigen::VectorXd &vector) {
  return {vector.data(), vector.data() + vector.size()};
}

[[nodiscard]] Eigen::VectorXd vec(const std::vector<double> &v) {
  return Eigen::Map<const Eigen::VectorXd>(v.data(), static_cast<Eigen::Index>(v.size()));
}

[[nodiscard]] Pose3DTO pose(const Eigen::Matrix4d &transform) {
  const Eigen::Quaterniond orientation(transform.block<3, 3>(0, 0));
  return Pose3DTO{Vector3DTO{transform(0, 3), transform(1, 3), transform(2, 3)},
                  QuaternionDTO{orientation.x(), orientation.y(), orientation.z(),
                                orientation.w()}};
}

[[nodiscard]] CandidateFixture make_fixture() {
  const auto models = roboplan::example_models::get_package_models_dir();
  const auto package_share = roboplan::example_models::get_package_share_dir();
  auto scene = std::make_shared<roboplan::Scene>(
      "blend-corner-scene",
      roboplan::loadUrdfSceneDescription(models / "ur_robot_model/ur5_gripper.urdf",
                                         {package_share}));
  scene->importJointLimitsFromConfig(
      roboplan::loadJointLimitsConfig(models / "ur_robot_model/ur5_config.yaml"));
  if (const auto imported =
          scene->importSrdf(roboplan::loadTextFile(models / "ur_robot_model/ur5_gripper.srdf"));
      !imported.has_value())
    throw std::runtime_error(imported.error());
  const auto group = scene->getJointGroupInfo("arm");
  if (!group.has_value())
    throw std::runtime_error(group.error());
  std::vector<ResourceId> resources;
  for (const auto &joint : group->joint_names)
    resources.emplace_back("resource/" + joint);
  const ControllableComponentId component_id("component-a");
  const ModelInstanceId model_id("model-a");
  const ModelRevision model_revision("model-revision-a");
  const ResolvedFrameDTO base = ResolvedComponentModelFrameDTO{
      component_id, model_id, FrameRoleId("base"), "base", model_revision};
  const ResolvedFrameDTO tcp = ResolvedComponentModelFrameDTO{
      component_id, model_id, FrameRoleId("tcp"), "tool0", model_revision};
  // A UR5 pose with room for 0.2 m moves in every direction used below.
  Eigen::VectorXd ready(6);
  ready << 0.0, -1.0, 1.4, -1.97, -1.57, 0.0;
  return CandidateFixture{
      scene,
      RoboPlanCandidateBindingDTO{component_id, CommandTargetId("arm-target"), model_id,
                                  model_revision, "arm", resources, group->joint_names,
                                  {base, tcp}},
      ready};
}

[[nodiscard]] ControlledStateDTO controlled_state(const RoboPlanCandidateBindingDTO &binding,
                                                  const Eigen::VectorXd &positions) {
  std::vector<CoordinatePositionDTO> coordinates;
  for (Eigen::Index index = 0; index < positions.size(); ++index)
    coordinates.emplace_back(AngularPositionDTO{positions[index]});
  return ControlledStateDTO{
      .controllable_component_id = binding.controllable_component_id,
      .command_target_id = binding.command_target_id,
      .control_domain_id = ControlDomainId("domain-a"),
      .control_domain_revision = ControlDomainRevision("domain-revision-a"),
      .control_binding_id = ControlBindingId("binding-a"),
      .control_binding_revision = ControlBindingRevision("binding-revision-a"),
      .controller_topology_id = ControllerTopologyId("topology-a"),
      .topology_revision = TopologyRevision("topology-revision-a"),
      .control_route_id = ControlRouteId("route-a"),
      .active_control_configuration_id = ActiveControlConfigurationId("configuration-a"),
      .active_control_configuration_generation = ActiveControlConfigurationGeneration(1U),
      .resources = binding.resources,
      .joint_names = binding.compiled_joint_names,
      .positions = std::move(coordinates),
      .velocities = std::nullopt};
}

[[nodiscard]] RoboPlanCandidateRequestDTO request(const CandidateFixture &fixture,
                                                  ResolvedMotionSpecDTO motion,
                                                  const Eigen::VectorXd &from,
                                                  const SpeedProfileDTO &speed,
                                                  const PerResourceDynamicsLimitsDTO &limits) {
  return RoboPlanCandidateRequestDTO{
      .controllable_component_id = fixture.binding.controllable_component_id,
      .command_target_id = fixture.binding.command_target_id,
      .model_instance_id = fixture.binding.model_instance_id,
      .model_revision = fixture.binding.model_revision,
      .resources = fixture.binding.resources,
      .base_frame = fixture.binding.permitted_frames[0],
      .tcp_frame = fixture.binding.permitted_frames[1],
      .start_state = controlled_state(fixture.binding, from),
      .motion = std::move(motion),
      .tolerances = TolerancesDTO{1.0e-4, 5.0e-3, 1.0e-2},
      .speed_profile = speed,
      .planner = {},
      .dynamics_limits = limits,
      .planning_timeout_s = 3.0,
      .planning_attempt_index = 0U,
      .action_span = std::nullopt};
}

[[nodiscard]] Eigen::VectorXd end_of(const TrajectoryDTO &trajectory) {
  return vec(trajectory.waypoints.back().positions_rad);
}

[[nodiscard]] Eigen::Matrix4d fk(const CandidateFixture &fixture, const Eigen::VectorXd &q) {
  return fixture.scene->forwardKinematics(fixture.scene->toFullJointPositions("arm", q),
                                          "tool0", "base");
}

[[nodiscard]] Eigen::Vector3d tcp_of(const CandidateFixture &fixture,
                                     const std::vector<double> &positions) {
  return fk(fixture, vec(positions)).block<3, 1>(0, 3);
}

[[nodiscard]] ResolvedMotionSpecDTO linear_to(const Eigen::Matrix4d &goal) {
  return PoseGoalDTO{pose(goal), LinearPoseMotionDTO{}};
}

[[nodiscard]] ResolvedMotionSpecDTO joint_to(const CandidateFixture &fixture,
                                             const Eigen::VectorXd &positions) {
  return ResolvedJointGoalDTO{fixture.binding.resources, fixture.binding.compiled_joint_names,
                              values(positions)};
}

[[nodiscard]] PerResourceDynamicsLimitsDTO jerk_limits(const CandidateFixture &fixture,
                                                       double jerk) {
  PerResourceDynamicsLimitsDTO limits;
  for (std::size_t i = 0; i < fixture.binding.resources.size(); ++i) {
    JointDynamicsLimitDTO limit;
    limit.max_jerk_rad_s3 = jerk;
    limits.push_back({fixture.binding.resources[i], fixture.binding.compiled_joint_names[i], limit});
  }
  return limits;
}

// -- Moves and the joined corner ---------------------------------------------

struct Side final {
  ResolvedMotionSpecDTO motion;
  SpeedProfileDTO speed;
  PerResourceDynamicsLimitsDTO limits{};
};

// A planned A and B and the blend request carrying both (as the Kernel's
// prepare_joined_path builds it: A's own speed profile and limits travel in
// the BlendInputDTO, B's in the request).
struct Moves final {
  TrajectoryDTO active;
  TrajectoryDTO successor;
  Eigen::Vector3d start;   // TCP at A's start
  Eigen::Vector3d corner;  // TCP at P (A's end, B's start)
  Eigen::Vector3d goal;    // TCP at B's end
  RoboPlanCandidateRequestDTO input;
};

[[nodiscard]] std::optional<Moves> plan_moves(RoboPlanCandidateComputer &computer,
                                              const CandidateFixture &fixture,
                                              const Eigen::VectorXd &from, const Side &a,
                                              const Side &b, double zone_m) {
  const auto active = computer.compute(request(fixture, a.motion, from, a.speed, a.limits));
  EXPECT_TRUE(active.ok()) << ErrorJson(active.error());
  if (!active.ok())
    return std::nullopt;
  auto input = request(fixture, b.motion, end_of(active.value()), b.speed, b.limits);
  const auto successor = computer.compute(input);
  EXPECT_TRUE(successor.ok()) << ErrorJson(successor.error());
  if (!successor.ok())
    return std::nullopt;
  input.blend = BlendInputDTO{active.value(), successor.value(), zone_m, a.speed, a.limits, 0.0};
  return Moves{active.value(),
               successor.value(),
               tcp_of(fixture, active.value().waypoints.front().positions_rad),
               tcp_of(fixture, active.value().waypoints.back().positions_rad),
               tcp_of(fixture, successor.value().waypoints.back().positions_rad),
               std::move(input)};
}

// Two linear moves from the ready pose: `leg_a` along `dir_a`, then `leg_b`
// along `dir_b` (unit TCP directions in the base frame).
[[nodiscard]] std::optional<Moves> linear_moves(RoboPlanCandidateComputer &computer,
                                                const CandidateFixture &fixture,
                                                const Eigen::Vector3d &dir_a, double leg_a,
                                                const Eigen::Vector3d &dir_b, double leg_b,
                                                double zone_m, const SpeedProfileDTO &speed_a,
                                                const SpeedProfileDTO &speed_b,
                                                const PerResourceDynamicsLimitsDTO &limits = {}) {
  const Eigen::Matrix4d start = fk(fixture, fixture.start);
  Eigen::Matrix4d target = start;
  target.block<3, 1>(0, 3) += leg_a * dir_a;
  Eigen::Matrix4d goal = target;
  goal.block<3, 1>(0, 3) += leg_b * dir_b;
  return plan_moves(computer, fixture, fixture.start, {linear_to(target), speed_a, limits},
                    {linear_to(goal), speed_b, limits}, zone_m);
}

struct Sample final {
  double t{};
  Eigen::VectorXd q, v, a;
  Eigen::Vector3d tcp;
};

[[nodiscard]] Sample sample(const CandidateFixture &fixture, const TrajectoryDTO &trajectory,
                            double t) {
  const auto s = sample_trajectory(trajectory, t);
  EXPECT_TRUE(s.ok()) << "t=" << t;
  if (!s.ok())
    return Sample{t, {}, {}, {}, Eigen::Vector3d::Constant(std::nan(""))};
  return Sample{t, vec(s.value().positions_rad), vec(s.value().velocities_rad_s),
                vec(s.value().accelerations_rad_s2), tcp_of(fixture, s.value().positions_rad)};
}

// Samples every kStep from `from` to `to`, both included.
[[nodiscard]] std::vector<Sample> samples(const CandidateFixture &fixture,
                                          const TrajectoryDTO &trajectory, double from,
                                          double to) {
  std::vector<Sample> out;
  for (double t = from; t < to; t += kStep)
    out.push_back(sample(fixture, trajectory, t));
  out.push_back(sample(fixture, trajectory, to));
  return out;
}

// TCP chord speed between consecutive samples; entry k is samples k..k+1.
[[nodiscard]] std::vector<double> tcp_speeds(const std::vector<Sample> &s) {
  std::vector<double> out;
  for (std::size_t k = 1U; k < s.size(); ++k)
    out.push_back((s[k].tcp - s[k - 1U].tcp).norm() / (s[k].t - s[k - 1U].t));
  return out;
}

[[nodiscard]] double peak_tcp_speed(const CandidateFixture &fixture,
                                    const TrajectoryDTO &trajectory) {
  const auto s = tcp_speeds(
      samples(fixture, trajectory, 0.0, trajectory.waypoints.back().time_from_start_s));
  return *std::max_element(s.begin(), s.end());
}

// The joined trajectory: A up to `cut_s`, the corner, then B's own remainder
// shifted in time. `rejoin_s` (joined time) and `rejoin_b_s` (B's time) are
// the first knot of B's remainder: walking back from the shared end while the
// joined knots carry B's knots' P/V/A unchanged.
struct Corner final {
  TrajectoryDTO joined;
  BlendSplitDTO split;
  double rejoin_s{};
  double rejoin_b_s{};
};

[[nodiscard]] std::optional<Corner> join(RoboPlanCandidateComputer &computer,
                                         const CandidateFixture &fixture,
                                         const RoboPlanCandidateRequestDTO &input) {
  std::optional<BlendSplitDTO> split;
  auto joined = computer.compute(input, {}, nullptr, &split);
  EXPECT_TRUE(joined.ok()) << ErrorJson(joined.error());
  EXPECT_TRUE(split) << "joined without a reported cut and switch";
  if (!joined.ok() || !split)
    return std::nullopt;
  static_cast<void>(fixture);
  const auto &b = input.blend->successor;
  const auto &points = joined.value().waypoints;
  std::size_t j = points.size();
  std::size_t k = b.waypoints.size();
  while (j > 0U && k > 0U && points[j - 1U].positions_rad == b.waypoints[k - 1U].positions_rad &&
         points[j - 1U].velocities_rad_s == b.waypoints[k - 1U].velocities_rad_s &&
         points[j - 1U].accelerations_rad_s2 == b.waypoints[k - 1U].accelerations_rad_s2) {
    --j;
    --k;
  }
  EXPECT_LT(j, points.size()) << "B's remainder is not in the joined path";
  if (j == points.size())
    return std::nullopt;
  const double rejoin_s = points[j].time_from_start_s;
  const double rejoin_b_s = b.waypoints[k].time_from_start_s;
  return Corner{std::move(joined.value()), *split, rejoin_s, rejoin_b_s};
}

[[nodiscard]] Eigen::VectorXd acceleration_limits(const CandidateFixture &fixture,
                                                  double acceleration_scale) {
  return fixture.scene->getAccelerationLimitVectors("arm")->second.cwiseAbs() *
         acceleration_scale;
}

void expect_accelerations_within(const std::vector<Sample> &s, const Eigen::VectorXd &limit) {
  for (const auto &x : s)
    for (Eigen::Index j = 0; j < x.a.size(); ++j)
      EXPECT_LE(std::abs(x.a[j]), limit[j] * 1.02 + 1e-6) << "joint " << j << " t=" << x.t;
}

constexpr double kTol = 1.0e-4;  // the requests' translation tolerance

void expect_within_ball(const std::vector<Sample> &s, const Eigen::Vector3d &center,
                        double radius) {
  for (const auto &x : s)
    EXPECT_LE((x.tcp - center).norm(), radius) << "t=" << x.t;
}

// The window may start before A's trim (A's deceleration, or braking for the
// corner) and end after B's (B's acceleration): there it runs on A's or B's
// own line. Only the corner itself must stay in the zone.
void expect_in_zone_or_on_lines(const std::vector<Sample> &s, const Eigen::Vector3d &center,
                                double radius, const Eigen::Vector3d &dir_a,
                                const Eigen::Vector3d &dir_b) {
  for (const auto &x : s) {
    const Eigen::Vector3d r = x.tcp - center;
    if (r.norm() <= radius)
      continue;
    EXPECT_LE(std::min(r.cross(dir_a).norm(), r.cross(dir_b).norm()), kTol) << "t=" << x.t;
  }
}

[[nodiscard]] std::string speeds_text(const std::vector<Sample> &s, const std::vector<double> &v) {
  std::ostringstream text;
  for (std::size_t k = 0U; k < v.size(); k += std::max<std::size_t>(1U, v.size() / 40U))
    text << "\n  t=" << s[k].t << " v=" << v[k];
  return text.str();
}

const Eigen::Vector3d kY = Eigen::Vector3d::UnitY();
const Eigen::Vector3d kMinusY = -Eigen::Vector3d::UnitY();
const Eigen::Vector3d kMinusZ = -Eigen::Vector3d::UnitZ();

// -- 1. Reversal -------------------------------------------------------------

// B goes straight back: the corner joins, stays in the zone around P, comes
// to rest once at the turnaround (3d/8 before P for the OD-660 curve), keeps
// the joint accelerations and never moves against A before the turnaround or
// against B after it.
TEST(BlendCornerTest, ReversalStopsOnceAtTheTurnaroundInsideTheZone) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double zone = 0.05;
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kMinusY, 0.15, zone, speed, speed);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  const auto v = tcp_speeds(s);
  expect_in_zone_or_on_lines(s, moves->corner, zone + kTol, kY, kMinusY);
  expect_accelerations_within(s, acceleration_limits(fixture, speed.acceleration_scale));
  const auto slowest = std::min_element(v.begin(), v.end()) - v.begin();
  EXPECT_LT(v[static_cast<std::size_t>(slowest)], 0.01) << speeds_text(s, v);
  int rests = 0;
  for (std::size_t k = 0U; k < v.size(); ++k)
    rests += v[k] < 0.01 && (k == 0U || v[k - 1U] >= 0.01);
  EXPECT_EQ(rests, 1) << speeds_text(s, v);
  const double turn = (s[static_cast<std::size_t>(slowest)].tcp - moves->corner).norm();
  EXPECT_NEAR(turn, 3.0 * zone / 8.0, 2e-3);
  for (std::size_t k = 1U; k < s.size(); ++k) {
    // The turnaround lies within a sample step of the slowest one: the steps
    // next to it may hold both directions.
    if (k + 2U > static_cast<std::size_t>(slowest) && k <= static_cast<std::size_t>(slowest) + 2U)
      continue;
    const Eigen::Vector3d step = s[k].tcp - s[k - 1U].tcp;
    const Eigen::Vector3d &forward = k <= static_cast<std::size_t>(slowest) ? kY : kMinusY;
    EXPECT_GE(step.dot(forward), -1e-7) << "t=" << s[k].t << " turnaround "
                                        << s[static_cast<std::size_t>(slowest)].t;
  }
}

// -- 2. Right angle ----------------------------------------------------------

TEST(BlendCornerTest, RightAngleKeepsAccelerationsZoneAndSpeedCap) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed_a{0.5, 0.5, 0.3};
  const SpeedProfileDTO speed_b{0.5, 0.5, 0.2};
  constexpr double zone = 0.05;
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, zone, speed_a, speed_b);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  const auto v = tcp_speeds(s);
  expect_in_zone_or_on_lines(s, moves->corner, zone + kTol, kY, kMinusZ);
  expect_accelerations_within(
      s, acceleration_limits(fixture,
                             std::max(speed_a.acceleration_scale, speed_b.acceleration_scale)));
  const double cap = std::max(v.front(), peak_tcp_speed(fixture, moves->successor));
  for (std::size_t k = 0U; k < v.size(); ++k)
    EXPECT_LE(v[k], cap * 1.02) << "t=" << s[k].t << speeds_text(s, v);
}

// -- 3./4. Straight continuation ----------------------------------------------

TEST(BlendCornerTest, StraightContinuationAtEqualSpeedsHoldsSpeedAndLine) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.2};
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kY, 0.2, 0.05, speed, speed);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  const auto v = tcp_speeds(s);
  const double fastest = *std::max_element(v.begin(), v.end());
  const double slowest = *std::min_element(v.begin(), v.end());
  EXPECT_LE(fastest - slowest, 0.02 * fastest) << speeds_text(s, v);
  const auto off_line = [&](const Eigen::Vector3d &p) {
    return (p - moves->start).cross(kY).norm();
  };
  // At the corner's knots as straight as A and B themselves (the corner adds
  // their actual paths, so at most both moves' own deviations); between
  // knots the joint interpolant keeps the linear move's own tolerance.
  double own = 0.0;
  for (const auto *move : {&moves->active, &moves->successor})
    for (const auto &knot : move->waypoints)
      own = std::max(own, off_line(tcp_of(fixture, knot.positions_rad)));
  for (const auto &knot : corner->joined.waypoints) {
    if (knot.time_from_start_s >= corner->split.cut_s &&
        knot.time_from_start_s <= corner->rejoin_s) {
      EXPECT_LE(off_line(tcp_of(fixture, knot.positions_rad)), 2.0 * own + 1e-9)
          << "t=" << knot.time_from_start_s;
    }
  }
  for (const auto &x : s)
    EXPECT_LE(off_line(x.tcp), kTol) << "t=" << x.t;
}

TEST(BlendCornerTest, StraightContinuationFastIntoSlowOnlySlowsDown) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO fast{0.5, 0.5, 0.3};
  const SpeedProfileDTO slow{0.5, 0.5, 0.1};
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kY, 0.2, 0.05, fast, slow);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  const auto v = tcp_speeds(s);
  const double at_cut = v.front();
  for (std::size_t k = 1U; k < v.size(); ++k) {
    EXPECT_LE(v[k], v[k - 1U] + 1e-3) << "t=" << s[k].t << speeds_text(s, v);
    EXPECT_LE(v[k], at_cut * 1.01) << "t=" << s[k].t;
  }
  const double b_speed = (sample(fixture, moves->successor, corner->rejoin_b_s + kStep).tcp -
                          sample(fixture, moves->successor, corner->rejoin_b_s).tcp)
                             .norm() /
                         kStep;
  EXPECT_NEAR(v.back(), b_speed, 0.02 * at_cut);
  EXPECT_GT(at_cut, b_speed * 1.5) << "A does not run faster than B at the cut";
}

// A fast A into a slow B slows progressively: from the cut one smooth ramp,
// monotonic down to B's speed where the corner first needs it, with no
// plateau at B's speed on A's side and no harder braking than the room
// needs (OD-660: each change spread over all the room it has).
void expect_progressive_slowing(const Eigen::Vector3d &dir_b, const std::string &label) {
  SCOPED_TRACE(label);
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO fast{1.0, 1.0, 0.2};
  const SpeedProfileDTO slow{1.0, 1.0, 0.1};
  constexpr double zone = 0.05;
  const auto moves = linear_moves(computer, fixture, kY, 0.3, dir_b, 0.2, zone, fast, slow);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  const auto v = tcp_speeds(s);
  const double at_cut = v.front();
  const double b_speed = (sample(fixture, moves->successor, corner->rejoin_b_s + kStep).tcp -
                          sample(fixture, moves->successor, corner->rejoin_b_s).tcp)
                             .norm() /
                         kStep;
  ASSERT_GT(at_cut, 1.5 * b_speed) << "A does not run faster than B at the cut";
  // Straight on, one ramp from the cut to where B's limits hold in full:
  // monotonic, no harder than 1.5 dv / T over that room (within 10%), and no
  // plateau before it.
  if (dir_b != kY) {
    std::size_t reached = 0U;
    while (reached < v.size() && v[reached] > 1.02 * b_speed) {
      ++reached;
    }
    ASSERT_LT(reached, v.size());
    for (std::size_t k = 1U; k <= reached; ++k) {
      EXPECT_LE(v[k], v[k - 1U] + 1e-3) << "not monotonic at t=" << s[k].t << speeds_text(s, v);
    }
    return;
  }
  // The first sample whose knot has all of B's share.
  const auto &shares = corner->split.b_share;
  const auto full = static_cast<double>(
      std::find_if(shares.begin(), shares.end(), [](double x) { return x >= 1.0; }) -
      shares.begin());
  const double full_t = corner->split.cut_s +
                        full / static_cast<double>(shares.size() - 1U) *
                            (corner->split.rejoin_s - corner->split.cut_s);
  std::size_t middle = 0U;
  while (middle + 1U < v.size() && s[middle + 1U].t <= full_t) {
    ++middle;
  }
  ASSERT_GT(middle, 1U);
  for (std::size_t k = 1U; k <= middle; ++k) {
    EXPECT_LE(v[k], v[k - 1U] + 1e-3) << "not monotonic at t=" << s[k].t << speeds_text(s, v);
  }
  const double span = s[middle].t - s[0].t;
  const double drop = at_cut - v[middle];
  ASSERT_GT(drop, 0.0) << speeds_text(s, v);
  double braking = 0.0;
  for (std::size_t k = 1U; k <= middle; ++k) {
    braking = std::max(braking, (v[k - 1U] - v[k]) / (s[k].t - s[k - 1U].t));
  }
  EXPECT_LE(braking, 1.1 * 1.5 * drop / span) << speeds_text(s, v);
  // No plateau: the last fifth of the room still slows.
  const std::size_t late = middle - middle / 5U;
  EXPECT_GT(v[late] - v[middle], 0.02 * drop) << speeds_text(s, v);
}

TEST(BlendCornerTest, FastIntoSlowSlowsProgressivelyOverTheRoom) {
  expect_progressive_slowing(kY, "straight on");
  expect_progressive_slowing(kMinusZ, "right angle");
}

// A slow retreat into a fast joint move (live P05, wait_1_retreat into
// wait_1): the speed-up spreads over the room from the corner's start to the
// rejoin. The TCP travel per joint travel drifts slightly along B, so B's last
// nodes have a cap a little below B's own speed; they must not squeeze the
// ramp into its shortest form (live: 0.4 s at the slow speed, then a jump).
TEST(BlendCornerTest, SlowLinearIntoFastJointSpeedsUpProgressivelyOverTheRoom) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO slow{0.4, 0.2, 0.25};
  const SpeedProfileDTO fast{0.8, 0.4, 0.45};
  Eigen::Matrix4d target = fk(fixture, fixture.start);
  target.block<3, 1>(0, 3) += 0.15 * kY;
  const auto retreat =
      computer.compute(request(fixture, linear_to(target), fixture.start, slow, {}));
  ASSERT_TRUE(retreat.ok()) << ErrorJson(retreat.error());
  Eigen::VectorXd goal = end_of(retreat.value());
  goal[0] -= 0.6;
  goal[1] += 0.3;
  const auto moves = plan_moves(
      computer, fixture, fixture.start, {linear_to(target), slow, {}},
      {joint_to(fixture, goal), fast, {}}, 0.05);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  const auto v = tcp_speeds(s);
  const double b_speed = v.back();
  ASSERT_GT(b_speed, 2.0 * v.front()) << speeds_text(s, v);
  const auto &shares = corner->split.b_share;
  const auto first = static_cast<double>(
      std::find_if(shares.begin(), shares.end(), [](double x) { return x > 0.0; }) -
      shares.begin());
  const double from = corner->split.cut_s + first / static_cast<double>(shares.size() - 1U) *
                                                (corner->split.rejoin_s - corner->split.cut_s);
  // Speed over 30 ms steps (3 knots), so a knot's own ripple does not count.
  const auto step = static_cast<std::size_t>(std::lround(0.03 / kStep));
  double steepest = 0.0;
  for (std::size_t k = step; k < v.size(); ++k)
    steepest = std::max(steepest, (v[k] - v[k - step]) / (s[k].t - s[k - step].t));
  const double gentle = 1.5 * (b_speed - v.front()) / (corner->split.rejoin_s - from);
  // The TCP travel per joint travel varies along the corner, so the TCP speed
  // is not the ramp's exact shape; squeezed, it is about four times as steep.
  EXPECT_LE(steepest, 2.0 * gentle) << "gentle " << gentle << speeds_text(s, v);
}

// -- 5. Continuity -----------------------------------------------------------

// P/V/A equal A's at the cut and B's at the rejoin, and the stored
// velocities and accelerations are the derivatives of the positions between
// them (no jump hidden in the knots).
TEST(BlendCornerTest, CornerIsContinuousWithAAndB) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, 0.05, speed, speed);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto expect_same = [](const Sample &x, const Sample &y, const char *where) {
    for (Eigen::Index j = 0; j < x.q.size(); ++j) {
      EXPECT_NEAR(x.q[j], y.q[j], 1e-9) << where << " joint " << j;
      EXPECT_NEAR(x.v[j], y.v[j], 1e-7) << where << " joint " << j;
      EXPECT_NEAR(x.a[j], y.a[j], 1e-5) << where << " joint " << j;
    }
  };
  expect_same(sample(fixture, corner->joined, corner->split.cut_s),
              sample(fixture, moves->active, corner->split.cut_s), "cut");
  expect_same(sample(fixture, corner->joined, corner->rejoin_s),
              sample(fixture, moves->successor, corner->rejoin_b_s), "rejoin");
  constexpr double h = 1e-4;
  for (double t = corner->split.cut_s + h; t < corner->rejoin_s - h; t += kStep) {
    const auto before = sample(fixture, corner->joined, t - h);
    const auto here = sample(fixture, corner->joined, t);
    const auto after = sample(fixture, corner->joined, t + h);
    for (Eigen::Index j = 0; j < here.q.size(); ++j) {
      EXPECT_NEAR((after.q[j] - before.q[j]) / (2 * h), here.v[j], 1e-3) << "t=" << t << " j" << j;
      EXPECT_NEAR((after.v[j] - before.v[j]) / (2 * h), here.a[j], 5e-2) << "t=" << t << " j" << j;
    }
  }
}

// -- 6. Half of each move ------------------------------------------------------

// A zone larger than half of either move: the corner starts no earlier than
// A's midpoint and is back on B no later than B's midpoint.
TEST(BlendCornerTest, ZoneLargerThanHalfAMoveUsesAtMostHalfOfEach) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.2};
  constexpr double leg_a = 0.1;
  constexpr double leg_b = 0.08;
  const auto moves =
      linear_moves(computer, fixture, kY, leg_a, kMinusZ, leg_b, 0.15, speed, speed);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const Eigen::Vector3d at_cut = sample(fixture, corner->joined, corner->split.cut_s).tcp;
  EXPECT_LE((at_cut - moves->corner).norm(), leg_a / 2.0 + kTol);
  const Eigen::Vector3d at_rejoin = sample(fixture, moves->successor, corner->rejoin_b_s).tcp;
  EXPECT_LE((at_rejoin - moves->corner).norm(), leg_b / 2.0 + kTol);
  expect_within_ball(samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s),
                     moves->corner, std::max(leg_a, leg_b) / 2.0 + kTol);
}

// -- 7. No backward motion -----------------------------------------------------

// Linear into linear at a right angle: from the cut on, the TCP never moves
// against A's direction nor against B's (the corner only adds the two).
TEST(BlendCornerTest, LinearIntoLinearNeverMovesBackward) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.5};
  for (const double zone : {0.05, 0.15}) {
    SCOPED_TRACE(zone);
    const auto moves = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, zone, speed, speed);
    ASSERT_TRUE(moves);
    const auto corner = join(computer, fixture, moves->input);
    ASSERT_TRUE(corner);
    const auto s = samples(fixture, corner->joined, corner->split.cut_s,
                           corner->joined.waypoints.back().time_from_start_s);
    for (std::size_t k = 1U; k < s.size(); ++k) {
      const Eigen::Vector3d step = s[k].tcp - s[k - 1U].tcp;
      // 1e-6: the moves' own tracking of their lines (tolerance 1e-4) moves
      // the TCP across them by that much where one direction stands still.
      EXPECT_GE(step.dot(kY), -1e-6) << "t=" << s[k].t;
      EXPECT_GE(step.dot(kMinusZ), -1e-6) << "t=" << s[k].t;
    }
  }
}

// Joint into linear: A's TCP path curves, so each 2 ms step keeps the
// direction of the one before within a right angle, and after the rejoin the
// TCP only advances along B.
TEST(BlendCornerTest, JointIntoLinearNeverMovesBackward) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.25};
  Eigen::VectorXd target = fixture.start;
  target[0] += 0.4;
  Eigen::Matrix4d goal = fk(fixture, target);
  goal(2, 3) -= 0.1;
  for (const double zone : {0.03, 0.08}) {
    SCOPED_TRACE(zone);
    const auto moves = plan_moves(computer, fixture, fixture.start,
                                  {joint_to(fixture, target), speed}, {linear_to(goal), speed}, zone);
    ASSERT_TRUE(moves);
    const auto corner = join(computer, fixture, moves->input);
    ASSERT_TRUE(corner);
    const auto s = samples(fixture, corner->joined, corner->split.cut_s,
                           corner->joined.waypoints.back().time_from_start_s);
    std::optional<Eigen::Vector3d> previous;
    for (std::size_t k = 1U; k < s.size(); ++k) {
      const Eigen::Vector3d step = s[k].tcp - s[k - 1U].tcp;
      if (step.norm() < 1e-9)
        continue;
      if (previous) {
        EXPECT_GE(step.dot(*previous), 0.0) << "t=" << s[k].t;
      }
      previous = step;
      if (s[k - 1U].t >= corner->rejoin_s) {
        EXPECT_GE(step.dot(kMinusZ), -1e-7) << "t=" << s[k].t;
      }
    }
  }
}

// -- 8. Jerk -------------------------------------------------------------------

// With a jerk limit the corner keeps it (finite difference of the sampled
// accelerations); without one the corner still joins.
TEST(BlendCornerTest, JerkLimitHoldsOnlyWhereTheRobotDefinesOne) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double kJerk = 10.0;
  const auto limited = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, 0.05, speed, speed,
                                    jerk_limits(fixture, kJerk));
  ASSERT_TRUE(limited);
  const auto corner = join(computer, fixture, limited->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  double peak = 0.0;
  for (std::size_t k = 1U; k < s.size(); ++k)
    peak = std::max(peak, ((s[k].a - s[k - 1U].a) / (s[k].t - s[k - 1U].t)).cwiseAbs().maxCoeff());
  EXPECT_LE(peak, kJerk * 1.05);

  const auto free = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, 0.05, speed, speed);
  ASSERT_TRUE(free);
  EXPECT_TRUE(join(computer, fixture, free->input));
}

// -- 9. A -> B -> C --------------------------------------------------------------

// The Kernel blends C into the trajectory it is executing, which after the
// first corner is the joined A+B: the second corner keeps the joined prefix
// up to its cut, and its cut is after the first corner's rejoin (each corner
// owns a disjoint part of B).
TEST(BlendCornerTest, ChainedCornersOwnDisjointPartsOfB) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double zone = 0.05;
  const auto ab = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.15, zone, speed, speed);
  ASSERT_TRUE(ab);
  const auto first = join(computer, fixture, ab->input);
  ASSERT_TRUE(first);
  Eigen::Matrix4d c_goal = fk(fixture, end_of(ab->successor));
  c_goal(1, 3) -= 0.2;
  auto input = request(fixture, linear_to(c_goal), end_of(ab->successor), speed, {});
  const auto c = computer.compute(input);
  ASSERT_TRUE(c.ok()) << ErrorJson(c.error());
  input.blend = BlendInputDTO{first->joined, c.value(), zone, speed, {}, 0.0};
  const auto second = join(computer, fixture, input);
  ASSERT_TRUE(second);
  EXPECT_GE(second->split.cut_s, first->rejoin_s - 1e-3);
  for (const auto &knot : first->joined.waypoints) {
    if (knot.time_from_start_s > second->split.cut_s)
      break;
    const auto kept = sample(fixture, second->joined, knot.time_from_start_s);
    EXPECT_LT((kept.q - vec(knot.positions_rad)).cwiseAbs().maxCoeff(), 1e-12)
        << "t=" << knot.time_from_start_s;
  }
  const auto s = samples(fixture, second->joined, second->split.cut_s, second->rejoin_s);
  expect_in_zone_or_on_lines(s, tcp_of(fixture, ab->successor.waypoints.back().positions_rad),
                             zone + kTol, kMinusZ, kMinusY);
}


// -- 10. OD-660 defects: chains, seams, jerk, typed misses, speed cap -------------

using JoinFailureCode = link::ErrorDetailsPlanningFailureJoinFailure;

// A miss names its check, and never blames a connector: blends have none.
void expect_typed_miss(const ErrorDTO &error, const std::optional<BlendSplitDTO> &split) {
  const auto *details = DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
  ASSERT_TRUE(details && details->join_failure) << ErrorJson(error);
  EXPECT_NE(*details->join_failure, JoinFailureCode::connector) << ErrorJson(error);
  EXPECT_FALSE(split) << "a miss reported a cut";
}

// C blended into the joined A+B as the Kernel requests it: the active move's
// own path (B) starts on the joined path at the first corner's rejoin.
[[nodiscard]] std::optional<RoboPlanCandidateRequestDTO> chained_input(
    RoboPlanCandidateComputer &computer, const CandidateFixture &fixture, const Corner &first,
    const TrajectoryDTO &b, ResolvedMotionSpecDTO c_motion, const SpeedProfileDTO &speed,
    double zone_m) {
  auto input = request(fixture, std::move(c_motion), end_of(b), speed, {});
  const auto c = computer.compute(input);
  EXPECT_TRUE(c.ok()) << ErrorJson(c.error());
  if (!c.ok())
    return std::nullopt;
  input.blend =
      BlendInputDTO{first.joined, c.value(), zone_m, speed, {}, 0.0, first.split.rejoin_s};
  return input;
}

// The second corner of a chain either misses with a typed reason, or cuts at
// or after the first corner's rejoin: in time, and along B (`along` measures
// a sample's progress on B). It never reaches into the first corner or A.
template <class Along>
void expect_second_cut_after_first_rejoin(RoboPlanCandidateComputer &computer,
                                          const CandidateFixture &fixture, const Corner &first,
                                          const RoboPlanCandidateRequestDTO &input,
                                          const Along &along) {
  std::optional<BlendSplitDTO> split;
  const auto second = computer.compute(input, {}, nullptr, &split);
  if (!second.ok()) {
    expect_typed_miss(second.error(), split);
    return;
  }
  ASSERT_TRUE(split) << "joined without a reported cut and switch";
  EXPECT_GE(split->cut_s, first.split.rejoin_s - 1e-9) << "first rejoin " << first.split.rejoin_s;
  EXPECT_GE(split->cut_s, first.rejoin_s - 1e-9) << "first rejoin knot " << first.rejoin_s;
  const auto at_cut = sample(fixture, first.joined, split->cut_s);
  const auto at_rejoin = sample(fixture, first.joined, first.split.rejoin_s);
  EXPECT_GE(along(at_cut), along(at_rejoin) - 1e-6)
      << "cut t=" << split->cut_s << " rejoin t=" << first.split.rejoin_s;
}

// R1/S1: A long, B short and collinear with A, C turning. Half of the active
// move is half of B (its own path from the first rejoin on), not half of the
// whole joined A+B. (C is 0.5 m, not 1 m: the UR5 cannot add 1 m in X to this
// 1.1 m Y line.)
TEST(BlendCornerTest, CollinearChainSecondCutAtOrAfterFirstRejoin) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double zone = 0.2;
  // A pose with room for 1.1 m in +Y and then 0.5 m in +X.
  Eigen::VectorXd from(6);
  from << 0.8, -1.4, 2.0, -2.17, -1.57, 0.0;
  const Eigen::Matrix4d start = fk(fixture, from);
  Eigen::Matrix4d a_goal = start;
  a_goal(1, 3) += 1.0;
  Eigen::Matrix4d b_goal = a_goal;
  b_goal(1, 3) += 0.1;
  Eigen::Matrix4d c_goal = b_goal;
  c_goal(0, 3) += 0.5;
  const auto ab = plan_moves(computer, fixture, from, {linear_to(a_goal), speed},
                             {linear_to(b_goal), speed}, zone);
  ASSERT_TRUE(ab);
  const auto first = join(computer, fixture, ab->input);
  ASSERT_TRUE(first);
  const auto input =
      chained_input(computer, fixture, *first, ab->successor, linear_to(c_goal), speed, zone);
  ASSERT_TRUE(input);
  const Eigen::Vector3d p1 = ab->corner;
  expect_second_cut_after_first_rejoin(computer, fixture, *first, *input,
                                       [&](const Sample &x) { return (x.tcp - p1).dot(kY); });
}

// R1: the same with joint moves, B a short, nearly straight continuation of A.
TEST(BlendCornerTest, JointChainSecondCutAtOrAfterFirstRejoin) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double zone = 0.05;
  Eigen::VectorXd a_goal = fixture.start;
  a_goal[0] += 0.43;  // about 0.3 m of TCP travel
  Eigen::VectorXd b_goal = a_goal;
  b_goal[0] += 0.08;  // about 0.06 m
  b_goal[2] += 0.02;
  Eigen::VectorXd c_goal = b_goal;
  c_goal[1] -= 0.43;  // about 0.3 m
  const auto ab = plan_moves(computer, fixture, fixture.start, {joint_to(fixture, a_goal), speed},
                             {joint_to(fixture, b_goal), speed}, zone);
  ASSERT_TRUE(ab);
  const auto first = join(computer, fixture, ab->input);
  ASSERT_TRUE(first);
  const auto input = chained_input(computer, fixture, *first, ab->successor,
                                   joint_to(fixture, c_goal), speed, zone);
  ASSERT_TRUE(input);
  const Eigen::VectorXd p1 = end_of(ab->active);
  const Eigen::VectorXd along_b = end_of(ab->successor) - p1;
  expect_second_cut_after_first_rejoin(computer, fixture, *first, *input,
                                       [&](const Sample &x) { return (x.q - p1).dot(along_b); });
}

// S2: A goes X -> Y, B back Y -> X through a reversal corner, then C leaves X.
// The joined A+B starts and ends at X, but the active move's own path (B)
// does not: the second corner blends, it is not refused as zero_translation.
TEST(BlendCornerTest, OutAndBackChainBlendsIntoTheNextMove) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double zone = 0.05;
  const auto ab = linear_moves(computer, fixture, kY, 0.2, kMinusY, 0.2, zone, speed, speed);
  ASSERT_TRUE(ab);
  EXPECT_LT((ab->goal - ab->start).norm(), 1e-3) << "B does not return to A's start";
  const auto first = join(computer, fixture, ab->input);
  ASSERT_TRUE(first);
  Eigen::Matrix4d c_goal = fk(fixture, end_of(ab->successor));
  c_goal(2, 3) -= 0.15;
  const auto input =
      chained_input(computer, fixture, *first, ab->successor, linear_to(c_goal), speed, zone);
  ASSERT_TRUE(input);
  const auto second = join(computer, fixture, *input);
  ASSERT_TRUE(second);
  EXPECT_GE(second->split.cut_s, first->split.rejoin_s - 1e-9);
  const auto s = samples(fixture, second->joined, second->split.cut_s, second->rejoin_s);
  expect_in_zone_or_on_lines(s, ab->goal, zone + kTol, kMinusY, kMinusZ);
}

// R2: on each side of a seam the joined interpolant's accelerations are A's
// (at the cut) or B's (at the rejoin) own, also where A switches from
// cruising to braking: never an average of the two sides.
void expect_seam_accelerations(const CandidateFixture &fixture, const TrajectoryDTO &joined,
                               double t, const TrajectoryDTO &own, double t_own,
                               const char *seam) {
  constexpr double kSide = 1e-7;
  for (const double side : {-kSide, kSide}) {
    const auto x = sample(fixture, joined, t + side);
    const auto y = sample(fixture, own, t_own + side);
    // Relative to A's or B's own acceleration, at least 1 rad/s^2.
    EXPECT_LE((x.a - y.a).norm(), 1e-3 * std::max(y.a.norm(), 1.0))
        << seam << (side < 0.0 ? " before" : " after") << " t=" << t << "\n joined "
        << x.a.transpose() << "\n own    " << y.a.transpose();
  }
}

// A linear move to `goal` with its own TCP acceleration cap.
[[nodiscard]] ResolvedMotionSpecDTO linear_to(const Eigen::Matrix4d &goal,
                                              double max_linear_acceleration_mps2) {
  LinearPoseMotionDTO linear;
  linear.max_linear_acceleration_mps2 = max_linear_acceleration_mps2;
  return PoseGoalDTO{pose(goal), linear};
}

// A (0.3 m) cruises at about 0.25 m/s and brakes at most at 0.8 m/s^2: at
// least 39 mm of braking. The TCP speed limit is the profile's TCP cap times
// its velocity scale (and the planner's target share of it, about 0.83 here),
// the TCP acceleration the move's cap times the acceleration scale less the
// 20% scaling reserve. With a 50 mm zone the window starts at A's trim or the
// knot where A's braking starts, with a 20 mm zone on that knot.
TEST(BlendCornerTest, SeamAccelerationsAreAAndBOwnOneSided) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{1.0, 1.0, 0.3};
  const Eigen::Matrix4d start = fk(fixture, fixture.start);
  Eigen::Matrix4d target = start;
  target(1, 3) += 0.3;
  Eigen::Matrix4d goal = target;
  goal(2, 3) -= 0.2;
  for (const double zone : {0.05, 0.02}) {
    SCOPED_TRACE(zone);
    const auto moves = plan_moves(computer, fixture, fixture.start, {linear_to(target, 1.0), speed},
                                  {linear_to(goal, 1.0), speed}, zone);
    ASSERT_TRUE(moves);
    EXPECT_NEAR(peak_tcp_speed(fixture, moves->active), 0.25, 0.025) << "A does not cruise";
    const auto corner = join(computer, fixture, moves->input);
    ASSERT_TRUE(corner);
    expect_seam_accelerations(fixture, corner->joined, corner->split.cut_s, moves->active,
                              corner->split.cut_s, "cut");
    expect_seam_accelerations(fixture, corner->joined, corner->rejoin_s, moves->successor,
                              corner->rejoin_b_s, "rejoin");
  }
}

// R3: a tight corner with a jerk limit is slowed down until it keeps the
// limit, not refused.
TEST(BlendCornerTest, TightCornerWithJerkLimitBlendsSlower) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  constexpr double kJerk = 10.0;
  constexpr double zone = 0.005;
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, zone, speed, speed,
                                  jerk_limits(fixture, kJerk));
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const auto s = samples(fixture, corner->joined, corner->split.cut_s, corner->rejoin_s);
  double peak = 0.0;
  double at = 0.0;
  for (std::size_t k = 1U; k < s.size(); ++k) {
    const double jerk = ((s[k].a - s[k - 1U].a) / (s[k].t - s[k - 1U].t)).cwiseAbs().maxCoeff();
    if (jerk > peak) {
      peak = jerk;
      at = s[k].t;
    }
  }
  EXPECT_LE(peak, kJerk * 1.05) << "t=" << at;
  expect_in_zone_or_on_lines(s, moves->corner, zone + kTol, kY, kMinusZ);
}

// R4: a shrink request whose earliest cut is already past A's trim leaves no
// room for a corner: a typed miss, not a connector's.
TEST(BlendCornerTest, MinimumCutPastATrimMissesTyped) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.5, 0.5, 0.3};
  const auto moves = linear_moves(computer, fixture, kY, 0.2, kMinusZ, 0.2, 0.05, speed, speed);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  const double a_end = moves->active.waypoints.back().time_from_start_s;
  for (const double minimum_cut : {0.5 * (corner->split.cut_s + a_end), a_end - 1e-3}) {
    SCOPED_TRACE(minimum_cut);
    auto input = moves->input;
    input.blend->minimum_cut_s = minimum_cut;
    std::optional<BlendSplitDTO> split;
    const auto late = computer.compute(input, {}, nullptr, &split);
    ASSERT_FALSE(late.ok()) << "joined with a cut past A's trim";
    expect_typed_miss(late.error(), split);
  }
}

// `a` on its own path with a new time law: from rest, the path speed rises
// until 70% of `a`'s own time and falls to rest after it (peak 1.5 times
// `a`'s own speed). Knots every 5 ms carry the chain rule's P/V/A.
[[nodiscard]] TrajectoryDTO accelerating_past_half(const TrajectoryDTO &a) {
  const double own = a.waypoints.back().time_from_start_s;
  constexpr double kPeak = 1.5;
  const double rise_u = 0.7 * own;
  const double rise_t = 2.0 * rise_u / kPeak;
  const double fall_t = 2.0 * (own - rise_u) / kPeak;
  TrajectoryDTO out = a;
  out.waypoints.clear();
  const auto knot = [&](double t) {
    double u = 0.0, du = 0.0, ddu = 0.0;
    if (t <= rise_t) {
      ddu = kPeak / rise_t;
      du = ddu * t;
      u = 0.5 * ddu * t * t;
    } else {
      const double tau = t - rise_t;
      ddu = -kPeak / fall_t;
      du = kPeak + ddu * tau;
      u = rise_u + kPeak * tau + 0.5 * ddu * tau * tau;
    }
    const auto x = sample_trajectory(a, std::min(u, own));
    EXPECT_TRUE(x.ok());
    TrajectoryWaypointDTO point{t, x.value().positions_rad, x.value().velocities_rad_s,
                                x.value().accelerations_rad_s2};
    for (std::size_t j = 0U; j < point.positions_rad.size(); ++j) {
      point.velocities_rad_s[j] = x.value().velocities_rad_s[j] * du;
      point.accelerations_rad_s2[j] =
          x.value().accelerations_rad_s2[j] * du * du + x.value().velocities_rad_s[j] * ddu;
    }
    out.waypoints.push_back(std::move(point));
  };
  const double end = rise_t + fall_t;
  for (double t = 0.0; t < end - 0.0025; t += 0.005)
    knot(t);
  knot(end);
  out.waypoints.back().positions_rad = a.waypoints.back().positions_rad;
  return out;
}

// R5: A is still accelerating where the window starts on it. A is a slow
// linear move retimed on its own line (accelerating_past_half), so the
// window, which starts at half of A (zone above half of A and B), finds it
// speeding up; B is slower than A there. The corner's speed stays within the
// faster of A at the cut and B at the rejoin, at a right angle and on a
// straight continuation.
TEST(BlendCornerTest, AcceleratingAAtTheCutNeverExceedsTheFasterMove) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO slow_a{0.5, 0.5, 0.1};
  const SpeedProfileDTO speed_b{0.5, 0.5, 0.1};
  // A's own limits for the retimed A (it runs up to 1.5 times its planned speed).
  const SpeedProfileDTO source{1.0, 1.0, 1.0};
  constexpr double zone = 0.15;
  const auto tcp_speed = [&](const TrajectoryDTO &trajectory, double t) {
    constexpr double h = 1e-6;
    return (sample(fixture, trajectory, t + h).tcp - sample(fixture, trajectory, t - h).tcp)
               .norm() /
           (2.0 * h);
  };
  for (const Eigen::Vector3d &dir_b : {kMinusZ, kY}) {
    SCOPED_TRACE(dir_b.transpose());
    auto moves = linear_moves(computer, fixture, kY, 0.2, dir_b, 0.2, zone, slow_a, speed_b);
    ASSERT_TRUE(moves);
    moves->active = accelerating_past_half(moves->active);
    moves->input.blend->active = moves->active;
    moves->input.blend->source_speed_profile = source;
    const auto corner = join(computer, fixture, moves->input);
    ASSERT_TRUE(corner);
    const double cut = corner->split.cut_s;
    const double v_a = tcp_speed(moves->active, cut);
    EXPECT_GT(v_a, tcp_speed(moves->active, cut - 10.0 * kStep))
        << "A is not accelerating at the cut";
    const double v_b = tcp_speed(moves->successor, corner->rejoin_b_s);
    // The lead (a cubic over two sample periods, T = 0.02 s) starts at A's
    // acceleration a0 and ends at zero acceleration; its speed peaks
    // 4 a0 T / 27 above A's speed at the cut. Nothing else may exceed the
    // faster move.
    constexpr double h = 1e-4;
    constexpr double lead_s = 0.02;
    const double a0 = std::max(
        0.0, (tcp_speed(moves->active, cut + h) - tcp_speed(moves->active, cut - h)) / (2.0 * h));
    const double bound = std::max(v_a, v_b) + 4.0 * a0 * lead_s / 27.0 + 1e-6;
    const auto s = samples(fixture, corner->joined, cut, corner->rejoin_s);
    const auto v = tcp_speeds(s);
    for (std::size_t k = 0U; k < v.size(); ++k)
      EXPECT_LE(v[k], bound)
          << "t=" << s[k].t << " vA=" << v_a << " vB=" << v_b << speeds_text(s, v);
  }
}

// Joint moves in which some joints stay still: their zero rates times a
// slowing path rate are -0.0, which prepared data refuses. The planner's
// output never carries it, so the blend can be sent.
TEST(BlendCornerTest, JointsThatStayStillLeaveNoNegativeZero) {
  auto fixture = make_fixture();
  RoboPlanCandidateComputer computer(fixture.scene, fixture.binding, {0x1234U, 65'536U, 0.01});
  const SpeedProfileDTO speed{0.4, 0.4, 1.0};
  Eigen::VectorXd first = fixture.start, second = fixture.start;
  first[0] += 0.5;
  first[1] += 0.185;
  second[0] += 1.0;
  second[1] += 0.385;
  const auto moves =
      plan_moves(computer, fixture, fixture.start, {joint_to(fixture, first), speed},
                 {joint_to(fixture, second), speed}, 0.06);
  ASSERT_TRUE(moves);
  const auto corner = join(computer, fixture, moves->input);
  ASSERT_TRUE(corner);
  for (const auto *trajectory : {&moves->active, &moves->successor, &corner->joined}) {
    for (const auto &point : trajectory->waypoints)
      for (const auto *row :
           {&point.positions_rad, &point.velocities_rad_s, &point.accelerations_rad_s2})
        for (const double value : *row)
          EXPECT_FALSE(value == 0.0 && std::signbit(value)) << "t=" << point.time_from_start_s;
    const auto encoded = EncodePreparedTrajectory(*trajectory);
    EXPECT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  }
}

}  // namespace
}  // namespace manyforge::roboplan_backend
