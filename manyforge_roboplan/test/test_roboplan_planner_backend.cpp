#include <gtest/gtest.h>

#include <manyforge_core/testing/addressed_request_fixtures.hpp>
#include <manyforge_core/collision/collision_world_snapshot_builder.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <manyforge_roboplan/roboplan_planner_backend.hpp>

#include "fake_host_error_history.hpp"
#include "roboplan_planner_backend_test_access.hpp"

#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

using namespace manyforge::core;

[[nodiscard]] RoboPlanCandidateBindingDTO candidate_binding() {
  const auto resolved = testing::make_test_execution_binding();
  return RoboPlanCandidateBindingDTO{
      resolved.controllable_component_id,
      resolved.command_target_id,
      resolved.model_group_binding.model_instance_id,
      resolved.model_group_binding.model_revision,
      resolved.model_group_binding.compiled_group_name,
      resolved.resources,
      resolved.model_group_binding.compiled_joint_names,
      {resolved.base_frame, resolved.tcp_frame}};
}

[[nodiscard]] ResolvedJointGoalDTO joint_goal(
    const RoboPlanCandidateBindingDTO& binding) {
  return ResolvedJointGoalDTO{binding.resources,
                              binding.compiled_joint_names,
                              {0.25, -0.5}};
}

[[nodiscard]] TrajectoryDTO trajectory(
    const RoboPlanCandidateBindingDTO& binding) {
  return TrajectoryDTO{
      binding.resources,
      binding.compiled_joint_names,
      {TrajectoryWaypointDTO{0.0, {0.0, 0.0}, {0.0, 0.0}, {0.0, 0.0}},
       TrajectoryWaypointDTO{1.0, {0.25, -0.5}, {0.0, 0.0},
                             {0.0, 0.0}}}};
}

class RecordingCandidateClient final : public IRoboPlanCandidateClient {
 public:
  explicit RecordingCandidateClient(RoboPlanCandidateBindingDTO binding)
      : binding_(std::move(binding)), next_trajectory_(trajectory(binding_)) {}

  [[nodiscard]] const RoboPlanCandidateBindingDTO& binding()
      const noexcept override {
    return binding_;
  }

  [[nodiscard]] Result<TrajectoryDTO> compute(
      const RoboPlanCandidateRequestDTO& request, std::stop_token stop) override {
    ++compute_calls;
    last_stop = std::move(stop);
    last_request = request;
    if (compute_error.has_value()) {
      return Result<TrajectoryDTO>::Err(*compute_error);
    }
    return Result<TrajectoryDTO>::Ok(next_trajectory_);
  }

  [[nodiscard]] Result<std::vector<double>> solve_ik(
      const Pose3DTO& goal, const ResolvedFrameDTO& base_frame,
      const ResolvedFrameDTO& tcp_frame,
      const ControlledStateDTO& seed_state,
      double timeout_s, std::stop_token stop,
      std::optional<std::uint64_t>* occupancy_map_revision = nullptr) override {
    if (occupancy_map_revision) occupancy_map_revision->reset();
    ++ik_calls;
    last_stop = std::move(stop);
    last_goal = goal;
    last_base_frame = base_frame;
    last_tcp_frame = tcp_frame;
    last_seed = seed_state;
    last_timeout_s = timeout_s;
    if (ik_error.has_value()) {
      return Result<std::vector<double>>::Err(*ik_error);
    }
    return Result<std::vector<double>>::Ok(ik_solution);
  }

  [[nodiscard]] bool requires_retained_projection() const noexcept override {
    return require_projection;
  }

  [[nodiscard]] Result<void> select_retained_projection(
      const RoboPlanCandidateProjectionDTO &selected) override {
    projection_history.push_back(selected);
    return Result<void>::Ok();
  }

  // The backend calls this with its projection lock free: a probe thread's
  // non-blocking try_lock takes it.
  std::uint64_t before_request() override {
    ++before_request_calls;
    before_request_compute_calls = compute_calls;
    // A Load binds another map after this preparation, before admission.
    if (bind_after_preparation) {
      bind_after_preparation = false;
      ++installed_generation;
      return installed_generation - 1U;
    }
    if (!backend) return installed_generation;
    lock_free_before_request = RoboPlanPlannerBackendTestAccess::projection_lock_free(*backend);
    return installed_generation;
  }

  [[nodiscard]] std::uint64_t installed_occupancy_map_generation() const noexcept override {
    return installed_generation;
  }

