#include <fcntl.h>
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <algorithm>
#include <atomic>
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
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>
#include <manyforge_roboplan/occupancy_map_host.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <manyforge_roboplan/roboplan_occupancy_map.hpp>
#include <poll.h>
#include "fake_host_error_history.hpp"
#include "process_contained_candidate_client_test_access.hpp"
#include <octomap/OcTree.h>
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
#include <shared_mutex>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using namespace manyforge::core;
using namespace std::chrono_literals;

/// A model replacement as a direct test makes it, with no outer lock: a
/// fresh, empty holder of its own for the retired map offer, released when
/// this returns.
template <typename Client>
[[nodiscard]] Result<void> replace_model(Client &client, const RoboPlanWorkerModelDTO &model) {
  std::shared_ptr<const void> retired;
  return client.replace_retained_model(model, retired);
}

/// The typed arm of the refusal a plan or IK path reports.
[[nodiscard]] const link::ErrorDetailsPlanningFailureT *
planning_failure(const ErrorDTO &error) {
  return DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
}

void expect_collision_pair(const ErrorDTO &error, std::string_view a,
                           std::string_view b) {
  const auto *pair = planning_failure(error);
  ASSERT_NE(pair, nullptr) << core::ErrorJson(error);
  EXPECT_TRUE((pair->collision_body_a == a && pair->collision_body_b == b) ||
              (pair->collision_body_a == b && pair->collision_body_b == a))
      << core::ErrorJson(error);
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
  // Only the second shape touches the carried box. Both must identify
  // the witness body, even though the worker gives each its own name.
  auto distant = box_geometry(witness.body_id, witness.owner_kind);
  distant.local_pose = identity_pose(5.0);
  witness.geometries.push_back(std::move(distant));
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
  expect_collision_pair(planned.error(), kCarriedFrameBodyId, kFrameWitnessBodyId);
  EXPECT_EQ(core::ErrorJson(planned.error()).find("manyforge_scene_"),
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

  const auto replaced = replace_model(client, replacement);
  ASSERT_TRUE(replaced.ok()) << core::ErrorJson(replaced.error());
  const auto unselected = client.compute(request(fixture), {});
  ASSERT_FALSE(unselected.ok());
  EXPECT_TRUE(core::HasReason(unselected.error(), core::ErrorReason::native_planner_projection_not_selected));
  ASSERT_TRUE(client.select_retained_projection(projection()).ok());
  const auto blocked = client.compute(request(fixture), {});
  EXPECT_FALSE(blocked.ok());

  ASSERT_TRUE(replace_model(client, fixture.model).ok());
  ASSERT_TRUE(client.select_retained_projection(projection()).ok());
  const auto restored = client.compute(request(fixture), {});
  ASSERT_TRUE(restored.ok()) << core::ErrorJson(restored.error());
  EXPECT_EQ(restored.value().waypoints.back().positions_rad,
            values(fixture.goal));

  auto projected = replacement;
  projected.geometries.push_back(RoboPlanWorkerGeometryDTO{
      "projected", "base", BoxShapeDTO{{0.1, 0.1, 0.1}}, identity_pose(),
      std::nullopt});
  const auto rejected = replace_model(client, projected);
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
  const auto rejected = replace_model(client, fixture.model);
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

TEST(ProcessContainedCandidateClientTest, RejectedGoalRetainsTheGripperPositionSentToTheWorker) {
  SeparatedSceneRoots roots("contact-tool-sample");
  auto fixture = make_contact_fixture(roots.package_root);
  // A scalar drive outside the arm group. Rotation about the sphere's
  // centre leaves the fixture's known collision unchanged.
  auto urdf = read_text(fixture.model.urdf_path);
  const auto start = urdf.find("<joint name=\"finger_mount\"");
  ASSERT_NE(start, std::string::npos);
  urdf.replace(start, urdf.find("</joint>", start) - start, R"(<joint name="peer_joint" type="revolute">
<parent link="rotor"/><child link="finger"/><origin xyz="0.1 0 0"/>
<axis xyz="0 0 1"/><limit lower="-1" upper="1" effort="1" velocity="1"/>)");
  write_file(fixture.model.urdf_path, urdf);
  fixture.model.joint_limits.push_back(RoboPlanJointLimitInput{
      "peer_joint", std::vector<double>{-1.0}, std::vector<double>{1.0}, {1.0}, std::vector<double>{2.0}});
  const OtherComponentOfTheCell gripper;
  gripper.cell->Replace(std::make_shared<const CellModelStateSources>(CellModelStateSources{
      {ControllableComponentId("gripper"), gripper.publication, gripper.stream_stale,
       fixture.binding.controllable_component_id}}));
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  process_config.cell_model_state = gripper.cell;
  process_config.clock = std::make_shared<FixedTestClock>();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  ASSERT_TRUE(client.select_retained_projection(contact_projection(std::nullopt)).ok());
  const std::vector<std::string> names{"peer_joint"};
  const std::vector<double> positions{0.017};
  ASSERT_TRUE(gripper.publication->publish(ObservedRobotStateSourceKind::kCommandedState, names, positions, {},
                                            900, 900).published);
  const auto result = client.compute(request(fixture), {});
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(core::HasReason(result.error(), core::ErrorReason::native_goal_state_collision))
      << core::ErrorJson(result.error());
  const auto *details = planning_failure(result.error());
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->rejected_joint_names, fixture.binding.compiled_joint_names);
  EXPECT_EQ(details->rejected_gripper_joint_names, names);
  EXPECT_EQ(details->rejected_gripper_positions_si, positions);
}

TEST(ProcessContainedCandidateClientTest, PlaceOpeningMovesMimicOnlyForThePreview) {
  SeparatedSceneRoots roots("contact-tool-release");
  auto fixture = make_contact_fixture(roots.package_root);
  // The drive carries no geometry. Only its mimic can clear the obstacle.
  auto urdf = read_text(fixture.model.urdf_path);
  const auto start = urdf.find("<joint name=\"finger_mount\"");
  ASSERT_NE(start, std::string::npos);
  urdf.replace(start, urdf.find("</joint>", start) - start, R"(<link name="drive"/>
<joint name="peer_joint" type="prismatic">
<parent link="rotor"/><child link="drive"/>
<axis xyz="1 0 0"/><limit lower="-1" upper="1" effort="1" velocity="1"/></joint>
<joint name="slide_finger" type="prismatic">
<parent link="rotor"/><child link="finger"/><origin xyz="0.1 0 0"/>
<axis xyz="1 0 0"/><limit lower="-1" upper="1" effort="1" velocity="1"/>
<mimic joint="peer_joint" multiplier="-1" offset="0"/>)");
  write_file(fixture.model.urdf_path, urdf);
  fixture.model.joint_limits.push_back(RoboPlanJointLimitInput{
      "peer_joint", std::vector<double>{-1.0}, std::vector<double>{1.0}, {1.0}, std::vector<double>{2.0}});
  const OtherComponentOfTheCell gripper;
  gripper.cell->Replace(std::make_shared<const CellModelStateSources>(CellModelStateSources{
      {ControllableComponentId("gripper"), gripper.publication, gripper.stream_stale,
       fixture.binding.controllable_component_id}}));
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  process_config.cell_model_state = gripper.cell;
  process_config.clock = std::make_shared<FixedTestClock>();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  ASSERT_TRUE(client.select_retained_projection(contact_projection(std::nullopt)).ok());
  const std::vector<std::string> names{"peer_joint"};
  const std::vector<double> positions{0.0};
  ASSERT_TRUE(gripper.publication->publish(ObservedRobotStateSourceKind::kCommandedState, names, positions, {},
                                            900, 900).published);
  auto retreat = request(fixture);
  const auto check_blocked = [&](double position) {
    const auto result = client.compute(retreat, {});
    ASSERT_FALSE(result.ok());
    ASSERT_TRUE(core::HasReason(result.error(), core::ErrorReason::native_goal_state_collision))
        << core::ErrorJson(result.error());
    const auto *details = planning_failure(result.error());
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->rejected_gripper_joint_names, names);
    EXPECT_EQ(details->rejected_gripper_positions_si, std::vector<double>{position});
  };
  check_blocked(0.0);
  retreat.preview_tool_position = core::PreviewToolPosition{
      ControllableComponentId("gripper"), "peer_joint", 0.01};
  const auto clear = client.compute(retreat, {});
  ASSERT_TRUE(clear.ok()) << core::ErrorJson(clear.error());
  retreat.preview_tool_position->position_si = 0.0005;
  check_blocked(0.0005);
  retreat.preview_tool_position->compiled_joint_name = "unknown_drive";
  const auto unknown = client.compute(retreat, {});
  ASSERT_FALSE(unknown.ok());
  EXPECT_EQ(unknown.error().code, "kinematic_coordinate_missing");
  retreat.preview_tool_position.reset();
  check_blocked(0.0);

  gripper.cell->Replace(std::make_shared<const CellModelStateSources>());
  retreat.preview_tool_position = core::PreviewToolPosition{
      ControllableComponentId("gripper"), "peer_joint", 0.01};
  const auto missing = client.compute(retreat, {});
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, "kinematic_coordinate_missing");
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
    expect_collision_pair(strict.error(),
                          "component/component-a/model/model-a/body/finger/collision/0",
                          "scene/probe-object/shape/0");
  }
  selected = contact_projection("finger-contact");
  ASSERT_TRUE(client.select_retained_projection(selected).ok());
  result = client.compute(request(fixture), {});
  ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
}

