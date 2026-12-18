#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <future>
#include <functional>
#include <manyforge_collision/scene_asset_root.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/collision/collision_world_snapshot_builder.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <roboplan/core/geometry_wrappers.hpp>
#include <roboplan/core/scene.hpp>
#include <set>
#include <roboplan_example_models/resources.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using namespace manyforge::core;
using namespace std::chrono_literals;

/// The typed arm of the refusal a plan or IK path reports.
[[nodiscard]] const link::ErrorDetailsPlanningFailureT *
planning_failure(const ErrorDTO &error) {
  return DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
}

/// The typed arm of the refusal a moving replacement reports.
[[nodiscard]] const link::ErrorDetailsPlanningJobT *
planning_job(const ErrorDTO &error) {
  return DetailsOf<link::ErrorDetailsPlanningJobT>(error);
}

constexpr std::string_view kDigestZero =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";
constexpr std::string_view kDigestOne =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view kComponentBodyId =
    "component/component-a/model/model-a/body/forearm/collision/0";
constexpr std::string_view kSceneBodyId = "scene/far-box/shape/0";
constexpr std::string_view kToolBodyId =
    "component/component-a/model/model-a/body/tool/collision/0";
constexpr std::string_view kCarriedFrameBodyId =
    "scene/carried-frame-box/shape/0";
constexpr std::string_view kFrameWitnessBodyId =
    "scene/frame-witness-box/shape/0";

struct ProcessFixture final {
  RoboPlanWorkerModelDTO model;
  RoboPlanCandidateBindingDTO binding;
  Eigen::VectorXd start;
  Eigen::VectorXd goal;
  std::shared_ptr<roboplan::Scene> reference_scene;
};

class ScopedPackageRootDescriptor final {
public:
  explicit ScopedPackageRootDescriptor(const std::filesystem::path &root) {
    const int existing_flags = ::fcntl(6, F_GETFD);
    if (existing_flags >= 0) {
      saved_flags_ = existing_flags;
      saved_descriptor_ = ::dup(6);
      if (saved_descriptor_ < 0) {
        throw std::runtime_error("could not save test FD 6");
      }
    }
    const int source =
        ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (source < 0) {
      throw std::runtime_error("could not open test package root");
    }
    if (source != 6) {
      if (::dup2(source, 6) < 0) {
        static_cast<void>(::close(source));
        throw std::runtime_error("could not reserve test FD 6");
      }
      static_cast<void>(::close(source));
    }
    const int flags = ::fcntl(6, F_GETFD);
    if (flags < 0 || ::fcntl(6, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
      throw std::runtime_error("could not make test FD 6 inheritable");
    }
  }

  ~ScopedPackageRootDescriptor() {
    if (saved_descriptor_ >= 0) {
      static_cast<void>(::dup2(saved_descriptor_, 6));
      static_cast<void>(::fcntl(6, F_SETFD, saved_flags_));
      static_cast<void>(::close(saved_descriptor_));
    } else {
      static_cast<void>(::close(6));
    }
  }

  ScopedPackageRootDescriptor(const ScopedPackageRootDescriptor &) = delete;
  ScopedPackageRootDescriptor &
  operator=(const ScopedPackageRootDescriptor &) = delete;

private:
  int saved_descriptor_{-1};
  int saved_flags_{-1};
};

class ScopedDuplicatePackageRootDescriptor final {
public:
  explicit ScopedDuplicatePackageRootDescriptor(const int source_descriptor) {
    descriptor_ = ::fcntl(source_descriptor, F_DUPFD, 9);
    if (descriptor_ < 0) {
      throw std::runtime_error("could not duplicate test package root");
    }
  }

  ~ScopedDuplicatePackageRootDescriptor() {
    if (descriptor_ >= 0) {
      static_cast<void>(::close(descriptor_));
    }
  }

  ScopedDuplicatePackageRootDescriptor(
      const ScopedDuplicatePackageRootDescriptor &) = delete;
  ScopedDuplicatePackageRootDescriptor &
  operator=(const ScopedDuplicatePackageRootDescriptor &) = delete;

