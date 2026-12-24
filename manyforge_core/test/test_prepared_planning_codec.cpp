#include <gtest/gtest.h>
#include <manyforge_core/types/typed_error.hpp>

#include <limits>
#include <manyforge_content_identity/content_identity.hpp>
#include <utility>
#include <string>
#include <manyforge_core/prepared_planning_codec.hpp>
#include <manyforge_core/testing/addressed_request_fixtures.hpp>

namespace manyforge::core {
namespace {

TrajectoryDTO Trajectory() {
  return {{ResourceId("joint.1"), ResourceId("joint.2")},
          {"joint_1", "joint_2"},
          {{0.0, {0.0, 0.0}, {}, {}}, {1.0, {0.5, -0.5}, {0.0, 0.0}, {0.0, 0.0}}}};
}

PlanRequestDTO MovingRequest() {
  auto request = testing::make_test_plan_request(
      "moving.1",
      ResolvedJointGoalDTO{{ResourceId("resource:joint1"), ResourceId("resource:joint2")},
                           {"joint1", "joint2"},
                           {0.5, -0.5}});
  request.start_state.velocities =
      std::vector<CoordinateVelocityDTO>{AngularVelocityDTO{0.5}, AngularVelocityDTO{-0.25}};
  TrajectoryDTO prefix{request.resources,
                       request.model_group_binding.compiled_joint_names,
                       {{0.0, {0.0, 0.0}, {0.5, -0.25}, {0.1, 0.0}},
                        {0.25, {0.125, -0.0625}, {0.5, -0.25}, {0.0, 0.0}}}};
  auto suffix = request.start_state;
  suffix.positions = {AngularPositionDTO{0.125}, AngularPositionDTO{-0.0625}};
  suffix.velocities =
      std::vector<CoordinateVelocityDTO>{AngularVelocityDTO{0.0}, AngularVelocityDTO{0.0}};
  request.moving_replacement =
      MovingReplacementInputDTO{ControllerGoalId{OperationNumber(901U), 1U, 3U},
                                ExecutionBindingEpoch(4U),
                                2.0,
                                std::move(prefix),
                                2.25,
                                std::move(suffix),
                                request.base_frame,
                                request.tcp_frame,
                                SpeedProfileDTO{1.0, 1.0, 1.0},
                                {},
                                1.5};
  return request;
}

TrajectoryDTO MovingTrajectory(const PlanRequestDTO& request) {
  auto result = request.moving_replacement->source_prefix_trajectory;
  result.waypoints.push_back({1.0, {0.5, -0.5}, {0.0, 0.0}, {0.0, 0.0}});
  result.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{2.0, 8.0};
  return result;
}

bool Contains(const std::string& bytes, const std::string& text) {
  return bytes.find(text) != std::string::npos;
}

// The participant digest embeds these values directly; it was computed from
// their text parsed back. Both must give the same bytes, so the digest is
// unchanged: the value's text is the Encode text, and parsing that text
// reproduces the value.
TEST(PreparedPlanningCodecTest, EmbeddedValuesEqualTheirParsedText) {
  const auto request = MovingRequest();
  const auto* replacement = &*request.moving_replacement;
  const auto trajectory = PreparedTrajectoryValue(MovingTrajectory(request), replacement);
  const auto trajectory_text = EncodePreparedTrajectory(MovingTrajectory(request), replacement);
  const auto plan_request = PreparedPlanRequestValue(request);
  const auto plan_request_text = EncodePreparedPlanRequest(request);
  const auto state = PreparedControlledStateValue(request.start_state);
  const auto state_text = EncodePreparedControlledState(request.start_state);
  const PlanResultDTO result{MovingTrajectory(request), std::nullopt,
                             request.projection_binding.projection_revision};
  const auto plan_result = PreparedPlanResultValue(result, replacement);
  const auto plan_result_text = EncodePreparedPlanResult(result, replacement);
  const std::pair<const Result<content_identity::CanonicalValue>*, const Result<std::string>*>
      pairs[] = {{&trajectory, &trajectory_text},
                 {&plan_request, &plan_request_text},
                 {&state, &state_text},
                 {&plan_result, &plan_result_text}};
  for (const auto& [value, text] : pairs) {
    ASSERT_TRUE(value->ok());
    ASSERT_TRUE(text->ok());
    EXPECT_EQ(content_identity::canonical_json(value->value()), text->value());
    EXPECT_EQ(content_identity::parse_canonical_json(text->value()), value->value());
  }
  PlanResultDTO invalid{};
  EXPECT_FALSE(PreparedPlanResultValue(invalid).ok());
}

TEST(PreparedPlanningCodecTest, EncodesTrajectoryWithAbsentDerivativeArrays) {
  const auto encoded = EncodePreparedTrajectory(Trajectory());
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  // The first waypoint carries no derivative arrays.
  EXPECT_EQ(encoded.value(),
            R"({"joint_names":["joint_1","joint_2"],"resources":["joint.1","joint.2"],)"
            R"("waypoints":[{"positions_rad":[0,0],"time_from_start_s":0},)"
            R"({"accelerations_rad_s2":[0,0],"positions_rad":[0.5,-0.5],"time_from_start_s":1,)"
            R"("velocities_rad_s":[0,0]}]})");
  EXPECT_EQ(EncodePreparedTrajectory(Trajectory()).value(), encoded.value());
}

TEST(PreparedPlanningCodecTest, RejectsInvalidPlanResultPresence) {
  PlanResultDTO failure{std::nullopt, MakeError("planning_failed"), {}};
  const auto failed_bytes = EncodePreparedPlanResult(failure);
  ASSERT_TRUE(failed_bytes.ok());
  EXPECT_FALSE(Contains(failed_bytes.value(), "projection_revision"));

  PlanResultDTO invalid{Trajectory(), std::nullopt, {}};
  EXPECT_FALSE(EncodePreparedPlanResult(invalid).ok());
}

TEST(PreparedPlanningCodecTest, RuntimeScaleBoundsAreIdentityBoundAndRequireCompleteRestKnots) {
  auto trajectory = Trajectory();
  trajectory.waypoints.front().velocities_rad_s = {0.0, 0.0};
  trajectory.waypoints.front().accelerations_rad_s2 = {0.0, 0.0};
  const auto plain = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(plain.ok());
  trajectory.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{2.0, 8.0};
  const auto encoded = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_NE(encoded.value(), plain.value());
  // The default stop-path rate and an absent multiplier are not written.
  EXPECT_TRUE(Contains(encoded.value(),
                       "\"runtime_scale_bounds\":{\"max_rate_change_per_s2\":8,\"max_rate_per_s\":2}"));
  trajectory.runtime_scale_bounds->nominal_time_multiplier = 2.5;
  const auto timed = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(timed.ok());
  EXPECT_NE(timed.value(), encoded.value());
  EXPECT_TRUE(Contains(timed.value(), "\"nominal_time_multiplier\":2.5"));
  for (const double invalid :
       {0.9, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    trajectory.runtime_scale_bounds->nominal_time_multiplier = invalid;
    EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  }
  trajectory.runtime_scale_bounds->nominal_time_multiplier.reset();
  trajectory.runtime_scale_bounds->max_stop_path_rate = 1.5;
  trajectory.runtime_scale_bounds->nominal_time_multiplier = 1.0;
  const auto enhanced = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(enhanced.ok());
  EXPECT_NE(enhanced.value(), encoded.value());
  EXPECT_TRUE(Contains(enhanced.value(), "\"max_stop_path_rate\":1.5"));
  trajectory.runtime_scale_bounds->max_stop_path_rate = 0.9;
  EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  trajectory.runtime_scale_bounds->max_stop_path_rate = 1.0;
  trajectory.runtime_scale_bounds->max_rate_per_s = 0.0;
  EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  trajectory.runtime_scale_bounds->max_rate_per_s = 2.0;
  trajectory.waypoints.front().velocities_rad_s[0] = 0.1;
  EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  trajectory.waypoints.front().velocities_rad_s.clear();
  EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
}

TEST(PreparedPlanningCodecTest, CartesianMilestonesAreClosedAndIdentityBound) {
  auto trajectory = Trajectory();
  const double end = trajectory.waypoints.back().time_from_start_s;
  const auto plain = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(plain.ok());
  trajectory.cartesian_waypoint_times_s = {0.0, end / 2.0, end / 2.0, end};
  const auto encoded = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_NE(encoded.value(), plain.value());
  EXPECT_TRUE(Contains(encoded.value(), "\"cartesian_waypoint_times_s\":[0,0.5,0.5,1]"));
  for (const auto& invalid :
       std::vector<std::vector<double>>{{0.0},
                                        {0.1, end},
                                        {0.0, end + 1.0},
                                        {0.0, end, end / 2.0, end},
                                        {0.0, std::numeric_limits<double>::quiet_NaN(), end}}) {
    trajectory.cartesian_waypoint_times_s = invalid;
    EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  }
}

TEST(PreparedPlanningCodecTest, CartesianFidelityEvidenceIsClosedValidatedAndIdentityBound) {
  auto trajectory = Trajectory();
  const double end = trajectory.waypoints.back().time_from_start_s;
  trajectory.cartesian_waypoint_times_s = {0.0, end};
  trajectory.cartesian_fidelity_metrics = CartesianFidelityMetricsDTO{
      0.005, 0.05, 0.001, 0.01, 0.0005, 0.002, 0.0015, 0.012};
  const auto encoded = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_TRUE(Contains(encoded.value(), "\"cartesian_fidelity_metrics\":{"));

  trajectory.cartesian_fidelity_metrics->certified_max_translation_error_m = 0.006;
  EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  trajectory.cartesian_fidelity_metrics.reset();
  trajectory.cartesian_waypoint_times_s.clear();
  const auto legacy = EncodePreparedTrajectory(trajectory);
  ASSERT_TRUE(legacy.ok());
  EXPECT_EQ(legacy.value().find("cartesian_fidelity_metrics"), std::string::npos);
}

TEST(PreparedPlanningCodecTest, EncodesCompletePlanRequestWithoutPrivateHandles) {
  auto request = testing::make_test_plan_request(
      "move.1", ResolvedJointGoalDTO{{ResourceId("resource:joint1"), ResourceId("resource:joint2")},
                                     {"joint1", "joint2"},
                                     {0.5, -0.5}});
  const auto encoded = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  EXPECT_EQ(encoded.value().find("retained_collision_world"), std::string::npos);
  EXPECT_EQ(encoded.value().find("retained_collision_policy"), std::string::npos);
  EXPECT_TRUE(Contains(encoded.value(), "\"planning_attempt_index\":0"));
  EXPECT_EQ(EncodePreparedPlanRequest(request).value(), encoded.value());
}

TEST(PreparedPlanningCodecTest, PoseGoalEncodesJointAndLinearMotionTypes) {
  const Pose3DTO goal{{0.3, 0.0, 0.2}, {0.0, 0.0, 0.0, 1.0}};
  auto request = testing::make_test_plan_request("pose.joint", PoseGoalDTO{goal});
  const auto joint = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(joint.ok()) << ErrorJson(joint.error());
  EXPECT_EQ(joint.value().find("linear_pose_goal"), std::string::npos);

  LinearPoseMotionDTO linear;
  linear.max_translation_step_m = 0.002;
  linear.max_angular_speed_rad_s = 0.4;
  std::vector<std::string> linear_bytes;
  for (const auto mode : {std::optional<CartesianSpeedModeDTO>{},
                          std::optional{CartesianSpeedModeDTO::kConstantSpeed}}) {
    linear.speed_mode = mode;
    request.motion = PoseGoalDTO{goal, linear};
    const auto encoded = EncodePreparedPlanRequest(request);
    ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
    EXPECT_TRUE(Contains(encoded.value(), "\"linear_pose_goal\":{"));
    EXPECT_EQ(Contains(encoded.value(), "\"speed_mode\""), mode.has_value());
    linear_bytes.push_back(encoded.value());
  }
  EXPECT_NE(linear_bytes[0], linear_bytes[1]);
  EXPECT_NE(linear_bytes[0], joint.value());
}

TEST(PreparedPlanningCodecTest, RejectsDiagnosticPlanRequests) {
  auto request = testing::make_test_plan_request(
      "diagnostic", ResolvedJointGoalDTO{{ResourceId("resource:joint1"), ResourceId("resource:joint2")},
                                         {"joint1", "joint2"}, {0.5, -0.5}});
  request.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  auto result = EncodePreparedPlanRequest(request);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::diagnostic_planning_not_preparable));
  request.collision_mode = PlannerCollisionMode::kEnforced;
  request.diagnostic_qualified_target = request.start_state;
  result = EncodePreparedPlanRequest(request);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(HasReason(result.error(), ErrorReason::diagnostic_planning_not_preparable));
}

TEST(PreparedPlanningCodecTest, MovingPlanningBudgetIsOptionalAndIdentityBound) {
  auto request = MovingRequest();
  const auto legacy = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(legacy.ok());
  EXPECT_EQ(legacy.value().find("remaining_planning_budget_s"), std::string::npos);
  request.moving_replacement->remaining_planning_budget_s = 0.5;
  const auto encoded = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(encoded.ok());
  EXPECT_TRUE(Contains(encoded.value(), "\"remaining_planning_budget_s\":0.5"));
  for (const auto invalid : {0.0, -1.0, 2.0, std::numeric_limits<double>::infinity()}) {
    request.moving_replacement->remaining_planning_budget_s = invalid;
    EXPECT_FALSE(EncodePreparedPlanRequest(request).ok());
  }
  request.moving_replacement->remaining_planning_budget_s.reset();
  EXPECT_EQ(EncodePreparedPlanRequest(request).value(), legacy.value());
}

TEST(PreparedPlanningCodecTest, MovingRequestBindsSourceTimeFramesAndClosedContext) {
  auto request = MovingRequest();
  const auto unchanged_frame = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(unchanged_frame.ok());
  std::visit([](auto& frame) { frame.compiled_frame_name += "_old"; },
             request.moving_replacement->source_tcp_frame);
  const auto encoded = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  // The source TCP frame is part of the identity, apart from the request's TCP frame.
  EXPECT_NE(encoded.value(), unchanged_frame.value());
  EXPECT_TRUE(Contains(encoded.value(), "\"source_cursor_s\":2"));
  EXPECT_TRUE(Contains(encoded.value(), "\"divergence_cursor_s\":2.25"));
  EXPECT_TRUE(Contains(encoded.value(), "\"remaining_preparation_budget_s\":1.5"));
  EXPECT_TRUE(Contains(encoded.value(), "\"source_goal\":{"));
  for (int mutation = 0; mutation < 7; ++mutation) {
    SCOPED_TRACE(mutation);
    auto invalid = request;
    auto& context = *invalid.moving_replacement;
    if (mutation == 0) context.source_binding_epoch = ExecutionBindingEpoch(0U);
    if (mutation == 1) context.divergence_cursor_s = 2.0;
    if (mutation == 2) context.remaining_preparation_budget_s = 0.0;
    if (mutation == 3) context.suffix_start_state.control_route_id = ControlRouteId("other.route");
    if (mutation == 4)
      context.source_prefix_trajectory.runtime_scale_bounds =
          TrajectoryRuntimeScaleBoundsDTO{-2.0, 8.0};
    if (mutation == 5) invalid.start_state.velocities.reset();
    if (mutation == 6) {
      context.source_cursor_s = -2.0;
      context.divergence_cursor_s = -1.75;
    }
    EXPECT_FALSE(EncodePreparedPlanRequest(invalid).ok());
  }

  request.moving_replacement->source_prefix_trajectory.runtime_scale_bounds =
      TrajectoryRuntimeScaleBoundsDTO{2.0, 8.0, 1.1, 1.2};
  const auto retained = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(retained.ok()) << ErrorJson(retained.error());
  EXPECT_TRUE(Contains(retained.value(), "\"max_stop_path_rate\":1.1"));
  EXPECT_TRUE(Contains(retained.value(), "\"nominal_time_multiplier\":1.2"));
  // Nonzero moving PVA is valid only in the internal retained-prefix role.
  EXPECT_FALSE(EncodePreparedTrajectory(request.moving_replacement->source_prefix_trajectory).ok());
  auto invalid_terminal = MovingTrajectory(request);
  invalid_terminal.waypoints.back().velocities_rad_s[0] = 0.1;
  EXPECT_FALSE(EncodePreparedTrajectory(invalid_terminal, &*request.moving_replacement).ok());

  request.moving_replacement.reset();
  const auto ordinary = EncodePreparedPlanRequest(request);
  ASSERT_TRUE(ordinary.ok());
  EXPECT_EQ(ordinary.value().find("moving_replacement"), std::string::npos);
}

TEST(PreparedPlanningCodecTest,
     MovingRuntimeTrajectoryRequiresExactTypedPrefixAndNeverNegativeTime) {
  const auto request = MovingRequest();
  const auto& context = *request.moving_replacement;
  auto trajectory = MovingTrajectory(request);
  EXPECT_FALSE(EncodePreparedTrajectory(trajectory).ok());
  const auto encoded = EncodePreparedTrajectory(trajectory, &context);
  ASSERT_TRUE(encoded.ok()) << ErrorJson(encoded.error());
  PlanResultDTO result{trajectory, std::nullopt, request.projection_binding.projection_revision};
  EXPECT_FALSE(EncodePreparedPlanResult(result).ok());
  const auto result_bytes = EncodePreparedPlanResult(result, &context);
  ASSERT_TRUE(result_bytes.ok());
  EXPECT_TRUE(Contains(result_bytes.value(), "\"trajectory\":" + encoded.value()));
  for (int mutation = 0; mutation < 5; ++mutation) {
    SCOPED_TRACE(mutation);
    auto invalid = trajectory;
    if (mutation == 0) invalid.waypoints.front().time_from_start_s = -0.1;
    if (mutation == 1) invalid.waypoints.front().accelerations_rad_s2[0] += 0.01;
    if (mutation == 2) invalid.waypoints[1].positions_rad[0] += 0.01;
    if (mutation == 3) invalid.waypoints.back().velocities_rad_s[0] = 0.1;
    if (mutation == 4) invalid.runtime_scale_bounds.reset();
    EXPECT_FALSE(EncodePreparedTrajectory(invalid, &context).ok());
  }
}

}  // namespace
}  // namespace manyforge::core