TEST(ProcessContainedCandidateClientTest,
     UnknownOrAmbiguousFrameKeepsNativeNameAndResolvesOtherBody) {
  SeparatedSceneRoots roots("contact-ambiguous");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  for (const bool ambiguous : {false, true}) {
    SCOPED_TRACE(ambiguous);
    auto selected = contact_projection("absent-rule");
    auto builder = CollisionWorldSnapshotBuilder()
                       .set_publisher_id("diagnostic-test")
                       .set_revision_id(ambiguous ? 2U : 1U)
                       .set_policy_overlay_content_hash(selected.policy->revision.content_hash);
    for (auto body : selected.world->bodies) {
      if (body.frame_id == "finger") {
        if (!ambiguous) continue;
        builder.add_body(body);
        body.body_id = "component/component-a/model/model-a/body/alias/collision/0";
        for (auto &geometry : body.geometries) geometry.body_id = body.body_id;
      }
      builder.add_body(std::move(body));
    }
    auto world = builder.build_shared();
    ASSERT_TRUE(world.ok()) << core::ErrorJson(world.error());
    selected.world = std::move(world.value());
    ASSERT_TRUE(client.select_retained_projection(selected).ok());
    const auto result = client.compute(request(fixture), {});
    ASSERT_FALSE(result.ok());
    expect_collision_pair(result.error(), "finger", "scene/probe-object/shape/0");
  }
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
     RealWorkerCancelsCartesianAndRetainsScene) {
  auto fixture = make_fixture();
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding, {0x1234U, 65'536U, 0.01},
      config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH));
  const auto warm = request(fixture);
  ASSERT_TRUE(client.compute(warm, {}).ok());
  const auto workers = child_pids();
  ASSERT_EQ(workers.size(), 1U);

  // 199 strokes of 2 mm at half the 10 micrometre tolerance give about
  // 79,600 iterative solves near the known start. Finishing before the cancel
  // would require less than 1.26 microseconds per solve, including the QPs.
  auto input = warm;
  input.planning_timeout_s = 5.0;
  input.speed_profile.max_tcp_linear_speed_mps = 0.05;
  input.tolerances.translation_tol_m = 1.0e-5;
  CartesianPathDTO line;
  line.speed_mode = core::CartesianSpeedModeDTO::kConstantSpeed;
  const auto start = pose(fixture.reference_scene->forwardKinematics(
      fixture.start, "tool0", "base"));
  auto end = start;
  // The start is near a singularity for sideways motion; vertical strokes solve.
  end.position_m.z_m += 0.002;
  for (int i = 0; i < 200; ++i)
    line.waypoints.push_back(i % 2 == 0 ? start : end);
  input.motion = line;
  std::stop_source stop;
  auto planning = std::async(std::launch::async, [&] {
    return client.compute(input, stop.get_token());
  });
  const auto early = planning.wait_for(100ms);
  stop.request_stop();
  ASSERT_EQ(planning.wait_for(5s), std::future_status::ready);
  const auto result = planning.get();
  ASSERT_EQ(early, std::future_status::timeout)
      << (result.ok() ? std::string("planned") : core::ErrorJson(result.error()));
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(result.error().cause != nullptr);
  EXPECT_TRUE(result.error().cause->reason ==
              core::ErrorReason::planning_cancelled_by_interrupt);
  EXPECT_EQ(child_pids(), workers);
  const auto next = client.compute(warm, {});
  ASSERT_TRUE(next.ok()) << core::ErrorJson(next.error());
  EXPECT_EQ(child_pids(), workers);
}

// How a planner worker ended is History's: a crash under a request with its own
// exit status and the refusal it caused, one that died between requests at the
// next one; a worker asked to stop is no event.
TEST(ProcessContainedCandidateClientTest, AWorkerThatEndsByItselfIsReportedWithItsExit) {
  using Kind = HostErrorReport::Kind;
  testing_support::ScopedHostErrorHistory history;
  auto fixture = make_fixture();
  const auto marker = std::filesystem::temp_directory_path() /
                      ("manyforge-worker-exit-" + std::to_string(::getpid()));
  std::error_code ignored;
  std::filesystem::remove(marker, ignored);
  fixture.model.native_scene_name = "crash-once:" + marker.string();
  {
    ProcessContainedRoboPlanCandidateClient client(
        fixture.model, fixture.binding,
        RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
        config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
    const auto crashed = client.compute(request(fixture), {});
    ASSERT_FALSE(crashed.ok());
    auto reports = history->reports();
    ASSERT_EQ(reports.size(), 1U);
    EXPECT_EQ(reports[0].kind, Kind::kOccurred);
    EXPECT_EQ(reports[0].error.code, "planner_worker_exited");
    const auto *details = core::DetailsOf<link::ErrorDetailsHostEventT>(reports[0].error);
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->stage, "request");
    ASSERT_TRUE(details->exit_status.has_value());
    EXPECT_EQ(*details->exit_status, 42);
    EXPECT_FALSE(details->signal.has_value());
    ASSERT_TRUE(reports[0].source.has_value());
    EXPECT_EQ(reports[0].source->code, crashed.error().code);

    ASSERT_TRUE(client.compute(request(fixture), {}).ok());
    ASSERT_TRUE(client.compute(request(fixture), {}).ok());
    EXPECT_EQ(history->reports().size(), 1U);  // Working requests report nothing.

    const auto workers = child_pids();
    ASSERT_EQ(workers.size(), 1U);
    ASSERT_EQ(::kill(*workers.begin(), SIGKILL), 0);
    siginfo_t ended{};
    ASSERT_EQ(::waitid(P_PID, static_cast<id_t>(*workers.begin()), &ended, WEXITED | WNOWAIT), 0);
    ASSERT_TRUE(client.compute(request(fixture), {}).ok());  // A new one started.
    reports = history->reports();
    ASSERT_EQ(reports.size(), 2U);
    details = core::DetailsOf<link::ErrorDetailsHostEventT>(reports[1].error);
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->stage, "idle");
    ASSERT_TRUE(details->signal.has_value());
    EXPECT_EQ(*details->signal, SIGKILL);
    EXPECT_EQ(reports[1].key, reports[0].key);  // Repeats share one episode.
  }
  EXPECT_EQ(history->reports().size(), 2U);  // Asked to stop: no event.
  std::filesystem::remove(marker, ignored);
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

// The worker's parent-death signal (PR_SET_PDEATHSIG) follows the thread
// that spawned it. The thread whose request started the worker ends (as a
// motion's worker thread does); the worker lives on and the next request,
// on another thread, uses it without a new start.
TEST(ProcessContainedCandidateClientTest,
     WorkerOutlivesTheThreadWhoseRequestStartedIt) {
  SeparatedSceneRoots roots("worker-outlives-thread");
  auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  ProcessContainedRoboPlanCandidateClient client(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01}, process_config);
  ASSERT_TRUE(client.select_retained_projection(contact_projection("finger-contact")).ok());

  std::thread first([&] {
    const auto planned = client.compute(request(fixture), {});
    EXPECT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
  });
  first.join();
  const auto workers = child_pids();
  ASSERT_EQ(workers.size(), 1U);
  // The signal of an ended spawning thread is sent after join returns: give
  // it time to land before the next request.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  const auto planned = client.compute(request(fixture), {});
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
  EXPECT_EQ(child_pids(), workers);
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

// ---------------------------------------------------------------------------
// Occupancy map (OD-649). Every test waits for the worker's acknowledgement
// of the newest offer before the request whose map revision it checks: with
// no newer offer, no cancellation and the same generation, the request right
// after it uses that map.

constexpr std::string_view kMapGeometryName = "occupancy-map-test";
constexpr std::string_view kMapBodyId = "occupancy/cell-map";
constexpr auto kMapWait = 10s;

/// A serialized occupancy map: an occupied cube of `half_width_m` around
/// `center` (in the map body's frame, 1 cm cells), or no occupied cell.
[[nodiscard]] std::shared_ptr<const RoboPlanOccupancyMap>
cell_map(std::uint64_t revision,
         const std::optional<Eigen::Vector3d> &center = std::nullopt,
         double half_width_m = 0.01) {
  constexpr double kResolutionM = 0.01;
  auto tree = std::make_shared<octomap::OcTree>(kResolutionM);
  if (center) {
    for (double x = -half_width_m; x <= half_width_m + 1e-9; x += kResolutionM) {
      for (double y = -half_width_m; y <= half_width_m + 1e-9; y += kResolutionM) {
        for (double z = -half_width_m; z <= half_width_m + 1e-9; z += kResolutionM) {
          tree->updateNode(octomap::point3d(static_cast<float>(center->x() + x),
                                            static_cast<float>(center->y() + y),
                                            static_cast<float>(center->z() + z)),
                           true, true);
        }
      }
    }
    tree->updateInnerOccupancy();
  }
  auto serialized = occupancy_map::Serialize(
      occupancy_map::MakeSnapshot(tree, "cell", revision, 0));
  return RoboPlanOccupancyMap::Create(std::get<occupancy_map::Bytes>(serialized));
}

/// The contact tool's finger centre at the fixture goal, in "base".
[[nodiscard]] Eigen::Vector3d finger_goal(const ProcessFixture &fixture) {
  return fixture.reference_scene->forwardKinematics(fixture.goal, "finger", "base")
      .block<3, 1>(0, 3);
}

[[nodiscard]] Pose3DTO finger_goal_pose(const ProcessFixture &fixture) {
  return pose(fixture.reference_scene->forwardKinematics(fixture.goal, "finger", "base"));
}

/// The contact tool as a fixed model whose map body sits at "base".
[[nodiscard]] ProcessFixture map_fixture(const std::filesystem::path &root) {
  auto fixture = make_contact_fixture(root);
  fixture.model.occupancy_map = RoboPlanWorkerOccupancyMapDTO{
      std::string(kMapGeometryName), "base", identity_pose()};
  return fixture;
}