  [[nodiscard]] int get() const noexcept { return descriptor_; }

private:
  int descriptor_{-1};
};

[[nodiscard]] std::vector<double> values(const Eigen::VectorXd &vector) {
  return {vector.data(), vector.data() + vector.size()};
}

[[nodiscard]] std::vector<RoboPlanJointLimitInput>
joint_limit_rows(const roboplan::Scene &scene) {
  std::vector<RoboPlanJointLimitInput> rows;
  for (const auto &joint_name : scene.getJointNames()) {
    const auto info = scene.getJointInfo(joint_name);
    if (!info.has_value() || info->mimic_info.has_value()) {
      continue;
    }
    RoboPlanJointLimitInput row;
    row.joint_name = joint_name;
    if (info->type == roboplan::JointType::PRISMATIC ||
        info->type == roboplan::JointType::REVOLUTE) {
      row.minimum_position = values(info->limits.min_position);
      row.maximum_position = values(info->limits.max_position);
    }
    row.maximum_velocity = values(info->limits.max_velocity);
    const auto acceleration = values(info->limits.max_acceleration);
    if (std::all_of(acceleration.begin(), acceleration.end(), [](double value) {
          return value != std::numeric_limits<double>::max();
        })) {
      row.maximum_acceleration = acceleration;
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

[[nodiscard]] Pose3DTO pose(const Eigen::Matrix4d &transform) {
  const Eigen::Quaterniond orientation(transform.block<3, 3>(0, 0));
  return {{transform(0, 3), transform(1, 3), transform(2, 3)},
          {orientation.x(), orientation.y(), orientation.z(), orientation.w()}};
}

[[nodiscard]] ProcessFixture make_fixture() {
  const auto models = roboplan::example_models::get_package_models_dir();
  const auto package_share = roboplan::example_models::get_package_share_dir();
  const auto urdf_path = models / "ur_robot_model/ur5_gripper.urdf";
  const auto srdf_path = models / "ur_robot_model/ur5_gripper.srdf";
  auto source_scene = std::make_shared<roboplan::Scene>(
      "process-candidate-source",
      roboplan::loadUrdfSceneDescription(urdf_path, {package_share}));
  source_scene->importJointLimitsFromConfig(roboplan::loadJointLimitsConfig(
      models / "ur_robot_model/ur5_config.yaml"));
  if (const auto imported =
          source_scene->importSrdf(roboplan::loadTextFile(srdf_path));
      !imported.has_value()) {
    throw std::runtime_error(imported.error());
  }
  RoboPlanWorkerModelDTO model{"process-candidate-scene", urdf_path,
                               srdf_path, {package_share},
                               joint_limit_rows(*source_scene), {}, {}};
  auto scene = make_roboplan_scene(
      RoboPlanSceneInput{model.native_scene_name,
                         roboplan::loadTextFile(model.urdf_path),
                         roboplan::loadTextFile(model.srdf_path),
                         model.package_paths, model.joint_limits});
  const auto group = scene->getJointGroupInfo("arm");
  if (!group.has_value()) {
    throw std::runtime_error(group.error());
  }
  scene->setRngSeed(0x5a17U);
  const auto start = scene->randomCollisionFreePositions();
  const auto goal = scene->randomCollisionFreePositions();
  if (!start.has_value() || !goal.has_value()) {
    throw std::runtime_error("could not construct process fixture");
  }
  std::vector<ResourceId> resources;
  for (const auto &joint : group->joint_names) {
    resources.emplace_back("resource/" + joint);
  }
  const ControllableComponentId component("component-a");
  const ModelInstanceId model_instance("model-a");
  const ModelRevision model_revision("model-revision-a");
  return ProcessFixture{std::move(model),
                        RoboPlanCandidateBindingDTO{
                            component,
                            CommandTargetId("arm-target"),
                            model_instance,
                            model_revision,
                            "arm",
                            resources,
                            group->joint_names,
                            {ResolvedComponentModelFrameDTO{
                                 component, model_instance, FrameRoleId("base"),
                                 "base", model_revision},
                             ResolvedComponentModelFrameDTO{
                                 component, model_instance, FrameRoleId("tcp"),
                                 "tool0", model_revision}}},
                        start.value(), goal.value(), std::move(scene)};
}

[[nodiscard]] ControlledStateDTO state(const ProcessFixture &fixture) {
  std::vector<CoordinatePositionDTO> positions;
  for (double value : values(fixture.start)) {
    positions.emplace_back(AngularPositionDTO{value});
  }
  return ControlledStateDTO{
      .controllable_component_id = fixture.binding.controllable_component_id,
      .command_target_id = fixture.binding.command_target_id,
      .control_domain_id = ControlDomainId("domain-a"),
      .control_domain_revision = ControlDomainRevision("domain-revision-a"),
      .control_binding_id = ControlBindingId("control-binding-a"),
      .control_binding_revision =
          ControlBindingRevision("control-binding-revision-a"),
      .controller_topology_id = ControllerTopologyId("topology-a"),
      .topology_revision = TopologyRevision("topology-revision-a"),
      .control_route_id = ControlRouteId("route-a"),
      .active_control_configuration_id =
          ActiveControlConfigurationId("configuration-a"),
      .active_control_configuration_generation =
          ActiveControlConfigurationGeneration(1U),
      .resources = fixture.binding.resources,
      .joint_names = fixture.binding.compiled_joint_names,
      .positions = std::move(positions),
      .velocities = std::nullopt};
}

[[nodiscard]] RoboPlanCandidateRequestDTO
request(const ProcessFixture &fixture) {
  return RoboPlanCandidateRequestDTO{
      .controllable_component_id = fixture.binding.controllable_component_id,
      .command_target_id = fixture.binding.command_target_id,
      .model_instance_id = fixture.binding.model_instance_id,
      .model_revision = fixture.binding.model_revision,
      .resources = fixture.binding.resources,
      .base_frame = fixture.binding.permitted_frames[0],
      .tcp_frame = fixture.binding.permitted_frames[1],
      .start_state = state(fixture),
      .motion = ResolvedJointGoalDTO{fixture.binding.resources,
                                     fixture.binding.compiled_joint_names,
                                     values(fixture.goal)},
      .tolerances = TolerancesDTO{1.0e-4, 5.0e-3, 1.0e-2},
      .speed_profile = SpeedProfileDTO{0.5, 0.5, std::nullopt},
      .planner = {},
      .dynamics_limits = {},
      .planning_timeout_s = 3.0,
      .planning_attempt_index = 0U,
      .action_span = std::nullopt};
}

[[nodiscard]] ProcessContainedCandidateClientConfig
config(const std::filesystem::path &worker) {
  return ProcessContainedCandidateClientConfig{
      worker, 10s, 250ms, 500ms, 4U * 1024U * 1024U,
      256U * 1024U * 1024U, false, std::nullopt, std::nullopt, {}};
}

[[nodiscard]] RoboPlanCandidateRequestDTO
moving_request(const ProcessFixture &fixture, double remaining_budget_s) {
  auto input = request(fixture);
  const auto width = fixture.binding.resources.size();
  input.moving_replacement = MovingReplacementInputDTO{
      ControllerGoalId{OperationNumber(901U), 1U, 2U},
      ExecutionBindingEpoch(1U),
      1.0,
      TrajectoryDTO{
          fixture.binding.resources,
          fixture.binding.compiled_joint_names,
          {{0.0, values(fixture.start), std::vector<double>(width, 0.1),
            std::vector<double>(width, 0.0)},
           {0.2, values(fixture.start), std::vector<double>(width, 0.1),
            std::vector<double>(width, 0.0)}}},
      1.2,
      state(fixture),
      fixture.binding.permitted_frames[0],
      fixture.binding.permitted_frames[1],
      input.speed_profile,
      input.dynamics_limits,
      remaining_budget_s};
  return input;
}

[[nodiscard]] Pose3DTO identity_pose(double x_m = 0.0) {
  return {{x_m, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}};
}

[[nodiscard]] CollisionGeometryDescriptor
box_geometry(const CollisionBodyId &body_id, CollisionOwnerKind owner_kind) {
  CollisionGeometryDescriptor geometry;
  geometry.body_id = body_id;
  geometry.owner_kind = owner_kind;
  geometry.geometry_kind = CollisionGeometryKind::kBox;
  geometry.local_pose = identity_pose();
  geometry.box_dimensions_m = Vector3DTO{0.1, 0.1, 0.1};
  return geometry;
}

[[nodiscard]] CollisionWorldBody frame_relative_tool_body() {
  CollisionWorldBody body;
  body.body_id = CollisionBodyId(std::string(kToolBodyId));
  body.owner_kind = CollisionOwnerKind::kComponentModelBody;
  body.frame_id = "tool0";
  body.pose = identity_pose();
  body.geometries.push_back(box_geometry(body.body_id, body.owner_kind));
  return body;
}

[[nodiscard]] RoboPlanCandidateProjectionDTO
frame_relative_collision_projection(const ProcessFixture &fixture) {
  constexpr double kWitnessOffsetM = 0.2;
  auto carried = CollisionWorldBody{};
  carried.body_id = CollisionBodyId(std::string(kCarriedFrameBodyId));
  carried.owner_kind = CollisionOwnerKind::kSceneResource;
  carried.parent_body_id = CollisionBodyId(std::string(kToolBodyId));
  carried.frame_id = "tool0";
  carried.pose = {{0.0, 0.0, kWitnessOffsetM}, {0.0, 0.0, 0.0, 1.0}};
  carried.geometries.push_back(
      box_geometry(carried.body_id, carried.owner_kind));

  Eigen::Matrix4d tool_from_carried = Eigen::Matrix4d::Identity();
  tool_from_carried(2, 3) = kWitnessOffsetM;
  const auto base_from_carried =
      fixture.reference_scene->forwardKinematics(fixture.start, "tool0", "base") *
      tool_from_carried;
  auto witness = CollisionWorldBody{};
  witness.body_id = CollisionBodyId(std::string(kFrameWitnessBodyId));
  witness.owner_kind = CollisionOwnerKind::kSceneResource;
  witness.frame_id = "base";
  witness.pose = pose(base_from_carried);
  witness.geometries.push_back(
      box_geometry(witness.body_id, witness.owner_kind));

  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "process-client-frame-projection";
  policy->revision = CollisionPolicyRevision{1U, std::string(kDigestZero)};
  auto world = CollisionWorldSnapshotBuilder()
                   .set_publisher_id("process-client-frame-test")
                   .set_revision_id(1U)
                   .set_policy_overlay_content_hash(policy->revision.content_hash)
                   .add_body(frame_relative_tool_body())
                   .add_body(std::move(carried))
                   .add_body(std::move(witness))
                   .build_shared();
  if (!world.ok()) {
    throw std::runtime_error(core::ErrorJson(world.error()));
  }
  return RoboPlanCandidateProjectionDTO{
      ProjectionLeaseBindingDTO{
          ProjectionRevisionDTO{
              RetainedBundleId("retained-bundle-a"),
              GraphRevision("graph-revision-a"),
              SceneRevision{SceneId(std::string(kDigestZero)), 1U,
                            ContentDigest(std::string(kDigestZero))}},
          ProjectionLeaseId("process-client-frame-lease")},
      std::move(world.value()), std::move(policy)};
}

[[nodiscard]] CollisionWorldBody component_body() {
  CollisionWorldBody body;
  body.body_id = CollisionBodyId(std::string(kComponentBodyId));
  body.owner_kind = CollisionOwnerKind::kComponentModelBody;
  body.frame_id = "forearm_link";
  body.pose = identity_pose();
  body.geometries.push_back(box_geometry(body.body_id, body.owner_kind));
  return body;
}

[[nodiscard]] CollisionWorldBody far_scene_body(
    const bool carried_by_component = false,
    const std::optional<std::string> &mesh_resource_uri = std::nullopt,
    const double x_m = 100.0) {
  CollisionWorldBody body;
  body.body_id = CollisionBodyId(std::string(kSceneBodyId));
  body.owner_kind = CollisionOwnerKind::kSceneResource;
  body.frame_id = carried_by_component ? "forearm_link" : "base";
  if (carried_by_component) {
    body.parent_body_id = CollisionBodyId(std::string(kComponentBodyId));
  }
  body.pose = identity_pose(x_m);
  if (mesh_resource_uri.has_value()) {
    CollisionGeometryDescriptor geometry;
    geometry.body_id = body.body_id;
    geometry.owner_kind = body.owner_kind;
    geometry.geometry_kind = CollisionGeometryKind::kTriangleMesh;
    geometry.local_pose = identity_pose();
    geometry.source_uri = *mesh_resource_uri;
    geometry.mesh_scale = Vector3DTO{1.0, 1.0, 1.0};
    body.geometries.push_back(std::move(geometry));
  } else {
    body.geometries.push_back(box_geometry(body.body_id, body.owner_kind));
  }
  return body;
}

[[nodiscard]] CollisionPairId projected_allowed_pair() {
  return {CollisionBodyId(std::string(kComponentBodyId)),
          CollisionBodyId(std::string(kSceneBodyId))};
}

[[nodiscard]] RoboPlanCandidateProjectionDTO
projection(std::uint64_t world_revision = 1U,
           std::uint64_t scene_revision = 1U,
           const bool carried_by_component = false,
           const std::optional<std::string> &mesh_resource_uri =
               std::nullopt,
           const double scene_body_x_m = 100.0) {
  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "process-client-projection";
  policy->revision = CollisionPolicyRevision{1U, std::string(kDigestZero)};
  policy->allowed_touch_link_pairs.push_back(projected_allowed_pair());
  auto world =
      CollisionWorldSnapshotBuilder()
          .set_publisher_id("process-client-test")
          .set_revision_id(world_revision)
          .set_policy_overlay_content_hash(policy->revision.content_hash)
          .add_body(component_body())
          .add_body(
              far_scene_body(carried_by_component, mesh_resource_uri,
                             scene_body_x_m))
          .build_shared();
  if (!world.ok()) {
    throw std::runtime_error(core::ErrorJson(world.error()));
  }
  return RoboPlanCandidateProjectionDTO{
      ProjectionLeaseBindingDTO{
          ProjectionRevisionDTO{
              RetainedBundleId("retained-bundle-a"),
              GraphRevision("graph-revision-a"),
              SceneRevision{SceneId(std::string(kDigestZero)), scene_revision,
                            ContentDigest(std::string(scene_revision == 1U
                                                          ? kDigestZero
                                                          : kDigestOne))}},
          ProjectionLeaseId("process-client-lease-" +
                            std::to_string(scene_revision))},
      std::move(world.value()), std::move(policy)};
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerPlansAndSolvesIkAcrossPrivateProtocol) {
  auto fixture = make_fixture();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH));

  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
  EXPECT_EQ(planned.value().resources, fixture.binding.resources);
  EXPECT_EQ(planned.value().joint_names, fixture.binding.compiled_joint_names);
  EXPECT_EQ(planned.value().waypoints.front().positions_rad,
            values(fixture.start));
  EXPECT_EQ(planned.value().waypoints.back().positions_rad,
            values(fixture.goal));

  const auto goal_pose = pose(fixture.reference_scene->forwardKinematics(
      fixture.goal, "tool0", "base"));
  const auto ik =
      client.solve_ik(goal_pose, fixture.binding.permitted_frames[0],
                      fixture.binding.permitted_frames[1], state(fixture), 3.0, {});
  ASSERT_TRUE(ik.ok()) << core::ErrorJson(ik.error());
  EXPECT_EQ(ik.value().size(), fixture.binding.resources.size());
}

class FixedTestClock final : public IClock {
 public:
  TimePoint now() const override { return 1'000; }
};

// Another component of the cell with one model coordinate, its publication
// and its stream-stale flag, installed as the client's cell sources.
struct OtherComponentOfTheCell final {
  std::shared_ptr<ObservedRobotStatePublication> publication{
      std::make_shared<ObservedRobotStatePublication>(
          std::vector<std::string>{"peer_joint"},
          std::vector<ObservedRobotStateSourceConfig>{ObservedRobotStateSourceConfig{
              ObservedRobotStateSourceKind::kCommandedState, "peer",
              ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}})};
  std::shared_ptr<ComponentStreamStaleFlag> stream_stale{
      std::make_shared<ComponentStreamStaleFlag>()};
  std::shared_ptr<CellModelStateHandle> cell{std::make_shared<CellModelStateHandle>()};

  OtherComponentOfTheCell() {
    cell->Replace(std::make_shared<const CellModelStateSources>(CellModelStateSources{
        {ControllableComponentId("peer_robot"), publication, stream_stale}}));
  }
};

TEST(ProcessContainedCandidateClientTest,
     PlanAndIkAreRefusedWhileAnotherComponentsStateIsAbsentOrStale) {
  auto fixture = make_fixture();
  const OtherComponentOfTheCell other;
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.cell_model_state = other.cell;
  process_config.clock = std::make_shared<FixedTestClock>();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  const auto goal_pose = pose(fixture.reference_scene->forwardKinematics(
      fixture.goal, "tool0", "base"));
  const auto &base = fixture.binding.permitted_frames[0];
  const auto &tcp = fixture.binding.permitted_frames[1];
  // Each request keeps its own code; the reason is the component's stream
  // condition, and the component is named.
  const auto expect_refused = [](const ErrorDTO &error, const char *code,
                                 const std::string_view reason) {
    EXPECT_EQ(error.code, code);
    ASSERT_TRUE(error.reason.has_value());
    EXPECT_EQ(std::string(link::EnumNameErrorReason(*error.reason)), reason);
    ASSERT_TRUE(planning_failure(error)->peer_component_id.empty() == false);
    EXPECT_EQ(planning_failure(error)->peer_component_id, "peer_robot");
  };
  const auto expect_all_refused = [&](const std::string_view reason) {
    const auto planned = client.compute(request(fixture), {});
    ASSERT_FALSE(planned.ok());
    expect_refused(planned.error(), "planning_failed", reason);
    const auto ik = client.solve_ik(goal_pose, base, tcp, state(fixture), 3.0, {});
    ASSERT_FALSE(ik.ok());
    expect_refused(ik.error(), "ik_failed", reason);
    const auto diagnostic = client.solve_ik_diagnostic(goal_pose, base, tcp, state(fixture),
                                                       3.0, TolerancesDTO{1e-4, 5e-3, 1e-2}, {});
    ASSERT_FALSE(diagnostic.ok());
    expect_refused(diagnostic.error(), "ik_failed", reason);
  };

  // The other component has published nothing.
  expect_all_refused("component_stream_absent");

  // It has, and it is in its stream-stale condition.
  const std::vector<std::string> names{"peer_joint"};
  const std::vector<double> positions{0.4};
  ASSERT_TRUE(other.publication
                  ->publish(ObservedRobotStateSourceKind::kCommandedState, names, positions, {},
                            900, 900)
                  .published);
  other.stream_stale->value.store(true);
  expect_all_refused("component_stream_stale");

  // Live: its coordinate is not a joint of this planner's model. Refused by
  // the client with that code, never sent for the worker to fail on.
  other.stream_stale->value.store(false);
  const auto unknown = client.compute(request(fixture), {});
  ASSERT_FALSE(unknown.ok());
  EXPECT_EQ(unknown.error().code, "kinematic_coordinate_missing");
  EXPECT_FALSE(unknown.error().reason.has_value());

  // The worker was never involved: without that component the same request
  // plans.
  other.cell->Replace(nullptr);
  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
}

TEST(ProcessContainedCandidateClientTest, DiagnosticDeadlineAndQualifiedTargetCrossProcess) {
  auto fixture = make_fixture();
  fixture.model.native_scene_name = "inspect-preview-diagnostic";
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, {0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  auto input = request(fixture);
  auto target = state(fixture);
  target.positions.clear();
  for (double position : values(fixture.goal))
    target.positions.emplace_back(AngularPositionDTO{position});
  input.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  input.diagnostic_qualified_target = target;
  input.planning_timeout_s = 2.0;
  std::optional<ControlledStateDTO> returned;
  const auto result = client.compute_with_target(input, {}, &returned);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::validation_failed));
  ASSERT_TRUE(returned);
  EXPECT_EQ(*returned, target);
}

TEST(ProcessContainedCandidateClientTest, CartesianDiagnosticWithoutJointTargetCrossesProcess) {
  auto fixture = make_fixture();
  fixture.model.native_scene_name = "inspect-preview-diagnostic";
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, {0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  auto input = request(fixture);
  CartesianPathDTO path;
  path.waypoints = {pose(fixture.reference_scene->forwardKinematics(
                        fixture.start, "tool0", "base")),
                    pose(fixture.reference_scene->forwardKinematics(
                        fixture.goal, "tool0", "base"))};
  path.max_translation_step_m = 0.005;
  path.max_rotation_step_rad = 0.05;
  input.motion = path;
  input.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  input.diagnostic_qualified_target.reset();
  input.planning_timeout_s = 2.0;
  std::optional<ControlledStateDTO> returned;
  const auto result = client.compute_with_target(input, {}, &returned);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::validation_failed));
  EXPECT_FALSE(returned);
}

// Planner settings are cell context: a retained planner takes new ones at
// Apply, and the next request plans in a worker started with them.
TEST(ProcessContainedCandidateClientTest,
     RetainedSettingsReplacementStartsTheNextWorkerWithThem) {
  auto fixture = make_fixture();
  const auto generation_counter =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-settings-generations-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(generation_counter, ignored);
  fixture.model.native_scene_name =
      "count-generations:" + generation_counter.string();
  auto process_config = config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH);
  process_config.require_retained_projection = true;
  const RoboPlanCandidateComputerConfig first_settings{0x1234U, 65'536U, 0.01};
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, first_settings, std::move(process_config));
  ASSERT_TRUE(client.select_retained_projection(projection()).ok());
  const auto generations = [&] {
    std::ifstream input(generation_counter);
    return std::string(std::istreambuf_iterator<char>(input), {});
  };
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(generations(), "g");