  [[nodiscard]] Result<void> replace_retained_model(
      const RoboPlanWorkerModelDTO &, std::shared_ptr<const void> &retired) override {
    retired = std::exchange(retired_offer, {});
    return Result<void>::Ok();
  }

  [[nodiscard]] OccupancyMapRestore restore_occupancy_map_offer() override {
    ++restore_calls;
    restore_before_request_calls = before_request_calls;
    restore_compute_calls = compute_calls;
    return std::exchange(restore_result, {});
  }

  bool require_projection{false};
  std::vector<RoboPlanCandidateProjectionDTO> projection_history;
  RoboPlanPlannerBackend* backend{};
  int before_request_calls{};
  int before_request_compute_calls{-1};
  bool lock_free_before_request{false};
  std::uint64_t installed_generation{0U};
  bool bind_after_preparation{false};
  int restore_calls{};
  int restore_before_request_calls{-1};
  int restore_compute_calls{-1};
  OccupancyMapRestore restore_result;
  std::shared_ptr<const void> retired_offer;  // Handed out by the next replacement.

  RoboPlanCandidateBindingDTO binding_;
  TrajectoryDTO next_trajectory_;
  std::vector<double> ik_solution{0.1, -0.2};
  std::optional<ErrorDTO> compute_error;
  std::optional<ErrorDTO> ik_error;
  std::optional<RoboPlanCandidateRequestDTO> last_request;
  std::optional<Pose3DTO> last_goal;
  std::optional<ResolvedFrameDTO> last_base_frame;
  std::optional<ResolvedFrameDTO> last_tcp_frame;
  std::optional<ControlledStateDTO> last_seed;
  double last_timeout_s{};
  int compute_calls{};
  int ik_calls{};
  std::optional<std::stop_token> last_stop;
};

struct BackendFixture final {
  RoboPlanCandidateBindingDTO binding{candidate_binding()};
  RecordingCandidateClient* client{};
  std::unique_ptr<RoboPlanPlannerBackend> backend;

  BackendFixture() {
    auto owned = std::make_unique<RecordingCandidateClient>(binding);
    client = owned.get();
    backend = std::make_unique<RoboPlanPlannerBackend>(
        testing::make_test_projection_binding(), binding, std::move(owned),
        RoboPlanPlannerBackendConfig{0.125});
  }
};