[[nodiscard]] ProcessContainedRoboPlanCandidateClient
map_client(const ProcessFixture &fixture,
           ProcessContainedCandidateClientConfig process_config =
               config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH)) {
  return ProcessContainedRoboPlanCandidateClient(
      fixture.model, fixture.binding,
      RoboPlanCandidateComputerConfig{0x1234U, 65'536U, 0.01},
      std::move(process_config));
}

struct MapPlanned final {
  Result<TrajectoryDTO> result;
  std::optional<std::uint64_t> map_revision;
};

[[nodiscard]] MapPlanned plan_with_map(ProcessContainedRoboPlanCandidateClient &client,
                                       const ProcessFixture &fixture,
                                       std::stop_token stop = {}) {
  std::optional<std::uint64_t> revision = 999U;
  auto result = client.compute_with_target(request(fixture), std::move(stop), nullptr,
                                           nullptr, &revision);
  return {std::move(result), revision};
}

struct MapSolved final {
  Result<std::vector<double>> result;
  std::optional<std::uint64_t> map_revision;
};

[[nodiscard]] MapSolved ik_with_map(ProcessContainedRoboPlanCandidateClient &client,
                                    const ProcessFixture &fixture) {
  std::optional<std::uint64_t> revision = 999U;
  auto result = client.solve_ik(finger_goal_pose(fixture),
                                fixture.binding.permitted_frames[0],
                                fixture.binding.permitted_frames[1], state(fixture),
                                3.0, {}, &revision);
  return {std::move(result), revision};
}

/// Waits, with the test's own deadline, until the running generation has
/// acknowledged the newest offer (prepared, or failed to prepare).
[[nodiscard]] bool wait_for_map_acknowledgement(
    ProcessContainedRoboPlanCandidateClient &client) {
  using Access = ProcessContainedCandidateClientTestAccess;
  const auto deadline = std::chrono::steady_clock::now() + kMapWait;
  while (std::chrono::steady_clock::now() < deadline) {
    if (Access::occupancy_map_acknowledged(client)) return true;
    const int channel = Access::occupancy_map_channel(client);
    if (channel < 0) return false;
    pollfd acknowledgement{channel, POLLIN, 0};
    static_cast<void>(::poll(&acknowledgement, 1U, 20));
  }
  return false;
}

/// The owner's order of map revision `revision` of map generation
/// `generation` (RoboPlanOccupancyMapOrder). Generation 0 is the one a new
/// client's workers start in, so its offers go on the map channel.
[[nodiscard]] RoboPlanOccupancyMapOrder ordered(std::uint64_t revision,
                                                std::uint64_t generation = 0U) {
  return {generation, true, 0U, revision};
}

/// The order of "no map" in map generation `generation` (a removed map).
[[nodiscard]] RoboPlanOccupancyMapOrder no_map(std::uint64_t generation) {
  return {generation, false, 0U, 0U};
}

/// Offers `map` in `order` and waits until the worker has acknowledged it.
[[nodiscard]] bool offer_prepared(ProcessContainedRoboPlanCandidateClient &client,
                                  std::shared_ptr<const RoboPlanOccupancyMap> map,
                                  const RoboPlanOccupancyMapOrder order) {
  return client.offer_occupancy_map(std::move(map), order).ok() &&
         wait_for_map_acknowledgement(client);
}

/// A refusal naming the map geometry `name` as one of its colliding bodies.
[[nodiscard]] bool collides_with_map(const ErrorDTO &error,
                                     std::string_view name = kMapGeometryName) {
  const auto *details = planning_failure(error);
  return details != nullptr &&
         (details->collision_body_a == name || details->collision_body_b == name);
}

/// The cell's occupancy map body as part A's collision world carries it:
/// stable id, its own owner kind, its geometry bound per query. Adjust here
/// if part A's builder asks more of a map body.
[[nodiscard]] CollisionWorldBody occupancy_map_body(const std::string &frame) {
  CollisionWorldBody body;
  body.body_id = CollisionBodyId(std::string(kMapBodyId));
  body.owner_kind = CollisionOwnerKind::kOccupancyMap;
  body.frame_id = frame;
  body.pose = identity_pose();
  CollisionGeometryDescriptor geometry;
  geometry.body_id = body.body_id;
  geometry.owner_kind = body.owner_kind;
  geometry.geometry_kind = CollisionGeometryKind::kOcTree;
  geometry.local_pose = identity_pose();
  body.geometries.push_back(std::move(geometry));
  return body;
}

/// The contact tool's world with the map body in `map_frame`: finger, palm,
/// optionally a probe sphere at `probe_radius_m` from the axis along the goal
/// angle, the finger contact rule against it when `contact`, and a clearance
/// margin on that pair when `margin_m`.
[[nodiscard]] RoboPlanCandidateProjectionDTO
map_world_projection(const std::string &map_frame, std::optional<double> probe_radius_m,
                     bool contact = false, std::optional<double> margin_m = std::nullopt) {
  const auto sphere_body = [](CollisionBodyId id, CollisionOwnerKind owner,
                              std::string frame, Pose3DTO at) {
    CollisionWorldBody body;
    body.body_id = std::move(id);
    body.owner_kind = owner;
    body.frame_id = std::move(frame);
    body.pose = at;
    auto geometry = box_geometry(body.body_id, body.owner_kind);
    geometry.geometry_kind = CollisionGeometryKind::kSphere;
    geometry.box_dimensions_m.reset();
    geometry.sphere_radius_m = 0.01;
    body.geometries.push_back(std::move(geometry));
    return body;
  };
  const auto robot = [&](const std::string &link) {
    return sphere_body("component/component-a/model/model-a/body/" + link + "/collision/0",
                       CollisionOwnerKind::kComponentModelBody, link, identity_pose());
  };
  auto policy = std::make_shared<CollisionPolicySnapshot>();
  policy->policy_id = "occupancy-map-projection";
  policy->revision = CollisionPolicyRevision{1U, std::string(kDigestZero)};
  auto builder = CollisionWorldSnapshotBuilder()
                     .set_publisher_id("occupancy-map-test")
                     .set_revision_id(1U)
                     .set_policy_overlay_content_hash(policy->revision.content_hash);
  const auto finger = robot("finger");
  builder.add_body(finger);
  builder.add_body(robot("palm"));
  builder.add_body(occupancy_map_body(map_frame));
  std::shared_ptr<CollisionClearanceMargins> margins;
  if (probe_radius_m) {
    const auto probe = sphere_body(
        "scene/probe-object/shape/0", CollisionOwnerKind::kSceneResource, "base",
        {{*probe_radius_m * std::cos(0.5), *probe_radius_m * std::sin(0.5), 0.0},
         {0.0, 0.0, 0.0, 1.0}});
    const CollisionPairId pair{std::min(finger.body_id, probe.body_id),
                               std::max(finger.body_id, probe.body_id)};
    if (contact) {
      policy->contact_rules = {CollisionPairContactRule{
          pair, "finger-contact", CollisionContactRule{0.001, 0.8, std::nullopt}}};
    }
    if (margin_m) {
      margins = std::make_shared<CollisionClearanceMargins>();
      margins->pairs = {CollisionPairMargin{pair, *margin_m, 0U}};
      margins->rule_ids = {"finger-clearance"};
    }
    builder.add_body(probe);
  }
  auto world = builder.build_shared();
  if (!world.ok()) throw std::runtime_error(core::ErrorJson(world.error()));
  RoboPlanCandidateProjectionDTO selected{projection().projection_binding,
                                          std::move(world.value()), std::move(policy),
                                          contact};
  selected.clearance_margins = std::move(margins);
  return selected;
}

/// Selects the contact tool's world with the map body at "base". A model
/// replacement clears the selection, so the next request needs it again.
template <typename Client>
void select_map_projection(Client &client) {
  const auto selected = client.select_retained_projection(map_world_projection("base", std::nullopt));
  if (!selected.ok()) throw std::runtime_error(core::ErrorJson(selected.error()));
}

/// The contact tool as a retained-projection client (as the execution host
/// makes it): its model can be replaced, its worker starts at the first
/// request (a fixed model's starts at construction), and the map body comes
/// with the selected projection (select_map_projection), as
/// `kMapBodyId`.
[[nodiscard]] ProcessContainedRoboPlanCandidateClient
retained_map_client(const ProcessFixture &fixture) {
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  return map_client(fixture, process_config);
}

TEST(ProcessContainedCandidateClientTest,
     OccupancyMapIsASealedMemfdOfItsSerializedBytes) {
  const std::vector<std::uint8_t> bytes{1U, 2U, 3U, 4U};
  const auto map = RoboPlanOccupancyMap::Create(bytes);
  EXPECT_EQ(map->size_bytes(), bytes.size());
  const int seals = ::fcntl(map->descriptor(), F_GET_SEALS);
  EXPECT_EQ(seals & (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE),
            F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
  std::vector<std::uint8_t> read_back(bytes.size());
  ASSERT_EQ(::pread(map->descriptor(), read_back.data(), read_back.size(), 0),
            static_cast<ssize_t>(bytes.size()));
  EXPECT_EQ(read_back, bytes);
  EXPECT_LT(::pwrite(map->descriptor(), bytes.data(), 1U, 0), 0);
  EXPECT_THROW(static_cast<void>(RoboPlanOccupancyMap::Create({})),
               std::invalid_argument);
}

// Each map revision is swapped in between requests: the running worker is
// kept, the very next Plan and IK use the prepared revision and report it, a
// map without an occupied cell removes the geometry, and a cancelled request
// leaves the prepared map for the next one. A removal (a later map
// generation without a map) offered while a map is still in flight is not
// stranded behind it: the next request plans without a map.
TEST(ProcessContainedCandidateClientTest,
     RealWorkerSwapsOccupancyMapsBetweenRequestsWithoutRestart) {
  SeparatedSceneRoots roots("occupancy-swap");
  const auto fixture = map_fixture(roots.package_root);
  auto client = map_client(fixture);
  const auto unmapped = plan_with_map(client, fixture);
  ASSERT_TRUE(unmapped.result.ok()) << core::ErrorJson(unmapped.result.error());
  EXPECT_FALSE(unmapped.map_revision);
  const auto workers = child_pids();
  ASSERT_EQ(workers.size(), 1U);

  // A map that blocks the goal.
  ASSERT_TRUE(offer_prepared(client, cell_map(1U, finger_goal(fixture)), ordered(1U)));
  const auto blocked = plan_with_map(client, fixture);
  EXPECT_EQ(blocked.map_revision, std::optional<std::uint64_t>(1U));
  ASSERT_FALSE(blocked.result.ok());
  EXPECT_TRUE(collides_with_map(blocked.result.error()))
      << core::ErrorJson(blocked.result.error());
  const auto unreachable = ik_with_map(client, fixture);
  EXPECT_FALSE(unreachable.result.ok());
  EXPECT_EQ(unreachable.map_revision, std::optional<std::uint64_t>(1U));

  // No occupied cell: no geometry.
  ASSERT_TRUE(offer_prepared(client, cell_map(2U), ordered(2U)));
  const auto emptied = plan_with_map(client, fixture);
  ASSERT_TRUE(emptied.result.ok()) << core::ErrorJson(emptied.result.error());
  EXPECT_EQ(emptied.map_revision, std::optional<std::uint64_t>(2U));
  const auto reached = ik_with_map(client, fixture);
  ASSERT_TRUE(reached.result.ok()) << core::ErrorJson(reached.result.error());
  EXPECT_EQ(reached.map_revision, std::optional<std::uint64_t>(2U));

  // A cancelled request does not take the prepared map; the next one does.
  ASSERT_TRUE(offer_prepared(client, cell_map(3U, finger_goal(fixture)), ordered(3U)));
  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_FALSE(plan_with_map(client, fixture, cancelled.get_token()).result.ok());
  const auto returned = plan_with_map(client, fixture);
  EXPECT_EQ(returned.map_revision, std::optional<std::uint64_t>(3U));
  ASSERT_FALSE(returned.result.ok());
  EXPECT_TRUE(collides_with_map(returned.result.error()));


  // The last offer removes the map (a later map generation) while a map is
  // in flight: the very next request enters that generation and plans
  // without a map, on the same worker; the map in flight never comes back.
  ASSERT_TRUE(client.offer_occupancy_map(cell_map(4U, finger_goal(fixture)), ordered(4U)).ok());
  ASSERT_TRUE(client.offer_occupancy_map(nullptr, no_map(1U)).ok());
  const auto cleared = plan_with_map(client, fixture);
  ASSERT_TRUE(cleared.result.ok()) << core::ErrorJson(cleared.result.error());
  EXPECT_FALSE(cleared.map_revision);
  ASSERT_TRUE(wait_for_map_acknowledgement(client));
  const auto still_cleared = plan_with_map(client, fixture);
  ASSERT_TRUE(still_cleared.result.ok()) << core::ErrorJson(still_cleared.result.error());
  EXPECT_FALSE(still_cleared.map_revision);
  EXPECT_EQ(child_pids(), workers);
}

// A request cancelled at the worker still enters a later map generation:
// the map it carried stays pending, and the next enforced request, with no
// new offer, plans with it (the same worker; nothing re-sent).
TEST(ProcessContainedCandidateClientTest,
     ACancelledRequestEntersTheMapGenerationAndTheNextEnforcedRequestUsesItsMap) {
  SeparatedSceneRoots roots("occupancy-cancelled-entry");
  const auto fixture = map_fixture(roots.package_root);
  auto client = map_client(fixture);
  const auto unmapped = plan_with_map(client, fixture);
  ASSERT_TRUE(unmapped.result.ok()) << core::ErrorJson(unmapped.result.error());
  EXPECT_FALSE(unmapped.map_revision);
  const auto workers = child_pids();
  ASSERT_EQ(workers.size(), 1U);

  // A map of a later generation, blocking the goal: it travels with the
  // next request, which the worker finds cancelled.
  ASSERT_TRUE(
      client.offer_occupancy_map(cell_map(1U, finger_goal(fixture)), ordered(1U, 1U)).ok());
  std::stop_source stop;
  ProcessContainedCandidateClientTestAccess::before_next_send(client,
                                                              [&] { stop.request_stop(); });
  const auto cancelled = plan_with_map(client, fixture, stop.get_token());
  ASSERT_FALSE(cancelled.result.ok());
  EXPECT_TRUE(core::HasReason(cancelled.result.error(),
                              core::ErrorReason::planning_cancelled_by_interrupt))
      << core::ErrorJson(cancelled.result.error());

  // No new offer: the next enforced request plans with the carried map.
  const auto blocked = plan_with_map(client, fixture);
  EXPECT_EQ(blocked.map_revision, std::optional<std::uint64_t>(1U));
  ASSERT_FALSE(blocked.result.ok());
  EXPECT_TRUE(collides_with_map(blocked.result.error()))
      << core::ErrorJson(blocked.result.error());
  const auto unreachable = ik_with_map(client, fixture);
  EXPECT_FALSE(unreachable.result.ok());
  EXPECT_EQ(unreachable.map_revision, std::optional<std::uint64_t>(1U));
  EXPECT_EQ(child_pids(), workers);
}

// Offers made while one is in flight are coalesced: the fake worker holds
// its acknowledgement until its next request, and the client then sends only
// the newest of the offers made meanwhile (one send each, by offer number).
TEST(ProcessContainedCandidateClientTest,
     OccupancyMapOffersBehindAnUnacknowledgedOneAreCoalescedToTheNewest) {
  auto fixture = make_fixture();
  SeparatedSceneRoots roots("occupancy-coalesce");
  const auto sent = roots.parent / "sent-offers";
  fixture.model.native_scene_name = "occupancy-record:" + sent.string();
  auto client = map_client(fixture, config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  // Offer 1 is sent at once; 2 to 5 wait behind it.
  for (std::uint64_t revision = 1U; revision <= 5U; ++revision) {
    ASSERT_TRUE(client.offer_occupancy_map(cell_map(revision), ordered(revision)).ok());
  }
  // The worker receives and acknowledges 1 at this request.
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(read_text(sent), "1\n");
  // This request's delivery takes that acknowledgement and sends 5 only.
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(read_text(sent), "1\n5\n");
  ASSERT_TRUE(client.compute(request(fixture), {}).ok());
  EXPECT_EQ(read_text(sent), "1\n5\n");
}

// A map channel failure found while the request stream is healthy retires
// that generation through the request's typed transport failure; the next
// request starts a new generation.
TEST(ProcessContainedCandidateClientTest,
     FailedOccupancyMapDeliveryRetiresTheGenerationWithALiveRequestStream) {
  auto fixture = make_fixture();
  SeparatedSceneRoots roots("occupancy-bad-ack");
  fixture.model.native_scene_name =
      "occupancy-bad-ack:" + (roots.parent / "first-generation").string();
  auto client = map_client(fixture, config(MANYFORGE_ROBOPLAN_FAKE_WORKER_PATH));
  const auto failed = client.compute(request(fixture), {});
  ASSERT_FALSE(failed.ok());
  EXPECT_TRUE(core::HasReason(failed.error(),
                              core::ErrorReason::native_planner_worker_unavailable))
      << core::ErrorJson(failed.error());
  EXPECT_TRUE(child_pids().empty());
  const auto resumed = client.compute(request(fixture), {});
  ASSERT_TRUE(resumed.ok()) << core::ErrorJson(resumed.error());
  EXPECT_EQ(child_pids().size(), 1U);
}

// Empty map revisions change no geometry, so the scene keeps the request
// state it has: a later request still turns an earlier contact allowance
// and clearance margin back off (Plan and IK).
TEST(ProcessContainedCandidateClientTest,
     EmptyOccupancyMapRevisionsKeepContactPairsAndMarginsRestorable) {
  SeparatedSceneRoots roots("occupancy-empty-state");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  auto client = map_client(fixture, process_config);
  std::uint64_t revision = 0U;
  const auto two_empty_revisions = [&] {
    EXPECT_TRUE(offer_prepared(client, cell_map(revision + 1U), ordered(revision + 1U)));
    ++revision;;
    EXPECT_TRUE(offer_prepared(client, cell_map(revision + 1U), ordered(revision + 1U)));
    ++revision;;
  };
  const auto select = [&](const RoboPlanCandidateProjectionDTO &selected) {
    const auto selection = client.select_retained_projection(selected);
    ASSERT_TRUE(selection.ok()) << core::ErrorJson(selection.error());
  };
  // The probe touching the finger at the goal (1 mm penetration).
  constexpr double kTouching = 0.119;
  // The probe 5 mm clear of the finger at the goal.
  constexpr double kClear = 0.125;

  // Plan: allowed contact, then forbidden contact.
  select(map_world_projection("base", kTouching, true));
  const auto allowed = plan_with_map(client, fixture);
  ASSERT_TRUE(allowed.result.ok()) << core::ErrorJson(allowed.result.error());
  const auto workers = child_pids();
  two_empty_revisions();
  select(map_world_projection("base", kTouching, false));
  const auto forbidden = plan_with_map(client, fixture);
  ASSERT_FALSE(forbidden.result.ok());
  EXPECT_TRUE(core::HasReason(forbidden.result.error(),
                              core::ErrorReason::native_goal_state_collision));
  EXPECT_EQ(forbidden.map_revision, std::optional<std::uint64_t>(revision));

  // IK: allowed contact, then forbidden contact.
  select(map_world_projection("base", kTouching, true));
  ASSERT_TRUE(ik_with_map(client, fixture).result.ok());
  two_empty_revisions();
  select(map_world_projection("base", kTouching, false));
  const auto ik_forbidden = ik_with_map(client, fixture);
  ASSERT_FALSE(ik_forbidden.result.ok());
  expect_collision_pair(ik_forbidden.result.error(),
                        "component/component-a/model/model-a/body/finger/collision/0",
                        "scene/probe-object/shape/0");
  EXPECT_EQ(ik_forbidden.map_revision, std::optional<std::uint64_t>(revision));

  EXPECT_EQ(child_pids(), workers);

  // Plan: a 10 mm margin refuses the clear goal; without it, it is reached.
  // The probe moved (another scene body), so this selection starts a new
  // worker; the rest runs on it.
  select(map_world_projection("base", kClear, false, 0.01));
  ASSERT_FALSE(plan_with_map(client, fixture).result.ok());
  const auto clear_workers = child_pids();
  two_empty_revisions();
  select(map_world_projection("base", kClear, false));
  const auto unmargined = plan_with_map(client, fixture);
  ASSERT_TRUE(unmargined.result.ok()) << core::ErrorJson(unmargined.result.error());

  // IK applies no margin after a plan that did.
  select(map_world_projection("base", kClear, false, 0.01));
  ASSERT_FALSE(plan_with_map(client, fixture).result.ok());
  two_empty_revisions();
  const auto ik_unmargined = ik_with_map(client, fixture);
  ASSERT_TRUE(ik_unmargined.result.ok()) << core::ErrorJson(ik_unmargined.result.error());
  EXPECT_EQ(child_pids(), clear_workers);
}

// A worker generation starts with the newest offered map: its first plan is
// already checked against it.
TEST(ProcessContainedCandidateClientTest,
     RealWorkerGenerationStartsWithTheOfferedOccupancyMap) {
  SeparatedSceneRoots roots("occupancy-start");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto client = retained_map_client(fixture);  // No worker yet.
  select_map_projection(client);
  ASSERT_TRUE(client.offer_occupancy_map(cell_map(5U, finger_goal(fixture)), ordered(5U)).ok());
  const auto first = plan_with_map(client, fixture);
  EXPECT_EQ(first.map_revision, std::optional<std::uint64_t>(5U));
  ASSERT_FALSE(first.result.ok());
  expect_collision_pair(first.result.error(), kMapBodyId,
                        "component/component-a/model/model-a/body/finger/collision/0");
}

// Without a map body in the model no map enters the scene and no request
// reports a revision.
TEST(ProcessContainedCandidateClientTest,
     RealWorkerWithoutAnOccupancyMapBodyIgnoresOfferedMaps) {
  SeparatedSceneRoots roots("occupancy-no-body");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto client = map_client(fixture);
  ASSERT_TRUE(plan_with_map(client, fixture).result.ok());
  ASSERT_TRUE(offer_prepared(client, cell_map(1U, finger_goal(fixture)), ordered(1U)));
  const auto planned = plan_with_map(client, fixture);
  ASSERT_TRUE(planned.result.ok()) << core::ErrorJson(planned.result.error());
  EXPECT_FALSE(planned.map_revision);
  EXPECT_FALSE(ik_with_map(client, fixture).map_revision);
}

// The projected map body places maps (part A's body, recognised by its owner
// kind). A model replacement drops the offered map, so the new model's first
// generation starts without it; the next offer is placed in the new model's
// map frame.
TEST(ProcessContainedCandidateClientTest,
     ModelReplacementDropsTheOfferedMapAndPlacesTheNextInTheNewMapFrame) {
  SeparatedSceneRoots roots("occupancy-model-change");
  auto fixture = make_contact_fixture(roots.package_root);
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.require_retained_projection = true;
  auto client = map_client(fixture, process_config);
  ASSERT_TRUE(client.select_retained_projection(map_world_projection("base", std::nullopt))
                  .ok());
  ASSERT_TRUE(client.offer_occupancy_map(cell_map(1U, finger_goal(fixture)), ordered(1U)).ok());
  const auto model_a = plan_with_map(client, fixture);
  EXPECT_EQ(model_a.map_revision, std::optional<std::uint64_t>(1U));
  ASSERT_FALSE(model_a.result.ok());
  EXPECT_TRUE(collides_with_map(model_a.result.error(), kMapBodyId))
      << core::ErrorJson(model_a.result.error());

  // Model B: the same tool mounted 0.5 m above a new root, "cell_root".
  const auto tool_urdf = [&] {
    std::ifstream input(fixture.model.urdf_path);
    return std::string(std::istreambuf_iterator<char>(input), {});
  }();
  auto model_b_urdf = tool_urdf;
  model_b_urdf.replace(model_b_urdf.find("<link name=\"base\"/>"),
                       std::string_view("<link name=\"base\"/>").size(),
                       "<link name=\"cell_root\"/><link name=\"base\"/>"
                       "<joint name=\"cell_mount\" type=\"fixed\"><parent link=\"cell_root\"/>"
                       "<child link=\"base\"/><origin xyz=\"0 0 0.5\"/></joint>");
  write_file(roots.package_root / "tool_b.urdf", model_b_urdf);
  auto model_b = fixture.model;
  model_b.native_scene_name = "contact-tool-b";
  model_b.urdf_path = roots.package_root / "tool_b.urdf";
  ASSERT_TRUE(replace_model(client, model_b).ok());
  ASSERT_TRUE(
      client.select_retained_projection(map_world_projection("cell_root", std::nullopt))
          .ok());
  const auto model_b_first = plan_with_map(client, fixture);
  ASSERT_TRUE(model_b_first.result.ok()) << core::ErrorJson(model_b_first.result.error());
  EXPECT_FALSE(model_b_first.map_revision);

  // The finger goal in "cell_root" coordinates: the map is placed there.
  const Eigen::Vector3d in_cell_root = finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.5);
  ASSERT_TRUE(offer_prepared(client, cell_map(2U, in_cell_root), ordered(2U)));
  const auto model_b_mapped = plan_with_map(client, fixture);
  EXPECT_EQ(model_b_mapped.map_revision, std::optional<std::uint64_t>(2U));
  ASSERT_FALSE(model_b_mapped.result.ok());
  EXPECT_TRUE(collides_with_map(model_b_mapped.result.error(), kMapBodyId))
      << core::ErrorJson(model_b_mapped.result.error());
}

// The map size is bounded at configuration: a larger map is refused, typed,
// and the previous offer stays, for the running worker and the next one.
TEST(ProcessContainedCandidateClientTest,
     OccupancyMapLargerThanTheConfiguredBoundIsRefusedAndThePreviousOfferStays) {
  SeparatedSceneRoots roots("occupancy-bound");
  const auto fixture = map_fixture(roots.package_root);
  const auto blocking = cell_map(1U, finger_goal(fixture));
  const auto large = cell_map(2U, Eigen::Vector3d(0.5, 0.5, 0.5), 0.05);
  ASSERT_GT(large->size_bytes(), blocking->size_bytes());
  auto process_config = config(MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH);
  process_config.maximum_occupancy_map_bytes = blocking->size_bytes();
  auto client = map_client(fixture, process_config);
  ASSERT_TRUE(plan_with_map(client, fixture).result.ok());
  ASSERT_TRUE(offer_prepared(client, blocking, ordered(1U)));
  const auto refused = client.offer_occupancy_map(large, ordered(2U));
  ASSERT_FALSE(refused.ok());
  EXPECT_EQ(refused.error().code, "occupancy_map_planner_bound_exceeded");
  ASSERT_TRUE(wait_for_map_acknowledgement(client));
  EXPECT_EQ(plan_with_map(client, fixture).map_revision, std::optional<std::uint64_t>(1U));
  // New settings start a new generation, initialized with the kept offer.
  ASSERT_TRUE(client
                  .replace_retained_settings(
                      RoboPlanCandidateComputerConfig{0x4321U, 65'536U, 0.01})
                  .ok());
  const auto restarted = plan_with_map(client, fixture);
  EXPECT_EQ(restarted.map_revision, std::optional<std::uint64_t>(1U));
  EXPECT_FALSE(restarted.result.ok());
}

// A map the worker cannot read ends its generation at the next request with
// the worker's typed failure as the cause. A valid offer made right after the
// failure's acknowledgement reaches no one in that generation (its receiver
// has ended), so that one request still fails; the next request starts a
// generation initialized with the valid offer.
TEST(ProcessContainedCandidateClientTest,
     MalformedOccupancyMapFailsTheGenerationWithTheWorkersTypedError) {
  SeparatedSceneRoots roots("occupancy-malformed");
  const auto fixture = map_fixture(roots.package_root);
  auto client = map_client(fixture);
  ASSERT_TRUE(plan_with_map(client, fixture).result.ok());
  const std::vector<std::uint8_t> garbage{'n', 'o', 't', ' ', 'a', ' ', 'm', 'a', 'p'};
  ASSERT_TRUE(offer_prepared(client, RoboPlanOccupancyMap::Create(garbage), ordered(1U)));
  ASSERT_TRUE(client.offer_occupancy_map(cell_map(2U), ordered(2U)).ok());
  const auto failed = plan_with_map(client, fixture);
  ASSERT_FALSE(failed.result.ok());
  EXPECT_TRUE(core::HasReason(failed.result.error(),
                              core::ErrorReason::native_planner_worker_protocol_failure))
      << core::ErrorJson(failed.result.error());
  EXPECT_NE(core::ErrorJson(failed.result.error()).find("native_worker_failure"),
            std::string::npos);
  const auto resumed = plan_with_map(client, fixture);
  ASSERT_TRUE(resumed.result.ok()) << core::ErrorJson(resumed.result.error());
  EXPECT_EQ(resumed.map_revision, std::optional<std::uint64_t>(2U));
}

// Offers race worker restarts: no request uses an older map than an earlier
// one, and the last offer reaches the final worker without a later offer to
// push it.
TEST(ProcessContainedCandidateClientTest,
     OccupancyMapOffersRacingWorkerRestartsLeaveTheNewestMap) {
  SeparatedSceneRoots roots("occupancy-restart-race");
  const auto fixture = map_fixture(roots.package_root);
  auto client = map_client(fixture);
  constexpr std::uint64_t kOffers = 200U;
  std::atomic<bool> offering{true};
  std::thread publisher([&] {
    for (std::uint64_t revision = 1U; revision <= kOffers; ++revision) {
      EXPECT_TRUE(client.offer_occupancy_map(cell_map(revision), ordered(revision)).ok());
    }
    offering.store(false);
  });
  std::optional<std::uint64_t> last;
  for (std::uint32_t round = 0U; offering.load() || round < 4U; ++round) {
    if (round % 2U == 1U) {
      ASSERT_TRUE(client
                      .replace_retained_settings(
                          RoboPlanCandidateComputerConfig{0x1000U + round, 65'536U, 0.01})
                      .ok());
    }
    const auto planned = plan_with_map(client, fixture);
    ASSERT_TRUE(planned.result.ok()) << core::ErrorJson(planned.result.error());
    // A later request never uses an older map.
    if (last && planned.map_revision) {
      EXPECT_GE(*planned.map_revision, *last);
    }
    if (planned.map_revision) last = planned.map_revision;
  }
  publisher.join();
  // No extra offer: the last racing offer itself must reach the worker.
  ASSERT_TRUE(plan_with_map(client, fixture).result.ok());
  ASSERT_TRUE(wait_for_map_acknowledgement(client));
  const auto newest = plan_with_map(client, fixture);
  ASSERT_TRUE(newest.result.ok()) << core::ErrorJson(newest.result.error());
  EXPECT_EQ(newest.map_revision, std::optional<std::uint64_t>(kOffers));
  EXPECT_EQ(child_pids().size(), 1U);
}

/// A map control over a real map core (OD-649), its cell frame "cell".
class CoreMapControl final : public IOccupancyMapControl {
 public:
  CoreMapControl() {
    occupancy_map::Config config;
    config.frame = frame_;
    config.resolution_m = 0.01;
    config.min_m = {-2.0, -2.0, -2.0};
    config.max_m = {2.0, 2.0, 2.0};
    config.max_nodes = 1U << 18U;
    config.max_snapshots = 4U;
    auto created = occupancy_map::Map::Create(config);
    if (!std::holds_alternative<std::unique_ptr<occupancy_map::Map>>(created))
      throw std::runtime_error("occupancy map refused its configuration");
    map_ = std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created));
    max_bytes_ = occupancy_map::CapacityOf(config)->serialized_bytes;
    updater_.emplace(*map_, occupancy_map::SensorConfig{5.0});
  }

  /// The map's owner: one cloud of a cube of points around `center`
  /// (1 cm apart), seen from above, published at once.
  occupancy_map::Error publish(const Eigen::Vector3d &center) {
    std::vector<occupancy_map::Point> cloud;
    for (int x = -1; x <= 1; ++x)
      for (int y = -1; y <= 1; ++y)
        for (int z = -1; z <= 1; ++z)
          cloud.push_back({center.x() + 0.01 * x, center.y() + 0.01 * y, center.z() + 0.01 * z});
    stamp_ns_ += 1'000'000;
    const auto inserted = updater_->Insert({center.x(), center.y(), center.z() + 0.5}, cloud, {},
                                           stamp_ns_);
    if (inserted != occupancy_map::Error::kNone) return inserted;
    return map_->PublishDue(stamp_ns_);
  }
  [[nodiscard]] std::uint64_t revision() const { return map_->Read()->revision; }

  /// After an Install (a Load), Read is the empty revision, with the next
  /// incarnation.
  [[nodiscard]] OccupancyMapView Read() const noexcept override {
    const auto incarnation = incarnation_.load();
    return {incarnation, incarnation == 0U ? map_->Read() : map_->Empty()};
  }
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override {
    return incarnation_.load();
  }
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override { return max_bytes_; }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override {
    return map_->Empty();
  }
  [[nodiscard]] const std::string &Frame() const noexcept override { return frame_; }
  [[nodiscard]] CheckedOccupancyMask CheckMask(
      std::shared_ptr<const OccupancyMask> mask) const override {
    return {std::move(mask), OccupancyMaskRefusal::kNone};
  }
  [[nodiscard]] OccupancyMaskRefusal SetMask(std::uint64_t, CheckedOccupancyMask) override {
    return OccupancyMaskRefusal::kNone;
  }
  void SetMaskRequest(std::function<void()>) override {}
  [[nodiscard]] bool MasksSceneObjects() const override { return false; }
  std::uint64_t Clear() override { return 0U; }
  [[nodiscard]] std::uint64_t AppliedClear() const override { return 0U; }
  void Install() override { incarnation_.fetch_add(1U); }
  void AfterCommit() noexcept override {}
  void Retire() override {}

 private:
  std::string frame_{"cell"};
  std::unique_ptr<occupancy_map::Map> map_;
  std::optional<occupancy_map::Updater> updater_;  // Before the map goes.
  std::atomic<std::uint64_t> incarnation_{0U};
  std::size_t max_bytes_{};
  std::int64_t stamp_ns_ = 1'000'000'000;
};

/// A planner feed as MakeOccupancyMapHost makes it (no source).
std::shared_ptr<PlannerOccupancyMapFeed> feed_of(std::shared_ptr<IOccupancyMapControl> control) {
  auto initial = EncodeEmptyOccupancyMapForPlanner(*control);
  if (!initial.ok()) throw std::runtime_error("initial encoding failed");
  return std::make_shared<PlannerOccupancyMapFeed>(std::move(control), nullptr,
                                                   std::move(initial.value()));
}

/// Forwards to the real client and counts the map offers it gets; refuses
/// them (without forwarding) while `refuse` is set. With `pause_next` set,
/// the next offer, once counted, signals `paused` and waits for `resume`
/// before it is forwarded (a caller held between its preparation and its
/// offer).
class OfferCountingClient final : public IRoboPlanCandidateClient {
 public:
  explicit OfferCountingClient(ProcessContainedRoboPlanCandidateClient &client)
      : client_(client) {}
  [[nodiscard]] const RoboPlanCandidateBindingDTO &binding() const noexcept override {
    return client_.binding();
  }
  [[nodiscard]] Result<TrajectoryDTO> compute(const RoboPlanCandidateRequestDTO &request,
                                              std::stop_token stop) override {
    return client_.compute(request, std::move(stop));
  }
  [[nodiscard]] Result<TrajectoryDTO> compute_with_target(
      const RoboPlanCandidateRequestDTO &request, std::stop_token stop,
      std::optional<ControlledStateDTO> *target, std::optional<core::BlendSplitDTO>* blend_split,
      std::optional<std::uint64_t> *occupancy_map_revision) override {
    return client_.compute_with_target(request, std::move(stop), target, blend_split,
                                       occupancy_map_revision);
  }
  [[nodiscard]] Result<std::vector<double>> solve_ik(
      const Pose3DTO &goal, const ResolvedFrameDTO &base_frame,
      const ResolvedFrameDTO &tcp_frame, const ControlledStateDTO &seed_state,
      double timeout_s, std::stop_token stop,
      std::optional<std::uint64_t> *occupancy_map_revision) override {
    return client_.solve_ik(goal, base_frame, tcp_frame, seed_state, timeout_s, std::move(stop),
                            occupancy_map_revision);
  }
  [[nodiscard]] bool requires_retained_projection() const noexcept override {
    return client_.requires_retained_projection();
  }
  [[nodiscard]] Result<void> select_retained_projection(
      const RoboPlanCandidateProjectionDTO &projection) override {
    return client_.select_retained_projection(projection);
  }
  [[nodiscard]] Result<void> replace_retained_model(
      const RoboPlanWorkerModelDTO &model, std::shared_ptr<const void> &retired) override {
    return client_.replace_retained_model(model, retired);
  }
  [[nodiscard]] Result<void> offer_occupancy_map(std::shared_ptr<const RoboPlanOccupancyMap> map,
                                                const RoboPlanOccupancyMapOrder order) override {
    offers.push_back(map);
    orders.push_back(order);
    if (refuse) return Result<void>::Err(MakeError("occupancy_map_planner_bound_exceeded"));
    if (pause_next.exchange(false)) {
      paused.set_value();
      resume.wait();
    }
    return client_.offer_occupancy_map(std::move(map), order);
  }
  [[nodiscard]] Result<bool> restore_retired_occupancy_map(
      const std::shared_ptr<const RoboPlanOccupancyMap> &map,
      const RoboPlanOccupancyMapOrder order, std::shared_ptr<const void> &displaced) override {
    ++restores;
    return client_.restore_retired_occupancy_map(map, order, displaced);
  }

  int restores{0};
  std::vector<std::shared_ptr<const RoboPlanOccupancyMap>> offers;
  std::vector<RoboPlanOccupancyMapOrder> orders;
  bool refuse{false};
  std::atomic<bool> pause_next{false};
  std::promise<void> paused;
  std::shared_future<void> resume;

 private:
  ProcessContainedRoboPlanCandidateClient &client_;
};

// The planner path (OD-649): a map published by the map's owner reaches the
// worker through the offering client before a request (before_request, as
// RoboPlanPlannerBackend calls it, with no lock held); an unchanged revision is not offered again, a new one is; a model
// replacement (which drops the worker's offer) is followed by the same map
// again; a Load without a map offers none. The worker prepares an offer
// beside its planning, so a request uses it once acknowledged.
TEST(ProcessContainedCandidateClientTest, OfferingClientBringsTheCellsMapToTheWorker) {
  SeparatedSceneRoots roots("occupancy-offering");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto real = retained_map_client(fixture);
  select_map_projection(real);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto control = std::make_shared<CoreMapControl>();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  OccupancyMapOfferingClient client(std::move(counting), slot);
  const auto plan = [&] {
    client.before_request();
    std::optional<std::uint64_t> revision = 999U;
    auto result = client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision);
    static_cast<void>(result);
    return revision;
  };

  EXPECT_FALSE(plan());  // No map in the cell: nothing offered.
  EXPECT_TRUE(recorded->offers.empty());

  slot->Bind(feed_of(control));
  ASSERT_EQ(control->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  const auto first = control->revision();
  static_cast<void>(plan());  // Offers the map.
  ASSERT_EQ(recorded->offers.size(), 1U);
  ASSERT_NE(recorded->offers.back(), nullptr);
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(first));
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(first));
  EXPECT_EQ(recorded->offers.size(), 1U);  // Unchanged revision: no new offer.

  ASSERT_EQ(control->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.1)),
            occupancy_map::Error::kNone);
  const auto second = control->revision();
  ASSERT_GT(second, first);
  static_cast<void>(plan());
  ASSERT_EQ(recorded->offers.size(), 2U);
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(second));

  ASSERT_TRUE(replace_model(client, fixture.model).ok());
  select_map_projection(client);
  static_cast<void>(plan());
  ASSERT_EQ(recorded->offers.size(), 3U);
  EXPECT_EQ(recorded->offers.back(), recorded->offers[1]);
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(second));

  slot->Bind(nullptr);  // A Load without a map.
  static_cast<void>(plan());
  ASSERT_EQ(recorded->offers.size(), 4U);
  EXPECT_EQ(recorded->offers.back(), nullptr);
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  EXPECT_FALSE(plan());
  EXPECT_EQ(recorded->offers.size(), 4U);
}