  // The same settings keep the running worker.
  ASSERT_TRUE(client.replace_retained_settings(first_settings).ok());
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(generations(), "g");

  // A new seed: the next request plans in a worker started with it.
  auto seeded = first_settings;
  seeded.rng_seed = 0x1235U;
  ASSERT_TRUE(client.replace_retained_settings(seeded).ok());
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(generations(), "gh");

  // A new collision-check step restarts it too, with the same seed.
  auto stepped = seeded;
  stepped.collision_check_step_rad = 0.02;
  ASSERT_TRUE(client.replace_retained_settings(stepped).ok());
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(generations(), "ghh");
  std::filesystem::remove(generation_counter, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     RetainedProjectionPinsAndReplacesOnlyItsExactWorkerGeneration) {
  auto fixture = make_fixture();
  const auto generation_counter =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-projection-generations-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(generation_counter, ignored);
  fixture.model.native_scene_name =
      "count-generations:" + generation_counter.string();
  auto process_config = config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));

  const auto unselected = client.compute(request(fixture), {});
  ASSERT_FALSE(unselected.ok());
  EXPECT_TRUE(core::HasReason(unselected.error(), core::ErrorReason::native_planner_projection_not_selected));
  EXPECT_FALSE(std::filesystem::exists(generation_counter));

  const auto first_projection = projection();
  const auto first_selection =
      client.select_retained_projection(first_projection);
  ASSERT_TRUE(first_selection.ok()) << core::ErrorJson(first_selection.error());
  const auto first = client.compute(request(fixture), {});
  ASSERT_TRUE(first.ok()) << core::ErrorJson(first.error());
  ASSERT_TRUE(std::filesystem::exists(generation_counter));
  EXPECT_EQ(std::filesystem::file_size(generation_counter), 1U);

  const auto repeated_selection =
      client.select_retained_projection(first_projection);
  ASSERT_TRUE(repeated_selection.ok()) << core::ErrorJson(repeated_selection.error());
  const auto repeated = client.compute(request(fixture), {});
  ASSERT_TRUE(repeated.ok()) << core::ErrorJson(repeated.error());
  EXPECT_EQ(std::filesystem::file_size(generation_counter), 1U);

  // New scene/world revisions and a contact allowance that relaxes no pair
  // project byte-identical worker content: the worker is kept.
  for (auto same_content : {projection(1U, 2U), projection(2U, 3U)}) {
    for (const bool allowed : {false, true}) {
      same_content.end_contact_pairs_allowed = allowed;
      const auto kept = client.select_retained_projection(same_content);
      ASSERT_TRUE(kept.ok()) << core::ErrorJson(kept.error());
      const auto planned = client.compute(request(fixture), {});
      ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
      EXPECT_EQ(planned.value().waypoints.back().positions_rad,
                first.value().waypoints.back().positions_rad);
      EXPECT_EQ(std::filesystem::file_size(generation_counter), 1U);
    }
  }

  // Different worker content: the scene body moved.
  const auto next_projection = projection(1U, 2U, false, std::nullopt, 101.0);
  const auto next_selection =
      client.select_retained_projection(next_projection);
  ASSERT_TRUE(next_selection.ok()) << core::ErrorJson(next_selection.error());
  const auto next = client.compute(request(fixture), {});
  ASSERT_TRUE(next.ok()) << core::ErrorJson(next.error());
  EXPECT_EQ(std::filesystem::file_size(generation_counter), 2U);

  auto invalid_projection = projection(2U, 3U);
  auto invalid_policy =
      std::make_shared<CollisionPolicySnapshot>(*invalid_projection.policy);
  invalid_policy->revision =
      CollisionPolicyRevision{2U, std::string(kDigestOne)};
  invalid_policy->allowed_touch_link_pairs = {
      CollisionPairId{CollisionBodyId(std::string(kComponentBodyId)),
                      CollisionBodyId("scene/absent/shape/0")}};
  invalid_projection.policy = std::move(invalid_policy);
  const auto rejected = client.select_retained_projection(invalid_projection);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(core::HasReason(rejected.error(), core::ErrorReason::native_planner_projection_selection_failed));
  EXPECT_EQ(std::filesystem::file_size(generation_counter), 2U);
  std::filesystem::remove(generation_counter, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerAcceptsProjectedWorldAndResolvedCollisionPolicy) {
  auto fixture = make_fixture();
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));

  const auto selected = client.select_retained_projection(projection());
  ASSERT_TRUE(selected.ok()) << core::ErrorJson(selected.error());
  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
  EXPECT_EQ(planned.value().waypoints.front().positions_rad,
            values(fixture.start));
  EXPECT_EQ(planned.value().waypoints.back().positions_rad,
            values(fixture.goal));
}

