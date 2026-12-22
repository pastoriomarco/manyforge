#include <gtest/gtest.h>

#include "roboplan_worker_protocol.hpp"

#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::worker_protocol {
namespace {

using namespace manyforge::core;

[[nodiscard]] RoboPlanCandidateBindingDTO binding() {
  const ControllableComponentId component("component-a");
  const ModelInstanceId model("model-a");
  const ModelRevision revision("model-revision-a");
  return RoboPlanCandidateBindingDTO{
      component,
      CommandTargetId("arm-target"),
      model,
      revision,
      "compiled-arm",
      {ResourceId("joint-1"), ResourceId("joint-2")},
      {"compiled-joint-1", "compiled-joint-2"},
      {ResolvedCellFrameDTO{CellId("cell-a"), "cell-frame"},
       ResolvedComponentModelFrameDTO{
           component, model, FrameRoleId("tcp"), "compiled-tcp",
           revision}}};
}

[[nodiscard]] ControlledStateDTO state() {
  const auto selected = binding();
  return ControlledStateDTO{
      .controllable_component_id = selected.controllable_component_id,
      .command_target_id = selected.command_target_id,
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
          ActiveControlConfigurationGeneration(9U),
      .resources = selected.resources,
      .joint_names = selected.compiled_joint_names,
      .positions = {AngularPositionDTO{0.25},
                    LinearPositionDTO{0.012}},
      .velocities =
          std::vector<CoordinateVelocityDTO>{
              AngularVelocityDTO{0.5}, LinearVelocityDTO{0.02}}};
}

[[nodiscard]] RoboPlanCandidateRequestDTO candidate_request() {
  const auto selected = binding();
  CartesianPathDTO path;
  path.waypoints = {{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
                    {{0.2, 0.3, 0.4}, {0.0, 0.0, 0.5, 0.5}}};
  path.max_translation_step_m = 0.004;
  path.max_rotation_step_rad = 0.03;
  path.max_angular_speed_rad_s = 0.4;
  path.max_linear_acceleration_mps2 = 0.3;
  path.max_angular_acceleration_rad_s2 = 1.5;
  path.speed_mode = CartesianSpeedModeDTO::kTimeOptimal;
  path.blend_radii_m = {0.0, 0.02};
  path.fallback_policy =
      CartesianFallbackPolicyDTO::kAllowJointSpaceFallback;
  return RoboPlanCandidateRequestDTO{
      .controllable_component_id = selected.controllable_component_id,
      .command_target_id = selected.command_target_id,
      .model_instance_id = selected.model_instance_id,
      .model_revision = selected.model_revision,
      .resources = selected.resources,
      .base_frame = selected.permitted_frames[0],
      .tcp_frame = selected.permitted_frames[1],
      .start_state = state(),
      .motion = std::move(path),
      .tolerances = TolerancesDTO{1.0e-4, 2.0e-3, 3.0e-3},
      .speed_profile = SpeedProfileDTO{0.7, 0.6, 0.15},
      .planner = PlannerOverrideDTO{PlannerSearchDTO::kRrt,
                                    PlannerOptimizeDTO::kBestOfN, 7U, 0.03,
                                    std::nullopt},
      .dynamics_limits =
          {ResolvedResourceDynamicsLimitDTO{
               selected.resources[0], selected.compiled_joint_names[0],
               JointDynamicsLimitDTO{1.2, 2.3, std::nullopt}},
           ResolvedResourceDynamicsLimitDTO{
               selected.resources[1], selected.compiled_joint_names[1],
               JointDynamicsLimitDTO{1.3, 2.4, std::nullopt}}},
      .planning_timeout_s = 4.5,
      .planning_attempt_index = 7U,
      .action_span =
          ActionSpanDTO{ActionSource::kProgramNode, "span-a", core::ProgramRunNumber(149U),
                        "node-a", "attempt-a", "parent-a"}};
}

TEST(RoboPlanWorkerProtocolTest,
     InitializationRoundTripsResolvedModelAndCandidateBinding) {
  WorkerInitializationDTO input{
      RoboPlanWorkerModelDTO{
          "scene-a",
          "/retained/model.urdf",
          "/retained/model.srdf",
          {"/retained", "/resources"},
          {RoboPlanJointLimitInput{
              "joint-a", std::vector<double>{-1.0},
              std::vector<double>{1.0}, std::vector<double>{2.0},
              std::vector<double>{3.0}}},
          {RoboPlanWorkerGeometryDTO{
               "box-a", "cell-frame", BoxShapeDTO{{1.0, 2.0, 3.0}},
               {{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}}, std::nullopt},
           RoboPlanWorkerGeometryDTO{
               "sphere-a", "cell-frame", SphereShapeDTO{0.25},
               {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}}, std::nullopt},
           RoboPlanWorkerGeometryDTO{
               "cylinder-a", "cell-frame", CylinderShapeDTO{0.2, 0.7},
               {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}}, std::nullopt},
           RoboPlanWorkerGeometryDTO{
               "mesh-a", "cell-frame",
               MeshShapeDTO{"asset://mesh-a", {1.0, 1.5, 2.0}, std::string{}},
               {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}},
               "/resources/mesh-a.stl"},
           RoboPlanWorkerGeometryDTO{
               "scene-mesh-a", "cell-frame",
               MeshShapeDTO{"examples/x/meshes/a.obj", {1.0, 1.5, 1.15},
                            std::string("sha256:"
                                        "222222222222222222222222222222222"
                                        "2222222222222222222222222222222")},
               {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}}, std::nullopt}},
          {{"body-a", "body-b"}, {"body-c", "body-d"}}},
      binding(), RoboPlanCandidateComputerConfig{
                     0x1234U, 4096U, 0.02, 0.0075, PlannerSearchDTO::kRrt,
                     PlannerOptimizeDTO::kRrtStar, 9U, 2500U,
                     CartesianSpeedModeDTO::kTimeOptimal,
                     MotionTimingDTO::kFast}};

  const auto decoded = decode_initialization(encode_initialization(input));

  EXPECT_EQ(decoded.model.native_scene_name, input.model.native_scene_name);
  EXPECT_EQ(decoded.model.urdf_path, input.model.urdf_path);
  EXPECT_EQ(decoded.model.srdf_path, input.model.srdf_path);
  EXPECT_EQ(decoded.model.package_paths, input.model.package_paths);
  EXPECT_EQ(decoded.model.joint_limits, input.model.joint_limits);
  EXPECT_EQ(decoded.model.allowed_collision_pairs,
            input.model.allowed_collision_pairs);
  ASSERT_EQ(decoded.model.geometries.size(), 5U);
  EXPECT_EQ(std::get<BoxShapeDTO>(decoded.model.geometries[0].shape)
                .dimensions_m,
            Vector3DTO(1.0, 2.0, 3.0));
  EXPECT_DOUBLE_EQ(
      std::get<SphereShapeDTO>(decoded.model.geometries[1].shape).radius_m,
      0.25);
  EXPECT_DOUBLE_EQ(
      std::get<CylinderShapeDTO>(decoded.model.geometries[2].shape).height_m,
      0.7);
  EXPECT_EQ(std::get<MeshShapeDTO>(decoded.model.geometries[3].shape)
                .resource_uri,
            "asset://mesh-a");
  EXPECT_EQ(decoded.model.geometries[3].resolved_mesh_path,
            std::filesystem::path("/resources/mesh-a.stl"));
  // The mesh shape round-trips with its captured content digest, the one
  // carrier: empty for a model-local mesh, the digest for a scene mesh.
  EXPECT_EQ(decoded.model.geometries[3].shape, input.model.geometries[3].shape);
  EXPECT_TRUE(std::get<MeshShapeDTO>(decoded.model.geometries[3].shape)
                  .content_digest.empty());
  EXPECT_FALSE(decoded.model.geometries[4].resolved_mesh_path);
  EXPECT_EQ(decoded.model.geometries[4].shape, input.model.geometries[4].shape);
  EXPECT_EQ(std::get<MeshShapeDTO>(decoded.model.geometries[4].shape)
                .content_digest.size(), 71U);
  EXPECT_EQ(decoded.binding, input.binding);
  EXPECT_EQ(decoded.candidate_config.rng_seed,
            input.candidate_config.rng_seed);
  EXPECT_EQ(decoded.candidate_config.maximum_trajectory_samples,
            input.candidate_config.maximum_trajectory_samples);
  EXPECT_DOUBLE_EQ(decoded.candidate_config.trajectory_sample_period_s,
                   input.candidate_config.trajectory_sample_period_s);
  // The Deployment's collision-check step reaches the worker's planner.
  EXPECT_DOUBLE_EQ(decoded.candidate_config.collision_check_step_rad, 0.0075);
  // So does the rest of the Deployment planner block.
  EXPECT_EQ(decoded.candidate_config.planner_defaults(),
            input.candidate_config.planner_defaults());
  // And the Deployment Cartesian timing.
  EXPECT_EQ(decoded.candidate_config.cartesian_timing,
            CartesianSpeedModeDTO::kTimeOptimal);
  // And the robot's motion timing (the default is smooth).
  EXPECT_EQ(decoded.candidate_config.motion_timing, MotionTimingDTO::kFast);
}