// The first request after a Load that replaces the cell's map, or removes
// it, plans with the new map or with none: never with the previous one,
// which the worker held occupied. The same worker enters the new map
// generation at that request (the map travels with it); nothing waits for an
// acknowledgement. A caller held between preparing the previous map's
// revision and offering it, resumed after the Load with no other caller in
// between, does not bring it back: its admission (as RoboPlanPlannerBackend
// admits, a memory-only read of the installed binding) finds the Load and
// prepares for it, so its own request plans with the new map.
TEST(ProcessContainedCandidateClientTest,
     TheFirstRequestAfterAReplacedOrRemovedMapNeverPlansWithThePreviousOne) {
  SeparatedSceneRoots roots("occupancy-replaced");
  const auto fixture = map_fixture(roots.package_root);
  auto real = map_client(fixture);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  OccupancyMapOfferingClient client(std::move(counting), slot);
  // Preparation, then admission as RoboPlanPlannerBackend::plan does it.
  const auto plan = [&] {
    const auto prepared = client.before_request();
    if (client.installed_occupancy_map_generation() > prepared)
      static_cast<void>(client.before_request());
    static_cast<void>(client.restore_occupancy_map_offer());
    std::optional<std::uint64_t> revision = 999U;
    auto result = client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision);
    return MapPlanned{std::move(result), revision};
  };
  // The previous map, occupied at the goal, is the worker's: the goal is
  // refused for colliding with it.
  auto previous = std::make_shared<CoreMapControl>();
  auto previous_feed = feed_of(previous);
  slot->Bind(previous_feed);
  ASSERT_EQ(previous->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  const auto occupied = previous->revision();
  const auto blocked = plan();
  EXPECT_EQ(blocked.map_revision, std::optional<std::uint64_t>(occupied));
  ASSERT_FALSE(blocked.result.ok());
  EXPECT_TRUE(collides_with_map(blocked.result.error()))
      << core::ErrorJson(blocked.result.error());
  const auto workers = child_pids();
  ASSERT_EQ(workers.size(), 1U);
  slot->Bind(previous_feed);  // A Load that keeps the map: nothing changes.
  EXPECT_EQ(plan().map_revision, std::optional<std::uint64_t>(occupied));
  const auto kept_offers = recorded->offers.size();

  // A later revision of the previous map, prepared by a caller that is then
  // held before its offer.
  ASSERT_EQ(previous->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.01)),
            occupancy_map::Error::kNone);
  std::promise<void> resume;
  recorded->resume = resume.get_future().share();
  auto paused = recorded->paused.get_future();
  recorded->pause_next.store(true);
  std::future<MapPlanned> held;
  struct Resumer final {
    std::promise<void> &resume;
    ~Resumer() {  // Never leaves the held caller waiting, even on a failure.
      try {
        resume.set_value();
      } catch (const std::future_error &) {
      }
    }
  } resumer{resume};  // After `held`: resumes before `held` is joined.
  held = std::async(std::launch::async, plan);
  paused.wait();
  ASSERT_EQ(recorded->offers.size(), kept_offers + 1U);

  // A Load replaces the map with a new, empty one (its own, lower,
  // revisions) after that preparation, before admission. The held caller
  // resumes with no other caller in between: its previous-map offer still
  // reaches the client, but at admission the installed binding is newer, so
  // the new map (its initial bytes, made with the map, attached at Bind) is
  // offered and entered.
  auto replacement = std::make_shared<CoreMapControl>();
  slot->Bind(feed_of(replacement));
  const auto fresh = replacement->revision();
  ASSERT_LT(fresh, occupied);
  resume.set_value();
  const auto first = held.get();
  ASSERT_TRUE(first.result.ok()) << core::ErrorJson(first.result.error());
  EXPECT_EQ(first.map_revision, std::optional<std::uint64_t>(fresh));
  ASSERT_EQ(recorded->offers.size(), kept_offers + 2U);
  EXPECT_LT(recorded->orders[kept_offers], recorded->orders.back());
  const auto next = plan();
  ASSERT_TRUE(next.result.ok()) << core::ErrorJson(next.result.error());
  EXPECT_EQ(next.map_revision, std::optional<std::uint64_t>(fresh));

  // Back to the occupied map: its first request is refused by it again.
  slot->Bind(previous_feed);
  const auto again = plan();
  EXPECT_EQ(again.map_revision, std::optional<std::uint64_t>(previous->revision()));
  ASSERT_FALSE(again.result.ok());
  EXPECT_TRUE(collides_with_map(again.result.error()))
      << core::ErrorJson(again.result.error());

  // A Load that removes the map: its first request reaches the goal, with no
  // map revision, and so does the next.
  slot->Bind(nullptr);
  const auto removed = plan();
  ASSERT_TRUE(removed.result.ok()) << core::ErrorJson(removed.result.error());
  EXPECT_FALSE(removed.map_revision);
  EXPECT_EQ(recorded->offers.back(), nullptr);
  const auto still_removed = plan();
  ASSERT_TRUE(still_removed.result.ok()) << core::ErrorJson(still_removed.result.error());
  EXPECT_FALSE(still_removed.map_revision);
  // No worker was restarted for any of it.
  EXPECT_EQ(child_pids(), workers);
}