class ScopedDirectoryDescriptor final {
public:
  explicit ScopedDirectoryDescriptor(const std::filesystem::path &root) {
    // Like the host's inherited FD 9, keep the root above the descriptors
    // that worker spawn rewrites (protocol, package root, executable).
    const int opened = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (opened < 0) {
      throw std::runtime_error("could not open test scene content root");
    }
    descriptor_ = ::fcntl(opened, F_DUPFD_CLOEXEC, 10);
    static_cast<void>(::close(opened));
    if (descriptor_ < 0) {
      throw std::runtime_error("could not place test scene content root");
    }
  }

  ~ScopedDirectoryDescriptor() { static_cast<void>(::close(descriptor_)); }

  ScopedDirectoryDescriptor(const ScopedDirectoryDescriptor &) = delete;
  ScopedDirectoryDescriptor &
  operator=(const ScopedDirectoryDescriptor &) = delete;

  [[nodiscard]] int get() const noexcept { return descriptor_; }

private:
  int descriptor_{-1};
};

// The URI names the mesh only; no file exists at it anywhere. The worker
// reads the captured bytes from the content store by digest.
constexpr std::string_view kSceneMeshUri = "examples/x/meshes/a.obj";
constexpr std::string_view kAbsoluteSceneMeshUri =
    "/nonexistent-manyforge-scene/meshes/a.obj";
constexpr std::string_view kTriangleObj =
    "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
constexpr std::string_view kChangedTriangleObj =
    "v 0 0 0\nv 2 0 0\nv 0 2 0\nf 1 2 3\n";

void write_file(const std::filesystem::path &path, std::string_view bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  stream.flush();
  if (!stream.good()) {
    throw std::runtime_error("could not write test file");
  }
}

[[nodiscard]] std::string mesh_digest(std::string_view bytes) {
  return manyforge::content_identity::sha256_digest(bytes);
}

[[nodiscard]] RoboPlanCandidateProjectionDTO
scene_mesh_projection(const std::uint64_t revision, const std::string &uri,
                      const std::optional<std::string> &content_digest,
                      const std::vector<Vector3DTO> &scales = {
                          Vector3DTO{1.0, 1.0, 1.0}}) {
  CollisionWorldBody body;
  body.body_id = CollisionBodyId(std::string(kSceneBodyId));
  body.owner_kind = CollisionOwnerKind::kSceneResource;
  body.frame_id = "base";
  body.pose = identity_pose(100.0);
  for (const auto &scale : scales) {
    CollisionGeometryDescriptor geometry;
    geometry.body_id = body.body_id;
    geometry.owner_kind = body.owner_kind;
    geometry.geometry_kind = CollisionGeometryKind::kTriangleMesh;
    geometry.local_pose = identity_pose();
    geometry.source_uri = uri;
    geometry.source_hash = content_digest;
    geometry.mesh_scale = scale;
    body.geometries.push_back(std::move(geometry));
  }
  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "process-client-scene-mesh-projection";
  policy->revision = CollisionPolicyRevision{1U, std::string(kDigestZero)};
  policy->allowed_touch_link_pairs.push_back(projected_allowed_pair());
  auto world =
      CollisionWorldSnapshotBuilder()
          .set_publisher_id("process-client-scene-mesh-test")
          .set_revision_id(revision)
          .set_policy_overlay_content_hash(policy->revision.content_hash)
          .add_body(component_body())
          .add_body(std::move(body))
          .build_shared();
  if (!world.ok()) {
    throw std::runtime_error(core::ErrorJson(world.error()));
  }
  return RoboPlanCandidateProjectionDTO{
      ProjectionLeaseBindingDTO{
          ProjectionRevisionDTO{
              RetainedBundleId("retained-bundle-a"),
              GraphRevision("graph-revision-a"),
              SceneRevision{SceneId(std::string(kDigestZero)), revision,
                            ContentDigest(std::string(revision % 2U == 1U
                                                          ? kDigestZero
                                                          : kDigestOne))}},
          ProjectionLeaseId("process-client-scene-mesh-lease-" +
                            std::to_string(revision))},
      std::move(world.value()), std::move(policy)};
}

/// A package root and a separate scene content root (activation-root layout)
/// holding the captured triangle mesh in its raw-artifact store, below one
/// per-test temporary parent.
struct SeparatedSceneRoots final {
  explicit SeparatedSceneRoots(const std::string &name)
      : parent(std::filesystem::temp_directory_path() /
               ("manyforge-" + name + "-" + std::to_string(::getpid()))),
        package_root(parent / "package"), content_root(parent / "content") {
    std::error_code ignored;
    std::filesystem::remove_all(parent, ignored);
    std::filesystem::create_directories(package_root);
    store(kTriangleObj);
  }
  ~SeparatedSceneRoots() {
    std::error_code ignored;
    std::filesystem::remove_all(parent, ignored);
  }
  SeparatedSceneRoots(const SeparatedSceneRoots &) = delete;
  SeparatedSceneRoots &operator=(const SeparatedSceneRoots &) = delete;

  /// Stores `bytes` under their digest and returns the digest.
  std::string store(std::string_view bytes) const {
    const auto digest = mesh_digest(bytes);
    write_file(blob(digest), bytes);
    return digest;
  }
  [[nodiscard]] std::filesystem::path blob(const std::string &digest) const {
    return content_root / collision::scene_mesh_store_path(digest);
  }

  std::filesystem::path parent;
  std::filesystem::path package_root;
  std::filesystem::path content_root;
};

[[nodiscard]] ProcessContainedCandidateClientConfig
scene_mesh_config(const std::filesystem::path &worker,
                  const std::optional<int> content_root_fd,
                  const std::optional<int> package_root_fd = 6) {
  auto process_config = config(worker);
  process_config.require_retained_projection = true;
  process_config.retained_package_root_fd = package_root_fd;
  process_config.scene_content_root_fd = content_root_fd;
  return process_config;
}

TEST(ProcessContainedCandidateClientTest,
     RetainedWorkerReadsSceneMeshByDigestBelowTheContentRootDescriptor) {
  auto fixture = make_fixture();
  SeparatedSceneRoots roots("worker-scene-root");
  ASSERT_FALSE(std::filesystem::exists(roots.package_root / "examples"));
  ScopedPackageRootDescriptor package_root(roots.package_root);
  ScopedDirectoryDescriptor content_root(roots.content_root);
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      scene_mesh_config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH,
                        content_root.get()));
  const std::vector<Vector3DTO> scales{Vector3DTO{1.0, 1.0, 1.0},
                                       Vector3DTO{1.0, 1.5, 1.15}};
  const auto digest = mesh_digest(kTriangleObj);

  const auto selected = client.select_retained_projection(
      scene_mesh_projection(1U, std::string(kSceneMeshUri), digest, scales));
  ASSERT_TRUE(selected.ok()) << core::ErrorJson(selected.error());
  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());

  // An absolute URI follows the same rule: read by digest, never opened.
  const auto absolute = client.select_retained_projection(scene_mesh_projection(
      2U, std::string(kAbsoluteSceneMeshUri), digest, scales));
  ASSERT_TRUE(absolute.ok()) << core::ErrorJson(absolute.error());
  const auto absolute_planned = client.compute(request(fixture), {});
  ASSERT_TRUE(absolute_planned.ok()) << core::ErrorJson(absolute_planned.error());

  // Rename the content root and put an empty tree at its old path. The
  // descriptor still names the original directory and its exact bytes.
  std::filesystem::rename(roots.content_root,
                          roots.parent / "content-displaced");
  std::filesystem::create_directories(roots.content_root);
  const auto reselected = client.select_retained_projection(
      scene_mesh_projection(3U, std::string(kSceneMeshUri), digest, scales));
  ASSERT_TRUE(reselected.ok()) << core::ErrorJson(reselected.error());
  const auto replanned = client.compute(request(fixture), {});
  ASSERT_TRUE(replanned.ok()) << core::ErrorJson(replanned.error());
}

TEST(ProcessContainedCandidateClientTest,
     RetainedWorkerUsesTheNewDigestForTheSameUriWithoutAPin) {
  auto fixture = make_fixture();
  SeparatedSceneRoots roots("worker-scene-content");
  const auto changed_digest = roots.store(kChangedTriangleObj);
  ScopedPackageRootDescriptor package_root(roots.package_root);
  ScopedDirectoryDescriptor content_root(roots.content_root);
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      scene_mesh_config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH,
                        content_root.get()));

  ASSERT_TRUE(client
                  .select_retained_projection(scene_mesh_projection(
                      1U, std::string(kSceneMeshUri),
                      mesh_digest(kTriangleObj)))
                  .ok());
  const auto first = client.compute(request(fixture), {});
  ASSERT_TRUE(first.ok()) << core::ErrorJson(first.error());

  // Same URI captured again with other bytes (a re-Apply): the next worker
  // generation loads the new content; nothing is pinned per URI.
  ASSERT_TRUE(client
                  .select_retained_projection(scene_mesh_projection(
                      2U, std::string(kSceneMeshUri), changed_digest))
                  .ok());
  const auto second = client.compute(request(fixture), {});
  ASSERT_TRUE(second.ok()) << core::ErrorJson(second.error());
}