TEST(RoboPlanWorkerProtocolTest,
     CandidateAndIkRequestsRoundTripEveryClosedField) {
  const auto input = candidate_request();
  const auto decoded =
      decode_candidate_request(encode_candidate_request(input));

  EXPECT_EQ(decoded.controllable_component_id,
            input.controllable_component_id);
  EXPECT_EQ(decoded.command_target_id, input.command_target_id);
  EXPECT_EQ(decoded.model_instance_id, input.model_instance_id);
  EXPECT_EQ(decoded.model_revision, input.model_revision);
  EXPECT_EQ(decoded.resources, input.resources);
  EXPECT_EQ(decoded.base_frame, input.base_frame);
  EXPECT_EQ(decoded.tcp_frame, input.tcp_frame);
  EXPECT_EQ(decoded.start_state, input.start_state);
  EXPECT_EQ(decoded.motion, input.motion);
  EXPECT_EQ(std::get<CartesianPathDTO>(decoded.motion).blend_radii_m,
            (std::vector<double>{0.0, 0.02}));
  EXPECT_EQ(std::get<CartesianPathDTO>(decoded.motion).speed_mode,
            CartesianSpeedModeDTO::kTimeOptimal);
  EXPECT_EQ(decoded.tolerances, input.tolerances);
  EXPECT_EQ(decoded.speed_profile, input.speed_profile);
  EXPECT_EQ(decoded.planner, input.planner);
  EXPECT_EQ(decode_candidate_request(encode_candidate_request(
                [&] {
                  auto unset = input;
                  unset.planner = {};
                  return unset;
                }()))
                .planner,
            PlannerOverrideDTO{});
  EXPECT_EQ(decoded.dynamics_limits, input.dynamics_limits);
  EXPECT_DOUBLE_EQ(decoded.planning_timeout_s, input.planning_timeout_s);
  EXPECT_EQ(decoded.planning_attempt_index, input.planning_attempt_index);
  EXPECT_EQ(decoded.action_span, input.action_span);

  const WorkerIkRequestDTO ik{
      {{0.4, 0.5, 0.6}, {0.1, 0.2, 0.3, 0.9}},
      binding().permitted_frames[0], binding().permitted_frames[1],
      state(), 2.75};
  const auto decoded_ik = decode_ik_request(encode_ik_request(ik));
  EXPECT_EQ(decoded_ik.goal, ik.goal);
  EXPECT_EQ(decoded_ik.base_frame, ik.base_frame);
  EXPECT_EQ(decoded_ik.tcp_frame, ik.tcp_frame);
  EXPECT_EQ(decoded_ik.seed_state, ik.seed_state);
  EXPECT_DOUBLE_EQ(decoded_ik.timeout_s, ik.timeout_s);
}