// A model replacement (an Apply, under the backend's projection lock) between
// a request's preparation and its admission retires the worker's offer; the
// map's binding is unchanged. Admission (as RoboPlanPlannerBackend admits)
// restores the latest prepared map in its place, in memory; the replaced
// worker's next start is initialized with it, so the request plans with it,
// never without it. Once restored, nothing is restored or offered again.
TEST(ProcessContainedCandidateClientTest,
     AModelReplacementBetweenPreparationAndAdmissionNeverPlansWithoutTheMap) {
  SeparatedSceneRoots roots("occupancy-model-admission");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto real = retained_map_client(fixture);
  select_map_projection(real);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto control = std::make_shared<CoreMapControl>();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  slot->Bind(feed_of(control));
  OccupancyMapOfferingClient client(std::move(counting), slot);
  const auto admit_and_plan = [&](const std::uint64_t prepared) {
    if (client.installed_occupancy_map_generation() > prepared)
      static_cast<void>(client.before_request());
    static_cast<void>(client.restore_occupancy_map_offer());
    std::optional<std::uint64_t> revision = 999U;
    auto result = client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision);
    return MapPlanned{std::move(result), revision};
  };
  ASSERT_EQ(control->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  const auto occupied = control->revision();
  const auto blocked = admit_and_plan(client.before_request());
  EXPECT_EQ(blocked.map_revision, std::optional<std::uint64_t>(occupied));
  ASSERT_FALSE(blocked.result.ok());
  EXPECT_TRUE(collides_with_map(blocked.result.error(), kMapBodyId))
      << core::ErrorJson(blocked.result.error());
  ASSERT_EQ(recorded->offers.size(), 1U);

  const auto prepared = client.before_request();
  EXPECT_EQ(recorded->offers.size(), 1U);  // The worker has it: nothing offered.
  ASSERT_TRUE(replace_model(client, fixture.model).ok());
  select_map_projection(client);
  const auto replaced = admit_and_plan(prepared);
  EXPECT_EQ(replaced.map_revision, std::optional<std::uint64_t>(occupied));
  ASSERT_FALSE(replaced.result.ok());
  EXPECT_TRUE(collides_with_map(replaced.result.error(), kMapBodyId))
      << core::ErrorJson(replaced.result.error());
  EXPECT_EQ(recorded->restores, 1);
  EXPECT_EQ(recorded->offers.size(), 1U);  // Restored, not offered.

  const auto next = admit_and_plan(client.before_request());
  EXPECT_EQ(next.map_revision, std::optional<std::uint64_t>(occupied));
  EXPECT_EQ(recorded->restores, 1);  // Restored once.
  EXPECT_EQ(recorded->offers.size(), 1U);
}