TEST(RoboPlanPlannerBackendTest,
     MapsTheExactAddressedRequestAndReturnsItsProjectionRevision) {
  BackendFixture fixture;
  auto request = testing::make_test_plan_request(
      "move:test", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  request.planning_attempt_index = 7U;

  const auto result = fixture.backend->plan(request, {});

  ASSERT_TRUE(result.trajectory.has_value());
  EXPECT_FALSE(result.error.has_value());
  EXPECT_EQ(result.projection_revision,
            request.projection_binding.projection_revision);
  EXPECT_EQ(result.trajectory->resources, fixture.binding.resources);
  ASSERT_TRUE(fixture.client->last_request.has_value());
  EXPECT_EQ(fixture.client->last_request->controllable_component_id,
            request.controllable_component_id);
  EXPECT_EQ(fixture.client->last_request->command_target_id,
            request.command_target_id);
  EXPECT_EQ(fixture.client->last_request->model_instance_id,
            fixture.binding.model_instance_id);
  EXPECT_EQ(fixture.client->last_request->resources, request.resources);
  EXPECT_EQ(fixture.client->last_request->start_state,
            request.start_state);
  EXPECT_EQ(fixture.client->last_request->motion, request.motion);
  EXPECT_EQ(fixture.client->last_request->planning_attempt_index, 7U);
  EXPECT_FALSE(fixture.client->last_request->moving_replacement);
}

TEST(RoboPlanPlannerBackendTest,
     MapsMovingSourceWithoutReplacingCapturedStartAndChargesSetupBudget) {
  BackendFixture fixture;
  auto request = testing::make_test_plan_request(
      "move:moving", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  auto suffix_seed = request.start_state;
  suffix_seed.positions[0] = AngularPositionDTO{0.5};
  request.moving_replacement = MovingReplacementInputDTO{
      ControllerGoalId{OperationNumber(901U), 1U, 13U},
      ExecutionBindingEpoch(7U),
      1.0,
      trajectory(fixture.binding),
      2.0,
      suffix_seed,
      request.base_frame,
      request.tcp_frame,
      SpeedProfileDTO{0.9, 0.8, 0.3},
      request.per_resource_dynamics_limits,
      3.0};

  const auto result = fixture.backend->plan(request, {});

  ASSERT_TRUE(result.trajectory);
  ASSERT_TRUE(fixture.client->last_request);
  ASSERT_TRUE(fixture.client->last_request->moving_replacement);
  const auto &actual = *fixture.client->last_request->moving_replacement;
  const auto &expected = *request.moving_replacement;
  EXPECT_EQ(fixture.client->last_request->start_state, request.start_state);
  EXPECT_EQ(actual.source_goal, expected.source_goal);
  EXPECT_EQ(actual.source_binding_epoch, expected.source_binding_epoch);
  EXPECT_EQ(actual.source_cursor_s, expected.source_cursor_s);
  EXPECT_EQ(actual.divergence_cursor_s, expected.divergence_cursor_s);
  EXPECT_EQ(actual.source_prefix_trajectory.resources,
            expected.source_prefix_trajectory.resources);
  EXPECT_EQ(actual.source_prefix_trajectory.joint_names,
            expected.source_prefix_trajectory.joint_names);
  ASSERT_EQ(actual.source_prefix_trajectory.waypoints.size(), 2U);
  EXPECT_EQ(actual.source_prefix_trajectory.waypoints[1].positions_rad,
            expected.source_prefix_trajectory.waypoints[1].positions_rad);
  EXPECT_EQ(actual.suffix_start_state, expected.suffix_start_state);
  EXPECT_EQ(actual.source_base_frame, expected.source_base_frame);
  EXPECT_EQ(actual.source_tcp_frame, expected.source_tcp_frame);
  EXPECT_EQ(actual.source_speed_profile, expected.source_speed_profile);
  EXPECT_EQ(actual.source_per_resource_dynamics_limits,
            expected.source_per_resource_dynamics_limits);
  EXPECT_GT(actual.remaining_preparation_budget_s, 0.0);
  EXPECT_LT(actual.remaining_preparation_budget_s, 3.0);
  EXPECT_FALSE(actual.remaining_planning_budget_s);

  request.moving_replacement->remaining_planning_budget_s = 0.5;
  ASSERT_TRUE(fixture.backend->plan(request, {}).trajectory);
  const auto& capped = *fixture.client->last_request->moving_replacement;
  ASSERT_TRUE(capped.remaining_planning_budget_s);
  EXPECT_GT(*capped.remaining_planning_budget_s, 0.0);
  EXPECT_LT(*capped.remaining_planning_budget_s, 0.5);
  // One setup interval is charged to both budgets, rather than starting P here.
  EXPECT_NEAR(3.0 - capped.remaining_preparation_budget_s,
              0.5 - *capped.remaining_planning_budget_s, 1e-12);
}

TEST(RoboPlanPlannerBackendTest,
     ProductRebindKeepsTheWorkerAndRejectsAStalePredecessor) {
  BackendFixture fixture;
  const auto predecessor = fixture.backend->projection_binding();
  auto candidate = predecessor;
  candidate.projection_revision.graph_revision = GraphRevision("graph.next");
  candidate.projection_lease_id = ProjectionLeaseId("lease.next");
  ASSERT_TRUE(candidate.valid());

  const auto stale = fixture.backend->RebindProjection(candidate, predecessor);
  ASSERT_FALSE(stale.ok());
  EXPECT_TRUE(HasReason(stale.error(), ErrorReason::native_planner_product_rebind_stale_predecessor));
  ASSERT_TRUE(fixture.backend->RebindProjection(predecessor, candidate).ok());
  EXPECT_EQ(fixture.backend->projection_binding(), candidate);

  auto request = testing::make_test_plan_request(
      "move:next-product", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  request.projection_binding = predecessor;
  const auto stale_request_result = fixture.backend->plan(request, {});
  ASSERT_TRUE(stale_request_result.error.has_value());
  EXPECT_TRUE(HasReason(*stale_request_result.error,
                        ErrorReason::native_planner_projection_binding_mismatch));
  EXPECT_EQ(fixture.client->compute_calls, 0);

  request.projection_binding = candidate;
  const auto result = fixture.backend->plan(request, {});
  ASSERT_TRUE(result.trajectory.has_value());
  EXPECT_EQ(fixture.client->compute_calls, 1);
}

TEST(RoboPlanPlannerBackendTest, AcceptsAnExactProviderGenerationWithoutInventingARuntimeUnit) {
  BackendFixture fixture;
  auto request = testing::make_test_plan_request(
      "move:embedded-provider", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  request.runtime_unit_bindings.clear();

  const auto result = fixture.backend->plan(request, {});

  ASSERT_TRUE(result.trajectory.has_value());
  EXPECT_FALSE(result.error.has_value());
  EXPECT_EQ(fixture.client->compute_calls, 1);
  EXPECT_FALSE(request.provider_runtime_epoch.empty());
  EXPECT_FALSE(request.planner_capability_binding.provider_runtime_epoch.empty());
}

TEST(RoboPlanPlannerBackendTest,
     RejectsProjectionParticipantAndControlStateCrossingBeforeTransport) {
  BackendFixture fixture;
  auto request = testing::make_test_plan_request(
      "move:test", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});

  request.projection_binding.projection_lease_id =
      ProjectionLeaseId("another-lease");
  auto result = fixture.backend->plan(request, {});
  ASSERT_TRUE(result.trajectory.has_value());
  EXPECT_FALSE(result.error.has_value());
  EXPECT_EQ(fixture.client->compute_calls, 1);

  request = testing::make_test_plan_request(
      "move:test", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  request.projection_binding.projection_revision.graph_revision =
      GraphRevision("another-graph-revision");
  result = fixture.backend->plan(request, {});
  ASSERT_TRUE(result.error.has_value());
  EXPECT_TRUE(HasReason(*result.error, ErrorReason::native_planner_projection_binding_mismatch));
  EXPECT_EQ(fixture.client->compute_calls, 1);

  request = testing::make_test_plan_request(
      "move:test", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  request.model_group_binding.compiled_group_name = "caller-group";
  result = fixture.backend->plan(request, {});
  ASSERT_TRUE(result.error.has_value());
  EXPECT_TRUE(HasReason(*result.error, ErrorReason::native_planner_participant_binding_mismatch));
  EXPECT_EQ(fixture.client->compute_calls, 1);

  request = testing::make_test_plan_request(
      "move:test", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  request.start_state.control_route_id = ControlRouteId("stale-route");
  result = fixture.backend->plan(request, {});
  ASSERT_TRUE(result.error.has_value());
  EXPECT_TRUE(HasReason(*result.error, ErrorReason::native_planner_start_state_binding_mismatch));
  EXPECT_EQ(fixture.client->compute_calls, 1);
}

TEST(RoboPlanPlannerBackendTest,
     RejectsMalformedWorkerTrajectoryWithoutPublishingProjectionSuccess) {
  BackendFixture fixture;
  auto request = testing::make_test_plan_request(
      "move:test", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  fixture.client->next_trajectory_.joint_names.front() = "foreign-joint";

  const auto result = fixture.backend->plan(request, {});

  ASSERT_TRUE(result.error.has_value());
  EXPECT_FALSE(result.trajectory.has_value());
  EXPECT_FALSE(result.projection_revision.valid());
  EXPECT_EQ(result.error->code, kErrorInvariantViolation);
  EXPECT_TRUE(HasReason(*result.error, ErrorReason::native_planner_result_invalid));
}

TEST(RoboPlanPlannerBackendTest,
     MapsSingleShotIkDefaultsAndForwardsTheCallsStop) {
  BackendFixture fixture;
  const auto resolved = testing::make_test_execution_binding();
  const Pose3DTO goal{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}};
  IkRequestDTO request{
      resolved.controllable_component_id,
      resolved.command_target_id,
      resolved.model_bindings,
      resolved.resources,
      goal,
      resolved.base_frame,
      resolved.tcp_frame,
      testing::make_test_controlled_state(resolved, {0.0, 0.0}),
      testing::make_test_projection_binding(),
      0.0};

  std::stop_source stop;
  const auto result = fixture.backend->solve_ik(request, stop.get_token());
  stop.request_stop();

  ASSERT_TRUE(result.ok);
  EXPECT_EQ(result.resources, fixture.binding.resources);
  EXPECT_EQ(result.joint_names, fixture.binding.compiled_joint_names);
  EXPECT_EQ(result.positions_rad, fixture.client->ik_solution);
  EXPECT_EQ(fixture.client->last_goal, goal);
  EXPECT_EQ(fixture.client->last_base_frame, request.base_frame);
  EXPECT_EQ(fixture.client->last_tcp_frame, request.tcp_frame);
  EXPECT_EQ(fixture.client->last_seed, request.seed_state);
  EXPECT_DOUBLE_EQ(fixture.client->last_timeout_s, 0.125);
  ASSERT_TRUE(fixture.client->last_stop.has_value());
  EXPECT_TRUE(fixture.client->last_stop->stop_requested());
}

TEST(RoboPlanPlannerBackendTest,
     AcceptsAnySealedOperationFrameAndRejectsForeignFramesBeforeTransport) {
  const auto resolved = testing::make_test_execution_binding();
  auto binding = candidate_binding();
  const auto alternate = ResolvedComponentModelFrameDTO{
      resolved.controllable_component_id,
      binding.model_instance_id,
      FrameRoleId("frame-role:inspection"),
      "inspection_frame",
      binding.model_revision};
  binding.permitted_frames.push_back(alternate);
  auto owned_client = std::make_unique<RecordingCandidateClient>(binding);
  auto* client = owned_client.get();
  RoboPlanPlannerBackend backend(testing::make_test_projection_binding(),
                                 binding, std::move(owned_client),
                                 RoboPlanPlannerBackendConfig{0.125});
  const Pose3DTO goal{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}};
  IkRequestDTO request{
      resolved.controllable_component_id,
      resolved.command_target_id,
      resolved.model_bindings,
      resolved.resources,
      goal,
      alternate,
      resolved.tcp_frame,
      testing::make_test_controlled_state(resolved, {0.0, 0.0}),
      testing::make_test_projection_binding(),
      0.1};

  const auto accepted = backend.solve_ik(request, {});

  ASSERT_TRUE(accepted.ok);
  EXPECT_EQ(client->ik_calls, 1);
  EXPECT_EQ(client->last_base_frame, request.base_frame);

  request.base_frame = ResolvedComponentModelFrameDTO{
      resolved.controllable_component_id,
      binding.model_instance_id,
      FrameRoleId("frame-role:foreign"),
      "foreign_frame",
      binding.model_revision};
  const auto rejected = backend.solve_ik(request, {});

  EXPECT_FALSE(rejected.ok);
  ASSERT_TRUE(rejected.error.has_value());
  EXPECT_TRUE(HasReason(*rejected.error, ErrorReason::native_ik_participant_binding_mismatch));
  EXPECT_EQ(client->ik_calls, 1);
}

TEST(RoboPlanPlannerBackendTest,
     ConstructorRejectsTransportForAnotherRetainedParticipant) {
  auto binding = candidate_binding();
  auto other = binding;
  other.command_target_id = CommandTargetId("another-target");
  auto client = std::make_unique<RecordingCandidateClient>(std::move(other));

  EXPECT_THROW(
      (void)RoboPlanPlannerBackend(testing::make_test_projection_binding(),
                                   binding, std::move(client)),
      std::invalid_argument);
}

// mock_lite6_pick_and_place (merge 6 tool split): the planner inventory also holds
// the frames of the tool mounted on the robot, with the tool's own component
// and model identity. Construction failed here and the execution host exited.
// B7: each frame has one, owner-stamped spelling; the moving arm's spelling of
// the tool's frame is outside the inventory and refused before transport.
TEST(RoboPlanPlannerBackendTest, AcceptsTheFramesOfAToolMountedOnTheMotionComponent) {
  auto binding = candidate_binding();
  const ResolvedFrameDTO tool_tcp = ResolvedComponentModelFrameDTO{
      ControllableComponentId("lite_gripper"), ModelInstanceId("lite_gripper_model"),
      FrameRoleId("tcp"), "lite_gripper_link_tcp", ModelRevision("tool-model-revision")};
  binding.permitted_frames.push_back(tool_tcp);
  auto owned = std::make_unique<RecordingCandidateClient>(binding);
  auto *client = owned.get();
  std::unique_ptr<RoboPlanPlannerBackend> backend;
  ASSERT_NO_THROW(backend = std::make_unique<RoboPlanPlannerBackend>(
                      testing::make_test_projection_binding(), binding,
                      std::move(owned)));

  auto request = testing::make_test_plan_request(
      "move:tool-tcp", ResolvedMotionSpecDTO{joint_goal(binding)});
  request.tcp_frame = tool_tcp;
  ASSERT_TRUE(backend->plan(request, {}).trajectory);
  ASSERT_TRUE(client->last_request);
  EXPECT_EQ(client->last_request->tcp_frame, tool_tcp);
  EXPECT_EQ(client->compute_calls, 1);

  auto arm_spelled = request;
  std::get<ResolvedComponentModelFrameDTO>(arm_spelled.tcp_frame)
      .controllable_component_id = binding.controllable_component_id;
  const auto refused = backend->plan(arm_spelled, {});
  EXPECT_FALSE(refused.trajectory);
  ASSERT_TRUE(refused.error.has_value());
  EXPECT_TRUE(HasReason(*refused.error, ErrorReason::native_planner_participant_binding_mismatch));
  EXPECT_EQ(client->compute_calls, 1);

  // A frame on the motion model itself still carries the motion model revision.
  auto stale = candidate_binding();
  stale.permitted_frames.push_back(ResolvedComponentModelFrameDTO{
      stale.controllable_component_id, stale.model_instance_id, FrameRoleId("flange"),
      "flange", ModelRevision("another-revision")});
  EXPECT_THROW(
      (void)RoboPlanPlannerBackend(testing::make_test_projection_binding(), stale,
                                   std::make_unique<RecordingCandidateClient>(stale)),
      std::invalid_argument);
}

TEST(RoboPlanPlannerBackendTest,
     PlansAllowEndWindowContactPairsAndIkDoesNot) {
  BackendFixture fixture;
  fixture.client->require_projection = true;
  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "contact-rule-snapshot";
  policy->revision = CollisionPolicyRevision{
      1U, "sha256:"
          "0000000000000000000000000000000000000000000000000000000000000000"};
  const auto world =
      CollisionWorldSnapshotBuilder()
          .set_publisher_id("backend-contact-test")
          .set_revision_id(1U)
          .set_policy_overlay_content_hash(policy->revision.content_hash)
          .build_shared();
  ASSERT_TRUE(world.ok()) << ErrorJson(world.error());
  auto input = testing::make_test_plan_request(
      "move:contact", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  input.retained_collision_world = world.value();
  input.retained_collision_policy = policy;
  // A plan may relax the policy's end-window contact pairs.
  for (int repeat = 0; repeat < 3; ++repeat) {
    const auto result = fixture.backend->plan(input, {});
    ASSERT_TRUE(result.trajectory)
        << (result.error ? ErrorJson(*result.error) : std::string("missing trajectory"));
    ASSERT_FALSE(fixture.client->projection_history.empty());
    const auto &actual = fixture.client->projection_history.back();
    EXPECT_TRUE(actual.end_contact_pairs_allowed);
    EXPECT_EQ(actual.world, input.retained_collision_world);
    EXPECT_EQ(actual.policy, input.retained_collision_policy);
    EXPECT_EQ(actual.projection_binding, input.projection_binding);
  }
  // IK never takes the plan's allowance, even when all retained projection
  // identities are unchanged.
  ASSERT_TRUE(fixture.backend->plan(input, {}).trajectory);
  const auto resolved = testing::make_test_execution_binding();
  IkRequestDTO ik{resolved.controllable_component_id,
                  resolved.command_target_id,
                  resolved.model_bindings,
                  resolved.resources,
                  Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
                  resolved.base_frame,
                  resolved.tcp_frame,
                  testing::make_test_controlled_state(resolved, {0.0, 0.0}),
                  input.projection_binding,
                  0.1};
  ik.retained_collision_world = input.retained_collision_world;
  ik.retained_collision_policy = input.retained_collision_policy;
  const auto solved = fixture.backend->solve_ik(ik, {});
  ASSERT_TRUE(solved.ok);
  ASSERT_EQ(fixture.client->projection_history.size(), 5U);
  EXPECT_FALSE(fixture.client->projection_history.back().end_contact_pairs_allowed);
  EXPECT_EQ(fixture.client->compute_calls, 4);
  EXPECT_EQ(fixture.client->ik_calls, 1);
}

TEST(RoboPlanPlannerBackendTest, PlanForwardsTheKernelClearanceMarginsAndIkClearsThem) {
  BackendFixture fixture;
  fixture.client->require_projection = true;
  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "clearance-policy-snapshot";
  policy->revision = CollisionPolicyRevision{
      1U, "sha256:"
          "0000000000000000000000000000000000000000000000000000000000000000"};
  const auto world =
      CollisionWorldSnapshotBuilder()
          .set_publisher_id("backend-clearance-test")
          .set_revision_id(1U)
          .set_policy_overlay_content_hash(policy->revision.content_hash)
          .build_shared();
  ASSERT_TRUE(world.ok()) << ErrorJson(world.error());
  auto margins = std::make_shared<CollisionClearanceMargins>();
  margins->rule_ids = {"everything"};
  margins->pairs = {{CollisionPairId{"component/arm/model/arm_model/body/link1/collision/0",
                                     "scene/wall/shape/0"},
                     0.003, 0U}};
  auto input = testing::make_test_plan_request(
      "move:clearance", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  input.retained_collision_world = world.value();
  input.retained_collision_policy = policy;
  input.retained_clearance_margins = margins;
  ASSERT_TRUE(fixture.backend->plan(input, {}).trajectory);
  ASSERT_FALSE(fixture.client->projection_history.empty());
  EXPECT_EQ(fixture.client->projection_history.back().clearance_margins, margins);

  const auto resolved = testing::make_test_execution_binding();
  IkRequestDTO ik{resolved.controllable_component_id,
                  resolved.command_target_id,
                  resolved.model_bindings,
                  resolved.resources,
                  Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
                  resolved.base_frame,
                  resolved.tcp_frame,
                  testing::make_test_controlled_state(resolved, {0.0, 0.0}),
                  input.projection_binding,
                  0.1};
  ik.retained_collision_world = input.retained_collision_world;
  ik.retained_collision_policy = input.retained_collision_policy;
  ASSERT_TRUE(fixture.backend->solve_ik(ik, {}).ok);
  EXPECT_FALSE(fixture.client->projection_history.back().clearance_margins);
}

TEST(RoboPlanPlannerBackendTest, PreparesEachEnforcedRequestBeforeItsProjectionLock) {
  // The client's before_request (the occupancy map's offer, OD-649) runs
  // for every Plan and enforced IK before the request takes the projection
  // lock, and before the computation; a diagnostic IK checks no map.
  BackendFixture fixture;
  fixture.client->backend = fixture.backend.get();
  const auto plan = testing::make_test_plan_request(
      "move:before", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  EXPECT_EQ(fixture.client->before_request_calls, 1);
  EXPECT_EQ(fixture.client->before_request_compute_calls, 0);
  EXPECT_TRUE(fixture.client->lock_free_before_request);

  const auto resolved = testing::make_test_execution_binding();
  IkRequestDTO ik{resolved.controllable_component_id,
                  resolved.command_target_id,
                  resolved.model_bindings,
                  resolved.resources,
                  Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
                  resolved.base_frame,
                  resolved.tcp_frame,
                  testing::make_test_controlled_state(resolved, {0.0, 0.0}),
                  plan.projection_binding,
                  0.1};
  fixture.client->lock_free_before_request = false;
  ASSERT_TRUE(fixture.backend->solve_ik(ik, {}).ok);
  EXPECT_EQ(fixture.client->before_request_calls, 2);
  EXPECT_TRUE(fixture.client->lock_free_before_request);

  ik.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  ik.diagnostic_tolerances = TolerancesDTO{};
  static_cast<void>(fixture.backend->solve_ik(ik, {}));
  EXPECT_EQ(fixture.client->before_request_calls, 2);
}

TEST(RoboPlanPlannerBackendTest, ALoadAfterPreparationButBeforeAdmissionIsPreparedForOnce) {
  // OD-649: admission is the ordering point with a Load's map binding. A
  // Load that lands after the preparation but before admission is seen at
  // admission (a memory-only read) and prepared for with the projection lock
  // left, once, before the computation; then the request is admitted.
  BackendFixture fixture;
  fixture.client->backend = fixture.backend.get();
  fixture.client->bind_after_preparation = true;
  const auto plan = testing::make_test_plan_request(
      "move:load-before-admission", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  EXPECT_EQ(fixture.client->before_request_calls, 2);
  EXPECT_EQ(fixture.client->before_request_compute_calls, 0);
  EXPECT_TRUE(fixture.client->lock_free_before_request);  // Prepared again unlocked.
  EXPECT_EQ(fixture.client->compute_calls, 1);
  // A model replacement since is checked after the re-preparation, once,
  // before the computation.
  EXPECT_EQ(fixture.client->restore_calls, 1);
  EXPECT_EQ(fixture.client->restore_before_request_calls, 2);
  EXPECT_EQ(fixture.client->restore_compute_calls, 0);
  // A Load after admission counts as after the request: nothing more.
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  EXPECT_EQ(fixture.client->before_request_calls, 3);
  EXPECT_EQ(fixture.client->restore_calls, 2);
}

TEST(RoboPlanPlannerBackendTest, AdmissionRestoresAnOfferDroppedByAModelReplacement) {
  // OD-649: a model replacement takes the projection lock, so admission,
  // under it, is where a replacement since the preparation is seen: every
  // Plan and enforced IK asks the client to restore a dropped offer there,
  // after its preparation and before its computation; a diagnostic IK
  // checks no map.
  BackendFixture fixture;
  const auto plan = testing::make_test_plan_request(
      "move:model-admission", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  EXPECT_EQ(fixture.client->restore_calls, 1);
  EXPECT_EQ(fixture.client->restore_before_request_calls, 1);
  EXPECT_EQ(fixture.client->restore_compute_calls, 0);
  const auto resolved = testing::make_test_execution_binding();
  IkRequestDTO ik{resolved.controllable_component_id,
                  resolved.command_target_id,
                  resolved.model_bindings,
                  resolved.resources,
                  Pose3DTO{{0.1, 0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}},
                  resolved.base_frame,
                  resolved.tcp_frame,
                  testing::make_test_controlled_state(resolved, {0.0, 0.0}),
                  plan.projection_binding,
                  0.1};
  ASSERT_TRUE(fixture.backend->solve_ik(ik, {}).ok);
  EXPECT_EQ(fixture.client->restore_calls, 2);
  ik.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  ik.diagnostic_tolerances = TolerancesDTO{};
  static_cast<void>(fixture.backend->solve_ik(ik, {}));
  EXPECT_EQ(fixture.client->restore_calls, 2);
}

TEST(RoboPlanPlannerBackendTest, WhatARestoreLeavesIsReleasedAfterTheProjectionLock) {
  // OD-649: the map reference a restore used may be its last one (closing a
  // descriptor), and a refusal is reported: both after the projection lock.
  testing_support::ScopedHostErrorHistory history;
  BackendFixture fixture;
  auto *backend = fixture.backend.get();
  std::optional<bool> lock_free_at_release;
  auto *recorded = &lock_free_at_release;
  std::shared_ptr<int> owner(new int(0), [backend, recorded](int *value) {
    delete value;
    *recorded = RoboPlanPlannerBackendTestAccess::projection_lock_free(*backend);
  });
  // Aliasing: the restore's reference owns `owner` (no map behind it).
  fixture.client->restore_result.held =
      std::shared_ptr<const RoboPlanOccupancyMap>(owner, nullptr);
  fixture.client->restore_result.refusal =
      core::MakeError("occupancy_map_planner_bound_exceeded");
  const auto condition = std::make_shared<HostCondition>("occupancy_map_offer");
  fixture.client->restore_result.condition = condition;
  std::weak_ptr<int> watched = owner;
  owner.reset();  // The restore's reference is the last one.
  const auto plan = testing::make_test_plan_request(
      "move:restore-release", ResolvedMotionSpecDTO{joint_goal(fixture.binding)});
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  EXPECT_TRUE(watched.expired());
  ASSERT_TRUE(lock_free_at_release.has_value());
  EXPECT_TRUE(*lock_free_at_release);
  auto reports = history->reports();
  ASSERT_EQ(reports.size(), 1U);
  EXPECT_EQ(reports.front().kind, HostErrorReport::Kind::kRaised);
  EXPECT_EQ(reports.front().error.code, "occupancy_map_planner_bound_exceeded");
  // Nothing refused and nothing ended: no report; an ended refusal: its end.
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  EXPECT_EQ(history->reports().size(), 1U);
  fixture.client->restore_result.refusal_ended = true;
  fixture.client->restore_result.condition = condition;
  ASSERT_TRUE(fixture.backend->plan(plan, {}).trajectory);
  reports = history->reports();
  ASSERT_EQ(reports.size(), 2U);
  EXPECT_EQ(reports.back().kind, HostErrorReport::Kind::kCleared);
  EXPECT_EQ(reports.back().key, reports.front().key);
}

TEST(RoboPlanPlannerBackendTest, AModelReplacementsRetiredMapOfferIsReleasedAfterTheProjectionLock) {
  // OD-649: the occupancy map offer a model replacement retires may hold a
  // map's last reference (closing a descriptor): the backend releases it
  // after its projection lock, as it does a restore's.
  BackendFixture fixture;
  auto *backend = fixture.backend.get();
  std::optional<bool> lock_free_at_release;
  auto *recorded = &lock_free_at_release;
  std::shared_ptr<int> owner(new int(0), [backend, recorded](int *value) {
    delete value;
    *recorded = RoboPlanPlannerBackendTestAccess::projection_lock_free(*backend);
  });
  fixture.client->retired_offer = owner;
  std::weak_ptr<int> watched = owner;
  owner.reset();  // The retired offer's reference is the last one.
  ASSERT_TRUE(fixture.backend->ReplaceRetainedModel(RoboPlanWorkerModelDTO{}).ok());
  EXPECT_TRUE(watched.expired());
  ASSERT_TRUE(lock_free_at_release.has_value());
  EXPECT_TRUE(*lock_free_at_release);
}

}  // namespace
}  // namespace manyforge::roboplan_backend