TEST(RoboPlanWorkerProtocolTest, CancelWordMatchesOnlyTheCancelledRequestNumber) {
  // OD-603: a cancel names its request; a late cancel of an older request
  // never stops the one the worker is running now.
  CancelWord word{};
  EXPECT_FALSE(cancel_requested(word, 1U));  // nothing cancelled yet
  word.request = 7U;
  word.cancelled = 6U;  // arrived after request 6 had already been answered
  EXPECT_EQ(sent_request(word), 7U);
  EXPECT_FALSE(cancel_requested(word, sent_request(word)));
  word.cancelled = 7U;
  EXPECT_TRUE(cancel_requested(word, sent_request(word)));
  word.request = 8U;  // the next request: request 7's cancel stays in the word
  EXPECT_FALSE(cancel_requested(word, sent_request(word)));
}

TEST(RoboPlanWorkerProtocolTest, PlanAndIkRequestsCarryTheOtherComponentsCoordinates) {
  const RoboPlanOtherCoordinatesDTO other{{"peer_joint1", "peer_joint2", "finger"},
                                          {-1.75, 0.61, 0.004}};
  auto input = candidate_request();
  EXPECT_EQ(decode_candidate_request(encode_candidate_request(input)).other_coordinates,
            RoboPlanOtherCoordinatesDTO{});
  input.other_coordinates = other;
  EXPECT_EQ(decode_candidate_request(encode_candidate_request(input)).other_coordinates,
            other);

  WorkerIkRequestDTO ik{{{0.4, 0.5, 0.6}, {0.1, 0.2, 0.3, 0.9}},
                        binding().permitted_frames[0],
                        binding().permitted_frames[1],
                        state(),
                        2.75};
  EXPECT_EQ(decode_ik_request(encode_ik_request(ik)).other_coordinates,
            RoboPlanOtherCoordinatesDTO{});
  ik.other_coordinates = other;
  EXPECT_EQ(decode_ik_request(encode_ik_request(ik)).other_coordinates, other);

  // Names and positions are one list.
  input.other_coordinates.positions.pop_back();
  EXPECT_ANY_THROW(static_cast<void>(encode_candidate_request(input)));
  ik.other_coordinates.joint_names.pop_back();
  EXPECT_ANY_THROW(static_cast<void>(encode_ik_request(ik)));
}

TEST(RoboPlanWorkerProtocolTest, CandidateRequestCarriesPerPairClearanceMargins) {
  auto input = candidate_request();
  input.collision_pair_margins = {
      RoboPlanPairMarginDTO{"link4", "scene-wall-shape-0", 0.003},
      RoboPlanPairMarginDTO{"link6", "scene-wall-shape-0", 0.0015}};
  const auto bytes = encode_candidate_request(input);
  const auto decoded = decode_candidate_request(bytes);
  EXPECT_EQ(decoded.collision_pair_margins, input.collision_pair_margins);
  EXPECT_EQ(encode_candidate_request(decoded), bytes);
  EXPECT_TRUE(decode_candidate_request(encode_candidate_request(candidate_request()))
                  .collision_pair_margins.empty());

  for (const auto &invalid :
       {RoboPlanPairMarginDTO{"link6", "link4", 0.003},
        RoboPlanPairMarginDTO{"link4", "link4", 0.003},
        RoboPlanPairMarginDTO{"", "link4", 0.003},
        RoboPlanPairMarginDTO{"link4", "link6", -0.001},
        RoboPlanPairMarginDTO{"link4", "link6",
                              std::numeric_limits<double>::quiet_NaN()}}) {
    auto malformed = candidate_request();
    malformed.collision_pair_margins = {invalid};
    EXPECT_THROW(static_cast<void>(decode_candidate_request(
                     encode_candidate_request(malformed))),
                 std::invalid_argument);
  }
}

TEST(RoboPlanWorkerProtocolTest, PlanAndIkRequestsCarryContactAllowedPairs) {
  const std::vector<std::pair<std::string, std::string>> pairs{
      {"finger", "scene-probe-shape-0"}, {"palm", "scene-probe-shape-0"}};
  auto input = candidate_request();
  input.contact_allowed_pairs = pairs;
  const auto bytes = encode_candidate_request(input);
  const auto decoded = decode_candidate_request(bytes);
  EXPECT_EQ(decoded.contact_allowed_pairs, pairs);
  EXPECT_EQ(encode_candidate_request(decoded), bytes);
  EXPECT_TRUE(decode_candidate_request(encode_candidate_request(candidate_request()))
                  .contact_allowed_pairs.empty());

  WorkerIkRequestDTO ik{{{0.4, 0.5, 0.6}, {0.1, 0.2, 0.3, 0.9}},
                        binding().permitted_frames[0],
                        binding().permitted_frames[1],
                        state(),
                        2.75,
                        pairs};
  EXPECT_EQ(decode_ik_request(encode_ik_request(ik)).contact_allowed_pairs,
            pairs);

  for (const auto &invalid : {std::pair<std::string, std::string>{"palm", "finger"},
                              std::pair<std::string, std::string>{"palm", "palm"},
                              std::pair<std::string, std::string>{"", "palm"}}) {
    auto malformed = candidate_request();
    malformed.contact_allowed_pairs = {invalid};
    EXPECT_THROW(static_cast<void>(decode_candidate_request(
                     encode_candidate_request(malformed))),
                 std::invalid_argument);
    ik.contact_allowed_pairs = {invalid};
    EXPECT_THROW(static_cast<void>(decode_ik_request(encode_ik_request(ik))),
                 std::invalid_argument);
  }
}