// The restore only puts the latest prepared map in place of the retired
// offer, under the backend's lock, sending nothing: with a worker started
// again before the admission (its map channel present), the channel's normal
// delivery brings the restored map. An offer made since the replacement (a
// live, newer one) is left alone by a restore of the older map.
TEST(ProcessContainedCandidateClientTest,
     ARestoreReplacesARetiredOfferAndLeavesANewerLiveOneAlone) {
  using Access = ProcessContainedCandidateClientTestAccess;
  SeparatedSceneRoots roots("occupancy-restore-channel");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto real = retained_map_client(fixture);
  select_map_projection(real);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto control = std::make_shared<CoreMapControl>();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  slot->Bind(feed_of(control));
  OccupancyMapOfferingClient client(std::move(counting), slot);
  const auto unadmitted = [&] {
    std::optional<std::uint64_t> revision = 999U;
    auto result = client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision);
    return MapPlanned{std::move(result), revision};
  };
  ASSERT_EQ(control->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  const auto occupied = control->revision();
  client.before_request();
  ASSERT_EQ(unadmitted().map_revision, std::optional<std::uint64_t>(occupied));
  ASSERT_EQ(recorded->offers.size(), 1U);

  // A replacement, then a request that starts the worker again before this
  // admission: the worker starts with the retired offer (no map).
  ASSERT_TRUE(replace_model(client, fixture.model).ok());
  select_map_projection(client);
  EXPECT_FALSE(unadmitted().map_revision);
  ASSERT_GE(Access::occupancy_map_channel(real), 0);
  const auto restored = client.restore_occupancy_map_offer();
  EXPECT_FALSE(restored.refusal);
  EXPECT_EQ(restored.held, recorded->offers.front());
  EXPECT_EQ(recorded->restores, 1);
  ASSERT_TRUE(wait_for_map_acknowledgement(real));  // Normal delivery.
  const auto delivered = unadmitted();
  EXPECT_EQ(delivered.map_revision, std::optional<std::uint64_t>(occupied));
  ASSERT_FALSE(delivered.result.ok());
  EXPECT_TRUE(collides_with_map(delivered.result.error(), kMapBodyId))
      << core::ErrorJson(delivered.result.error());

  // Again, but a newer offer is made (live) before the older map's restore.
  ASSERT_TRUE(replace_model(client, fixture.model).ok());
  select_map_projection(client);
  EXPECT_FALSE(unadmitted().map_revision);
  ASSERT_GE(Access::occupancy_map_channel(real), 0);
  ASSERT_EQ(control->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.1)),
            occupancy_map::Error::kNone);
  const auto newer = control->revision();
  client.before_request();
  ASSERT_EQ(recorded->offers.size(), 2U);
  std::shared_ptr<const void> observed;
  const auto left = real.restore_retired_occupancy_map(recorded->offers.front(),
                                                       recorded->orders.front(), observed);
  ASSERT_TRUE(left.ok());
  EXPECT_TRUE(left.value());  // A later offer is live.
  EXPECT_NE(observed, nullptr);  // The newest it saw, for after the lock.
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  EXPECT_EQ(unadmitted().map_revision, std::optional<std::uint64_t>(newer));
  EXPECT_FALSE(client.restore_occupancy_map_offer().held);  // Nothing to restore.
}