TEST(ProcessContainedCandidateClientTest,
     RetainedWorkerRefusesUnavailableOrMismatchedSceneMeshContent) {
  auto fixture = make_fixture();
  SeparatedSceneRoots roots("worker-scene-refusals");
  ScopedPackageRootDescriptor package_root(roots.package_root);
  ScopedDirectoryDescriptor content_root(roots.content_root);
  const auto digest = mesh_digest(kTriangleObj);
  // The projection's refusal is typed; the caught explanation travels with it
  // as its outside text.
  const auto refused = [](const Result<void> &result,
                          std::string_view explanation) {
    ASSERT_FALSE(result.ok());
    EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::native_planner_projection_selection_failed));
    ASSERT_TRUE(result.error().external_text != nullptr);
    EXPECT_NE(result.error().external_text->text.find(explanation),
              std::string::npos)
        << result.error().external_text->text;
  };
  const auto worker_refused = [&](ProcessContainedRoboPlanCandidateClient &client,
                                  const RoboPlanCandidateProjectionDTO &selected) {
    ASSERT_TRUE(client.select_retained_projection(selected).ok());
    const auto planned = client.compute(request(fixture), {});
    ASSERT_FALSE(planned.ok());
    // The worker's own refusal arrives typed, naming the mesh.
    EXPECT_EQ(planned.error().code,
              std::string(to_string(ErrorCode::kPlanningFailed)));
    EXPECT_TRUE(core::HasReason(planned.error(), core::ErrorReason::scene_mesh_unavailable));
    EXPECT_NE(planning_failure(planned.error())->mesh.find(kSceneMeshUri),
              std::string::npos)
        << planning_failure(planned.error())->mesh;
  };

  {
    // No content root descriptor: fail closed, even though the package root
    // descriptor is configured.
    ProcessContainedRoboPlanCandidateClient unconfigured(
        fixture.model, fixture.binding,
        RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
        scene_mesh_config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH,
                          std::nullopt));
    refused(unconfigured.select_retained_projection(
                scene_mesh_projection(1U, std::string(kSceneMeshUri), digest)),
            "has no scene content root");
  }

  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      scene_mesh_config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH,
                        content_root.get()));
  // A scene mesh without its captured digest never reaches the worker.
  refused(client.select_retained_projection(
              scene_mesh_projection(2U, std::string(kSceneMeshUri), std::nullopt)),
          "has no captured content digest");

  // A digest whose blob is missing from the store.
  worker_refused(client, scene_mesh_projection(3U, std::string(kSceneMeshUri),
                                               mesh_digest(kChangedTriangleObj)));
  // A blob whose bytes do not match its digest.
  const auto forged = mesh_digest("not the stored bytes");
  write_file(roots.blob(forged), kTriangleObj);
  worker_refused(client,
                 scene_mesh_projection(4U, std::string(kSceneMeshUri), forged));

  // A worker walks below its own descriptor: a blob replaced by a symlink is
  // refused by a worker that has to load it.
  ASSERT_TRUE(client
                  .select_retained_projection(scene_mesh_projection(
                      5U, std::string(kSceneMeshUri), digest))
                  .ok());
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  const auto blob = roots.blob(digest);
  std::filesystem::rename(blob, roots.parent / "original.blob");
  std::filesystem::create_symlink(roots.parent / "original.blob", blob);
  ProcessContainedRoboPlanCandidateClient fresh(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      scene_mesh_config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH,
                        content_root.get()));
  worker_refused(fresh,
                 scene_mesh_projection(6U, std::string(kSceneMeshUri), digest));
}

TEST(ProcessContainedCandidateClientTest,
     RetainedWorkerMapsAlternateSourceDescriptorsToReservedWorkerFds) {
  auto fixture = make_fixture();
  SeparatedSceneRoots roots("worker-fd-alt");
  ScopedPackageRootDescriptor package_root(roots.package_root);
  ScopedDuplicatePackageRootDescriptor alternate_package_root(6);
  ScopedDirectoryDescriptor opened_content_root(roots.content_root);
  ScopedDuplicatePackageRootDescriptor alternate_content_root(
      opened_content_root.get());

  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      scene_mesh_config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH,
                        alternate_content_root.get(),
                        alternate_package_root.get()));
  ASSERT_TRUE(client
                  .select_retained_projection(scene_mesh_projection(
                      1U, std::string(kSceneMeshUri), mesh_digest(kTriangleObj)))
                  .ok());
  std::filesystem::rename(roots.content_root,
                          roots.parent / "content-displaced");
  ASSERT_TRUE(std::filesystem::create_directory(roots.content_root));
  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerAppliesCarriedObjectTouchPolicyWithoutNativeSelfPair) {
  auto fixture = make_fixture();
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));

  const auto selected = client.select_retained_projection(
      projection(1U, 1U, true));
  ASSERT_TRUE(selected.ok()) << core::ErrorJson(selected.error());
  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
  EXPECT_EQ(planned.value().waypoints.front().positions_rad,
            values(fixture.start));
  EXPECT_EQ(planned.value().waypoints.back().positions_rad,
            values(fixture.goal));
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerPreservesAProjectedPoseRelativeToANonJointFrame) {
  auto fixture = make_fixture();
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));

  const auto selected =
      client.select_retained_projection(frame_relative_collision_projection(fixture));
  ASSERT_TRUE(selected.ok()) << core::ErrorJson(selected.error());
  const auto planned = client.compute(request(fixture), {});
  ASSERT_FALSE(planned.ok());
  EXPECT_TRUE(core::HasReason(planned.error(), core::ErrorReason::native_start_state_collision));
  EXPECT_NE(planning_failure(planned.error())->collision_body_a.find(
                "manyforge_scene_"),
            std::string::npos);
  EXPECT_NE(planning_failure(planned.error())->collision_body_b.find(
                "manyforge_scene_"),
            std::string::npos);
  EXPECT_NE(core::ErrorJson(planned.error()).find("manyforge_scene_"),
            std::string::npos);
}

TEST(ProcessContainedCandidateClientTest,
     DiagnosticPlanAndIkDoNotChangeSharedWorldCollisionPolicy) {
  auto fixture = make_fixture();
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, {0x1234U, 65'536U, 0.01}, process_config);
  ASSERT_TRUE(client.select_retained_projection(frame_relative_collision_projection(fixture)).ok());
  auto input = request(fixture);
  const auto before = client.compute(input, {});
  ASSERT_FALSE(before.ok());
  ASSERT_TRUE(
      core::HasReason(before.error(), core::ErrorReason::native_start_state_collision));
  auto target = state(fixture);
  target.positions.clear();
  for (double position : values(fixture.goal))
    target.positions.emplace_back(AngularPositionDTO{position});
  input.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
  input.diagnostic_qualified_target = target;
  input.planning_timeout_s = 10.0;
  const auto diagnostic = client.compute(input, {});
  ASSERT_TRUE(diagnostic.ok()) << core::ErrorJson(diagnostic.error());
  EXPECT_EQ(diagnostic.value().waypoints.back().positions_rad, values(fixture.goal));
  const auto goal_pose = pose(fixture.reference_scene->forwardKinematics(fixture.goal, "tool0", "base"));
  const auto ik = client.solve_ik_diagnostic(goal_pose, fixture.binding.permitted_frames[0],
      fixture.binding.permitted_frames[1], state(fixture), 10.0, TolerancesDTO{1e-4, 5e-3, 1e-2}, {});
  ASSERT_TRUE(ik.ok()) << core::ErrorJson(ik.error());
  const auto after = client.compute(request(fixture), {});
  ASSERT_FALSE(after.ok());
  EXPECT_EQ(after.error().reason, before.error().reason);
  EXPECT_EQ(planning_failure(after.error())->collision_body_a,
            planning_failure(before.error())->collision_body_a);
  EXPECT_EQ(planning_failure(after.error())->collision_body_b,
            planning_failure(before.error())->collision_body_b);
}

// A retained planner keeps its worker client across an Apply whose candidate
// carries another whole-cell planning model. The replaced model, not the
// worker's first one, must define what the next plan collides with.
TEST(ProcessContainedCandidateClientTest,
     ReplacedRetainedModelDefinesTheNextWorkerCollisionWorld) {
  auto fixture = make_fixture();
  const auto goal_tool =
      fixture.reference_scene->forwardKinematics(fixture.goal, "tool0");
  const auto model_root =
      std::filesystem::temp_directory_path() /
      ("manyforge-replaced-model-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove_all(model_root, ignored);
  std::filesystem::create_directories(model_root);
  auto urdf = roboplan::loadTextFile(fixture.model.urdf_path);
  const auto robot_end = urdf.rfind("</robot>");
  ASSERT_NE(robot_end, std::string::npos);
  std::ostringstream obstacle;
  obstacle << "  <link name=\"replacement_obstacle\">\n"
              "    <collision><geometry><sphere radius=\"0.08\"/></geometry>"
              "</collision>\n  </link>\n"
              "  <joint name=\"replacement_obstacle_joint\" type=\"fixed\">\n"
              "    <parent link=\"world\"/>\n"
              "    <child link=\"replacement_obstacle\"/>\n"
              "    <origin rpy=\"0 0 0\" xyz=\""
           << goal_tool(0, 3) << ' ' << goal_tool(1, 3) << ' '
           << goal_tool(2, 3) << "\"/>\n  </joint>\n";
  urdf.insert(robot_end, obstacle.str());
  auto replacement = fixture.model;
  replacement.urdf_path = model_root / "replacement.urdf";
  {
    std::ofstream output(replacement.urdf_path);
    output << urdf;
  }
  const auto replacement_scene = make_roboplan_scene(RoboPlanSceneInput{
      "replacement-reference", urdf,
      roboplan::loadTextFile(replacement.srdf_path), replacement.package_paths,
      replacement.joint_limits});
  ASSERT_FALSE(replacement_scene->hasCollisions(fixture.start));
  ASSERT_TRUE(replacement_scene->hasCollisions(fixture.goal));

  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));
  ASSERT_TRUE(client.select_retained_projection(projection()).ok());
  const auto first = client.compute(request(fixture), {});
  ASSERT_TRUE(first.ok()) << core::ErrorJson(first.error());

  const auto replaced = client.replace_retained_model(replacement);
  ASSERT_TRUE(replaced.ok()) << core::ErrorJson(replaced.error());
  const auto unselected = client.compute(request(fixture), {});
  ASSERT_FALSE(unselected.ok());
  EXPECT_TRUE(core::HasReason(unselected.error(), core::ErrorReason::native_planner_projection_not_selected));
  ASSERT_TRUE(client.select_retained_projection(projection()).ok());
  const auto blocked = client.compute(request(fixture), {});
  EXPECT_FALSE(blocked.ok());

  ASSERT_TRUE(client.replace_retained_model(fixture.model).ok());
  ASSERT_TRUE(client.select_retained_projection(projection()).ok());
  const auto restored = client.compute(request(fixture), {});
  ASSERT_TRUE(restored.ok()) << core::ErrorJson(restored.error());
  EXPECT_EQ(restored.value().waypoints.back().positions_rad,
            values(fixture.goal));

  auto projected = replacement;
  projected.geometries.push_back(RoboPlanWorkerGeometryDTO{
      "projected", "base", BoxShapeDTO{{0.1, 0.1, 0.1}}, identity_pose(),
      std::nullopt});
  const auto rejected = client.replace_retained_model(projected);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(core::HasReason(rejected.error(), core::ErrorReason::native_planner_model_replacement_invalid));
  std::filesystem::remove_all(model_root, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     FixedModelClientCannotReplaceItsModel) {
  auto fixture = make_fixture();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  const auto rejected = client.replace_retained_model(fixture.model);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(core::HasReason(rejected.error(), core::ErrorReason::native_planner_model_replacement_unavailable));
}

TEST(ProcessContainedCandidateClientTest,
     UnansweredCancellationKillsGenerationAndNextRequestRespawns) {
  // Fallback: this worker never answers, so the client kills it once
  // request_transport_grace has passed after the cancel.
  auto fixture = make_fixture();
  const auto marker =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-generation-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
  fixture.model.native_scene_name = marker.string();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));

  std::stop_source first_stop;
  auto first = std::async(std::launch::async, [&] {
    return client.compute(request(fixture), first_stop.get_token());
  });
  const auto marker_deadline = std::chrono::steady_clock::now() + 2s;
  while (!std::filesystem::exists(marker) &&
         std::chrono::steady_clock::now() < marker_deadline) {
    std::this_thread::sleep_for(5ms);
  }
  if (!std::filesystem::exists(marker)) {
    first_stop.request_stop();
    static_cast<void>(first.wait_for(2s));
  }
  ASSERT_TRUE(std::filesystem::exists(marker));
  const auto concurrent = client.compute(request(fixture), {});
  ASSERT_FALSE(concurrent.ok());
  EXPECT_TRUE(core::HasReason(concurrent.error(), core::ErrorReason::native_planner_concurrent_request_rejected));
  const auto cancelled_at = std::chrono::steady_clock::now();
  first_stop.request_stop();
  ASSERT_EQ(first.wait_for(2s), std::future_status::ready);
  const auto cancelled = first.get();
  ASSERT_FALSE(cancelled.ok());
  EXPECT_TRUE(core::HasReason(cancelled.error(), core::ErrorReason::planning_cancelled_by_interrupt));
  // No answer from the worker: no cause, and not before the grace.
  EXPECT_TRUE(cancelled.error().cause == nullptr);
  EXPECT_GE(std::chrono::steady_clock::now() - cancelled_at, 250ms);

  const auto recovered = client.compute(request(fixture), {});
  ASSERT_TRUE(recovered.ok()) << core::ErrorJson(recovered.error());
  EXPECT_EQ(recovered.value().resources, fixture.binding.resources);
  EXPECT_EQ(recovered.value().waypoints.back().positions_rad,
            values(fixture.goal));
  std::filesystem::remove(marker, ignored);
}