TEST(RoboPlanWorkerProtocolTest, DiagnosticV13RoundTripsQualifiedTargetAndDeadline) {
  auto input = candidate_request();
  input.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  input.diagnostic_qualified_target = state();
  input.diagnostic_deadline_ns = 123456789;
  auto decoded = decode_candidate_request(encode_candidate_request(input));
  EXPECT_EQ(decoded.collision_mode, input.collision_mode);
  EXPECT_EQ(decoded.diagnostic_qualified_target, input.diagnostic_qualified_target);
  EXPECT_EQ(decoded.diagnostic_deadline_ns, input.diagnostic_deadline_ns);

  WorkerIkRequestDTO ik{{{0.4, 0.5, 0.6}, {0.0, 0.0, 0.0, 1.0}},
                        binding().permitted_frames[0], binding().permitted_frames[1],
                        state(), 2.0, {}};
  ik.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  ik.diagnostic_deadline_ns = 123456789;
  ik.diagnostic_tolerances = TolerancesDTO{0.01, 0.02, 0.03};
  const auto solved = decode_ik_request(encode_ik_request(ik));
  EXPECT_EQ(solved.collision_mode, ik.collision_mode);
  EXPECT_EQ(solved.diagnostic_deadline_ns, ik.diagnostic_deadline_ns);
  ASSERT_TRUE(solved.diagnostic_tolerances);
  EXPECT_DOUBLE_EQ(solved.diagnostic_tolerances->translation_tol_m, 0.02);

  const ErrorDTO failure = manyforge::core::MakeError(
      "planning_failed", manyforge::core::ErrorReason::native_rrt_failed);
  std::optional<ControlledStateDTO> target;
  const auto result = decode_trajectory_result(
      encode_trajectory_result(Result<TrajectoryDTO>::Err(failure), state()), &target);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().details, failure.details);
  ASSERT_TRUE(target);
  EXPECT_EQ(*target, state());
  input.diagnostic_deadline_ns = -1;
  EXPECT_THROW(static_cast<void>(encode_candidate_request(input)), std::invalid_argument);
}

TEST(RoboPlanWorkerProtocolTest, CartesianDiagnosticNeedsDeadlineButNoJointTarget) {
  auto request = candidate_request();
  request.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  request.diagnostic_deadline_ns = 123456789;
  request.diagnostic_qualified_target.reset();
  const auto decoded = decode_candidate_request(encode_candidate_request(request));
  EXPECT_EQ(decoded.motion, request.motion);
  EXPECT_EQ(decoded.diagnostic_deadline_ns, request.diagnostic_deadline_ns);
  EXPECT_FALSE(decoded.diagnostic_qualified_target);
  request.motion = ResolvedJointGoalDTO{request.resources, {"joint_a", "joint_b"}, {0.1, 0.2}};
  EXPECT_ANY_THROW(encode_candidate_request(request));
  request.diagnostic_deadline_ns.reset();
  EXPECT_ANY_THROW(encode_candidate_request(request));
}

TEST(RoboPlanWorkerProtocolTest, PoseGoalRoundTripsItsMotionTypeAndLineSettings) {
  auto request = candidate_request();
  const Pose3DTO goal{{0.2, 0.3, 0.4}, {0.0, 0.0, 0.5, 0.5}};
  request.motion = PoseGoalDTO{goal};
  EXPECT_EQ(decode_candidate_request(encode_candidate_request(request)).motion,
            request.motion);
  LinearPoseMotionDTO linear;
  linear.max_translation_step_m = 0.004;
  linear.max_rotation_step_rad = 0.03;
  linear.max_angular_speed_rad_s = 0.4;
  linear.max_linear_acceleration_mps2 = 0.3;
  linear.max_angular_acceleration_rad_s2 = 1.5;
  for (const auto mode : {std::optional<CartesianSpeedModeDTO>{},
                          std::optional{CartesianSpeedModeDTO::kTimeOptimal}}) {
    linear.speed_mode = mode;
    request.motion = PoseGoalDTO{goal, linear};
    const auto decoded = decode_candidate_request(encode_candidate_request(request));
    EXPECT_EQ(decoded.motion, request.motion);
    ASSERT_TRUE(std::get<PoseGoalDTO>(decoded.motion).linear.has_value());
  }
  // A linear pose goal is planned as a Cartesian path: its diagnostic plan
  // needs no qualified joint target.
  request.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  request.diagnostic_deadline_ns = 123456789;
  request.diagnostic_qualified_target.reset();
  EXPECT_EQ(decode_candidate_request(encode_candidate_request(request)).motion,
            request.motion);
  request.motion = PoseGoalDTO{goal};
  EXPECT_ANY_THROW(encode_candidate_request(request));
}