// SX's interleaving (OD-649): caller A has copied generation G's newer
// revision and is held before the inner client; a Load binds G+1; caller B
// prepares G+1, loads the inner client's (old) model epoch and is held before
// publishing; the model is replaced (G retired); A then publishes G live in
// the new epoch; B's publication step drops its offer (another epoch).
// Neither records an offer for the new
// epoch. B's admission finds no newer binding and restores: the earlier live
// G is advanced to G+1, which is recorded as offered (a later unchanged
// request offers nothing) and is what B and later requests plan with.
TEST(ProcessContainedCandidateClientTest,
     ARestoreAdvancesAnEarlierLiveOfferPublishedAcrossTheReplacement) {
  using Access = ProcessContainedCandidateClientTestAccess;
  SeparatedSceneRoots roots("occupancy-restore-race");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto real = retained_map_client(fixture);
  select_map_projection(real);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  OccupancyMapOfferingClient client(std::move(counting), slot);
  const auto admitted = [&](const std::uint64_t prepared) {
    if (client.installed_occupancy_map_generation() > prepared)
      static_cast<void>(client.before_request());
    const auto restore = client.restore_occupancy_map_offer();
    EXPECT_FALSE(restore.refusal);
    std::optional<std::uint64_t> revision = 999U;
    auto result = client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision);
    return MapPlanned{std::move(result), revision};
  };
  const auto plan = [&] { return admitted(client.before_request()); };
  // Generation G: occupied at the goal, the worker's.
  auto previous = std::make_shared<CoreMapControl>();
  slot->Bind(feed_of(previous));
  const auto g = slot->Generation();
  ASSERT_EQ(previous->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  ASSERT_FALSE(plan().result.ok());

  // A: a newer revision of G, held before the inner client.
  ASSERT_EQ(previous->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.01)),
            occupancy_map::Error::kNone);
  std::promise<void> resume_a;
  recorded->resume = resume_a.get_future().share();
  auto a_paused = recorded->paused.get_future();
  recorded->pause_next.store(true);
  struct Resumer final {
    std::promise<void> &resume;
    ~Resumer() {  // Never leaves a held caller waiting, even on a failure.
      try {
        resume.set_value();
      } catch (const std::future_error &) {
      }
    }
  };
  std::promise<void> resume_b;
  std::promise<void> b_held;
  auto b_paused = b_held.get_future();
  const auto b_resumed = resume_b.get_future().share();
  std::future<std::uint64_t> a;
  std::future<std::pair<MapPlanned, MapPlanned>> b;
  Resumer resumer_a{resume_a};  // After the futures: resumes before joins.
  Resumer resumer_b{resume_b};
  a = std::async(std::launch::async, [&] { return client.before_request(); });
  a_paused.wait();

  // A Load binds G+1 (a new, empty map).
  auto replacement = std::make_shared<CoreMapControl>();
  slot->Bind(feed_of(replacement));
  ASSERT_EQ(slot->Generation(), g + 1U);
  const auto fresh = replacement->Read().snapshot->revision;

  // B: prepares G+1; held in the inner client after loading the old epoch.
  Access::before_next_offer_publication(real, [&] {
    b_held.set_value();
    b_resumed.wait();
  });
  // B's request starts the new model's worker; the later unchanged request
  // runs on the same thread, as a host's planning thread serves successive
  // requests.
  b = std::async(std::launch::async, [&] {
    const auto prepared = client.before_request();
    auto planned = admitted(prepared);
    const auto offers_after_b = recorded->offers.size();
    const auto restores_after_b = recorded->restores;
    auto next = plan();
    EXPECT_EQ(recorded->offers.size(), offers_after_b);
    EXPECT_EQ(recorded->restores, restores_after_b);
    return std::pair{std::move(planned), std::move(next)};
  });
  b_paused.wait();
  const auto offers_before = recorded->offers.size();

  ASSERT_TRUE(replace_model(client, fixture.model).ok());  // G retired.
  select_map_projection(client);  // As the Apply selects its projection.
  resume_a.set_value();
  EXPECT_EQ(a.get(), g);  // A published live G in the new epoch.
  resume_b.set_value();   // B's offer is dropped; B admits and restores.
  const auto [planned, next] = b.get();
  ASSERT_TRUE(planned.result.ok()) << core::ErrorJson(planned.result.error());
  EXPECT_EQ(planned.map_revision, std::optional<std::uint64_t>(fresh));  // G+1, live.

  // Recorded as offered: an unchanged request offers and restores nothing,
  // and plans with G+1.
  ASSERT_TRUE(next.result.ok()) << core::ErrorJson(next.result.error());
  EXPECT_EQ(next.map_revision, std::optional<std::uint64_t>(fresh));
  EXPECT_EQ(recorded->offers.size(), offers_before);
  EXPECT_EQ(recorded->restores, 1);
}