[[nodiscard]] std::string read_text(const std::filesystem::path &path) {
  std::ifstream stream(path);
  std::stringstream text;
  text << stream.rdbuf();
  return text.str();
}

TEST(ProcessContainedCandidateClientTest,
     CooperativeCancelIsAnsweredAndTheWarmWorkerServesTheNextRequest) {
  // OD-603: a cancelled preparation is answered by its worker, which stays
  // warm, so the Stop's planning that follows needs no new worker. The
  // cancel word still names the cancelled request while the next ones run:
  // a cancel for an older request number never stops a newer one.
  auto fixture = make_fixture();
  const auto events =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-cooperative-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(events, ignored);
  fixture.model.native_scene_name = "cooperative-cancel:" + events.string();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));

  std::stop_source preparation_stop;
  auto preparation = std::async(std::launch::async, [&] {
    return client.compute(request(fixture), preparation_stop.get_token());
  });
  const auto planning_deadline = std::chrono::steady_clock::now() + 2s;
  while (read_text(events) != "start\nplanning\n" &&
         std::chrono::steady_clock::now() < planning_deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_EQ(read_text(events), "start\nplanning\n");
  preparation_stop.request_stop();
  ASSERT_EQ(preparation.wait_for(2s), std::future_status::ready);
  const auto cancelled = preparation.get();
  ASSERT_FALSE(cancelled.ok());
  EXPECT_TRUE(core::HasReason(cancelled.error(),
                              core::ErrorReason::planning_cancelled_by_interrupt));
  // The worker's own answer is the cause; a killed worker gives none.
  ASSERT_TRUE(cancelled.error().cause != nullptr);
  EXPECT_TRUE(cancelled.error().cause->reason ==
              core::ErrorReason::planning_cancelled_by_interrupt);

  // The Stop's planning: served at once by the same worker generation.
  const auto stop_plan = client.compute(request(fixture), {});
  ASSERT_TRUE(stop_plan.ok()) << core::ErrorJson(stop_plan.error());
  EXPECT_EQ(stop_plan.value().waypoints.back().positions_rad,
            values(fixture.goal));
  const auto next = client.compute(request(fixture), {});
  ASSERT_TRUE(next.ok()) << core::ErrorJson(next.error());
  EXPECT_EQ(read_text(events), "start\nplanning\n");
  std::filesystem::remove(events, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerAnswersACancelInsideRrtAndStaysWarm) {
  // RRT* without fast return spends its whole 5 s budget when the direct
  // path is blocked; the cancel stops it inside the RRT loop (patch 0020).
  auto fixture = make_fixture();
  const Eigen::VectorXd middle = 0.5 * (fixture.start + fixture.goal);
  const Eigen::Matrix4d at_middle =
      fixture.reference_scene->forwardKinematics(middle, "tool0", "base");
  const auto added = fixture.reference_scene->addSphereGeometry(
      "blocking_sphere", "base", roboplan::Sphere(0.05), at_middle,
      Eigen::Vector4d(0.5, 0.5, 0.5, 1.0));
  ASSERT_TRUE(added.has_value()) << added.error();
  ASSERT_FALSE(fixture.reference_scene->hasCollisions(fixture.start));
  ASSERT_FALSE(fixture.reference_scene->hasCollisions(fixture.goal));
  ASSERT_TRUE(fixture.reference_scene->hasCollisions(middle));
  fixture.model.geometries.push_back(RoboPlanWorkerGeometryDTO{
      "blocking_sphere", "base", SphereShapeDTO{0.05}, pose(at_middle),
      std::nullopt});
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH));
  // Warm the worker first.
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());

  auto searching = request(fixture);
  searching.planning_timeout_s = 5.0;
  searching.planner.optimize = PlannerOptimizeDTO::kRrtStar;
  searching.planner.max_nodes = 200'000U;
  const auto started = std::chrono::steady_clock::now();
  std::stop_source preparation_stop;
  auto preparation = std::async(std::launch::async, [&] {
    return client.compute(searching, preparation_stop.get_token());
  });
  std::this_thread::sleep_for(200ms);
  const auto cancel_begin = std::chrono::steady_clock::now();
  preparation_stop.request_stop();
  ASSERT_EQ(preparation.wait_for(3s), std::future_status::ready);
  const auto cancelled = preparation.get();
  const auto cancel_end = std::chrono::steady_clock::now();
  EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
  ASSERT_FALSE(cancelled.ok());
  EXPECT_TRUE(core::HasReason(cancelled.error(),
                              core::ErrorReason::planning_cancelled_by_interrupt));
  ASSERT_TRUE(cancelled.error().cause != nullptr);
  EXPECT_TRUE(cancelled.error().cause->reason ==
              core::ErrorReason::planning_cancelled_by_interrupt);

  const auto next_request = request(fixture);
  const auto plan_begin = std::chrono::steady_clock::now();
  const auto stop_plan = client.compute(next_request, {});
  const auto plan_end = std::chrono::steady_clock::now();
  const auto ns = [](const auto elapsed) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
  };
  std::cout << "real rrt_star cancel_to_get_ns " << ns(cancel_end - cancel_begin)
            << " next_compute_ns " << ns(plan_end - plan_begin) << '\n';
  ASSERT_TRUE(stop_plan.ok()) << core::ErrorJson(stop_plan.error());
}