TEST(RoboPlanWorkerProtocolTest,
     MovingReplacementRoundTripsWithoutChangingOrdinaryPayloadPrefix) {
  auto input = candidate_request();
  const auto ordinary_bytes = encode_candidate_request(input);
  EXPECT_FALSE(decode_candidate_request(ordinary_bytes).moving_replacement);
  auto suffix_seed = state();
  suffix_seed.positions = {AngularPositionDTO{0.8}, LinearPositionDTO{0.03}};
  suffix_seed.velocities.reset();
  input.moving_replacement = MovingReplacementInputDTO{
      ControllerGoalId{OperationNumber(901U), 1U, 17U},
      ExecutionBindingEpoch(23U),
      2.75,
      TrajectoryDTO{binding().resources,
                    binding().compiled_joint_names,
                    {{0.0, {0.25, 0.012}, {0.5, 0.02}, {0.2, -0.03}},
                     {0.375, {0.45, 0.02}, {0.4, 0.015}, {-0.1, 0.02}}}},
      3.125,
      suffix_seed,
      ResolvedCellFrameDTO{CellId("cell-a"), "source-base"},
      ResolvedComponentModelFrameDTO{
          binding().controllable_component_id, binding().model_instance_id,
          FrameRoleId("source-tcp"), "source-tcp", binding().model_revision},
      SpeedProfileDTO{0.9, 0.8, 0.25},
      {ResolvedResourceDynamicsLimitDTO{binding().resources[0],
                                        binding().compiled_joint_names[0],
                                        JointDynamicsLimitDTO{2.0, 3.0, 4.0}}},
      1.75};

  const auto moving_bytes = encode_candidate_request(input);
  EXPECT_EQ(moving_bytes.substr(0U, ordinary_bytes.size()), ordinary_bytes);
  const auto decoded = decode_candidate_request(moving_bytes);
  ASSERT_TRUE(decoded.moving_replacement);
  const auto &actual = *decoded.moving_replacement;
  const auto &expected = *input.moving_replacement;
  EXPECT_EQ(actual.source_goal, expected.source_goal);
  EXPECT_EQ(actual.source_binding_epoch, expected.source_binding_epoch);
  EXPECT_DOUBLE_EQ(actual.source_cursor_s, expected.source_cursor_s);
  EXPECT_EQ(encode_trajectory_result(
                Result<TrajectoryDTO>::Ok(actual.source_prefix_trajectory)),
            encode_trajectory_result(
                Result<TrajectoryDTO>::Ok(expected.source_prefix_trajectory)));
  EXPECT_DOUBLE_EQ(actual.divergence_cursor_s, expected.divergence_cursor_s);
  EXPECT_EQ(actual.suffix_start_state, expected.suffix_start_state);
  EXPECT_EQ(decoded.start_state, input.start_state);
  EXPECT_NE(actual.suffix_start_state, decoded.start_state);
  EXPECT_EQ(actual.source_base_frame, expected.source_base_frame);
  EXPECT_EQ(actual.source_tcp_frame, expected.source_tcp_frame);
  EXPECT_EQ(actual.source_speed_profile, expected.source_speed_profile);
  EXPECT_EQ(actual.source_per_resource_dynamics_limits,
            expected.source_per_resource_dynamics_limits);
  EXPECT_DOUBLE_EQ(actual.remaining_preparation_budget_s,
                   expected.remaining_preparation_budget_s);
  EXPECT_FALSE(actual.remaining_planning_budget_s);
  EXPECT_EQ(encode_candidate_request(decoded), moving_bytes);
  input.moving_replacement->remaining_planning_budget_s = 0.125;
  const auto capped_bytes = encode_candidate_request(input);
  EXPECT_EQ(capped_bytes.substr(0U, moving_bytes.size()), moving_bytes);
  std::optional<std::int64_t> deadline = 99;
  const auto capped = decode_candidate_request(capped_bytes, &deadline);
  EXPECT_FALSE(deadline);
  ASSERT_TRUE(capped.moving_replacement->remaining_planning_budget_s);
  EXPECT_DOUBLE_EQ(*capped.moving_replacement->remaining_planning_budget_s, 0.125);
  EXPECT_EQ(encode_candidate_request(capped), capped_bytes);
  const auto timed_bytes = encode_candidate_request(input, 9'876'543'210);
  const auto timed = decode_candidate_request(timed_bytes, &deadline);
  ASSERT_TRUE(deadline);
  EXPECT_EQ(*deadline, 9'876'543'210);
  EXPECT_DOUBLE_EQ(*timed.moving_replacement->remaining_planning_budget_s, 0.125);
  EXPECT_EQ(encode_candidate_request(timed, deadline), timed_bytes);
  auto truncated = timed_bytes;
  truncated.pop_back();
  EXPECT_THROW(static_cast<void>(decode_candidate_request(truncated)), std::invalid_argument);
  auto absent_extension = capped_bytes;
  absent_extension[moving_bytes.size()] = '\0';
  EXPECT_THROW(static_cast<void>(decode_candidate_request(absent_extension)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(encode_candidate_request(input, -1)), std::invalid_argument);
  input.moving_replacement->remaining_planning_budget_s.reset();
  EXPECT_EQ(encode_candidate_request(input), moving_bytes);
  EXPECT_THROW(static_cast<void>(encode_candidate_request(input, 1)), std::invalid_argument);
  input.blend = BlendInputDTO{};
  EXPECT_THROW(static_cast<void>(encode_candidate_request(input)), std::invalid_argument);
  input.blend.reset();
  input.moving_replacement.reset();
  EXPECT_EQ(encode_candidate_request(input), ordinary_bytes);

  auto malformed = moving_bytes;
  malformed[ordinary_bytes.size()] = static_cast<char>(0xff);
  EXPECT_THROW(static_cast<void>(decode_candidate_request(malformed)),
               std::invalid_argument);
  malformed = moving_bytes;
  malformed.pop_back();
  EXPECT_THROW(static_cast<void>(decode_candidate_request(malformed)),
               std::invalid_argument);
  malformed = moving_bytes;
  malformed.push_back('\0');
  EXPECT_THROW(static_cast<void>(decode_candidate_request(malformed)),
               std::invalid_argument);
}

TEST(RoboPlanWorkerProtocolTest, BlendRequestCarriesBothPathsAndKeepsOrdinaryPayload) {
  // v19 added the blend request, v20 the cancel word, v23 the blend split.
  // v25: the split carries B's share of the limits at each corner knot.
  EXPECT_EQ(kProtocolVersion, 25U);
  auto input = candidate_request();
  const auto ordinary = encode_candidate_request(input);
  const TrajectoryDTO active{
      input.resources, binding().compiled_joint_names,
      {{0.0, {0.0, 0.1}, {0.0, 0.0}, {0.0, 0.0}},
       {1.0, {0.2, 0.3}, {0.0, 0.0}, {0.0, 0.0}}}};
  auto successor = active;
  successor.waypoints.front().positions_rad = {0.2, 0.3};
  successor.waypoints.back().positions_rad = {0.5, 0.6};
  input.blend = BlendInputDTO{active, successor, 0.03, SpeedProfileDTO{0.9, 0.8, 0.25},
                             input.dynamics_limits, 0.5};

  const auto bytes = encode_candidate_request(input);
  EXPECT_EQ(bytes.substr(0U, ordinary.size()), ordinary);
  const auto decoded = decode_candidate_request(bytes);
  ASSERT_TRUE(decoded.blend);
  EXPECT_FALSE(decoded.moving_replacement);
  EXPECT_EQ(decoded.blend->active.waypoints.front().positions_rad, (std::vector<double>{0.0, 0.1}));
  EXPECT_EQ(decoded.blend->successor.waypoints.back().positions_rad, (std::vector<double>{0.5, 0.6}));
  EXPECT_DOUBLE_EQ(decoded.blend->blend_zone_m, 0.03);
  EXPECT_EQ(decoded.blend->source_speed_profile, input.blend->source_speed_profile);
  EXPECT_EQ(decoded.blend->source_per_resource_dynamics_limits, input.dynamics_limits);
  EXPECT_DOUBLE_EQ(decoded.blend->minimum_cut_s, 0.5);
  EXPECT_EQ(encode_candidate_request(decoded), bytes);

  auto truncated = bytes;
  truncated.pop_back();
  EXPECT_THROW(static_cast<void>(decode_candidate_request(truncated)), std::invalid_argument);
  EXPECT_FALSE(decode_candidate_request(ordinary).blend);
  input.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  input.diagnostic_deadline_ns = 123456789;
  EXPECT_THROW(static_cast<void>(encode_candidate_request(input)), std::invalid_argument);
}

TEST(RoboPlanWorkerProtocolTest, BlendSplitOnlyAccompaniesSuccessfulJoinedResults) {
  const TrajectoryDTO trajectory{
      binding().resources, binding().compiled_joint_names,
      {{0.0, {0.0, 0.1}, {0.0, 0.0}, {0.0, 0.0}},
       {1.0, {0.2, 0.3}, {0.0, 0.0}, {0.0, 0.0}}}};
  const auto success = Result<TrajectoryDTO>::Ok(trajectory);
  const auto ordinary = encode_trajectory_result(success);
  const auto joined = encode_trajectory_result(success, std::nullopt, BlendSplitDTO{0.75, 1.0, {0.0, 0.25, 1.0}});
  EXPECT_EQ(joined.substr(0U, ordinary.size()), ordinary);

  std::optional<BlendSplitDTO> cut;
  std::optional<ControlledStateDTO> target = state();
  const auto decoded = decode_trajectory_result(joined, &target, &cut);
  ASSERT_TRUE(decoded.ok());
  ASSERT_TRUE(cut);
  EXPECT_DOUBLE_EQ(cut->cut_s, 0.75);
  EXPECT_DOUBLE_EQ(cut->rejoin_s, 1.0);
  EXPECT_EQ(cut->b_share, (std::vector<double>{0.0, 0.25, 1.0}));
  EXPECT_FALSE(target);
  EXPECT_EQ(encode_trajectory_result(decoded, target, cut), joined);
  EXPECT_TRUE(decode_trajectory_result(ordinary, &target, &cut).ok());
  EXPECT_FALSE(cut);

  const auto diagnostic = encode_trajectory_result(success, state());
  EXPECT_TRUE(decode_trajectory_result(diagnostic, &target, &cut).ok());
  EXPECT_EQ(target, state());
  EXPECT_FALSE(cut);
  EXPECT_THROW(static_cast<void>(encode_trajectory_result(success, state(), BlendSplitDTO{0.75, 0.9, {0.0, 1.0}})),
               std::invalid_argument);
  for (const double invalid : {0.0, -0.5, std::numeric_limits<double>::infinity(),
                               std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_THROW(static_cast<void>(encode_trajectory_result(
                     success, std::nullopt, BlendSplitDTO{invalid, 0.9, {0.0, 1.0}})),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(encode_trajectory_result(
                     success, std::nullopt, BlendSplitDTO{0.75, invalid, {0.0, 1.0}})),
                 std::invalid_argument);
  }
  // The shares rise from A's limits to B's, one per knot.
  for (const auto& shares : std::vector<std::vector<double>>{
           {}, {1.0}, {0.0, 0.5}, {0.5, 0.25, 1.0}, {-0.1, 1.0}, {0.0, 1.1, 1.0},
           {std::numeric_limits<double>::quiet_NaN(), 1.0}}) {
    EXPECT_THROW(static_cast<void>(encode_trajectory_result(
                     success, std::nullopt, BlendSplitDTO{0.75, 0.9, shares})),
                 std::invalid_argument);
  }

  auto malformed = joined;
  malformed.replace(ordinary.size(), joined.size() - ordinary.size(),
                    joined.size() - ordinary.size(), '\0');
  EXPECT_THROW(static_cast<void>(decode_trajectory_result(malformed, &target, &cut)),
               std::invalid_argument);

  const auto refusal = Result<TrajectoryDTO>::Err(MakeError("planning_failed", ErrorReason::native_rrt_failed));
  EXPECT_THROW(static_cast<void>(encode_trajectory_result(refusal, std::nullopt, BlendSplitDTO{0.75, 0.9, {0.0, 1.0}})),
               std::invalid_argument);
  ASSERT_FALSE(decode_trajectory_result(encode_trajectory_result(refusal), &target, &cut).ok());
  EXPECT_FALSE(cut);
}

TEST(RoboPlanWorkerProtocolTest,
     ResultPayloadsPreservePortableSuccessAndClosedErrors) {
  TrajectoryDTO trajectory{
      binding().resources,
      binding().compiled_joint_names,
      {TrajectoryWaypointDTO{0.0, {0.0, 0.1}, {0.0, 0.0}, {0.0, 0.0}},
       TrajectoryWaypointDTO{1.0, {0.2, 0.3}, {0.0, 0.0}, {0.0, 0.0}}},
      TrajectoryRuntimeScaleBoundsDTO{2.0, 8.0, 1.5, 2.5}};
  trajectory.cartesian_waypoint_times_s = {0.0, 0.5, 1.0};
  trajectory.cartesian_fidelity_metrics = CartesianFidelityMetricsDTO{
      0.005, 0.01, 0.001, 0.002, 0.0005, 0.001,
      0.0015, 0.003};
  const auto decoded_success = decode_trajectory_result(
      encode_trajectory_result(Result<TrajectoryDTO>::Ok(trajectory)));
  ASSERT_TRUE(decoded_success.ok());
  EXPECT_EQ(decoded_success.value().resources, trajectory.resources);
  EXPECT_EQ(decoded_success.value().joint_names, trajectory.joint_names);
  EXPECT_EQ(decoded_success.value().cartesian_waypoint_times_s,
            trajectory.cartesian_waypoint_times_s);
  EXPECT_EQ(decoded_success.value().cartesian_fidelity_metrics,
            trajectory.cartesian_fidelity_metrics);
  ASSERT_EQ(decoded_success.value().waypoints.size(), 2U);
  ASSERT_TRUE(decoded_success.value().runtime_scale_bounds);
  EXPECT_EQ(decoded_success.value().runtime_scale_bounds->max_rate_per_s, 2.0);
  EXPECT_EQ(decoded_success.value().runtime_scale_bounds->max_stop_path_rate, 1.5);
  EXPECT_EQ(decoded_success.value().runtime_scale_bounds->nominal_time_multiplier, 2.5);
  trajectory.runtime_scale_bounds->nominal_time_multiplier.reset();
  const auto legacy = decode_trajectory_result(
      encode_trajectory_result(Result<TrajectoryDTO>::Ok(trajectory)));
  ASSERT_TRUE(legacy.ok());
  EXPECT_FALSE(legacy.value().runtime_scale_bounds->nominal_time_multiplier);
  EXPECT_EQ(
      decoded_success.value().runtime_scale_bounds->max_rate_change_per_s2,
      8.0);
  EXPECT_EQ(decoded_success.value().waypoints[1].positions_rad,
            trajectory.waypoints[1].positions_rad);

  link::ErrorDetailsPlanningFailureT details;
  details.failure_stage = "planning";
  details.mesh = "mesh-a";
  const auto error = MakeError("planning_failed",
                               ErrorReason::scene_mesh_unavailable,
                               std::move(details));
  const auto decoded_error = decode_trajectory_result(
      encode_trajectory_result(Result<TrajectoryDTO>::Err(error)));
  ASSERT_FALSE(decoded_error.ok());
  EXPECT_EQ(decoded_error.error().code, error.code);
  ASSERT_TRUE(decoded_error.error().reason.has_value());
  EXPECT_EQ(*decoded_error.error().reason, ErrorReason::scene_mesh_unavailable);
  const auto *decoded_details =
      DetailsOf<link::ErrorDetailsPlanningFailureT>(decoded_error.error());
  ASSERT_NE(decoded_details, nullptr);
  EXPECT_EQ(decoded_details->failure_stage, "planning");
  EXPECT_EQ(decoded_details->mesh, "mesh-a");
  // The framing names the worker as the producer when the error has none.
  EXPECT_EQ(decoded_error.error().producer, "candidate_worker");

  const auto decoded_ik = decode_ik_result(
      encode_ik_result(Result<std::vector<double>>::Ok(
          std::vector<double>{0.1, 0.2})));
  ASSERT_TRUE(decoded_ik.ok());
  EXPECT_EQ(decoded_ik.value(), (std::vector<double>{0.1, 0.2}));
  const auto protocol = decode_protocol_error(encode_protocol_error(
      ProtocolErrorDTO{ProtocolErrorKind::kSceneMeshUnavailable, "mesh-a",
                       MakeError("planning_failed",
                                 ErrorReason::scene_mesh_unavailable)}));
  EXPECT_EQ(protocol.kind, ProtocolErrorKind::kSceneMeshUnavailable);
  EXPECT_EQ(protocol.mesh, "mesh-a");
  EXPECT_EQ(protocol.error.code, "planning_failed");
  ASSERT_TRUE(protocol.error.reason.has_value());
  EXPECT_EQ(*protocol.error.reason, ErrorReason::scene_mesh_unavailable);
  EXPECT_EQ(protocol.error.producer, "candidate_worker");
}

TEST(RoboPlanWorkerProtocolTest,
     TruncatedTrailingAndInvalidTaggedPayloadsFailClosed) {
  auto encoded = encode_candidate_request(candidate_request());
  encoded.resize(encoded.size() / 2U);
  EXPECT_THROW(static_cast<void>(decode_candidate_request(encoded)),
               std::invalid_argument);

  encoded = encode_candidate_request(candidate_request());
  encoded.push_back('\0');
  EXPECT_THROW(static_cast<void>(decode_candidate_request(encoded)),
               std::invalid_argument);

  const std::string invalid_boolean(1U, static_cast<char>(2));
  EXPECT_THROW(static_cast<void>(decode_trajectory_result(invalid_boolean)),
               std::invalid_argument);
}

// v22 (OD-649): a Plan or IK frame's map generation and carried offer come
// first; the request's own bytes follow unchanged.
TEST(RoboPlanWorkerProtocolTest, V22RequestMapGenerationPrefixesARequest) {
  const std::string request = "request bytes";
  const auto payload = encode_request_map({7U, 12U}) + request;
  std::string_view rest;
  const auto decoded = decode_request_map(payload, &rest);
  EXPECT_EQ(decoded.generation, 7U);
  EXPECT_EQ(decoded.offer, 12U);
  EXPECT_EQ(rest, request);
  EXPECT_EQ(encode_request_map({}).size(), kRequestMapBytes);
  EXPECT_THROW(static_cast<void>(decode_request_map(
                   encode_request_map({1U, 0U}).substr(0U, kRequestMapBytes - 1U), &rest)),
               std::invalid_argument);
}

// v21 (OD-649): the occupancy map channel datagrams, the model's map body,
// the initialization's map flag, and the map revision a plan or IK reports.
TEST(RoboPlanWorkerProtocolTest,
     V21OccupancyMapChannelModelBodyAndResultRevisionsRoundTrip) {
  const auto present_bytes = encode_occupancy_map_message({41U, true, 3U});
  EXPECT_EQ(present_bytes.size(), kOccupancyMapMessageBytes);
  const auto present = decode_occupancy_map_message(present_bytes);
  EXPECT_EQ(present.offer, 41U);
  EXPECT_TRUE(present.present);
  EXPECT_EQ(present.generation, 3U);
  const auto removal =
      decode_occupancy_map_message(encode_occupancy_map_message({42U, false}));
  EXPECT_EQ(removal.offer, 42U);
  EXPECT_FALSE(removal.present);
  EXPECT_THROW(static_cast<void>(encode_occupancy_map_message({0U, true})),
               std::invalid_argument);
  auto trailing = present_bytes;
  trailing.push_back('\0');
  EXPECT_THROW(static_cast<void>(decode_occupancy_map_message(trailing)),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(decode_occupancy_map_message(
                   present_bytes.substr(0U, present_bytes.size() - 1U))),
               std::invalid_argument);

  const auto acknowledgement = encode_occupancy_map_acknowledgement(41U);
  EXPECT_EQ(acknowledgement.size(), kOccupancyMapAcknowledgementBytes);
  EXPECT_EQ(decode_occupancy_map_acknowledgement(acknowledgement), 41U);
  EXPECT_THROW(static_cast<void>(encode_occupancy_map_acknowledgement(0U)),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(decode_occupancy_map_acknowledgement(
                   acknowledgement + std::string(1U, '\0'))),
               std::invalid_argument);

  WorkerInitializationDTO initialization{
      RoboPlanWorkerModelDTO{"scene-a", "/retained/model.urdf",
                             "/retained/model.srdf", {"/retained"}, {}, {}, {}},
      binding(), RoboPlanCandidateComputerConfig{}};
  auto decoded = decode_initialization(encode_initialization(initialization));
  EXPECT_FALSE(decoded.occupancy_map_follows);
  EXPECT_FALSE(decoded.model.occupancy_map);
  initialization.occupancy_map_follows = true;
  initialization.model.occupancy_map = RoboPlanWorkerOccupancyMapDTO{
      "manyforge_scene_6d6170_geometry_0", "cell_root",
      {{0.5, -0.25, 0.125}, {0.0, 0.0, 0.0, 1.0}}};
  decoded = decode_initialization(encode_initialization(initialization));
  EXPECT_TRUE(decoded.occupancy_map_follows);
  ASSERT_TRUE(decoded.model.occupancy_map);
  EXPECT_EQ(decoded.model.occupancy_map->native_geometry_name,
            "manyforge_scene_6d6170_geometry_0");
  EXPECT_EQ(decoded.model.occupancy_map->compiled_parent_frame, "cell_root");
  EXPECT_EQ(decoded.model.occupancy_map->pose_in_parent.position_m.y_m, -0.25);
  initialization.model.occupancy_map->compiled_parent_frame.clear();
  EXPECT_THROW(static_cast<void>(decode_initialization(
                   encode_initialization(initialization))),
               std::invalid_argument);

  const TrajectoryDTO trajectory{
      binding().resources, binding().compiled_joint_names,
      {{0.0, {0.0, 0.1}, {0.0, 0.0}, {0.0, 0.0}},
       {1.0, {0.2, 0.3}, {0.0, 0.0}, {0.0, 0.0}}}};
  const auto success = Result<TrajectoryDTO>::Ok(trajectory);
  std::optional<std::uint64_t> revision = 99U;
  ASSERT_TRUE(decode_trajectory_result(encode_trajectory_result(success), nullptr,
                                       nullptr, &revision)
                  .ok());
  EXPECT_FALSE(revision);
  std::optional<BlendSplitDTO> cut;
  ASSERT_TRUE(decode_trajectory_result(
                  encode_trajectory_result(success, std::nullopt, BlendSplitDTO{0.75, 1.0, {0.0, 0.25, 1.0}}, 7U),
                  nullptr, &cut, &revision)
                  .ok());
  EXPECT_EQ(revision, std::optional<std::uint64_t>(7U));
  ASSERT_TRUE(cut);
  EXPECT_EQ(cut->cut_s, 0.75);
  EXPECT_EQ(cut->b_share, (std::vector<double>{0.0, 0.25, 1.0}));
  const auto refusal = Result<TrajectoryDTO>::Err(
      MakeError("planning_failed", ErrorReason::native_goal_state_collision));
  ASSERT_FALSE(decode_trajectory_result(
                   encode_trajectory_result(refusal, std::nullopt, std::nullopt, 8U),
                   nullptr, nullptr, &revision)
                   .ok());
  EXPECT_EQ(revision, std::optional<std::uint64_t>(8U));

  const auto solved = Result<std::vector<double>>::Ok({0.1, 0.2});
  revision = 99U;
  ASSERT_TRUE(decode_ik_result(encode_ik_result(solved), &revision).ok());
  EXPECT_FALSE(revision);
  const auto ik = decode_ik_result(encode_ik_result(solved, 9U), &revision);
  ASSERT_TRUE(ik.ok());
  EXPECT_EQ(ik.value(), std::vector<double>({0.1, 0.2}));
  EXPECT_EQ(revision, std::optional<std::uint64_t>(9U));
  const auto unsolved = Result<std::vector<double>>::Err(
      MakeError("ik_failed", ErrorReason::native_goal_state_collision));
  ASSERT_FALSE(decode_ik_result(encode_ik_result(unsolved, 10U), &revision).ok());
  EXPECT_EQ(revision, std::optional<std::uint64_t>(10U));
}

}  // namespace
}  // namespace manyforge::roboplan_backend::worker_protocol