// The restore publishes in the inner client's one serialized publication
// step and hands out the newest offer that step saw. A publisher that swaps
// between the restore's start and that step releases what it displaced
// itself, on its own thread; the offer the restore displaces (here holding
// the last reference of its map's memfd) is released only by its caller,
// after the projection lock.
TEST(ProcessContainedCandidateClientTest,
     ARestoreReleasesWhatItDisplacesOnlyAfterTheProjectionLock) {
  using Access = ProcessContainedCandidateClientTestAccess;
  SeparatedSceneRoots roots("occupancy-restore-release");
  const auto fixture = map_fixture(roots.package_root);
  auto real = map_client(fixture);
  auto control = std::make_shared<CoreMapControl>();
  const auto sealed = [&] { return EncodeEmptyOccupancyMapForPlanner(*control).value(); };
  const auto open = [](const int descriptor) { return ::fcntl(descriptor, F_GETFD) != -1; };
  const auto order = [](const std::uint64_t revision) {
    return RoboPlanOccupancyMapOrder{1U, true, 0U, revision};
  };
  // X: the newest offer, held by the client only.
  auto x = sealed();
  const int x_descriptor = x->descriptor();
  ASSERT_TRUE(real.offer_occupancy_map(std::move(x), order(1U)).ok());
  auto y = sealed();
  const int y_descriptor = y->descriptor();
  const auto z = sealed();
  // A publisher swaps Y in between the restore's start and its step; X's
  // last reference goes on the publisher's thread.
  Access::before_next_restore_publication(real, [&] {
    std::thread publisher([&] { EXPECT_TRUE(real.offer_occupancy_map(std::move(y), order(2U)).ok()); });
    publisher.join();
  });
  std::shared_mutex projection;  // As the backend's projection lock.
  std::shared_ptr<const void> displaced;
  {
    std::unique_lock lock(projection);
    const auto restored = real.restore_retired_occupancy_map(z, order(3U), displaced);
    ASSERT_TRUE(restored.ok());
    EXPECT_TRUE(restored.value());  // Z is live.
    EXPECT_FALSE(open(x_descriptor));  // Released by the publisher.
    EXPECT_TRUE(open(y_descriptor));   // Its last reference is handed out.
    ASSERT_NE(displaced, nullptr);
  }
  displaced.reset();  // After the projection lock.
  EXPECT_FALSE(open(y_descriptor));
}

// A model replacement retires the newest offer and, asked for it, hands the
// retired offer out (it may hold its map's last reference): the caller (the
// backend) releases it after its projection lock, so the memfd never closes
// under it.
TEST(ProcessContainedCandidateClientTest,
     AModelReplacementHandsOutItsRetiredOfferForReleaseAfterTheProjectionLock) {
  SeparatedSceneRoots roots("occupancy-retire-release");
  const auto fixture = make_contact_fixture(roots.package_root);
  auto real = retained_map_client(fixture);
  select_map_projection(real);
  auto control = std::make_shared<CoreMapControl>();
  const auto open = [](const int descriptor) { return ::fcntl(descriptor, F_GETFD) != -1; };
  // X: the newest offer, held by the client only.
  auto x = EncodeEmptyOccupancyMapForPlanner(*control).value();
  const int x_descriptor = x->descriptor();
  ASSERT_TRUE(real.offer_occupancy_map(std::move(x), RoboPlanOccupancyMapOrder{1U, true, 0U, 1U})
                  .ok());
  std::shared_mutex projection;  // As the backend's projection lock.
  std::shared_ptr<const void> retired;
  {
    std::unique_lock lock(projection);
    ASSERT_TRUE(real.replace_retained_model(fixture.model, retired).ok());
    EXPECT_TRUE(open(x_descriptor));  // Its last reference is handed out.
    ASSERT_NE(retired, nullptr);
  }
  retired.reset();  // After the projection lock.
  EXPECT_FALSE(open(x_descriptor));
}

// A Load that keeps the map installs it again: the planner enters a new map
// generation (OD-649), so a caller that prepared the previous installation's
// newer revision and is held until after that Load is admitted with the new
// installation's map (its empty revision), never the previous one, on the
// same worker, with no wait for an acknowledgement.
TEST(ProcessContainedCandidateClientTest,
     AKeptMapInstalledAgainNeverPlansWithThePreviousInstallationsMap) {
  SeparatedSceneRoots roots("occupancy-kept-installed");
  const auto fixture = map_fixture(roots.package_root);
  auto real = map_client(fixture);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  OccupancyMapOfferingClient client(std::move(counting), slot);
  const auto plan = [&] {
    const auto prepared = client.before_request();
    if (client.installed_occupancy_map_generation() > prepared)
      static_cast<void>(client.before_request());
    static_cast<void>(client.restore_occupancy_map_offer());
    std::optional<std::uint64_t> revision = 999U;
    auto result = client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision);
    return MapPlanned{std::move(result), revision};
  };
  auto control = std::make_shared<CoreMapControl>();
  const auto feed = feed_of(control);
  slot->Bind(feed);
  ASSERT_EQ(control->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  const auto blocked = plan();
  EXPECT_EQ(blocked.map_revision, std::optional<std::uint64_t>(control->revision()));
  ASSERT_FALSE(blocked.result.ok());
  EXPECT_TRUE(collides_with_map(blocked.result.error()))
      << core::ErrorJson(blocked.result.error());
  const auto workers = child_pids();
  ASSERT_EQ(workers.size(), 1U);
  const auto generation = slot->Generation();

  // A newer revision of the installed map, prepared by a caller that is then
  // held before its offer.
  ASSERT_EQ(control->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.01)),
            occupancy_map::Error::kNone);
  const auto held_offer = recorded->offers.size();
  std::promise<void> resume;
  recorded->resume = resume.get_future().share();
  auto paused = recorded->paused.get_future();
  recorded->pause_next.store(true);
  std::future<MapPlanned> held;
  struct Resumer final {
    std::promise<void> &resume;
    ~Resumer() {  // Never leaves the held caller waiting, even on a failure.
      try {
        resume.set_value();
      } catch (const std::future_error &) {
      }
    }
  } resumer{resume};  // After `held`: resumes before `held` is joined.
  held = std::async(std::launch::async, plan);
  paused.wait();

  // The Load keeps the feed and installs the map again (emptied).
  control->Install();
  slot->Bind(feed);
  EXPECT_EQ(slot->Generation(), generation + 1U);
  const auto emptied = control->Read().snapshot->revision;
  resume.set_value();
  const auto first = held.get();
  ASSERT_TRUE(first.result.ok()) << core::ErrorJson(first.result.error());
  EXPECT_EQ(first.map_revision, std::optional<std::uint64_t>(emptied));
  ASSERT_EQ(recorded->offers.size(), held_offer + 2U);
  EXPECT_LT(recorded->orders[held_offer], recorded->orders.back());
  EXPECT_EQ(recorded->orders.back().generation, generation + 1U);
  const auto next = plan();
  ASSERT_TRUE(next.result.ok()) << core::ErrorJson(next.result.error());
  EXPECT_EQ(next.map_revision, std::optional<std::uint64_t>(emptied));
  EXPECT_EQ(child_pids(), workers);
}

// A refused offer is not the worker's: the worker keeps the map it had (its
// revision is what a request reports), the refused revision is not offered
// again, and a newer one is.
TEST(ProcessContainedCandidateClientTest, ARefusedOfferIsNotTakenAsTheWorkersMap) {
  using Kind = HostErrorReport::Kind;
  testing_support::ScopedHostErrorHistory history;
  SeparatedSceneRoots roots("occupancy-refused");
  const auto fixture = map_fixture(roots.package_root);
  auto real = map_client(fixture);
  auto counting = std::make_unique<OfferCountingClient>(real);
  auto *recorded = counting.get();
  auto control = std::make_shared<CoreMapControl>();
  auto slot = std::make_shared<PlannerOccupancyMapSlot>();
  slot->Bind(feed_of(control));
  OccupancyMapOfferingClient client(std::move(counting), slot);
  const auto plan = [&] {
    client.before_request();
    std::optional<std::uint64_t> revision = 999U;
    static_cast<void>(
        client.compute_with_target(request(fixture), {}, nullptr, nullptr, &revision));
    return revision;
  };
  ASSERT_EQ(control->publish(finger_goal(fixture)), occupancy_map::Error::kNone);
  const auto accepted = control->revision();
  static_cast<void>(plan());
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  ASSERT_EQ(plan(), std::optional<std::uint64_t>(accepted));
  ASSERT_EQ(recorded->offers.size(), 1U);

  recorded->refuse = true;
  ASSERT_EQ(control->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.1)),
            occupancy_map::Error::kNone);
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(accepted));  // The worker's map stays.
  ASSERT_EQ(recorded->offers.size(), 2U);
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(accepted));
  EXPECT_EQ(recorded->offers.size(), 2U);  // Not offered again.
  // Another refused revision is the same condition in History.
  ASSERT_EQ(control->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.15)),
            occupancy_map::Error::kNone);
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(accepted));
  ASSERT_EQ(recorded->offers.size(), 3U);
  EXPECT_EQ(history->count(Kind::kRaised, "occupancy_map_planner_bound_exceeded"), 1U);
  EXPECT_EQ(history->count(Kind::kCleared), 0U);

  recorded->refuse = false;
  ASSERT_EQ(control->publish(finger_goal(fixture) + Eigen::Vector3d(0.0, 0.0, 0.2)),
            occupancy_map::Error::kNone);
  const auto newer = control->revision();
  static_cast<void>(plan());
  ASSERT_EQ(recorded->offers.size(), 4U);
  ASSERT_TRUE(wait_for_map_acknowledgement(real));
  EXPECT_EQ(plan(), std::optional<std::uint64_t>(newer));
  EXPECT_EQ(history->count(Kind::kRaised), 1U);
  EXPECT_EQ(history->count(Kind::kCleared), 1U);
}

} // namespace
} // namespace manyforge::roboplan_backend