TEST(ProcessContainedCandidateClientTest,
     StopRequestedBeforeTheRequestRegistersCancelsOnlyThatRequest) {
  // OD-603, the formerly open window: the Stop lands before the client has
  // registered the request (its token is already stopped when compute() is
  // entered). The request still ends cancelled, before anything is sent, and
  // the stop reaches no later request. The worker started for it stays warm.
  auto fixture = make_fixture();
  const auto starts =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-early-stop-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(starts, ignored);
  fixture.model.native_scene_name = "record-mesh-starts:" + starts.string();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));

  std::stop_source stop;
  stop.request_stop();
  const auto cancelled = client.compute(request(fixture), stop.get_token());
  ASSERT_FALSE(cancelled.ok());
  EXPECT_TRUE(core::HasReason(cancelled.error(),
                              core::ErrorReason::planning_cancelled_by_interrupt));
  // Never sent, so there is no worker answer to carry.
  EXPECT_TRUE(cancelled.error().cause == nullptr);

  const auto next = client.compute(request(fixture), {});
  ASSERT_TRUE(next.ok()) << core::ErrorJson(next.error());
  EXPECT_EQ(next.value().waypoints.back().positions_rad, values(fixture.goal));
  // One worker start (no meshes: an empty line): the next request found it warm.
  EXPECT_EQ(read_text(starts), "\n");
  std::filesystem::remove(starts, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     TimeoutKillsGenerationAndNextRequestRespawns) {
  auto fixture = make_fixture();
  const auto marker =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-timeout-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
  fixture.model.native_scene_name = marker.string();
  auto process_config = config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH);
  process_config.request_transport_grace = 10ms;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));

  auto timed_request = request(fixture);
  timed_request.planning_timeout_s = 0.025;
  const auto timed_out = client.compute(timed_request, {});
  ASSERT_FALSE(timed_out.ok());
  EXPECT_TRUE(core::HasReason(timed_out.error(), core::ErrorReason::planning_timeout));

  const auto recovered = client.compute(request(fixture), {});
  ASSERT_TRUE(recovered.ok()) << core::ErrorJson(recovered.error());
  EXPECT_EQ(recovered.value().waypoints.back().positions_rad,
            values(fixture.goal));
  std::filesystem::remove(marker, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     PreviousProtocolVersionIsRejectedDuringInitialization) {
  auto fixture = make_fixture();
  fixture.model.native_scene_name = "old-protocol";
  try {
    ProcessContainedRoboPlanCandidateClient client(
        fixture.model, fixture.binding,
        RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
        config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
    FAIL() << "The eager worker initialization accepted the old protocol";
  } catch (const std::runtime_error &failure) {
    EXPECT_STREQ(failure.what(),
                 "worker response has an invalid magic or version");
  }
}

TEST(ProcessContainedCandidateClientTest,
     MovingTransactionUsesWholeBudgetInsteadOfSuffixPlanningCap) {
  auto fixture = make_fixture();
  const auto marker =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-moving-budget-" + std::to_string(::getpid()));
  // An existing marker selects the fake worker's immediate-response branch.
  {
    std::ofstream existing(marker);
    ASSERT_TRUE(existing.good());
  }
  fixture.model.native_scene_name = marker.string();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  auto input = moving_request(fixture, 3.0);
  input.planning_timeout_s = 0.000001;
  const auto result = client.compute(input, {});
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(result.value().waypoints.back().positions_rad,
            values(fixture.goal));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     MovingPlanningCapCarriesOneAbsoluteDeadlineThroughTheProcessBoundary) {
  auto fixture = make_fixture();
  fixture.model.native_scene_name = "inspect-moving-planning-budget";
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  auto input = moving_request(fixture, 12.0);
  input.moving_replacement->remaining_planning_budget_s = 10.0;
  // The fake peer checks both decremented budgets, their unchanged difference,
  // and the absolute deadline against its own same-host steady clock.
  const auto result = client.compute(input, {});
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(result.value().waypoints.back().positions_rad, values(fixture.goal));
}

TEST(ProcessContainedCandidateClientTest,
     MovingPlanningCapConsumedByLocalTransportSetupDoesNotRestartInWorker) {
  auto fixture = make_fixture();
  fixture.model.native_scene_name = "inspect-moving-planning-budget";
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  auto input = moving_request(fixture, 3.0);
  input.moving_replacement->remaining_planning_budget_s = 1e-300;
  const auto expired = client.compute(input, {});
  ASSERT_FALSE(expired.ok());
  EXPECT_TRUE(core::HasReason(expired.error(), core::ErrorReason::planning_timeout));
}

TEST(ProcessContainedCandidateClientTest,
     InvalidMovingBudgetsFailBeforeStartingWorker) {
  auto fixture = make_fixture();
  auto process_config = config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH);
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));
  for (const double budget :
       {0.0, -1.0, std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::max()}) {
    const auto result = client.compute(moving_request(fixture, budget), {});
    ASSERT_FALSE(result.ok());
    EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::native_planner_worker_protocol_failure));
  }
}

TEST(ProcessContainedCandidateClientTest,
     MovingWholeBudgetExpiresWithoutTransportGrace) {
  auto fixture = make_fixture();
  const auto marker =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-moving-timeout-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
  fixture.model.native_scene_name = marker.string();
  auto process_config = config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH);
  process_config.request_transport_grace = 5s;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));
  auto input = moving_request(fixture, 0.025);
  input.planning_timeout_s = 3.0;
  std::stop_source stop;
  auto result = std::async(std::launch::async,
                           [&] { return client.compute(input, stop.get_token()); });
  const auto ready = result.wait_for(2s);
  if (ready != std::future_status::ready) {
    stop.request_stop();
  }
  ASSERT_EQ(ready, std::future_status::ready);
  const auto expired = result.get();
  ASSERT_FALSE(expired.ok());
  EXPECT_TRUE(core::HasReason(expired.error(), core::ErrorReason::planning_timeout));
  EXPECT_FALSE(planning_job(expired.error())->failure_stage.empty());
  EXPECT_GT(*planning_job(expired.error())->worker_request_elapsed_ns, 0U);
  EXPECT_TRUE(planning_job(expired.error())->worker_lock_wait_ns.has_value());
  EXPECT_TRUE(planning_job(expired.error())->worker_pid.has_value());
  std::filesystem::remove(marker, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     MovingPrefixKeepsExistingFourMiBRequestBound) {
  auto fixture = make_fixture();
  const auto marker =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-moving-oversize-" + std::to_string(::getpid()));
  {
    std::ofstream existing(marker);
    ASSERT_TRUE(existing.good());
  }
  fixture.model.native_scene_name = marker.string();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  auto input = moving_request(fixture, 3.0);
  input.moving_replacement->source_prefix_trajectory.joint_names[0] =
      std::string(4U * 1024U * 1024U, 'x');
  const auto result = client.compute(input, {});
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(core::HasReason(result.error(), core::ErrorReason::native_planner_worker_protocol_failure));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     UnexpectedWorkerExitIsContainedAndNextRequestRespawns) {
  auto fixture = make_fixture();
  const auto marker = std::filesystem::temp_directory_path() /
                      ("manyforge-worker-crash-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
  fixture.model.native_scene_name = "crash-once:" + marker.string();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));

  const auto crashed = client.compute(request(fixture), {});
  ASSERT_FALSE(crashed.ok());
  EXPECT_TRUE(core::HasReason(crashed.error(), core::ErrorReason::native_planner_worker_unavailable));

  const auto recovered = client.compute(request(fixture), {});
  ASSERT_TRUE(recovered.ok()) << core::ErrorJson(recovered.error());
  EXPECT_EQ(recovered.value().waypoints.back().positions_rad,
            values(fixture.goal));
  std::filesystem::remove(marker, ignored);
}

// One modeled rotating tool: two disjoint 10mm spheres at radii 0.1/0.2m.
// At q=0.5 the selected object is 19mm from the chosen tool sphere, so the
// endpoint penetrates by 1mm. The planner projection alone permits this pair;
// the final coordinator still owns terminal-window and penetration checks.
[[nodiscard]] ProcessFixture
make_contact_fixture(const std::filesystem::path &root) {
  auto fixture = make_fixture();
  const std::string urdf = R"(<robot name="contact_tool">
<link name="base"/><link name="rotor"/>
<joint name="spin" type="revolute"><parent link="base"/><child link="rotor"/>
<axis xyz="0 0 1"/><limit lower="-1" upper="1" effort="1" velocity="1"/></joint>
<link name="finger"><collision><geometry><sphere radius="0.01"/></geometry></collision></link>
<joint name="finger_mount" type="fixed"><parent link="rotor"/><child link="finger"/><origin xyz="0.1 0 0"/></joint>
<link name="palm"><collision><geometry><sphere radius="0.01"/></geometry></collision></link>
<joint name="palm_mount" type="fixed"><parent link="rotor"/><child link="palm"/><origin xyz="0.2 0 0"/></joint>
</robot>)";
  const std::string srdf =
      R"(<robot name="contact_tool"><group name="arm"><joint name="spin"/></group></robot>)";
  write_file(root / "tool.urdf", urdf);
  write_file(root / "tool.srdf", srdf);
  fixture.model = RoboPlanWorkerModelDTO{
      "contact-tool",
      root / "tool.urdf",
      root / "tool.srdf",
      {root},
      {RoboPlanJointLimitInput{"spin",
                               std::vector<double>{-1.0},
                               std::vector<double>{1.0},
                               {1.0},
                               std::vector<double>{2.0}}},
      {},
      {}};
  fixture.binding.resources = {ResourceId("resource/spin")};
  fixture.binding.compiled_joint_names = {"spin"};
  std::get<ResolvedComponentModelFrameDTO>(fixture.binding.permitted_frames[1])
      .compiled_frame_name = "finger";
  fixture.start = Eigen::VectorXd::Constant(1, 0.0);
  fixture.goal = Eigen::VectorXd::Constant(1, 0.5);
  fixture.reference_scene = make_roboplan_scene(RoboPlanSceneInput{
      "contact-reference", urdf, srdf, {root}, fixture.model.joint_limits});
  return fixture;
}

/// A world with a finger, a palm and one object, and a policy with the named
/// end-window contact rule (`finger-contact` or `palm-contact` against
/// `probe-object`; any other name: no rule). Without a name the policy has
/// the finger rule but the projection does not allow end-window contact
/// pairs, as for IK.
[[nodiscard]] RoboPlanCandidateProjectionDTO
contact_projection(const std::optional<std::string> &active_rule,
                   const std::string &object_id = "probe-object",
                   const bool at_palm = false,
                   const bool include_second_object = false) {
  const auto robot_body = [](const std::string &link) {
    CollisionWorldBody body;
    body.body_id = CollisionBodyId("component/component-a/model/model-a/body/" +
                                   link + "/collision/0");
    body.owner_kind = CollisionOwnerKind::kComponentModelBody;
    body.frame_id = link;
    body.pose = identity_pose();
    auto geometry = box_geometry(body.body_id, body.owner_kind);
    geometry.geometry_kind = CollisionGeometryKind::kSphere;
    geometry.box_dimensions_m.reset();
    geometry.sphere_radius_m = 0.01;
    body.geometries.push_back(std::move(geometry));
    return body;
  };
  const auto object_body = [&](const std::string &id, bool inside = false) {
    CollisionWorldBody body;
    body.body_id = CollisionBodyId("scene/" + id + "/shape/0");
    body.owner_kind = CollisionOwnerKind::kSceneResource;
    body.frame_id = "base";
    const double radius = (at_palm ? 0.2 : 0.1) + (inside ? -0.019 : 0.019);
    body.pose = {{radius * std::cos(0.5), radius * std::sin(0.5), 0.0},
                 {0.0, 0.0, 0.0, 1.0}};
    auto geometry = box_geometry(body.body_id, body.owner_kind);
    geometry.geometry_kind = CollisionGeometryKind::kSphere;
    geometry.box_dimensions_m.reset();
    geometry.sphere_radius_m = 0.01;
    body.geometries.push_back(std::move(geometry));
    return body;
  };
  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "operation-contact-projection";
  policy->revision = CollisionPolicyRevision{1U, std::string(kDigestZero)};
  const std::string rule = active_rule.value_or("finger-contact");
  if (object_id == "probe-object" &&
      (rule == "finger-contact" || rule == "palm-contact")) {
    policy->contact_rules = {CollisionPairContactRule{
        CollisionPairId{
            robot_body(rule == "finger-contact" ? "finger" : "palm").body_id,
            object_body("probe-object").body_id},
        rule, CollisionContactRule{0.001, 0.8, std::nullopt}}};
  }
  auto builder =
      CollisionWorldSnapshotBuilder()
          .set_publisher_id("operation-contact-test")
          .set_revision_id(1U)
          .set_policy_overlay_content_hash(policy->revision.content_hash);
  builder.add_body(robot_body("finger"));
  builder.add_body(robot_body("palm"));
  builder.add_body(object_body(object_id));
  if (include_second_object)
    builder.add_body(object_body("probe-object-extra", true));
  auto world = builder.build_shared();
  if (!world.ok())
    throw std::runtime_error(core::ErrorJson(world.error()));
  return {projection().projection_binding, std::move(world.value()),
          std::move(policy), active_rule.has_value()};
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerContactSelectionAllowsOneMillimetreGoalAndDoesNotLeak) {
  SeparatedSceneRoots roots("contact-selected");
  auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  auto selected = contact_projection("finger-contact");
  const auto base_from_finger = fixture.reference_scene->forwardKinematics(
      fixture.goal, "finger", "base");
  const Eigen::Vector3d object_center{0.119 * std::cos(0.5),
                                      0.119 * std::sin(0.5), 0.0};
  EXPECT_NEAR(0.02 -
                  (base_from_finger.block<3, 1>(0, 3) - object_center).norm(),
              0.001, 1e-12);
  ASSERT_TRUE(client.select_retained_projection(selected).ok());
  auto result = client.compute(request(fixture), {});
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
  EXPECT_EQ(result.value().waypoints.back().positions_rad,
            values(fixture.goal));

  // Same world/policy identity: only the move's contact rules change. A
  // cached contact allowance must not leak to another rule, a move without
  // one, or a request that does not allow end-window contact pairs.
  for (const auto &id : {std::optional<std::string>("palm-contact"),
                         std::optional<std::string>("absent-rule"),
                         std::optional<std::string>{}}) {
    selected = contact_projection(id);
    ASSERT_TRUE(client.select_retained_projection(selected).ok());
    const auto strict = client.compute(request(fixture), {});
    ASSERT_FALSE(strict.ok()) << "rule=" << id.value_or("<none>");
    EXPECT_TRUE(core::HasReason(strict.error(), core::ErrorReason::native_goal_state_collision));
  }
  selected = contact_projection("finger-contact");
  ASSERT_TRUE(client.select_retained_projection(selected).ok());
  result = client.compute(request(fixture), {});
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
}

/// This process's live child PIDs (the spawned workers): every process whose
/// `/proc/<pid>/status` names this process as `PPid`. Unlike
/// `/proc/self/task/*/children`, this needs no CONFIG_PROC_CHILDREN.
[[nodiscard]] std::set<pid_t> child_pids() {
  const auto self = std::to_string(::getpid());
  std::set<pid_t> pids;
  std::error_code error;
  for (std::filesystem::directory_iterator entry("/proc", error), end;
       !error && entry != end; entry.increment(error)) {
    const auto name = entry->path().filename().string();
    if (name.empty() ||
        !std::all_of(name.begin(), name.end(),
                     [](const char c) { return c >= '0' && c <= '9'; })) {
      continue;
    }
    std::ifstream status(entry->path() / "status");
    for (std::string line; std::getline(status, line);) {
      if (line.rfind("PPid:", 0) == 0) {
        std::istringstream fields(line.substr(5));
        std::string parent;
        fields >> parent;
        if (parent == self) {
          pids.insert(static_cast<pid_t>(std::stol(name)));
        }
        break;
      }
    }
  }
  return pids;
}

TEST(ProcessContainedCandidateClientTest,
     RetainedWorkerIsReusedForTheSameSceneMeshContentAndRestartedForNew) {
  // The fake worker records each start with the scene mesh digests it was
  // initialized with (not every kernel has /proc/<pid>/task/*/children).
  auto fixture = make_fixture();
  const auto starts =
      std::filesystem::temp_directory_path() /
      ("manyforge-worker-scene-mesh-starts-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(starts, ignored);
  fixture.model.native_scene_name = "record-mesh-starts:" + starts.string();
  SeparatedSceneRoots roots("worker-scene-reuse");
  const auto changed_digest = roots.store(kChangedTriangleObj);
  ScopedPackageRootDescriptor package_root(roots.package_root);
  ScopedDirectoryDescriptor content_root(roots.content_root);
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      scene_mesh_config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH,
                        content_root.get()));
  const auto plan = [&](std::uint64_t revision, const std::string &digest) {
    EXPECT_TRUE(client
                    .select_retained_projection(scene_mesh_projection(
                        revision, std::string(kSceneMeshUri), digest))
                    .ok());
    const auto planned = client.compute(request(fixture), {});
    EXPECT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
    std::ifstream input(starts);
    return std::string(std::istreambuf_iterator<char>(input), {});
  };
  const auto digest = mesh_digest(kTriangleObj);
  // The first plan starts a worker initialized with the mesh's digest.
  EXPECT_EQ(plan(1U, digest), digest + " \n");
  // A new revision with the same mesh content keeps the running worker.
  EXPECT_EQ(plan(2U, digest), digest + " \n");
  // New content under the same URI starts a worker that loads it.
  EXPECT_EQ(plan(3U, changed_digest), digest + " \n" + changed_digest + " \n");
  EXPECT_EQ(plan(4U, changed_digest), digest + " \n" + changed_digest + " \n");
  std::filesystem::remove(starts, ignored);
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerContactRuleChangesKeepTheWorkerAndMatchAFreshWorker) {
  SeparatedSceneRoots roots("contact-reuse");
  auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  const RoboPlanCandidateComputerConfig candidate_config{0x1234U, 65'536U,
                                                         0.01};
  ProcessContainedRoboPlanCandidateClient reused(
      fixture.model, fixture.binding, candidate_config, process_config);
  std::optional<std::set<pid_t>> workers;
  for (const auto &id : {std::optional<std::string>("finger-contact"),
                         std::optional<std::string>("palm-contact"),
                         std::optional<std::string>{},
                         std::optional<std::string>("finger-contact"),
                         std::optional<std::string>("absent-rule"),
                         std::optional<std::string>("palm-contact")}) {
    SCOPED_TRACE("rule=" + id.value_or("<none>"));
    const auto selected = contact_projection(id);
    ASSERT_TRUE(reused.select_retained_projection(selected).ok());
    const auto result = reused.compute(request(fixture), {});
    // Every rule change after the first plan keeps the same worker.
    if (!workers) {
      workers = child_pids();
      // One running worker: the comparison below proves it stays the same.
      ASSERT_EQ(workers->size(), 1U);
    }
    EXPECT_EQ(child_pids(), *workers);

    ProcessContainedRoboPlanCandidateClient fresh(
        fixture.model, fixture.binding, candidate_config, process_config);
    ASSERT_TRUE(fresh.select_retained_projection(selected).ok());
    const auto expected = fresh.compute(request(fixture), {});
    ASSERT_EQ(result.ok(), expected.ok());
    EXPECT_EQ(result.ok(), id == std::optional<std::string>("finger-contact"));
    if (result.ok()) {
      EXPECT_EQ(result.value().waypoints.size(),
                expected.value().waypoints.size());
      EXPECT_EQ(result.value().waypoints.back().positions_rad,
                expected.value().waypoints.back().positions_rad);
    } else {
      // Same failure, naming the same colliding pair.
      EXPECT_EQ(result.error().code, expected.error().code);
      EXPECT_EQ(core::ErrorJson(result.error()), core::ErrorJson(expected.error()));
      EXPECT_TRUE(planning_failure(result.error())->collision_body_a.empty() == false);
    }
  }
}

TEST(ProcessContainedCandidateClientTest,
     RealWorkerContactSelectionKeepsOtherBodiesAndObjectsStrict) {
  SeparatedSceneRoots roots("contact-unrelated");
  auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  const auto assert_goal_collision =
      [&](const RoboPlanCandidateProjectionDTO &selected) {
        const auto selection = client.select_retained_projection(selected);
        ASSERT_TRUE(selection.ok()) << core::ErrorJson(selection.error());
        const auto strict = client.compute(request(fixture), {});
        ASSERT_FALSE(strict.ok());
        EXPECT_TRUE(core::HasReason(strict.error(), core::ErrorReason::native_goal_state_collision));
      };
  // Same rule and object, but collision belongs to the unlisted palm.
  assert_goal_collision(
      contact_projection("finger-contact", "probe-object", true));
  // A similar object ID is not the rule's object.
  assert_goal_collision(
      contact_projection("finger-contact", "probe-object-extra"));
  // Allowing the selected object's pair does not allow another contacting one.
  assert_goal_collision(
      contact_projection("finger-contact", "probe-object", false, true));
}

} // namespace
} // namespace manyforge::roboplan_backend
