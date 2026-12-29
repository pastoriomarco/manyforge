#include "held_program_run.hpp"
#include "sealed_program_execution_capture.hpp"
#include <manyforge_core/types/program_io_condition.hpp>
#include <gtest/gtest.h>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/testing/request_key_fixture.hpp>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <manyforge_collision/manyforge_collision_engine.hpp>
#include <manyforge_core/execution_port_participant.hpp>
#include <manyforge_core/geometry/pose_math.hpp>
#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/motion_interrupt/stop_profile_mapper.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/runtime_collision_monitor.hpp>
#include <manyforge_core/runtime_collision_query_session.hpp>
#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/runtime_participant_registry.hpp>
#include <manyforge_core/testing/fake_execution_port.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_core/types/command_schema.hpp>
#include <manyforge_deployment/cell_collision_rule_members.hpp>
#include <manyforge_deployment/build_manifest.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_deployment/cell_static_frames.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
#include <manyforge_deployment/program_reference_validator.hpp>
#include <manyforge_deployment/resolved_stop_base_plan_resolver.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/verified_controller_lifecycle_expected_domain.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <manyforge_roboplan/retained_collision_world_projector.hpp>
#include <manyforge_roboplan/retained_collision_world_publisher.hpp>
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <manyforge_roboplan/occupancy_map_collision_source.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>
#include <manyforge_roboplan/occupancy_mask_authority.hpp>
#include <manyforge_roboplan/occupancy_mask_builder.hpp>
#include <manyforge_roboplan/retained_kinematic_state_projector.hpp>
#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <manyforge_roboplan/retained_execution_host.hpp>
#include <manyforge_roboplan/retained_observed_state_channel.hpp>
#include <manyforge_roboplan/retained_planner_scene_projection.hpp>
#include <manyforge_roboplan/retained_planning_model_stage.hpp>
#include <manyforge_roboplan/retained_scene_frame_resolver.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <numeric>
#include <optional>
#include <roboplan/core/geometry_wrappers.hpp>
#include <roboplan/core/scene.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <unistd.h>
#include <variant>
#include <vector>

#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
#include "fake_host_error_history.hpp"
#include "host_io_provider_installation.hpp"
#include "host_io_signal_runtime.hpp"
#include "host_io_output_channels.hpp"
#include "io_provider_lifecycle_product.hpp"
#include "pneumatic_program_fixture.hpp"
#include "program_root_fixture.hpp"
#include <manyforge_core/testing/addressed_request_fixtures.hpp>
#include <manyforge_component_manager/active_bundle_publication_store.hpp>
#include <manyforge_core/io_signal_ingress.hpp>
#include <manyforge_core/prepared_operation_participant_codec.hpp>
#include <manyforge_roboplan/retained_ros2_control_backend_factory.hpp>
#include <manyforge_roboplan/retained_execution_state_sink.hpp>
#include <manyforge_ros2_control_execution/ros2_gripper_command_backend.hpp>
#endif

#include "content_identity_internal.hpp"
#include "gripper_only_retention_fixture.hpp"
#include "lite6_retained_consumer_fixture.hpp"
#include "maintained_activation_fixture.hpp"
#include "catalog_artifact_store_internal.hpp"
#include "io_retained_fixture.hpp"
#include "lane_free_activation_fixture.hpp"
#include "managed_kernel_apply_fence_owner.hpp"
#include "mf2_joint_name_internal.hpp"
#include "product_backed_runtime_participant_resolver.hpp"
#include "retained_bundle_internal.hpp"
#include "retained_execution_host_internal.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>

namespace manyforge::roboplan_backend {
namespace {

using collision::ManyForgeCollisionEngine;
constexpr std::string_view kCanonicalCellFrame =
    "mf1_cell_7e6d927cd7a7eabf33d74af788ccc2b0f441014dcb310cd81814df016ce9213c";
constexpr std::string_view kZeroDigest =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";

[[nodiscard]] std::vector<RoboPlanJointLimitInput>
retained_joint_limit_rows(std::string_view urdf,
                          std::optional<std::string_view> srdf) {
  const auto documents = deployment::parse_model_documents_for_projection(
      urdf, srdf);
  std::vector<RoboPlanJointLimitInput> result;
  for (const auto& joint : documents.urdf.joints) {
    if (joint.type == deployment::UrdfJointType::kFixed ||
        joint.type == deployment::UrdfJointType::kFloating ||
        joint.type == deployment::UrdfJointType::kPlanar ||
        joint.mimic.has_value()) {
      continue;
    }
    if (!joint.limit.has_value() || !std::isfinite(joint.limit->velocity) ||
        joint.limit->velocity <= 0.0) {
      throw std::runtime_error("test retained joint has no velocity limit");
    }
    RoboPlanJointLimitInput row;
    row.joint_name = joint.name;
    row.maximum_velocity = {joint.limit->velocity};
    if (joint.type == deployment::UrdfJointType::kRevolute ||
        joint.type == deployment::UrdfJointType::kPrismatic) {
      if (!joint.limit->authored_lower.has_value() ||
          !joint.limit->authored_upper.has_value()) {
        throw std::runtime_error("test retained joint has incomplete bounds");
      }
      row.minimum_position = std::vector<double>{joint.limit->lower};
      row.maximum_position = std::vector<double>{joint.limit->upper};
    }
    if (joint.limit->acceleration.has_value()) {
      row.maximum_acceleration =
          std::vector<double>{*joint.limit->acceleration};
    }
    result.push_back(std::move(row));
  }
  std::sort(result.begin(), result.end(), [](const auto& left,
                                             const auto& right) {
    return left.joint_name < right.joint_name;
  });
  return result;
}

[[nodiscard]] std::vector<RoboPlanJointLimitInput>
retained_joint_limit_rows(
    const deployment::VerifiedRetainedPlanningModel& retained) {
  return retained_joint_limit_rows(
      retained.urdf_bytes(),
      retained.srdf_bytes().empty()
          ? std::optional<std::string_view>{}
          : std::optional<std::string_view>{retained.srdf_bytes()});
}

static_assert(!std::is_default_constructible_v<
              deployment::VerifiedRetainedProductArtifact>);
static_assert(
    !std::is_aggregate_v<deployment::VerifiedRetainedProductArtifact>);
static_assert(
    !std::is_default_constructible_v<deployment::VerifiedRetainedModelMap>);
static_assert(!std::is_aggregate_v<deployment::VerifiedRetainedModelMap>);
static_assert(!std::is_default_constructible_v<
              deployment::VerifiedRetainedProjectionInput>);
static_assert(
    !std::is_aggregate_v<deployment::VerifiedRetainedProjectionInput>);

[[nodiscard]] core::LogicalSceneSnapshotRoot
make_projection_runtime_shadow_snapshot(const core::CellId &cell_id) {
  core::CollisionPolicySnapshot policy;
  policy.revision = {1U,
                     std::string(core::kCanonicalEmptyCollisionPolicyDigest)};
  auto snapshot = std::make_shared<core::LogicalSceneSnapshotDTO>(
      core::LogicalSceneSnapshotDTO{
          core::SceneRevision{
              core::logical_scene_identity::MintSceneId({
                  cell_id,
                  core::BootstrapId("projection_runtime_shadow"),
                  core::BootstrapGeneration(1U),
              }),
              1U, core::ContentDigest(std::string(kZeroDigest))},
          cell_id,
          0U,
          0U,
          0U,
          std::move(policy),
          {},
          {},
      });
  snapshot->revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(*snapshot);
  if (!snapshot->locally_valid()) {
    throw std::logic_error(
        "test-only projection runtime-shadow snapshot is invalid");
  }
  return core::LogicalSceneSnapshotRoot(std::move(snapshot));
}

[[nodiscard]] core::LogicalSceneSnapshotDTO make_collision_scene_snapshot(
    const core::CellId &cell_id, const std::uint64_t scene_revision_id,
    const core::SceneResourceId &scene_resource_id, const double x_m,
    const double extent_m,
    std::optional<core::SceneObjectProviderEvidenceDTO> provider_evidence =
        std::nullopt) {
  auto base = make_projection_runtime_shadow_snapshot(cell_id);
  core::LogicalSceneSnapshotDTO snapshot = *base.shared();
  snapshot.revision.revision_id = scene_revision_id;
  snapshot.transaction_sequence = scene_revision_id - 1U;
  snapshot.topology_epoch = scene_revision_id - 1U;
  snapshot.objects.push_back(core::SceneObjectSnapshotDTO{
      scene_resource_id,
      {core::BoxShapeDTO{{extent_m, extent_m, extent_m}}},
      core::CellFixedSceneObjectPlacementDTO{
          cell_id,
          {{x_m, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}},
      },
      std::move(provider_evidence),
  });
  snapshot.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(snapshot);
  if (!snapshot.locally_valid()) {
    throw std::logic_error("test collision logical-scene snapshot is invalid");
  }
  return snapshot;
}

class ScopedTemporaryRoot final {
public:
  ScopedTemporaryRoot() {
    std::filesystem::path pattern = std::filesystem::temp_directory_path() /
                                    "manyforge-lite6-retained-consumer-XXXXXX";
    std::string owned_pattern = pattern.string();
    char *created = ::mkdtemp(owned_pattern.data());
    if (created == nullptr) {
      throw std::runtime_error(
          "cannot create retained Lite6 consumer test root");
    }
    path_ = created;
  }

  ~ScopedTemporaryRoot() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

  ScopedTemporaryRoot(const ScopedTemporaryRoot &) = delete;
  ScopedTemporaryRoot &operator=(const ScopedTemporaryRoot &) = delete;

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

private:
  std::filesystem::path path_;
};

class ScopedCurrentDirectory final {
public:
  explicit ScopedCurrentDirectory(const std::filesystem::path &replacement)
      : previous_(std::filesystem::current_path()) {
    std::filesystem::current_path(replacement);
  }

  ~ScopedCurrentDirectory() {
    std::error_code ignored;
    std::filesystem::current_path(previous_, ignored);
  }

  ScopedCurrentDirectory(const ScopedCurrentDirectory &) = delete;
  ScopedCurrentDirectory &operator=(const ScopedCurrentDirectory &) = delete;

private:
  std::filesystem::path previous_;
};

[[nodiscard]] deployment::VerifiedRetainedPlanningModel
load_lite6_planning_model(const std::filesystem::path &package_root,
                          const deployment::RetainedPlanningModelQuery &query) {
  const deployment::FilesystemVerifiedRetainedPlanningModelSource source(
      package_root);
  auto model = source.get_verified(query);
  if (!model.has_value()) {
    throw std::logic_error(
        "durable Lite6 planning model was absent on exact point read");
  }
  return std::move(*model);
}

[[nodiscard]] deployment::VerifiedRetainedModelMap
load_lite6_model_map(const std::filesystem::path &package_root,
                     const deployment::RetainedModelMapQuery &query) {
  const deployment::FilesystemVerifiedRetainedModelMapSource source(
      package_root);
  auto model_map = source.get_verified(query);
  if (!model_map.has_value()) {
    throw std::logic_error(
        "durable Lite6 model map was absent on exact point read");
  }
  return std::move(*model_map);
}

template <typename Range, typename Predicate>
[[nodiscard]] const typename Range::value_type &
require_fixture_one(const Range &values, Predicate predicate,
                    std::string_view description) {
  const auto found = std::find_if(values.begin(), values.end(), predicate);
  if (found == values.end() ||
      std::find_if(std::next(found), values.end(), predicate) != values.end()) {
    throw std::logic_error("retained fixture has no sole " +
                           std::string(description));
  }
  return *found;
}

[[nodiscard]] core::RuntimeParticipantBinding make_fixture_runtime_participant(
    const deployment::RetainedBundle &bundle,
    const deployment::VerifiedRetainedModelMap &model_map,
    const core::ControllableComponentId &component_id,
    const core::CommandTargetId &target_id,
    std::optional<core::StateAuthorityClass> state_authority_override =
        std::nullopt,
    std::optional<core::ProgramCommandSchemaRefDTO> command_schema =
        std::nullopt,
    std::optional<core::RuntimeEpoch> provider_runtime_epoch = std::nullopt,
    std::optional<core::CapabilityId> selected_capability = std::nullopt) {
  const auto &graph = bundle.value().cell_graph;
  const auto &component = require_fixture_one(
      graph.controllable_components,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == component_id;
      },
      "controllable component");
  const auto &control_binding = require_fixture_one(
      graph.control_bindings,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == component_id &&
               candidate.command_target_id == target_id &&
               (!selected_capability ||
                candidate.capability_id == *selected_capability);
      },
      "component target control binding");
  const auto &control_domain = require_fixture_one(
      graph.control_domains,
      [&](const auto &candidate) {
        return candidate.control_domain_id == control_binding.control_domain_id;
      },
      "control domain");
  const auto &desired = require_fixture_one(
      bundle.value().desired_control_configurations,
      [&](const auto &candidate) {
        return candidate.control_domain_id ==
                   control_domain.control_domain_id &&
               candidate.control_domain_revision ==
                   control_domain.control_domain_revision;
      },
      "desired control configuration");
  const auto &desired_route = require_fixture_one(
      desired.binding_routes,
      [&](const auto &candidate) {
        return candidate.control_binding_id ==
                   control_binding.control_binding_id &&
               candidate.control_binding_revision ==
                   control_binding.control_binding_revision;
      },
      "desired control route");
  const auto *target = model_map.find_target(component_id, target_id);
  const auto *coordinate_map = model_map.find_binding(
      component_id, target_id, control_binding.control_binding_id);
  if (target == nullptr || coordinate_map == nullptr) {
    throw std::logic_error(
        "retained fixture target has no exact model coordinate map");
  }

  const auto model_instance =
      [&](const core::ModelInstanceId &id) -> const core::ModelInstanceDTO & {
    return require_fixture_one(
        graph.model_instances,
        [&](const auto &candidate) {
          return candidate.model_instance_id == id;
        },
        "model instance");
  };

  std::vector<core::ProgramModelRoleBindingDTO> model_bindings;
  for (const auto &binding : component.model_role_bindings) {
    const auto &model = model_instance(binding.model_instance_id);
    model_bindings.push_back({binding.model_role_id, binding.model_instance_id,
                              model.model_revision});
  }

  std::vector<core::RuntimeModelGroupBindingDTO> model_groups;
  for (const auto &group : target->model_groups) {
    model_groups.push_back({group.model_group_role_id, group.model_instance_id,
                            group.compiled_group_name,
                            group.expanded_compiled_joint_names});
  }

  std::vector<core::ProgramFrameBindingDTO> frame_bindings;
  for (const auto &resolution : target->frames) {
    std::visit(
        [&](const auto &frame) {
          using Frame = std::decay_t<decltype(frame)>;
          if constexpr (std::is_same_v<
                            Frame,
                            deployment::CompositionComponentModelFrame>) {
            // A target role may alias a component frame role in the qualified map.
            if (frame.controllable_component_id != component_id) {
              throw std::logic_error(
                  "retained fixture target frame ownership differs");
            }
            frame_bindings.push_back(
                {{frame.controllable_component_id, frame.frame_role_id}, frame.model_instance_id,
                 frame.model_revision, frame.compiled_frame_name});
          }
        },
        resolution.frame);
  }

  std::vector<core::RuntimeResourceBindingDTO> resources;
  for (const auto &binding : control_binding.resource_bindings) {
    const auto &row = require_fixture_one(
        coordinate_map->resources,
        [&](const auto &candidate) {
          return candidate.resource_id == binding.resource_id;
        },
        "resource coordinate row");
    if (row.resource_role_id != binding.resource_role_id ||
        row.coordinates.empty() || row.coordinates.front().derived_mimic) {
      throw std::logic_error(
          "retained fixture direct resource coordinate differs");
    }
    const auto &coordinate = row.coordinates.front();
    std::optional<core::CoordinateKind> kind;
    if (coordinate.coordinate_kind ==
            deployment::UrdfCoordinateKind::kAngular &&
        coordinate.unit == deployment::CompositionCoordinateUnit::kRadians) {
      kind = core::CoordinateKind::kAngular;
    } else if (coordinate.coordinate_kind ==
                   deployment::UrdfCoordinateKind::kLinear &&
               coordinate.unit ==
                   deployment::CompositionCoordinateUnit::kMeters) {
      kind = core::CoordinateKind::kLinear;
    }
    if (!kind.has_value()) {
      throw std::logic_error(
          "retained fixture resource has no supported canonical unit");
    }
    resources.push_back({binding.resource_role_id, binding.resource_id,
                         coordinate.source_joint_name,
                         coordinate.compiled_joint_name, *kind});
  }

  std::vector<core::ProgramCollisionBodyBindingDTO> collision_bodies;
  for (const auto &body : target->collision_bodies) {
    collision_bodies.push_back(
        {{component_id, body.collision_body_role_id}, body.model_instance_id,
         model_instance(body.model_instance_id).model_revision,
         body.compiled_link_names});
  }

  std::set<core::RuntimeUnitId> runtime_unit_ids(
      component.runtime_unit_ids.begin(), component.runtime_unit_ids.end());
  runtime_unit_ids.insert(control_domain.runtime_unit_ids.begin(),
                          control_domain.runtime_unit_ids.end());
  runtime_unit_ids.insert(control_binding.provider_runtime_unit_id);

  std::optional<core::RuntimeScaleRouteQualificationDTO>
      runtime_scale_qualification;
  const auto qualification = std::find_if(
      control_binding.runtime_scale_route_qualifications.begin(),
      control_binding.runtime_scale_route_qualifications.end(),
      [&](const auto &candidate) {
        return candidate.control_route_id == desired_route.control_route_id;
      });
  if (qualification !=
      control_binding.runtime_scale_route_qualifications.end()) {
    runtime_scale_qualification = *qualification;
  }

  std::vector<core::RuntimeCapabilityProviderPathDTO> supporting_providers;
  if (control_binding.capability_id ==
      core::CapabilityId("execution.trajectory.execute")) {
    const auto &planner = require_fixture_one(
        bundle.value().capability_provider_bindings,
        [&](const auto &candidate) {
          const auto *target =
              std::get_if<core::TargetBindingCapabilityProviderTargetDTO>(
                  &candidate.target);
          return candidate.capability_id ==
                     core::CapabilityId("planning.motion.joint_goal") &&
                 target != nullptr &&
                 target->controllable_component_id == component_id &&
                 target->command_target_id == target_id;
        },
        "joint-planner capability provider");
    std::set<core::RuntimeUnitId> planner_runtime_units;
    for (const auto &endpoint : planner.endpoint_bindings) {
      if (endpoint.source_kind !=
          core::CapabilityEndpointSourceKind::kRuntimeUnit) {
        continue;
      }
      const auto *runtime_unit =
          std::get_if<core::RuntimeUnitId>(&endpoint.source_id);
      if (runtime_unit == nullptr) {
        throw std::logic_error("planner endpoint source kind and value differ");
      }
      planner_runtime_units.insert(*runtime_unit);
    }
    if (planner_runtime_units.size() != 1U) {
      throw std::logic_error(
          "planner capability provider has no exact runtime-unit owner");
    }
    const auto planner_runtime_unit = *planner_runtime_units.begin();
    runtime_unit_ids.insert(planner_runtime_unit);
    supporting_providers.push_back(
        {planner.capability_id, planner.capability_definition_revision,
         planner.capability_provider_binding_id,
         planner.capability_provider_binding_revision,
         planner.provider_instance_id, planner.provider_manifest_id,
         planner.provider_manifest_revision, planner_runtime_unit,
         core::RuntimeEpoch("epoch." + planner_runtime_unit.value())});
  }

  std::vector<core::RuntimeUnitEpochBindingDTO> runtime_epochs;
  for (const auto &runtime_unit_id : runtime_unit_ids) {
    runtime_epochs.push_back(
        {runtime_unit_id,
         core::RuntimeEpoch("epoch." + runtime_unit_id.value())});
  }

  core::RuntimeParticipantBindingDTO value{
      core::ProgramRevision(std::string(kZeroDigest)),
      core::ProgramBindingId("aggregate.state.binding"),
      bundle.retained_bundle_id(),
      graph.graph_revision,
      component.controllable_component_id,
      component.component_type_id,
      component.component_type_revision,
      target_id,
      control_binding.capability_id,
      control_binding.capability_definition_revision,
      std::move(command_schema),
      std::move(model_bindings),
      std::move(model_groups),
      std::move(frame_bindings),
      std::move(resources),
      std::move(collision_bodies),
      core::RuntimeControlPathDTO{
          control_domain.control_domain_id,
          control_domain.control_domain_revision,
          control_binding.control_binding_id,
          control_binding.control_binding_revision,
          control_binding.control_interface_contract_id,
          control_binding.control_interface_revision,
          control_binding.controller_topology_id,
          control_binding.topology_revision,
          desired_route.control_route_id,
          desired.activation_set_id,
          core::ActiveControlConfigurationId("active.native"),
          core::ActiveControlConfigurationGeneration(1U),
          control_binding.provider_instance_id,
          control_binding.provider_manifest_id,
          control_binding.provider_manifest_revision,
          control_binding.provider_runtime_unit_id,
          provider_runtime_epoch.value_or(core::RuntimeEpoch(
              "epoch." + control_binding.provider_runtime_unit_id.value())),
          control_binding.state_authority_id,
          state_authority_override.value_or(
              control_binding.state_authority_class),
          control_binding.stop_evidence_policy_id,
          control_binding.stop_evidence_policy_revision,
          control_binding.containment_granularity,
          std::move(runtime_scale_qualification),
      },
      std::nullopt,
      std::move(supporting_providers),
      std::move(runtime_epochs),
  };
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) {
    throw std::logic_error("retained fixture runtime participant failed: " +
                           core::ErrorJson(sealed.error()));
  }
  return std::move(sealed.value());
}

[[nodiscard]] core::RuntimeParticipantBinding with_program_binding_identity(
    const core::RuntimeParticipantBinding &physical,
    const deployment::ProgramBinding &program_binding) {
  const auto &binding = program_binding.value();
  if (binding.component_bindings.size() != 1U ||
      binding.target_bindings.size() != 1U ||
      binding.component_bindings.front().component_id !=
          physical.value().controllable_component_id ||
      binding.target_bindings.front().target.command_target_id !=
          physical.value().command_target_id) {
    throw std::logic_error(
        "direct-control Program Binding crosses its physical participant");
  }
  auto value = physical.value();
  value.program_revision = binding.program_revision;
  value.program_binding_id = program_binding.program_binding_id();
  value.frame_bindings = binding.frame_bindings;
  auto sealed = core::verify_runtime_participant_binding(std::move(value));
  if (!sealed.ok()) {
    throw std::logic_error(
        "direct-control physical participant identity failed: " +
        core::ErrorJson(sealed.error()));
  }
  return std::move(sealed.value());
}

[[nodiscard]] core::ResolvedExecutionBindingDTO make_fixture_execution_binding(
    const core::RuntimeParticipantBinding &runtime,
    const core::FrameRoleId &base_role = core::FrameRoleId("base"),
    const core::FrameRoleId &tcp_role = core::FrameRoleId("tcp")) {
  const auto &value = runtime.value();
  if (!value.control_path.has_value() || value.model_groups.size() != 1U ||
      value.supporting_capability_provider_paths.size() != 1U) {
    throw std::logic_error(
        "fixture runtime participant has no sole motion/control path");
  }
  const auto &control = *value.control_path;
  const auto &planner = value.supporting_capability_provider_paths.front();
  const auto &group = value.model_groups.front();
  const auto base = require_fixture_one(
      value.frame_bindings,
      [&](const auto &candidate) {
        return candidate.reference.frame_id == base_role;
      },
      "base frame binding");
  const auto tcp = require_fixture_one(
      value.frame_bindings,
      [&](const auto &candidate) {
        return candidate.reference.frame_id == tcp_role;
      },
      "tcp frame binding");
  const auto model_revision = [&](const core::ModelInstanceId &model_id) {
    return require_fixture_one(
               value.model_bindings,
               [&](const auto &candidate) {
                 return candidate.model_instance_id == model_id;
               },
               "execution model binding")
        .model_revision;
  };
  std::vector<core::PlannerModelBindingDTO> models;
  for (const auto &model : value.model_bindings) {
    models.push_back({model.model_instance_id, model.model_revision});
  }
  std::vector<core::ResourceId> resources;
  std::vector<std::string> compiled_joint_names;
  for (const auto &resource : value.resources) {
    resources.push_back(resource.resource_id);
    compiled_joint_names.push_back(resource.compiled_resource_name);
  }
  std::vector<core::PlannerRuntimeUnitBindingDTO> runtime_units;
  for (const auto &runtime_unit : value.runtime_unit_epochs) {
    runtime_units.push_back(
        {runtime_unit.runtime_unit_id, runtime_unit.runtime_epoch});
  }
  return core::ResolvedExecutionBindingDTO{
      core::OperationNumber(1001U),
      core::OperationParticipantId{core::OperationNumber(902U), 1U},
      core::ControllerGoalId{core::OperationNumber(901U), 1U, 1U},
      value.program_revision,
      value.program_binding_id,
      core::ProgramRunNumber(116U),
      value.controllable_component_id,
      value.component_type_id,
      value.component_type_revision,
      value.command_target_id,
      value.capability_id,
      value.capability_definition_revision,
      core::PlannerCapabilityBindingDTO{
          planner.capability_id, planner.capability_definition_revision,
          planner.capability_provider_binding_id,
          planner.capability_provider_binding_revision,
          planner.provider_instance_id, planner.provider_manifest_id,
          planner.provider_manifest_revision, planner.provider_runtime_unit_id,
          planner.provider_runtime_epoch},
      std::move(models),
      core::PlannerModelGroupBindingDTO{
          group.model_group_role_id, group.model_instance_id,
          model_revision(group.model_instance_id), group.compiled_group_name,
          std::move(compiled_joint_names)},
      control.control_domain_id,
      control.control_domain_revision,
      control.control_binding_id,
      control.control_binding_revision,
      control.control_interface_contract_id,
      control.control_interface_revision,
      control.controller_topology_id,
      control.topology_revision,
      control.control_route_id,
      control.activation_set_id,
      control.active_control_configuration_id,
      control.active_control_configuration_generation,
      control.provider_instance_id,
      control.provider_manifest_id,
      control.provider_manifest_revision,
      control.provider_runtime_epoch,
      std::move(runtime_units),
      std::move(resources),
      core::ResolvedComponentModelFrameDTO{
          value.controllable_component_id, base.model_instance_id,
          base.reference.frame_id, base.compiled_frame_name, base.model_revision},
      core::ResolvedComponentModelFrameDTO{
          value.controllable_component_id, tcp.model_instance_id,
          tcp.reference.frame_id, tcp.compiled_frame_name, tcp.model_revision},
      {},
      {},
      control.runtime_scale_qualification,
      value.retained_bundle_id,
      value.graph_revision,
      {value.controllable_component_id, value.command_target_id},
      value.frame_bindings,
      value.collision_body_bindings,
      value.frame_bindings,
      value.collision_body_bindings};
}

[[nodiscard]] core::ObservedStateSnapshotDTO
make_fixture_state(const core::ObservedStateQueryContextDTO &context,
                   const std::vector<double> &positions_si,
                   std::uint64_t sequence, std::int64_t timestamp_ns) {
  if (positions_si.size() != context.coordinate_kinds.size()) {
    throw std::logic_error("fixture state dimension differs from context");
  }
  std::vector<core::CoordinatePositionDTO> positions;
  positions.reserve(positions_si.size());
  for (std::size_t index = 0U; index < positions_si.size(); ++index) {
    if (context.coordinate_kinds[index] == core::CoordinateKind::kAngular) {
      positions.emplace_back(core::AngularPositionDTO{positions_si[index]});
    } else {
      positions.emplace_back(core::LinearPositionDTO{positions_si[index]});
    }
  }
  core::ObservedStateSourceKind source_kind =
      core::ObservedStateSourceKind::kJointState;
  if (context.state_authority_class == core::StateAuthorityClass::kCommanded) {
    source_kind = core::ObservedStateSourceKind::kCommandedState;
  } else if (context.state_authority_class ==
             core::StateAuthorityClass::kPredicted) {
    source_kind = core::ObservedStateSourceKind::kPredictedState;
  }
  return {
      context.controllable_component_id,
      context.command_target_id,
      context.control_domain_id,
      context.control_domain_revision,
      context.control_binding_id,
      context.control_binding_revision,
      context.provider_instance_id,
      context.provider_manifest_id,
      context.provider_manifest_revision,
      context.controller_topology_id,
      context.topology_revision,
      context.control_route_id,
      context.active_control_configuration_id,
      context.active_control_configuration_generation,
      context.resources,
      sequence,
      context.joint_names,
      std::move(positions),
      std::nullopt,
      "fixture.state." + context.command_target_id.value(),
      context.runtime_epoch,
      source_kind,
      timestamp_ns,
      timestamp_ns,
      context.state_authority_id,
      context.state_authority_class,
      1U,
      context.freshness_budget_ns,
      true,
  };
}

[[nodiscard]] RoboPlanCandidateBindingDTO
make_candidate_binding(const core::RuntimeParticipantBinding &runtime) {
  const auto &value = runtime.value();
  if (value.model_groups.size() != 1U) {
    throw std::logic_error("fixture motion target has no sole model group");
  }
  const auto &group = value.model_groups.front();
  const auto model = std::find_if(
      value.model_bindings.begin(), value.model_bindings.end(),
      [&](const auto &candidate) {
        return candidate.model_instance_id == group.model_instance_id;
      });
  if (model == value.model_bindings.end()) {
    throw std::logic_error("fixture motion group has no model revision");
  }
  std::vector<core::ResourceId> resources;
  std::vector<std::string> joint_names;
  resources.reserve(value.resources.size());
  joint_names.reserve(value.resources.size());
  for (const auto &resource : value.resources) {
    resources.push_back(resource.resource_id);
    joint_names.push_back(resource.compiled_resource_name);
  }
  std::vector<core::ResolvedFrameDTO> frames;
  frames.reserve(value.frame_bindings.size());
  for (const auto &frame : value.frame_bindings) {
    frames.emplace_back(core::ResolvedComponentModelFrameDTO{
        frame.reference.component_id, frame.model_instance_id,
        frame.reference.frame_id, frame.compiled_frame_name, frame.model_revision});
  }
  return RoboPlanCandidateBindingDTO{
      value.controllable_component_id, value.command_target_id,
      group.model_instance_id,         model->model_revision,
      group.compiled_group_name,       std::move(resources),
      std::move(joint_names),          std::move(frames)};
}

// Active TCP: a fixture robot's runtime owner whose TCP list is its own
// `tcp` frame, its End-effector TCP and so its Active TCP.
[[nodiscard]] RobotTcpReader
fixture_robot_tcps(const core::RuntimeParticipantBinding &binding,
                   const deployment::ProgramBinding *program = nullptr) {
  const auto &value = binding.value();
  std::vector<RobotTcp> rows;
  for (const auto &frame : value.frame_bindings) {
    if (frame.reference.frame_id != core::FrameRoleId("tcp")) continue;
    // The TCP's contact bodies are the Program's frame associations, exactly
    // as the retained target declares them.
    std::vector<core::CollisionBodyRoleId> contact_bodies;
    if (program) {
      for (const auto &target : program->value().target_bindings)
        for (const auto &association : target.frame_associations)
          if (association.frame == frame.reference)
            contact_bodies = association.contact_body_role_ids;
    }
    rows.push_back(RobotTcp{{{value.controllable_component_id, value.command_target_id},
                             frame.reference},
                            frame, std::move(contact_bodies), true, false});
  }
  std::vector<TcpFrameAssociation> associations;
  for (const auto &row : rows) associations.push_back({row.entry, row.contact_body_role_ids});
  return [robot = value.controllable_component_id, state = ActiveTcp(std::move(rows), std::move(associations))](
             const core::ControllableComponentId &component) -> std::optional<ActiveTcp> {
    if (component != robot) return std::nullopt;
    return state;
  };
}

[[nodiscard]] core::OperationIntentDTO
make_motion_operation(const core::RuntimeParticipantBinding &binding,
                      const core::SceneRevision &scene_revision) {
  const auto &value = binding.value();
  std::vector<std::string> source_joint_names;
  source_joint_names.reserve(value.resources.size());
  for (const auto &resource : value.resources) {
    if (resource.coordinate_kind != core::CoordinateKind::kAngular ||
        !resource.source_joint_name.has_value() ||
        resource.source_joint_name->empty()) {
      throw std::logic_error(
          "fixture motion target has no source angular joint");
    }
    source_joint_names.push_back(*resource.source_joint_name);
  }
  std::vector<double> goal_positions(value.resources.size(), 0.0);
  if (!goal_positions.empty()) {
    goal_positions.front() = 0.05;
  }
  return core::OperationIntentDTO{
      core::PublicRequestContextDTO{core::TestRequestKey("request.native.motion.1"), "retained_product_consumer"},
      value.program_revision,
      value.program_binding_id,
      core::ProgramRunNumber(123U),
      value.graph_revision,
      value.retained_bundle_id,
      scene_revision,
      {core::OperationParticipantIntentDTO{
          {value.controllable_component_id, value.command_target_id}, value.capability_id,
          std::nullopt,
          core::MotionParticipantIntentDTO{
              core::MoveId("move.native.retained-projection"),
              {value.controllable_component_id, core::FrameRoleId("base")},
              core::TcpSelectorDTO(core::TcpEntryReferenceDTO{
                  {value.controllable_component_id, value.command_target_id},
                  {value.controllable_component_id, core::FrameRoleId("tcp")}}),
              core::TolerancesDTO{1.0e-4, 5.0e-3, 1.0e-2},
              core::SpeedProfileDTO{0.5, 0.5, std::nullopt},
              core::TimeoutsDTO{3.0, 5.0},
              core::CacheMode::kDefault,
              core::PlannerOverrideDTO{},
              core::MotionTargetModeDTO::kAbsolute,
              std::nullopt,
              std::nullopt,
              core::JointGoalDTO{std::move(source_joint_names),
                                 std::move(goal_positions)},
              {},
              {}}}}};
}

/// Holds a fence through the gate's ordinary acquisition, at the resource
/// generation the gate observes now. The scopes held here pin no predecessor
/// configuration: they name no domain, or the gate has no table reporting one.
void hold_fence(ManagedKernelAdmissionGate &gate,
                const core::ConfigurationFenceId &fence_id,
                const core::ConfigurationFenceScopeDTO &scope) {
  gate.AcquireFenceDurably(fence_id, scope,
                           gate.Observe(scope).operation_resource_generation,
                           {}, [] {});
}

[[nodiscard]] core::ConfigurationFenceScopeDTO make_runtime_fence_scope(
    const std::vector<const core::RuntimeParticipantBinding *> &bindings) {
  std::set<core::ControllableComponentId> components;
  std::map<core::ControlDomainId, core::ControlDomainRevision> domains;
  std::map<core::ControlBindingId, core::ControlBindingRevision>
      control_bindings;
  std::set<core::ResourceId> resources;
  for (const auto *binding : bindings) {
    if (binding == nullptr || !binding->value().control_path.has_value()) {
      throw std::logic_error("runtime fence fixture has no exact control path");
    }
    const auto &value = binding->value();
    const auto &control = *value.control_path;
    components.insert(value.controllable_component_id);
    const auto [domain, inserted_domain] = domains.emplace(
        control.control_domain_id, control.control_domain_revision);
    if (!inserted_domain && domain->second != control.control_domain_revision) {
      throw std::logic_error(
          "runtime fence fixture has conflicting domain revisions");
    }
    const auto [control_binding, inserted_binding] = control_bindings.emplace(
        control.control_binding_id, control.control_binding_revision);
    if (!inserted_binding &&
        control_binding->second != control.control_binding_revision) {
      throw std::logic_error(
          "runtime fence fixture has conflicting binding revisions");
    }
    for (const auto &resource : value.resources) {
      resources.insert(resource.resource_id);
    }
  }

  std::vector<core::ConfigurationFenceDomainScopeDTO> domain_scope;
  domain_scope.reserve(domains.size());
  for (const auto &[domain_id, revision] : domains) {
    domain_scope.push_back({domain_id, revision, revision});
  }
  std::vector<core::ConfigurationFenceBindingScopeDTO> binding_scope;
  binding_scope.reserve(control_bindings.size());
  for (const auto &[binding_id, revision] : control_bindings) {
    binding_scope.push_back({binding_id, revision, revision});
  }
  core::ConfigurationFenceScopeDTO scope{{components.begin(), components.end()},
                                         std::move(domain_scope),
                                         std::move(binding_scope),
                                         {resources.begin(), resources.end()}};
  if (!scope.valid()) {
    throw std::logic_error("runtime fence fixture scope is invalid");
  }
  return scope;
}

void expect_exact_planning_reopen(
    const deployment::VerifiedRetainedPlanningModel &first,
    const deployment::VerifiedRetainedPlanningModel &second) {
  EXPECT_EQ(first.query(), second.query());
  EXPECT_EQ(first.urdf_bytes(), second.urdf_bytes());
  EXPECT_EQ(first.srdf_bytes(), second.srdf_bytes());
  ASSERT_EQ(first.resources().size(), second.resources().size());
  for (std::size_t index = 0U; index < first.resources().size(); ++index) {
    const auto &left = first.resources()[index];
    const auto &right = second.resources()[index];
    EXPECT_EQ(left.logical_uri(), right.logical_uri());
    EXPECT_EQ(left.media_type(), right.media_type());
    EXPECT_EQ(left.byte_size(), right.byte_size());
    EXPECT_EQ(left.content_digest(), right.content_digest());
    EXPECT_EQ(left.content_addressed_store_key(),
              right.content_addressed_store_key());
    EXPECT_EQ(left.bytes(), right.bytes());
  }
}

struct Lite6SceneFacts final {
  std::size_t joint_count;
  std::size_t configuration_size;
  std::size_t velocity_size;
  std::size_t frame_count;
  std::size_t geometry_count;
  std::size_t collision_pair_count;
  std::vector<std::string> independent_joint_names;
  std::vector<std::string> mimic_expanded_joint_names;

  friend bool operator==(const Lite6SceneFacts &,
                         const Lite6SceneFacts &) = default;
};

[[nodiscard]] Lite6SceneFacts
require_meaningful_lite6_scene(const roboplan::Scene &scene) {
  const auto &model = scene.getModel();
  const auto independent = scene.getJointNames();
  const auto with_mimics = scene.getJointNamesWithMimics();
  const auto &collision_model = scene.getCollisionModel();

  EXPECT_GT(model.njoints, 1);
  EXPECT_GE(model.nq, 7);
  EXPECT_GE(model.nv, 7);
  EXPECT_GE(model.nframes, 10);
  EXPECT_GE(independent.size(), 7U);
  EXPECT_GT(with_mimics.size(), independent.size());
  EXPECT_GE(collision_model.geometryObjects.size(), 10U);
  EXPECT_FALSE(collision_model.collisionPairs.empty());
  EXPECT_EQ(scene.getCurrentJointPositions().size(), model.nq);
  EXPECT_NO_THROW(
      scene.computeCollisionDistances(scene.getCurrentJointPositions()));

  return {
      static_cast<std::size_t>(model.njoints),
      static_cast<std::size_t>(model.nq),
      static_cast<std::size_t>(model.nv),
      static_cast<std::size_t>(model.nframes),
      collision_model.geometryObjects.size(),
      collision_model.collisionPairs.size(),
      independent,
      with_mimics,
  };
}

[[nodiscard]] std::filesystem::path
staged_resource_path(const RetainedPlanningModelStage &stage,
                     std::string_view logical_uri) {
  constexpr std::string_view kAssetPrefix = "asset://";
  if (!logical_uri.starts_with(kAssetPrefix)) {
    throw std::logic_error("verified planning resource is not an asset URI");
  }
  return stage.staging_root() /
         std::string(logical_uri.substr(kAssetPrefix.size()));
}

[[nodiscard]] RetainedPlanningModelInput prepared_model_input(
    std::string urdf, std::string srdf,
    const std::filesystem::path& source_root,
    std::string_view exact_asset_prefix) {
  constexpr std::string_view kFilenamePrefix = "filename=\"";
  if (!exact_asset_prefix.starts_with("asset://") ||
      !exact_asset_prefix.ends_with('/')) {
    throw std::logic_error("test asset prefix is not exact and bounded");
  }

  std::set<std::string, std::less<>> logical_uris;
  std::size_t cursor = 0U;
  while ((cursor = urdf.find(kFilenamePrefix, cursor)) != std::string::npos) {
    const auto value_start = cursor + kFilenamePrefix.size();
    const auto value_end = urdf.find('"', value_start);
    if (value_end == std::string::npos) {
      throw std::logic_error("prepared test URDF has an unterminated filename");
    }
    std::string logical_uri = urdf.substr(value_start, value_end - value_start);
    if (!std::string_view(logical_uri).starts_with(exact_asset_prefix)) {
      throw std::logic_error(
          "prepared test URDF escaped its closure-local asset prefix");
    }
    logical_uris.insert(std::move(logical_uri));
    cursor = value_end + 1U;
  }
  if (logical_uris.empty()) {
    throw std::logic_error("prepared test URDF has no retained resources");
  }

  RetainedPlanningModelInput result{std::move(urdf), std::move(srdf), {}};
  result.resources.reserve(logical_uris.size());
  for (const auto& logical_uri : logical_uris) {
    const std::string relative = logical_uri.substr(exact_asset_prefix.size());
    if (relative.empty() || relative.starts_with('/') ||
        relative.find("..") != std::string::npos) {
      throw std::logic_error("prepared test resource path is not bounded");
    }
    const auto extension = std::filesystem::path(relative).extension();
    const std::string media_type =
        extension == ".stl"   ? "model/stl"
        : extension == ".dae" ? "model/vnd.collada+xml"
                              : throw std::logic_error(
                                    "prepared test resource type is unsupported");
    std::string bytes = deployment::test::read_lite6_fixture_file(
        source_root / relative);
    const std::string digest = deployment::sha256_digest(bytes);
    result.resources.push_back(RetainedPlanningResourceInput{
        logical_uri, media_type, static_cast<std::uint64_t>(bytes.size()),
        digest,
        "sha256/" + digest.substr(std::string_view("sha256:").size()),
        std::move(bytes)});
  }
  return result;
}

[[nodiscard]] std::map<std::string, std::string, std::less<>>
load_joint_name_map(const std::filesystem::path& path) {
  std::ifstream stream(path);
  if (!stream) {
    throw std::runtime_error("cannot open RoboPlan import joint map");
  }
  std::map<std::string, std::string, std::less<>> result;
  std::string line;
  while (std::getline(stream, line)) {
    const auto separator = line.find('\t');
    if (separator == std::string::npos || separator == 0U ||
        separator + 1U == line.size() ||
        !result.emplace(line.substr(0U, separator),
                        line.substr(separator + 1U))
             .second) {
      throw std::runtime_error("RoboPlan import joint map is malformed");
    }
  }
  if (result.empty()) {
    throw std::runtime_error("RoboPlan import joint map is empty");
  }
  return result;
}

[[nodiscard]] std::string
compiled_symbol(const deployment::VerifiedRetainedModelMap &model_map,
                deployment::OccurrenceSymbolKind kind,
                std::string_view source_name,
                std::string_view scope_name = {}) {
  const auto found =
      std::find_if(model_map.symbols().begin(), model_map.symbols().end(),
                   [&](const deployment::OccurrenceSymbolRewrite &rewrite) {
                     return rewrite.source.model_instance_id.value() ==
                                "lite6_fixture_instance" &&
                            rewrite.source.kind == kind &&
                            rewrite.source.source_name == source_name &&
                            rewrite.source.scope_name == scope_name;
                   });
  if (found == model_map.symbols().end()) {
    throw std::logic_error(
        "retained Lite6 model map is missing source symbol " +
        std::string(source_name));
  }
  return found->compiled_name;
}

void expect_total_retained_model_map_semantics(
    const deployment::VerifiedRetainedModelMap &model_map) {
  using SourceKey = std::tuple<std::string, deployment::OccurrenceSymbolKind,
                               std::string, std::string>;
  std::set<SourceKey> source_keys;
  std::set<std::string, std::less<>> compiled_names;
  for (const auto &rewrite : model_map.symbols()) {
    EXPECT_TRUE(source_keys
                    .emplace(rewrite.source.model_instance_id.value(),
                             rewrite.source.kind, rewrite.source.scope_name,
                             rewrite.source.source_name)
                    .second);
    EXPECT_TRUE(compiled_names.emplace(rewrite.compiled_name).second);
  }
  ASSERT_EQ(source_keys.size(), model_map.symbols().size());
  ASSERT_EQ(compiled_names.size(), model_map.symbols().size());

  for (const auto &reference : model_map.references()) {
    const auto target =
        std::find_if(model_map.symbols().begin(), model_map.symbols().end(),
                     [&](const deployment::OccurrenceSymbolRewrite &candidate) {
                       return candidate.source == reference.source_target;
                     });
    ASSERT_NE(target, model_map.symbols().end());
    EXPECT_EQ(target->compiled_name, reference.compiled_target_name);
  }

  std::set<std::pair<std::string, std::size_t>> coordinate_keys;
  for (const auto &coordinate : model_map.coordinates()) {
    EXPECT_TRUE(coordinate_keys
                    .emplace(coordinate.model_instance_id.value(),
                             coordinate.source_joint_index)
                    .second);
    EXPECT_EQ(coordinate.compiled_joint_name,
              compiled_symbol(model_map,
                              deployment::OccurrenceSymbolKind::kJoint,
                              coordinate.source_joint_name));
  }
  EXPECT_EQ(coordinate_keys.size(), model_map.coordinates().size());
}

void expect_exact_retained_planning_resources(
    const deployment::VerifiedRetainedPlanningModel &retained) {
  std::set<std::string, std::less<>> retained_uris;
  for (const auto &resource : retained.resources()) {
    EXPECT_TRUE(
        retained_uris.emplace(std::string(resource.logical_uri())).second);
    EXPECT_EQ(resource.byte_size(), resource.bytes().size());
    EXPECT_EQ(resource.content_digest().value(),
              deployment::sha256_digest(resource.bytes()));
    EXPECT_EQ(resource.content_addressed_store_key().value(),
              "sha256/" + resource.content_digest().value().substr(
                              std::string_view("sha256:").size()));
  }
}

[[nodiscard]] double mimic_expanded_position(const roboplan::Scene &scene,
                                             std::string_view joint_name) {
  const auto names = scene.getJointNamesWithMimics();
  const auto values = scene.getCurrentJointPositionsWithMimics();
  const auto found = std::find(names.begin(), names.end(), joint_name);
  if (found == names.end()) {
    throw std::logic_error("RoboPlan mimic-expanded state is missing " +
                           std::string(joint_name));
  }
  return values[static_cast<Eigen::Index>(std::distance(names.begin(), found))];
}

void expect_exact_retained_and_roboplan_mimic_semantics(
    const deployment::VerifiedRetainedModelMap &model_map,
    roboplan::Scene &scene) {
  for (std::size_t index = 0U; index < model_map.coordinates().size();
       ++index) {
    const auto &coordinate = model_map.coordinates()[index];
    EXPECT_EQ(coordinate.model_instance_id.value(), "lite6_fixture_instance");
    EXPECT_EQ(coordinate.source_joint_index, index);
    EXPECT_EQ(coordinate.compiled_joint_name,
              compiled_symbol(model_map,
                              deployment::OccurrenceSymbolKind::kJoint,
                              coordinate.source_joint_name));
    if (coordinate.mimic_source_compiled_joint_name.has_value()) {
      const auto master = std::find_if(
          model_map.coordinates().begin(), model_map.coordinates().end(),
          [&](const deployment::CompositionModelCoordinate &candidate) {
            return candidate.model_instance_id ==
                       coordinate.model_instance_id &&
                   candidate.compiled_joint_name ==
                       *coordinate.mimic_source_compiled_joint_name;
          });
      ASSERT_NE(master, model_map.coordinates().end());
      EXPECT_NE(master->source_joint_name, coordinate.source_joint_name);
    }
  }

  const std::string master =
      compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kJoint,
                      "right_finger_joint");
  const std::string follower = compiled_symbol(
      model_map, deployment::OccurrenceSymbolKind::kJoint, "left_finger_joint");
  const std::string gripper_group = compiled_symbol(
      model_map, deployment::OccurrenceSymbolKind::kSrdfGroup, "lite_gripper");
  EXPECT_LT(master, follower);
  const auto follower_coordinate = std::find_if(
      model_map.coordinates().begin(), model_map.coordinates().end(),
      [&follower](const deployment::CompositionModelCoordinate &candidate) {
        return candidate.compiled_joint_name == follower;
      });
  ASSERT_NE(follower_coordinate, model_map.coordinates().end());
  ASSERT_TRUE(
      follower_coordinate->mimic_source_compiled_joint_name.has_value());
  EXPECT_EQ(*follower_coordinate->mimic_source_compiled_joint_name, master);
  EXPECT_DOUBLE_EQ(follower_coordinate->mimic_multiplier, 1.0);
  EXPECT_DOUBLE_EQ(follower_coordinate->mimic_offset, 0.0);

  const auto group = scene.getJointGroupInfo(gripper_group);
  ASSERT_TRUE(group.has_value()) << group.error();
  EXPECT_EQ(group->joint_names, (std::vector<std::string>{follower, master}));
  EXPECT_EQ(static_cast<std::size_t>(group->q_indices.size()), 1U);
  const auto independent = scene.getJointNames();
  const auto expanded = scene.getJointNamesWithMimics();
  std::vector<std::string> expected_independent;
  for (int index = 1; index <= 6; ++index) {
    expected_independent.push_back(
        compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kJoint,
                        "joint" + std::to_string(index)));
  }
  expected_independent.push_back(master);
  auto expected_expanded = expected_independent;
  expected_expanded.push_back(follower);
  EXPECT_EQ(scene.getModel().nq, 7);
  EXPECT_EQ(scene.getModel().nv, 7);
  EXPECT_EQ(independent.size(), 7U);
  EXPECT_EQ(expanded.size(), 8U);
  EXPECT_EQ(independent, expected_independent);
  EXPECT_EQ(expanded, expected_expanded);
  EXPECT_EQ(std::count(independent.begin(), independent.end(), master), 1);
  EXPECT_EQ(std::count(independent.begin(), independent.end(), follower), 0);
  EXPECT_EQ(std::count(expanded.begin(), expanded.end(), master), 1);
  EXPECT_EQ(std::count(expanded.begin(), expanded.end(), follower), 1);

  auto positions = scene.getCurrentJointPositions();
  const auto master_id = scene.getModel().getJointId(master);
  ASSERT_LT(master_id, scene.getModel().idx_qs.size());
  positions[scene.getModel().idx_qs[master_id]] = 0.004;
  scene.setJointPositions(positions);
  EXPECT_NEAR(mimic_expanded_position(scene, master), 0.004, 1e-12);
  EXPECT_NEAR(mimic_expanded_position(scene, follower), 0.004, 1e-12);
}

[[nodiscard]] deployment::UrdfJointIr
synthetic_joint(std::string name, std::string parent_link,
                std::string child_link, deployment::UrdfJointType type,
                std::optional<std::string> mimic_master = std::nullopt) {
  deployment::UrdfJointIr joint{};
  joint.name = std::move(name);
  joint.parent_link_name = std::move(parent_link);
  joint.child_link_name = std::move(child_link);
  joint.type = type;
  joint.coordinate_kind = type == deployment::UrdfJointType::kFixed
                              ? deployment::UrdfCoordinateKind::kNone
                              : deployment::UrdfCoordinateKind::kLinear;
  if (mimic_master.has_value()) {
    joint.mimic = deployment::UrdfMimicIr{
        .joint_name = std::move(*mimic_master),
        .authored_multiplier = 1.0,
        .authored_offset = 0.0,
        .multiplier = 1.0,
        .offset = 0.0,
    };
  }
  return joint;
}

[[nodiscard]] std::string synthetic_mf2_name(std::size_t rank,
                                             std::string_view source_name) {
  return deployment::detail::make_mf2_generated_joint_name(
      rank, {
                {"fixture", "pinocchio_cross_branch"},
                {"source", source_name},
            });
}

[[nodiscard]] deployment::RetainedProductArtifactQuery artifact_query(
    const deployment::CanonicalEmptyRetainedBundleAdmission &admission,
    std::string_view role) {
  const auto &product = admission.retained_bundle()
                            .value()
                            .compiled_products.planning_collision_model;
  return {admission.retained_bundle_id(), product.product_id,
          product.product_kind, core::ArtifactRoleId(std::string(role))};
}

[[nodiscard]] deployment::VerifiedRetainedProductArtifact require_artifact(
    const deployment::IVerifiedRetainedProductArtifactSource &source,
    const deployment::RetainedProductArtifactQuery &query) {
  std::optional<deployment::VerifiedRetainedProductArtifact> artifact =
      source.get_verified(query);
  if (!artifact.has_value()) {
    throw std::runtime_error(
        "canonical-empty retained product artifact is absent");
  }
  return std::move(*artifact);
}

void expect_canonical_empty_scene(const roboplan::Scene &scene) {
  ASSERT_EQ(scene.getModel().njoints, 1);
  ASSERT_EQ(scene.getModel().names.size(), 1U);
  EXPECT_EQ(scene.getModel().names.front(), "universe");
  ASSERT_EQ(scene.getModel().nframes, 2);
  const auto cell_frame_id =
      scene.getModel().getFrameId(std::string(kCanonicalCellFrame));
  ASSERT_EQ(cell_frame_id, 1U);
  const auto &cell_frame = scene.getModel().frames[cell_frame_id];
  EXPECT_EQ(cell_frame.parentJoint, 0U);
  EXPECT_TRUE(cell_frame.placement.toHomogeneousMatrix().isApprox(
      Eigen::Matrix4d::Identity()));
  EXPECT_EQ(scene.getModel().nq, 0);
  EXPECT_EQ(scene.getModel().nv, 0);
  EXPECT_TRUE(scene.getJointNames().empty());
  EXPECT_TRUE(scene.getJointNamesWithMimics().empty());
  EXPECT_EQ(scene.getCurrentJointPositions().size(), 0);
  EXPECT_TRUE(scene.getCollisionModel().geometryObjects.empty());
  EXPECT_TRUE(scene.getCollisionModel().collisionPairs.empty());

  const Eigen::VectorXd empty_configuration(0);
  EXPECT_FALSE(scene.hasCollisions(empty_configuration));
  EXPECT_NO_THROW(scene.computeCollisionDistances(empty_configuration));
  EXPECT_TRUE(scene.getCollisionData().distanceResults.empty());
}

TEST(RetainedProductCrossConsumer,
     CompilerEmittedSymbolAndBodyLookupPerformanceStaysBounded) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));

  const auto materialized = deployment::test::
      materialize_lite6_ros2_control_retained_consumer_fixture(package_root);
  ASSERT_NE(materialized.bundle, nullptr);
  ASSERT_EQ(
      materialized.bundle->value().compiled_products.symbol_role_maps.size(),
      1U);
  const auto &product =
      materialized.bundle->value().compiled_products.symbol_role_maps.front();
  const auto model_map = load_lite6_model_map(
      package_root,
      {materialized.bundle->retained_bundle_id(), product.product_id});
  ASSERT_FALSE(model_map.symbols().empty());
  ASSERT_FALSE(model_map.model_collision_bodies().empty());

  constexpr std::size_t kWarmupIterations = 16U;
  constexpr std::size_t kIterations = 100U;
  constexpr std::size_t kSymbolLookupsPerIteration = 32U;
  constexpr std::size_t kBodyLookupsPerIteration = 32U;
  const auto lookup_batch = [&model_map]() {
    std::size_t hits = 0U;
    for (std::size_t index = 0U; index < kSymbolLookupsPerIteration; ++index) {
      const auto &query =
          model_map.symbols()[index % model_map.symbols().size()].source;
      const auto found = std::find_if(
          model_map.symbols().begin(), model_map.symbols().end(),
          [&query](const deployment::OccurrenceSymbolRewrite &candidate) {
            return candidate.source == query;
          });
      hits += found != model_map.symbols().end() ? 1U : 0U;
    }
    for (std::size_t index = 0U; index < kBodyLookupsPerIteration; ++index) {
      const auto &query =
          model_map.model_collision_bodies()
              [index % model_map.model_collision_bodies().size()];
      const auto found = std::find_if(
          model_map.model_collision_bodies().begin(),
          model_map.model_collision_bodies().end(),
          [&query](const deployment::CompositionModelCollisionBodyResolution
                       &candidate) {
            return candidate.model_instance_id == query.model_instance_id &&
                   candidate.collision_body_role_id ==
                       query.collision_body_role_id;
          });
      hits += found != model_map.model_collision_bodies().end() ? 1U : 0U;
    }
    return hits;
  };

  std::size_t observed_hits = 0U;
  for (std::size_t iteration = 0U; iteration < kWarmupIterations; ++iteration) {
    observed_hits += lookup_batch();
  }
  std::vector<double> samples_us;
  samples_us.reserve(kIterations);
  for (std::size_t iteration = 0U; iteration < kIterations; ++iteration) {
    const auto started_at = std::chrono::steady_clock::now();
    observed_hits += lookup_batch();
    samples_us.push_back(std::chrono::duration<double, std::micro>(
                             std::chrono::steady_clock::now() - started_at)
                             .count());
  }
  EXPECT_EQ(observed_hits,
            (kWarmupIterations + kIterations) *
                (kSymbolLookupsPerIteration + kBodyLookupsPerIteration));

  const auto percentile = [&samples_us](const double ratio) {
    auto sorted = samples_us;
    std::sort(sorted.begin(), sorted.end());
    return sorted[static_cast<std::size_t>(
        ratio * static_cast<double>(sorted.size() - 1U))];
  };
  const double p50_us = percentile(0.50);
  const double p95_us = percentile(0.95);
  const double p99_us = percentile(0.99);

  // The deleted mapper's benchmark was informational. The current route has
  // no runtime map rebuild: it point-reads the immutable compiler-emitted map.
  // Five milliseconds is a deliberately broad regression tripwire, not an
  // attempt to compare unlike FNV and retained-product workloads.
  EXPECT_LT(p99_us, 5000.0);
  std::cout << "{\"schema\":\"manyforge.retained_model_lookup_perf.v1\","
            << "\"runtime_map_rebuilds\":0,"
            << "\"symbol_lookups_per_iteration\":" << kSymbolLookupsPerIteration
            << ","
            << "\"body_lookups_per_iteration\":" << kBodyLookupsPerIteration
            << ",\"iterations\":" << kIterations << ",\"lookup_batch_us\":{"
            << "\"p50\":" << p50_us << ",\"p95\":" << p95_us
            << ",\"p99\":" << p99_us << "}}\n";
}

TEST(RetainedProductRoboPlanConsumer,
     Mf2CrossBranchTraversalImportsDeeperMasterBeforeFollower) {
  deployment::UrdfDocumentIr source;
  source.robot_name = "mf2_cross_branch";
  source.joints = {
      synthetic_joint("a_follower_branch", "root", "follower_branch",
                      deployment::UrdfJointType::kFixed),
      synthetic_joint("follower", "follower_branch", "follower_tip",
                      deployment::UrdfJointType::kPrismatic, "master"),
      synthetic_joint("z_master_branch", "root", "master_branch",
                      deployment::UrdfJointType::kFixed),
      synthetic_joint("master", "master_branch", "master_tip",
                      deployment::UrdfJointType::kPrismatic),
  };
  const auto rank_rows =
      deployment::detail::dependency_ordered_joint_local_ranks(source);
  const std::map<std::string, std::size_t, std::less<>> ranks(rank_rows.begin(),
                                                              rank_rows.end());
  ASSERT_EQ(ranks.at("z_master_branch"), 0U);
  ASSERT_EQ(ranks.at("a_follower_branch"), 1U);
  const std::string master_branch =
      synthetic_mf2_name(ranks.at("z_master_branch"), "z_master_branch");
  const std::string follower_branch =
      synthetic_mf2_name(ranks.at("a_follower_branch"), "a_follower_branch");
  const std::string master = synthetic_mf2_name(ranks.at("master"), "master");
  const std::string follower =
      synthetic_mf2_name(ranks.at("follower"), "follower");
  ASSERT_LT(master_branch, follower_branch);

  const std::string urdf =
      "<robot name=\"mf2_cross_branch\">"
      "<link name=\"root\"/>"
      "<link name=\"follower_branch\"/>"
      "<joint name=\"" +
      follower_branch +
      "\" type=\"fixed\"><parent link=\"root\"/><child "
      "link=\"follower_branch\"/></joint>"
      "<link name=\"follower_tip\"/>"
      "<joint name=\"" +
      follower +
      "\" type=\"prismatic\"><parent link=\"follower_branch\"/><child "
      "link=\"follower_tip\"/><axis xyz=\"1 0 0\"/><limit lower=\"-1\" "
      "upper=\"1\" effort=\"1\" velocity=\"1\"/><mimic joint=\"" +
      master +
      "\" multiplier=\"1\" offset=\"0\"/></joint>"
      "<link name=\"master_branch\"/>"
      "<joint name=\"" +
      master_branch +
      "\" type=\"fixed\"><parent link=\"root\"/><child "
      "link=\"master_branch\"/></joint>"
      "<link name=\"master_tip\"/>"
      "<joint name=\"" +
      master +
      "\" type=\"prismatic\"><parent link=\"master_branch\"/><child "
      "link=\"master_tip\"/><axis xyz=\"1 0 0\"/><limit lower=\"-1\" "
      "upper=\"1\" effort=\"1\" velocity=\"1\"/></joint>"
      "</robot>";
  const std::string srdf =
      "<robot name=\"mf2_cross_branch\"><group name=\"motion\">"
      "<joint name=\"" +
      follower + "\"/><joint name=\"" + master + "\"/></group></robot>";

  const auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "mf2_cross_branch", urdf, srdf, {},
      retained_joint_limit_rows(urdf, std::string_view(srdf))});
  EXPECT_EQ(scene->getModel().nq, 1);
  EXPECT_EQ(scene->getModel().nv, 1);
  EXPECT_EQ(scene->getJointNames(), (std::vector<std::string>{master}));
  EXPECT_EQ(scene->getJointNamesWithMimics(),
            (std::vector<std::string>{master, follower}));
  const auto group = scene->getJointGroupInfo("motion");
  ASSERT_TRUE(group.has_value()) << group.error();
  EXPECT_EQ(group->joint_names, (std::vector<std::string>{follower, master}));
  EXPECT_EQ(static_cast<std::size_t>(group->q_indices.size()), 1U);
  auto positions = scene->getCurrentJointPositions();
  ASSERT_EQ(positions.size(), 1);
  positions[0] = 0.25;
  scene->setJointPositions(positions);
  EXPECT_NEAR(mimic_expanded_position(*scene, master), 0.25, 1e-12);
  EXPECT_NEAR(mimic_expanded_position(*scene, follower), 0.25, 1e-12);
}

TEST(RetainedProductRoboPlanConsumer,
     MaintainedUr5eFactoryPreservesNamesAndRadianLimits) {
  const std::filesystem::path model_root(
      MANYFORGE_UR5E_STRUCTURAL_SOURCE_ROOT);
  const std::filesystem::path fixture_root(
      MANYFORGE_UR5E_STRUCTURAL_FIXTURE_ROOT);
  const std::string verified_urdf =
      roboplan::loadTextFile(fixture_root / "model.urdf");
  const std::string verified_srdf =
      roboplan::loadTextFile(fixture_root / "model.srdf");
  const auto limits = retained_joint_limit_rows(verified_urdf, verified_srdf);
  ASSERT_EQ(limits.size(), 7U);
  const auto joint_names = load_joint_name_map(
      MANYFORGE_UR5E_ROBOPLAN_IMPORT_JOINT_MAP);

  ScopedTemporaryRoot temporary;
  const auto staging_parent = temporary.path() / "staging";
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));
  auto stage = RetainedPlanningModelStage::create(
      prepared_model_input(verified_urdf, verified_srdf, model_root,
                           "asset://ur5e_robotiq_2f_85/"),
      staging_parent);
  EXPECT_NE(stage.loader_urdf_bytes().find("package://ur5e_robotiq_2f_85/"),
            std::string_view::npos);
  EXPECT_EQ(stage.loader_urdf_bytes().find("asset://"),
            std::string_view::npos);
  ASSERT_EQ(stage.package_paths().size(), 1U);
  EXPECT_EQ(stage.package_paths().front(), stage.staging_root());

  const auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "retained_ur5e", std::string(stage.loader_urdf_bytes()),
      std::string(stage.srdf_bytes()), stage.package_paths(), limits});
  const std::vector<std::string> arm_names{
      "shoulder_pan_joint", "shoulder_lift_joint", "elbow_joint",
      "wrist_1_joint",     "wrist_2_joint",       "wrist_3_joint"};
  std::vector<std::string> imported_arm_names;
  imported_arm_names.reserve(arm_names.size());
  std::transform(arm_names.begin(), arm_names.end(),
                 std::back_inserter(imported_arm_names),
                 [&joint_names](const auto& name) {
                   return joint_names.at(name);
                 });
  const auto arm = scene->getJointGroupInfo("ur_manipulator");
  ASSERT_TRUE(arm.has_value()) << arm.error();
  EXPECT_EQ(arm->joint_names, imported_arm_names);

  for (const auto& name : arm_names) {
    const auto joint = scene->getJointInfo(joint_names.at(name));
    ASSERT_TRUE(joint.has_value()) << name;
    ASSERT_EQ(joint->limits.max_velocity.size(), 1);
    EXPECT_DOUBLE_EQ(joint->limits.max_velocity[0], std::numbers::pi) << name;
  }
  const auto shoulder =
      scene->getJointInfo(joint_names.at("shoulder_pan_joint"));
  ASSERT_TRUE(shoulder.has_value());
  EXPECT_DOUBLE_EQ(shoulder->limits.min_position[0], -2.0 * std::numbers::pi);
  EXPECT_DOUBLE_EQ(shoulder->limits.max_position[0], 2.0 * std::numbers::pi);
  const auto elbow = scene->getJointInfo(joint_names.at("elbow_joint"));
  ASSERT_TRUE(elbow.has_value());
  EXPECT_DOUBLE_EQ(elbow->limits.min_position[0], -std::numbers::pi);
  EXPECT_DOUBLE_EQ(elbow->limits.max_position[0], std::numbers::pi);

  const auto gripper = scene->getJointInfo(
      joint_names.at("robotiq_85_left_knuckle_joint"));
  ASSERT_TRUE(gripper.has_value());
  EXPECT_DOUBLE_EQ(gripper->limits.min_position[0], 0.0);
  EXPECT_DOUBLE_EQ(gripper->limits.max_position[0], 0.8);
  EXPECT_DOUBLE_EQ(gripper->limits.max_velocity[0], 0.5);
  const auto gripper_group =
      scene->getJointGroupInfo("robotiq_2f_85_gripper");
  ASSERT_TRUE(gripper_group.has_value()) << gripper_group.error();
  EXPECT_EQ(gripper_group->joint_names.size(), 6U);
  EXPECT_EQ(gripper_group->q_indices.size(), 1U);
}

TEST(RetainedProductRoboPlanConsumer,
     CanonicalEmptyExactBytesYieldDeterministicPlanningCollisionScene) {
  const std::filesystem::path package_root(
      MANYFORGE_CANONICAL_EMPTY_PRODUCT_PACKAGE_ROOT);
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource
      admission_source(package_root);
  const auto admission = admission_source.load_verified();
  const deployment::FilesystemVerifiedRetainedProductArtifactSource
      product_source(package_root);

  const auto urdf_query = artifact_query(admission, "urdf");
  const auto srdf_query = artifact_query(admission, "srdf");
  const auto urdf = require_artifact(product_source, urdf_query);
  const auto srdf = require_artifact(product_source, srdf_query);
  EXPECT_EQ(urdf.query(), urdf_query);
  EXPECT_EQ(srdf.query(), srdf_query);
  EXPECT_EQ(urdf.product_contract_id(), srdf.product_contract_id());
  EXPECT_EQ(urdf.product_contract_revision(), srdf.product_contract_revision());
  EXPECT_EQ(urdf.artifact_ref().media_type, "application/xml");
  EXPECT_EQ(srdf.artifact_ref().media_type, "application/xml");

  const auto first_scene = make_roboplan_scene(RoboPlanSceneInput{
      admission.cell_id().value(), std::string(urdf.bytes()),
      std::string(srdf.bytes()), {},
      retained_joint_limit_rows(urdf.bytes(), srdf.bytes())});
  expect_canonical_empty_scene(*first_scene);

  const deployment::FilesystemCanonicalEmptyRetainedBundleSource
      reopened_admission_source(package_root);
  const auto reopened_admission = reopened_admission_source.load_verified();
  const deployment::FilesystemVerifiedRetainedProductArtifactSource
      reopened_product_source(package_root);
  const auto reopened_urdf = require_artifact(
      reopened_product_source, artifact_query(reopened_admission, "urdf"));
  const auto reopened_srdf = require_artifact(
      reopened_product_source, artifact_query(reopened_admission, "srdf"));

  EXPECT_EQ(reopened_admission.retained_bundle_id(),
            admission.retained_bundle_id());
  EXPECT_EQ(reopened_urdf.query(), urdf.query());
  EXPECT_EQ(reopened_srdf.query(), srdf.query());
  EXPECT_EQ(reopened_urdf.product_contract_id(), urdf.product_contract_id());
  EXPECT_EQ(reopened_srdf.product_contract_id(), srdf.product_contract_id());
  EXPECT_EQ(reopened_urdf.product_contract_revision(),
            urdf.product_contract_revision());
  EXPECT_EQ(reopened_srdf.product_contract_revision(),
            srdf.product_contract_revision());
  EXPECT_EQ(reopened_urdf.artifact_ref(), urdf.artifact_ref());
  EXPECT_EQ(reopened_srdf.artifact_ref(), srdf.artifact_ref());
  EXPECT_EQ(reopened_urdf.bytes(), urdf.bytes());
  EXPECT_EQ(reopened_srdf.bytes(), srdf.bytes());

  const auto reopened_scene = make_roboplan_scene(RoboPlanSceneInput{
      reopened_admission.cell_id().value(),
      std::string(reopened_urdf.bytes()),
      std::string(reopened_srdf.bytes()), {},
      retained_joint_limit_rows(reopened_urdf.bytes(),
                                reopened_srdf.bytes())});
  expect_canonical_empty_scene(*reopened_scene);
  EXPECT_EQ(reopened_scene->getModel().nframes,
            first_scene->getModel().nframes);
  EXPECT_EQ(reopened_scene->getCollisionModel().geometryObjects.size(),
            first_scene->getCollisionModel().geometryObjects.size());
}

TEST(RetainedProductRoboPlanConsumer,
     DurableLite6ReopensStagesAndBuildsDeterministicNonEmptyScene) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  const std::filesystem::path empty_ambient_root =
      temporary.path() / "empty-ambient";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));
  ASSERT_TRUE(std::filesystem::create_directory(empty_ambient_root));

  const auto materialized =
      deployment::test::materialize_lite6_ros2_control_retained_consumer_fixture(
          package_root);
  ASSERT_NE(materialized.bundle, nullptr);
  ASSERT_EQ(materialized.bundle->value().provenance.generator_records.size(),
            1U);
  EXPECT_EQ(materialized.bundle->value().provenance.generator_records.front(),
            materialized.input.preparation.generator_record());
  const auto &planning =
      materialized.bundle->value().compiled_products.planning_collision_model;
  const deployment::RetainedPlanningModelQuery query{
      materialized.bundle->retained_bundle_id(), planning.product_id};
  ASSERT_EQ(
      materialized.bundle->value().compiled_products.symbol_role_maps.size(),
      1U);
  const auto &symbol_product =
      materialized.bundle->value().compiled_products.symbol_role_maps.front();
  const deployment::RetainedModelMapQuery model_map_query{
      materialized.bundle->retained_bundle_id(), symbol_product.product_id};

  const deployment::FilesystemVerifiedRetainedPlanningModelSource
      projection_source(package_root);
  const auto first_projection = deployment::verify_retained_projection_input(
      *materialized.bundle,
      make_projection_runtime_shadow_snapshot(
          materialized.bundle->value().cell_graph.cell_id),
      projection_source);
  const auto &first = first_projection.planning_model();
  EXPECT_EQ(first_projection.projection_revision(),
            (core::ProjectionRevisionDTO{
                materialized.bundle->retained_bundle_id(),
                materialized.bundle->value().cell_graph.graph_revision,
                first_projection.logical_scene().shared()->revision}));
  const auto model_map = load_lite6_model_map(package_root, model_map_query);
  expect_total_retained_model_map_semantics(model_map);
  ASSERT_NO_THROW(model_map.require_same_bundle_as(first));
  ASSERT_EQ(model_map.query().retained_bundle_id,
            first.query().retained_bundle_id);
  const core::ControllableComponentId component_id(
      std::string(deployment::test::kLite6ControllableComponentId));
  const core::CommandTargetId command_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const auto *arm_binding =
      model_map.find_binding(component_id, command_target_id);
  const auto *arm_target =
      model_map.find_target(component_id, command_target_id);
  ASSERT_NE(arm_binding, nullptr);
  ASSERT_NE(arm_target, nullptr);
  ASSERT_FALSE(arm_target->model_groups.empty());
  ASSERT_EQ(arm_binding->resources.size(), 6U);
  ASSERT_FALSE(first.resources().empty());
  expect_exact_retained_planning_resources(first);
  const std::filesystem::path generated_fixture_root(
      MANYFORGE_LITE6_RETAINED_CONSUMER_FIXTURE_ROOT);
  EXPECT_EQ(first.urdf_bytes(),
            deployment::test::read_lite6_fixture_file(generated_fixture_root /
                                                      "retained-model.urdf"));
  EXPECT_EQ(first.srdf_bytes(),
            deployment::test::read_lite6_fixture_file(generated_fixture_root /
                                                      "retained-model.srdf"));

  // This unrelated valid CAS blob must never become an implicit model
  // resource merely because it is present under the package root.
  const deployment::StoredRawArtifact ambient_blob = [&]() {
    deployment::FilesystemRawArtifactStore raw_store(package_root);
    return raw_store.put_if_absent("unreferenced ambient retained bytes");
  }();
  for (const auto &resource : first.resources()) {
    EXPECT_NE(resource.content_digest(), ambient_blob.content_digest);
    EXPECT_NE(resource.bytes(), "unreferenced ambient retained bytes");
  }

  const auto reopened_projection = deployment::verify_retained_projection_input(
      *materialized.bundle,
      make_projection_runtime_shadow_snapshot(
          materialized.bundle->value().cell_graph.cell_id),
      projection_source);
  const auto &reopened = reopened_projection.planning_model();
  EXPECT_EQ(reopened_projection.projection_revision(),
            first_projection.projection_revision());
  EXPECT_EQ(reopened_projection.logical_scene().shared()->identity(),
            first_projection.logical_scene().shared()->identity());
  EXPECT_TRUE(
      core::IsCanonicalEmptyCollisionPolicy(reopened_projection.logical_scene()
                                                .shared()
                                                ->configured_collision_policy));
  EXPECT_TRUE(reopened_projection.logical_scene().shared()->objects.empty());
  EXPECT_TRUE(reopened_projection.logical_scene()
                  .shared()
                  ->carried_object_attachments.empty());
  expect_exact_planning_reopen(first, reopened);

  std::filesystem::path first_stage_root;
  std::string first_loader_urdf;
  Lite6SceneFacts first_scene_facts{};
  {
    auto stage =
        RetainedPlanningModelStage::create_verified(first, staging_parent);
    first_stage_root = stage.staging_root();
    first_loader_urdf = stage.loader_urdf_bytes();
    ASSERT_EQ(stage.package_paths().size(), 1U);
    EXPECT_EQ(stage.package_paths().front(), stage.staging_root());
    EXPECT_EQ(stage.staging_root().parent_path(), staging_parent);
    EXPECT_EQ(stage.loader_urdf_bytes().find("asset://"),
              std::string_view::npos);
    EXPECT_EQ(stage.loader_urdf_bytes().find("file://"),
              std::string_view::npos);
    EXPECT_EQ(stage.loader_urdf_bytes().find("model://"),
              std::string_view::npos);
    EXPECT_EQ(
        stage.loader_urdf_bytes().find("package://manyforge_example_models/"),
        std::string_view::npos);
    for (const auto &resource : first.resources()) {
      EXPECT_TRUE(std::filesystem::is_regular_file(
          staged_resource_path(stage, resource.logical_uri())));
    }

    ScopedCurrentDirectory no_ambient_lookup(empty_ambient_root);
    try {
      const auto joint_limits = retained_joint_limit_rows(first);
      auto scene = make_roboplan_scene(RoboPlanSceneInput{
          "retained_lite6", std::string(stage.loader_urdf_bytes()),
          std::string(stage.srdf_bytes()), stage.package_paths(),
          joint_limits});
      first_scene_facts = require_meaningful_lite6_scene(*scene);
      std::size_t imported_acceleration_limit_count = 0U;
      for (const auto& row : joint_limits) {
        if (!row.maximum_acceleration.has_value()) {
          continue;
        }
        const auto imported = scene->getJointInfo(row.joint_name);
        ASSERT_TRUE(imported.has_value()) << row.joint_name;
        ASSERT_EQ(imported->limits.max_acceleration.size(), 1);
        EXPECT_DOUBLE_EQ(imported->limits.max_acceleration[0], 10.0)
            << row.joint_name;
        ++imported_acceleration_limit_count;
      }
      EXPECT_EQ(imported_acceleration_limit_count, 6U);
      expect_exact_retained_and_roboplan_mimic_semantics(model_map, *scene);

      const std::string master =
          compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kJoint,
                          "right_finger_joint");
      auto positions = scene->getCurrentJointPositions();
      const auto master_id = scene->getModel().getJointId(master);
      ASSERT_LT(master_id, scene->getModel().idx_qs.size());
      positions[scene->getModel().idx_qs[master_id]] = 0.004;
      scene->setJointPositions(positions);
      EXPECT_NEAR(mimic_expanded_position(*scene, master), 0.004, 1e-12);
    } catch (const std::exception &error) {
      ADD_FAILURE() << error.what() << "\n" << first.urdf_bytes();
      return;
    }
  }
  EXPECT_FALSE(std::filesystem::exists(first_stage_root));

  std::filesystem::path reopened_stage_root;
  Lite6SceneFacts reopened_scene_facts{};
  {
    auto stage =
        RetainedPlanningModelStage::create_verified(reopened, staging_parent);
    reopened_stage_root = stage.staging_root();
    EXPECT_NE(reopened_stage_root, first_stage_root);
    EXPECT_EQ(stage.loader_urdf_bytes(), first_loader_urdf);

    ScopedCurrentDirectory no_ambient_lookup(empty_ambient_root);
    const auto scene = make_roboplan_scene(RoboPlanSceneInput{
        "retained_lite6", std::string(stage.loader_urdf_bytes()),
        std::string(stage.srdf_bytes()), stage.package_paths(),
        retained_joint_limit_rows(reopened)});
    reopened_scene_facts = require_meaningful_lite6_scene(*scene);
  }
  EXPECT_EQ(reopened_scene_facts, first_scene_facts);
  EXPECT_FALSE(std::filesystem::exists(reopened_stage_root));

  // Removing a selected collision mesh must make a fresh real Scene load fail.
  // If Pinocchio/RoboPlan searched an ambient ROS/package location, this
  // could incorrectly keep succeeding.
  std::filesystem::path incomplete_stage_root;
  {
    auto stage =
        RetainedPlanningModelStage::create_verified(reopened, staging_parent);
    incomplete_stage_root = stage.staging_root();
    const auto selected = std::find_if(
        reopened.resources().begin(), reopened.resources().end(),
        [&stage](const deployment::VerifiedRetainedPlanningResource &resource) {
          const std::string package_uri =
              "package://" + std::string(resource.logical_uri().substr(
                                 std::string_view("asset://").size()));
          const auto urdf = stage.loader_urdf_bytes();
          std::size_t position = 0U;
          while ((position = urdf.find(package_uri, position)) !=
                 std::string_view::npos) {
            const auto collision_start = urdf.rfind("<collision", position);
            const auto collision_end = urdf.rfind("</collision>", position);
            if (collision_start != std::string_view::npos &&
                (collision_end == std::string_view::npos ||
                 collision_start > collision_end)) {
              return true;
            }
            position += package_uri.size();
          }
          return false;
        });
    ASSERT_NE(selected, reopened.resources().end());
    const std::filesystem::path selected_path =
        staged_resource_path(stage, selected->logical_uri());
    const std::filesystem::path hidden_path =
        selected_path.string() + ".missing";
    ASSERT_NO_THROW(std::filesystem::rename(selected_path, hidden_path));

    ScopedCurrentDirectory no_ambient_lookup(empty_ambient_root);
    EXPECT_ANY_THROW(static_cast<void>(make_roboplan_scene(RoboPlanSceneInput{
        "retained_lite6_missing_resource",
        std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
        stage.package_paths(), retained_joint_limit_rows(reopened)})));
  }
  EXPECT_FALSE(std::filesystem::exists(incomplete_stage_root));
  EXPECT_TRUE(std::filesystem::is_empty(staging_parent));
}

TEST(
    RetainedProductCrossConsumer,
    SceneFrameResolverReadsDirectOrExternalOwnerPublicationNotMutablePlannerState) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));

  // The maintained Scenario: the arm and its mounted pneumatic gripper are
  // separate components hosted by the cell's one runtime unit.
  const auto materialized =
      deployment::test::MaterializeMaintainedInterruptDeployment(
          package_root, deployment::parse_strict_json_model_yaml(
                            R"({"interrupt_rules":[]})")
                            .root());
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &products = materialized.bundle->value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto retained = load_lite6_planning_model(
      package_root, {materialized.bundle->retained_bundle_id(),
                     products.planning_collision_model.product_id});
  const auto model_map = load_lite6_model_map(
      package_root, {materialized.bundle->retained_bundle_id(),
                     products.symbol_role_maps.front().product_id});

  const core::ControllableComponentId component_id("lite6_robot");
  const core::ControllableComponentId gripper_component_id("lite_gripper");
  const core::CommandTargetId arm_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const core::CommandTargetId gripper_target_id(
      std::string(deployment::test::kLite6GripperTargetId));
  const auto &component = require_fixture_one(
      materialized.bundle->value().cell_graph.controllable_components,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == component_id;
      },
      "scene-frame controllable component");
  const auto &arm_graph_binding = require_fixture_one(
      materialized.bundle->value().cell_graph.control_bindings,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == component_id &&
               candidate.command_target_id == arm_target_id &&
               candidate.capability_id ==
                   core::CapabilityId("execution.trajectory.execute");
      },
      "scene-frame arm control binding");
  const auto &control_domain = require_fixture_one(
      materialized.bundle->value().cell_graph.control_domains,
      [&](const auto &candidate) {
        return candidate.control_domain_id ==
               arm_graph_binding.control_domain_id;
      },
      "scene-frame control domain");
  std::set<core::RuntimeUnitId> local_runtime_units(
      component.runtime_unit_ids.begin(), component.runtime_unit_ids.end());
  local_runtime_units.insert(control_domain.runtime_unit_ids.begin(),
                             control_domain.runtime_unit_ids.end());
  ASSERT_EQ(local_runtime_units.size(), 1U);
  const auto local_runtime_unit_id = *local_runtime_units.begin();
  const auto &gripper_component = require_fixture_one(
      materialized.bundle->value().cell_graph.controllable_components,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == gripper_component_id;
      },
      "scene-frame gripper component");
  // The gripper is local too: its sources carry the local runtime epoch.
  ASSERT_EQ(gripper_component.runtime_unit_ids,
            std::vector<core::RuntimeUnitId>{local_runtime_unit_id});
  const core::RuntimeEpoch local_runtime_epoch(
      "scene-frame-direct-owner-epoch");
  const auto arm_binding = make_fixture_runtime_participant(
      *materialized.bundle, model_map, component_id, arm_target_id,
      std::nullopt, std::nullopt, local_runtime_epoch,
      core::CapabilityId("execution.trajectory.execute"));
  const auto gripper_binding = make_fixture_runtime_participant(
      *materialized.bundle, model_map, gripper_component_id, gripper_target_id,
      std::nullopt, std::nullopt, local_runtime_epoch,
      core::CapabilityId("tool.gripper.command"));

  auto stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "retained_lite6_direct_frame_state",
      std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
      stage.package_paths(), retained_joint_limit_rows(retained)});
  auto scene_mutex = std::make_shared<std::mutex>();
  auto state_projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          scene, scene_mutex, *materialized.bundle, model_map, retained,
          std::vector<core::RuntimeParticipantBinding>{arm_binding,
                                                       gripper_binding},
          0));
  auto arm_channel = std::make_shared<RetainedObservedStateChannel>(
      arm_binding, state_projector,
      RetainedObservedStateChannelConfig{
          core::ObservedStateSourceKind::kCommandedState,
          "test/direct-owner/arm", 0, 1U});
  auto gripper_channel = std::make_shared<RetainedObservedStateChannel>(
      gripper_binding, state_projector,
      RetainedObservedStateChannelConfig{
          core::ObservedStateSourceKind::kCommandedState,
          "test/direct-owner/gripper", 0, 1U});
  ASSERT_TRUE(arm_channel->initialize_from_projection(10).applied());
  ASSERT_TRUE(gripper_channel->initialize_from_projection(10).applied());

  const auto *arm_target = model_map.find_target(component_id, arm_target_id);
  ASSERT_NE(arm_target, nullptr);
  ASSERT_FALSE(arm_target->model_groups.empty());
  auto collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_lite6_direct_frame_state", stage.loader_urdf_path(),
      stage.srdf_path(), stage.package_paths(),
      arm_target->model_groups.front().compiled_group_name);

  EXPECT_THROW(static_cast<void>(RetainedSceneFrameResolver::create_verified(
                   collision_model, *materialized.bundle, model_map, retained,
                   local_runtime_unit_id, local_runtime_epoch, {})),
               std::invalid_argument);

  const std::shared_ptr<const core::IObservedStateProvider> arm_provider(
      arm_channel, arm_channel->addressed_publication());
  const std::shared_ptr<const core::IObservedStateProvider> gripper_provider(
      gripper_channel, gripper_channel->addressed_publication());
  const std::vector<RetainedSceneFrameStateSourceInput> provided_state_sources{
      {arm_channel->query_context(), arm_channel->source_kind(), arm_provider},
      {gripper_channel->query_context(), gripper_channel->source_kind(), gripper_provider}};
  auto resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, *materialized.bundle, model_map, retained,
      local_runtime_unit_id, local_runtime_epoch, provided_state_sources);
  ASSERT_NE(resolver, nullptr);

  auto external_resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, *materialized.bundle, model_map, retained,
      core::RuntimeUnitId("scene-frame-external-consumer"),
      core::RuntimeEpoch("scene-frame-external-receiver-epoch"),
      provided_state_sources);
  ASSERT_NE(external_resolver, nullptr);

  const auto logical_scene = make_projection_runtime_shadow_snapshot(
      materialized.bundle->value().cell_graph.cell_id);
  const core::ProjectionLeaseBindingDTO projection_binding{
      {materialized.bundle->retained_bundle_id(),
       materialized.bundle->value().cell_graph.graph_revision,
       logical_scene.shared()->revision},
      core::ProjectionLeaseId("direct-owner-frame-lease")};
  const core::SceneFrameResolutionQueryDTO query{
      core::TargetCarrierSceneFrameRefDTO{component_id, arm_target_id,
                                          core::FrameRoleId("flange")},
      projection_binding};
  const auto neutral = resolver->Resolve(query, logical_scene.shared(), 10);
  ASSERT_TRUE(neutral.ok()) << core::ErrorJson(neutral.error());
  const auto *gripper_target =
      model_map.find_target(gripper_component_id, gripper_target_id);
  ASSERT_NE(gripper_target, nullptr);
  const auto gripper_tcp = std::find_if(
      gripper_target->frames.begin(), gripper_target->frames.end(),
      [](const auto &frame) { return frame.frame_role_id.value() == "tcp"; });
  ASSERT_NE(gripper_tcp, gripper_target->frames.end());
  const auto *gripper_model_tcp =
      std::get_if<deployment::CompositionComponentModelFrame>(
          &gripper_tcp->frame);
  ASSERT_NE(gripper_model_tcp, nullptr);
  const auto resolved_gripper_tcp = resolver->Resolve(
      core::SceneFrameResolutionQueryDTO{
          core::TargetCarrierSceneFrameRefDTO{gripper_component_id, gripper_target_id,
                                              core::FrameRoleId("tcp")},
          projection_binding},
      logical_scene.shared(), 10);
  ASSERT_TRUE(resolved_gripper_tcp.ok())
      << core::ErrorJson(resolved_gripper_tcp.error());
  const auto *resolved_gripper_model_tcp =
      std::get_if<core::ResolvedComponentModelFrameDTO>(
          &resolved_gripper_tcp.value().resolved_frame);
  ASSERT_NE(resolved_gripper_model_tcp, nullptr);
  EXPECT_EQ(resolved_gripper_model_tcp->frame_role_id,
            gripper_model_tcp->frame_role_id);
  EXPECT_EQ(resolved_gripper_model_tcp->compiled_frame_name,
            gripper_model_tcp->compiled_frame_name);
  // OD-372: the arm target carries at the mounted gripper's TCP, which the
  // arm's kinematics places: the same frame as the gripper target's. The
  // gripper's kinematics does not place the arm's frame.
  const auto arm_carries_gripper_tcp = resolver->Resolve(
      core::SceneFrameResolutionQueryDTO{
          core::TargetCarrierSceneFrameRefDTO{component_id, arm_target_id,
                                              core::FrameRoleId("tcp"),
                                              gripper_component_id},
          projection_binding},
      logical_scene.shared(), 10);
  ASSERT_TRUE(arm_carries_gripper_tcp.ok())
      << core::ErrorJson(arm_carries_gripper_tcp.error());
  EXPECT_EQ(arm_carries_gripper_tcp.value().resolved_frame,
            resolved_gripper_tcp.value().resolved_frame);
  EXPECT_EQ(arm_carries_gripper_tcp.value().frame_pose_in_cell,
            resolved_gripper_tcp.value().frame_pose_in_cell);
  const auto gripper_carries_arm_flange = resolver->Resolve(
      core::SceneFrameResolutionQueryDTO{
          core::TargetCarrierSceneFrameRefDTO{gripper_component_id, gripper_target_id,
                                              core::FrameRoleId("flange"),
                                              component_id},
          projection_binding},
      logical_scene.shared(), 10);
  ASSERT_FALSE(gripper_carries_arm_flange.ok());
  EXPECT_TRUE(core::HasReason(gripper_carries_arm_flange.error(), core::ErrorReason::frame_not_mounted));
  const auto external_neutral =
      external_resolver->Resolve(query, logical_scene.shared(), 10);
  ASSERT_TRUE(external_neutral.ok()) << core::ErrorJson(external_neutral.error());
  EXPECT_EQ(external_neutral.value(), neutral.value());

  // The maintained gripper explicitly selects pneumatic actuation.
  // Its seeded gripper channel remains owned, but is not FK authority.
  ASSERT_TRUE(gripper_binding.value().control_path.has_value());
  const auto pneumatic_configuration = deployment::
      ros2_control_execution_runtime_contract::require_component_configuration(
          *materialized.bundle,
          gripper_binding.value().control_path->provider_runtime_unit_id,
          gripper_component_id);
  const auto &pneumatic_row = require_fixture_one(
      pneumatic_configuration.gripper_target_configurations,
      [&](const auto &row) {
        return row.controllable_component_id == gripper_component_id &&
               row.command_target_id == gripper_target_id;
      },
      "exact pneumatic scene-frame target configuration");
  ASSERT_EQ(pneumatic_row.actuation_kind, "pneumatic");
  ASSERT_EQ(pneumatic_row.output_mode, core::GripperOutputMode::kCommanded);
  const RetainedSceneFrameStateSourceInput unavailable_gripper{
      gripper_channel->query_context(), gripper_channel->source_kind(), nullptr,
      RetainedSceneFrameCoordinateAuthority::kUnavailablePneumatic};
  const auto with_gripper_source = [&](
      RetainedSceneFrameStateSourceInput source) {
    return RetainedSceneFrameResolver::create_verified(
        collision_model, *materialized.bundle, model_map, retained,
        local_runtime_unit_id, local_runtime_epoch,
        {provided_state_sources.front(), std::move(source)});
  };
  const Eigen::VectorXd scene_before_absence = scene->getCurrentJointPositions();
  auto pneumatic_resolver = with_gripper_source(unavailable_gripper);
  ASSERT_NE(pneumatic_resolver, nullptr);
  const auto pneumatic_tcp = pneumatic_resolver->Resolve(
      query, logical_scene.shared(), 10);
  ASSERT_TRUE(pneumatic_tcp.ok()) << core::ErrorJson(pneumatic_tcp.error());
  EXPECT_EQ(pneumatic_tcp.value(), neutral.value());
  const auto pneumatic_gripper_tcp = pneumatic_resolver->Resolve(
      core::SceneFrameResolutionQueryDTO{
          core::TargetCarrierSceneFrameRefDTO{gripper_component_id, gripper_target_id,
                                              core::FrameRoleId("tcp")},
          projection_binding},
      logical_scene.shared(), 10);
  ASSERT_TRUE(pneumatic_gripper_tcp.ok())
      << core::ErrorJson(pneumatic_gripper_tcp.error());
  EXPECT_EQ(pneumatic_gripper_tcp.value(), resolved_gripper_tcp.value());
  EXPECT_TRUE(scene->getCurrentJointPositions().isApprox(scene_before_absence));

  // Unmarked missing state still refuses, including legacy three-field inputs.
  const RetainedSceneFrameStateSourceInput default_missing_gripper{
      unavailable_gripper.context, unavailable_gripper.publication_source,
      nullptr};
  EXPECT_EQ(default_missing_gripper.coordinate_authority,
            RetainedSceneFrameCoordinateAuthority::kRequiredPublication);
  EXPECT_THROW(static_cast<void>(with_gripper_source(default_missing_gripper)),
               std::invalid_argument);
  auto invalid_absence = unavailable_gripper;
  invalid_absence.provider = gripper_provider;
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  invalid_absence = unavailable_gripper;
  invalid_absence.coordinate_authority =
      static_cast<RetainedSceneFrameCoordinateAuthority>(999);
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  invalid_absence = unavailable_gripper;
  invalid_absence.context.runtime_epoch = core::RuntimeEpoch("foreign-epoch");
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  invalid_absence = unavailable_gripper;
  invalid_absence.context.control_route_id = core::ControlRouteId("foreign-route");
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  invalid_absence = unavailable_gripper;
  invalid_absence.context.controllable_component_id =
      core::ControllableComponentId("foreign-component");
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  invalid_absence = unavailable_gripper;
  invalid_absence.publication_source = core::ObservedStateSourceKind::kJointState;
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  invalid_absence = unavailable_gripper;
  ASSERT_FALSE(invalid_absence.context.coordinate_kinds.empty());
  invalid_absence.context.coordinate_kinds.front() =
      unavailable_gripper.context.coordinate_kinds.front() ==
              core::CoordinateKind::kLinear
          ? core::CoordinateKind::kAngular
          : core::CoordinateKind::kLinear;
  ASSERT_NE(invalid_absence.context.coordinate_kinds,
            unavailable_gripper.context.coordinate_kinds);
  EXPECT_THROW(static_cast<void>(with_gripper_source(invalid_absence)),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(RetainedSceneFrameResolver::create_verified(
                   collision_model, *materialized.bundle, model_map, retained,
                   local_runtime_unit_id, local_runtime_epoch,
                   {provided_state_sources.front(), unavailable_gripper,
                    unavailable_gripper})),
               std::invalid_argument);
  auto unavailable_arm = provided_state_sources.front();
  unavailable_arm.provider.reset();
  unavailable_arm.coordinate_authority =
      RetainedSceneFrameCoordinateAuthority::kUnavailablePneumatic;
  EXPECT_THROW(static_cast<void>(RetainedSceneFrameResolver::create_verified(
                   collision_model, *materialized.bundle, model_map, retained,
                   local_runtime_unit_id, local_runtime_epoch,
                   {unavailable_arm, unavailable_gripper})),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(RetainedSceneFrameResolver::create_verified(
                   collision_model, *materialized.bundle, model_map, retained,
                   local_runtime_unit_id, local_runtime_epoch,
                   {unavailable_gripper})),
               std::invalid_argument);

  const Eigen::VectorXd planner_state_before =
      scene->getCurrentJointPositions();
  const std::vector<double> moved_positions{0.0, -0.785, 0.785, 0.0, 1.57, 0.0};
  const std::vector<double> zero_velocities(moved_positions.size(), 0.0);
  const auto published =
      arm_channel->publish_state(moved_positions, zero_velocities, 20, 20);
  ASSERT_TRUE(published.applied())
      << (published.error.has_value() ? core::ErrorJson(*published.error) : "");
  EXPECT_TRUE(scene->getCurrentJointPositions().isApprox(planner_state_before));

  const auto moved = resolver->Resolve(query, logical_scene.shared(), 20);
  ASSERT_TRUE(moved.ok()) << core::ErrorJson(moved.error());
  const auto pneumatic_moved =
      pneumatic_resolver->Resolve(query, logical_scene.shared(), 20);
  ASSERT_TRUE(pneumatic_moved.ok()) << core::ErrorJson(pneumatic_moved.error());
  EXPECT_EQ(pneumatic_moved.value(), moved.value());
  const auto external_moved =
      external_resolver->Resolve(query, logical_scene.shared(), 20);
  ASSERT_TRUE(external_moved.ok()) << core::ErrorJson(external_moved.error());
  EXPECT_EQ(external_moved.value(), moved.value());
  EXPECT_FALSE(moved.value().frame_pose_in_cell ==
               neutral.value().frame_pose_in_cell);
  EXPECT_NE(moved.value().resolution_evidence_digest,
            neutral.value().resolution_evidence_digest);
  ASSERT_EQ(moved.value().kinematic_state_path_view.model_states.size(), 1U);
  EXPECT_FALSE(moved.value().kinematic_state_path_view.resource_states.empty());

  // The split robot carries no tool: its motion endpoint is its flange.
  const auto exact_binding = make_fixture_execution_binding(
      arm_binding, core::FrameRoleId("base"), core::FrameRoleId("flange"));
  auto start_publication = arm_channel->addressed_publication()->publication(
      exact_binding.control_binding_id, exact_binding.control_binding_revision);
  ASSERT_TRUE(start_publication.ok()) << core::ErrorJson(start_publication.error());
  const auto &start_snapshot = start_publication.value().snapshot;
  core::ControlledStateDTO controlled_start{
      exact_binding.controllable_component_id,
      exact_binding.command_target_id,
      exact_binding.control_domain_id,
      exact_binding.control_domain_revision,
      exact_binding.control_binding_id,
      exact_binding.control_binding_revision,
      exact_binding.controller_topology_id,
      exact_binding.topology_revision,
      exact_binding.control_route_id,
      exact_binding.active_control_configuration_id,
      exact_binding.active_control_configuration_generation,
      start_snapshot.resources,
      start_snapshot.joint_names,
      start_snapshot.positions,
      start_snapshot.velocities};
  auto predicted_terminal = controlled_start;
  ASSERT_FALSE(predicted_terminal.positions.empty());
  predicted_terminal.positions.front() = core::AngularPositionDTO{0.35};
  const core::CandidateSceneFrameResolutionQueryDTO candidate_query{
      query.selector, projection_binding, predicted_terminal};
  const auto predicted =
      resolver->ResolveCandidate(candidate_query, logical_scene.shared(), 20);
  ASSERT_TRUE(predicted.ok()) << core::ErrorJson(predicted.error());
  ASSERT_TRUE(predicted.value().predicted_state_digest.has_value());
  EXPECT_EQ(*predicted.value().predicted_state_digest,
            core::ComputeCandidateStateEvidenceDigest(predicted_terminal));
  EXPECT_EQ(predicted.value().kinematic_state_path_view.view_digest,
            moved.value().kinematic_state_path_view.view_digest);
  EXPECT_FALSE(predicted.value().frame_pose_in_cell ==
               moved.value().frame_pose_in_cell);
  const auto unchanged_after_candidate =
      resolver->Resolve(query, logical_scene.shared(), 20);
  ASSERT_TRUE(unchanged_after_candidate.ok())
      << core::ErrorJson(unchanged_after_candidate.error());
  EXPECT_EQ(unchanged_after_candidate.value(), moved.value());

  auto foreign_predicted = predicted_terminal;
  foreign_predicted.control_binding_id =
      core::ControlBindingId("foreign-binding");
  const auto rejected_foreign = resolver->ResolveCandidate(
      core::CandidateSceneFrameResolutionQueryDTO{
          query.selector, projection_binding, foreign_predicted},
      logical_scene.shared(), 20);
  ASSERT_FALSE(rejected_foreign.ok());
  EXPECT_TRUE(core::HasReason(rejected_foreign.error(), core::ErrorReason::candidate_state_binding_unavailable));
  // The predicted state is a request input, not the selected frame: the
  // failure names no reference.
  EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(
                  rejected_foreign.error())
                  ->reference_type.empty());
  EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(
                  rejected_foreign.error())
                  ->reference_id.empty());
  auto reference_scene = make_collision_scene_snapshot(
      materialized.bundle->value().cell_graph.cell_id, 2U,
      core::SceneResourceId("reference-object"), 0.4, 0.05);
  auto reference_scene_ptr =
      std::make_shared<const core::LogicalSceneSnapshotDTO>(reference_scene);
  const core::ProjectionLeaseBindingDTO reference_projection{
      {materialized.bundle->retained_bundle_id(),
       materialized.bundle->value().cell_graph.graph_revision,
       reference_scene.revision},
      core::ProjectionLeaseId("program-reference-resolution-lease")};
  const core::ReferenceDTO tcp_reference(core::ProgramFrameReferenceDTO{
      exact_binding.target.component_id, core::FrameRoleId("flange")});
  ASSERT_FALSE(exact_binding.collision_body_bindings.empty());
  const auto &body_role = exact_binding.collision_body_bindings.front();
  ASSERT_GT(body_role.compiled_collision_body_names.size(), 1U);
  const core::ReferenceDTO body_reference(body_role.reference);
  const core::ReferenceDTO scene_reference(
      core::ReferenceDTO::Type::kSceneResource, "reference-object");
  const core::ReferenceDTO runtime_reference(
      core::ReferenceDTO::Type::kRuntimeObject, "selected-object");
  const core::Pose3DTO inline_pose{{0.1, -0.2, 0.3}, {0.0, 0.0, 0.0, 1.0}};
  const core::ReferenceDTO inline_reference(inline_pose);
  const std::vector<double> later_positions{0.1, -0.6, 0.5, 0.2, 1.2, -0.1};
  ASSERT_TRUE(
      arm_channel->publish_state(later_positions, zero_velocities, 30, 30)
          .applied());
  auto newer_publication = arm_channel->addressed_publication()->publication(
      exact_binding.control_binding_id, exact_binding.control_binding_revision);
  ASSERT_TRUE(newer_publication.ok()) << core::ErrorJson(newer_publication.error());
  EXPECT_GT(newer_publication.value().publication_sequence,
            start_publication.value().publication_sequence);
  EXPECT_EQ(newer_publication.value().snapshot.received_timestamp_ns, 30);
  core::ProgramFrameResolutionCaptureDTO capture{
      exact_binding,
      controlled_start,
      start_publication.value(),
      reference_projection,
      reference_scene_ptr,
      {{core::RuntimeObjectId("selected-object"),
        core::SceneResourceId("reference-object")}},
      {tcp_reference, body_reference, scene_reference, runtime_reference,
       inline_reference},
      20};
  auto captured = resolver->capture_program_frame_resolution_context(capture);
  ASSERT_TRUE(captured.ok()) << core::ErrorJson(captured.error());
  ASSERT_TRUE(captured.value().valid());
  const auto captured_view = std::find_if(
      captured.value().kinematic_state_path_views.begin(),
      captured.value().kinematic_state_path_views.end(),
      [](const auto &view) { return !view.resource_states.empty(); });
  ASSERT_NE(captured_view, captured.value().kinematic_state_path_views.end());
  for (const auto &view : captured.value().kinematic_state_path_views) {
    for (const auto &resource : view.resource_states) {
      EXPECT_EQ(resource.publication_received_timestamp_ns, 20);
      EXPECT_EQ(resource.publication_sequence,
                start_publication.value().publication_sequence);
    }
  }

  const auto resolved_tcp =
      resolver->resolve_reference_pose(tcp_reference, captured.value());
  const auto resolved_body =
      resolver->resolve_reference_pose(body_reference, captured.value());
  const auto resolved_scene =
      resolver->resolve_reference_pose(scene_reference, captured.value());
  const auto resolved_runtime =
      resolver->resolve_reference_pose(runtime_reference, captured.value());
  const auto resolved_inline =
      resolver->resolve_reference_pose(inline_reference, captured.value());
  ASSERT_TRUE(resolved_inline.ok());
  EXPECT_EQ(resolved_inline.value(), *inline_reference.pose);
  auto tilted = inline_reference;
  tilted.pose->orientation = {0.6, 0., 0., 0.8};
  const auto original = resolver->resolve_reference_pose(tilted, captured.value());
  ASSERT_TRUE(original.ok());
  EXPECT_EQ(original.value(), *tilted.pose);
  using Alignment = core::VerticalAlignmentDTO;
  tilted.vertical_alignment = Alignment{Alignment::Axis::kX, Alignment::Mode::kSlopeMatched};
  const auto aligned = resolver->resolve_reference_pose(tilted, captured.value());
  ASSERT_TRUE(aligned.ok());
  EXPECT_EQ(aligned.value().position_m, original.value().position_m);
  EXPECT_NEAR(aligned.value().orientation.x, 0., 1e-12);
  EXPECT_NEAR(aligned.value().orientation.w, 1., 1e-12);
  ASSERT_TRUE(resolved_tcp.ok()) << core::ErrorJson(resolved_tcp.error());
  ASSERT_FALSE(resolved_body.ok());
  EXPECT_TRUE(core::HasReason(resolved_body.error(), core::ErrorReason::program_component_body_role_spatially_ambiguous));
  ASSERT_TRUE(resolved_scene.ok()) << core::ErrorJson(resolved_scene.error());
  ASSERT_TRUE(resolved_runtime.ok()) << core::ErrorJson(resolved_runtime.error());
  ASSERT_TRUE(resolved_inline.ok()) << core::ErrorJson(resolved_inline.error());
  EXPECT_EQ(resolved_runtime.value(), resolved_scene.value());
  EXPECT_EQ(resolved_inline.value(), inline_pose);

  const core::SceneFrameResolutionQueryDTO base_query{
      core::TargetCarrierSceneFrameRefDTO{component_id, arm_target_id,
                                          core::FrameRoleId("base")},
      reference_projection};
  const core::SceneFrameResolutionQueryDTO tcp_query{
      core::TargetCarrierSceneFrameRefDTO{component_id, arm_target_id,
                                          core::FrameRoleId("flange")},
      reference_projection};
  const auto base_pose = resolver->Resolve(base_query, reference_scene_ptr, 20);
  const auto tcp_pose = resolver->Resolve(tcp_query, reference_scene_ptr, 20);
  ASSERT_TRUE(base_pose.ok()) << core::ErrorJson(base_pose.error());
  ASSERT_TRUE(tcp_pose.ok()) << core::ErrorJson(tcp_pose.error());
  const auto expected_tcp = core::multiply_poses(
      core::inverse_pose(base_pose.value().frame_pose_in_cell),
      tcp_pose.value().frame_pose_in_cell);
  const auto expected_scene = core::multiply_poses(
      core::inverse_pose(base_pose.value().frame_pose_in_cell),
      std::get<core::CellFixedSceneObjectPlacementDTO>(
          reference_scene.objects.front().placement)
          .pose_in_cell);
  const auto expect_pose_near = [](const core::Pose3DTO &actual,
                                   const core::Pose3DTO &expected) {
    EXPECT_NEAR(actual.position_m.x_m, expected.position_m.x_m, 1e-12);
    EXPECT_NEAR(actual.position_m.y_m, expected.position_m.y_m, 1e-12);
    EXPECT_NEAR(actual.position_m.z_m, expected.position_m.z_m, 1e-12);
    EXPECT_NEAR(actual.orientation.x, expected.orientation.x, 1e-12);
    EXPECT_NEAR(actual.orientation.y, expected.orientation.y, 1e-12);
    EXPECT_NEAR(actual.orientation.z, expected.orientation.z, 1e-12);
    EXPECT_NEAR(actual.orientation.w, expected.orientation.w, 1e-12);
  };
  expect_pose_near(resolved_tcp.value(), expected_tcp);
  expect_pose_near(resolved_scene.value(), expected_scene);

  const auto frozen_tcp =
      resolver->resolve_reference_pose(tcp_reference, captured.value());
  ASSERT_TRUE(frozen_tcp.ok()) << core::ErrorJson(frozen_tcp.error());
  EXPECT_EQ(frozen_tcp.value(), resolved_tcp.value());

  auto conflicting_capture = capture;
  conflicting_capture.observed_start_publication = newer_publication.value();
  conflicting_capture.captured_at_ns = 30;
  const auto conflict = resolver->capture_program_frame_resolution_context(
      std::move(conflicting_capture));
  ASSERT_FALSE(conflict.ok());
  EXPECT_TRUE(core::HasReason(conflict.error(), core::ErrorReason::program_reference_start_state_mismatch));
}

TEST(RetainedProductCrossConsumer,
     CellSceneFrameResolverUsesEveryComponentStateSource) {
  ScopedTemporaryRoot temporary;
  const auto package_root = temporary.path() / "retained-package";
  const auto staging_parent = temporary.path() / "private-stages";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));

  constexpr std::string_view cell_id = "cell_frame_resolver_cell";
  const auto materialized = deployment::test::
      materialize_two_lite6_same_type_ros2_control_motion_retained_consumer_fixture_for_cell(
          package_root, cell_id);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  const auto &products = bundle.value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto retained = load_lite6_planning_model(
      package_root,
      {bundle.retained_bundle_id(),
       products.planning_collision_model.product_id});
  const auto model_map = load_lite6_model_map(
      package_root,
      {bundle.retained_bundle_id(),
       products.symbol_role_maps.front().product_id});

  const core::ControllableComponentId root_component_id(
      std::string(deployment::test::kLite6ControllableComponentId));
  const core::ControllableComponentId peer_component_id(
      deployment::test::lite6_controllable_fixture_detail::indexed_id(
          deployment::test::kLite6ControllableComponentId, 1U));
  const core::CommandTargetId arm_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const core::RuntimeEpoch root_epoch("cell-frame-root-owner-epoch");
  const auto root_binding = make_fixture_runtime_participant(
      bundle, model_map, root_component_id, arm_target_id, std::nullopt,
      std::nullopt, root_epoch);
  const auto peer_binding = make_fixture_runtime_participant(
      bundle, model_map, peer_component_id, arm_target_id, std::nullopt,
      std::nullopt, root_epoch);

  const auto &root_component = require_fixture_one(
      bundle.value().cell_graph.controllable_components,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == root_component_id;
      },
      "root scene-frame component");
  const auto &root_graph_binding = require_fixture_one(
      bundle.value().cell_graph.control_bindings,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == root_component_id &&
               candidate.command_target_id == arm_target_id;
      },
      "root scene-frame control binding");
  const auto &root_domain = require_fixture_one(
      bundle.value().cell_graph.control_domains,
      [&](const auto &candidate) {
        return candidate.control_domain_id ==
               root_graph_binding.control_domain_id;
      },
      "root scene-frame control domain");
  std::set<core::RuntimeUnitId> root_runtime_units(
      root_component.runtime_unit_ids.begin(),
      root_component.runtime_unit_ids.end());
  root_runtime_units.insert(root_domain.runtime_unit_ids.begin(),
                            root_domain.runtime_unit_ids.end());
  ASSERT_EQ(root_runtime_units.size(), 1U);
  const auto root_runtime_unit_id = *root_runtime_units.begin();

  auto stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "retained_two_lite6_cell_frame_state",
      std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
      stage.package_paths(), retained_joint_limit_rows(retained)});
  auto scene_mutex = std::make_shared<std::mutex>();
  auto projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          scene, scene_mutex, bundle, model_map, retained,
          std::vector<core::RuntimeParticipantBinding>{root_binding,
                                                       peer_binding},
          0));
  auto make_arm_channel = [&](const core::RuntimeParticipantBinding &binding,
                              std::string_view channel_name) {
    return std::make_shared<RetainedObservedStateChannel>(
        binding, projector,
        RetainedObservedStateChannelConfig{
            core::ObservedStateSourceKind::kCommandedState,
            "test/cell-frame/" + std::string(channel_name), 0, 1U});
  };
  auto root_channel = make_arm_channel(root_binding, "root-arm");
  auto peer_channel = make_arm_channel(peer_binding, "peer-arm");
  ASSERT_TRUE(root_channel->initialize_from_projection(10).applied());
  ASSERT_TRUE(peer_channel->initialize_from_projection(10).applied());

  const auto *root_target = model_map.find_target(root_component_id,
                                                  arm_target_id);
  ASSERT_NE(root_target, nullptr);
  ASSERT_FALSE(root_target->model_groups.empty());
  auto collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_two_lite6_cell_frame_state", stage.loader_urdf_path(),
      stage.srdf_path(), stage.package_paths(),
      root_target->model_groups.front().compiled_group_name);
  const auto source_for = [](const auto &channel) {
    return RetainedSceneFrameStateSourceInput{
        channel->query_context(), channel->source_kind(),
        std::shared_ptr<const core::IObservedStateProvider>(
            channel, channel->addressed_publication())};
  };
  const auto root_source = source_for(root_channel);
  const auto peer_source = source_for(peer_channel);
  const auto root_only_resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, bundle, model_map, retained, root_runtime_unit_id,
      root_epoch, {root_source}, root_component_id);
  const auto cell_resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, bundle, model_map, retained, root_runtime_unit_id,
      root_epoch, {root_source, peer_source});

  const auto logical_scene = make_projection_runtime_shadow_snapshot(
      bundle.value().cell_graph.cell_id);
  const core::ProjectionLeaseBindingDTO projection_binding{
      {bundle.retained_bundle_id(), bundle.value().cell_graph.graph_revision,
       logical_scene.shared()->revision},
      core::ProjectionLeaseId("cell-frame-resolver-lease")};
  const auto query_for = [&](const core::ControllableComponentId
                                 &component_id) {
    return core::SceneFrameResolutionQueryDTO{
        core::TargetCarrierSceneFrameRefDTO{
            component_id, arm_target_id, core::FrameRoleId("tcp")},
        projection_binding};
  };
  for (const auto &component_id : {root_component_id, peer_component_id}) {
    const auto resolved = cell_resolver->Resolve(
        query_for(component_id), logical_scene.shared(), 10);
    ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
    const auto *model_frame =
        std::get_if<core::ResolvedComponentModelFrameDTO>(
            &resolved.value().resolved_frame);
    ASSERT_NE(model_frame, nullptr);
    EXPECT_EQ(model_frame->controllable_component_id, component_id);
  }

  const auto root_frame = root_only_resolver->Resolve(
      query_for(root_component_id), logical_scene.shared(), 10);
  ASSERT_TRUE(root_frame.ok()) << core::ErrorJson(root_frame.error());
  const auto peer_without_source = root_only_resolver->Resolve(
      query_for(peer_component_id), logical_scene.shared(), 10);
  ASSERT_FALSE(peer_without_source.ok());
  EXPECT_TRUE(core::HasReason(peer_without_source.error(), core::ErrorReason::kinematic_state_source_unavailable));
}

TEST(RetainedProductCrossConsumer,
     CellResolverResolvesPeerRobotFramesAndPeerCarriedObjectsAtAdmission) {
  ScopedTemporaryRoot temporary;
  const auto package_root = temporary.path() / "retained-package";
  const auto staging_parent = temporary.path() / "private-stages";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));

  constexpr std::string_view cell_id = "peer_reference_cell";
  const auto materialized = deployment::test::
      materialize_two_lite6_same_type_ros2_control_motion_retained_consumer_fixture_for_cell(
          package_root, cell_id);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  const auto &products = bundle.value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto retained = load_lite6_planning_model(
      package_root,
      {bundle.retained_bundle_id(),
       products.planning_collision_model.product_id});
  const auto model_map = load_lite6_model_map(
      package_root,
      {bundle.retained_bundle_id(),
       products.symbol_role_maps.front().product_id});

  const core::ControllableComponentId root_component_id(
      std::string(deployment::test::kLite6ControllableComponentId));
  const core::ControllableComponentId peer_component_id(
      deployment::test::lite6_controllable_fixture_detail::indexed_id(
          deployment::test::kLite6ControllableComponentId, 1U));
  const core::CommandTargetId arm_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const core::RuntimeEpoch root_epoch("peer-reference-root-owner-epoch");
  const auto root_binding = make_fixture_runtime_participant(
      bundle, model_map, root_component_id, arm_target_id, std::nullopt,
      std::nullopt, root_epoch);
  const auto peer_binding = make_fixture_runtime_participant(
      bundle, model_map, peer_component_id, arm_target_id, std::nullopt,
      std::nullopt, root_epoch);
  const auto &root_component = require_fixture_one(
      bundle.value().cell_graph.controllable_components,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == root_component_id;
      },
      "root peer-reference component");
  const auto &root_graph_binding = require_fixture_one(
      bundle.value().cell_graph.control_bindings,
      [&](const auto &candidate) {
        return candidate.controllable_component_id == root_component_id &&
               candidate.command_target_id == arm_target_id;
      },
      "root peer-reference control binding");
  const auto &root_domain = require_fixture_one(
      bundle.value().cell_graph.control_domains,
      [&](const auto &candidate) {
        return candidate.control_domain_id ==
               root_graph_binding.control_domain_id;
      },
      "root peer-reference control domain");
  std::set<core::RuntimeUnitId> root_runtime_units(
      root_component.runtime_unit_ids.begin(),
      root_component.runtime_unit_ids.end());
  root_runtime_units.insert(root_domain.runtime_unit_ids.begin(),
                            root_domain.runtime_unit_ids.end());
  ASSERT_EQ(root_runtime_units.size(), 1U);
  const auto root_runtime_unit_id = *root_runtime_units.begin();

  auto stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "retained_two_lite6_peer_reference_state",
      std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
      stage.package_paths(), retained_joint_limit_rows(retained)});
  auto scene_mutex = std::make_shared<std::mutex>();
  auto projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          scene, scene_mutex, bundle, model_map, retained,
          std::vector<core::RuntimeParticipantBinding>{root_binding}, 0));
  auto root_channel = std::make_shared<RetainedObservedStateChannel>(
      root_binding, projector,
      RetainedObservedStateChannelConfig{
          core::ObservedStateSourceKind::kCommandedState,
          "test/peer-reference/root-arm", 0, 1U});
  // The peer source is owned by its own projector with a positive freshness
  // budget so admission-time staleness of the other robot is observable.
  constexpr std::int64_t kPeerFreshnessBudgetNs = 5;
  auto peer_scene = make_roboplan_scene(RoboPlanSceneInput{
      "retained_two_lite6_peer_reference_peer_state",
      std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
      stage.package_paths(), retained_joint_limit_rows(retained)});
  auto peer_projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          peer_scene, std::make_shared<std::mutex>(), bundle, model_map,
          retained, std::vector<core::RuntimeParticipantBinding>{peer_binding},
          kPeerFreshnessBudgetNs));
  auto peer_channel = std::make_shared<RetainedObservedStateChannel>(
      peer_binding, peer_projector,
      RetainedObservedStateChannelConfig{
          core::ObservedStateSourceKind::kCommandedState,
          "test/peer-reference/peer-arm", kPeerFreshnessBudgetNs, 1U});
  ASSERT_TRUE(root_channel->initialize_from_projection(10).applied());
  ASSERT_TRUE(peer_channel->initialize_from_projection(10).applied());

  const auto *root_target =
      model_map.find_target(root_component_id, arm_target_id);
  ASSERT_NE(root_target, nullptr);
  ASSERT_FALSE(root_target->model_groups.empty());
  auto collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_two_lite6_peer_reference_state", stage.loader_urdf_path(),
      stage.srdf_path(), stage.package_paths(),
      root_target->model_groups.front().compiled_group_name);
  const auto source_for = [](const auto &channel) {
    return RetainedSceneFrameStateSourceInput{
        channel->query_context(), channel->source_kind(),
        std::shared_ptr<const core::IObservedStateProvider>(
            channel, channel->addressed_publication())};
  };
  const auto root_only_resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, bundle, model_map, retained, root_runtime_unit_id,
      root_epoch, {source_for(root_channel)}, root_component_id);
  const auto cell_resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, bundle, model_map, retained, root_runtime_unit_id,
      root_epoch, {source_for(root_channel), source_for(peer_channel)});

  // A Scene object carried by the peer TCP, expressed through its carrier.
  const auto *peer_target =
      model_map.find_target(peer_component_id, arm_target_id);
  ASSERT_NE(peer_target, nullptr);
  const auto peer_tcp_row = std::find_if(
      peer_target->frames.begin(), peer_target->frames.end(),
      [](const auto &frame) { return frame.frame_role_id.value() == "tcp"; });
  ASSERT_NE(peer_tcp_row, peer_target->frames.end());
  const auto *peer_tcp_model =
      std::get_if<deployment::CompositionComponentModelFrame>(
          &peer_tcp_row->frame);
  ASSERT_NE(peer_tcp_model, nullptr);
  const core::CarriedObjectAttachmentId attachment_id("peer-carried-attachment");
  const core::CarriedObjectAttachmentRevision attachment_revision{
      std::string(kZeroDigest)};
  const core::Pose3DTO pose_in_carrier{{0.0, 0.0, 0.1}, {0.0, 0.0, 0.0, 1.0}};
  auto logical_scene = *make_projection_runtime_shadow_snapshot(
                            bundle.value().cell_graph.cell_id)
                            .shared();
  logical_scene.revision.revision_id = 2U;
  logical_scene.transaction_sequence = 1U;
  logical_scene.topology_epoch = 1U;
  logical_scene.objects.push_back(core::SceneObjectSnapshotDTO{
      core::SceneResourceId("peer-carried"),
      {core::BoxShapeDTO{{0.02, 0.02, 0.02}}},
      core::CarriedSceneObjectPlacementDTO{attachment_id, attachment_revision},
      std::nullopt});
  logical_scene.carried_object_attachments.push_back(
      core::CarriedObjectAttachmentDTO{
          attachment_id,
          attachment_revision,
          core::SceneResourceId("peer-carried"),
          peer_component_id,
          arm_target_id,
          core::ComponentSceneFrameRefDTO{peer_component_id,
                                          peer_tcp_model->model_instance_id,
                                          peer_tcp_model->frame_role_id},
          pose_in_carrier,
          {}});
  const auto sealed_attachment_revision =
      core::logical_scene_identity::ComputeCarriedObjectAttachmentRevision(
          logical_scene.carried_object_attachments.front());
  logical_scene.carried_object_attachments.front()
      .carried_object_attachment_revision = sealed_attachment_revision;
  std::get<core::CarriedSceneObjectPlacementDTO>(
      logical_scene.objects.front().placement)
      .carried_object_attachment_revision = sealed_attachment_revision;
  logical_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          logical_scene);
  ASSERT_TRUE(logical_scene.locally_valid());
  const auto scene_ptr =
      std::make_shared<const core::LogicalSceneSnapshotDTO>(logical_scene);
  const core::ProjectionLeaseBindingDTO projection_binding{
      {bundle.retained_bundle_id(), bundle.value().cell_graph.graph_revision,
       logical_scene.revision},
      core::ProjectionLeaseId("peer-reference-lease")};

  // Both robots move away from the neutral projection before admission.
  const std::vector<double> zero_velocities(6U, 0.0);
  const std::vector<double> root_positions{0.2, -0.4, 0.6, 0.0, 1.0, 0.0};
  const std::vector<double> peer_positions{-0.3, -0.785, 0.785,
                                           0.1,  1.57,   0.2};
  ASSERT_TRUE(
      root_channel->publish_state(root_positions, zero_velocities, 20, 20)
          .applied());
  ASSERT_TRUE(
      peer_channel->publish_state(peer_positions, zero_velocities, 20, 20)
          .applied());

  auto exact_binding = make_fixture_execution_binding(root_binding);
  for (const auto &frame : peer_binding.value().frame_bindings) {
    exact_binding.frame_bindings.push_back(frame);
    exact_binding.program_frame_bindings.push_back(frame);
  }
  const auto controlled_start_at = [&](const std::int64_t) {
    auto publication = root_channel->addressed_publication()->publication(
        exact_binding.control_binding_id,
        exact_binding.control_binding_revision);
    EXPECT_TRUE(publication.ok());
    const auto &snapshot = publication.value().snapshot;
    return std::pair{
        core::ControlledStateDTO{
            exact_binding.controllable_component_id,
            exact_binding.command_target_id,
            exact_binding.control_domain_id,
            exact_binding.control_domain_revision,
            exact_binding.control_binding_id,
            exact_binding.control_binding_revision,
            exact_binding.controller_topology_id,
            exact_binding.topology_revision,
            exact_binding.control_route_id,
            exact_binding.active_control_configuration_id,
            exact_binding.active_control_configuration_generation,
            snapshot.resources, snapshot.joint_names, snapshot.positions,
            snapshot.velocities},
        publication.value()};
  };
  const core::ReferenceDTO peer_tcp(core::ProgramFrameReferenceDTO{peer_component_id, core::FrameRoleId("tcp")});
  const core::ReferenceDTO own_tcp(core::ProgramFrameReferenceDTO{root_component_id, core::FrameRoleId("tcp")});
  const core::ReferenceDTO carried(core::ReferenceDTO::Type::kSceneResource,
                                   "peer-carried");
  const core::ReferenceDTO cell(core::ReferenceDTO::Type::kCellFrame, "");
  const auto capture_with = [&](const RetainedSceneFrameResolver &resolver,
                                std::vector<core::ReferenceDTO> references,
                                const std::int64_t captured_at_ns) {
    auto [start, publication] = controlled_start_at(captured_at_ns);
    return resolver.capture_program_frame_resolution_context(
        core::ProgramFrameResolutionCaptureDTO{
            exact_binding, std::move(start), std::move(publication),
            projection_binding, scene_ptr, {}, std::move(references),
            captured_at_ns});
  };

  auto captured = capture_with(*cell_resolver,
                               {own_tcp, peer_tcp, carried, cell}, 20);
  ASSERT_TRUE(captured.ok()) << core::ErrorJson(captured.error());
  const auto resolve_cell_frame = [&](const core::ControllableComponentId &id,
                                      const char *role,
                                      const std::int64_t now_ns) {
    auto resolved = cell_resolver->Resolve(
        core::SceneFrameResolutionQueryDTO{
            core::TargetCarrierSceneFrameRefDTO{id, arm_target_id,
                                                core::FrameRoleId(role)},
            projection_binding},
        scene_ptr, now_ns);
    EXPECT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
    return resolved.value().frame_pose_in_cell;
  };
  const auto root_base = resolve_cell_frame(root_component_id, "base", 20);
  const auto peer_tcp_in_cell = resolve_cell_frame(peer_component_id, "tcp", 20);
  const auto in_root_base = [&](const core::Pose3DTO &pose_in_cell) {
    return core::multiply_poses(core::inverse_pose(root_base), pose_in_cell);
  };
  const auto expect_pose_near = [](const core::Pose3DTO &actual,
                                   const core::Pose3DTO &expected) {
    EXPECT_NEAR(actual.position_m.x_m, expected.position_m.x_m, 1e-12);
    EXPECT_NEAR(actual.position_m.y_m, expected.position_m.y_m, 1e-12);
    EXPECT_NEAR(actual.position_m.z_m, expected.position_m.z_m, 1e-12);
    EXPECT_NEAR(std::abs(actual.orientation.x * expected.orientation.x +
                         actual.orientation.y * expected.orientation.y +
                         actual.orientation.z * expected.orientation.z +
                         actual.orientation.w * expected.orientation.w),
                1.0, 1e-12);
  };

  const auto resolved_peer =
      cell_resolver->resolve_reference_pose(peer_tcp, captured.value());
  const auto resolved_own =
      cell_resolver->resolve_reference_pose(own_tcp, captured.value());
  const auto resolved_carried =
      cell_resolver->resolve_reference_pose(carried, captured.value());
  const auto resolved_cell =
      cell_resolver->resolve_reference_pose(cell, captured.value());
  ASSERT_TRUE(resolved_peer.ok()) << core::ErrorJson(resolved_peer.error());
  ASSERT_TRUE(resolved_own.ok()) << core::ErrorJson(resolved_own.error());
  ASSERT_TRUE(resolved_carried.ok()) << core::ErrorJson(resolved_carried.error());
  ASSERT_TRUE(resolved_cell.ok()) << core::ErrorJson(resolved_cell.error());
  expect_pose_near(resolved_peer.value(), in_root_base(peer_tcp_in_cell));
  expect_pose_near(resolved_carried.value(),
                   in_root_base(core::multiply_poses(peer_tcp_in_cell,
                                                     pose_in_carrier)));
  expect_pose_near(resolved_cell.value(), core::inverse_pose(root_base));
  // The own-robot "tcp" and the peer "tcp" are different frames.
  EXPECT_GT(std::abs(resolved_own.value().position_m.x_m -
                     resolved_peer.value().position_m.x_m) +
                std::abs(resolved_own.value().position_m.y_m -
                         resolved_peer.value().position_m.y_m),
            1e-3);

  // Admission sampling: later peer motion does not change the captured
  // answer, while a new admission samples the new peer state.
  const std::vector<double> later_peer_positions{0.4, -0.2, 0.3,
                                                 -0.1, 0.9, 0.0};
  ASSERT_TRUE(peer_channel
                  ->publish_state(later_peer_positions, zero_velocities, 30,
                                  30)
                  .applied());
  const auto frozen_peer =
      cell_resolver->resolve_reference_pose(peer_tcp, captured.value());
  ASSERT_TRUE(frozen_peer.ok()) << core::ErrorJson(frozen_peer.error());
  EXPECT_EQ(frozen_peer.value(), resolved_peer.value());
  const auto frozen_carried =
      cell_resolver->resolve_reference_pose(carried, captured.value());
  ASSERT_TRUE(frozen_carried.ok()) << core::ErrorJson(frozen_carried.error());
  EXPECT_EQ(frozen_carried.value(), resolved_carried.value());
  auto recaptured = capture_with(*cell_resolver, {peer_tcp}, 30);
  ASSERT_TRUE(recaptured.ok()) << core::ErrorJson(recaptured.error());
  const auto moved_peer =
      cell_resolver->resolve_reference_pose(peer_tcp, recaptured.value());
  ASSERT_TRUE(moved_peer.ok()) << core::ErrorJson(moved_peer.error());
  EXPECT_FALSE(moved_peer.value() == resolved_peer.value());

  // Stale other-robot state fails at admission, before any motion exists.
  const auto stale = capture_with(*cell_resolver, {peer_tcp}, 40);
  ASSERT_FALSE(stale.ok());
  EXPECT_TRUE(core::HasReason(stale.error(), core::ErrorReason::observed_state_unavailable_at_evaluation_time));

  // A robot without a state source in this resolver is refused by name.
  const auto not_local = capture_with(*root_only_resolver, {peer_tcp}, 30);
  ASSERT_FALSE(not_local.ok());
  EXPECT_TRUE(core::HasReason(not_local.error(), core::ErrorReason::kinematic_state_source_unavailable));
  // So is an object carried by such a robot.
  const auto carried_not_local =
      capture_with(*root_only_resolver, {carried}, 30);
  ASSERT_FALSE(carried_not_local.ok());
  EXPECT_TRUE(core::HasReason(carried_not_local.error(), core::ErrorReason::program_reference_robot_not_local));
  const auto missing_frame = capture_with(
      *cell_resolver,
      {core::ReferenceDTO(core::ProgramFrameReferenceDTO{peer_component_id, core::FrameRoleId("no-such-frame")})}, 30);
  ASSERT_FALSE(missing_frame.ok());
  EXPECT_TRUE(core::HasReason(missing_frame.error(), core::ErrorReason::program_frame_role_missing));

  // Every missing or ambiguous reference names the reference that failed;
  // a robot-qualified frame also keeps its target role.
  const auto expect_named = [](const core::ErrorDTO &error, const char *code,
                               const char *reference_type,
                               const char *reference_id,
                               const char *component_id) {
    EXPECT_EQ(error.code, code);
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)
                  ->reference_type,
              reference_type);
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)->reference_id,
              reference_id);
    if (component_id == nullptr) {
      EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)
                      ->component_id.empty());
    } else {
      EXPECT_EQ(
          core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)->component_id,
          component_id);
    }
  };
  expect_named(carried_not_local.error(), "missing_reference",
               "scene_resource", "peer-carried", nullptr);
  expect_named(missing_frame.error(), "missing_reference", "component_frame",
               "no-such-frame", peer_component_id.value().c_str());
  const core::ReferenceDTO absent_resource(
      core::ReferenceDTO::Type::kSceneResource, "no-such-resource");
  const auto missing_resource =
      capture_with(*cell_resolver, {absent_resource}, 30);
  ASSERT_FALSE(missing_resource.ok());
  EXPECT_TRUE(core::HasReason(missing_resource.error(), core::ErrorReason::program_scene_resource_missing));
  expect_named(missing_resource.error(), "missing_reference", "scene_resource",
               "no-such-resource", nullptr);
  const auto resolved_missing_resource =
      cell_resolver->resolve_reference_pose(absent_resource, captured.value());
  ASSERT_FALSE(resolved_missing_resource.ok());
  EXPECT_TRUE(core::HasReason(resolved_missing_resource.error(), core::ErrorReason::program_scene_resource_missing));
  expect_named(resolved_missing_resource.error(), "missing_reference",
               "scene_resource", "no-such-resource", nullptr);
  const auto missing_own_role = capture_with(
      *cell_resolver,
      {core::ReferenceDTO(core::ProgramFrameReferenceDTO{root_component_id, core::FrameRoleId("no-such-own-frame")})},
      30);
  ASSERT_FALSE(missing_own_role.ok());
  EXPECT_TRUE(core::HasReason(missing_own_role.error(), core::ErrorReason::program_frame_role_missing));
  expect_named(missing_own_role.error(), "missing_reference", "component_frame",
               "no-such-own-frame", root_component_id.value().c_str());

  // An error names exactly one reference. When the moving robot's own base
  // frame fails while another robot's frame is requested, the details name
  // that base with the moving robot's own target role and take no field of
  // the requested peer reference.
  const auto *base_frame = std::get_if<core::ResolvedComponentModelFrameDTO>(
      &exact_binding.base_frame);
  ASSERT_NE(base_frame, nullptr);
  ASSERT_FALSE(exact_binding.target.component_id.empty());
  ASSERT_NE(exact_binding.target.component_id, peer_component_id);
  auto without_base = captured.value();
  const auto base_path =
      std::find_if(without_base.kinematic_paths.begin(),
                   without_base.kinematic_paths.end(), [&](const auto &path) {
                     return path.terminal_frame == exact_binding.base_frame;
                   });
  ASSERT_NE(base_path, without_base.kinematic_paths.end());
  const auto base_index =
      std::distance(without_base.kinematic_paths.begin(), base_path);
  without_base.kinematic_paths.erase(base_path);
  without_base.kinematic_state_path_views.erase(
      without_base.kinematic_state_path_views.begin() + base_index);
  ASSERT_TRUE(without_base.valid());
  for (const auto &requested : {peer_tcp, own_tcp, carried}) {
    const auto base_failed =
        cell_resolver->resolve_reference_pose(requested, without_base);
    ASSERT_FALSE(base_failed.ok());
    EXPECT_TRUE(core::HasReason(base_failed.error(), core::ErrorReason::program_reference_frame_view_missing));
    expect_named(base_failed.error(), "missing_reference", "component_frame",
                 base_frame->frame_role_id.value().c_str(),
                 exact_binding.target.component_id.value().c_str());
  }

  // A failing runtime-object binding of the capture is named by its key.
  const auto capture_with_objects =
      [&](std::vector<core::RuntimeObjectReferenceBindingDTO> objects) {
        auto [start, publication] = controlled_start_at(30);
        return cell_resolver->capture_program_frame_resolution_context(
            core::ProgramFrameResolutionCaptureDTO{exact_binding,
                                                   std::move(start),
                                                   std::move(publication),
                                                   projection_binding,
                                                   scene_ptr,
                                                   std::move(objects),
                                                   {},
                                                   30});
      };
  const auto stale_object =
      capture_with_objects({{core::RuntimeObjectId("stale-object"),
                             core::SceneResourceId("no-such-resource")}});
  ASSERT_FALSE(stale_object.ok());
  EXPECT_TRUE(core::HasReason(stale_object.error(), core::ErrorReason::runtime_object_binding_invalid));
  expect_named(stale_object.error(), "missing_reference", "runtime_object",
               "stale-object", nullptr);
  const auto* stale_details = core::DetailsOf<link::ErrorDetailsSceneObjectT>(stale_object.error());
  ASSERT_NE(stale_details, nullptr);
  EXPECT_EQ(stale_details->scene_resource_id, "no-such-resource");
  const auto duplicated_object =
      capture_with_objects({{core::RuntimeObjectId("held-object"),
                             core::SceneResourceId("peer-carried")},
                            {core::RuntimeObjectId("held-object"),
                             core::SceneResourceId("peer-carried")}});
  ASSERT_FALSE(duplicated_object.ok());
  EXPECT_TRUE(core::HasReason(duplicated_object.error(), core::ErrorReason::runtime_object_binding_invalid));
  expect_named(duplicated_object.error(), "missing_reference", "runtime_object",
               "held-object", nullptr);
  const auto* duplicate_details = core::DetailsOf<link::ErrorDetailsSceneObjectT>(duplicated_object.error());
  ASSERT_NE(duplicate_details, nullptr);
  EXPECT_TRUE(duplicate_details->scene_resource_id.empty());
  // A binding without a key names nothing.
  const auto keyless_object = capture_with_objects(
      {{core::RuntimeObjectId(""), core::SceneResourceId("peer-carried")}});
  ASSERT_FALSE(keyless_object.ok());
  EXPECT_TRUE(core::HasReason(keyless_object.error(), core::ErrorReason::runtime_object_binding_invalid));
  EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(
                  keyless_object.error())
                  ->reference_type.empty());
  EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(
                  keyless_object.error())
                  ->reference_id.empty());

  // A failure about the whole capture or context names no reference, even
  // when raised while one requested reference is being resolved.
  const auto expect_unnamed = [](const core::ErrorDTO &error) {
    EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)
                    ->reference_type.empty());
    EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)
                    ->reference_id.empty());
    EXPECT_TRUE(core::DetailsOf<link::ErrorDetailsSceneObjectT>(error)
                    ->component_id.empty());
  };
  auto invalid_context = captured.value();
  invalid_context.captured_at_ns = -1;
  ASSERT_FALSE(invalid_context.valid());
  const auto context_mismatch =
      cell_resolver->resolve_reference_pose(peer_tcp, invalid_context);
  ASSERT_FALSE(context_mismatch.ok());
  EXPECT_TRUE(core::HasReason(context_mismatch.error(), core::ErrorReason::program_reference_context_mismatch));
  expect_unnamed(context_mismatch.error());
  {
    auto [start, publication] = controlled_start_at(30);
    const auto identity_mismatch =
        cell_resolver->capture_program_frame_resolution_context(
            core::ProgramFrameResolutionCaptureDTO{exact_binding,
                                                   std::move(start),
                                                   std::move(publication),
                                                   projection_binding,
                                                   scene_ptr,
                                                   {},
                                                   {peer_tcp},
                                                   -1});
    ASSERT_FALSE(identity_mismatch.ok());
    EXPECT_TRUE(core::HasReason(identity_mismatch.error(), core::ErrorReason::program_reference_capture_identity_mismatch));
    expect_unnamed(identity_mismatch.error());
  }
  const auto query_mismatch = cell_resolver->Resolve(
      core::SceneFrameResolutionQueryDTO{
          core::TargetCarrierSceneFrameRefDTO{peer_component_id, arm_target_id,
                                              core::FrameRoleId("tcp")},
          projection_binding},
      make_projection_runtime_shadow_snapshot(bundle.value().cell_graph.cell_id)
          .shared(),
      30);
  ASSERT_FALSE(query_mismatch.ok());
  EXPECT_TRUE(core::HasReason(query_mismatch.error(), core::ErrorReason::scene_frame_query_mismatch));
  expect_unnamed(query_mismatch.error());
  {
    // A capture failure met while one requested reference's frame path is
    // read is about the capture, not that reference: the own TCP path reads
    // a root publication newer than the selected start, so the frame path
    // conflicts with the start. Naming is opt-in, so it names nothing.
    auto [selected_start, selected_publication] = controlled_start_at(30);
    ASSERT_TRUE(
        root_channel->publish_state(root_positions, zero_velocities, 30, 30)
            .applied());
    const auto capture_from_selected_start =
        [&](std::vector<core::ReferenceDTO> references) {
          return cell_resolver->capture_program_frame_resolution_context(
              core::ProgramFrameResolutionCaptureDTO{exact_binding,
                                                     selected_start,
                                                     selected_publication,
                                                     projection_binding,
                                                     scene_ptr,
                                                     {},
                                                     std::move(references),
                                                     30});
        };
    // The base frame alone agrees with the selected start; the conflict is
    // met only on the requested reference's path.
    const auto base_only = capture_from_selected_start({});
    ASSERT_TRUE(base_only.ok()) << core::ErrorJson(base_only.error());
    const auto conflict = capture_from_selected_start({own_tcp});
    ASSERT_FALSE(conflict.ok());
    EXPECT_EQ(conflict.error().code, "missing_reference");
    EXPECT_TRUE(core::HasReason(conflict.error(), core::ErrorReason::program_reference_state_capture_conflict));
    expect_unnamed(conflict.error());
  }

  // Pose transform between frames of different robots and Scene objects.
  const core::Pose3DTO probe{{0.05, -0.02, 0.03}, {0.0, 0.0, 0.0, 1.0}};
  const auto transform = cell_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{
          probe, carried,
          core::ReferenceDTO(core::ProgramFrameReferenceDTO{root_component_id, core::FrameRoleId("base")}),
          projection_binding},
      scene_ptr, 30);
  ASSERT_TRUE(transform.ok()) << core::ErrorJson(transform.error());
  const auto peer_tcp_at_30 = resolve_cell_frame(peer_component_id, "tcp", 30);
  const auto root_base_at_30 = resolve_cell_frame(root_component_id, "base", 30);
  expect_pose_near(
      transform.value().pose_in_target_frame,
      core::multiply_poses(
          core::inverse_pose(root_base_at_30),
          core::multiply_poses(
              core::multiply_poses(peer_tcp_at_30, pose_in_carrier), probe)));
  EXPECT_EQ(transform.value().resolution_evidence_digests.size(), 2U);
  const auto to_cell = cell_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{probe, cell, cell, projection_binding},
      scene_ptr, 30);
  ASSERT_TRUE(to_cell.ok()) << core::ErrorJson(to_cell.error());
  expect_pose_near(to_cell.value().pose_in_target_frame, probe);
  EXPECT_TRUE(to_cell.value().resolution_evidence_digests.empty());
  const auto unqualified = cell_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{probe, own_tcp, cell,
                                       projection_binding},
      scene_ptr, 30);
  ASSERT_TRUE(unqualified.ok()) << core::ErrorJson(unqualified.error());
  const auto missing_component_frame = cell_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{
          probe, core::ReferenceDTO(core::ProgramFrameReferenceDTO{
              root_component_id, core::FrameRoleId("does_not_exist")}), cell,
          projection_binding}, scene_ptr, 30);
  ASSERT_FALSE(missing_component_frame.ok());
  EXPECT_EQ(missing_component_frame.error().code, "frame_missing");
  // The problem names the component and its absent frame role.
  const auto *missing_frame_problem = core::DetailsOf<link::ErrorDetailsValidationProblemT>(
      missing_component_frame.error());
  ASSERT_NE(missing_frame_problem, nullptr);
  ASSERT_NE(missing_frame_problem->problem, nullptr);
  EXPECT_EQ(missing_frame_problem->problem->path,
            "component_frame[" + root_component_id.value() + "].does_not_exist");
  const auto transform_not_local = root_only_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{probe, peer_tcp, cell,
                                       projection_binding},
      scene_ptr, 30);
  ASSERT_FALSE(transform_not_local.ok());
  EXPECT_TRUE(core::HasReason(transform_not_local.error(), core::ErrorReason::kinematic_state_source_unavailable));
  const auto transform_stale = cell_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{probe, peer_tcp, cell,
                                       projection_binding},
      scene_ptr, 40);
  ASSERT_FALSE(transform_stale.ok());
  EXPECT_TRUE(core::HasReason(transform_stale.error(), core::ErrorReason::observed_state_unavailable_at_evaluation_time));
  const auto carried_transform_not_local =
      root_only_resolver->ResolveFrameTransform(
          RetainedSceneFrameTransformQuery{probe, carried, cell,
                                           projection_binding},
          scene_ptr, 30);
  ASSERT_FALSE(carried_transform_not_local.ok());
  EXPECT_TRUE(core::HasReason(carried_transform_not_local.error(), core::ErrorReason::program_reference_robot_not_local));
  expect_named(carried_transform_not_local.error(), "missing_reference",
               "scene_resource", "peer-carried", nullptr);

  // One coherent capture: the peer source publishes a new state right after
  // its first read. Source (carried object) and target (its carrier TCP)
  // cross the same peer path, so a coherent answer is exactly
  // `pose_in_carrier * probe` whatever the robot state, and the peer source
  // is read once.
  class ScriptedPublications final : public core::IObservedStateProvider {
  public:
    ScriptedPublications(core::ObservedStatePublicationDTO first,
                         core::ObservedStatePublicationDTO later)
        : first_(std::move(first)), later_(std::move(later)) {}
    [[nodiscard]] core::Result<core::ObservedStateSnapshotDTO>
    current_state(const core::ObservedStateQueryContextDTO &,
                  std::int64_t) const override {
      return core::Result<core::ObservedStateSnapshotDTO>::Err(
          core::MakeError("unsupported"));
    }
    [[nodiscard]] core::Result<core::ObservedStatePublicationDTO>
    publication(const core::ControlBindingId &id,
                const core::ControlBindingRevision &revision) const override {
      return publication_at(id, revision, 0);
    }
    [[nodiscard]] core::Result<core::ObservedStatePublicationDTO>
    publication_at(const core::ControlBindingId &,
                   const core::ControlBindingRevision &,
                   std::int64_t) const override {
      ++reads_;
      return core::Result<core::ObservedStatePublicationDTO>::Ok(
          reads_ == 1U ? first_ : later_);
    }
    [[nodiscard]] std::size_t reads() const noexcept { return reads_; }

  private:
    core::ObservedStatePublicationDTO first_;
    core::ObservedStatePublicationDTO later_;
    mutable std::size_t reads_{};
  };
  const auto peer_context = peer_channel->query_context();
  const auto first_peer = peer_channel->addressed_publication()->publication(
      peer_context.control_binding_id, peer_context.control_binding_revision);
  ASSERT_TRUE(first_peer.ok());
  const std::vector<double> drifted_peer_positions{-0.6, -0.1, 0.9,
                                                   0.3,  1.2,  -0.4};
  ASSERT_TRUE(peer_channel
                  ->publish_state(drifted_peer_positions, zero_velocities, 31,
                                  31)
                  .applied());
  const auto drifted_peer = peer_channel->addressed_publication()->publication(
      peer_context.control_binding_id, peer_context.control_binding_revision);
  ASSERT_TRUE(drifted_peer.ok());
  ASSERT_FALSE(drifted_peer.value().snapshot.positions ==
               first_peer.value().snapshot.positions);
  const auto scripted = std::make_shared<ScriptedPublications>(
      first_peer.value(), drifted_peer.value());
  const auto scripted_resolver = RetainedSceneFrameResolver::create_verified(
      collision_model, bundle, model_map, retained, root_runtime_unit_id,
      root_epoch,
      {source_for(root_channel),
       RetainedSceneFrameStateSourceInput{
           peer_context, peer_channel->source_kind(), scripted}});
  const auto coherent = scripted_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{probe, carried, peer_tcp,
                                       projection_binding},
      scene_ptr, 32);
  ASSERT_TRUE(coherent.ok()) << core::ErrorJson(coherent.error());
  EXPECT_EQ(scripted->reads(), 1U);
  expect_pose_near(coherent.value().pose_in_target_frame,
                   core::multiply_poses(pose_in_carrier, probe));
  EXPECT_EQ(coherent.value().source_frame_in_cell,
            core::multiply_poses(coherent.value().target_frame_in_cell,
                                 pose_in_carrier));

  // One capture reads the current state of each robot as it is (OD-377):
  // two individually fresh publications received far apart in time are
  // composed, at admission and in a frame transform.
  const core::ReferenceDTO root_tcp(
      core::ProgramFrameReferenceDTO{root_component_id, core::FrameRoleId("tcp")});
  constexpr std::int64_t kRootNs = 1'000;
  constexpr std::int64_t kPeerNs = kRootNs + 10'000'001;
  ASSERT_TRUE(root_channel
                  ->publish_state(root_positions, zero_velocities, kRootNs,
                                  kRootNs)
                  .applied());
  ASSERT_TRUE(peer_channel
                  ->publish_state(peer_positions, zero_velocities, kPeerNs,
                                  kPeerNs)
                  .applied());
  const auto apart_capture = capture_with(*cell_resolver, {peer_tcp}, kPeerNs);
  ASSERT_TRUE(apart_capture.ok()) << core::ErrorJson(apart_capture.error());
  const auto apart_transform = cell_resolver->ResolveFrameTransform(
      RetainedSceneFrameTransformQuery{probe, peer_tcp, root_tcp,
                                       projection_binding},
      scene_ptr, kPeerNs);
  ASSERT_TRUE(apart_transform.ok()) << core::ErrorJson(apart_transform.error());
  EXPECT_EQ(apart_transform.value().resolution_evidence_digests.size(), 2U);
}

TEST(RetainedProductCrossConsumer,
     ProductSelectedStateConfigRequiresExplicitSelection) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));

  const auto materialized = deployment::test::
      materialize_lite6_stop_capable_ros_motion_retained_consumer_fixture(
          package_root);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &products = materialized.bundle->value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto model_map = load_lite6_model_map(
      package_root, deployment::RetainedModelMapQuery{
                        materialized.bundle->retained_bundle_id(),
                        products.symbol_role_maps.front().product_id});
  const auto &graph = materialized.bundle->value().cell_graph;
  ASSERT_EQ(graph.runtime_units.size(), 1U);
  const core::RuntimeEpoch runtime_epoch(
      "epoch." + graph.runtime_units.front().runtime_unit_id.value());
  const core::ControllableComponentId component_id(
      std::string(deployment::test::kLite6ControllableComponentId));
  const core::CommandTargetId target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const auto commanded_binding = make_fixture_runtime_participant(
      *materialized.bundle, model_map, component_id, target_id,
      core::StateAuthorityClass::kCommanded, std::nullopt, runtime_epoch);

  const RetainedObservedStateChannelConfig selected{
      core::ObservedStateSourceKind::kCommandedState,
      "test/product-selected-commanded-state", 0, 7U};
  const auto resolved = detail::select_retained_state_channel_config(
      std::optional<RetainedObservedStateChannelConfig>{selected},
      commanded_binding);
  EXPECT_EQ(resolved.source_kind,
            core::ObservedStateSourceKind::kCommandedState);
  EXPECT_EQ(resolved.source_id, selected.source_id);
  EXPECT_EQ(resolved.authority_generation, 7U);

  EXPECT_THROW(static_cast<void>(detail::select_retained_state_channel_config(
                   std::nullopt, commanded_binding)),
               std::invalid_argument);
}

enum class Lite6MotionCheck {
  kCompose,
  kMovingValidation,
  kResealInventory,
  kForeignFrameAtStartup,
  kRefreshCellModel,
  kDeploymentFaultStopProfile,
  kDeploymentFastFaultStopProfile,
  kDeploymentFaultStopProfileWithExtraJoints,
  kDeploymentFaultStopProfileWithOnlyExtraSettleOverrides,
  kDeploymentFaultStopProfileWithSparseSettleOverrides,
  kDeploymentFaultStopProfileMissingArmJoint,
  kDeploymentFaultStopProfileWithoutArmJoints,
  kExecutionPortParticipant,
  kMissingSelectedBackend,
  kOrdinaryJerkOn,
  kOrdinaryJerkOff,
  kQualifiedEndpointPlannerFrames,
  kMovingBudgetPublication,
#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
  kGeometricHostInstallation,
  kPneumaticCollisionProjection,
#endif
  kSoleRuntimeJoin
};

#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
void select_geometric_contact_station(
    deployment::CanonicalValue::Object &root) {
  using deployment::CanonicalValue;
  const auto components =
      std::find_if(root.begin(), root.end(),
                   [](const auto &row) { return row.first == "components"; });
  if (components == root.end())
    throw std::logic_error("maintained geometric fixture has no components");
  auto rows = components->second.as_array();
  std::erase_if(rows, [](const auto &row) {
    const auto *id = row.find_object_member("component_id");
    const auto *owner = row.find_object_member("owner");
    // The robot's robot controller stays whole: its owner and every member.
    return id == nullptr || (id->as_string() != "lite6" && owner == nullptr &&
                             id->as_string() != "lite_gripper" &&
                             id->as_string() != "station_io");
  });
  const auto station =
      std::find_if(rows.begin(), rows.end(), [](const auto &row) {
        const auto *id = row.find_object_member("component_id");
        return id != nullptr && id->as_string() == "station_io";
      });
  if (station == rows.end())
    throw std::logic_error("maintained geometric fixture has no station I/O");
  auto station_fields = station->as_object();
  auto configuration = std::find_if(
      station_fields.begin(), station_fields.end(),
      [](const auto &row) { return row.first == "configuration"; });
  auto configuration_fields = configuration->second.as_object();
  auto runtime_configuration = std::find_if(
      configuration_fields.begin(), configuration_fields.end(),
      [](const auto &row) { return row.first == "runtime_configuration"; });
  auto runtime_fields = runtime_configuration->second.as_object();
  auto signals =
      std::find_if(runtime_fields.begin(), runtime_fields.end(),
                   [](const auto &row) { return row.first == "io_signals"; });
  signals->second = deployment::parse_strict_json_model_yaml(R"([{
    "command_target_id":"io","controllable_component_id":"station_io",
    "direction":"input",
    "freshness":{"mode":"sample_age","maximum_age_ns":5000000000},
    "provider":{"profile":"geometric_contact","ingress_depth":4,
      "robot_component_id":"lite6_robot",
      "target_scene_resource_id":"geometric_target"},
    "resource_role_id":"probe_contact","signal_name":"probe_contact",
    "source_id":"station_io.probe_contact",
    "transition_capability":"sampled_only","update_mode":"sampled",
    "value_type":"bool"
  }])")
                        .root();
  runtime_configuration->second = CanonicalValue(std::move(runtime_fields));
  configuration->second = CanonicalValue(std::move(configuration_fields));
  *station = CanonicalValue(std::move(station_fields));
  components->second = CanonicalValue(std::move(rows));
}
#endif

void check_refreshed_cell_model(
    RetainedExecutionHost &runtime, ManagedKernelAdmissionGate &admission_gate,
    const RetainedPlanningModelStage &stage,
    const deployment::RetainedBundle &bundle,
    const deployment::VerifiedRetainedModelMap &model_map,
    const deployment::VerifiedRetainedPlanningModel &retained,
    const core::RuntimeParticipantBinding &arm_binding,
    const std::string &tcp_frame);

// The split tool's own gripper owner in the geometric host case never
// receives a command. It supplies only the required owned interfaces;
// unexpected command/Stop execution fails the fixture instead of simulating law.
class UnusedSelectedGripperBackend final
    : public core::IGripperCommandBackend,
      public core::IControlDomainExecutionPort {
public:
  UnusedSelectedGripperBackend(core::RuntimeParticipantBinding binding,
      std::shared_ptr<IRetainedObservedStateChannel> channel)
      : binding_(std::move(binding)), channel_(std::move(channel)) {}

  core::GripperCommandResultDTO command_gripper(
      const core::GripperCommandRequestDTO &) override {
    throw std::logic_error("selected-owner fixture does not execute gripper commands");
  }
  core::GripperCommandStatusDTO get_gripper_status(
      const std::string &gripper_id) const override {
    if (gripper_id != binding_.value().command_target_id.value() || !channel_)
      throw std::logic_error("selected-owner fixture has no matching gripper state owner");
    const auto context = channel_->query_context();
    const auto expected = core::make_observed_state_query_context(
        binding_, context.freshness_budget_ns);
    if (!expected.ok() || context != expected.value() ||
        context.resources.size() != 1U ||
        context.coordinate_kinds.front() != core::CoordinateKind::kLinear)
      throw std::logic_error("selected-owner fixture gripper channel differs from its binding");

    // This fixture has accepted no command: Idle and command counters zero
    // describe its own history, independently of route readiness or presence.
    core::GripperCommandStatusDTO status;
    status.state = core::GripperCommandState::kIdle;
    status.gripper_id = gripper_id;
    const auto state = channel_->current_controlled_state();
    if (!state.ok()) {
      status.error = state.error();
      return status;
    }
    if (state.value().controllable_component_id != context.controllable_component_id ||
        state.value().command_target_id != context.command_target_id ||
        state.value().control_binding_id != context.control_binding_id ||
        state.value().control_binding_revision != context.control_binding_revision ||
        state.value().active_control_configuration_id != context.active_control_configuration_id ||
        state.value().active_control_configuration_generation !=
            context.active_control_configuration_generation ||
        state.value().resources != context.resources ||
        state.value().joint_names != context.joint_names ||
        state.value().positions.size() != 1U ||
        !std::holds_alternative<core::LinearPositionDTO>(state.value().positions.front()))
      throw std::logic_error("selected-owner fixture gripper positions differ from its channel");
    const auto position = std::get<core::LinearPositionDTO>(
        state.value().positions.front()).value_m;
    status.current_position = position;
    status.commanded_position = position;
    status.observed_position = position;
    return status;
  }
  core::GripperCommandResultDTO mark_gripper_grasp_lost(
      const std::string &, std::uint64_t, std::uint64_t,
      const std::string &, const std::string &, const std::string &) override {
    throw std::logic_error("selected-owner fixture does not mutate grasp evidence");
  }
  void invalidate_gripper_target_commands(const std::string &/* gripper_id */,
                                        core::GripperInvalidationReason) noexcept override {}
  core::Result<void> try_authorize_gripper_target_commands(
      const std::string &/* gripper_id */) noexcept override {
    return core::Result<void>::Ok();
  }
  core::ParticipantStopStageResultDTO TranslateStopStage(
      const core::ResolvedParticipantStopStageDTO &,
      const core::RemainingStopBudgetDTO &, std::stop_token) override {
    throw std::logic_error("selected-owner fixture does not execute gripper Stop");
  }
private:
  core::RuntimeParticipantBinding binding_;
  std::shared_ptr<IRetainedObservedStateChannel> channel_;
};

// Focused Core seam: the selected product supplies bindings and state, while
// FakeExecutionPort exposes ownership/rebind behavior without simulator law.
[[nodiscard]] RetainedRuntimeBackendFactory selected_core_test_backend_factory(
    core::ExecutionPortParticipant *&port_participant) {
  return [&port_participant](
            const core::RuntimeParticipantBinding &motion,
            const std::shared_ptr<RetainedObservedStateChannel> &motion_channel,
            std::shared_ptr<core::IClock> clock,
            core::IScheduler &scheduler) {
          auto port = std::make_shared<core::testing::FakeExecutionPort>();
          core::ExecutionLaneFactsDTO facts;
          for (const auto &resource : motion.value().resources)
            facts.joint_names.push_back(resource.compiled_resource_name);
          facts.supports_scale = true;
          facts.state_rate_hz = 100.0;
          facts.controller_update_rate_hz = 150.0;
          port->SetLaneFacts(facts);
          core::ExecutionPortParticipantConfig config;
          config.stop.trip_authority = motion.value().control_path->state_authority_class;
          config.stop.stop_traj_delta_s = 0.05;
          config.stop.sample_period_s = 0.01;
          config.stop.replacement_start_allowance_s = 0.02;
          config.stop.hard_stop_completion_timeout_ns = 500'000'000;
          config.late_cycle_margin_s = 0.015;
          auto participant = std::make_shared<core::ExecutionPortParticipant>(
              motion, port, *clock, scheduler,
              core::StopStageWaiter{[] { return core::WakeGeneration{}; },
        [](core::WakeGeneration, core::TimePoint, const std::stop_token &) {}, {}},
              core::ExecutionPortParticipantStateAuthority{
                  &motion_channel->publication().numeric_publication(),
                  [] { return core::Result<void>::Ok(); }},
              std::move(config));
          port_participant = participant.get();
          RetainedRuntimeBackendSet selected;
          selected.execution = participant;
          selected.rebind_motion_route =
              [participant](
                  core::RuntimeParticipantBinding binding,
                  std::vector<core::RuntimeParticipantBinding> aliases) {
                return participant->RebindRoute(std::move(binding), std::move(aliases));
              };
          return selected;
        };
}

[[nodiscard]] RetainedObservedStateChannelConfig selected_core_test_state_config(
    const core::RuntimeParticipantBinding &binding) {
  return {binding.value().control_path->state_authority_class == core::StateAuthorityClass::kPredicted
              ? core::ObservedStateSourceKind::kPredictedState
              : core::ObservedStateSourceKind::kCommandedState,
          "test/selected-core-state", 0, 1U};
}

// Production resolvers select the motion TCP endpoint per operation. This
// fixture registry stands in for them by sealing each motion binding's exact
// "tcp" frame as its endpoint.
[[nodiscard]] RetainedRuntimeParticipantResolverFactory
fixture_tcp_endpoint_resolver_factory() {
  return [](std::vector<core::RuntimeParticipantBinding> bindings)
             -> RetainedRuntimeParticipantResolver {
    for (auto &binding : bindings) {
      if (binding.value().capability_id !=
          core::CapabilityId("execution.trajectory.execute"))
        continue;
      auto value = binding.value();
      const auto tcp =
          std::find_if(value.frame_bindings.begin(), value.frame_bindings.end(),
                       [](const auto &row) {
                         return row.reference.frame_id == core::FrameRoleId("tcp");
                       });
      if (tcp == value.frame_bindings.end())
        throw std::logic_error("motion fixture has no exact TCP frame");
      value.motion_endpoint = core::RuntimeMotionEndpointBindingDTO{
          {value.controllable_component_id, value.command_target_id}, *tcp, {}};
      auto captured =
          core::verify_runtime_participant_binding(std::move(value));
      if (!captured.ok())
        throw std::logic_error(core::ErrorJson(captured.error()));
      binding = std::move(captured.value());
    }
    auto registry =
        std::make_shared<core::RuntimeParticipantRegistry>(std::move(bindings));
    return
        [registry](const core::OperationIntentDTO &operation,
                   const std::size_t participant_index,
                   const core::ProgramRunResolutionContext &)
            -> core::Result<RetainedResolvedParticipant> {
          auto binding = registry->resolve(operation, participant_index);
          if (!binding.ok()) {
            return core::Result<RetainedResolvedParticipant>::Err(
                binding.error());
          }
          return core::Result<RetainedResolvedParticipant>::Ok(
              {std::move(binding.value()), false});
        };
  };
}

void check_selected_core_lite6_motion(const Lite6MotionCheck check) {
#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
  const bool geometric_host_check =
      check == Lite6MotionCheck::kGeometricHostInstallation;
  const bool pneumatic_check =
      check == Lite6MotionCheck::kPneumaticCollisionProjection;
#else
  const bool geometric_host_check = false;
  const bool pneumatic_check = false;
#endif
  const bool ordinary_jerk_check =
      check == Lite6MotionCheck::kOrdinaryJerkOn ||
      check == Lite6MotionCheck::kOrdinaryJerkOff;
  // The tool cases use a maintained Scenario, whose mounted gripper is its
  // own component; every other case composes the Lite6 arm alone.
  const bool maintained_product_check = geometric_host_check || pneumatic_check;
  const bool reseal_capability_inventory =
      check == Lite6MotionCheck::kResealInventory;
  const bool authored_fault_check =
      check == Lite6MotionCheck::kDeploymentFaultStopProfile ||
      check == Lite6MotionCheck::kDeploymentFastFaultStopProfile ||
      check ==
          Lite6MotionCheck::kDeploymentFaultStopProfileWithExtraJoints ||
      check == Lite6MotionCheck::
                   kDeploymentFaultStopProfileWithOnlyExtraSettleOverrides ||
      check == Lite6MotionCheck::
                   kDeploymentFaultStopProfileWithSparseSettleOverrides ||
      check ==
          Lite6MotionCheck::kDeploymentFaultStopProfileMissingArmJoint ||
      check == Lite6MotionCheck::kDeploymentFaultStopProfileWithoutArmJoints;
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  const std::filesystem::path empty_ambient_root =
      temporary.path() / "empty-ambient";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));
  ASSERT_TRUE(std::filesystem::create_directory(empty_ambient_root));

  struct SelectedBundle {
    std::shared_ptr<const deployment::RetainedBundle> bundle;
  };
  const auto materialized = [&]() -> SelectedBundle {
#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
    if (geometric_host_check)
      return {deployment::test::MaterializeMaintainedInterruptDeployment(
                  package_root,
                  deployment::parse_strict_json_model_yaml(
                      R"({"interrupt_rules":[]})")
                      .root(),
                  "examples/mock_lite6_signal_moves.scenario",
                  select_geometric_contact_station)
                  .bundle};
    if (pneumatic_check)
      return {deployment::test::MaterializeMaintainedInterruptDeployment(
                  package_root,
                  deployment::parse_strict_json_model_yaml(
                      R"({"interrupt_rules":[]})")
                      .root())
                  .bundle};
#endif
    // The stoppable ROS Lite6 arm (no tool component).
    return {deployment::test::materialize_lite6_retained_consumer_fixture_from(
                package_root,
                deployment::test::
                    make_lite6_ros2_control_shared_consumer_retention_fixture(
                        {}, 1U, true))
                .bundle};
  }();
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &products = materialized.bundle->value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto retained = load_lite6_planning_model(
      package_root, deployment::RetainedPlanningModelQuery{
                        materialized.bundle->retained_bundle_id(),
                        products.planning_collision_model.product_id});
  const auto model_map = load_lite6_model_map(
      package_root, deployment::RetainedModelMapQuery{
                        materialized.bundle->retained_bundle_id(),
                        products.symbol_role_maps.front().product_id});

  const core::ControllableComponentId component_id(
      maintained_product_check
          ? "lite6_robot"
          : std::string(deployment::test::kLite6ControllableComponentId));
  const core::CommandTargetId arm_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const core::CommandTargetId gripper_target_id(
      std::string(deployment::test::kLite6GripperTargetId));
  const auto &graph = materialized.bundle->value().cell_graph;
  if (!maintained_product_check) {
    ASSERT_EQ(graph.runtime_units.size(), 1U);
  }
  const auto &arm_control = require_fixture_one(
      graph.control_bindings,
      [&](const auto &row) {
        return row.controllable_component_id == component_id &&
               row.command_target_id == arm_target_id &&
               row.capability_id ==
                   core::CapabilityId("execution.trajectory.execute");
      },
      "actual arm execution control binding");
  const core::RuntimeEpoch local_runtime_epoch(
      "epoch." + (maintained_product_check
                      ? arm_control.provider_runtime_unit_id
                      : graph.runtime_units.front().runtime_unit_id)
                     .value());
  const auto state_authority = core::StateAuthorityClass::kCommanded;
  const auto arm_binding = make_fixture_runtime_participant(
      *materialized.bundle, model_map, component_id, arm_target_id,
      state_authority, std::nullopt, local_runtime_epoch,
      maintained_product_check ? std::optional(arm_control.capability_id)
                               : std::nullopt);
  const core::ProgramCommandSchemaRefDTO command_schema{
      core::CommandSchemaId(std::string(core::kGripperPositionCommandSchemaId)),
      core::CommandSchemaRevision(
          std::string(core::kGripperPositionCommandSchemaRevision))};
  // The mounted tool is a separate component with its own control domain.
  std::optional<core::RuntimeParticipantBinding> gripper_binding;
  if (maintained_product_check) {
    gripper_binding = make_fixture_runtime_participant(
        *materialized.bundle, model_map,
        core::ControllableComponentId("lite_gripper"), gripper_target_id,
        state_authority, command_schema, std::nullopt,
        core::CapabilityId("tool.gripper.command"));
    EXPECT_EQ(arm_binding.value().controllable_component_id,
              core::ControllableComponentId("lite6_robot"));
    EXPECT_NE(arm_binding.value().control_path->control_domain_id,
              gripper_binding->value().control_path->control_domain_id);
  }
  if (geometric_host_check) {
    deployment::FilesystemCatalogArtifactStore artifacts(package_root);
    const auto direct =
        deployment::compile_direct_control_program_binding_inventory(
            *materialized.bundle, model_map, artifacts);
    const auto direct_gripper = require_fixture_one(
        direct.gripper,
        [&](const auto &entry) {
          const auto &binding = entry.binding;
          return binding != nullptr &&
                 std::any_of(
                     binding->value().target_bindings.begin(),
                     binding->value().target_bindings.end(),
                     [&](const auto &target) {
                       return target.target.component_id == core::ControllableComponentId("lite_gripper") &&
                              target.target.command_target_id == gripper_target_id;
                     });
        },
        "actual direct gripper Program Binding");
    gripper_binding =
        with_program_binding_identity(*gripper_binding, *direct_gripper.binding);
  }

  if (check == Lite6MotionCheck::kQualifiedEndpointPlannerFrames) {
    // Nothing is mounted on this arm: its planner inventory is exactly its
    // own participant frames, each once and stamped with the arm.
    const auto legacy = retained_motion_planner_frames(arm_binding);
    const auto frames = retained_motion_planner_frames(arm_binding, &model_map);
    EXPECT_EQ(frames, legacy);
    // Oracle: the shared helper equals a plain loop over the frames.
    std::vector<std::string> looped_frame_names;
    for (const auto &frame : frames)
      looped_frame_names.push_back(core::compiled_frame_name(frame));
    EXPECT_EQ(retained_motion_planner_frame_names(arm_binding, &model_map),
              looped_frame_names);
    for (const auto &frame : frames) {
      const auto *model =
          std::get_if<core::ResolvedComponentModelFrameDTO>(&frame);
      ASSERT_NE(model, nullptr);
      EXPECT_EQ(model->controllable_component_id, component_id);
      EXPECT_EQ(model->model_instance_id,
                arm_binding.value().model_groups.front().model_instance_id);
      EXPECT_EQ(model->model_revision,
                arm_binding.value().model_bindings.front().model_revision);
      EXPECT_EQ(std::count(frames.begin(), frames.end(), frame), 1);
    }
    auto wrong = arm_binding.value();
    wrong.retained_bundle_id = core::RetainedBundleId("other-product");
    const auto wrong_product =
        core::verify_runtime_participant_binding(std::move(wrong));
    ASSERT_TRUE(wrong_product.ok());
    EXPECT_THROW(
        retained_motion_planner_frames(wrong_product.value(), &model_map),
        std::invalid_argument);
    return;
  }

  auto stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  ScopedCurrentDirectory no_ambient_lookup(empty_ambient_root);
  const auto joint_limits = retained_joint_limit_rows(retained);
  auto scene = make_roboplan_scene(RoboPlanSceneInput{
      "retained_lite6_native_composition",
      std::string(stage.loader_urdf_bytes()), std::string(stage.srdf_bytes()),
      stage.package_paths(), joint_limits});
  auto scene_mutex = std::make_shared<std::mutex>();
  std::vector<core::RuntimeParticipantBinding> projected_bindings{arm_binding};
  if (gripper_binding)
    projected_bindings.push_back(*gripper_binding);
  auto state_projector = std::make_shared<RetainedKinematicStateProjector>(
      RetainedKinematicStateProjector::create_verified(
          scene, scene_mutex, *materialized.bundle, model_map, retained,
          projected_bindings, 0));

  const auto &arm_group = arm_binding.value().model_groups.front();
  auto shared_collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_lite6_native_composition", stage.loader_urdf_path(),
      stage.srdf_path(), stage.package_paths(), arm_group.compiled_group_name);
  auto collision_projector = RetainedCollisionWorldProjector::create_verified(
      shared_collision_model, *materialized.bundle, model_map, retained);
  auto initial_scene = make_projection_runtime_shadow_snapshot(
      materialized.bundle->value().cell_graph.cell_id);
  if (geometric_host_check) {
    initial_scene = core::LogicalSceneSnapshotRoot(
        std::make_shared<const core::LogicalSceneSnapshotDTO>(
            make_collision_scene_snapshot(
                materialized.bundle->value().cell_graph.cell_id, 2U,
                core::SceneResourceId("geometric_target"), 0.0, 10.0)));
  }
  ASSERT_FALSE(arm_binding.value().runtime_unit_epochs.empty());
  const auto local_runtime = arm_binding.value().runtime_unit_epochs.front();
  const core::ProjectionExecutionHostBindingDTO native_binding{
      core::CapabilityProviderBindingId("lite6.runtime.projection"),
      core::CapabilityProviderBindingRevision("lite6-runtime-projection-v1"),
      local_runtime.runtime_unit_id, local_runtime.runtime_epoch};
  std::int64_t projection_clock =
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count();
  auto projection_result = RetainedPlannerSceneProjection::CreateInitialized(
      std::move(collision_projector), products.planning_collision_model,
      native_binding, *initial_scene.shared(),
      RetainedPlannerSceneProjectionConfig{"retained-lite6-execution-host", 32U, std::nullopt},
      [&projection_clock] { return projection_clock++; });
  ASSERT_TRUE(projection_result.ok()) << core::ErrorJson(projection_result.error());
  auto projection = std::move(projection_result.value());
  const auto inventory = projection->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory.has_value());

  const auto candidate_binding = make_candidate_binding(arm_binding);
  ProcessContainedCandidateClientConfig candidate_config;
  candidate_config.worker_executable = MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH;
  candidate_config.require_retained_projection = true;
  auto planner = std::make_unique<RoboPlanPlannerBackend>(
      inventory->projection_binding, candidate_binding,
      std::make_unique<ProcessContainedRoboPlanCandidateClient>(
          RoboPlanWorkerModelDTO{"retained_lite6_native_worker",
                                 stage.loader_urdf_path(),
                                 stage.srdf_path(),
                                 stage.package_paths(),
                                 joint_limits,
                                 {},
                                 {}},
          candidate_binding, RoboPlanCandidateComputerConfig{.rng_seed = 7U},
          std::move(candidate_config)));
  RetainedExecutionHostConfig runtime_config{
      core::CacheConfig{},
      core::ExecutionKernelConfig{},
      {0.0, 0.0, 1.57, 0.0, 0.0, 0.0}};
  ManagedKernelAdmissionGate admission_gate;
  auto runtime_input = RetainedExecutionHostInput{
      arm_binding,
      {},
      {},
      scene,
      scene_mutex,
      state_projector,
      projection,
      shared_collision_model,
      std::move(planner),
      [&](const auto &channels) {
        std::vector<RetainedSceneFrameStateSourceInput> state_sources;
        state_sources.reserve(channels.size());
        for (const auto &channel : channels) {
          state_sources.push_back(RetainedSceneFrameStateSourceInput{
              channel->query_context(), channel->source_kind(),
              std::shared_ptr<const core::IObservedStateProvider>(
                  channel, channel->addressed_publication())});
        }
        return RetainedSceneFrameResolver::create_verified(
            shared_collision_model, *materialized.bundle, model_map, retained,
            local_runtime.runtime_unit_id, local_runtime.runtime_epoch,
            std::move(state_sources),
            // The split product's gripper is local: select the component like the host.
            maintained_product_check ? std::optional(component_id) : std::nullopt);
      },
      {},
      {},
      {},
      {},
      {}};
  if (maintained_product_check) {
    // Include every actual robot route. The mounted gripper is a separate
    // component and does not belong to the robot's backend owner.
    for (const auto& control : graph.control_bindings) {
      if (control.controllable_component_id != component_id) continue;
      ASSERT_EQ(control.command_target_id, arm_target_id);
      if (control.control_binding_id == arm_binding.value().control_path->control_binding_id) {
        runtime_input.control_binding_representatives.push_back(arm_binding);
      } else {
        runtime_input.control_binding_representatives.push_back(make_fixture_runtime_participant(
            *materialized.bundle, model_map, component_id, control.command_target_id,
            state_authority, {}, local_runtime_epoch, control.capability_id));
      }
    }
  }
  runtime_input.deployment_maximum_tcp_linear_speed_mps = 0.15;
  if (ordinary_jerk_check) {
    // The first joint carries a typed value, the others take the
    // preset. Off keeps the typed value but applies no jerk limit.
    runtime_input.ordinary_motion_jerk =
        deployment::execution_runtime_contract::OrdinaryMotionJerkSettings{
            check == Lite6MotionCheck::kOrdinaryJerkOn, 1.0, {}};
    runtime_input.ordinary_motion_jerk->joint_limits.push_back(
        {*arm_binding.value().resources.front().source_joint_name, 50.0});
  }
  if (reseal_capability_inventory) {
    // This synthetic DTO fixture adds a real control-facing feedback capability
    // to the same controller. It tests owner classification, not graph/compiler
    // qualification; the mixed-Apply process test covers that product boundary.
    auto observed = arm_binding.value();
    const auto *feedback = core::find_builtin_capability_definition(
        "execution.feedback.state_snapshots");
    ASSERT_NE(feedback, nullptr);
    observed.capability_id =
        core::CapabilityId("execution.feedback.state_snapshots");
    observed.capability_definition_revision =
        core::CapabilityDefinitionRevision(
            std::string(feedback->capability_definition_revision));
    observed.control_path->control_binding_id =
        core::ControlBindingId("arm.feedback.control-binding");
    observed.control_path->runtime_scale_qualification.reset();
    auto representative =
        core::verify_runtime_participant_binding(std::move(observed));
    ASSERT_TRUE(representative.ok()) << core::ErrorJson(representative.error());
    ASSERT_TRUE(retained_bindings_share_backend_owner(
        arm_binding, representative.value()));
    runtime_input.control_binding_representatives =
        {arm_binding, representative.value()};
  }
  // A Deployment-authored fault profile (as the ROS host reads it) is
  // the motion target's fault profile; only its load-time defaults resolve.
  core::MotionInterruptStopProfileDTO authored_fault;
  authored_fault.profile_id = "fault_spring_back_hold";
  authored_fault.stop_mode = core::MotionInterruptStopMode::kSpringBackHold;
  if (check == Lite6MotionCheck::kDeploymentFastFaultStopProfile) {
    authored_fault.profile_id = "fault_spring_back_fast";
    authored_fault.stop_mode = core::MotionInterruptStopMode::kSpringBackFast;
  }
  authored_fault.jerk_limits_enabled = true;
  for (const auto &resource : arm_binding.value().resources)
    authored_fault.per_joint_max_deceleration.emplace(
        *resource.source_joint_name,
        core::CoordinateAccelerationDTO{core::AngularAccelerationDTO{7.0}});
  auto expected_arm_fault_limits = authored_fault.per_joint_max_deceleration;
  if (authored_fault_check) {
    if (check != Lite6MotionCheck::kDeploymentFaultStopProfile &&
        check != Lite6MotionCheck::kDeploymentFastFaultStopProfile) {
      // The actual UR10e component profile has these six additional gripper
      // joints. This owning constructor fixture uses its real Lite6 arm
      // binding; it does not relabel that model as UR10e.
      for (const auto *joint : {"finger_joint", "left_inner_finger_joint",
                                "left_inner_knuckle_joint", "right_inner_finger_joint",
                                "right_inner_knuckle_joint", "right_outer_knuckle_joint"}) {
        authored_fault.per_joint_max_deceleration.emplace(
            joint, core::AngularAccelerationDTO{13.0});
      }
    }
    if (check == Lite6MotionCheck::kDeploymentFaultStopProfileWithExtraJoints ||
        check == Lite6MotionCheck::kDeploymentFaultStopProfileWithOnlyExtraSettleOverrides ||
        check == Lite6MotionCheck::kDeploymentFaultStopProfileWithSparseSettleOverrides) {
      authored_fault.per_joint_settle_velocity_threshold.emplace();
      for (const auto &[joint, _] : authored_fault.per_joint_max_deceleration) {
        const bool arm = expected_arm_fault_limits.contains(joint);
        authored_fault.per_joint_max_jerk.emplace(
            joint, core::AngularJerkDTO{arm ? 11.0 : 23.0});
        if (!arm || check == Lite6MotionCheck::kDeploymentFaultStopProfileWithExtraJoints ||
            (check == Lite6MotionCheck::kDeploymentFaultStopProfileWithSparseSettleOverrides &&
             joint == *arm_binding.value().resources.front().source_joint_name))
          authored_fault.per_joint_settle_velocity_threshold->emplace(
              joint, core::AngularVelocityDTO{arm ? 0.005 : 0.004});
      }
    }
    if (check == Lite6MotionCheck::kDeploymentFaultStopProfileMissingArmJoint) {
      const auto missing = *arm_binding.value().resources.front().source_joint_name;
      authored_fault.per_joint_max_deceleration.erase(missing);
      expected_arm_fault_limits.erase(missing);
    } else if (check == Lite6MotionCheck::kDeploymentFaultStopProfileWithoutArmJoints) {
      for (const auto &resource : arm_binding.value().resources)
        authored_fault.per_joint_max_deceleration.erase(*resource.source_joint_name);
      expected_arm_fault_limits.clear();
    }
    runtime_input.fault_stop_profile_from_deployment = true;
    runtime_input.deployment_fault_stop_profile = authored_fault;
  }
  const auto original_authored_fault = authored_fault;
  // All constructor cases select the existing Core execution-port seam.
  core::ExecutionPortParticipant *port_participant = nullptr;
  runtime_input.motion_state_channel_config = selected_core_test_state_config(arm_binding);
  if (authored_fault_check) {
    // These constructor checks need the same resolved Stop authority as the
    // existing measured-publication fixture below.
    deployment::FilesystemVerifiedRetainedProductArtifactSource artifacts(package_root);
    const auto &path = *arm_binding.value().control_path;
    const auto desired = std::find_if(
        materialized.bundle->value().desired_control_configurations.begin(),
        materialized.bundle->value().desired_control_configurations.end(),
        [&](const auto &row) { return row.control_domain_id == path.control_domain_id; });
    ASSERT_NE(desired, materialized.bundle->value().desired_control_configurations.end());
    std::vector<core::ActiveControlConfigurationBindingRouteDTO> routes;
    for (const auto &row : desired->binding_routes)
      routes.push_back({row.control_binding_id, row.control_binding_revision, row.control_route_id});
    const auto generation = path.active_control_configuration_generation;
    core::ActiveControlConfigurationDTO configuration{
        path.active_control_configuration_id, path.control_domain_id,
        path.control_domain_revision, std::move(routes), desired->activation_set_id,
        path.controller_topology_id, path.topology_revision,
        path.provider_runtime_unit_id, path.provider_runtime_epoch, generation.value(),
        {}, generation, core::ActiveControlConfigurationStateDTO::kReconciled};
    for (const auto &resource : arm_binding.value().resources)
      configuration.kinematic_resource_source_projections.push_back(
          {resource.resource_id, {{path.control_binding_id, path.control_binding_revision}},
           path.provider_instance_id, path.provider_manifest_id, path.provider_manifest_revision,
           path.state_authority_id, path.state_authority_class,
           runtime_input.motion_state_channel_config->source_kind});
    std::sort(configuration.kinematic_resource_source_projections.begin(),
              configuration.kinematic_resource_source_projections.end(),
              [](const auto &left, const auto &right) {
                return left.resource_id < right.resource_id;
              });
    ASSERT_TRUE(configuration.locally_valid());
    const auto expected = deployment::load_verified_controller_lifecycle_expected_domain(
        *materialized.bundle, artifacts, *desired,
        configuration.source_runtime_unit_id, configuration.source_runtime_epoch);
    const auto plan = deployment::resolve_verified_stop_base_plan(
        *materialized.bundle, artifacts, expected, configuration, arm_binding);
    auto readiness = deployment::seal_runtime_participant_stop_readiness(
        *materialized.bundle, plan, core::ComponentLifecycleGeneration(1U),
        expected, arm_binding, 1'500'000'000);
    ASSERT_TRUE(readiness.ok()) << core::ErrorJson(readiness.error());
    runtime_input.motion_stop_readiness = std::move(readiness.value());
  }
  if (check == Lite6MotionCheck::kMissingSelectedBackend) {
    try {
      static_cast<void>(create_retained_execution_host_participants(
          std::move(runtime_input), std::move(runtime_config)));
      ADD_FAILURE() << "retained runtime requires an explicit selected execution backend";
    } catch (const std::invalid_argument &error) {
      EXPECT_STREQ(error.what(),
                   "retained runtime execution adapter set is incomplete or owns a second state authority");
    }
    EXPECT_EQ(port_participant, nullptr);
    return;
  }
  runtime_input.backend_factory = selected_core_test_backend_factory(port_participant);
  // Sealing a Program DTO alone does not establish physical-owner membership.
  const auto foreign_frame_binding = [&]() {
    auto dto = arm_binding.value();
    auto frame = dto.frame_bindings.front();
    frame.reference.frame_id = core::FrameRoleId("foreign-frame-role");
    frame.compiled_frame_name = "foreign-frame-not-on-arm";
    dto.frame_bindings.push_back(std::move(frame));
    return core::verify_runtime_participant_binding(std::move(dto));
  };
  if (check == Lite6MotionCheck::kForeignFrameAtStartup) {
    ASSERT_FALSE(arm_binding.value().frame_bindings.empty());
    auto foreign_frame_alias = foreign_frame_binding();
    ASSERT_TRUE(foreign_frame_alias.ok()) << core::ErrorJson(foreign_frame_alias.error());
    runtime_input.motion_binding_aliases.push_back(foreign_frame_alias.value());
    testing::internal::CaptureStderr();
    try {
      static_cast<void>(create_retained_execution_host_participants(
          std::move(runtime_input), std::move(runtime_config)));
      ADD_FAILURE() << "foreign Program frame must be refused at startup";
    } catch (const std::invalid_argument &error) {
      EXPECT_STREQ(error.what(),
                   "native control inventory is incomplete, duplicated, or crosses its "
                   "physical backend owner");
    }
    const auto diagnostic = testing::internal::GetCapturedStderr();
    EXPECT_NE(diagnostic.find("native control inventory guard: motion alias crosses or widens physical binding"),
              std::string::npos);
    EXPECT_EQ(port_participant, nullptr);
    return;
  }
  // Every case below roots the managed cell Kernel, which needs a resolver.
  runtime_input.participant_resolver_factory =
      fixture_tcp_endpoint_resolver_factory();
  const bool moving_budget_check =
      check == Lite6MotionCheck::kMovingBudgetPublication;
#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
  if (maintained_product_check) {
    runtime_input.participant_resolver_factory = [package_root,
                                                  bundle = materialized.bundle,
                                                  model_map](auto composed) {
      auto resolver = std::make_shared<ProductBackedRuntimeParticipantResolver>(
          package_root, bundle, model_map, std::move(composed),
          std::vector<core::ProgramBindingId>{});
      return RetainedRuntimeParticipantResolver{
          [resolver](const auto &operation, auto index, const auto &held_run) {
            return resolver->ResolveExecutionParticipant(operation, index, held_run);
          }};
    };
  }
#endif
  const auto configured_collision_monitor_period_ns =
      runtime_config.kernel.collision_monitor_period_ns;
  const auto configured_immediate_query_budget_ns =
      runtime_config.kernel.runtime_collision_immediate_query_budget_ns;
  const bool sole_runtime_join_check =
      check == Lite6MotionCheck::kSoleRuntimeJoin;
  auto runtime = create_retained_execution_host_participants(
      std::move(runtime_input), std::move(runtime_config));
  if (ordinary_jerk_check) {
    // The execution host runs with a selected backend (the ROS host's path);
    // the applied policy fills the planner request's per-joint jerk limits.
    ASSERT_TRUE(runtime->motion_participant_policy.has_value());
    auto requested = core::apply_runtime_participant_motion_jerk_policy(
        *runtime->motion_participant_policy, {});
    ASSERT_TRUE(requested.ok()) << core::ErrorJson(requested.error());
    if (check == Lite6MotionCheck::kOrdinaryJerkOff) {
      EXPECT_FALSE(runtime->motion_participant_policy->value().ordinary_motion_jerk);
      EXPECT_TRUE(requested.value().empty());
      return;
    }
    const auto &motion = arm_binding.value();
    auto model = runtime->kinematic_model->joint_limits(
        motion.controllable_component_id.value(), motion.command_target_id.value());
    ASSERT_TRUE(model.ok()) << core::ErrorJson(model.error());
    ASSERT_EQ(requested.value().size(), motion.resources.size());
    for (const auto &resource : motion.resources) {
      const auto found = std::find(model.value().joint_names.begin(),
                                   model.value().joint_names.end(),
                                   resource.compiled_resource_name);
      ASSERT_NE(found, model.value().joint_names.end());
      const double expected =
          &resource == &motion.resources.front()
              ? 50.0
              : core::motion_jerk_preset_limit(
                    model.value().acceleration_max_rad_s2[static_cast<std::size_t>(
                        found - model.value().joint_names.begin())],
                    1.0);
      EXPECT_EQ(requested.value().at(*resource.source_joint_name).max_jerk_rad_s3,
                expected);
    }
    return;
  }
  if (sole_runtime_join_check) {
    // mock_lite6_pick_and_place (merge 6 tool split): the robot is the cell's only
    // motion runtime; its mounted tool is a gripper-only owner, not a peer,
    // so the host joins it with no peers. Load failed here with exit 70. The
    // joined robot still roots the cell once.
    ASSERT_NO_THROW(join_retained_execution_host_participants(
        runtime, {}, fixture_tcp_endpoint_resolver_factory()));
    EXPECT_EQ(runtime->cell_runtime_root, runtime.get());
    EXPECT_TRUE(runtime->participant_peers.empty());
    EXPECT_TRUE(static_cast<bool>(runtime->participant_resolver));
    EXPECT_THROW(join_retained_execution_host_participants(
                     runtime, {}, fixture_tcp_endpoint_resolver_factory()),
                 std::invalid_argument);
    return;
  }
#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
  if (pneumatic_check) {
    // The mounted tool's own commanded channel writes the shared cell state
    // projector. Exercise the real no-feedback backend through it and ask
    // the robot's next collision expansion for the finger coordinate.
    const auto &motion = arm_binding.value();
    const auto joint_names = runtime->kinematic_model->group_joint_names(
        motion.command_target_id.value());
    ASSERT_TRUE(joint_names.ok()) << core::ErrorJson(joint_names.error());
    const core::RobotStateDTO zero_arm_state{
        joint_names.value(),
        std::vector<double>(joint_names.value().size(), 0.0),
        {}};
    std::vector<core::ResourceId> motion_resources;
    for (const auto &resource : motion.resources)
      motion_resources.push_back(resource.resource_id);
    const core::TrajectoryDTO stationary_trajectory{
        std::move(motion_resources),
        joint_names.value(),
        {core::TrajectoryWaypointDTO{
             0.0, std::vector<double>(joint_names.value().size(), 0.0), {}, {}},
         core::TrajectoryWaypointDTO{
             1.0, std::vector<double>(joint_names.value().size(), 0.0), {}, {}}}};
    const auto &gripper_value = gripper_binding->value();
    ASSERT_EQ(gripper_value.resources.size(), 1U);
    ASSERT_FALSE(gripper_value.model_groups.empty());
    const auto group = gripper_value.model_groups.front().compiled_group_name;
    const auto joint = gripper_value.resources.front().compiled_resource_name;
    auto tool_channel = std::make_shared<RetainedObservedStateChannel>(
        *gripper_binding, state_projector,
        selected_core_test_state_config(*gripper_binding));
    const auto now = runtime->clock->now();
    ASSERT_TRUE(tool_channel->initialize_from_projection(now).applied());
    ASSERT_TRUE(tool_channel
                    ->publish_and_project(std::vector<double>{0.004},
                                          std::vector<double>{0.0}, now, now)
                    .applied());
    const auto before = runtime->kinematic_model->expand_for_collision(
        stationary_trajectory, zero_arm_state);
    ASSERT_TRUE(before.ok()) << core::ErrorJson(before.error());
    const auto before_finger = std::find(before.value().joint_names.begin(),
                                         before.value().joint_names.end(), joint);
    ASSERT_NE(before_finger, before.value().joint_names.end());
    EXPECT_NEAR(before.value().waypoints.front().positions_rad[
                    static_cast<std::size_t>(before_finger -
                                             before.value().joint_names.begin())],
                0.004, 1e-12);
    auto sink = std::make_shared<RetainedExecutionStateSink>(
        runtime->clock, std::vector<RetainedExecutionStateSinkBinding>{
                             {group, tool_channel, true}});
    auto resources = ros2_control_execution::Ros2TransportResources::create(
        "pneumatic_collision_projection", "/", 1U, sink, "arm",
        *runtime->clock);
    ros2_control_execution::Ros2GripperCommandBackend backend(
        resources, sink, *runtime->clock, *runtime->scheduler, false);
    ros2_control_execution::Ros2GripperActionConfig config;
    config.actuation_kind = core::GripperActuationKind::kPneumatic;
    config.output_mode = core::GripperOutputMode::kNone;
    config.transport_kind.clear();
    config.action_name.clear();
    config.completion_policy = "no_output";
    config.group_id = group;
    config.joint_name = joint;
    backend.configure_gripper_action("tool", config, 1'000'000'000);
    core::GripperCommandRequestDTO request;
    request.gripper_id = "tool";
    request.group_id = group;
    request.joint_name = joint;
    request.target_position = 0.0;
    request.completion_policy = "no_output";
    request.grasp_confirmation_policy = "not_required";
    ASSERT_TRUE(backend.command_gripper(request).accepted);
    ASSERT_EQ(backend.get_gripper_status("tool").state,
              core::GripperCommandState::kCompleted);

    const auto expanded = runtime->kinematic_model->expand_for_collision(
        stationary_trajectory, zero_arm_state);
    ASSERT_TRUE(expanded.ok()) << core::ErrorJson(expanded.error());
    const auto finger = std::find(expanded.value().joint_names.begin(),
                                  expanded.value().joint_names.end(), joint);
    ASSERT_NE(finger, expanded.value().joint_names.end());
    const auto index = static_cast<std::size_t>(
        finger - expanded.value().joint_names.begin());
    EXPECT_NEAR(expanded.value().waypoints.front().positions_rad[index], 0.0,
                1e-12);
    return;
  }
#endif
  if (geometric_host_check) {
    runtime->collision_monitor_period_ns =
        configured_collision_monitor_period_ns;
    runtime->runtime_collision_immediate_query_budget_ns =
        configured_immediate_query_budget_ns;
  }
  // Match managed composition: one stable cell Kernel, subordinate engines,
  // and an already sealed cell policy in its current registration snapshot.
  std::unique_ptr<RetainedCellRuntime> stable_cell;
  {
    auto rows = runtime->participant_registrations;
    if (moving_budget_check)
      for (auto &row : rows) {
        row.motion_takeover_preparation_budget_s =
            row.binding.value().capability_id.value() ==
                    "execution.trajectory.execute"
                ? std::optional<double>(3.5)
                : std::nullopt;
      }
    if (moving_budget_check)
      runtime->participant_resolver_factory = [](auto) {
        return RetainedRuntimeParticipantResolver{
            [](const core::OperationIntentDTO &, std::size_t,
               const core::ProgramRunResolutionContext &) {
              return core::Result<RetainedResolvedParticipant>::Err(core::MakeError("unused_route_fixture"));
            }};
      };
    const auto resolver = moving_budget_check
                              ? make_retained_cell_kernel_participant_resolver(
                                    runtime->participant_resolver_factory(
                                        {runtime->motion_binding}),
                                    rows)
                              : runtime->participant_resolver;
    core::ResourceAddressedExecutionKernelConfig kernel_config{
        core::kTestApplicationStartId, materialized.bundle->value().cell_graph.cell_id, 1024U,
        resolver, &admission_gate,
        materialized.bundle->value().cell_graph.graph_revision};
    // These checks end with Program work of a run the Kernel holds.
    if (check == Lite6MotionCheck::kCompose || check == Lite6MotionCheck::kRefreshCellModel)
      kernel_config = ProgramCycleReadyConfig(std::move(kernel_config),
                                              materialized.bundle->retained_bundle_id());
    RetainedCellRuntimeInput cell_input{
        runtime->clock,
        runtime->scheduler,
        temporary.path() / "cell-operation-journal.sqlite3",
        std::move(rows),
        std::move(kernel_config)};
    stable_cell =
        std::make_unique<RetainedCellRuntime>(std::move(cell_input));
    runtime->cell_runtime_owner = stable_cell.get();
    runtime->BindCellRuntimeOwner(
        *stable_cell, "stable-cell",
        materialized.bundle->value().cell_graph.cell_id.value());
  }
#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
  if (geometric_host_check) {
    const auto take = []<class T>(core::Result<T> value) {
      if (!value.ok())
        throw std::logic_error(value.error().code + ": " +
                               core::ErrorJson(value.error()));
      return std::move(value.value());
    };
    const core::ControllableComponentId station("station_io");
    const auto catalog =
        take(deployment::ResolveRetainedIoSignalCatalog(graph));
    ASSERT_EQ(catalog.size(), 1U);
    const auto &signal = catalog.front();
    EXPECT_EQ(signal.provider.profile, "geometric_contact");
    ASSERT_TRUE(signal.provider.robot_component_id);
    EXPECT_EQ(*signal.provider.robot_component_id, component_id);
    const auto &domain = require_fixture_one(
        graph.control_domains,
        [&](const auto &row) {
          return row.provider() &&
                 row.provider()->controllable_component_id == station;
        },
        "actual geometric provider domain");
    const auto &provider = *domain.provider();
    deployment::FilesystemVerifiedRetainedProviderManifestSource manifests(
        package_root);
    const auto manifest = manifests.get_verified(
        {materialized.bundle->retained_bundle_id(),
         provider.provider_manifest_id, provider.provider_manifest_revision});
    ASSERT_TRUE(manifest);
    const core::RuntimeEpoch station_epoch("geometric.actual.station.driver");
    auto driver = take(host_detail::IoProviderDriverRecord::Create(
        {domain.control_domain_id, domain.control_domain_revision,
         core::ResolvedProviderDomainScopeDTO{provider, station_epoch, {}}},
        {domain.control_domain_id, domain.control_domain_revision,
         provider.provider_instance_id, provider.provider_manifest_id,
         provider.provider_manifest_revision, provider.provider_runtime_unit_id,
         station_epoch, provider.lifecycle_plan_catalog_digest},
        manifest->value(), runtime->clock));
    auto drivers = std::make_shared<const host_detail::IoProviderDriverGroup>(
        host_detail::IoProviderDriverGroup{driver});

    const core::ProjectionRevisionDTO product_projection{
        materialized.bundle->retained_bundle_id(), graph.graph_revision,
        initial_scene.shared()->revision};
    constexpr std::uint64_t kPublicationGeneration = 1U;
    // Use the maintained split ownership: the mounted tool has an
    // independent scalar owner and channel.
    auto tool_channel = std::make_shared<RetainedObservedStateChannel>(
        *gripper_binding, state_projector, selected_core_test_state_config(*gripper_binding));
    ASSERT_TRUE(tool_channel->initialize_from_projection(runtime->clock->now()).applied());
    auto tool_backend = std::make_shared<UnusedSelectedGripperBackend>(*gripper_binding, tool_channel);
    auto tool_runtime = std::make_shared<RetainedGripperRuntime>(
        RetainedGripperRuntimeInput{*gripper_binding, tool_backend, runtime->clock,
                                         tool_channel, tool_backend.get(), std::nullopt,
                                         false, {}, runtime->scheduler, std::nullopt});

    deployment::FilesystemCatalogArtifactStore artifacts(package_root);
    const auto direct = deployment::compile_direct_control_program_binding_inventory(
        *materialized.bundle, model_map, artifacts);
    ASSERT_EQ(direct.motion.size(), 1U);
    const auto &robot_target = require_fixture_one(
        direct.motion.front().binding->value().target_bindings,
        [&](const auto &target) {
          return target.target.component_id == component_id &&
                 target.target.command_target_id == arm_target_id;
        }, "actual direct motion TCP inventory");
    ASSERT_TRUE(robot_target.robot_tcps);
    auto handle = RetainedRos2ControlRuntimeHandle::Create();
    std::vector<TcpFrameAssociation> tcp_associations;
    for (const auto &row : deployment::direct_control_motion_tcps(
             *direct.motion.front().binding, direct, *materialized.bundle, model_map)) {
      if (!row.mounted_here) continue;
      for (const auto &association : row.frame_associations)
        tcp_associations.push_back({{association.target, association.frame}, association.contact_body_role_ids});
    }
    handle->InstallActiveTcp(component_id, *robot_target.robot_tcps, std::move(tcp_associations), false,
                             direct.motion.front().binding->program_binding_id());
    const auto gripper_tcp = require_fixture_one(
        *robot_target.robot_tcps,
        [&](const auto &row) {
          return row.entry.target.component_id == core::ControllableComponentId("lite_gripper") &&
                 row.entry.target.command_target_id == gripper_target_id;
        }, "mounted gripper TCP");
    ASSERT_TRUE(handle->SetActiveTcp(gripper_tcp.entry,
                                     core::ActiveTcpChangeSource::kRobotControl).ok());

    auto composition = std::make_unique<host_detail::Composition>(
        component_id, materialized.bundle, nullptr, nullptr, direct.motion.front().binding, nullptr,
        runtime->motion_binding, std::nullopt, std::nullopt,
        deployment::CanonicalValue(deployment::CanonicalValue::Object{}),
        deployment::CanonicalValue(deployment::CanonicalValue::Object{}),
        nullptr, runtime, product_projection,
        core::ActiveBundlePublicationGeneration(kPublicationGeneration),
        std::nullopt, std::nullopt);
    composition->cell_runtime = stable_cell.get();
    composition->ros2_control_runtime_handle = handle;
    composition->target_resolver =
        std::make_shared<ProductBackedRuntimeParticipantResolver>(
            package_root, materialized.bundle, model_map,
            std::vector<core::RuntimeParticipantBinding>{runtime->motion_binding, *gripper_binding},
            std::vector<core::ProgramBindingId>{});
    composition->direct_control_io_program_bindings = direct.io;
    auto tool_view = std::make_unique<host_detail::Composition>(
        core::ControllableComponentId("lite_gripper"), materialized.bundle,
        nullptr, nullptr, nullptr, nullptr, std::nullopt, *gripper_binding, std::nullopt,
        deployment::CanonicalValue(deployment::CanonicalValue::Object{}),
        deployment::CanonicalValue(deployment::CanonicalValue::Object{}), nullptr, nullptr,
        product_projection, core::ActiveBundlePublicationGeneration(kPublicationGeneration),
        std::nullopt, std::nullopt);
    tool_view->cell_runtime = stable_cell.get();
    tool_view->gripper_runtime = tool_runtime;
    composition->participant_compositions.push_back(std::move(tool_view));
    auto station_view = std::make_unique<host_detail::Composition>(
        station, materialized.bundle, nullptr, nullptr, nullptr, nullptr,
        std::nullopt, std::nullopt, std::nullopt,
        deployment::CanonicalValue(deployment::CanonicalValue::Object{}),
        deployment::CanonicalValue(deployment::CanonicalValue::Object{}),
        nullptr, nullptr, product_projection,
        core::ActiveBundlePublicationGeneration(kPublicationGeneration),
        std::nullopt, std::nullopt);
    station_view->cell_runtime = stable_cell.get();
    station_view->io_provider_drivers = drivers;
    station_view->component_runtime_pins =
        std::make_shared<const host_detail::ComponentRuntimePins>(
            host_detail::ComponentRuntimePins{nullptr, nullptr, drivers});
    composition->participant_compositions.push_back(std::move(station_view));

    // This fixture invokes the lower-level I/O installer directly. Supply
    // its cell sources from the actual arm and split-tool channels; the host
    // wrapper normally obtains the same sources from its cell collector.
    const auto add_cell_source = [&](const auto &channel) {
      const auto *publication = channel->addressed_publication();
      composition->cell_frame_state_sources.push_back({
          {channel->query_context(), channel->source_kind(),
           std::shared_ptr<const core::IObservedStateProvider>(channel, publication),
           RetainedSceneFrameCoordinateAuthority::kRequiredPublication},
          std::shared_ptr<const core::ObservedRobotStatePublication>(
              channel, &publication->numeric_publication())});
    };
    add_cell_source(runtime->motion_state_channel);
    // A missing model coordinate is an installation error, not a synthetic
    // neutral value or a runtime-unavailable sample.
    const auto arm_names = runtime->motion_state_channel->addressed_publication()
                               ->numeric_publication().canonical_joint_names();
    ASSERT_FALSE(arm_names.empty());
    const auto missing_source = host_detail::PrepareCompositionIoProviderResources(
        *composition, *stable_cell, {}, {});
    ASSERT_FALSE(missing_source.ok());
    EXPECT_EQ(missing_source.error().code, "io_provider_installation_failed");
    const auto *problem =
        core::DetailsOf<link::ErrorDetailsValidationProblemT>(
            missing_source.error());
    ASSERT_NE(problem, nullptr);
    ASSERT_NE(problem->problem, nullptr);
    EXPECT_EQ(problem->problem->path,
              "geometric_contact.lite6_robot.observed_state_source");
    // The arm's source is present but does not cover the tool's joints.
    EXPECT_EQ(problem->problem->problem, core::ProblemKind::incomplete);
    EXPECT_EQ(composition->io_signal_runtime, nullptr);
    add_cell_source(tool_channel);

    const auto prepared = host_detail::PrepareCompositionIoProviderResources(
        *composition, *stable_cell, {}, {});
    ASSERT_TRUE(prepared.ok()) << core::ErrorJson(prepared.error());
    ASSERT_NE(composition->io_signal_runtime, nullptr);
    const auto &installations =
        composition->io_signal_runtime->driver_input_installations();
    ASSERT_EQ(installations.size(), 1U);
    ASSERT_EQ(installations.begin()->second.size(), 1U);
    const auto &geometric =
        installations.begin()->second.front().geometric_contact;
    ASSERT_TRUE(geometric);
    const auto no_tcp = composition->target_resolver->ActiveTcpContactBodies(
        runtime->motion_binding, std::nullopt);
    ASSERT_FALSE(no_tcp.ok());
    EXPECT_EQ(no_tcp.error().code, "io_source_unavailable");
    EXPECT_TRUE(core::HasReason(no_tcp.error(), core::ErrorReason::active_tcp_unavailable));
    const auto tool_bodies = geometric->read_contact_bodies();
    ASSERT_TRUE(tool_bodies.ok()) << core::ErrorJson(tool_bodies.error());
    ASSERT_FALSE(tool_bodies.value().empty());
    EXPECT_TRUE(std::all_of(tool_bodies.value().begin(), tool_bodies.value().end(),
                            [](const auto &body) { return body.find("lite_gripper") != std::string::npos; }));
    ASSERT_EQ(geometric->observed_states.size(), 2U);
    const auto *arm_publication =
        &runtime->motion_state_channel->addressed_publication()->numeric_publication();
    const auto *tool_publication =
        &tool_runtime->state_channel()->addressed_publication()->numeric_publication();
    EXPECT_TRUE(std::any_of(geometric->observed_states.begin(), geometric->observed_states.end(),
                            [&](const auto &row) { return row.get() == arm_publication; }));
    EXPECT_TRUE(std::any_of(geometric->observed_states.begin(), geometric->observed_states.end(),
                            [&](const auto &row) { return row.get() == tool_publication; }));
    const auto query =
        std::dynamic_pointer_cast<collision::ManyForgeCollisionEngine>(
            geometric->collision_engine);
    ASSERT_NE(query, nullptr);
    EXPECT_TRUE(query->runtime_query_covers_full_configuration());

    composition->io_signal_runtime->Start();
    composition->io_signal_service = composition->io_signal_runtime->service();
    // The generic driver is the I/O component's adapter.
    const auto step = [&](const core::ComponentAction action) {
      const auto outcome = driver->Run(action, {});
      ASSERT_EQ(outcome.outcome, core::ActionOutcome::kSucceeded)
          << (outcome.error ? outcome.error->code : std::string("missing result"));
    };
    const core::IoSignalId signal_id{station, "probe_contact"};
    EXPECT_EQ(take(composition->io_signal_service->ReadSignal(signal_id))
                  .availability,
              core::IoSignalAvailability::kMissing);
    step(core::ComponentAction::kPrepare);
    step(core::ComponentAction::kEnable);
    ASSERT_TRUE(composition->io_signal_runtime->DrainPending().ok());
    const auto contact =
        take(composition->io_signal_service->ReadSignal(signal_id));
    ASSERT_EQ(contact.availability, core::IoSignalAvailability::kFresh);
    ASSERT_TRUE(contact.latest_sample);
    // Compare the contained level; bool conversion only tests optional presence.
    EXPECT_EQ(contact.latest_sample->publication.value,
              std::optional<bool>(true));
    const auto prepared_world = geometric->collision_publisher
                                    ->published_runtime_collision_query_bundle();
    ASSERT_TRUE(prepared_world);
    ASSERT_TRUE(prepared_world->world);
    for (const auto &body : tool_bodies.value())
      EXPECT_EQ(geometric->body_static_wrt_group(*prepared_world->world, body),
                std::optional<bool>(false));
    // Keep the provider enabled while changing the live robot-owned TCP.
    // This maintained Lite6 flange declares no contact bodies, so it must
    // publish unavailable instead of retaining the gripper's true level.
    const auto robot_tcp = require_fixture_one(
        *robot_target.robot_tcps,
        [&](const auto &row) {
          return row.entry.target.component_id == component_id &&
                 row.entry.frame.frame_id == core::FrameRoleId("flange");
        }, "robot flange TCP");
    ASSERT_TRUE(robot_tcp.contact_body_role_ids.empty());
    ASSERT_TRUE(handle->SetActiveTcp(robot_tcp.entry,
                                     core::ActiveTcpChangeSource::kRobotControl).ok());
    const auto robot_bodies = geometric->read_contact_bodies();
    ASSERT_TRUE(robot_bodies.ok()) << core::ErrorJson(robot_bodies.error());
    EXPECT_TRUE(robot_bodies.value().empty());
    bool saw_unavailable = false;
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
         !saw_unavailable && std::chrono::steady_clock::now() < deadline;) {
      ASSERT_TRUE(composition->io_signal_runtime->DrainPending().ok());
      const auto current = take(composition->io_signal_service->ReadSignal(signal_id));
      if (current.latest_sample &&
          current.availability == core::IoSignalAvailability::kUnavailable) {
        EXPECT_FALSE(current.latest_sample->publication.value.has_value());
        ASSERT_TRUE(current.latest_sample->publication.error);
        EXPECT_EQ(current.latest_sample->publication.error->code, "io_source_unavailable");
        EXPECT_TRUE(core::HasReason(*current.latest_sample->publication.error,
                                   core::ErrorReason::active_tcp_contact_bodies_unavailable));
        saw_unavailable = true;
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    ASSERT_TRUE(saw_unavailable);
    ASSERT_TRUE(handle->SetActiveTcp(gripper_tcp.entry,
                                     core::ActiveTcpChangeSource::kRobotControl).ok());

    const auto initial_bundle =
        geometric->collision_publisher
            ->published_runtime_collision_query_bundle();
    ASSERT_NE(initial_bundle, nullptr);
    ASSERT_NE(initial_bundle->world, nullptr);
    const auto target_body_id = core::make_scene_collision_body_id(
        core::SceneResourceId("geometric_target"), 0U);
    const auto &initial_target = require_fixture_one(
        initial_bundle->world->bodies,
        [&](const auto &body) { return body.body_id == target_body_id; },
        "initial geometric target collision body");
    EXPECT_DOUBLE_EQ(initial_target.pose.position_m.x_m, 0.0);
    const auto initial_world_revision = initial_bundle->world->revision;
    const auto initial_prepared_scene = query->internal_prepared_scene_identity();
    ASSERT_NE(initial_prepared_scene, nullptr);
    const auto initial_scene_build_count =
        query->internal_prepared_scene_build_count();
    const auto initial_source_sequence =
        contact.latest_sample->publication.source_sequence;

    step(core::ComponentAction::kDisable);
    auto separated_scene = *projection->logical_snapshot();
    ASSERT_EQ(separated_scene.objects.size(), 1U);
    const auto prior_revision = product_projection;
    separated_scene.objects.front().placement =
        core::CellFixedSceneObjectPlacementDTO{
            graph.cell_id, {{100.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}}};
    ++separated_scene.transaction_sequence;
    ++separated_scene.topology_epoch;
    ++separated_scene.revision.revision_id;
    separated_scene.revision.content_hash =
        core::logical_scene_identity::ComputeLogicalSceneContentHash(
            separated_scene);
    const core::ProjectionRevisionDTO separated_revision{
        materialized.bundle->retained_bundle_id(), graph.graph_revision,
        separated_scene.revision};
    const core::SceneTransactionDTO separation{
        core::TestRequestKey("geometric-separate-target"),
        {},
        separated_scene.transaction_sequence,
        prior_revision,
        separated_revision,
        core::ContentDigest(std::string(kZeroDigest)),
        core::ResolvedUpsertSceneObjectDTO{separated_scene.objects.front()},
        core::ContentDigest(std::string(kZeroDigest))};
    const auto moved = projection->ApplyTransaction(separation);
    ASSERT_EQ(moved.result, core::ProjectionCommitResultStateDTO::kCommitted);
    ASSERT_NE(projection->logical_snapshot(), nullptr);
    EXPECT_EQ(projection->logical_snapshot()->revision, separated_scene.revision);
    const auto &logical_target = require_fixture_one(
        projection->logical_snapshot()->objects,
        [&](const auto &object) {
          return object.scene_resource_id ==
                 core::SceneResourceId("geometric_target");
        },
        "moved logical geometric target");
    const auto *logical_fixed =
        std::get_if<core::CellFixedSceneObjectPlacementDTO>(
            &logical_target.placement);
    ASSERT_NE(logical_fixed, nullptr);
    EXPECT_DOUBLE_EQ(logical_fixed->pose_in_cell.position_m.x_m, 100.0);
    // Runtime reads keep the previous world until the off-thread build of
    // the changed scene lands.
    auto separated_bundle =
        geometric->collision_publisher
            ->published_runtime_collision_query_bundle();
    for (const auto deadline =
             std::chrono::steady_clock::now() + std::chrono::seconds(10);
         separated_bundle == initial_bundle &&
         std::chrono::steady_clock::now() < deadline;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      separated_bundle = geometric->collision_publisher
                             ->published_runtime_collision_query_bundle();
    }
    ASSERT_NE(separated_bundle, nullptr);
    ASSERT_NE(separated_bundle->world, nullptr);
    EXPECT_NE(separated_bundle, initial_bundle);
    EXPECT_GT(separated_bundle->world->revision.revision_id,
              initial_world_revision.revision_id);
    EXPECT_NE(separated_bundle->world->revision.content_hash,
              initial_world_revision.content_hash);
    const auto &separated_target = require_fixture_one(
        separated_bundle->world->bodies,
        [&](const auto &body) { return body.body_id == target_body_id; },
        "moved geometric target collision body");
    EXPECT_DOUBLE_EQ(separated_target.pose.position_m.x_m, 100.0);
    step(core::ComponentAction::kPrepare);
    step(core::ComponentAction::kEnable);
    ASSERT_TRUE(composition->io_signal_runtime->DrainPending().ok());
    const auto separated =
        take(composition->io_signal_service->ReadSignal(signal_id));
    ASSERT_EQ(separated.availability, core::IoSignalAvailability::kFresh);
    ASSERT_TRUE(separated.latest_sample);
    EXPECT_GT(separated.latest_sample->publication.source_sequence,
              initial_source_sequence);
    EXPECT_NE(query->internal_prepared_scene_identity(),
              initial_prepared_scene);
    EXPECT_GT(query->internal_prepared_scene_build_count(),
              initial_scene_build_count);
    EXPECT_EQ(separated.latest_sample->publication.value,
              std::optional<bool>(false));
    composition->io_signal_runtime->Shutdown();
    driver->Shutdown();
    return;
  }

#endif
  if (check == Lite6MotionCheck::kExecutionPortParticipant) {
    ASSERT_NE(runtime, nullptr);
    ASSERT_NE(port_participant, nullptr);
    EXPECT_EQ(runtime->execution.get(), port_participant);
    std::size_t motion_registrations = 0U;
    for (const auto &registration : runtime->participant_registrations) {
      if (registration.binding.value().command_target_id != arm_target_id) continue;
      ++motion_registrations;
      // The participant Kernel drives it; its Stop stages reach the helper.
      EXPECT_EQ(registration.engine, runtime->participant_engine.get());
      EXPECT_EQ(registration.prepared_motion_engine, runtime->participant_engine.get());
      EXPECT_EQ(registration.stop_execution_port,
                static_cast<core::IControlDomainExecutionPort *>(port_participant));
    }
    EXPECT_GE(motion_registrations, 1U);
    return;
  }

  ASSERT_NE(runtime, nullptr);
  ASSERT_NE(runtime->cell_addressed_kernel, nullptr);
  ASSERT_NE(runtime->participant_engine, nullptr);
  if (moving_budget_check) {
    // The moving takeover budget reaches every motion registration.
    const auto &runtime_rows = std::as_const(runtime->participant_registrations);
    for (const auto *rows : {&runtime_rows, &stable_cell->participant_registrations()}) {
      ASSERT_FALSE(rows->empty());
      for (const auto &row : *rows) {
        const bool motion =
            row.binding.value().capability_id.value() == "execution.trajectory.execute";
        EXPECT_EQ(row.motion_takeover_preparation_budget_s,
                  motion ? std::optional<double>(3.5) : std::nullopt);
      }
    }
    return;
  }
  if (reseal_capability_inventory) {
    ASSERT_EQ(runtime->control_binding_representatives.size(), 2U);
    ASSERT_EQ(runtime->participant_registrations.size(), 2U);
    const auto motion_engine = runtime->participant_engine;
    const auto motion_channel = runtime->motion_state_channel;
    const auto registrations = runtime->participant_registrations;
    const auto secondary = std::find_if(
        registrations.begin(), registrations.end(), [](const auto &row) {
          return row.binding.value().capability_id ==
                 core::CapabilityId("execution.feedback.state_snapshots");
        });
    ASSERT_NE(secondary, registrations.end());
    ASSERT_EQ(secondary->engine, motion_engine.get());
    const auto secondary_index = static_cast<std::size_t>(
        std::distance(registrations.begin(), secondary));
    const core::ConfigurationFenceId fence_id("same-controller.reseal.apply");
    const core::ConfigurationFenceScopeDTO scope{};
    hold_fence(admission_gate, fence_id, scope);
    const auto reseal = [&](auto candidate_registrations) {
      return reseal_retained_execution_host_for_apply(
          *runtime,
          RetainedExecutionHostResealInput{
              arm_binding, {},
              runtime->control_binding_representatives,
              std::move(candidate_registrations), {}, nullptr,
              runtime->reference_resolver, fence_id, scope, admission_gate});
    };

    auto changed_engine = registrations;
    changed_engine[secondary_index].engine = nullptr;
    const auto bad_candidate = reseal(std::move(changed_engine));
    ASSERT_FALSE(bad_candidate.ok());
    EXPECT_TRUE(core::HasReason(bad_candidate.error(), core::ErrorReason::native_product_reseal_registration_identity_changed));
    runtime->participant_registrations.erase(
        runtime->participant_registrations.begin() + secondary_index);
    const auto missing_predecessor = reseal(registrations);
    runtime->participant_registrations = registrations;
    ASSERT_FALSE(missing_predecessor.ok());
    EXPECT_TRUE(core::HasReason(missing_predecessor.error(), core::ErrorReason::native_product_reseal_registration_identity_changed));

    const auto accepted = reseal(registrations);
    ASSERT_TRUE(accepted.ok()) << core::ErrorJson(accepted.error());
    EXPECT_EQ(runtime->participant_engine, motion_engine);
    EXPECT_EQ(runtime->motion_state_channel, motion_channel);
    EXPECT_EQ(runtime->motion_binding.value(), arm_binding.value());
    ASSERT_EQ(runtime->participant_registrations.size(), registrations.size());
    for (std::size_t index = 0U; index < registrations.size(); ++index) {
      const auto &current = runtime->participant_registrations[index];
      EXPECT_EQ(current.binding.value(), registrations[index].binding.value());
      EXPECT_EQ(current.engine, registrations[index].engine);
      EXPECT_EQ(current.stop_execution_port,
                registrations[index].stop_execution_port);
    }

    // The same Apply replaces the tool on another robot's flange (same
    // component id, another profile): this retained robot's bindings change
    // only in their Program-wide references, which list every tool's TCPs.
    // The re-seal keeps this controller and adopts the candidate bindings.
    const auto with_peer_tool = [](const core::RuntimeParticipantBinding &binding) {
      auto value = binding.value();
      value.program_frame_bindings.push_back(core::ProgramFrameBindingDTO{
          {core::ControllableComponentId("peer.tool"), core::FrameRoleId("tcp")},
          core::ModelInstanceId("peer.tool.generated"),
          core::ModelRevision("peer.tool.generated.revision"), "peer_tool/tcp"});
      auto sealed = core::verify_runtime_participant_binding(std::move(value));
      if (!sealed.ok()) throw std::logic_error(core::ErrorJson(sealed.error()));
      return std::move(sealed.value());
    };
    const auto peer_arm = with_peer_tool(arm_binding);
    std::vector<core::RuntimeParticipantBinding> peer_representatives;
    for (const auto &row : runtime->control_binding_representatives)
      peer_representatives.push_back(with_peer_tool(row));
    auto peer_registrations = registrations;
    for (auto &row : peer_registrations) row.binding = with_peer_tool(row.binding);
    const auto peer_tool_replaced = reseal_retained_execution_host_for_apply(
        *runtime,
        RetainedExecutionHostResealInput{
            peer_arm, {}, std::move(peer_representatives),
            std::move(peer_registrations), {}, nullptr,
            runtime->reference_resolver, fence_id, scope, admission_gate});
    ASSERT_TRUE(peer_tool_replaced.ok()) << core::ErrorJson(peer_tool_replaced.error());
    EXPECT_EQ(runtime->participant_engine, motion_engine);
    EXPECT_EQ(runtime->motion_state_channel, motion_channel);
    EXPECT_EQ(runtime->motion_binding.value(), peer_arm.value());
    return;
  }
  const auto motion_registration = std::find_if(
      runtime->participant_registrations.begin(),
      runtime->participant_registrations.end(), [](const auto &registration) {
        return registration.binding.value().command_target_id ==
               core::CommandTargetId(
                   std::string(deployment::test::kLite6ArmTargetId));
      });
  ASSERT_NE(motion_registration, runtime->participant_registrations.end());
  if (authored_fault_check) {
    auto expected_fault = authored_fault;
    expected_fault.per_joint_max_deceleration = expected_arm_fault_limits;
    if (check == Lite6MotionCheck::kDeploymentFaultStopProfileWithExtraJoints ||
        check == Lite6MotionCheck::kDeploymentFaultStopProfileWithOnlyExtraSettleOverrides ||
        check == Lite6MotionCheck::kDeploymentFaultStopProfileWithSparseSettleOverrides) {
      expected_fault.per_joint_max_jerk.clear();
      for (const auto &resource : arm_binding.value().resources)
        expected_fault.per_joint_max_jerk.emplace(*resource.source_joint_name,
                                                 core::AngularJerkDTO{11.0});
      if (check == Lite6MotionCheck::kDeploymentFaultStopProfileWithExtraJoints) {
        expected_fault.per_joint_settle_velocity_threshold.emplace();
        expected_fault.per_joint_settle_velocity_threshold->clear();
        for (const auto &resource : arm_binding.value().resources)
          expected_fault.per_joint_settle_velocity_threshold->emplace(
              *resource.source_joint_name, core::AngularVelocityDTO{0.005});
      } else if (check == Lite6MotionCheck::kDeploymentFaultStopProfileWithSparseSettleOverrides) {
        expected_fault.per_joint_settle_velocity_threshold.emplace();
        expected_fault.per_joint_settle_velocity_threshold->clear();
        expected_fault.per_joint_settle_velocity_threshold->emplace(
            *arm_binding.value().resources.front().source_joint_name,
            core::AngularVelocityDTO{0.005});
      } else {
        expected_fault.per_joint_settle_velocity_threshold.reset();
      }
      ASSERT_EQ(authored_fault.per_joint_max_deceleration.size(), 12U);
      ASSERT_EQ(authored_fault.per_joint_max_jerk.size(), 12U);
    }
    expected_fault.deceleration_time_s = core::kDefaultDecelerationTimeS;
    EXPECT_TRUE(runtime->motion_fault_stop_profile_from_deployment);
    EXPECT_EQ(runtime->motion_fault_stop_profile,
              std::optional<core::MotionInterruptStopProfileDTO>(expected_fault));
    EXPECT_EQ(motion_registration->default_fault_stop_profile,
              std::optional<core::MotionInterruptStopProfileDTO>(expected_fault));
    EXPECT_EQ(authored_fault, original_authored_fault);
    ASSERT_NE(port_participant, nullptr); // Missing limits did not add an Apply-time refusal.
    ASSERT_TRUE(motion_registration->default_operator_stop_profile);
    ASSERT_TRUE(motion_registration->stop_readiness);
    const auto &nominal = motion_registration->stop_readiness->value()
                              .resolved_stop_base_plan.escalation_stages.front();
    ASSERT_TRUE(nominal.default_contract_parameters);
    const auto decoded_operator = core::map_motion_controlled_stop_contract_parameters_to_profile(
        *nominal.default_contract_parameters, arm_binding.value().resources, "operator_soft_on_path");
    ASSERT_TRUE(decoded_operator.ok()) << core::ErrorJson(decoded_operator.error());
    const auto expected_operator =
        core::resolve_motion_interrupt_stop_jerk_limits(decoded_operator.value());
    ASSERT_TRUE(expected_operator.ok()) << core::ErrorJson(expected_operator.error());
    EXPECT_EQ(*motion_registration->default_operator_stop_profile, expected_operator.value());
    EXPECT_NE(motion_registration->default_operator_stop_profile->per_joint_max_deceleration,
              motion_registration->default_fault_stop_profile->per_joint_max_deceleration);
    const core::PreparedParticipantStopPlanContextDTO context{
        core::OperationNumber(1002U), core::OperationRevision(1U),
        core::OperationParticipantId{core::OperationNumber(903U), 1U},
        core::ProgramRevision(std::string(kZeroDigest)),
        core::ProgramBindingId(std::string(kZeroDigest)), core::ProgramRunNumber(137U),
        motion_registration->default_fault_stop_profile,
        core::ParticipantStopProfilePurposeDTO::kFault, std::nullopt,
        motion_registration->stop_node_category};
    const auto plan = core::MakePreparedParticipantStopPlan(
        motion_registration->stop_readiness->value().resolved_stop_base_plan, context,
        arm_binding.value().resources, motion_registration->retained_default_stop_limits);
    const bool missing =
        check == Lite6MotionCheck::kDeploymentFaultStopProfileMissingArmJoint ||
        check == Lite6MotionCheck::kDeploymentFaultStopProfileWithoutArmJoints;
    if (missing) {
      ASSERT_FALSE(plan.ok());
      // The plan refusal carries the mapper's error as its typed cause (C18):
      // a missing arm joint fails coverage; a profile without arm joints
      // fails the profile's own field check first.
      ASSERT_TRUE(plan.error().cause);
      EXPECT_TRUE(core::HasReason(
          core::ErrorOf(*plan.error().cause),
          check == Lite6MotionCheck::kDeploymentFaultStopProfileMissingArmJoint
              ? core::ErrorReason::motion_interrupt_stop_deceleration_coverage_mismatch
              : core::ErrorReason::motion_interrupt_stop_profile_invalid));
    } else {
      ASSERT_TRUE(plan.ok()) << core::ErrorJson(plan.error());
      EXPECT_EQ(plan.value()->participant_stop_profile,
                motion_registration->default_fault_stop_profile);
      ASSERT_TRUE(plan.value()->stage_commands.front().validated_contract_parameters);
      const auto decoded = core::map_motion_controlled_stop_contract_parameters_to_profile(
          *plan.value()->stage_commands.front().validated_contract_parameters,
          arm_binding.value().resources, "observed_fault_profile");
      ASSERT_TRUE(decoded.ok()) << core::ErrorJson(decoded.error());
      ASSERT_TRUE(decoded.value().per_joint_settle_velocity_threshold);
      for (const auto &resource : arm_binding.value().resources) {
        const auto retained = std::find_if(
            motion_registration->retained_default_stop_limits.begin(),
            motion_registration->retained_default_stop_limits.end(), [&](const auto &limit) {
              return limit.resource_id == resource.resource_id;
            });
        ASSERT_NE(retained, motion_registration->retained_default_stop_limits.end());
        auto expected_threshold = retained->settle_velocity_threshold;
        if (expected_fault.per_joint_settle_velocity_threshold) {
          const auto override_it = expected_fault.per_joint_settle_velocity_threshold->find(
              *resource.source_joint_name);
          if (override_it != expected_fault.per_joint_settle_velocity_threshold->end())
            expected_threshold = override_it->second;
        }
        EXPECT_EQ(decoded.value().per_joint_settle_velocity_threshold->at(
                      *resource.source_joint_name), expected_threshold);
      }
      ASSERT_EQ(expected_fault.per_joint_max_deceleration.size(), 6U);
      for (const auto &[_, value] : expected_fault.per_joint_max_deceleration)
        EXPECT_EQ(value, core::CoordinateAccelerationDTO{core::AngularAccelerationDTO{7.0}});
    }
    return;
  }
  EXPECT_FALSE(runtime->motion_fault_stop_profile_from_deployment);
  ASSERT_TRUE(motion_registration->participant_policy.has_value());
  ASSERT_TRUE(
      motion_registration->deployment_maximum_tcp_linear_speed_mps.has_value());
  EXPECT_DOUBLE_EQ(
      *motion_registration->deployment_maximum_tcp_linear_speed_mps, 0.15);
  ASSERT_NE(runtime->motion_state_channel, nullptr);
  const auto initial_motion_state =
      runtime->motion_state_channel->current_controlled_state();
  ASSERT_TRUE(initial_motion_state.ok())
      << core::ErrorJson(initial_motion_state.error());
  ASSERT_EQ(initial_motion_state.value().positions.size(), 6U);
  const std::vector<double> expected_initial_motion_positions{0.0, 0.0, 1.57,
                                                              0.0, 0.0, 0.0};
  for (std::size_t index = 0U; index < expected_initial_motion_positions.size();
       ++index) {
    ASSERT_TRUE(std::holds_alternative<core::AngularPositionDTO>(
        initial_motion_state.value().positions[index]));
    EXPECT_DOUBLE_EQ(std::get<core::AngularPositionDTO>(
                         initial_motion_state.value().positions[index])
                         .value_rad,
                     expected_initial_motion_positions[index]);
  }
  auto direct_frame_resolver =
      std::dynamic_pointer_cast<RetainedSceneFrameResolver>(
          runtime->reference_resolver);
  ASSERT_NE(direct_frame_resolver, nullptr);
  const auto installed_frame_resolver = projection->InstallActiveFrameResolver(
      inventory->projection_binding.projection_revision, direct_frame_resolver);
  ASSERT_TRUE(installed_frame_resolver.ok())
      << core::ErrorJson(installed_frame_resolver.error());
  auto foreign_revision = inventory->projection_binding.projection_revision;
  foreign_revision.graph_revision = core::GraphRevision("foreign-graph");
  const auto foreign_frame_resolver = projection->InstallActiveFrameResolver(
      foreign_revision, direct_frame_resolver);
  ASSERT_FALSE(foreign_frame_resolver.ok());
  EXPECT_TRUE(core::HasReason(foreign_frame_resolver.error(), core::ErrorReason::native_projection_active_frame_resolver_invalid));
  admission_gate.BindResourceTable(
      runtime->cell_addressed_kernel->resource_admission_table());
  const auto physical_scope = make_runtime_fence_scope({&runtime->motion_binding});
  EXPECT_EQ(runtime->collision_publisher.get(), projection.get());
  const auto arm_context = runtime->motion_state_channel->query_context();
  EXPECT_TRUE(std::all_of(
      arm_context.coordinate_kinds.begin(), arm_context.coordinate_kinds.end(),
      [](const auto kind) { return kind == core::CoordinateKind::kAngular; }));

  const auto &motion_value = runtime->motion_binding.value();
  const auto joint_names = runtime->kinematic_model->group_joint_names(
      motion_value.command_target_id.value());
  ASSERT_TRUE(joint_names.ok()) << core::ErrorJson(joint_names.error());
  std::vector<std::string> expected_joint_names;
  for (const auto &resource : motion_value.resources) {
    expected_joint_names.push_back(resource.compiled_resource_name);
  }
  EXPECT_EQ(joint_names.value(), expected_joint_names);
  const auto limits = runtime->kinematic_model->joint_limits(
      motion_value.controllable_component_id.value(),
      motion_value.command_target_id.value());
  ASSERT_TRUE(limits.ok()) << core::ErrorJson(limits.error());
  EXPECT_EQ(limits.value().joint_names, joint_names.value());
  ASSERT_EQ(limits.value().position_lower_rad.size(),
            joint_names.value().size());
  ASSERT_EQ(limits.value().position_upper_rad.size(),
            joint_names.value().size());
  ASSERT_EQ(limits.value().velocity_max_rad_s.size(),
            joint_names.value().size());
  EXPECT_TRUE(
      std::all_of(limits.value().velocity_max_rad_s.begin(),
                  limits.value().velocity_max_rad_s.end(),
                  [](double value) { return std::abs(value - 2.14) < 1e-12; }));
  ASSERT_EQ(limits.value().acceleration_max_rad_s2.size(),
            joint_names.value().size());
  EXPECT_TRUE(
      std::all_of(limits.value().acceleration_max_rad_s2.begin(),
                  limits.value().acceleration_max_rad_s2.end(),
                  [](double value) { return std::abs(value - 10.0) < 1e-12; }));
  const auto base_frame = require_fixture_one(
      motion_value.frame_bindings,
      [](const auto &frame) { return frame.reference.frame_id.value() == "base"; },
      "motion base frame");
  const auto tcp_frame = require_fixture_one(
      motion_value.frame_bindings,
      [](const auto &frame) { return frame.reference.frame_id.value() == "tcp"; },
      "motion tcp frame");
  const core::RobotStateDTO zero_arm_state{
      joint_names.value(),
      std::vector<double>(joint_names.value().size(), 0.0),
      {}};
  const auto tcp_pose = runtime->kinematic_model->forward_kinematics(
      core::FkRequestDTO{zero_arm_state, tcp_frame.compiled_frame_name,
                         base_frame.compiled_frame_name});
  ASSERT_TRUE(tcp_pose.ok()) << core::ErrorJson(tcp_pose.error());
  std::vector<core::ResourceId> motion_resources;
  for (const auto &resource : motion_value.resources) {
    motion_resources.push_back(resource.resource_id);
  }
  const core::TrajectoryDTO stationary_trajectory{
      std::move(motion_resources),
      joint_names.value(),
      {core::TrajectoryWaypointDTO{
           0.0, std::vector<double>(joint_names.value().size(), 0.0), {}, {}},
       core::TrajectoryWaypointDTO{
           1.0, std::vector<double>(joint_names.value().size(), 0.0), {}, {}}}};
  core::CollisionCancellationToken cancellation;
  const auto validation = runtime->kinematic_model->validate_non_collision(
      stationary_trajectory, core::ValidationOptionsDTO{0.0, {}, {}, false},
      cancellation);
  ASSERT_TRUE(validation.valid)
      << (validation.error.has_value() ? core::ErrorJson(*validation.error) : "");
  ASSERT_TRUE(validation.trajectory_metrics.has_value());
  EXPECT_DOUBLE_EQ(validation.trajectory_metrics->trajectory_duration_s, 1.0);
  EXPECT_EQ(validation.trajectory_metrics->peak_abs_joint_velocity_rad_s,
            std::vector<double>(joint_names.value().size(), 0.0));
  EXPECT_TRUE(validation.trajectory_metrics->peak_abs_joint_acceleration_rad_s2
                  .empty());
  EXPECT_FALSE(
      validation.trajectory_metrics->peak_tcp_linear_speed_mps.has_value());

  auto measured_trajectory = stationary_trajectory;
  measured_trajectory.waypoints = {
      core::TrajectoryWaypointDTO{
          0.0, std::vector<double>(joint_names.value().size(), 0.0),
          std::vector<double>(joint_names.value().size(), 0.0),
          std::vector<double>(joint_names.value().size(), 0.0)},
      core::TrajectoryWaypointDTO{
          0.5, std::vector<double>(joint_names.value().size(), 0.0),
          std::vector<double>(joint_names.value().size(), 0.0),
          std::vector<double>(joint_names.value().size(), 0.0)},
      core::TrajectoryWaypointDTO{
          1.0, std::vector<double>(joint_names.value().size(), 0.0),
          std::vector<double>(joint_names.value().size(), 0.0),
          std::vector<double>(joint_names.value().size(), 0.0)}};
  measured_trajectory.waypoints[1].positions_rad[0] = 0.01;
  measured_trajectory.waypoints[2].positions_rad[0] = 0.02;
  measured_trajectory.waypoints[1].velocities_rad_s[0] = 0.02;
  measured_trajectory.waypoints[2].velocities_rad_s[0] = 0.02;
  measured_trajectory.waypoints[1].accelerations_rad_s2[0] = 0.03;
  const auto measured_validation =
      runtime->kinematic_model->validate_non_collision(
          measured_trajectory,
          core::ValidationOptionsDTO{0.15, tcp_frame.compiled_frame_name,
                                     base_frame.compiled_frame_name, false},
          cancellation);
  ASSERT_TRUE(measured_validation.valid)
      << (measured_validation.error.has_value()
              ? core::ErrorJson(*measured_validation.error)
              : "");
  ASSERT_TRUE(measured_validation.trajectory_metrics.has_value());
  const auto &measured_metrics = *measured_validation.trajectory_metrics;
  EXPECT_DOUBLE_EQ(measured_metrics.trajectory_duration_s, 1.0);
  ASSERT_EQ(measured_metrics.peak_abs_joint_velocity_rad_s.size(),
            joint_names.value().size());
  EXPECT_NEAR(measured_metrics.peak_abs_joint_velocity_rad_s[0], 0.02, 1.0e-12);
  ASSERT_EQ(measured_metrics.peak_abs_joint_acceleration_rad_s2.size(),
            joint_names.value().size());
  EXPECT_NEAR(measured_metrics.peak_abs_joint_acceleration_rad_s2[0], 0.03,
              1.0e-12);
  ASSERT_TRUE(measured_metrics.peak_tcp_linear_speed_mps.has_value());
  EXPECT_GT(*measured_metrics.peak_tcp_linear_speed_mps, 0.0);
  EXPECT_LE(*measured_metrics.peak_tcp_linear_speed_mps, 0.15);
  EXPECT_EQ(measured_metrics.peak_tcp_linear_speed_frame,
            tcp_frame.compiled_frame_name);
  if (check == Lite6MotionCheck::kMovingValidation) {
    // The limit holds at the active TCP alone. The base link stands in for
    // an active TCP that does not move; the moving TCP link exceeds it.
    const double moving_peak = *measured_metrics.peak_tcp_linear_speed_mps;
    core::ValidationOptionsDTO still_tcp{moving_peak * 0.5,
                                         base_frame.compiled_frame_name,
                                         base_frame.compiled_frame_name, false};
    still_tcp.tcp_frame_role_id = "tcp";
    const auto still = runtime->kinematic_model->validate_non_collision(
        measured_trajectory, still_tcp, cancellation);
    ASSERT_TRUE(still.valid) << (still.error ? core::ErrorJson(*still.error) : "");
    EXPECT_DOUBLE_EQ(*still.trajectory_metrics->peak_tcp_linear_speed_mps, 0.0);
    EXPECT_EQ(still.trajectory_metrics->peak_tcp_linear_speed_frame,
              base_frame.compiled_frame_name);
    auto moving_tcp = still_tcp;
    moving_tcp.tcp_frame = tcp_frame.compiled_frame_name;
    const auto refused = runtime->kinematic_model->validate_non_collision(
        measured_trajectory, moving_tcp, cancellation);
    ASSERT_FALSE(refused.valid);
    ASSERT_TRUE(refused.error);
    EXPECT_TRUE(core::HasReason(
        *refused.error, core::ErrorReason::tcp_linear_speed_limit_exceeded));
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(*refused.error)
                  ->frame,
              tcp_frame.compiled_frame_name);
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(*refused.error)
                  ->frame_role,
              "tcp");
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(*refused.error)
                  ->tcp_frame,
              tcp_frame.compiled_frame_name);
    moving_tcp.max_tcp_linear_speed_mps = moving_peak * 2.0;
    const auto accepted = runtime->kinematic_model->validate_non_collision(
        measured_trajectory, moving_tcp, cancellation);
    ASSERT_TRUE(accepted.valid)
        << (accepted.error ? core::ErrorJson(*accepted.error) : "");
    EXPECT_DOUBLE_EQ(*accepted.trajectory_metrics->peak_tcp_linear_speed_mps,
                     moving_peak);
    EXPECT_EQ(accepted.trajectory_metrics->peak_tcp_linear_speed_frame,
              tcp_frame.compiled_frame_name);

    // The final validator measures endpoint chords even when each waypoint's
    // instantaneous joint velocities are zero. The same trajectory passes
    // after the approved uniform stretch to 0.98 of the TCP limit.
    auto between_samples = measured_trajectory;
    for (auto &waypoint : between_samples.waypoints) {
      std::fill(waypoint.velocities_rad_s.begin(), waypoint.velocities_rad_s.end(), 0.0);
      std::fill(waypoint.accelerations_rad_s2.begin(), waypoint.accelerations_rad_s2.end(), 0.0);
    }
    auto chord_limit = moving_tcp;
    chord_limit.max_tcp_linear_speed_mps = moving_peak * 0.5;
    const auto too_fast = runtime->kinematic_model->validate_non_collision(
        between_samples, chord_limit, cancellation);
    ASSERT_FALSE(too_fast.valid);
    ASSERT_TRUE(too_fast.error);
    EXPECT_TRUE(core::HasReason(
        *too_fast.error, core::ErrorReason::tcp_linear_speed_limit_exceeded));
    for (auto &waypoint : between_samples.waypoints)
      waypoint.time_from_start_s *= 2.0 / 0.98;
    const auto stretched = runtime->kinematic_model->validate_non_collision(
        between_samples, chord_limit, cancellation);
    ASSERT_TRUE(stretched.valid) << (stretched.error ? core::ErrorJson(*stretched.error) : "");
    ASSERT_TRUE(stretched.trajectory_metrics);
    ASSERT_TRUE(stretched.trajectory_metrics->peak_tcp_linear_speed_mps);
    EXPECT_NEAR(*stretched.trajectory_metrics->peak_tcp_linear_speed_mps,
                chord_limit.max_tcp_linear_speed_mps * 0.98, 1e-9);
  }
  if (check == Lite6MotionCheck::kMovingValidation) {
    core::ValidationOptionsDTO moving_options{
        1.0, tcp_frame.compiled_frame_name, base_frame.compiled_frame_name,
        false};
    moving_options.retained_prefix =
        core::RetainedTrajectoryPrefixValidationOptionsDTO{
            0.5, 1.0, tcp_frame.compiled_frame_name,
            base_frame.compiled_frame_name};
    const auto validate = [&](const core::TrajectoryDTO &trajectory,
                              const core::ValidationOptionsDTO &options) {
      return runtime->kinematic_model->validate_non_collision(
          trajectory, options, cancellation);
    };
    auto seam_trajectory = measured_trajectory;
    for (auto &point : seam_trajectory.waypoints) {
      std::fill(point.velocities_rad_s.begin(), point.velocities_rad_s.end(),
                0.0);
      std::fill(point.accelerations_rad_s2.begin(),
                point.accelerations_rad_s2.end(), 0.0);
    }
    seam_trajectory.waypoints[1].positions_rad[0] = 0.0;
    const auto ordinary = validate(
        seam_trajectory,
        core::ValidationOptionsDTO{1.0, tcp_frame.compiled_frame_name,
                                   base_frame.compiled_frame_name, false});
    const auto moving = validate(seam_trajectory, moving_options);
    ASSERT_TRUE(ordinary.valid && moving.valid);
    EXPECT_FALSE(ordinary.moving_replacement);
    EXPECT_EQ(*moving.trajectory_metrics, ordinary.trajectory_metrics);
    ASSERT_TRUE(moving.moving_replacement);
    const auto &prefix = moving.moving_replacement->unchanged_prefix;
    const auto &future = moving.moving_replacement->changed_future;
    EXPECT_DOUBLE_EQ(prefix.trajectory_duration_s, 0.5);
    EXPECT_DOUBLE_EQ(future.trajectory_duration_s, 0.5);
    ASSERT_TRUE(prefix.peak_tcp_linear_speed_mps &&
                future.peak_tcp_linear_speed_mps);
    EXPECT_DOUBLE_EQ(*moving.trajectory_metrics->peak_tcp_linear_speed_mps,
                     std::max(*prefix.peak_tcp_linear_speed_mps,
                              *future.peak_tcp_linear_speed_mps));
    ASSERT_EQ(prefix.peak_abs_joint_acceleration_rad_s2.size(),
              joint_names.value().size());
    ASSERT_EQ(future.peak_abs_joint_acceleration_rad_s2.size(),
              joint_names.value().size());
    EXPECT_DOUBLE_EQ(prefix.peak_abs_joint_acceleration_rad_s2[0], 0.0);
    EXPECT_NEAR(future.peak_abs_joint_acceleration_rad_s2[0], 0.08, 1e-12);
    for (std::size_t joint = 0; joint < joint_names.value().size(); ++joint) {
      EXPECT_DOUBLE_EQ(
          moving.trajectory_metrics->peak_abs_joint_velocity_rad_s[joint],
          std::max(prefix.peak_abs_joint_velocity_rad_s[joint],
                   future.peak_abs_joint_velocity_rad_s[joint]));
      EXPECT_DOUBLE_EQ(
          moving.trajectory_metrics->peak_abs_joint_acceleration_rad_s2[joint],
          std::max(prefix.peak_abs_joint_acceleration_rad_s2[joint],
                   future.peak_abs_joint_acceleration_rad_s2[joint]));
    }
    const auto shared_knot = validate(measured_trajectory, moving_options);
    ASSERT_TRUE(shared_knot.valid && shared_knot.moving_replacement);
    EXPECT_NEAR(shared_knot.moving_replacement->unchanged_prefix
                    .peak_abs_joint_acceleration_rad_s2[0],
                0.03, 1e-12);
    EXPECT_NEAR(shared_knot.moving_replacement->changed_future
                    .peak_abs_joint_acceleration_rad_s2[0],
                0.03, 1e-12);

    auto fast_prefix = seam_trajectory;
    fast_prefix.waypoints[1].positions_rad[0] = 0.01;
    fast_prefix.waypoints[2].positions_rad[0] = 0.01;
    auto slower_future_options = moving_options;
    slower_future_options.max_tcp_linear_speed_mps =
        *measured_metrics.peak_tcp_linear_speed_mps * 0.1;
    const auto slower_future = validate(fast_prefix, slower_future_options);
    ASSERT_TRUE(slower_future.valid && slower_future.moving_replacement);
    EXPECT_GT(*slower_future.moving_replacement->unchanged_prefix
                   .peak_tcp_linear_speed_mps,
              slower_future_options.max_tcp_linear_speed_mps);
    EXPECT_DOUBLE_EQ(*slower_future.moving_replacement->changed_future
                          .peak_tcp_linear_speed_mps,
                     0.0);
    auto source_too_slow = slower_future_options;
    source_too_slow.retained_prefix->max_tcp_linear_speed_mps = 1e-6;
    const auto refused_source = validate(fast_prefix, source_too_slow);
    ASSERT_FALSE(refused_source.valid);
    ASSERT_TRUE(refused_source.error);
    EXPECT_TRUE(core::HasReason(
        *refused_source.error,
        core::ErrorReason::tcp_linear_speed_limit_exceeded));
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(
                  *refused_source.error)
                  ->tcp_frame,
              tcp_frame.compiled_frame_name);
    // The retained prefix keeps the source's own TCP: a still future TCP
    // passes a tiny limit; the moving one is refused, named with its role.
    auto future_tcp = moving_options;
    future_tcp.tcp_frame = base_frame.compiled_frame_name;
    future_tcp.tcp_frame_role_id = "tcp";
    future_tcp.max_tcp_linear_speed_mps = 1e-6;
    const auto still_future = validate(seam_trajectory, future_tcp);
    ASSERT_TRUE(still_future.valid && still_future.moving_replacement)
        << (still_future.error ? core::ErrorJson(*still_future.error) : "");
    future_tcp.tcp_frame = tcp_frame.compiled_frame_name;
    const auto refused_moving_future = validate(seam_trajectory, future_tcp);
    ASSERT_FALSE(refused_moving_future.valid);
    ASSERT_TRUE(refused_moving_future.error);
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(
                  *refused_moving_future.error)
                  ->frame_role,
              "tcp");
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(
                  *refused_moving_future.error)
                  ->frame,
              tcp_frame.compiled_frame_name);
    auto future_too_slow = moving_options;
    future_too_slow.max_tcp_linear_speed_mps = 1e-6;
    const auto refused_future = validate(seam_trajectory, future_too_slow);
    ASSERT_FALSE(refused_future.valid);
    ASSERT_TRUE(refused_future.error);
    EXPECT_TRUE(core::HasReason(
        *refused_future.error,
        core::ErrorReason::tcp_linear_speed_limit_exceeded));
    EXPECT_EQ(core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(
                  *refused_future.error)
                  ->segment_index,
              1U);

    // The seam must be re-evaluated in the new frame pair, not subtracted
    // from the source's TCP coordinates. A frame relative to itself is fixed.
    auto different_tcp = moving_options;
    different_tcp.tcp_frame = base_frame.compiled_frame_name;
    different_tcp.max_tcp_linear_speed_mps = 1e-6;
    const auto changed_tcp = validate(measured_trajectory, different_tcp);
    ASSERT_TRUE(changed_tcp.valid && changed_tcp.moving_replacement);
    EXPECT_DOUBLE_EQ(*changed_tcp.moving_replacement->changed_future
                          .peak_tcp_linear_speed_mps,
                     0.0);
    auto different_base = moving_options;
    different_base.retained_prefix->base_frame = tcp_frame.compiled_frame_name;
    const auto changed_base = validate(measured_trajectory, different_base);
    ASSERT_TRUE(changed_base.valid && changed_base.moving_replacement);
    EXPECT_NEAR(*changed_base.moving_replacement->unchanged_prefix
                     .peak_tcp_linear_speed_mps,
                0.0, 1e-12);
    EXPECT_GT(*changed_base.moving_replacement->changed_future
                   .peak_tcp_linear_speed_mps,
              0.0);

    auto excessive_seam_acceleration = seam_trajectory;
    excessive_seam_acceleration.waypoints[1].time_from_start_s = 0.1;
    excessive_seam_acceleration.waypoints[2].time_from_start_s = 0.2;
    excessive_seam_acceleration.waypoints[2].positions_rad[0] = 0.19;
    auto short_options = moving_options;
    short_options.retained_prefix->end_time_s = 0.1;
    const auto refused_acceleration =
        validate(excessive_seam_acceleration, short_options);
    ASSERT_FALSE(refused_acceleration.valid);
    ASSERT_TRUE(refused_acceleration.error);
    EXPECT_TRUE(core::HasReason(
        *refused_acceleration.error,
        core::ErrorReason::trajectory_segment_acceleration_limit_exceeded));

    auto missing_boundary = moving_options;
    missing_boundary.retained_prefix->end_time_s = 0.4;
    const auto missing = validate(seam_trajectory, missing_boundary);
    ASSERT_FALSE(missing.valid);
    ASSERT_TRUE(missing.error);
    EXPECT_TRUE(core::HasReason(*missing.error, core::ErrorReason::trajectory_retained_prefix_boundary_missing));
    for (const double boundary :
         {0.0, 1.0, std::numeric_limits<double>::quiet_NaN()}) {
      auto invalid = moving_options;
      invalid.retained_prefix->end_time_s = boundary;
      EXPECT_FALSE(validate(seam_trajectory, invalid).valid);
    }
    auto invalid_cap = moving_options;
    invalid_cap.retained_prefix->max_tcp_linear_speed_mps = 0.0;
    EXPECT_FALSE(validate(seam_trajectory, invalid_cap).valid);
    auto invalid_frames = moving_options;
    invalid_frames.retained_prefix->tcp_frame.clear();
    EXPECT_FALSE(validate(seam_trajectory, invalid_frames).valid);

    // On a blend's corner (cut 0.5, rejoin 0.75) the TCP cap passes from A's
    // to B's: a segment keeps the larger mixed cap of its two ends.
    auto blend_path = seam_trajectory;
    blend_path.waypoints.insert(blend_path.waypoints.begin() + 2,
                                blend_path.waypoints[1]);
    blend_path.waypoints[2].time_from_start_s = 0.75;
    blend_path.waypoints[2].positions_rad[0] = 0.01;
    blend_path.waypoints[3].positions_rad[0] = 0.01;
    auto approach_options = moving_options;
    approach_options.max_tcp_linear_speed_mps = 1e-6;  // B: below the approach
    const auto under_b_cap = validate(blend_path, approach_options);
    ASSERT_FALSE(under_b_cap.valid);
    ASSERT_TRUE(under_b_cap.error);
    EXPECT_TRUE(core::HasReason(
        *under_b_cap.error, core::ErrorReason::tcp_linear_speed_limit_exceeded));
    approach_options.retained_prefix->successor_share = {0.0, 1.0};
    const auto under_a_cap = validate(blend_path, approach_options);
    ASSERT_TRUE(under_a_cap.valid && under_a_cap.moving_replacement)
        << (under_a_cap.error ? core::ErrorJson(*under_a_cap.error) : "");
    EXPECT_GT(*under_a_cap.moving_replacement->changed_future
                   .peak_tcp_linear_speed_mps,
              approach_options.max_tcp_linear_speed_mps);
    EXPECT_DOUBLE_EQ(*under_a_cap.moving_replacement->changed_future
                          .peak_tcp_linear_speed_mps,
                     *under_a_cap.trajectory_metrics->peak_tcp_linear_speed_mps);
    auto approach_too_fast = approach_options;
    approach_too_fast.retained_prefix->max_tcp_linear_speed_mps = 1e-6;
    approach_too_fast.max_tcp_linear_speed_mps = 1.0;
    approach_too_fast.retained_prefix->successor_share = {0.0, 0.0};
    const auto over_a_cap = validate(blend_path, approach_too_fast);
    ASSERT_FALSE(over_a_cap.valid);
    ASSERT_TRUE(over_a_cap.error);
    const auto *over = core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(
        *over_a_cap.error);
    ASSERT_NE(over, nullptr);
    EXPECT_EQ(over->segment_index, 1U);
    EXPECT_DOUBLE_EQ(*over->limit, 1e-6);
    // A share that has already passed to B leaves B's cap.
    auto passed = approach_options;
    passed.retained_prefix->successor_share = {1.0, 1.0};
    EXPECT_FALSE(validate(blend_path, passed).valid);
    // Half way, the mean of the two caps.
    const double corner_speed =
        *under_a_cap.moving_replacement->changed_future.peak_tcp_linear_speed_mps;
    auto mixed = approach_options;
    mixed.max_tcp_linear_speed_mps = 0.2 * corner_speed;
    mixed.retained_prefix->max_tcp_linear_speed_mps = 1.9 * corner_speed;
    mixed.retained_prefix->successor_share = {0.5, 1.0};
    EXPECT_TRUE(validate(blend_path, mixed).valid);
    mixed.retained_prefix->max_tcp_linear_speed_mps = 1.7 * corner_speed;
    const auto over_mixed = validate(blend_path, mixed);
    ASSERT_FALSE(over_mixed.valid);
    ASSERT_TRUE(over_mixed.error);
    EXPECT_NEAR(*core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(*over_mixed.error)->limit,
                0.95 * corner_speed, 1e-12);
    // Past the rejoin B's cap holds.
    auto departure = blend_path;
    departure.waypoints[3].positions_rad[0] = 0.02;
    EXPECT_FALSE(validate(departure, approach_options).valid);
    for (const auto &shares : std::vector<std::vector<double>>{
             {0.0}, {0.0, 1.5}, {0.0, std::numeric_limits<double>::quiet_NaN()},
             std::vector<double>(blend_path.waypoints.size() + 1U, 1.0)}) {
      auto invalid = approach_options;
      invalid.retained_prefix->successor_share = shares;
      EXPECT_FALSE(validate(blend_path, invalid).valid);
    }
    return;
  }
  auto over_speed_trajectory = stationary_trajectory;
  over_speed_trajectory.waypoints.back().time_from_start_s = 0.1;
  over_speed_trajectory.waypoints.back().positions_rad.front() = 1.0;
  const auto over_speed_validation =
      runtime->kinematic_model->validate_non_collision(
          over_speed_trajectory, core::ValidationOptionsDTO{0.0, {}, {}, false},
          cancellation);
  ASSERT_FALSE(over_speed_validation.valid);
  ASSERT_TRUE(over_speed_validation.error.has_value());
  EXPECT_TRUE(core::HasReason(*over_speed_validation.error, core::ErrorReason::trajectory_segment_velocity_limit_exceeded));
  EXPECT_NEAR(*core::DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(
                    *over_speed_validation.error)
                    ->limit,
              2.14, 1e-12);
  const auto expanded =
      runtime->kinematic_model->expand_for_collision(
          stationary_trajectory, zero_arm_state);
  ASSERT_TRUE(expanded.ok()) << core::ErrorJson(expanded.error());
  ASSERT_EQ(expanded.value().waypoints.size(), 2U);
  EXPECT_EQ(expanded.value().waypoints.front().positions_rad.size(),
            expanded.value().joint_names.size());

  // Program work of the run the Kernel holds.
  auto motion = make_motion_operation(
      arm_binding, inventory->projection_binding.projection_revision.scene_revision);
  HoldProgramRun(*runtime->cell_addressed_kernel, arm_binding, *motion.program_run_id);
  motion.participants.front().execution_scope = HeldProgramRunMotionScope();
  const auto motion_accepted = runtime->cell_addressed_kernel->execute(motion);
  ASSERT_FALSE(motion_accepted.ok());
  EXPECT_TRUE(core::HasReason(motion_accepted.error(), core::ErrorReason::runtime_route_publication_required));

  const auto idle = admission_gate.Observe(physical_scope);
  EXPECT_EQ(idle.affected_queued_operation_count, 0U);
  EXPECT_EQ(idle.affected_active_operation_count, 0U);
  EXPECT_EQ(runtime->participant_engine->get_metrics().executions_completed,
            0U);
  if (check == Lite6MotionCheck::kRefreshCellModel)
    check_refreshed_cell_model(*runtime, admission_gate, stage,
                               *materialized.bundle, model_map, retained,
                               arm_binding, tcp_frame.compiled_frame_name);
}

// The retained controller's whole-cell model changes around it: its root is
// moved in the cell and a peer joint is added ahead of it, shifting every one
// of its model coordinates. The controller's own model facts are unchanged.
void check_refreshed_cell_model(
    RetainedExecutionHost &runtime, ManagedKernelAdmissionGate &admission_gate,
    const RetainedPlanningModelStage &stage,
    const deployment::RetainedBundle &bundle,
    const deployment::VerifiedRetainedModelMap &model_map,
    const deployment::VerifiedRetainedPlanningModel &retained,
    const core::RuntimeParticipantBinding &arm_binding,
    const std::string &tcp_frame) {
  const std::string predecessor_urdf(stage.loader_urdf_bytes());
  const std::string srdf(stage.srdf_bytes());
  const auto cell_start = predecessor_urdf.find("<link name=\"mf1_cell_");
  ASSERT_NE(cell_start, std::string::npos);
  const auto cell_name_start = cell_start + std::string("<link name=\"").size();
  const auto cell_link = predecessor_urdf.substr(
      cell_name_start, predecessor_urdf.find('"', cell_name_start) -
                           cell_name_start);
  const auto moved_root = [&](std::string urdf) {
    const auto parent =
        urdf.find("<parent link=\"" + cell_link + "\"/>");
    const auto joint_open = urdf.rfind("<joint ", parent);
    const auto joint_body = urdf.find('>', joint_open) + 1U;
    urdf.insert(joint_body, "<origin xyz=\"0.3 -0.2 0.1\"/>");
    return urdf;
  };
  const auto with_peer = [&](std::string urdf) {
    const auto first_joint = urdf.find("<joint ");
    urdf.insert(first_joint,
                "<link name=\"peer_link\"><collision><geometry><sphere "
                "radius=\"0.05\"/></geometry></collision></link>"
                "<joint name=\"aaa_peer_joint\" type=\"revolute\"><origin "
                "xyz=\"1 0 0\"/><parent link=\"" +
                    cell_link +
                    "\"/><child link=\"peer_link\"/><axis xyz=\"0 0 1\"/>"
                    "<limit lower=\"-1\" upper=\"1\" effort=\"1\" "
                    "velocity=\"1\" acceleration=\"1\"/></joint>");
    return urdf;
  };
  const auto make_candidate =
      [&](const std::string &urdf,
          std::vector<RoboPlanJointLimitInput> limits,
          std::vector<core::RuntimeParticipantBinding> projected,
          std::vector<std::string> mounted_frame_names = {}) {
        auto scene = make_roboplan_scene(RoboPlanSceneInput{
            "retained_lite6_candidate_cell", urdf, srdf, stage.package_paths(),
            std::move(limits)});
        auto scene_mutex = std::make_shared<std::mutex>();
        auto projector = std::make_shared<RetainedKinematicStateProjector>(
            RetainedKinematicStateProjector::create_verified(
                scene, scene_mutex, bundle, model_map, retained,
                std::move(projected), 0));
        return make_retained_motion_model_generation(
            arm_binding, std::move(scene), std::move(scene_mutex),
            std::move(projector), std::move(mounted_frame_names));
      };
  const auto candidate_urdf = with_peer(moved_root(predecessor_urdf));
  // Limits are read from the closure-local retained URDF, edited identically.
  const std::string retained_urdf(retained.urdf_bytes());
  const auto limits_of = [&](const std::string &urdf) {
    return retained_joint_limit_rows(
        urdf, retained.srdf_bytes().empty()
                  ? std::optional<std::string_view>{}
                  : std::optional<std::string_view>{retained.srdf_bytes()});
  };
  const auto candidate_limits =
      limits_of(with_peer(moved_root(retained_urdf)));
  const std::vector<core::RuntimeParticipantBinding> projected{arm_binding};
  const auto candidate =
      make_candidate(candidate_urdf, candidate_limits, projected);

  const auto predecessor = runtime.kinematic_model->current_generation();
  const auto predecessor_projector =
      runtime.motion_state_channel->kinematic_projector();
  ASSERT_EQ(predecessor_projector, predecessor->state_projector);
  const auto &motion = arm_binding.value();
  const auto joint_names =
      runtime.kinematic_model->group_joint_names(motion.command_target_id.value());
  ASSERT_TRUE(joint_names.ok());
  const core::RobotStateDTO zero_state{
      joint_names.value(), std::vector<double>(joint_names.value().size(), 0.0),
      {}};
  const auto world_tcp_before = runtime.kinematic_model->forward_kinematics(
      core::FkRequestDTO{zero_state, tcp_frame, ""});
  ASSERT_TRUE(world_tcp_before.ok()) << core::ErrorJson(world_tcp_before.error());

  // mock_dual_arm_shared_group: a mounted tool's second TCP is an
  // owner-issued planner frame outside the arm binding. FK of it failed the
  // whole control-state read until the owner passes it to the kinematics.
  {
    const core::FkRequestDTO tool_frame{zero_state, "peer_link", ""};
    const auto refused = candidate->kinematics->forward_kinematics(tool_frame);
    ASSERT_FALSE(refused.ok());
    EXPECT_TRUE(core::HasReason(refused.error(), core::ErrorReason::retained_fk_binding_mismatch));
    const auto permitted =
        make_candidate(candidate_urdf, candidate_limits, projected, {"peer_link"});
    const auto allowed = permitted->kinematics->forward_kinematics(tool_frame);
    EXPECT_TRUE(allowed.ok()) << core::ErrorJson(allowed.error());
  }

  const core::ConfigurationFenceId fence_id("cell-model.refresh.apply");
  const core::ConfigurationFenceScopeDTO scope{};
  const auto refresh = [&](auto generation) {
    return refresh_retained_execution_host_model_for_apply(
        runtime, RetainedExecutionHostModelRefreshInput{
                     std::move(generation), fence_id, scope, admission_gate});
  };
  const auto unfenced = refresh(candidate);
  ASSERT_FALSE(unfenced.ok());
  EXPECT_TRUE(core::HasReason(unfenced.error(), core::ErrorReason::native_model_refresh_fence_not_held));
  EXPECT_EQ(runtime.kinematic_model->current_generation(), predecessor);
  hold_fence(admission_gate, fence_id, scope);

  // A candidate that changes the controller's own kinematic target is not a
  // retain; it is refused before any consumer changes.
  auto slower_limits = candidate_limits;
  for (auto &row : slower_limits)
    if (row.joint_name == joint_names.value().front())
      row.maximum_velocity = {1.0};
  const auto changed =
      refresh(make_candidate(candidate_urdf, slower_limits, projected));
  ASSERT_FALSE(changed.ok());
  EXPECT_TRUE(core::HasReason(changed.error(), core::ErrorReason::native_model_refresh_controller_model_changed));
  EXPECT_EQ(runtime.kinematic_model->current_generation(), predecessor);
  EXPECT_EQ(runtime.motion_state_channel->kinematic_projector(),
            predecessor_projector);

  const auto refreshed = refresh(candidate);
  ASSERT_TRUE(refreshed.ok()) << core::ErrorJson(refreshed.error());
  EXPECT_EQ(runtime.kinematic_model->current_generation(), candidate);
  EXPECT_EQ(runtime.motion_state_channel->kinematic_projector(),
            candidate->state_projector);
  EXPECT_TRUE(admission_gate.exact_fence_is_held(fence_id, scope));

  // World-frame FK follows the moved root exactly.
  const auto world_tcp_after = runtime.kinematic_model->forward_kinematics(
      core::FkRequestDTO{zero_state, tcp_frame, ""});
  ASSERT_TRUE(world_tcp_after.ok()) << core::ErrorJson(world_tcp_after.error());
  EXPECT_NEAR(world_tcp_after.value().position_m.x_m -
                  world_tcp_before.value().position_m.x_m, 0.3, 1e-9);
  EXPECT_NEAR(world_tcp_after.value().position_m.y_m -
                  world_tcp_before.value().position_m.y_m, -0.2, 1e-9);
  EXPECT_NEAR(world_tcp_after.value().position_m.z_m -
                  world_tcp_before.value().position_m.z_m, 0.1, 1e-9);

  // Observations project into the candidate scene at the candidate's own
  // coordinate indices.
  const std::vector<double> arm_positions{0.1, -0.2, 1.2, 0.3, -0.4, 0.5};
  const auto now = runtime.clock->now();
  ASSERT_TRUE(runtime.motion_state_channel
                  ->publish_and_project(arm_positions,
                                        std::vector<double>(6U, 0.0), now, now)
                  .applied());
  const auto arm_context = runtime.motion_state_channel->query_context();
  const auto arm_state = candidate->state_projector->current_state(
      arm_context.control_binding_id, arm_context.control_binding_revision);
  ASSERT_TRUE(arm_state.ok()) << core::ErrorJson(arm_state.error());
  for (std::size_t index = 0U; index < arm_positions.size(); ++index)
    EXPECT_DOUBLE_EQ(std::get<core::AngularPositionDTO>(
                         arm_state.value().positions[index]).value_rad,
                     arm_positions[index]);

  // Collision expansion names every candidate coordinate and places the
  // target's values by name, including the added peer.
  const core::TrajectoryDTO trajectory{
      motion.resources.empty() ? std::vector<core::ResourceId>{}
                               : [&] {
                                   std::vector<core::ResourceId> ids;
                                   for (const auto &resource : motion.resources)
                                     ids.push_back(resource.resource_id);
                                   return ids;
                                 }(),
      joint_names.value(),
      {core::TrajectoryWaypointDTO{0.0, arm_positions, {}, {}}}};
  const auto expanded = runtime.kinematic_model->expand_for_collision(
      trajectory, core::RobotStateDTO{joint_names.value(), arm_positions, {}});
  ASSERT_TRUE(expanded.ok()) << core::ErrorJson(expanded.error());
  const auto &names = expanded.value().joint_names;
  EXPECT_EQ(std::count(names.begin(), names.end(), "aaa_peer_joint"), 1);
  for (std::size_t index = 0U; index < joint_names.value().size(); ++index) {
    const auto found =
        std::find(names.begin(), names.end(), joint_names.value()[index]);
    ASSERT_NE(found, names.end());
    EXPECT_DOUBLE_EQ(expanded.value().waypoints.front().positions_rad
                         [static_cast<std::size_t>(found - names.begin())],
                     arm_positions[index]);
  }

  // Peer removal: the next candidate drops the peer again and every model
  // consumer follows it under the same held Apply fence.
  const auto removed_urdf = moved_root(predecessor_urdf);
  const auto removed = make_candidate(
      removed_urdf,
      limits_of(moved_root(retained_urdf)),
      projected);
  const auto without_peer = refresh(removed);
  ASSERT_TRUE(without_peer.ok()) << core::ErrorJson(without_peer.error());
  EXPECT_EQ(runtime.kinematic_model->current_generation(), removed);
  EXPECT_EQ(runtime.motion_state_channel->kinematic_projector(),
            removed->state_projector);
  EXPECT_TRUE(admission_gate.exact_fence_is_held(fence_id, scope));
}

TEST(RetainedProductCrossConsumer,
     SelectedCoreLite6ArmComposesButUnqualifiedParticipantsStayClosed) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kCompose);
}

TEST(RetainedProductCrossConsumer,
     SoleMotionRuntimeWithOnlyToolComponentsJoinsWithoutPeers) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kSoleRuntimeJoin);
}

#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
TEST(RetainedProductCrossConsumer,
     NoFeedbackPneumaticCloseReachesNextCollisionExpansion) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kPneumaticCollisionProjection);
}
#endif

TEST(RetainedProductCrossConsumer,
     MovingValidationPreservesJointSeamAndUsesEachTcpFrameAndLimit) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kMovingValidation);
}

TEST(RetainedProductCrossConsumer,
     MissingSelectedBackendRefusesInsteadOfConstructingASimulator) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kMissingSelectedBackend);
}

TEST(RetainedMeasuredRoutePublication,
     MovingBudgetSurvivesRouteRebuildAndReadinessPublication) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kMovingBudgetPublication);
}

#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
// TCPUNMOUNTED-REBASE supplies this genuine retained product; it must be
// integrated first. Exercise the real resolver and mount index, not a made-up
// uncarried TCP row or a fake combined runtime.
TEST(RetainedProductCrossConsumer, GeometricContactRefusesARealUnmountedToolTcp) {
  ScopedTemporaryRoot temporary;
  const auto product = deployment::test::MaterializeMaintainedLite6WithUnmountedTool(
      temporary.path());
  ASSERT_TRUE(product.bundle);
  ASSERT_TRUE(product.model_map);
  const core::ControllableComponentId robot("lite6_robot");
  const core::ControllableComponentId tool("lite_gripper");
  const core::CommandTargetId arm("arm");
  const auto physical = make_fixture_runtime_participant(
      *product.bundle, *product.model_map, robot, arm, std::nullopt, std::nullopt,
      std::nullopt, core::CapabilityId("execution.trajectory.execute"));
  deployment::FilesystemCatalogArtifactStore catalog(temporary.path());
  const auto binding = deployment::compile_direct_control_motion_program_binding(
      robot, arm, *product.bundle, *product.model_map, catalog);
  ASSERT_TRUE(binding);
  const auto &target = require_fixture_one(
      binding->value().target_bindings,
      [&](const auto &row) { return row.target.component_id == robot && row.target.command_target_id == arm; },
      "unmounted fixture robot target");
  ASSERT_TRUE(target.robot_tcps);
  const auto &tcp = require_fixture_one(
      *target.robot_tcps,
      [&](const auto &row) { return row.entry.target.component_id == tool &&
                                     row.entry.frame.frame_id == core::FrameRoleId("tcp"); },
      "unmounted fixture tool TCP");
  ProductBackedRuntimeParticipantResolver resolver(
      temporary.path(), product.bundle, *product.model_map,
      std::vector<core::RuntimeParticipantBinding>{physical}, std::vector<core::ProgramBindingId>{});
  ActiveTcp selected_tcp({tcp}, {{tcp.entry, tcp.contact_body_role_ids}});
  ASSERT_TRUE(selected_tcp.commit(tcp.entry));
  const auto bodies = resolver.ActiveTcpContactBodies(physical, selected_tcp);
  ASSERT_FALSE(bodies.ok());
  EXPECT_TRUE(core::HasReason(bodies.error(), core::ErrorReason::tcp_tool_not_mounted));
}

// The Deployment's collision rules reach the Kernel with every collision body
// resolved against the real retained model map and its body aliases.
TEST(RetainedProductCrossConsumer, CellCollisionRulesResolveCollisionBodiesToPhysicalBodies) {
  ScopedTemporaryRoot temporary;
  const auto product = deployment::test::MaterializeMaintainedLite6WithUnmountedTool(
      temporary.path());
  ASSERT_TRUE(product.bundle);
  ASSERT_TRUE(product.model_map);
  const core::ControllableComponentId robot("lite6_robot");
  const core::ControllableComponentId tool("lite_gripper");
  const auto physical = make_fixture_runtime_participant(
      *product.bundle, *product.model_map, robot, core::CommandTargetId("arm"), std::nullopt,
      std::nullopt, std::nullopt, core::CapabilityId("execution.trajectory.execute"));
  ProductBackedRuntimeParticipantResolver resolver(
      temporary.path(), product.bundle, *product.model_map,
      std::vector<core::RuntimeParticipantBinding>{physical}, std::vector<core::ProgramBindingId>{});
  const auto body = [&](const char *role) {
    return core::CollisionRuleSelectionDTO{core::CollisionRuleCollisionBodySelection{
        {tool, core::CollisionBodyRoleId(role)}}};
  };
  const std::vector<core::CollisionRuleDTO> rules{
      {"everything", {}, {}, core::CollisionClearanceRule{0.001}},
      {"gripper_near_robot",
       {body("gripper_collision")},
       {core::CollisionRuleComponentSelection{robot},
        core::CollisionRuleLinkSelection{robot, "link5"}},
       core::CollisionClearanceRule{0.005}},
      {"fingers_on_parts",
       {body("gripper_fingers")},
       {core::CollisionRuleAttachedObjectSelection{tool},
        core::CollisionRuleSceneObjectsSelection{}},
       core::CollisionContactRule{0.001, 0.0, std::nullopt}}};
  const auto resolved = resolver.ResolveCellCollisionRules(rules);
  ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
  ASSERT_EQ(resolved.value().size(), 3U);
  EXPECT_EQ(resolved.value()[0],
            (core::CollisionRule{"everything", {}, {}, core::CollisionClearanceRule{0.001}}));
  const auto &near_robot = resolved.value()[1];
  EXPECT_EQ(near_robot.rule_id, "gripper_near_robot");
  EXPECT_EQ(near_robot.value, core::CollisionRuleValue{core::CollisionClearanceRule{0.005}});
  ASSERT_EQ(near_robot.a.size(), 1U);
  const auto *gripper =
      std::get_if<core::CollisionRuleResolvedBodiesSelection>(&near_robot.a.front());
  ASSERT_NE(gripper, nullptr);
  EXPECT_FALSE(gripper->collision_body_ids.empty());
  EXPECT_TRUE(std::is_sorted(gripper->collision_body_ids.begin(),
                             gripper->collision_body_ids.end()));
  EXPECT_EQ(near_robot.b,
            (std::vector<core::CollisionRuleSelection>{
                core::CollisionRuleComponentSelection{robot},
                core::CollisionRuleLinkSelection{robot, "link5"}}));
  const auto &on_parts = resolved.value()[2];
  ASSERT_EQ(on_parts.a.size(), 1U);
  const auto *fingers =
      std::get_if<core::CollisionRuleResolvedBodiesSelection>(&on_parts.a.front());
  ASSERT_NE(fingers, nullptr);
  // The finger links are named by both bodies: one physical body each, the
  // same ids whichever body selects them.
  EXPECT_FALSE(fingers->collision_body_ids.empty());
  EXPECT_LT(fingers->collision_body_ids.size(), gripper->collision_body_ids.size());
  EXPECT_TRUE(std::includes(gripper->collision_body_ids.begin(),
                            gripper->collision_body_ids.end(),
                            fingers->collision_body_ids.begin(),
                            fingers->collision_body_ids.end()));
  EXPECT_EQ(on_parts.b,
            (std::vector<core::CollisionRuleSelection>{
                core::CollisionRuleAttachedObjectSelection{tool},
                core::CollisionRuleSceneObjectsSelection{}}));

  const auto unknown = resolver.ResolveCellCollisionRules(
      {{"unknown_body", {body("no_such_body")}, {core::CollisionRuleSceneObjectsSelection{}},
        core::CollisionContactRule{std::nullopt, 0.0, std::nullopt}}});
  ASSERT_FALSE(unknown.ok());
  EXPECT_EQ(unknown.error().code, "invalid_collision_rule");
  EXPECT_TRUE(core::HasReason(unknown.error(), core::ErrorReason::collision_rule_selection_unresolved));
  EXPECT_EQ(core::DetailsOf<link::ErrorDetailsCollisionT>(unknown.error())
                  ->collision_rule_id,
              "unknown_body");
  EXPECT_EQ(core::DetailsOf<link::ErrorDetailsCollisionT>(unknown.error())
                  ->collision_body_id,
              "no_such_body");

  // One Scene object and the TCP's contact bodies exist per move only.
  for (const auto &move_only :
       {core::CollisionRuleSelectionDTO{core::CollisionRuleSceneObjectSelection{
            core::SceneResourceId("part")}},
        core::CollisionRuleSelectionDTO{core::CollisionRuleActiveTcpContactBodiesSelection{}}}) {
    const auto refused = resolver.ResolveCellCollisionRules(
        {{"move_only", {body("gripper_collision")}, {move_only}, core::CollisionContactRule{std::nullopt, 0.0, std::nullopt}}});
    ASSERT_FALSE(refused.ok());
    EXPECT_TRUE(core::HasReason(refused.error(), core::ErrorReason::collision_rule_selection_invalid));
  }
}

// A model group selects the physical bodies of its links; the Manager's
// Apply-time facts list the same group with the same links.
TEST(RetainedProductCrossConsumer, CellCollisionRulesResolveModelGroupsToPhysicalBodies) {
  ScopedTemporaryRoot temporary;
  const auto product = deployment::test::MaterializeMaintainedLite6WithUnmountedTool(
      temporary.path());
  ASSERT_TRUE(product.bundle);
  ASSERT_TRUE(product.model_map);
  const core::ControllableComponentId robot("lite6_robot");
  const auto physical = make_fixture_runtime_participant(
      *product.bundle, *product.model_map, robot, core::CommandTargetId("arm"), std::nullopt,
      std::nullopt, std::nullopt, core::CapabilityId("execution.trajectory.execute"));
  ProductBackedRuntimeParticipantResolver resolver(
      temporary.path(), product.bundle, *product.model_map,
      std::vector<core::RuntimeParticipantBinding>{physical}, std::vector<core::ProgramBindingId>{});
  const auto facts = deployment::cell_collision_facts(*product.model_map);
  ASSERT_TRUE(facts.components.contains("lite6_robot"));
  const auto &groups = facts.components.at("lite6_robot").model_groups;
  ASSERT_FALSE(groups.empty());
  const auto &[group, links] = *groups.begin();
  EXPECT_EQ(deployment::model_group_compiled_links(*product.model_map, robot, group),
            (std::vector<std::string>(links.begin(), links.end())));

  const auto resolved = resolver.ResolveCellCollisionRules(
      {{"everything", {}, {}, core::CollisionClearanceRule{0.001}},
       {"arm_scene",
        {core::CollisionRuleModelGroupSelection{robot, group}},
        {core::CollisionRuleSceneObjectsSelection{}},
        core::CollisionClearanceRule{0.01}}});
  ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
  const auto *arm =
      std::get_if<core::CollisionRuleResolvedBodiesSelection>(&resolved.value()[1].a.front());
  ASSERT_NE(arm, nullptr);
  EXPECT_FALSE(arm->collision_body_ids.empty());
  EXPECT_TRUE(std::is_sorted(arm->collision_body_ids.begin(), arm->collision_body_ids.end()));

  const auto unknown = resolver.ResolveCellCollisionRules(
      {{"unknown_group", {core::CollisionRuleModelGroupSelection{robot, "no_such_group"}},
        {core::CollisionRuleSceneObjectsSelection{}}, core::CollisionClearanceRule{0.01}}});
  ASSERT_FALSE(unknown.ok());
  EXPECT_TRUE(core::HasReason(unknown.error(), core::ErrorReason::collision_rule_selection_unresolved));
  EXPECT_EQ(core::DetailsOf<link::ErrorDetailsCollisionT>(unknown.error())
                  ->model_group,
              "no_such_group");
}

TEST(RetainedProductCrossConsumer,
     ActualGeometricContactInstallsSplitGripperThroughHostIo) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kGeometricHostInstallation);
}
#endif

TEST(RetainedProductCrossConsumer,
     QualifiedEndpointPlannerFramesUseTheSealedSameModelInventory) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kQualifiedEndpointPlannerFrames);
}

TEST(RetainedProductCrossConsumer,
     RetainedControllerRefreshesEveryModelConsumerWithTheCellModel) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kRefreshCellModel);
}

TEST(RetainedProductCrossConsumer, ForeignProgramFrameRefusedAtStartup) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kForeignFrameAtStartup);
}

TEST(RetainedProductCrossConsumer,
     SameControllerCapabilityInventoryResealPreservesOwnersAndRejectsChangedRegistration) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kResealInventory);
}

TEST(RetainedProductCrossConsumer,
     ExecutionPortParticipantRegistersThroughTheRetainedBackendSeam) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kExecutionPortParticipant);
}

TEST(RetainedProductCrossConsumer,
     OrdinaryJerkOnReachesThePlannerWithASelectedBackend) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kOrdinaryJerkOn);
}

TEST(RetainedProductCrossConsumer, OrdinaryJerkOffAppliesNoJerkLimit) {
  check_selected_core_lite6_motion(Lite6MotionCheck::kOrdinaryJerkOff);
}

TEST(RetainedProductCrossConsumer,
     DeploymentAuthoredFaultStopProfileIsTheMotionFaultProfile) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFaultStopProfile);
}

TEST(RetainedProductCrossConsumer,
     DeploymentAuthoredFastFaultProfileSurvivesRegistrationAndStopPreparation) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFastFaultStopProfile);
}

TEST(RetainedProductCrossConsumer,
     ComponentFaultStopProfileProjectsExtraJointsOntoActualArmResources) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFaultStopProfileWithExtraJoints);
}

TEST(RetainedProductCrossConsumer,
     ComponentFaultStopProfileWithOnlyExtraSettleOverridesUsesRetainedDefaults) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFaultStopProfileWithOnlyExtraSettleOverrides);
}

TEST(RetainedProductCrossConsumer,
     ComponentFaultStopProfileKeepsSparseSettleOverridesAndOtherRetainedDefaults) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFaultStopProfileWithSparseSettleOverrides);
}

TEST(RetainedProductCrossConsumer,
     ComponentFaultStopProfileMissingArmJointStillRefusesAtPrepare) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFaultStopProfileMissingArmJoint);
}

TEST(RetainedProductCrossConsumer,
     ComponentFaultStopProfileWithoutArmJointsStillRefusesAtPrepare) {
  check_selected_core_lite6_motion(
      Lite6MotionCheck::kDeploymentFaultStopProfileWithoutArmJoints);
}

TEST(RetainedProductCrossConsumer,
     JoinedTwoLite6ResealAndRootSwapBorrowTheCellKernel) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  const std::filesystem::path empty_ambient_root =
      temporary.path() / "empty-ambient";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));
  ASSERT_TRUE(std::filesystem::create_directory(empty_ambient_root));

  constexpr std::string_view cell_id = "joined_teardown_cell";
  const auto materialized = deployment::test::
      materialize_two_lite6_same_type_ros2_control_motion_retained_consumer_fixture_for_cell(
          package_root, cell_id);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  const auto &graph = bundle.value().cell_graph;
  ASSERT_EQ(graph.runtime_units.size(), 1U);
  ASSERT_EQ(graph.controllable_components.size(), 2U);
  const auto &shared_runtime_unit_id = graph.runtime_units.front().runtime_unit_id;
  for (const auto &component : graph.controllable_components) {
    ASSERT_EQ(component.runtime_unit_ids.size(), 1U);
    EXPECT_EQ(component.runtime_unit_ids.front(), shared_runtime_unit_id);
  }
  // Both selected ROS components belong to this exact shared host.
  // Cross-unit isolation remains not run after native simulator retirement.
  const auto &products = bundle.value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto retained = load_lite6_planning_model(
      package_root,
      {bundle.retained_bundle_id(),
       products.planning_collision_model.product_id});
  const auto model_map = load_lite6_model_map(
      package_root,
      {bundle.retained_bundle_id(),
       products.symbol_role_maps.front().product_id});
  deployment::FilesystemCatalogArtifactStore catalog_store(package_root);
  const auto program_inventory =
      deployment::compile_direct_control_program_binding_inventory(
          bundle, model_map, catalog_store);
  ASSERT_EQ(program_inventory.motion.size(), 2U);
  ASSERT_TRUE(program_inventory.gripper.empty());

  std::vector<core::RuntimeParticipantBinding> physical_bindings;
  physical_bindings.reserve(program_inventory.motion.size());
  std::set<core::ResourceId> physical_resources;
  std::set<core::ControllableComponentId> component_ids;
  std::set<core::RuntimeUnitId> runtime_unit_ids;
  std::size_t physical_resource_count = 0U;
  for (const auto &entry : program_inventory.motion) {
    const auto &program_binding = entry.binding;
    ASSERT_NE(program_binding, nullptr);
    ASSERT_EQ(program_binding->value().component_bindings.size(), 1U);
    const auto component_id = program_binding->value()
                                  .component_bindings.front()
                                  .component_id;
    auto physical = with_program_binding_identity(
        make_fixture_runtime_participant(
            bundle, model_map, component_id,
            core::CommandTargetId(
                std::string(deployment::test::kLite6ArmTargetId))),
        *program_binding);
    ASSERT_TRUE(physical.value().control_path.has_value());
    EXPECT_TRUE(component_ids.insert(component_id).second);
    runtime_unit_ids.insert(
        physical.value().control_path->provider_runtime_unit_id);
    for (const auto &resource : physical.value().resources) {
      ++physical_resource_count;
      EXPECT_TRUE(physical_resources.insert(resource.resource_id).second)
          << resource.resource_id.value();
    }
    physical_bindings.push_back(std::move(physical));
  }
  ASSERT_EQ(component_ids.size(), 2U);
  ASSERT_EQ(runtime_unit_ids.size(), 1U);
  EXPECT_EQ(*runtime_unit_ids.begin(), shared_runtime_unit_id);
  ASSERT_EQ(physical_resources.size(), physical_resource_count);

  auto model_stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  ScopedCurrentDirectory no_ambient_lookup(empty_ambient_root);
  const auto joint_limits = retained_joint_limit_rows(retained);
  const auto initial_scene = make_projection_runtime_shadow_snapshot(
      bundle.value().cell_graph.cell_id);
  std::vector<std::shared_ptr<RetainedExecutionHost>> runtimes;
  runtimes.reserve(physical_bindings.size());
  for (std::size_t index = 0U; index < physical_bindings.size(); ++index) {
    const auto &physical = physical_bindings[index];
    const auto runtime_name =
        "retained_lite6_joined_teardown_" + std::to_string(index + 1U);
    auto scene = make_roboplan_scene(RoboPlanSceneInput{
        runtime_name, std::string(model_stage.loader_urdf_bytes()),
        std::string(model_stage.srdf_bytes()), model_stage.package_paths(),
        joint_limits});
    auto scene_mutex = std::make_shared<std::mutex>();
    auto state_projector = std::make_shared<RetainedKinematicStateProjector>(
        RetainedKinematicStateProjector::create_verified(
            scene, scene_mutex, bundle, model_map, retained,
            std::vector<core::RuntimeParticipantBinding>{physical}, 0));

    ASSERT_EQ(physical.value().model_groups.size(), 1U);
    auto shared_collision_model = ManyForgeCollisionEngine::load_shared_model(
        runtime_name, model_stage.loader_urdf_path(), model_stage.srdf_path(),
        model_stage.package_paths(),
        physical.value().model_groups.front().compiled_group_name);
    auto collision_projector =
        RetainedCollisionWorldProjector::create_verified(
            shared_collision_model, bundle, model_map, retained);
    const auto &control = *physical.value().control_path;
    const core::ProjectionExecutionHostBindingDTO native_binding{
        core::CapabilityProviderBindingId("lite6.joined.projection." +
                                          std::to_string(index + 1U)),
        core::CapabilityProviderBindingRevision(
            "lite6-joined-projection-v1"),
        control.provider_runtime_unit_id, control.provider_runtime_epoch};
    auto projection_clock = std::make_shared<std::int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    auto projection_result = RetainedPlannerSceneProjection::CreateInitialized(
        std::move(collision_projector), products.planning_collision_model,
        native_binding, *initial_scene.shared(),
        RetainedPlannerSceneProjectionConfig{runtime_name, 32U, std::nullopt},
        [projection_clock] { return (*projection_clock)++; });
    ASSERT_TRUE(projection_result.ok())
        << core::ErrorJson(projection_result.error());
    auto projection = std::move(projection_result.value());
    const auto projection_inventory =
        projection->current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(projection_inventory.has_value());

    const auto candidate_binding = make_candidate_binding(physical);
    ProcessContainedCandidateClientConfig candidate_config;
    candidate_config.worker_executable =
        MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH;
    candidate_config.require_retained_projection = true;
    auto planner = std::make_unique<RoboPlanPlannerBackend>(
        projection_inventory->projection_binding, candidate_binding,
        std::make_unique<ProcessContainedRoboPlanCandidateClient>(
            RoboPlanWorkerModelDTO{runtime_name + "_worker",
                                   model_stage.loader_urdf_path(),
                                   model_stage.srdf_path(),
                                   model_stage.package_paths(), joint_limits,
                                   {}, {}},
            candidate_binding,
            RoboPlanCandidateComputerConfig{
                .rng_seed = static_cast<std::uint64_t>(17U + index)},
            std::move(candidate_config)));
    RetainedExecutionHostConfig runtime_config{
        core::CacheConfig{},
        core::ExecutionKernelConfig{},
        std::vector<double>(physical.value().resources.size(), 0.0)};
    const auto local_runtime_unit_id = control.provider_runtime_unit_id;
    const auto local_runtime_epoch = control.provider_runtime_epoch;
    const auto local_component_id = physical.value().controllable_component_id;
    auto runtime_input = RetainedExecutionHostInput{
        physical,
        std::nullopt,
        {},
        scene,
        scene_mutex,
        state_projector,
        projection,
        shared_collision_model,
        std::move(planner),
        [shared_collision_model, bundle_root = materialized.bundle, &model_map,
         &retained, local_runtime_unit_id, local_runtime_epoch,
         local_component_id](const auto &channels) {
          std::vector<RetainedSceneFrameStateSourceInput> state_sources;
          state_sources.reserve(channels.size());
          for (const auto &channel : channels) {
            state_sources.push_back(RetainedSceneFrameStateSourceInput{
                channel->query_context(), channel->source_kind(),
                std::shared_ptr<const core::IObservedStateProvider>(
                    channel, channel->addressed_publication())});
          }
          return RetainedSceneFrameResolver::create_verified(
              shared_collision_model, *bundle_root, model_map, retained,
              local_runtime_unit_id, local_runtime_epoch,
              std::move(state_sources), local_component_id);
        },
        {},
        {},
        {},
        {},
        {}};
    runtime_input.deployment_maximum_tcp_linear_speed_mps = 0.15;
    core::ExecutionPortParticipant *selected_participant = nullptr;
    runtime_input.motion_state_channel_config = selected_core_test_state_config(physical);
    runtime_input.backend_factory = selected_core_test_backend_factory(selected_participant);

    std::shared_ptr<RetainedExecutionHost> runtime;
    if (runtimes.empty()) {
      runtime = create_retained_execution_host_participants(
          std::move(runtime_input), std::move(runtime_config));
    } else {
      runtime = create_retained_execution_host_participants(
          std::move(runtime_input), std::move(runtime_config),
          runtimes.front()->clock, runtimes.front()->scheduler);
    }
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(runtime->motion_participant_policy.has_value());
    EXPECT_FALSE(
        runtime->motion_participant_policy->value().ordinary_motion_jerk);
    ASSERT_NE(runtime->participant_engine, nullptr);
    ASSERT_NE(runtime->motion_state_channel, nullptr);
    ASSERT_NE(runtime->reference_resolver, nullptr);
    EXPECT_EQ(runtime->motion_binding.value(), physical.value());
    EXPECT_EQ(runtime->motion_state_channel->binding().value(),
              physical.value());
    runtimes.push_back(std::move(runtime));
  }

  ASSERT_EQ(runtimes.size(), 2U);
  auto primary = std::move(runtimes[0]);
  auto peer = std::move(runtimes[1]);
  runtimes.clear();
  ASSERT_EQ(primary->clock, peer->clock);
  ASSERT_EQ(primary->scheduler, peer->scheduler);

  // Product reseal must not be used to disguise a physical model change as a
  // retained controller. Reject that mismatch before touching either state
  // channel or the backend route.
  auto changed_model_dto = primary->motion_binding.value();
  changed_model_dto.component_type_revision =
      core::ComponentTypeRevision("foreign-retained-controller-revision");
  auto changed_model_binding = core::verify_runtime_participant_binding(
      std::move(changed_model_dto));
  ASSERT_TRUE(changed_model_binding.ok())
      << core::ErrorJson(changed_model_binding.error());
  auto changed_model_registrations = primary->participant_registrations;
  ASSERT_EQ(changed_model_registrations.size(), 1U);
  changed_model_registrations.front().binding = changed_model_binding.value();
  ManagedKernelAdmissionGate reseal_gate;
  const core::ConfigurationFenceId reseal_fence_id(
      "joined.invalid-retained-reseal.apply");
  const core::ConfigurationFenceScopeDTO empty_reseal_scope{};
  hold_fence(reseal_gate, reseal_fence_id, empty_reseal_scope);
  const auto unchanged_state_binding = primary->motion_state_channel->binding();
  const auto invalid_reseal = reseal_retained_execution_host_for_apply(
      *primary,
      RetainedExecutionHostResealInput{
          changed_model_binding.value(), {},
          {changed_model_binding.value()},
          std::move(changed_model_registrations), {}, nullptr,
          primary->reference_resolver,
          reseal_fence_id, empty_reseal_scope, reseal_gate});
  ASSERT_FALSE(invalid_reseal.ok());
  EXPECT_TRUE(core::HasReason(invalid_reseal.error(), core::ErrorReason::native_product_reseal_physical_identity_changed));
  // The refusal names the first differing physical fact as its problem path.
  const auto *reseal_problem =
      core::DetailsOf<link::ErrorDetailsValidationProblemT>(invalid_reseal.error());
  ASSERT_NE(reseal_problem, nullptr);
  ASSERT_NE(reseal_problem->problem, nullptr);
  EXPECT_EQ(reseal_problem->problem->path, "component_type_revision");
  EXPECT_EQ(reseal_problem->problem->problem, core::ProblemKind::mismatch);
  EXPECT_EQ(primary->motion_binding.value(), physical_bindings.front().value());
  EXPECT_EQ(primary->motion_state_channel->binding().value(),
            unchanged_state_binding.value());

  RetainedRuntimeParticipantResolverFactory joined_resolver_factory =
      fixture_tcp_endpoint_resolver_factory();
  join_retained_execution_host_participants(
      primary, {peer}, joined_resolver_factory);
  // As in the managed host, the joined runtimes borrow one stable cell Kernel.
  auto cell = std::make_unique<RetainedCellRuntime>(RetainedCellRuntimeInput{
      primary->clock,
      primary->scheduler,
      temporary.path() / "joined-operation-journal.sqlite3",
      primary->participant_registrations,
      core::ResourceAddressedExecutionKernelConfig{
          core::kTestApplicationStartId,
          bundle.value().cell_graph.cell_id, 1024U,
          primary->participant_resolver, nullptr,
          bundle.value().cell_graph.graph_revision}});
  primary->cell_runtime_owner = cell.get();
  primary->BindCellRuntimeOwner(*cell, "joined-cell",
                                bundle.value().cell_graph.cell_id.value());
  auto *const cell_kernel = &cell->addressed_kernel();
  EXPECT_TRUE(cell_kernel->participant_engine_in_use(
      primary->participant_engine.get()));
  EXPECT_TRUE(cell_kernel->participant_engine_in_use(
      peer->participant_engine.get()));
  ASSERT_EQ(primary->cell_addressed_kernel, cell_kernel);
  ASSERT_EQ(peer->cell_addressed_kernel, cell_kernel);
  ASSERT_EQ(peer->cell_runtime_root, primary.get());

  // Re-sealing a joined peer excludes every route reader of that peer for
  // its whole duration. Those readers serialize on the cell root's mutex, so
  // the re-seal must hold the root's mutex, not the peer's own: a reader
  // started while the backend route is being re-bound may not complete until
  // the re-seal returns.
  {
    ManagedKernelAdmissionGate peer_reseal_gate;
    const core::ConfigurationFenceId peer_reseal_fence_id(
        "joined.peer-reseal.apply");
    const core::ConfigurationFenceScopeDTO peer_reseal_scope{};
    hold_fence(peer_reseal_gate, peer_reseal_fence_id, peer_reseal_scope);
    const auto retained_rebind = peer->rebind_motion_route;
    ASSERT_TRUE(retained_rebind);
    std::optional<std::future_status> reader_during_reseal;
    std::future<bool> reader;
    peer->rebind_motion_route =
        [&](core::RuntimeParticipantBinding binding,
            std::vector<core::RuntimeParticipantBinding> aliases) {
          // A reader that only needs the route lock: it answers as soon
          // as it holds the lock.
          reader = std::async(std::launch::async, [&] {
            return !peer->CurrentPhysicalBindings().empty();
          });
          reader_during_reseal =
              reader.wait_for(std::chrono::milliseconds(200));
          return retained_rebind(std::move(binding), std::move(aliases));
        };
    const auto resealed = reseal_retained_execution_host_for_apply(
        *peer,
        RetainedExecutionHostResealInput{
            peer->motion_binding, {},
            peer->control_binding_representatives,
            peer->participant_registrations, {}, nullptr,
            peer->reference_resolver, peer_reseal_fence_id, peer_reseal_scope,
            peer_reseal_gate});
    peer->rebind_motion_route = retained_rebind;
    ASSERT_TRUE(resealed.ok()) << core::ErrorJson(resealed.error());
    ASSERT_TRUE(reader_during_reseal.has_value());
    EXPECT_EQ(*reader_during_reseal, std::future_status::timeout);
    ASSERT_TRUE(reader.valid());
    EXPECT_TRUE(reader.get());
  }

  ManagedKernelAdmissionGate rejoin_gate;
  const auto rejoin_scope = make_runtime_fence_scope(
      {&primary->motion_binding, &peer->motion_binding});
  const core::ConfigurationFenceId rejoin_fence_id(
      "joined.root-replacement.apply");
  hold_fence(rejoin_gate, rejoin_fence_id, rejoin_scope);
  const auto root_swapped = rejoin_retained_execution_host_participants(
      peer, {primary}, joined_resolver_factory, rejoin_gate, rejoin_fence_id,
      rejoin_scope);
  ASSERT_TRUE(root_swapped.ok()) << core::ErrorJson(root_swapped.error());
  EXPECT_EQ(peer->participant_peers.size(), 1U);
  EXPECT_EQ(peer->participant_peers.front(), primary);
  EXPECT_EQ(primary->cell_runtime_root, peer.get());
  EXPECT_EQ(peer->cell_runtime_root, peer.get());
  EXPECT_EQ(peer->cell_addressed_kernel, cell_kernel);
  EXPECT_EQ(primary->cell_addressed_kernel, cell_kernel);

  // The next successful Apply removes one cell peer: rejoin accepts zero
  // peers, and the remaining root still borrows the same cell Kernel.
  const auto single_component = rejoin_retained_execution_host_participants(
      peer, {}, joined_resolver_factory, rejoin_gate, rejoin_fence_id,
      rejoin_scope);
  ASSERT_TRUE(single_component.ok()) << core::ErrorJson(single_component.error());
  EXPECT_TRUE(peer->participant_peers.empty());
  EXPECT_EQ(peer->cell_addressed_kernel, cell_kernel);

  // The cell Kernel unsubscribes from the engines it registered while they
  // are still alive; the runtimes retire after it.
  cell.reset();
  peer.reset();
  primary.reset();
}

TEST(RetainedProductCrossConsumer,
     DurableLite6ModelPreservesAuthoritativeCollisionDecisions) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  const std::filesystem::path empty_ambient_root =
      temporary.path() / "empty-ambient";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));
  ASSERT_TRUE(std::filesystem::create_directory(empty_ambient_root));

  // The arm component carries the combined Lite6 + Lite gripper model; its
  // `tcp` frame is the model's gripper TCP.
  const auto materialized =
      deployment::test::materialize_lite6_ros2_control_retained_consumer_fixture(
          package_root);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &products = materialized.bundle->value().compiled_products;
  const deployment::RetainedPlanningModelQuery planning_query{
      materialized.bundle->retained_bundle_id(),
      products.planning_collision_model.product_id};
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const deployment::RetainedModelMapQuery map_query{
      materialized.bundle->retained_bundle_id(),
      products.symbol_role_maps.front().product_id};
  const auto retained = load_lite6_planning_model(package_root, planning_query);
  const auto model_map = load_lite6_model_map(package_root, map_query);
  model_map.require_same_bundle_as(retained);

  const core::ControllableComponentId component_id(
      std::string(deployment::test::kLite6ControllableComponentId));
  const core::CommandTargetId command_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const auto *arm_binding =
      model_map.find_binding(component_id, command_target_id);
  const auto *arm_target =
      model_map.find_target(component_id, command_target_id);
  ASSERT_NE(arm_binding, nullptr);
  ASSERT_NE(arm_target, nullptr);
  const auto arm_group = std::find_if(
      arm_target->model_groups.begin(), arm_target->model_groups.end(),
      [](const deployment::CompositionTargetGroupResolution &group) {
        return group.model_group_role_id.value() == "planning_group";
      });
  ASSERT_NE(arm_group, arm_target->model_groups.end());
  std::vector<std::string> arm_joint_names;
  for (const auto &resource : arm_binding->resources) {
    ASSERT_EQ(resource.coordinates.size(), 1U);
    EXPECT_FALSE(resource.coordinates.front().derived_mimic);
    arm_joint_names.push_back(resource.coordinates.front().compiled_joint_name);
  }
  ASSERT_EQ(arm_joint_names.size(), 6U);

  auto stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  ScopedCurrentDirectory no_ambient_lookup(empty_ambient_root);
  const auto planning_scene_owner = make_roboplan_scene(RoboPlanSceneInput{
      "retained_lite6_cross_consumer",
      std::string(stage.loader_urdf_bytes()),
      std::string(stage.srdf_bytes()), stage.package_paths(),
      retained_joint_limit_rows(retained)});
  auto& planning_scene = *planning_scene_owner;
  const int content_root_fd = ::open(temporary.path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  ASSERT_GE(content_root_fd, 0);
  const auto close_content_root = [content_root_fd](const int*) { ::close(content_root_fd); };
  const std::unique_ptr<const int, decltype(close_content_root)> content_root_guard(
      &content_root_fd, close_content_root);
  auto shared_collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_lite6_cross_consumer", stage.loader_urdf_path(),
      stage.srdf_path(), stage.package_paths(), arm_group->compiled_group_name,
      content_root_fd);
  ManyForgeCollisionEngine collision_engine(
      shared_collision_model, ManyForgeCollisionEngine::make_shared_scene_cache(
                                  shared_collision_model));
  const auto collision_projector =
      RetainedCollisionWorldProjector::create_verified(
          shared_collision_model, *materialized.bundle, model_map, retained);

  auto overlapping_role_map = collision_projector.model_map();
  ASSERT_FALSE(overlapping_role_map.component_bodies.empty());
  const auto existing_body = overlapping_role_map.component_bodies.front();
  auto alias_body = existing_body;
  alias_body.collision_body_role_id =
      core::CollisionBodyRoleId("zz_overlapping_collision_alias");
  overlapping_role_map.component_bodies.push_back(alias_body);
  const auto aliased_projector = RetainedCollisionWorldProjector::create(
      shared_collision_model, std::move(overlapping_role_map));
  const auto semantic_alias = core::make_component_collision_body_id(
      alias_body.controllable_component_id, alias_body.model_instance_id,
      alias_body.collision_body_role_id, alias_body.collision_index);
  const auto physical_body = core::make_component_collision_body_id(
      existing_body.controllable_component_id, existing_body.model_instance_id,
      existing_body.collision_body_role_id, existing_body.collision_index);
  ASSERT_EQ(aliased_projector.component_projection().component_bodies.size(),
            collision_projector.component_projection().component_bodies.size());
  ASSERT_EQ(aliased_projector.component_body_aliases().count(semantic_alias),
            1U);
  EXPECT_EQ(aliased_projector.component_body_aliases().at(semantic_alias),
            physical_body);

  const core::SceneResourceId scene_resource_id("retained-model-obstacle");
  const std::string scene_body_id = "scene/retained-model-obstacle/shape/0";
  std::set<core::CollisionBodyId> component_body_ids;
  std::set<std::string> projected_collision_frames;
  std::size_t projected_geometry_count = 0U;
  for (const auto &body :
       collision_projector.component_projection().component_bodies) {
    ASSERT_EQ(body.owner_kind, core::CollisionOwnerKind::kComponentModelBody);
    ASSERT_FALSE(body.geometries.empty());
    projected_geometry_count += body.geometries.size();
    ASSERT_TRUE(component_body_ids.insert(body.body_id).second);
    ASSERT_TRUE(projected_collision_frames.insert(body.frame_id).second);
  }

  std::set<std::string> retained_collision_frames;
  for (const auto &geometry :
       planning_scene.getCollisionModel().geometryObjects) {
    ASSERT_LT(geometry.parentFrame, planning_scene.getModel().frames.size());
    retained_collision_frames.insert(
        planning_scene.getModel().frames[geometry.parentFrame].name);
  }
  EXPECT_EQ(projected_collision_frames, retained_collision_frames);
  EXPECT_EQ(projected_geometry_count,
            planning_scene.getCollisionModel().geometryObjects.size());

  const auto make_snapshot = [&](const std::uint64_t revision_id,
                                 const double fixture_x_m,
                                 const double fixture_extent_m) {
    const auto logical_scene = make_collision_scene_snapshot(
        materialized.bundle->value().cell_graph.cell_id, revision_id + 1U,
        scene_resource_id, fixture_x_m, fixture_extent_m);
    auto built = collision_projector.project(logical_scene, revision_id, 0,
                                             "retained-lite6-cross-consumer");
    if (!built.ok()) {
      throw std::logic_error(
          "cannot construct retained-model parity snapshot: " +
          core::ErrorJson(built.error()));
    }
    return built.value();
  };

  const Eigen::Vector4d color(0.2, 0.4, 0.8, 1.0);
  const std::string fixture_name = "retained_model_world_fixture";
  const auto add_world_fixture = [&](const double x_m, const double extent_m) {
    Eigen::Matrix4d pose = Eigen::Matrix4d::Identity();
    pose(0, 3) = x_m;
    const auto added = planning_scene.addBoxGeometry(
        fixture_name, "universe", roboplan::Box(extent_m, extent_m, extent_m),
        pose, color);
    ASSERT_TRUE(added.has_value()) << added.error();
  };
  add_world_fixture(10.0, 0.2);
  auto snapshot = make_snapshot(1U, 10.0, 0.2);

  const auto compare_configuration = [&](std::string query_id,
                                         const std::vector<std::string>& names,
                                         const std::vector<double>& values,
                                         const bool expected_collision,
                                         const bool expected_scene_contact = true) {
    ASSERT_EQ(names.size(), values.size());
    Eigen::VectorXd planning_positions =
        Eigen::VectorXd::Zero(planning_scene.getModel().nq);
    for (std::size_t index = 0U; index < names.size(); ++index) {
      const auto joint_id = planning_scene.getModel().getJointId(names[index]);
      ASSERT_LT(joint_id, planning_scene.getModel().idx_qs.size());
      planning_positions[planning_scene.getModel().idx_qs[joint_id]] =
          values[index];
    }
    const bool planning_collision =
        planning_scene.hasCollisions(planning_positions);

    core::CollisionQuery query;
    query.query_id = std::move(query_id);
    query.collision_world_revision = snapshot.revision;
    query.robot_state.joint_names = names;
    query.robot_state.positions_rad = values;
    const auto result =
        collision_engine.check(snapshot, query, core::CollisionPolicySnapshot{},
                               core::CollisionCancellationToken{});
    std::string diagnostic_text;
    for (const auto &[key, value] : result.raw_diagnostics) {
      diagnostic_text += key + "=" + value + ";";
    }
    EXPECT_EQ(result.engine_status, core::CollisionEngineStatus::kOk)
        << diagnostic_text;
    EXPECT_EQ(result.in_collision, planning_collision);
    EXPECT_EQ(result.decision, planning_collision
                                   ? core::CollisionDecisionResult::kFail
                                   : core::CollisionDecisionResult::kPass);
    EXPECT_EQ(planning_collision, expected_collision);
    if (expected_collision) {
      ASSERT_FALSE(result.normalized_pairs.empty());
      bool saw_scene_contact = false;
      for (const auto &pair : result.normalized_pairs) {
        const bool body_a_known = pair.body_a == scene_body_id ||
                                  component_body_ids.count(pair.body_a) == 1U;
        const bool body_b_known = pair.body_b == scene_body_id ||
                                  component_body_ids.count(pair.body_b) == 1U;
        EXPECT_TRUE(body_a_known);
        EXPECT_TRUE(body_b_known);
        saw_scene_contact = saw_scene_contact || pair.body_a == scene_body_id ||
                            pair.body_b == scene_body_id;
      }
      EXPECT_EQ(saw_scene_contact, expected_scene_contact);
    } else {
      EXPECT_TRUE(result.normalized_pairs.empty());
    }
  };

  const std::vector<double> home(arm_joint_names.size(), 0.0);
  const std::vector<double> historical_rest{0.0, -0.785, 0.785, 0.0, 1.57, 0.0};
  compare_configuration("lite6-home", arm_joint_names, home, false);
  compare_configuration("lite6-historical-rest", arm_joint_names,
                        historical_rest, false);

  // With the sole scene fixture ten metres away, this must be a real
  // SRDF-enabled component/component collision, not robot/world coverage.
  const std::vector<double> self_collision{0.0, -2.5, 0.0, 0.0, 2.0, 0.0};
  compare_configuration("lite6-true-self-collision", arm_joint_names, self_collision, true, false);
  ASSERT_EQ(collision_engine.prepare_runtime_query(arm_joint_names),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  ASSERT_EQ(collision_engine.prepare_runtime_snapshot(snapshot),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  const auto runtime_self_collision = collision_engine.check_runtime(
      snapshot, {self_collision, 0, 50'000'000, core::CollisionDistanceRequestMode::kNone, {}});
  ASSERT_EQ(runtime_self_collision.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_EQ(runtime_self_collision.status, core::RuntimeCollisionQueryStatus::kCollision);
  ASSERT_FALSE(runtime_self_collision.collision_pairs.empty());
  for (const auto& observation : runtime_self_collision.collision_pairs) {
    ASSERT_NE(observation.pair, nullptr);
    EXPECT_EQ(component_body_ids.count(observation.pair->body_a), 1U);
    EXPECT_EQ(component_body_ids.count(observation.pair->body_b), 1U);
  }

  const std::string gripper_master =
      compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kJoint,
                      "right_finger_joint");
  compare_configuration("lite6-open-gripper", {gripper_master}, {0.004}, false);

  const auto removed = planning_scene.removeGeometry(fixture_name);
  ASSERT_TRUE(removed.has_value()) << removed.error();
  add_world_fixture(0.0, 4.0);
  snapshot = make_snapshot(2U, 0.0, 4.0);
  compare_configuration("lite6-positive-collision", arm_joint_names, home,
                        true);

  // A gripper-only query must keep the cross-branch mimic finger while
  // excluding pairs between bodies that cannot move in this subgroup.
  // The arm-group engine above would mask a missing mimic dependency because
  // both finger branches also inherit the moving arm's ancestry.
  expect_exact_retained_and_roboplan_mimic_semantics(model_map, planning_scene);
  const std::string gripper_follower =
      compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kJoint, "left_finger_joint");
  const std::string gripper_group =
      compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kSrdfGroup, "lite_gripper");
  const std::set<std::string> finger_frames{
      compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kLink,
                      "lite_gripper_left_finger"),
      compiled_symbol(model_map, deployment::OccurrenceSymbolKind::kLink,
                      "lite_gripper_right_finger"),
  };
  using NamedCollisionPair = std::pair<std::string, std::string>;
  std::set<NamedCollisionPair> expected_finger_world_pairs;
  for (const auto& body : collision_projector.component_projection().component_bodies) {
    if (finger_frames.count(body.frame_id) == 1U) {
      expected_finger_world_pairs.insert(
          {std::min(body.body_id, scene_body_id), std::max(body.body_id, scene_body_id)});
    }
  }
  ASSERT_EQ(expected_finger_world_pairs.size(), 2U);
  std::size_t expected_gripper_pair_count = 0;
  const auto& reference_geometry = planning_scene.getCollisionModel();
  for (const auto& pair : reference_geometry.collisionPairs) {
    const auto& first = reference_geometry.geometryObjects[pair.first];
    const auto& second = reference_geometry.geometryObjects[pair.second];
    const auto& frames = planning_scene.getModel().frames;
    ASSERT_LT(first.parentFrame, frames.size());
    ASSERT_LT(second.parentFrame, frames.size());
    if (finger_frames.count(frames[first.parentFrame].name) == 1U ||
        finger_frames.count(frames[second.parentFrame].name) == 1U) {
      ++expected_gripper_pair_count;
    }
  }
  ASSERT_GT(expected_gripper_pair_count, 0U);
  ASSERT_LT(expected_gripper_pair_count, reference_geometry.collisionPairs.size());
  auto gripper_collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_lite6_gripper_cross_consumer", stage.loader_urdf_path(), stage.srdf_path(),
      stage.package_paths(), gripper_group);
  ManyForgeCollisionEngine gripper_collision_engine(
      gripper_collision_model,
      ManyForgeCollisionEngine::make_shared_scene_cache(gripper_collision_model));
  const std::vector<std::string> gripper_joint_names{gripper_master};
  ASSERT_EQ(gripper_collision_engine.prepare_runtime_query(gripper_joint_names),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  ASSERT_EQ(gripper_collision_engine.prepare_runtime_snapshot(snapshot),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  for (const double opening : {0.0, 0.004}) {
    SCOPED_TRACE("gripper opening " + std::to_string(opening));
    auto positions = Eigen::VectorXd::Zero(planning_scene.getModel().nq).eval();
    const auto master_id = planning_scene.getModel().getJointId(gripper_master);
    positions[planning_scene.getModel().idx_qs[master_id]] = opening;
    planning_scene.setJointPositions(positions);
    EXPECT_NEAR(mimic_expanded_position(planning_scene, gripper_master), opening, 1e-12);
    EXPECT_NEAR(mimic_expanded_position(planning_scene, gripper_follower), opening, 1e-12);
    core::CollisionQuery query;
    query.query_id = "lite6-gripper-subgroup";
    query.collision_world_revision = snapshot.revision;
    query.robot_state.joint_names = gripper_joint_names;
    query.robot_state.positions_rad = {opening};
    const auto ordinary = gripper_collision_engine.check(
        snapshot, query, core::CollisionPolicySnapshot{}, core::CollisionCancellationToken{});
    ASSERT_EQ(ordinary.engine_status, core::CollisionEngineStatus::kOk);
    EXPECT_TRUE(ordinary.in_collision);
    std::set<NamedCollisionPair> ordinary_pairs;
    for (const auto& pair : ordinary.normalized_pairs) {
      ordinary_pairs.emplace(pair.body_a, pair.body_b);
    }
    EXPECT_EQ(ordinary_pairs, expected_finger_world_pairs);
    const auto runtime =
        gripper_collision_engine.check_runtime(snapshot, {query.robot_state.positions_rad,
                                                          0,
                                                          50'000'000,
                                                          core::CollisionDistanceRequestMode::kNone,
                                                          {}});
    ASSERT_EQ(runtime.engine_status, core::CollisionEngineStatus::kOk);
    EXPECT_EQ(runtime.status, core::RuntimeCollisionQueryStatus::kCollision);
    std::set<NamedCollisionPair> runtime_pairs;
    for (const auto& observation : runtime.collision_pairs) {
      ASSERT_NE(observation.pair, nullptr);
      runtime_pairs.emplace(observation.pair->body_a, observation.pair->body_b);
    }
    EXPECT_EQ(runtime_pairs, expected_finger_world_pairs);
    EXPECT_EQ(gripper_collision_engine.internal_last_query_mechanism_counters()
                  .active_collision_pair_count,
              expected_gripper_pair_count);
    // OD-358: a measured colliding pair carries the unit body_a -> body_b
    // normal of its deepest geometry pair.
    const auto measured =
        gripper_collision_engine.check_runtime(snapshot, {query.robot_state.positions_rad,
                                                          0,
                                                          50'000'000,
                                                          core::CollisionDistanceRequestMode::kAllCollidingPairs,
                                                          {}});
    if (measured.engine_status == core::CollisionEngineStatus::kOk) {
      for (const auto& observation : measured.collision_pairs) {
        if (!observation.signed_clearance_m || !observation.normal_a_to_b) continue;
        const auto& normal = *observation.normal_a_to_b;
        EXPECT_NEAR(std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] +
                              normal[2] * normal[2]),
                    1.0, 1e-9);
      }
    }
  }

  const auto carrier_frame = std::find_if(
      arm_target->frames.begin(), arm_target->frames.end(),
      [&](const deployment::CompositionTargetFrameResolution &frame) {
        const auto *component_frame =
            std::get_if<deployment::CompositionComponentModelFrame>(&frame.frame);
        return component_frame != nullptr &&
               core::ProgramFrameReferenceDTO{
                   component_frame->controllable_component_id,
                   component_frame->frame_role_id} ==
                   core::ProgramFrameReferenceDTO{component_id,
                                                  core::FrameRoleId("tcp")};
      });
  ASSERT_NE(carrier_frame, arm_target->frames.end());
  const auto *carrier = std::get_if<deployment::CompositionComponentModelFrame>(
      &carrier_frame->frame);
  ASSERT_NE(carrier, nullptr);

  const auto collision_target = std::find_if(
      collision_projector.model_map().targets.begin(),
      collision_projector.model_map().targets.end(),
      [&](const RetainedCollisionModelMapInput::Target &candidate) {
        return candidate.controllable_component_id == component_id &&
               candidate.command_target_id == command_target_id;
      });
  ASSERT_NE(collision_target, collision_projector.model_map().targets.end());
  ASSERT_FALSE(collision_target->bodies.empty());
  auto exact_carrier_candidates = collision_target->bodies;
  auto exact_carrier_body = collision_target->bodies.front();
  exact_carrier_body.collision_body_role_id =
      core::CollisionBodyRoleId("exact_carrier_collision");
  exact_carrier_body.collision_index = 0U;
  exact_carrier_body.compiled_frame_name = carrier->compiled_frame_name;
  exact_carrier_candidates.push_back(exact_carrier_body);
  auto exact_carrier_alias = exact_carrier_body;
  exact_carrier_alias.collision_body_role_id =
      core::CollisionBodyRoleId("zz_exact_carrier_alias");
  exact_carrier_candidates.push_back(exact_carrier_alias);
  const auto exact_carrier_parent =
      ManyForgeCollisionEngine::resolve_retained_carried_object_parent(
          shared_collision_model, carrier->compiled_frame_name,
          exact_carrier_candidates);
  ASSERT_TRUE(exact_carrier_parent.ok())
      << core::ErrorJson(exact_carrier_parent.error());
  EXPECT_EQ(exact_carrier_parent.value().compiled_parent_frame_name,
            carrier->compiled_frame_name);
  EXPECT_EQ(exact_carrier_parent.value().parent_body_id,
            core::make_component_collision_body_id(
                exact_carrier_body.controllable_component_id,
                exact_carrier_body.model_instance_id,
                exact_carrier_body.collision_body_role_id,
                exact_carrier_body.collision_index));

  core::LogicalSceneSnapshotDTO carried_scene = make_collision_scene_snapshot(
      materialized.bundle->value().cell_graph.cell_id, 4U,
      core::SceneResourceId("carried-part"), 0.0, 0.02);
  carried_scene.objects.push_back(core::SceneObjectSnapshotDTO{
      core::SceneResourceId("support-table"),
      {core::BoxShapeDTO{{0.5, 0.5, 0.05}}},
      core::CellFixedSceneObjectPlacementDTO{
          materialized.bundle->value().cell_graph.cell_id,
          {{10.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}},
      },
      std::nullopt,
  });
  carried_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          carried_scene);
  auto detached_policy_result =
      collision_projector.project_effective_policy(carried_scene, 2U);
  ASSERT_TRUE(detached_policy_result.ok())
      << core::ErrorJson(detached_policy_result.error());
  // The projected base policy never holds collision rules: the kernel installs
  // a move's rules at admission.
  EXPECT_TRUE(detached_policy_result.value().contact_rules.empty());
  // While detached, the part is cell-fixed: a static body like the table and
  // the component bodies no dynamic coordinate moves. Two static bodies are
  // never checked against each other.
  const auto &detached_static = detached_policy_result.value().static_body_ids;
  EXPECT_TRUE(std::is_sorted(detached_static.begin(), detached_static.end()));
  EXPECT_TRUE(std::binary_search(detached_static.begin(), detached_static.end(),
                                 "scene/carried-part/shape/0"));
  EXPECT_TRUE(std::binary_search(detached_static.begin(), detached_static.end(),
                                 "scene/support-table/shape/0"));
  EXPECT_TRUE(detached_policy_result.value().static_pair(
      {"scene/carried-part/shape/0", "scene/support-table/shape/0"}));
  EXPECT_TRUE(std::any_of(detached_static.begin(), detached_static.end(),
                          [&](const auto &body) {
                            return component_body_ids.count(body) == 1U;
                          }));
  {
    // OD-376: 200 more cell-fixed objects add 200 static bodies, never their
    // pairs, and the projected policy is deterministic.
    auto crowded_scene = carried_scene;
    for (int index = 0; index < 200; ++index) {
      crowded_scene.objects.push_back(core::SceneObjectSnapshotDTO{
          core::SceneResourceId("fixed-" +
                                std::to_string(1000 + index).substr(1U)),
          {core::BoxShapeDTO{{0.01, 0.01, 0.01}}},
          core::CellFixedSceneObjectPlacementDTO{
              materialized.bundle->value().cell_graph.cell_id,
              {{2.0 + 0.05 * index, 3.0, 0.0}, {0.0, 0.0, 0.0, 1.0}},
          },
          std::nullopt,
      });
    }
    std::sort(crowded_scene.objects.begin(), crowded_scene.objects.end(),
              [](const auto &left, const auto &right) {
                return left.scene_resource_id < right.scene_resource_id;
              });
    crowded_scene.revision.content_hash =
        core::logical_scene_identity::ComputeLogicalSceneContentHash(
            crowded_scene);
    const auto first =
        collision_projector.project_effective_policy(crowded_scene, 2U);
    const auto second =
        collision_projector.project_effective_policy(crowded_scene, 2U);
    ASSERT_TRUE(first.ok()) << core::ErrorJson(first.error());
    ASSERT_TRUE(second.ok()) << core::ErrorJson(second.error());
    EXPECT_EQ(first.value().static_body_ids.size(),
              detached_static.size() + 200U);
    EXPECT_EQ(first.value(), second.value());
    EXPECT_NE(first.value().revision.content_hash,
              detached_policy_result.value().revision.content_hash);
  }
  core::CarriedObjectAttachmentDTO attachment{
      core::CarriedObjectAttachmentId("carried-part-attachment"),
      core::CarriedObjectAttachmentRevision(std::string(kZeroDigest)),
      core::SceneResourceId("carried-part"),
      component_id,
      command_target_id,
      core::ComponentSceneFrameRefDTO{
          component_id,
          carrier->model_instance_id,
          core::FrameRoleId("tcp"),
      },
      {{0.0, 0.0, 0.04}, {0.0, 0.0, 0.0, 1.0}},
      {core::CollisionBodyRoleId("arm_collision")},
  };
  attachment.carried_object_attachment_revision =
      core::logical_scene_identity::ComputeCarriedObjectAttachmentRevision(
          attachment);
  carried_scene.objects.front().placement =
      core::CarriedSceneObjectPlacementDTO{
          attachment.carried_object_attachment_id,
          attachment.carried_object_attachment_revision,
      };
  carried_scene.carried_object_attachments = {attachment};
  carried_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          carried_scene);
  ASSERT_TRUE(carried_scene.locally_valid());

  auto carried_world_result = collision_projector.project(
      carried_scene, 3U, 0, "retained-lite6-cross-consumer");
  ASSERT_TRUE(carried_world_result.ok())
      << core::ErrorJson(carried_world_result.error());
  const auto &carried_world = carried_world_result.value();
  const auto carried_body =
      std::find_if(carried_world.bodies.begin(), carried_world.bodies.end(),
                   [](const core::CollisionWorldBody &body) {
                     return body.body_id == "scene/carried-part/shape/0";
                   });
  ASSERT_NE(carried_body, carried_world.bodies.end());
  ASSERT_TRUE(carried_body->parent_body_id.has_value());
  EXPECT_EQ(component_body_ids.count(*carried_body->parent_body_id), 1U);
  EXPECT_NE(carried_body->frame_id,
            collision_projector.model_map().compiled_cell_frame_name);

  // A `continuous` pose source keeps provider evidence on a carried object:
  // it projects exactly like the carried object, never as a fresh obstacle.
  core::LogicalSceneSnapshotDTO observed_carried_scene = carried_scene;
  observed_carried_scene.objects.front().provider_evidence =
      core::SceneObjectProviderEvidenceDTO{
          core::ProviderInstanceId("isaac.pose.observer"),
          core::ProviderManifestId("manyforge.provider.logical_scene"),
          core::ProviderManifestRevision("sha256:" + std::string(64U, 'b')),
          "sha256:" + std::string(64U, 'a')};
  observed_carried_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          observed_carried_scene);
  auto observed_carried_world = collision_projector.project(
      observed_carried_scene, 3U, 0, "retained-lite6-cross-consumer");
  ASSERT_TRUE(observed_carried_world.ok())
      << core::ErrorJson(observed_carried_world.error());
  const auto observed_body = std::find_if(
      observed_carried_world.value().bodies.begin(),
      observed_carried_world.value().bodies.end(),
      [](const core::CollisionWorldBody &body) {
        return body.body_id == "scene/carried-part/shape/0";
      });
  ASSERT_NE(observed_body, observed_carried_world.value().bodies.end());
  EXPECT_EQ(observed_body->parent_body_id, carried_body->parent_body_id);
  EXPECT_EQ(observed_body->pose, carried_body->pose);

  auto carried_policy_result =
      collision_projector.project_effective_policy(carried_scene, 2U);
  ASSERT_TRUE(carried_policy_result.ok())
      << core::ErrorJson(carried_policy_result.error());
  const auto &carried_policy = carried_policy_result.value();
  ASSERT_EQ(
      carried_policy.allowed_touch_link_pairs.size(),
      arm_target->collision_bodies.front().compiled_link_names.size());
  for (const auto &pair : carried_policy.allowed_touch_link_pairs) {
    EXPECT_TRUE(pair.body_a == carried_body->body_id ||
                pair.body_b == carried_body->body_id);
  }
  EXPECT_TRUE(carried_policy.contact_rules.empty());
  // A carried object is never static: its pairs with the table are checked.
  EXPECT_FALSE(std::binary_search(carried_policy.static_body_ids.begin(),
                                  carried_policy.static_body_ids.end(),
                                  carried_body->body_id));
  EXPECT_TRUE(std::binary_search(carried_policy.static_body_ids.begin(),
                                 carried_policy.static_body_ids.end(),
                                 "scene/support-table/shape/0"));
  EXPECT_FALSE(carried_policy.static_pair(
      {carried_body->body_id, "scene/support-table/shape/0"}));

  {
    // OD-372: the arm holds an object on a frame of a tool mounted on it (a
    // generated tool's spring slider): the carrier frame and touch roles
    // resolve to the tool's own frame and bodies, and the exact-body branch
    // parents the object to the slider body on the carrier link.
    auto mounted_map = collision_projector.model_map();
    auto slider = mounted_map.component_bodies.front();
    // The tool owns its compiled link: one compiled collision frame never
    // carries bodies of two components, so the arm keeps none on it.
    std::erase_if(mounted_map.component_bodies, [&](const auto &body) {
      return body.compiled_frame_name == slider.compiled_frame_name;
    });
    slider.controllable_component_id = core::ControllableComponentId("tube_holder");
    slider.model_instance_id = core::ModelInstanceId("tube_holder.model");
    slider.collision_body_role_id = core::CollisionBodyRoleId("holder_rod");
    slider.collision_index = 0U;
    mounted_map.component_bodies.push_back(slider);
    mounted_map.component_frames.push_back({slider.controllable_component_id,
                                            slider.model_instance_id, slider.model_revision,
                                            core::FrameRoleId("holder_rod"),
                                            slider.compiled_frame_name});
    const auto mounted_projector =
        RetainedCollisionWorldProjector::create(shared_collision_model, std::move(mounted_map));
    auto slider_scene = carried_scene;
    auto &on_slider = slider_scene.carried_object_attachments.front();
    on_slider.carrier_frame_ref = core::ComponentSceneFrameRefDTO{
        slider.controllable_component_id, slider.model_instance_id,
        core::FrameRoleId("holder_rod")};
    on_slider.touch_body_roles = {core::CollisionBodyRoleId("holder_rod")};
    on_slider.carried_object_attachment_revision =
        core::logical_scene_identity::ComputeCarriedObjectAttachmentRevision(on_slider);
    std::get<core::CarriedSceneObjectPlacementDTO>(slider_scene.objects.front().placement)
        .carried_object_attachment_revision = on_slider.carried_object_attachment_revision;
    slider_scene.revision.content_hash =
        core::logical_scene_identity::ComputeLogicalSceneContentHash(slider_scene);
    ASSERT_TRUE(slider_scene.locally_valid());
    const auto slider_body_id = mounted_projector.component_body_aliases().at(
        core::make_component_collision_body_id(slider.controllable_component_id,
                                               slider.model_instance_id,
                                               slider.collision_body_role_id,
                                               slider.collision_index));
    const auto slider_world =
        mounted_projector.project(slider_scene, 3U, 0, "retained-lite6-cross-consumer");
    ASSERT_TRUE(slider_world.ok()) << core::ErrorJson(slider_world.error());
    const auto tube = std::find_if(
        slider_world.value().bodies.begin(), slider_world.value().bodies.end(),
        [](const core::CollisionWorldBody &body) {
          return body.body_id == "scene/carried-part/shape/0";
        });
    ASSERT_NE(tube, slider_world.value().bodies.end());
    EXPECT_EQ(tube->parent_body_id, std::optional(slider_body_id));
    EXPECT_EQ(tube->frame_id, slider.compiled_frame_name);
    const auto slider_policy = mounted_projector.project_effective_policy(slider_scene, 2U);
    ASSERT_TRUE(slider_policy.ok()) << core::ErrorJson(slider_policy.error());
    EXPECT_EQ(slider_policy.value().allowed_touch_link_pairs,
              (std::vector<core::CollisionPairId>{
                  std::min(slider_body_id, tube->body_id) == slider_body_id
                      ? core::CollisionPairId{slider_body_id, tube->body_id}
                      : core::CollisionPairId{tube->body_id, slider_body_id}}));
  }

  core::CollisionQuery carried_query;
  carried_query.query_id = "lite6-carried-object-ingestion";
  carried_query.collision_world_revision = carried_world.revision;
  carried_query.robot_state.joint_names = arm_joint_names;
  carried_query.robot_state.positions_rad = home;
  const auto carried_result =
      collision_engine.check(carried_world, carried_query, carried_policy,
                             core::CollisionCancellationToken{});
  EXPECT_EQ(carried_result.engine_status, core::CollisionEngineStatus::kOk);

  core::LogicalSceneSnapshotDTO no_touch_scene = carried_scene;
  no_touch_scene.carried_object_attachments.front().touch_body_roles.clear();
  no_touch_scene.carried_object_attachments.front()
      .carried_object_attachment_revision =
      core::logical_scene_identity::ComputeCarriedObjectAttachmentRevision(
          no_touch_scene.carried_object_attachments.front());
  auto &no_touch_placement = std::get<core::CarriedSceneObjectPlacementDTO>(
      no_touch_scene.objects.front().placement);
  no_touch_placement.carried_object_attachment_revision =
      no_touch_scene.carried_object_attachments.front()
          .carried_object_attachment_revision;
  no_touch_scene.revision.revision_id = 5U;
  no_touch_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          no_touch_scene);
  auto no_touch_world = collision_projector.project(
      no_touch_scene, 4U, 0, "retained-lite6-cross-consumer");
  ASSERT_TRUE(no_touch_world.ok()) << core::ErrorJson(no_touch_world.error());
  EXPECT_NE(no_touch_world.value().revision.content_hash,
            carried_world.revision.content_hash);

  const auto initial_publish_scene = make_collision_scene_snapshot(
      materialized.bundle->value().cell_graph.cell_id, 2U,
      core::SceneResourceId("carried-part"), 0.0, 0.02);
  std::int64_t publisher_lease_clock = 6'000'000'010;
  auto publisher_result = RetainedCollisionWorldPublisher::create(
      collision_projector, "retained-lite6-publisher", initial_publish_scene,
      10, [&publisher_lease_clock] { return publisher_lease_clock++; });
  ASSERT_TRUE(publisher_result.ok()) << core::ErrorJson(publisher_result.error());
  const auto publisher = publisher_result.value();
  const auto initial_world = publisher->snapshot();
  ASSERT_NE(initial_world, nullptr);
  EXPECT_EQ(initial_world, publisher->snapshot());
  EXPECT_EQ(initial_world->revision.revision_id, 1U);
  EXPECT_FALSE(initial_world->bodies.back().parent_body_id.has_value());
  const auto initial_inventory =
      publisher->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(initial_inventory.has_value());
  ASSERT_TRUE(initial_inventory->projection_binding.valid());
  EXPECT_EQ(initial_inventory->projection_binding.projection_revision
                .retained_bundle_id,
            materialized.bundle->retained_bundle_id());
  EXPECT_EQ(
      initial_inventory->projection_binding.projection_revision.graph_revision,
      materialized.bundle->value().cell_graph.graph_revision);
  EXPECT_EQ(initial_inventory->bundle.world, initial_world);

  const core::ProjectionLeaseId operation_lease("operation.native.lease.1");
  const auto retained_inventory =
      publisher->retain_scene_snapshot_lease_inventory(operation_lease);
  ASSERT_TRUE(retained_inventory.has_value());
  EXPECT_EQ(retained_inventory->projection_binding.projection_lease_id,
            operation_lease);
  EXPECT_EQ(retained_inventory->captured_at_ns, 6'000'000'010);
  EXPECT_EQ(retained_inventory->bundle.world, initial_world);

  auto attached_publication = publisher->publish(carried_scene, 20);
  ASSERT_TRUE(attached_publication.ok())
      << core::ErrorJson(attached_publication.error());
  EXPECT_EQ(attached_publication.value().revision_id, 2U);
  EXPECT_EQ(initial_world->revision.revision_id, 1U);
  const auto advanced_inventory =
      publisher->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(advanced_inventory.has_value());
  EXPECT_NE(advanced_inventory->bundle.world, initial_world);
  EXPECT_EQ(advanced_inventory->bundle.world->revision.revision_id, 2U);
  // The publisher keeps no lease: an earlier retained inventory still holds
  // its own world, and a new retention reads the latest publication.
  EXPECT_EQ(retained_inventory->bundle.world, initial_world);
  const auto later_retention =
      publisher->retain_scene_snapshot_lease_inventory(operation_lease);
  ASSERT_TRUE(later_retention.has_value());
  EXPECT_EQ(later_retention->bundle.world, advanced_inventory->bundle.world);
  const auto published_runtime =
      publisher->published_runtime_collision_query_bundle();
  ASSERT_NE(published_runtime, nullptr);
  ASSERT_NE(published_runtime->world, nullptr);
  ASSERT_NE(published_runtime->policy, nullptr);
  EXPECT_TRUE(published_runtime->lookup_order_valid);
  EXPECT_TRUE(published_runtime->distance_selection_order_valid);
  EXPECT_EQ(published_runtime->policy->allowed_touch_link_pairs,
            carried_policy.allowed_touch_link_pairs);

  // The latest scene is always published: no revision ordering is enforced.
  auto republished = publisher->publish(initial_publish_scene, 30);
  ASSERT_TRUE(republished.ok()) << core::ErrorJson(republished.error());
  EXPECT_EQ(republished.value().revision_id, 3U);
  EXPECT_EQ(publisher->published_collision_world_revision().revision_id, 3U);
  EXPECT_FALSE(publisher->snapshot()->bodies.back().parent_body_id.has_value());

  // OD-649: with an occupancy map every world holds the map's body and its
  // source. A map update never passes through the publisher: the world and
  // scene revisions stay, and each query reads the map itself, so the
  // runtime tick neither rebuilds nor rebinds its scene. The source reads
  // the map component's gated control: a Load's empty view reaches the tick
  // at once.
  {
    // Over a real map core: its revisions and pins are the adapter's.
    class MapControl final : public IOccupancyMapControl {
     public:
      MapControl() {
        occupancy_map::Config config;
        config.frame = frame_;
        config.resolution_m = 0.05;
        config.min_m = {-6.0, -6.0, -6.0};
        config.max_m = {6.0, 6.0, 6.0};
        config.max_nodes = 1U << 20U;
        config.max_snapshots = 4U;
        auto created = occupancy_map::Map::Create(config);
        if (!std::holds_alternative<std::unique_ptr<occupancy_map::Map>>(created)) {
          throw std::runtime_error("occupancy map refused its configuration");
        }
        map_ = std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created));
        updater_.emplace(*map_, occupancy_map::SensorConfig{10.0});
      }
      /// One occupied voxel at `point`, published at once: the next revision.
      occupancy_map::Error publish(const occupancy_map::Point &point) {
        stamp_ns_ += 1'000'000;
        const std::array<occupancy_map::Point, 1> points{point};
        const auto inserted = updater_->Insert({0.0, 0.0, 0.9}, points, {}, stamp_ns_);
        if (inserted != occupancy_map::Error::kNone) return inserted;
        return map_->PublishDue(stamp_ns_);
      }
      [[nodiscard]] OccupancyMapView Read() const noexcept override {
        return incarnation_ == 0U ? OccupancyMapView{0U, map_->Read()}
                                  : OccupancyMapView{incarnation_, Empty()};
      }
      [[nodiscard]] std::uint64_t Incarnation() const noexcept override { return incarnation_; }
      [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override { return 1U << 20U; }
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
      // A committed Load: Empty() from now on (the owner has not yet
      // published its empty revision).
      void Install() override { ++incarnation_; }
      void AfterCommit() noexcept override {}
      void Retire() override {}

     private:
      std::string frame_{"cell"};
      std::unique_ptr<occupancy_map::Map> map_;
      std::optional<occupancy_map::Updater> updater_;  // Before the map goes.
      std::int64_t stamp_ns_ = 1'000'000'000;
      std::uint64_t incarnation_ = 0U;
    };
    const core::ControllableComponentId map_id("occupancy");
    const auto control = std::make_shared<MapControl>();
    const OccupancyMapCollisionSourceOwner source_owner(control, {});
    const auto source = source_owner.source();
    std::int64_t map_clock = 7'000'000'000;
    auto mapped_result = RetainedCollisionWorldPublisher::create(
        collision_projector, "retained-lite6-mapped-publisher", initial_publish_scene, 10,
        [&map_clock] { return map_clock++; }, core::OccupancyMapDeclaration{map_id, source});
    ASSERT_TRUE(mapped_result.ok()) << core::ErrorJson(mapped_result.error());
    const auto mapped_publisher = mapped_result.value();
    const auto mapped_world = mapped_publisher->snapshot();
    ASSERT_NE(mapped_world, nullptr);
    EXPECT_EQ(mapped_world->occupancy_map_count, 1);
    EXPECT_EQ(mapped_world->occupancy_map_source, source);
    EXPECT_TRUE(std::any_of(mapped_world->bodies.begin(), mapped_world->bodies.end(),
                            [&](const core::CollisionWorldBody &body) {
                              return body.body_id == core::make_occupancy_collision_body_id(map_id);
                            }));
    EXPECT_NE(mapped_world->revision.content_hash, initial_world->revision.content_hash);
    const auto before = mapped_publisher->current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(before.has_value());

    ManyForgeCollisionEngine tick_engine(
        shared_collision_model,
        ManyForgeCollisionEngine::make_shared_scene_cache(shared_collision_model));
    ASSERT_EQ(tick_engine.prepare_runtime_query(arm_joint_names),
              core::RuntimeCollisionQueryPrepareStatus::kReady);
    const auto tick = [&] {
      return tick_engine.check_runtime(
          *mapped_world, {home, 0, 50'000'000, core::CollisionDistanceRequestMode::kNone, {}});
    };
    const auto empty = tick();
    EXPECT_EQ(empty.engine_status, core::CollisionEngineStatus::kOk);
    EXPECT_EQ(empty.occupancy_map_revision, std::optional<std::uint64_t>(0U));
    const auto builds = tick_engine.internal_prepared_scene_build_count();
    const auto *scene = tick_engine.internal_prepared_scene_identity();

    // Two map updates: nothing is published, the tick reads each.
    for (const std::uint64_t revision : {1U, 2U}) {
      // Far from the robot: present, never touched.
      ASSERT_EQ(control->publish({3.0 + static_cast<double>(revision), 3.0, 3.0}),
                occupancy_map::Error::kNone);
      EXPECT_EQ(mapped_publisher->snapshot(), mapped_world);
      EXPECT_EQ(mapped_publisher->published_collision_world_revision().revision_id, 1U);
      const auto updated = tick();
      EXPECT_EQ(updated.engine_status, core::CollisionEngineStatus::kOk);
      EXPECT_EQ(updated.occupancy_map_revision, std::optional<std::uint64_t>(revision));
    }
    EXPECT_EQ(tick_engine.internal_prepared_scene_build_count(), builds);
    EXPECT_EQ(tick_engine.internal_prepared_scene_identity(), scene);
    const auto after = mapped_publisher->current_scene_snapshot_lease_inventory();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->projection_binding.projection_revision.scene_revision,
              before->projection_binding.projection_revision.scene_revision);
    EXPECT_EQ(after->bundle.world, mapped_world);

    // A Load: the control's view is empty at once (revision 0), while its
    // map still holds revision 2; the tick checks the view.
    control->Install();
    const auto loading = tick();
    EXPECT_EQ(loading.engine_status, core::CollisionEngineStatus::kOk);
    EXPECT_EQ(loading.occupancy_map_revision, std::optional<std::uint64_t>(0U));

    // A scene publication keeps the map.
    const auto scene_again = mapped_publisher->publish(carried_scene, 20);
    ASSERT_TRUE(scene_again.ok()) << core::ErrorJson(scene_again.error());
    EXPECT_EQ(scene_again.value().revision_id, 2U);
    EXPECT_EQ(mapped_publisher->snapshot()->occupancy_map_count, 1);
    EXPECT_EQ(mapped_publisher->snapshot()->occupancy_map_source, source);

    // A Load without the map: what the publication lets go of (the previous
    // inventory's world, the superseded bundle) holds the source and comes
    // out to the caller, who drops it after its own locks; the publisher
    // keeps no world of the old map.
    {
      auto displaced = mapped_publisher->set_occupancy_map(std::nullopt);
      ASSERT_TRUE(displaced.has_value());
      EXPECT_EQ(displaced->source, source);
      RetainedCollisionWorldPublisher::Released released;
      const auto unmapped = mapped_publisher->publish(carried_scene, 30, released);
      ASSERT_TRUE(unmapped.ok()) << core::ErrorJson(unmapped.error());
      EXPECT_EQ(mapped_publisher->snapshot()->occupancy_map_source, nullptr);
      const auto inventory = mapped_publisher->current_scene_snapshot_lease_inventory();
      ASSERT_TRUE(inventory.has_value());
      EXPECT_EQ(inventory->bundle.world->occupancy_map_source, nullptr);
      const auto holds_source = [&](const auto &world) {
        return world && world->occupancy_map_source == source;
      };
      EXPECT_TRUE(std::any_of(released.worlds.begin(), released.worlds.end(), holds_source));
      EXPECT_TRUE(std::any_of(released.bundles.begin(), released.bundles.end(),
                              [&](const auto &bundle) { return bundle && holds_source(bundle->world); }));
      const auto holders = source.use_count();
      released = {};
      EXPECT_LT(source.use_count(), holders);
    }

    // A map needs its source.
    EXPECT_FALSE(RetainedCollisionWorldPublisher::create(
                     collision_projector, "retained-lite6-unsourced-publisher",
                     initial_publish_scene, 10, [&map_clock] { return map_clock++; },
                     core::OccupancyMapDeclaration{map_id, nullptr})
                     .ok());
  }

  // Keep the same runtime session armed across the scene edits. Its engine
  // has an independent query context, sharing only the projector's model.
  core::FakeClock clock;
  core::ManualScheduler scheduler;
  const auto empty_scene = *make_projection_runtime_shadow_snapshot(
      materialized.bundle->value().cell_graph.cell_id).shared();
  const core::ProjectionExecutionHostBindingDTO mesh_binding{
      core::CapabilityProviderBindingId("lite6_joint_planner_binding"),
      core::CapabilityProviderBindingRevision("planner-binding-revision"),
      core::RuntimeUnitId("execution-host"),
      core::RuntimeEpoch("execution-host-epoch-1")};
  auto mesh_projection_result = RetainedPlannerSceneProjection::CreateInitialized(
      collision_projector, products.planning_collision_model, mesh_binding, empty_scene,
      RetainedPlannerSceneProjectionConfig{"retained-lite6-active-mesh", 2U, std::nullopt},
      [&clock] { return clock.now(); });
  ASSERT_TRUE(mesh_projection_result.ok()) << core::ErrorJson(mesh_projection_result.error());
  const auto mesh_projection = mesh_projection_result.value();
  const auto mesh_model = mesh_projection->collision_shared_model();
  auto runtime_engine = std::make_shared<ManyForgeCollisionEngine>(
      mesh_model, ManyForgeCollisionEngine::make_shared_scene_cache(mesh_model));
  std::vector<std::size_t> indices(home.size());
  std::iota(indices.begin(), indices.end(), std::size_t{0});
  core::RuntimeCollisionQuerySession session(
      {arm_joint_names, arm_joint_names, home, std::move(indices), {}},
      *mesh_projection, runtime_engine, 100'000'000);
  // prepare() binds the policy slot acquire_bundle() reads, so the initial
  // bundle comes from the publisher, as in the Kernel.
  const auto initial_bundle = mesh_projection->published_runtime_collision_query_bundle();
  ASSERT_NE(initial_bundle, nullptr);
  const auto prepare_error = session.prepare(initial_bundle);
  ASSERT_FALSE(prepare_error.has_value()) << core::ErrorJson(*prepare_error);

  const auto body_id = core::CollisionBodyId("scene/new-mesh/shape/0");
  struct Tick {
    core::RuntimeCollisionTickStatus status;
    core::CollisionEngineStatus engine_status;
    bool mesh_collision;
  };
  std::vector<Tick> ticks;
  constexpr core::Duration period = 50'000'000;
  core::RuntimeCollisionMonitor monitor{
      clock, scheduler, {period},
      [&] {
        const auto result = session.tick(session.acquire_bundle(), home, clock.now(), clock.now());
        ticks.push_back({result.status, result.engine_status,
                         result.pair && (result.pair->body_a == body_id || result.pair->body_b == body_id)});
        return core::Result<void>::Ok();
      },
      [&] { return ticks.back().status == core::RuntimeCollisionTickStatus::kClear; }};
  const auto tick = [&] {
    clock.advance(period);
    scheduler.advance_to(clock.now());
  };
  // A synchronous read (snapshot()) publishes the new base world at once;
  // the session's policy slot follows on the projection's builder pass
  // (publish_runtime_collision_policies), and until then the monitor keeps
  // the previous complete world. Wait for that pass before ticking.
  const auto await_session_world = [&](const core::CollisionWorldSnapshotPtr& world) {
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
         std::chrono::steady_clock::now() < deadline;
         std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
      const auto bundle = session.acquire_bundle();
      if (bundle && bundle->world == world) return true;
    }
    return false;
  };
  monitor.start();
  tick();
  ASSERT_EQ(ticks.size(), 1U);
  ASSERT_EQ(ticks.back().status, core::RuntimeCollisionTickStatus::kClear);

  // Two perpendicular mesh surfaces cross the robot when placed at its
  // base. The first publication puts them far outside the work envelope.
  const std::string mesh = R"(v 0 -2 -1
v 0 2 -1
v 0 2 2
v 0 -2 2
v -2 0 -1
v 2 0 -1
v 2 0 2
v -2 0 2
f 1 2 3
f 1 3 4
f 5 6 7
f 5 7 8
)";
  const auto digest = deployment::sha256_digest(mesh);
  const auto store = temporary.path() / "raw-artifacts" / "sha256";
  ASSERT_TRUE(std::filesystem::create_directories(store));
  {
    std::ofstream artifact(store / (digest.substr(std::string_view("sha256:").size()) + ".blob"),
                           std::ios::binary);
    artifact << mesh;
    artifact.close();
    ASSERT_TRUE(artifact.good());
  }
  auto mesh_scene = make_collision_scene_snapshot(
      empty_scene.cell_id, 2U, core::SceneResourceId("new-mesh"), 10.0, 0.02);
  mesh_scene.objects.front().collision_shapes = {
      core::MeshShapeDTO{"meshes/runtime-added.obj", {0.8, 1.1, 0.9}, digest}};
  mesh_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(mesh_scene);
  const auto apply_mesh_edit = [&](const core::LogicalSceneSnapshotDTO& prior,
                                   const core::LogicalSceneSnapshotDTO& successor,
                                   const char* request_key) {
    const auto revision = [&](const core::LogicalSceneSnapshotDTO& scene) {
      return core::ProjectionRevisionDTO{
          materialized.bundle->retained_bundle_id(),
          materialized.bundle->value().cell_graph.graph_revision, scene.revision};
    };
    return mesh_projection->ApplyTransaction(core::SceneTransactionDTO{
        core::TestRequestKey(request_key), {}, successor.transaction_sequence,
        revision(prior), revision(successor), core::ContentDigest(std::string(kZeroDigest)),
        core::ResolvedUpsertSceneObjectDTO{successor.objects.front()},
        core::ContentDigest(std::string(kZeroDigest))});
  };
  const auto added = apply_mesh_edit(empty_scene, mesh_scene, "runtime-add-mesh");
  ASSERT_EQ(added.result, core::ProjectionCommitResultStateDTO::kCommitted);
  // The synchronous reader runs the same build as the scene worker, so
  // these checks need no worker timing assumptions.
  const auto added_world = mesh_projection->snapshot();
  ASSERT_NE(added_world, nullptr);
  ASSERT_NE(std::find_if(added_world->bodies.begin(), added_world->bodies.end(),
                         [&](const auto& body) { return body.body_id == body_id; }),
            added_world->bodies.end());
  ASSERT_TRUE(await_session_world(added_world));
  tick();
  ASSERT_EQ(ticks.size(), 2U);
  EXPECT_EQ(ticks.back().engine_status, core::CollisionEngineStatus::kOk);
  ASSERT_EQ(ticks.back().status, core::RuntimeCollisionTickStatus::kClear);

  auto collision_scene = mesh_scene;
  auto& placement = std::get<core::CellFixedSceneObjectPlacementDTO>(
      collision_scene.objects.front().placement);
  placement.pose_in_cell.position_m.x_m = 0.0;
  ++collision_scene.revision.revision_id;
  ++collision_scene.transaction_sequence;
  ++collision_scene.topology_epoch;
  collision_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(collision_scene);
  const auto moved = apply_mesh_edit(mesh_scene, collision_scene, "runtime-move-mesh");
  ASSERT_EQ(moved.result, core::ProjectionCommitResultStateDTO::kCommitted);
  const auto moved_world = mesh_projection->snapshot();
  ASSERT_NE(moved_world, nullptr);
  EXPECT_GT(moved_world->revision.revision_id, added_world->revision.revision_id);
  ASSERT_TRUE(await_session_world(moved_world));
  tick();
  ASSERT_EQ(ticks.size(), 3U);
  EXPECT_EQ(ticks.back().engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_EQ(ticks.back().status, core::RuntimeCollisionTickStatus::kCollision);
  EXPECT_TRUE(ticks.back().mesh_collision);
  tick();
  EXPECT_EQ(ticks.size(), 3U);
}

TEST(RetainedProductCrossConsumer,
     PlannerSceneProjectionCommitsLeasesAndRebuildsExactSnapshots) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));

  const auto materialized = deployment::test::
      materialize_lite6_ros2_control_retained_consumer_fixture(package_root);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &products = materialized.bundle->value().compiled_products;
  ASSERT_EQ(products.symbol_role_maps.size(), 1U);
  const auto retained = load_lite6_planning_model(
      package_root, {materialized.bundle->retained_bundle_id(),
                     products.planning_collision_model.product_id});
  const auto model_map = load_lite6_model_map(
      package_root, {materialized.bundle->retained_bundle_id(),
                     products.symbol_role_maps.front().product_id});
  auto stage =
      RetainedPlanningModelStage::create_verified(retained, staging_parent);
  const core::ControllableComponentId component_id(
      std::string(deployment::test::kLite6ControllableComponentId));
  const core::CommandTargetId command_target_id(
      std::string(deployment::test::kLite6ArmTargetId));
  const auto *target = model_map.find_target(component_id, command_target_id);
  ASSERT_NE(target, nullptr);
  ASSERT_FALSE(target->model_groups.empty());
  auto shared_collision_model = ManyForgeCollisionEngine::load_shared_model(
      "retained_lite6_projection_state_machine", stage.loader_urdf_path(),
      stage.srdf_path(), stage.package_paths(),
      target->model_groups.front().compiled_group_name);
  const auto collision_projector =
      RetainedCollisionWorldProjector::create_verified(
          shared_collision_model, *materialized.bundle, model_map, retained);

  constexpr std::int64_t kReceiverTimestampNs = 4'000'000'000;
  const auto initial_scene = make_collision_scene_snapshot(
      materialized.bundle->value().cell_graph.cell_id, 2U,
      core::SceneResourceId("first-object"), 10.0, 0.1,
      core::SceneObjectProviderEvidenceDTO{
          core::ProviderInstanceId("isaac.pose.observer"),
          core::ProviderManifestId("manyforge.provider.logical_scene"),
          core::ProviderManifestRevision("sha256:"
                                         "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
                                         "bbbbbbbbbbbbbbbbbbbbbbbbbbb"),
          "sha256:"
          "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"});
  const core::ProjectionRevisionDTO initial_revision{
      materialized.bundle->retained_bundle_id(),
      materialized.bundle->value().cell_graph.graph_revision,
      initial_scene.revision};
  const core::ProjectionExecutionHostBindingDTO native_binding{
      core::CapabilityProviderBindingId("lite6_joint_planner_binding"),
      core::CapabilityProviderBindingRevision("planner-binding-revision"),
      core::RuntimeUnitId("execution-host"),
      core::RuntimeEpoch("execution-host-epoch-1")};
  std::int64_t clock_value = kReceiverTimestampNs + 10;
  std::atomic<bool> fail_clock = false;  // The background builder reads it too.
  auto projection_result = RetainedPlannerSceneProjection::CreateInitialized(
      collision_projector, products.planning_collision_model, native_binding,
      initial_scene,
      RetainedPlannerSceneProjectionConfig{
          "retained-lite6-transactional-projection", 2U, std::nullopt},
      [&clock_value, &fail_clock] {
        if (fail_clock) {
          throw std::runtime_error("injected projection clock failure");
        }
        return clock_value++;
      });
  ASSERT_TRUE(projection_result.ok()) << core::ErrorJson(projection_result.error());
  auto projection = projection_result.value();
  ASSERT_NE(projection->logical_snapshot(), nullptr);
  EXPECT_EQ(*projection->logical_snapshot(), initial_scene);
  ASSERT_TRUE(
      projection->ProjectionHealth().healthy_for_target(initial_revision));
  const auto publication_inventory =
      projection->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(publication_inventory.has_value());
  EXPECT_EQ(publication_inventory->captured_at_ns, kReceiverTimestampNs + 10);

  const core::ProjectionLeaseId predecessor_lease(
      "z.operation.predecessor.oldest");
  clock_value = 6'000'000'010;
  auto retained_predecessor =
      projection->RetainProjection(initial_revision, predecessor_lease);
  ASSERT_TRUE(retained_predecessor.ok())
      << core::ErrorJson(retained_predecessor.error());
  EXPECT_EQ(retained_predecessor.value().captured_at_ns, 6'000'000'010);
  const auto predecessor_world = retained_predecessor.value().bundle.world;
  ASSERT_NE(predecessor_world, nullptr);
  clock_value = 9'000'000'010;
  const auto replayed_predecessor =
      projection->RetainProjection(initial_revision, predecessor_lease);
  ASSERT_TRUE(replayed_predecessor.ok())
      << core::ErrorJson(replayed_predecessor.error());
  EXPECT_EQ(replayed_predecessor.value().captured_at_ns, 6'000'000'010);
  EXPECT_EQ(replayed_predecessor.value().bundle.world, predecessor_world);
  const core::ProjectionLeaseId second_predecessor_lease(
      "a.operation.predecessor.newer");
  auto retained_second_predecessor =
      projection->RetainProjection(initial_revision, second_predecessor_lease);
  ASSERT_TRUE(retained_second_predecessor.ok())
      << core::ErrorJson(retained_second_predecessor.error());
  EXPECT_EQ(retained_second_predecessor.value().captured_at_ns, 9'000'000'010);
  fail_clock = true;
  const auto failed_clock_lease = projection->RetainProjection(
      initial_revision, core::ProjectionLeaseId("clock-failure-lease"));
  fail_clock = false;
  ASSERT_FALSE(failed_clock_lease.ok());
  EXPECT_TRUE(core::HasReason(failed_clock_lease.error(), core::ErrorReason::native_projection_lease_clock_failed));
  EXPECT_EQ(projection->scene_snapshot_lease_retention_stats()
                .retained_ids_oldest_first,
            (std::vector<core::ProjectionLeaseId>{predecessor_lease,
                                                  second_predecessor_lease}));

  core::SceneObjectSnapshotDTO second_object{
      core::SceneResourceId("second-object"),
      {core::SphereShapeDTO{0.05}},
      core::CellFixedSceneObjectPlacementDTO{
          initial_scene.cell_id, {{9.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}}},
      std::nullopt,
      {}};
  auto candidate_scene = initial_scene;
  candidate_scene.transaction_sequence = 2U;
  candidate_scene.topology_epoch = 2U;
  candidate_scene.objects.push_back(second_object);
  candidate_scene.revision.revision_id = 3U;
  candidate_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          candidate_scene);
  const core::ProjectionRevisionDTO candidate_revision{
      initial_revision.retained_bundle_id, initial_revision.graph_revision,
      candidate_scene.revision};
  const core::SceneTransactionDTO transaction{
      core::TestRequestKey("projection-add-second-object"),
      {},
      2U,
      initial_revision,
      candidate_revision,
      core::ContentDigest(std::string(kZeroDigest)),
      core::ResolvedUpsertSceneObjectDTO{second_object},
      core::ContentDigest(std::string(kZeroDigest))};

  const auto candidate_policy = projection->ProjectEffectiveCollisionPolicy(
      candidate_scene, candidate_scene.revision.revision_id);
  ASSERT_TRUE(candidate_policy.ok()) << core::ErrorJson(candidate_policy.error());
  // The commit preflight rebuilds the same policy from the predecessor and
  // the owner's delta, without the candidate.
  const auto preflight_call =
      projection->CommitPreflight(initial_revision, &transaction, nullptr);
  ASSERT_TRUE(preflight_call.ok()) << core::ErrorJson(preflight_call.error());
  const auto &preflight = preflight_call.value();
  EXPECT_TRUE(preflight.health.healthy_for_target(initial_revision));
  ASSERT_TRUE(preflight.effective_policy.has_value());
  ASSERT_TRUE(preflight.effective_policy->ok())
      << core::ErrorJson(preflight.effective_policy->error());
  EXPECT_EQ(preflight.effective_policy->value(), candidate_policy.value());
  const auto bare_preflight =
      projection->CommitPreflight(initial_revision, nullptr, nullptr);
  ASSERT_TRUE(bare_preflight.ok()) << core::ErrorJson(bare_preflight.error());
  EXPECT_FALSE(bare_preflight.value().effective_policy.has_value());
  auto foreign_predecessor = transaction;
  foreign_predecessor.prior_projection_revision = candidate_revision;
  EXPECT_FALSE(
      projection->CommitCandidatePolicy(foreign_predecessor).has_value());
  const core::SceneCandidatePreviewDTO candidate_preview{
      core::ContentDigest(std::string(kZeroDigest)),
      initial_revision,
      candidate_revision,
      std::make_shared<const core::LogicalSceneSnapshotDTO>(candidate_scene),
      core::ResolvedUpsertSceneObjectDTO{second_object},
      candidate_policy.value(),
      core::SceneUpdateStatusDTO::kGeometryChanged,
      core::ContentDigest(std::string(kZeroDigest))};
  ASSERT_TRUE(candidate_preview.valid());
  const auto private_candidate = projection->ProjectSceneCandidate(
      candidate_preview, retained_predecessor.value().projection_binding,
      core::ProjectionLeaseId("pick-candidate.attach"));
  ASSERT_TRUE(private_candidate.ok()) << core::ErrorJson(private_candidate.error());
  EXPECT_EQ(private_candidate.value().projection_binding.projection_revision,
            candidate_revision);
  EXPECT_EQ(private_candidate.value().logical_scene,
            candidate_preview.logical_scene);
  ASSERT_NE(private_candidate.value().bundle.world, nullptr);
  EXPECT_NE(private_candidate.value().bundle.world, predecessor_world);
  EXPECT_GT(private_candidate.value().bundle.world->revision.revision_id,
            predecessor_world->revision.revision_id);
  EXPECT_EQ(private_candidate.value().bundle.policy, candidate_policy.value());
  EXPECT_EQ(*projection->logical_snapshot(), initial_scene);
  EXPECT_EQ(projection->snapshot(), predecessor_world);

  const auto repeated_private_candidate = projection->ProjectSceneCandidate(
      candidate_preview, retained_predecessor.value().projection_binding,
      core::ProjectionLeaseId("pick-candidate.attach.repeated"));
  ASSERT_TRUE(repeated_private_candidate.ok())
      << core::ErrorJson(repeated_private_candidate.error());
  ASSERT_NE(repeated_private_candidate.value().bundle.world, nullptr);
  EXPECT_GT(
      repeated_private_candidate.value().bundle.world->revision.revision_id,
      private_candidate.value().bundle.world->revision.revision_id);
  EXPECT_EQ(
      repeated_private_candidate.value().bundle.world->revision.content_hash,
      private_candidate.value().bundle.world->revision.content_hash);

  const auto committed = projection->ApplyTransaction(transaction);
  ASSERT_TRUE(committed.presence_valid());
  EXPECT_EQ(committed.result, core::ProjectionCommitResultStateDTO::kCommitted);
  EXPECT_TRUE(
      committed.resulting_health.healthy_for_target(candidate_revision));
  ASSERT_NE(projection->logical_snapshot(), nullptr);
  EXPECT_EQ(*projection->logical_snapshot(), candidate_scene);
  const auto after_live_update = projection->ProjectSceneCandidate(
      candidate_preview, retained_predecessor.value().projection_binding,
      core::ProjectionLeaseId("pick-candidate.after-live-update"));
  ASSERT_TRUE(after_live_update.ok()) << core::ErrorJson(after_live_update.error());
  EXPECT_EQ(after_live_update.value().logical_scene, candidate_preview.logical_scene);
  const auto current_planning = projection->RetainCurrentProjection(
      core::ProjectionLeaseId("current-planning.after-live-update"));
  ASSERT_TRUE(current_planning.ok()) << core::ErrorJson(current_planning.error());
  EXPECT_EQ(current_planning.value().projection_binding.projection_revision, candidate_revision);
  projection->ReleaseProjection(current_planning.value().projection_binding.projection_lease_id);
  const auto current_world = projection->snapshot();
  ASSERT_NE(current_world, nullptr);
  EXPECT_NE(current_world, predecessor_world);
  EXPECT_GT(
      current_world->revision.revision_id,
      repeated_private_candidate.value().bundle.world->revision.revision_id);
  EXPECT_EQ(retained_predecessor.value().bundle.world, predecessor_world);

  const auto replay = projection->ApplyTransaction(transaction);
  EXPECT_EQ(replay.transaction_sequence, committed.transaction_sequence);
  EXPECT_EQ(replay.acknowledged_projection_revision,
            committed.acknowledged_projection_revision);
  EXPECT_EQ(replay.native_projection_generation,
            committed.native_projection_generation);
  EXPECT_EQ(projection->snapshot(), current_world);

  const auto refused_healthy_rebuild =
      projection->RebuildProjection(core::NativeProjectionRebuildDTO{
          native_binding, initial_revision, products.planning_collision_model,
          std::make_shared<const core::LogicalSceneSnapshotDTO>(
              initial_scene)});
  EXPECT_EQ(refused_healthy_rebuild.result,
            core::ProjectionCommitResultStateDTO::kRejectedRollbackProven);
  EXPECT_TRUE(
      projection->ProjectionHealth().healthy_for_target(candidate_revision));
  EXPECT_EQ(projection->snapshot(), current_world);

  auto conflicting = transaction;
  conflicting.request_key = core::TestRequestKey("conflicting-reuse");
  const auto conflict = projection->ApplyTransaction(conflicting);
  EXPECT_EQ(conflict.result,
            core::ProjectionCommitResultStateDTO::kRejectedRollbackProven);
  EXPECT_TRUE(conflict.rollback_proven);
  EXPECT_EQ(projection->snapshot(), current_world);

  auto uncertain_scene = candidate_scene;
  auto third_object = second_object;
  third_object.scene_resource_id = core::SceneResourceId("third-object");
  uncertain_scene.objects.push_back(third_object);
  uncertain_scene.transaction_sequence = 3U;
  uncertain_scene.topology_epoch = 3U;
  uncertain_scene.revision.revision_id = 4U;
  uncertain_scene.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(
          uncertain_scene);
  const core::ProjectionRevisionDTO uncertain_revision{
      candidate_revision.retained_bundle_id, candidate_revision.graph_revision,
      uncertain_scene.revision};
  const core::SceneTransactionDTO uncertain_transaction{
      core::TestRequestKey("projection-injected-uncertain-effect"),
      {},
      3U,
      candidate_revision,
      uncertain_revision,
      core::ContentDigest(std::string(kZeroDigest)),
      core::ResolvedUpsertSceneObjectDTO{third_object},
      core::ContentDigest(std::string(kZeroDigest))};
  // A commit records the scene only; the collision world is built by the
  // background builder or its next consumer, whichever comes first, and a
  // failed build desynchronizes the projection. The clock fails from before
  // the commit, so the build fails in either.
  // OD-470 (bh): a health change raises the host's projection health
  // revision (the event stream's `staging_projection.health_revision`) and
  // the change signal its subscribers' writers wake on.
  // The lost world is one condition in History, ended by the rebuild.
  testing_support::ScopedHostErrorHistory history;
  const auto revision_before_desync = HostProjectionHealthRevision();
  const auto signal_before_desync = core::execution_event_change_signal().Generation();
  fail_clock = true;
  const auto uncertain = projection->ApplyTransaction(uncertain_transaction);
  EXPECT_EQ(uncertain.result, core::ProjectionCommitResultStateDTO::kCommitted);
  EXPECT_EQ(*projection->logical_snapshot(), uncertain_scene);
  EXPECT_EQ(projection->snapshot(), nullptr);
  fail_clock = false;
  EXPECT_EQ(projection->ProjectionHealth().state,
            core::ProjectionHealthState::kDesynchronized);
  // Raised by the commit's new active revision, then by the failed build,
  // each time just after the projection's lock is released.
  const auto raised_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (core::execution_event_change_signal().Generation() < signal_before_desync + 2U &&
         std::chrono::steady_clock::now() < raised_by)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_GE(HostProjectionHealthRevision(), revision_before_desync + 2U);
  EXPECT_GE(core::execution_event_change_signal().Generation(), signal_before_desync + 2U);
  const auto revision_after_desync = HostProjectionHealthRevision();
  while (history->reports().empty() && std::chrono::steady_clock::now() < raised_by)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  ASSERT_EQ(history->reports().size(), 1U);
  EXPECT_EQ(history->reports().front().kind, HostErrorReport::Kind::kRaised);
  EXPECT_EQ(history->reports().front().error.code, "projection_state_uncertain");
  ASSERT_TRUE(projection->ProjectionHealth().error.has_value());
  EXPECT_TRUE(core::HasReason(
      *projection->ProjectionHealth().error,
      core::ErrorReason::native_projection_collision_world_build_failed));
  EXPECT_EQ(projection->snapshot(), nullptr);
  EXPECT_FALSE(projection->collision_policy_snapshot().has_value());
  EXPECT_FALSE(
      projection->current_scene_snapshot_lease_inventory().has_value());
  EXPECT_EQ(projection->published_runtime_collision_query_bundle(), nullptr);
  EXPECT_FALSE(
      projection->RetainProjection(initial_revision, predecessor_lease).ok());

  const auto recovered =
      projection->RebuildProjection(core::NativeProjectionRebuildDTO{
          native_binding, candidate_revision, products.planning_collision_model,
          std::make_shared<const core::LogicalSceneSnapshotDTO>(
              candidate_scene)});
  ASSERT_TRUE(recovered.presence_valid());
  EXPECT_TRUE(
      recovered.resulting_health.healthy_for_target(candidate_revision));
  // Rebuilding, then healthy: the revision went up again.
  EXPECT_GT(HostProjectionHealthRevision(), revision_after_desync);
  EXPECT_EQ(history->reports().size(), 2U);
  EXPECT_EQ(history->count(HostErrorReport::Kind::kCleared), 1U);
  ASSERT_NE(projection->logical_snapshot(), nullptr);
  EXPECT_EQ(*projection->logical_snapshot(), candidate_scene);
  std::optional<core::SceneTransactionDTO> oldest_retained_transaction;
  for (std::uint64_t sequence = 3U; sequence <= 5U; ++sequence) {
    const core::SceneTransactionDTO no_op{
        core::TestRequestKey("projection-bounded-replay-" +
                        std::to_string(sequence)),
        {},
        sequence,
        candidate_revision,
        candidate_revision,
        core::ContentDigest(std::string(kZeroDigest)),
        core::ResolvedUpsertSceneObjectDTO{second_object},
        core::ContentDigest(std::string(kZeroDigest))};
    const auto result = projection->ApplyTransaction(no_op);
    ASSERT_TRUE(result.presence_valid());
    EXPECT_EQ(result.result, core::ProjectionCommitResultStateDTO::kCommitted);
    if (sequence == 3U) {
      oldest_retained_transaction = no_op;
      const auto replayed = projection->ApplyTransaction(no_op);
      EXPECT_EQ(replayed.transaction_sequence, sequence);
      EXPECT_EQ(replayed.result,
                core::ProjectionCommitResultStateDTO::kCommitted);
    }
  }
  ASSERT_TRUE(oldest_retained_transaction.has_value());
  const auto compacted_replay =
      projection->ApplyTransaction(*oldest_retained_transaction);
  EXPECT_EQ(compacted_replay.result,
            core::ProjectionCommitResultStateDTO::kRejectedRollbackProven);
  ASSERT_TRUE(compacted_replay.error.has_value());
  EXPECT_TRUE(core::HasReason(
      *compacted_replay.error,
      core::ErrorReason::native_projection_resolved_delta_mismatch));
  ASSERT_NE(projection->logical_snapshot(), nullptr);
  EXPECT_EQ(projection->logical_snapshot()->transaction_sequence, 5U);
  EXPECT_EQ(projection->scene_snapshot_lease_retention_stats().retained_count,
            2U);
  const auto recovered_predecessor =
      projection->RetainProjection(initial_revision, predecessor_lease);
  ASSERT_TRUE(recovered_predecessor.ok())
      << core::ErrorJson(recovered_predecessor.error());
  EXPECT_EQ(recovered_predecessor.value().bundle.world, predecessor_world);

  projection->ReleaseProjection(predecessor_lease);
  projection->ReleaseProjection(second_predecessor_lease);
  EXPECT_EQ(projection->scene_snapshot_lease_retention_stats().retained_count,
            0U);

  std::int64_t rebuild_clock = 100;
  auto uninitialized_result =
      RetainedPlannerSceneProjection::CreateUninitialized(
          collision_projector, products.planning_collision_model,
          native_binding,
          RetainedPlannerSceneProjectionConfig{
              "retained-lite6-rebuilt-projection", 8U, std::nullopt},
          [&rebuild_clock] { return rebuild_clock++; });
  ASSERT_TRUE(uninitialized_result.ok())
      << core::ErrorJson(uninitialized_result.error());
  auto uninitialized = uninitialized_result.value();
  EXPECT_EQ(uninitialized->ProjectionHealth().state,
            core::ProjectionHealthState::kUninitialized);
  EXPECT_EQ(uninitialized->snapshot(), nullptr);
  EXPECT_FALSE(uninitialized->collision_policy_snapshot().has_value());
  EXPECT_FALSE(
      uninitialized->current_scene_snapshot_lease_inventory().has_value());
  EXPECT_EQ(uninitialized->published_runtime_collision_query_bundle(), nullptr);
  EXPECT_FALSE(
      uninitialized
          ->RetainProjection(candidate_revision,
                             core::ProjectionLeaseId("uninitialized-lease"))
          .ok());
  const auto rebuilt =
      uninitialized->RebuildProjection(core::NativeProjectionRebuildDTO{
          native_binding, candidate_revision, products.planning_collision_model,
          std::make_shared<const core::LogicalSceneSnapshotDTO>(
              candidate_scene)});
  ASSERT_TRUE(rebuilt.presence_valid());
  EXPECT_FALSE(rebuilt.transaction_sequence.has_value());
  EXPECT_TRUE(rebuilt.resulting_health.healthy_for_target(candidate_revision));
  ASSERT_NE(uninitialized->snapshot(), nullptr);
  EXPECT_EQ(*uninitialized->logical_snapshot(), candidate_scene);
  const auto rebuilt_generation = rebuilt.native_projection_generation;
  const auto rebuilt_world = uninitialized->snapshot();
  const auto rebuilt_replay =
      uninitialized->RebuildProjection(core::NativeProjectionRebuildDTO{
          native_binding, candidate_revision, products.planning_collision_model,
          std::make_shared<const core::LogicalSceneSnapshotDTO>(
              candidate_scene)});
  ASSERT_TRUE(rebuilt_replay.presence_valid());
  EXPECT_EQ(rebuilt_replay.native_projection_generation, rebuilt_generation);
  EXPECT_EQ(uninitialized->snapshot(), rebuilt_world);

  auto mismatched_product = products.planning_collision_model;
  mismatched_product.product_id = core::ProductId("another-product");
  const auto rejected_rebuild =
      uninitialized->RebuildProjection(core::NativeProjectionRebuildDTO{
          native_binding, candidate_revision, std::move(mismatched_product),
          std::make_shared<const core::LogicalSceneSnapshotDTO>(
              candidate_scene)});
  EXPECT_EQ(rejected_rebuild.result,
            core::ProjectionCommitResultStateDTO::kRejectedRollbackProven);
  EXPECT_TRUE(rejected_rebuild.rollback_proven);
  EXPECT_TRUE(
      uninitialized->ProjectionHealth().healthy_for_target(candidate_revision));

  std::int64_t bootstrap_clock = 200;
  auto bootstrap_projection_result =
      RetainedPlannerSceneProjection::CreateUninitialized(
          collision_projector, products.planning_collision_model,
          native_binding,
          RetainedPlannerSceneProjectionConfig{
              "retained-lite6-bootstrap-projection", 8U, std::nullopt},
          [&bootstrap_clock] { return bootstrap_clock++; });
  ASSERT_TRUE(bootstrap_projection_result.ok())
      << core::ErrorJson(bootstrap_projection_result.error());
  auto bootstrap_projection = bootstrap_projection_result.value();
  const core::NativeProjectionBootstrapStatusQueryDTO bootstrap_query{
      core::BootstrapId("native-bootstrap"), core::BootstrapGeneration(3U),
      native_binding, candidate_revision};
  const auto bootstrap_absent =
      bootstrap_projection->BootstrapProjectionStatus(bootstrap_query);
  EXPECT_EQ(bootstrap_absent.state,
            core::NativeProjectionBootstrapStatusState::kAbsent);
  const core::NativeProjectionBootstrapRebuildDTO bootstrap_request{
      bootstrap_query.bootstrap_id,
      bootstrap_query.bootstrap_generation,
      native_binding,
      candidate_revision,
      products.planning_collision_model,
      core::LogicalSceneSnapshotRoot(
          std::make_shared<const core::LogicalSceneSnapshotDTO>(
              candidate_scene))};
  const auto bootstrap_rebuilt =
      bootstrap_projection->RebuildBootstrapProjection(bootstrap_request);
  ASSERT_TRUE(bootstrap_rebuilt.presence_valid());
  EXPECT_EQ(bootstrap_rebuilt.state,
            core::NativeProjectionBootstrapRebuildState::kRebuilt);
  EXPECT_TRUE(bootstrap_rebuilt.resulting_health.healthy_for_target(
      candidate_revision));
  const auto bootstrap_replay =
      bootstrap_projection->RebuildBootstrapProjection(bootstrap_request);
  EXPECT_EQ(bootstrap_replay.state,
            core::NativeProjectionBootstrapRebuildState::kAlreadyExact);
  EXPECT_EQ(bootstrap_replay.native_projection_generation,
            bootstrap_rebuilt.native_projection_generation);
  const auto bootstrap_status =
      bootstrap_projection->BootstrapProjectionStatus(bootstrap_query);
  EXPECT_EQ(bootstrap_status.state,
            core::NativeProjectionBootstrapStatusState::kRebuilt);

  const core::ProjectionExecutionHostBindingDTO added_binding{
      core::CapabilityProviderBindingId("lite6_added_planner_binding"),
      core::CapabilityProviderBindingRevision("added-binding-revision"),
      core::RuntimeUnitId("added-execution-host"),
      core::RuntimeEpoch("added-execution-host-epoch-1")};
  std::int64_t added_clock = 300;
  auto added_projection_result =
      RetainedPlannerSceneProjection::CreateUninitialized(
          collision_projector, products.planning_collision_model, added_binding,
          RetainedPlannerSceneProjectionConfig{
              "retained-lite6-added-projection", 8U, std::nullopt},
          [&added_clock] { return added_clock++; });
  ASSERT_TRUE(added_projection_result.ok())
      << core::ErrorJson(added_projection_result.error());
  auto added_projection = added_projection_result.value();
  const core::NativeProjectionRebuildDTO added_rebuild{
      added_binding, candidate_revision, products.planning_collision_model,
      std::make_shared<const core::LogicalSceneSnapshotDTO>(candidate_scene)};
  const auto added = added_projection->RebuildProjection(added_rebuild);
  ASSERT_TRUE(added.presence_valid());
  EXPECT_TRUE(added_projection->ProjectionHealth().healthy_for_target(
      candidate_revision));
  EXPECT_NE(added_projection->snapshot(), nullptr);
  const auto added_replay = added_projection->RebuildProjection(added_rebuild);
  EXPECT_EQ(added_replay.native_projection_generation,
            added.native_projection_generation);

  // The Program baseline advances the Scene revision under the same held
  // Apply. The existing publisher, model, and composition must stay alive.
  auto maintenance_scene = candidate_scene;
  ++maintenance_scene.revision.revision_id;
  const core::ProjectionRevisionDTO maintenance_revision{
      candidate_revision.retained_bundle_id,
      candidate_revision.graph_revision, maintenance_scene.revision};
  const core::NativeProjectionRebuildDTO maintenance_request{
      added_binding, maintenance_revision, products.planning_collision_model,
      std::make_shared<const core::LogicalSceneSnapshotDTO>(maintenance_scene),
      std::pair{core::ApplyId(1U), core::ApplyGeneration(1U)},
      candidate_revision};
  const auto maintenance = added_projection->RebuildProjection(maintenance_request);
  ASSERT_TRUE(maintenance.presence_valid());
  EXPECT_EQ(maintenance.result,
            core::ProjectionCommitResultStateDTO::kCommitted);
  EXPECT_TRUE(maintenance.resulting_health.healthy_for_target(
      maintenance_revision));
  const auto maintenance_replay =
      added_projection->RebuildProjection(maintenance_request);
  EXPECT_EQ(maintenance_replay.native_projection_generation,
            maintenance.native_projection_generation);
  auto foreign_apply = maintenance_request;
  foreign_apply.maintenance_successor =
      std::pair{core::ApplyId(2U), core::ApplyGeneration(1U)};
  EXPECT_EQ(added_projection->RebuildProjection(foreign_apply).result,
            core::ProjectionCommitResultStateDTO::kRejectedRollbackProven);
}

TEST(RetainedProductCrossConsumer, CustomTcpUsesItsNearestRigidCarrierBody) {
  ScopedTemporaryRoot root;
  const auto urdf = root.path() / "tool.urdf";
  const auto srdf = root.path() / "tool.srdf";
  std::ofstream(urdf) << R"(<robot name="tool">
    <link name="base"/>
    <link name="mount"><collision><geometry><sphere radius="0.01"/></geometry></collision></link>
    <link name="tool_body"><collision><geometry><sphere radius="0.01"/></geometry></collision></link>
    <link name="long_pad_tcp"/><link name="sibling"/>
    <joint name="wrist" type="revolute"><parent link="base"/><child link="mount"/>
      <axis xyz="0 0 1"/><limit lower="-2" upper="2" effort="1" velocity="1"/></joint>
    <joint name="body_joint" type="fixed"><parent link="mount"/><child link="tool_body"/>
      <origin xyz="0 0 0.1"/></joint>
    <joint name="pad_joint" type="fixed"><parent link="tool_body"/><child link="long_pad_tcp"/>
      <origin xyz="0 0 0.03"/></joint>
    <joint name="sibling_joint" type="fixed"><parent link="mount"/><child link="sibling"/></joint>
  </robot>)";
  std::ofstream(srdf) << R"(<robot name="tool"><group name="arm"><joint name="wrist"/></group></robot>)";
  const auto model = ManyForgeCollisionEngine::load_shared_model("tool", urdf, srdf, {}, "arm");
  using Body = collision::RetainedComponentCollisionBodyProjectionInput;
  const auto body = [](const char *name) {
    return Body{core::ControllableComponentId("gripper"), core::ModelInstanceId("gripper.model"),
                core::ModelRevision("gripper.revision"), core::CollisionBodyRoleId("solid"), 0U, name};
  };
  const auto resolve = [&](const char *frame, const std::vector<Body> &bodies) {
    return ManyForgeCollisionEngine::resolve_retained_carried_object_parent(model, frame, bodies);
  };
  const auto mount = body("mount");
  const auto tool = body("tool_body");
  const auto parent = resolve("long_pad_tcp", {mount, tool});
  ASSERT_TRUE(parent.ok()) << core::ErrorJson(parent.error());
  EXPECT_EQ(parent.value().compiled_parent_frame_name, "tool_body");
  EXPECT_NEAR(parent.value().parent_frame_from_carrier.position_m.z_m, 0.03, 1e-12);
  const auto exact = resolve("mount", {tool, mount});
  ASSERT_TRUE(exact.ok());
  EXPECT_EQ(exact.value().compiled_parent_frame_name, "mount");
  EXPECT_TRUE(resolve("sibling", {tool}).ok());
  const auto ambiguous = resolve("mount", {tool, body("sibling")});
  ASSERT_FALSE(ambiguous.ok());
  EXPECT_TRUE(core::HasReason(ambiguous.error(), core::ErrorReason::carried_object_physical_parent_ambiguous));
  const auto missing = resolve("long_pad_tcp", {body("base")});
  ASSERT_FALSE(missing.ok());
  EXPECT_TRUE(core::HasReason(missing.error(), core::ErrorReason::carried_object_physical_parent_missing));
}

TEST(RetainedProductCrossConsumer, CustomGripperTcpCommandFitsTheDirectOwner) {
  using deployment::CanonicalValue;
  ScopedTemporaryRoot temporary;
  const auto package_root = temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  // Attach requires model.kinematics.fk in addition to the gripper
  // command and feedback provided by the minimal gripper-only fixture.
  const auto materialized = deployment::test::MaterializeMaintainedInterruptDeployment(
      package_root, deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root(),
      "examples/mock_lite6_pick_and_place.scenario", [](CanonicalValue::Object &fields) {
        namespace fixture = deployment::test::maintained_activation_fixture_detail;
        for (auto &[key, value] : fields) {
          if (key != "components") continue;
          auto components = value.as_array();
          for (auto &component : components) {
            if (fixture::Member(component, "component_id").as_string() != "lite_gripper") continue;
            component = fixture::With(std::move(component), "custom_tcps",
                deployment::parse_strict_json_model_yaml(R"([{
                  "tcp_id":"long_pad_tcp","parent_frame":"link_tcp","contact_bodies":["gripper_fingers"],
                  "pose":{"position_m":[0,0,0.03],"orientation":{"rpy_deg":[0,0,0]}}
                }])").root());
            component = fixture::With(std::move(component), "default_tcp",
                deployment::parse_strict_json_model_yaml(
                    R"({"command_target_id":"gripper","frame_role_id":"long_pad_tcp"})").root());
          }
          value = CanonicalValue(std::move(components));
        }
      });
  ASSERT_TRUE(materialized.model_map);
  const auto &bundle = *materialized.bundle;
  const auto &model_map = *materialized.model_map;
  deployment::FilesystemCatalogArtifactStore catalog_store(package_root);
  deployment::FilesystemProgramRepository programs(package_root);
  deployment::FilesystemProgramBindingRepository bindings(package_root);

  const core::ProgramTargetReferenceDTO target_id{
      core::ControllableComponentId(std::string(deployment::test::kLiteGripperComponentId)),
      core::CommandTargetId(std::string(deployment::test::kLite6GripperTargetId))};
  // The attach node binds the custom frame and contact role to the
  // command target. A Scene reference alone only binds the component.
  const auto box = deployment::parse_strict_json_model_yaml(R"({
    "pose":{"frame_ref":{"kind":"cell_frame"},
            "orientation":{"rpy_deg":[0,0,0]},"position_m":[0,0,0]},
    "scene_resource_id":"part","shape":{"box_dimensions_m":[0.02,0.02,0.02],"type":"box"}
  })").root();
  const auto sequence = deployment::parse_strict_json_model_yaml(R"({
    "node_id":"sequence","instance_id":"grip","parameters":{},"children":[
      {"node_id":"gripper.command_position","instance_id":"close","children":[],
       "parameters":{"target":{"component_id":"lite_gripper","command_target_id":"gripper"},
                     "position":{"kind":"linear_m","value_m":0.0},"command_duration_s":0.8,
                     "max_effort":{"kind":"linear_newton","value_n":10.0}}},
      {"node_id":"scene.attach_carried_object","instance_id":"attach","children":[],
       "parameters":{"target":{"component_id":"lite_gripper","command_target_id":"gripper"},
                     "scene_resource_id":"part",
                     "carrier_frame_ref":{"component_id":"lite_gripper","frame_id":"long_pad_tcp"},
                     "touch_bodies":[{"component_id":"lite_gripper","collision_body_id":"gripper_fingers"}]}}
    ]
  })").root();
  auto root = deployment::normalize_program_authoring(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.program.v5")},
      {"program_revision", CanonicalValue(std::string(kZeroDigest))},
      {"program_profile", CanonicalValue("manyforge-cell-v1")},
      {"catalog",
       CanonicalValue(CanonicalValue::Object{
           {"api_version", CanonicalValue("manyforge.node_catalog.v4")},
           {"content_version",
            CanonicalValue(bundle.value().catalogs.node_environment.content_version)}})},
      {"scene", CanonicalValue(CanonicalValue::Array{box})},
      {"tree", sequence},
  }));
  const auto revision = deployment::detail::compute_content_identity(
      root, {"program-revision", "manyforge.program.v5", "program_revision"});
  auto members = root.as_object();
  for (auto& [name, value] : members)
    if (name == "program_revision") value = CanonicalValue(revision);
  const CanonicalValue authored(std::move(members));
  const auto diagnostics = deployment::validate_program_references(
      authored, false, bundle, model_map, catalog_store);
  for (const auto &row : diagnostics)
    ADD_FAILURE() << row.code << " at " << row.location.path;
  ASSERT_TRUE(diagnostics.empty());
  const auto canonical_program = deployment::canonical_json(authored);
  const auto program = deployment::verify_program_binding_contract(
      canonical_program, bundle, model_map, catalog_store);
  ASSERT_TRUE(programs.put_if_absent(program, bundle));
  auto binding = deployment::compile_program_binding(*program, bundle, model_map, catalog_store);
  ASSERT_TRUE(bindings.put_if_absent(binding, bundle, model_map, catalog_store));

  ASSERT_EQ(binding->value().target_bindings.size(), 1U);
  const auto &gripper = binding->value().target_bindings.front();
  ASSERT_EQ(gripper.target, target_id);
  ASSERT_TRUE(std::any_of(gripper.frame_references.begin(), gripper.frame_references.end(),
                          [](const auto &row) { return row.frame_id.value() == "long_pad_tcp"; }));
  ASSERT_TRUE(std::any_of(gripper.collision_body_references.begin(), gripper.collision_body_references.end(),
                          [](const auto &row) { return row.collision_body_id.value() == "gripper_fingers"; }));

  const auto direct = deployment::compile_direct_control_gripper_program_binding(
      target_id.component_id, target_id.command_target_id, bundle, model_map, catalog_store);
  ASSERT_NE(direct, nullptr);
  const core::CapabilityId capability("tool.gripper.command");
  const auto target = deployment::resolve_runtime_program_target(
      *direct, target_id, capability, bundle,
      model_map);
  ASSERT_TRUE(target.control_binding());
  ASSERT_TRUE(target.control_domain());
  ASSERT_TRUE(target.desired_route());
  const auto& control = *target.control_binding();
  std::set<core::RuntimeUnitId> runtime_units(target.component().runtime_unit_ids.begin(),
                                              target.component().runtime_unit_ids.end());
  runtime_units.insert(target.control_domain()->runtime_unit_ids.begin(),
                       target.control_domain()->runtime_unit_ids.end());
  runtime_units.insert(control.provider_runtime_unit_id);
  std::vector<core::RuntimeUnitEpochBindingDTO> epochs;
  for (const auto& id : runtime_units)
    epochs.push_back({id, core::RuntimeEpoch("epoch." + id.value())});
  auto physical =
      core::verify_runtime_participant_binding(deployment::build_runtime_participant_binding_dto(
          target, {*target.desired_route(),
                   core::ActiveControlConfigurationId("active.native"),
                   core::ActiveControlConfigurationGeneration(1U),
                   std::move(epochs),
                   {{control.provider_instance_id, control.provider_runtime_unit_id,
                     core::RuntimeEpoch("epoch." + control.provider_runtime_unit_id.value())}}}));
  ASSERT_TRUE(physical.ok()) << core::ErrorJson(physical.error());

  ProductBackedRuntimeParticipantResolver resolver(
      package_root, materialized.bundle, model_map, {physical.value()}, {});
  const auto &selected = binding->value();
  const auto scene = make_projection_runtime_shadow_snapshot(bundle.value().cell_graph.cell_id);
  const core::OperationIntentDTO operation{
      core::PublicRequestContextDTO{core::TestRequestKey("request.close"), "retained_product_consumer"},
      selected.program_revision, selected.program_binding_id, core::ProgramRunNumber(1U),
      selected.graph_revision, selected.retained_bundle_id, scene.shared()->revision,
      {core::OperationParticipantIntentDTO{
          target_id, capability, std::nullopt,
          core::CapabilityCommandIntentDTO{
              core::CommandSchemaId(std::string(core::kGripperPositionCommandSchemaId)),
              core::CommandSchemaRevision(std::string(core::kGripperPositionCommandSchemaRevision)),
              core::GripperPositionCommandValueDTO{core::LinearPositionDTO{0.0}, core::LinearEffortDTO{10.0}},
              2.0, {{core::CommandOptionId("command_duration_s"), 0.8}}}}}};
  const auto resolved = resolver.Resolve(operation, 0U);
  ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
}

TEST(RetainedProductCrossConsumer, ObservationSelectionMemoKeepsLiveChecksAndExactAlternatingKeys) {
  using deployment::CanonicalValue;
  // Opt-in source-cost qualification reuses this real verified repository and
  // resolver. Ordinary correctness/race tests keep their small fixture.
  const bool maximum_program = std::getenv("MANYFORGE_QUALIFY_PROGRAM_BYTES") != nullptr;
  ScopedTemporaryRoot temporary;
  const auto package_root = temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  const auto materialized = deployment::test::materialize_lite6_retained_consumer_fixture_from(
      package_root, deployment::test::make_lite_gripper_only_retention_fixture(
                        kZeroDigest, "pneumatic", std::nullopt, "commanded", true));
  ASSERT_NE(materialized.bundle, nullptr);
  const auto& bundle = *materialized.bundle;
  const auto model_map = load_lite6_model_map(
      package_root, {bundle.retained_bundle_id(),
                     bundle.value().compiled_products.symbol_role_maps.front().product_id});
  deployment::FilesystemCatalogArtifactStore catalog_store(package_root);
  deployment::FilesystemProgramRepository programs(package_root);
  deployment::FilesystemProgramBindingRepository bindings(package_root);

  const core::ProgramTargetReferenceDTO target_id{
      core::ControllableComponentId(std::string(deployment::test::kLiteGripperComponentId)),
      core::CommandTargetId(std::string(deployment::test::kLite6GripperTargetId))};
  std::vector<std::shared_ptr<const deployment::ProgramBinding>> selected;
  for (const auto* root_instance_id : {"memo_a", "memo_b"}) {
    auto root = deployment::normalize_program_authoring(CanonicalValue(CanonicalValue::Object{
        {"api_version", CanonicalValue("manyforge.program.v5")},
        {"program_revision", CanonicalValue(std::string(kZeroDigest))},
        {"program_profile", CanonicalValue("manyforge-cell-v1")},
        {"catalog",
         CanonicalValue(CanonicalValue::Object{
             {"api_version", CanonicalValue("manyforge.node_catalog.v4")},
             {"content_version",
              CanonicalValue(bundle.value().catalogs.node_environment.content_version)}})},
        {"tree", CanonicalValue(CanonicalValue::Object{
                     {"node_id", CanonicalValue("gripper.check_status")},
                     {"instance_id", CanonicalValue(root_instance_id)},
                     {"parameters", CanonicalValue(CanonicalValue::Object{
                         {"target", CanonicalValue(CanonicalValue::Object{
                             {"component_id", CanonicalValue(target_id.component_id.value())},
                             {"command_target_id", CanonicalValue(target_id.command_target_id.value())}})},
                         {"expected_state", CanonicalValue("idle")}})},
                     {"children", CanonicalValue(CanonicalValue::Array{})}})},
    }));
    if (maximum_program) {
      // Three-byte NFC text reaches the C++ 16-MiB encoded boundary while
      // remaining below Python's 8-Mi-character aggregate and 1-M-character
      // per-value bounds. This is a portable Program, not an oversized DTO.
      const auto scalar = [](std::size_t bytes) {
        std::string value;
        value.reserve(bytes);
        for (std::size_t index = 0; index < bytes / 3; ++index) value += "€";
        value.append(bytes % 3, 'x');
        return value;
      };
      CanonicalValue::Array parameters;
      for (unsigned index = 0; index < 16; ++index) {
        parameters.emplace_back(CanonicalValue::Object{
            {"parameter_id", CanonicalValue("value" + std::to_string(10U + index))},
            {"type", CanonicalValue("string")},
            {"default", CanonicalValue(scalar(deployment::kMaxArtifactScalarBytes))}});
      }
      auto members = root.as_object();
      members.emplace_back("parameters", CanonicalValue(parameters));
      const auto excess = deployment::canonical_json(CanonicalValue(members)).size() -
                          deployment::kMaxArtifactEncodedBytes;
      ASSERT_LT(excess, deployment::kMaxArtifactScalarBytes);
      auto last = parameters.back().as_object();
      for (auto& [key, value] : last)
        if (key == "default")
          value = CanonicalValue(scalar(deployment::kMaxArtifactScalarBytes - excess));
      parameters.back() = CanonicalValue(std::move(last));
      members.back().second = CanonicalValue(std::move(parameters));
      root = CanonicalValue(std::move(members));
      ASSERT_EQ(deployment::canonical_json(root).size(), deployment::kMaxArtifactEncodedBytes);
    }
    const auto revision = deployment::detail::compute_content_identity(
        root, {"program-revision", "manyforge.program.v5", "program_revision"});
    auto members = root.as_object();
    for (auto& [name, value] : members)
      if (name == "program_revision") value = CanonicalValue(revision);
    const auto canonical_program = deployment::canonical_json(CanonicalValue(std::move(members)));
    const auto program = deployment::verify_program_binding_contract(
        canonical_program, bundle, model_map, catalog_store);
    if (maximum_program) {
      if (const auto* output = std::getenv("MANYFORGE_QUALIFY_PROGRAM_OUTPUT")) {
        std::ofstream stream(output);
        stream << canonical_program;
        ASSERT_TRUE(stream.good());
      }
    }
    ASSERT_TRUE(programs.put_if_absent(program, bundle));
    auto binding = deployment::compile_program_binding(*program, bundle, model_map, catalog_store);
    ASSERT_TRUE(bindings.put_if_absent(binding, bundle, model_map, catalog_store));
    selected.push_back(std::move(binding));
  }

  std::vector<core::RuntimeParticipantBinding> representatives;
  for (const auto* capability : {"tool.gripper.feedback"}) {
    const auto target = deployment::resolve_runtime_program_target(
        *selected.front(), target_id, core::CapabilityId(capability), bundle,
        model_map);
    ASSERT_TRUE(target.control_binding());
    ASSERT_TRUE(target.control_domain());
    ASSERT_TRUE(target.desired_route());
    const auto& control = *target.control_binding();
    std::set<core::RuntimeUnitId> runtime_units(target.component().runtime_unit_ids.begin(),
                                                target.component().runtime_unit_ids.end());
    runtime_units.insert(target.control_domain()->runtime_unit_ids.begin(),
                         target.control_domain()->runtime_unit_ids.end());
    runtime_units.insert(control.provider_runtime_unit_id);
    std::vector<core::RuntimeUnitEpochBindingDTO> epochs;
    for (const auto& id : runtime_units)
      epochs.push_back({id, core::RuntimeEpoch("epoch." + id.value())});
    auto binding =
        core::verify_runtime_participant_binding(deployment::build_runtime_participant_binding_dto(
            target, {*target.desired_route(),
                     core::ActiveControlConfigurationId("active.native"),
                     core::ActiveControlConfigurationGeneration(1U),
                     std::move(epochs),
                     {{control.provider_instance_id, control.provider_runtime_unit_id,
                       core::RuntimeEpoch("epoch." + control.provider_runtime_unit_id.value())}}}));
    ASSERT_TRUE(binding.ok()) << core::ErrorJson(binding.error());
    representatives.push_back(std::move(binding.value()));
  }
  const auto physical = representatives.front();
  ProductBackedRuntimeParticipantResolver resolver(
      package_root, materialized.bundle, model_map, representatives, {});
  const auto &selected_program = selected.front()->value();
  const core::ProgramRunExecutionCaptureDTO capture_request{
      core::CellAdmissionClaimGeneration(1U),
      core::ProgramRunNumber(129U),
      selected_program.program_revision,
      selected_program.program_binding_id,
      selected_program.retained_bundle_id,
      selected_program.graph_revision,
      {}};
  const auto capture = resolver.ResolveProgramCapture(capture_request);
  ASSERT_TRUE(capture.ok()) << core::ErrorJson(capture.error());
  ASSERT_TRUE(capture.value().table);
  ASSERT_TRUE(capture.value().binding);
  ASSERT_TRUE(capture.value().blackboard_key_declarations);
  ASSERT_TRUE(capture.value().io_conditions);
  EXPECT_TRUE(capture.value().io_conditions->program_node_conditions.empty());
  EXPECT_TRUE(capture.value()
                  .io_conditions->referenced_program_blackboard_keys.empty());
  auto injected_conditions = capture_request;
  injected_conditions.io_conditions =
      std::make_shared<const core::ProgramIoConditionProjectionDTO>();
  EXPECT_FALSE(resolver.ResolveProgramCapture(injected_conditions).ok());
  EXPECT_EQ(*capture.value().binding, selected_program);
  // Identity-only ingress cannot supply a table or a pre-resolved Binding.
  EXPECT_FALSE(resolver.ResolveProgramCapture(capture.value()).ok());
  auto injected_declarations = capture_request;
  injected_declarations.blackboard_key_declarations = std::make_shared<
      const std::vector<core::ProgramBlackboardKeyDeclarationDTO>>(
      std::vector<core::ProgramBlackboardKeyDeclarationDTO>{
          {"caller.grant", "bool"}});
  EXPECT_FALSE(resolver.ResolveProgramCapture(injected_declarations).ok());
  const auto query =
      [&](const auto &binding_id, const auto &target_id,
          const auto &capability_id, const auto &source,
          std::span<const core::RuntimeParticipantBinding> current) {
        return resolver.ResolveObservationTarget(
            binding_id, target_id, capability_id, source, current);
      };
  const auto binding_id = selected.front()->program_binding_id();
  const core::CapabilityId capability_id("tool.gripper.feedback");
  if (maximum_program) {
    for (const auto* profile : {"cold", "same_key", "alternating_key"}) {
      std::vector<double> samples;
      for (unsigned index = 0; index < (std::string_view(profile) == "cold" ? 1U : 20U); ++index) {
        const auto& representative = representatives.front();
        const auto begun = std::chrono::steady_clock::now();
        const auto result =
            query(std::string_view(profile) == "alternating_key" && index % 2
                      ? selected.back()->program_binding_id() : binding_id, target_id,
                  representative.value().capability_id, physical, representatives);
        samples.push_back(
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begun)
                .count());
        ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
      }
      std::sort(samples.begin(), samples.end());
      std::cout << "{\"program_bytes\":" << deployment::kMaxArtifactEncodedBytes
                << ",\"profile\":\"" << profile << "\",\"samples\":" << samples.size()
                << ",\"p95_ms\":"
                << samples[std::min(samples.size() - 1, samples.size() * 95 / 100)]
                << ",\"max_ms\":" << samples.back() << "}" << std::endl;
    }
    return;
  }
  for (int hit = 0; hit < 2; ++hit) {
    const auto result = query(binding_id, target_id, capability_id, physical, representatives);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    EXPECT_EQ(result.value().observation_binding.value(), physical.value());
  }

  // An unknown route supplies no current representative. A warm immutable
  // selection must not turn it, or a changed owner, into a valid live read.
  EXPECT_FALSE(query(binding_id, target_id, capability_id, physical, {}).ok());
  const auto reject_changed = [&](auto change) {
    auto changed = representatives;
    auto value = changed.front().value();
    change(value);
    auto sealed = core::verify_runtime_participant_binding(std::move(value));
    ASSERT_TRUE(sealed.ok()) << core::ErrorJson(sealed.error());
    changed.front() = std::move(sealed.value());
    EXPECT_FALSE(query(binding_id, target_id, capability_id, physical, changed).ok());
  };
  reject_changed([](auto& value) {
    value.control_path->control_route_id = core::ControlRouteId("changed.route");
  });
  reject_changed([](auto& value) {
    value.control_path->provider_instance_id = core::ProviderInstanceId("changed.provider");
  });
  reject_changed([](auto& value) {
    value.control_path->active_control_configuration_generation =
        core::ActiveControlConfigurationGeneration(2U);
  });
  auto newer = representatives;
  auto newer_value = newer.front().value();
  auto& path = *newer_value.control_path;
  path.active_control_configuration_generation = core::ActiveControlConfigurationGeneration(2U);
  path.provider_runtime_epoch = core::RuntimeEpoch("epoch.replacement");
  for (auto& epoch : newer_value.runtime_unit_epochs)
    if (epoch.runtime_unit_id == path.provider_runtime_unit_id)
      epoch.runtime_epoch = path.provider_runtime_epoch;
  auto newer_binding = core::verify_runtime_participant_binding(std::move(newer_value));
  ASSERT_TRUE(newer_binding.ok()) << core::ErrorJson(newer_binding.error());
  newer.front() = std::move(newer_binding.value());
  EXPECT_FALSE(query(binding_id, target_id, capability_id, physical, newer).ok());
  const auto fresh = query(binding_id, target_id, capability_id, newer.front(), newer);
  ASSERT_TRUE(fresh.ok()) << core::ErrorJson(fresh.error());
  EXPECT_EQ(fresh.value().observation_binding.value(), newer.front().value());

  const auto check_key = [&](const auto& binding, const auto& representative) {
    const auto& capability = representative.value().capability_id;
    const auto result = query(binding->program_binding_id(), target_id, capability,
                              physical, representatives);
    ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
    EXPECT_EQ(result.value().target.program_binding_id(), binding->program_binding_id());
    EXPECT_EQ(result.value().target.target_binding().target, target_id);
    EXPECT_EQ(result.value().target.capability().capability_id, capability);
    EXPECT_EQ(result.value().observation_binding.value(), representative.value());
  };
  // Exercise each key axis independently before racing replacement; returned
  // values must remain pinned even when the capacity-one selection changes.
  for (const auto& binding : selected)
    for (const auto& representative : representatives) check_key(binding, representative);
  std::barrier rendezvous(2);
  const auto concurrent_reads = [&](std::size_t offset) {
    for (std::size_t iteration = 0; iteration < 8U; ++iteration) {
      rendezvous.arrive_and_wait();
      check_key(selected[(iteration + offset) % selected.size()],
                representatives[(iteration / 2U + offset) % representatives.size()]);
    }
  };
  std::jthread first(concurrent_reads, 0U);
  std::jthread second(concurrent_reads, 1U);
  first.join();
  second.join();

  // OD-234: a read of the held run's Binding resolves from that run's
  // capture; any other Binding (or no held run) reads and verifies its
  // sources as before. Fresh resolvers: no warm selection.
  const auto &held_run = capture.value().resolution_context;
  ASSERT_TRUE(held_run);
  const auto timed_pair = [&](const char *label,
                              const core::ProgramRunResolutionContext &context) {
    ProductBackedRuntimeParticipantResolver fresh(
        package_root, materialized.bundle, model_map, representatives, {});
    double ms[2];
    for (auto &sample : ms) {
      const auto begun = std::chrono::steady_clock::now();
      const auto result = fresh.ResolveObservationTarget(
          binding_id, target_id, capability_id, physical, representatives, context);
      sample = std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - begun).count();
      ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
      EXPECT_EQ(result.value().observation_binding.value(), physical.value());
    }
    std::cout << "{\"query_target\":\"" << label << "\",\"first_ms\":" << ms[0]
              << ",\"second_ms\":" << ms[1] << "}" << std::endl;
  };
  timed_pair("sources", {});
  timed_pair("held_run", held_run);
  ProductBackedRuntimeParticipantResolver unread(
      package_root, materialized.bundle, model_map, representatives, {});
  const auto hide = [&](bool hidden) {
    for (const auto *name : {"programs", "program-bindings"})
      std::filesystem::rename(package_root / (hidden ? name : std::string(name) + ".hidden"),
                              package_root / (hidden ? std::string(name) + ".hidden" : name));
  };
  hide(true);
  const auto absent = unread.ResolveObservationTarget(
      binding_id, target_id, capability_id, physical, representatives);
  ASSERT_FALSE(absent.ok());
  EXPECT_EQ(absent.error().code, "execution_target_binding_unavailable");
  const auto other = unread.ResolveObservationTarget(
      selected.back()->program_binding_id(), target_id, capability_id, physical,
      representatives, held_run);
  ASSERT_FALSE(other.ok());
  EXPECT_EQ(other.error().code, "execution_target_binding_unavailable");
  const auto held = unread.ResolveObservationTarget(
      binding_id, target_id, capability_id, physical, representatives, held_run);
  hide(false);
  ASSERT_TRUE(held.ok()) << core::ErrorJson(held.error());
  EXPECT_EQ(held.value().observation_binding.value(), physical.value());
  EXPECT_EQ(held.value().target.program_binding_id(), binding_id);
}

TEST(RetainedProductCrossConsumer,
     IntrinsicEndpointRetainsItsExactAssociatedBodyRows) {
  ScopedTemporaryRoot temporary;
  const auto package_root = temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  const auto materialized = deployment::test::
      materialize_lite6_ros2_control_observed_endpoint_retained_consumer_fixture(
          package_root, true);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  const auto model_map = load_lite6_model_map(
      package_root,
      {bundle.retained_bundle_id(),
       bundle.value().compiled_products.symbol_role_maps.front().product_id});
  deployment::FilesystemCatalogArtifactStore catalog_store(package_root);
  const auto inventory =
      deployment::compile_direct_control_program_binding_inventory(
          bundle, model_map, catalog_store);
  ASSERT_EQ(inventory.motion.size(), 1U);
  const auto &program_binding = *inventory.motion.front().binding;
  const auto &target = program_binding.value().target_bindings.front();
  const auto physical = with_program_binding_identity(
      make_fixture_runtime_participant(
          bundle, model_map, target.target.component_id,
          target.target.command_target_id, std::nullopt, std::nullopt, std::nullopt,
          core::CapabilityId("execution.trajectory.execute")),
      program_binding);
  const auto tcp =
      std::find_if(program_binding.value().frame_bindings.begin(),
                   program_binding.value().frame_bindings.end(), [](const auto &frame) {
                     return frame.reference.frame_id == core::FrameRoleId("tcp");
                   });
  ASSERT_NE(tcp, program_binding.value().frame_bindings.end());

  ProductBackedRuntimeParticipantResolver resolver(
      package_root, materialized.bundle, model_map, {physical},
      {program_binding.program_binding_id()});
  const auto scene = make_projection_runtime_shadow_snapshot(
      bundle.value().cell_graph.cell_id);
  const auto operation = make_motion_operation(
      physical,
      scene.shared()->revision);
  const auto resolved =
      resolver.Resolve(operation, 0U, fixture_robot_tcps(physical, &program_binding));
  ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
  const auto &endpoint = resolved.value().value().motion_endpoint;
  ASSERT_TRUE(endpoint);
  EXPECT_EQ(endpoint->frame, *tcp);
  ASSERT_EQ(endpoint->contact_body_bindings.size(), 1U);
  const auto &body = endpoint->contact_body_bindings.front();
  EXPECT_EQ(body.body.component_id,
            physical.value().controllable_component_id);
  EXPECT_EQ(body.model_instance_id, tcp->model_instance_id);
  EXPECT_EQ(body.model_revision, tcp->model_revision);
  ASSERT_FALSE(endpoint->contact_body_role_ids.empty());
  EXPECT_EQ(body.body.collision_body_id, endpoint->contact_body_role_ids.front());
  EXPECT_FALSE(body.collision_body_ids.empty());
  EXPECT_EQ(resolved.value().value().resources, physical.value().resources);
}

TEST(RetainedProductCrossConsumer, RuntimeTcpUsesTheDeclaredTargetFrameAlias) {
  ScopedTemporaryRoot temporary;
  const auto package_root = temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  const auto materialized = deployment::test::materialize_lite6_retained_consumer_fixture_from(
      package_root, deployment::test::make_lite6_ros2_control_observed_consumer_retention_fixture(
                        false, false, "flange", true));
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  const auto model_map = load_lite6_model_map(
      package_root, {bundle.retained_bundle_id(),
                     bundle.value().compiled_products.symbol_role_maps.front().product_id});
  deployment::FilesystemCatalogArtifactStore catalog_store(package_root);
  const auto inventory = deployment::compile_direct_control_program_binding_inventory(
      bundle, model_map, catalog_store);
  ASSERT_EQ(inventory.motion.size(), 1U);
  const auto &program_binding = *inventory.motion.front().binding;
  const auto &target = program_binding.value().target_bindings.front();
  const auto *retained_target = model_map.find_target(target.target.component_id,
                                                       target.target.command_target_id);
  ASSERT_NE(retained_target, nullptr);
  const auto declared = std::find_if(retained_target->frames.begin(), retained_target->frames.end(),
      [](const auto &frame) { return frame.frame_role_id == core::FrameRoleId("flange"); });
  ASSERT_NE(declared, retained_target->frames.end());
  const auto *model = std::get_if<deployment::CompositionComponentModelFrame>(&declared->frame);
  ASSERT_NE(model, nullptr);
  EXPECT_EQ(model->frame_role_id, core::FrameRoleId("flange"));
  const auto physical = with_program_binding_identity(
      make_fixture_runtime_participant(bundle, model_map, target.target.component_id,
          target.target.command_target_id, std::nullopt, std::nullopt, std::nullopt,
          core::CapabilityId("execution.trajectory.execute")), program_binding);
  const auto alias = std::find_if(physical.value().frame_bindings.begin(),
                                  physical.value().frame_bindings.end(), [](const auto &frame) {
      return frame.reference.frame_id == core::FrameRoleId("flange");
  });
  ASSERT_NE(alias, physical.value().frame_bindings.end());
  const core::TcpEntryReferenceDTO entry{target.target, alias->reference};
  const RobotTcp row{entry, *alias, {}, true, false};
  const ActiveTcp state({row}, {{entry, {}}});
  const RobotTcpReader read = [component = target.target.component_id, state](const auto &requested)
      -> std::optional<ActiveTcp> {
    return requested == component ? std::optional(state) : std::nullopt;
  };
  ProductBackedRuntimeParticipantResolver resolver(
      package_root, materialized.bundle, model_map, {physical},
      {program_binding.program_binding_id()});
  const auto scene = make_projection_runtime_shadow_snapshot(bundle.value().cell_graph.cell_id);
  auto operation = make_motion_operation(physical,
                                         scene.shared()->revision);
  std::get<core::MotionParticipantIntentDTO>(operation.participants.front().payload).tcp_endpoint = entry;
  const auto resolved = resolver.Resolve(operation, 0U, read);
  ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
  ASSERT_TRUE(resolved.value().value().motion_endpoint);
  EXPECT_EQ(resolved.value().value().motion_endpoint->frame.reference, entry.frame);

  // A physical model ID is not a substitute for the declared target alias.
  // `flange` is now the declared alias itself, so the undeclared probe is the
  // arm's other TCP role, which the reader does not list.
  auto undeclared = entry;
  undeclared.frame.frame_id = core::FrameRoleId("tcp");
  std::get<core::MotionParticipantIntentDTO>(operation.participants.front().payload).tcp_endpoint = undeclared;
  EXPECT_FALSE(resolver.Resolve(operation, 0U, read).ok());
}

TEST(RetainedProductCrossConsumer,
     TwoSameTypeProgramsResolveDistinctPhysicalParticipantsWithoutAliasing) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));

  constexpr std::string_view cell_id = "two_lite6_program_binding_cell";
  const auto materialized = deployment::test::
      materialize_two_lite6_same_type_ros2_control_motion_retained_consumer_fixture_for_cell(
          package_root, cell_id);
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  const auto &graph = bundle.value().cell_graph;
  ASSERT_EQ(graph.runtime_units.size(), 1U);
  ASSERT_EQ(graph.controllable_components.size(), 2U);
  const auto &shared_runtime_unit_id = graph.runtime_units.front().runtime_unit_id;
  for (const auto &component : graph.controllable_components) {
    ASSERT_EQ(component.runtime_unit_ids.size(), 1U);
    EXPECT_EQ(component.runtime_unit_ids.front(), shared_runtime_unit_id);
  }
  // Both selected ROS components belong to this exact shared host.
  // Cross-unit isolation remains not run after native simulator retirement.
  ASSERT_EQ(bundle.value().compiled_products.symbol_role_maps.size(), 1U);
  const auto model_map = load_lite6_model_map(
      package_root,
      {bundle.retained_bundle_id(),
       bundle.value().compiled_products.symbol_role_maps.front().product_id});
  deployment::FilesystemCatalogArtifactStore catalog_store(package_root);
  const auto inventory =
      deployment::compile_direct_control_program_binding_inventory(
          bundle, model_map, catalog_store);
  ASSERT_EQ(inventory.motion.size(), 2U);
  EXPECT_TRUE(inventory.gripper.empty());

  std::set<core::ProgramBindingId> program_binding_ids;
  std::set<core::ControllableComponentId> component_ids;
  std::set<core::ModelInstanceId> model_instance_ids;
  std::set<core::RuntimeUnitId> runtime_unit_ids;
  std::set<core::ResourceId> all_resources;
  std::set<std::string> all_compiled_resources;
  std::vector<std::vector<std::string>> source_joint_orders;
  std::vector<core::RuntimeParticipantBinding> physical_bindings;
  physical_bindings.reserve(inventory.motion.size());
  for (const auto &entry : inventory.motion) {
    const auto &program_binding = entry.binding;
    ASSERT_NE(program_binding, nullptr);
    ASSERT_EQ(program_binding->value().component_bindings.size(), 1U);
    ASSERT_EQ(program_binding->value().target_bindings.size(), 1U);
    const auto component_id = program_binding->value()
                                  .component_bindings.front()
                                  .component_id;
    EXPECT_TRUE(
        program_binding_ids.insert(program_binding->program_binding_id())
            .second);
    EXPECT_TRUE(component_ids.insert(component_id).second);
    auto physical = with_program_binding_identity(
        make_fixture_runtime_participant(
            bundle, model_map, component_id,
            core::CommandTargetId(
                std::string(deployment::test::kLite6ArmTargetId))),
        *program_binding);
    const auto &value = physical.value();
    ASSERT_EQ(value.model_bindings.size(), 1U);
    EXPECT_TRUE(model_instance_ids
                    .insert(value.model_bindings.front().model_instance_id)
                    .second);
    ASSERT_EQ(value.runtime_unit_epochs.size(), 1U);
    runtime_unit_ids.insert(value.runtime_unit_epochs.front().runtime_unit_id);
    std::vector<std::string> source_joint_order;
    source_joint_order.reserve(value.resources.size());
    for (const auto &resource : value.resources) {
      ASSERT_TRUE(resource.source_joint_name.has_value());
      source_joint_order.push_back(*resource.source_joint_name);
      EXPECT_TRUE(all_resources.insert(resource.resource_id).second);
      EXPECT_TRUE(all_compiled_resources.insert(resource.compiled_resource_name)
                      .second);
    }
    source_joint_orders.push_back(std::move(source_joint_order));
    physical_bindings.push_back(std::move(physical));
  }
  EXPECT_EQ(program_binding_ids.size(), 2U);
  EXPECT_EQ(component_ids.size(), 2U);
  EXPECT_EQ(model_instance_ids.size(), 2U);
  ASSERT_EQ(runtime_unit_ids.size(), 1U);
  EXPECT_EQ(*runtime_unit_ids.begin(), shared_runtime_unit_id);
  EXPECT_EQ(all_resources.size(), 12U);
  EXPECT_EQ(all_compiled_resources.size(), 12U);
  ASSERT_EQ(source_joint_orders.size(), 2U);
  EXPECT_EQ(source_joint_orders[0], source_joint_orders[1]);

  ProductBackedRuntimeParticipantResolver resolver(
      package_root, materialized.bundle,
      load_lite6_model_map(package_root,
                           {bundle.retained_bundle_id(),
                            bundle.value()
                                .compiled_products.symbol_role_maps.front()
                                .product_id}),
      physical_bindings,
      {program_binding_ids.begin(), program_binding_ids.end()});
  // The control readmodel qualifies sealed selectors against the actual
  // product and physical prototypes, without a separate alias inventory.
  for (std::size_t index = 0U; index < inventory.motion.size(); ++index) {
    const auto &selected = *inventory.motion[index].binding;
    const auto &role = selected.value().target_bindings.front();
    const auto bound = resolver.ResolveBoundTarget(
        selected, role.target,
        core::CapabilityId("execution.trajectory.execute"));
    ASSERT_TRUE(bound.ok()) << core::ErrorJson(bound.error());
    EXPECT_EQ(bound.value().program_binding_id(), selected.program_binding_id());
    EXPECT_EQ(bound.value().target_binding().target, role.target);
    EXPECT_EQ(bound.value().component().controllable_component_id,
              physical_bindings[index].value().controllable_component_id);
    EXPECT_EQ(bound.value().target_binding().target.command_target_id,
              physical_bindings[index].value().command_target_id);
    EXPECT_NE(bound.value().component().controllable_component_id,
              physical_bindings[(index + 1U) % physical_bindings.size()]
                  .value().controllable_component_id);
    EXPECT_FALSE(resolver.ResolveBoundTarget(
        selected, {core::ControllableComponentId("missing.component"), core::CommandTargetId("missing.target")},
        core::CapabilityId("execution.trajectory.execute")).ok());
    EXPECT_FALSE(resolver.ResolveBoundTarget(
        selected, role.target,
        core::CapabilityId("tool.gripper.command")).ok());
  }
  const auto scene = make_projection_runtime_shadow_snapshot(
      core::CellId(std::string(cell_id)));
  for (std::size_t index = 0U; index < physical_bindings.size(); ++index) {
    auto operation = make_motion_operation(
        physical_bindings[index],
        scene.shared()->revision);
    operation.request_context.request_key =
        core::TestRequestKey("request.two-lite6." + std::to_string(index + 1U));
    ASSERT_TRUE(resolver.ValidateExecutionOrigin(operation).ok());
    auto forged = operation;
    forged.program_revision = core::ProgramRevision("forged-direct-program");
    EXPECT_FALSE(resolver.ValidateExecutionOrigin(forged).ok());
    EXPECT_FALSE(resolver.Resolve(forged, 0U).ok());
    const auto robot_tcps = fixture_robot_tcps(physical_bindings[index]);
    // Robot control needs the robot's runtime owner (its list).
    EXPECT_FALSE(resolver.Resolve(operation, 0U).ok());
    const auto resolved = resolver.Resolve(operation, 0U, robot_tcps);
    ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
    EXPECT_EQ(resolved.value().value().program_binding_id,
              physical_bindings[index].value().program_binding_id);
    EXPECT_EQ(resolved.value().value().controllable_component_id,
              physical_bindings[index].value().controllable_component_id);
    EXPECT_EQ(resolved.value().value().resources,
              physical_bindings[index].value().resources);
    const auto &endpoint = resolved.value().value().motion_endpoint;
    ASSERT_TRUE(endpoint);
    EXPECT_EQ(endpoint->target.component_id,
              physical_bindings[index].value().controllable_component_id);
    EXPECT_EQ(endpoint->target.command_target_id,
              physical_bindings[index].value().command_target_id);
    EXPECT_EQ(endpoint->frame.reference.frame_id, core::FrameRoleId("tcp"));
    // Robot control's Current is the robot's Active TCP.
    auto current = operation;
    std::get<core::MotionParticipantIntentDTO>(current.participants.front().payload)
        .tcp_endpoint = core::CurrentTcpDTO{};
    const auto at_current = resolver.Resolve(current, 0U, robot_tcps);
    ASSERT_TRUE(at_current.ok()) << core::ErrorJson(at_current.error());
    EXPECT_EQ(at_current.value().value().motion_endpoint, endpoint);
    const RobotTcpReader captured_tcps = [robot_tcps](const auto &robot) {
      auto state = robot_tcps(robot);
      if (state) state->set_read_provenance(7U, 11U);
      return state;
    };
    std::optional<core::PreviewTcpCapture> capture;
    const auto captured = resolver.Resolve(current, 0U, captured_tcps, &capture);
    ASSERT_TRUE(captured.ok()) << core::ErrorJson(captured.error());
    ASSERT_TRUE(capture);
    EXPECT_EQ(capture->entry, *captured_tcps(physical_bindings[index].value().controllable_component_id)->reference());
    EXPECT_EQ(capture->registration_generation, 7U);
    EXPECT_EQ(capture->sequence, 11U);
    EXPECT_EQ(capture->source, core::PreviewTcpCaptureSource::kActiveTcp);
    capture.reset();
    const auto explicit_capture = resolver.Resolve(operation, 0U, captured_tcps, &capture);
    ASSERT_TRUE(explicit_capture.ok()) << core::ErrorJson(explicit_capture.error());
    ASSERT_TRUE(capture);
    EXPECT_EQ(capture->entry, std::get<core::TcpEntryReferenceDTO>(
        std::get<core::MotionParticipantIntentDTO>(operation.participants.front().payload).tcp_endpoint));
    EXPECT_EQ(capture->source, core::PreviewTcpCaptureSource::kExplicitEntry);
    // With no End-effector TCP (no Active TCP) a joint goal at
    // Current runs at the robot's own flange; a Cartesian goal is refused.
    {
      const auto &value = physical_bindings[index].value();
      auto flange_frame = endpoint->frame;
      flange_frame.reference.frame_id = core::FrameRoleId("flange");

      const RobotTcp flange{{{value.controllable_component_id, value.command_target_id},
                             {value.controllable_component_id, core::FrameRoleId("flange")}},
                            flange_frame, {}, false, false};
      auto empty_state = ActiveTcp({flange}, {{flange.entry, flange.contact_body_role_ids}});
      empty_state.set_read_provenance(7U, 12U);
      const RobotTcpReader no_tcp = [robot = value.controllable_component_id,
                                     state = std::move(empty_state)](
                                        const core::ControllableComponentId &component)
          -> std::optional<ActiveTcp> {
        if (component != robot) return std::nullopt;
        return state;
      };
      capture.reset();
      const auto jog = resolver.Resolve(current, 0U, no_tcp, &capture);
      ASSERT_TRUE(jog.ok()) << core::ErrorJson(jog.error());
      ASSERT_TRUE(capture);
      EXPECT_EQ(capture->entry, flange.entry);
      EXPECT_EQ(capture->registration_generation, 7U);
      EXPECT_EQ(capture->sequence, 12U);
      EXPECT_EQ(capture->source, core::PreviewTcpCaptureSource::kJointFlangeFallback);
      EXPECT_EQ(jog.value().value().motion_endpoint->frame.reference.frame_id,
                core::FrameRoleId("flange"));
      auto cartesian = current;
      std::get<core::MotionParticipantIntentDTO>(cartesian.participants.front().payload).motion =
          core::PoseGoalDTO{};
      const auto refused = resolver.Resolve(cartesian, 0U, no_tcp);
      ASSERT_FALSE(refused.ok());
      EXPECT_EQ(refused.error().code, "execution_rejected");
      EXPECT_TRUE(core::HasReason(refused.error(), core::ErrorReason::end_effector_tcp_unavailable));
    }
    // An entry outside the robot's list is a typed refusal.
    auto crossed_endpoint = operation;
    std::get<core::TcpEntryReferenceDTO>(std::get<core::MotionParticipantIntentDTO>(
                                    crossed_endpoint.participants.front().payload)
                                    .tcp_endpoint)
        .target.component_id = core::ControllableComponentId("missing.endpoint.owner");
    const auto crossed = resolver.Resolve(crossed_endpoint, 0U, robot_tcps);
    ASSERT_FALSE(crossed.ok());
    EXPECT_TRUE(core::HasReason(crossed.error(), core::ErrorReason::active_tcp_unknown));
    crossed_endpoint = operation;
    std::get<core::TcpEntryReferenceDTO>(std::get<core::MotionParticipantIntentDTO>(
                                    crossed_endpoint.participants.front().payload)
                                    .tcp_endpoint)
        .frame.frame_id = core::FrameRoleId("missing.endpoint.frame");
    EXPECT_FALSE(resolver.Resolve(crossed_endpoint, 0U, robot_tcps).ok());
    const auto &physical = physical_bindings[index];
    const auto &control = *physical.value().control_path;
    const auto context = core::make_observed_state_query_context(physical, 100);
    ASSERT_TRUE(context.ok());
    auto sample = make_fixture_state(
        context.value(),
        std::vector<double>(physical.value().resources.size(), 0.0), 1, 10);
    core::ActiveControlConfigurationDTO configuration{
        control.active_control_configuration_id,
        control.control_domain_id,
        control.control_domain_revision,
        {{control.control_binding_id, control.control_binding_revision,
          control.control_route_id}},
        control.activation_set_id,
        control.controller_topology_id,
        control.topology_revision,
        control.provider_runtime_unit_id,
        control.provider_runtime_epoch,
        1,
        {},
        control.active_control_configuration_generation,
        core::ActiveControlConfigurationStateDTO::kReconciled};
    for (const auto &resource : physical.value().resources) {
      configuration.kinematic_resource_source_projections.push_back(
          {resource.resource_id,
           {{control.control_binding_id, control.control_binding_revision}},
           control.provider_instance_id,
           control.provider_manifest_id,
           control.provider_manifest_revision,
           control.state_authority_id,
           control.state_authority_class,
           sample.source_kind});
    }
    ASSERT_TRUE(
        target_observation_source_is_current(physical, sample, configuration));
    auto changed_configuration = configuration;
    changed_configuration.state = core::ActiveControlConfigurationStateDTO::
        kExternalOrUnknownUnreconciled;
    EXPECT_FALSE(target_observation_source_is_current(physical, sample,
                                                      changed_configuration));
    changed_configuration = configuration;
    changed_configuration.active_control_configuration_generation =
        core::ActiveControlConfigurationGeneration(2);
    EXPECT_FALSE(target_observation_source_is_current(physical, sample,
                                                      changed_configuration));
    changed_configuration = configuration;
    changed_configuration.binding_routes.clear();
    EXPECT_FALSE(target_observation_source_is_current(physical, sample,
                                                      changed_configuration));
    changed_configuration = configuration;
    changed_configuration.kinematic_resource_source_projections.front()
        .publication_source = core::ObservedStateSourceKind::kActionFeedback;
    EXPECT_FALSE(target_observation_source_is_current(physical, sample,
                                                      changed_configuration));
    auto changed_sample = sample;
    changed_sample.provider_instance_id =
        core::ProviderInstanceId("different.provider");
    EXPECT_FALSE(target_observation_source_is_current(physical, changed_sample,
                                                      configuration));
    changed_sample = sample;
    changed_sample.source_epoch = core::RuntimeEpoch("different.epoch");
    EXPECT_FALSE(target_observation_source_is_current(physical, changed_sample,
                                                      configuration));
    // A second capability binding may read this source only when the current
    // owner explicitly groups both bindings. Never relabel the sample.
    changed_sample = sample;
    changed_sample.control_binding_id =
        core::ControlBindingId("source.binding");
    EXPECT_FALSE(target_observation_source_is_current(physical, changed_sample,
                                                      configuration));
    configuration.binding_routes.push_back(
        {changed_sample.control_binding_id,
         changed_sample.control_binding_revision,
         changed_sample.control_route_id});
    for (auto &group : configuration.kinematic_resource_source_projections)
      group.contributing_control_bindings.push_back(
          {changed_sample.control_binding_id,
           changed_sample.control_binding_revision});
    EXPECT_TRUE(target_observation_source_is_current(physical, changed_sample,
                                                     configuration));
    const auto &frames = inventory.motion[index].binding
                             ->value()
                             .frame_bindings;
    ASSERT_FALSE(frames.empty());
    for (const auto &frame : frames) {
      EXPECT_TRUE(
          resolver.FrameObservationCovered(frame, physical_bindings[index]));
      if (frame.reference.frame_id.value() == "tcp") {
        EXPECT_FALSE(resolver.FrameObservationCovered(
            frame, physical_bindings[(index + 1U) % physical_bindings.size()]));
      }
    }
  }

  auto unknown = make_motion_operation(
      physical_bindings.front(),
      scene.shared()->revision);
  unknown.program_binding_id = core::ProgramBindingId("unknown-binding");
  const auto rejected = resolver.Resolve(unknown, 0U);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(core::HasReason(rejected.error(), core::ErrorReason::runtime_program_binding_unavailable));
}

TEST(
    RetainedProductCrossConsumer,
    PlannerSceneProjectionRebuildsWithoutFabricatedFrameState) {
  ScopedTemporaryRoot temporary;
  const std::filesystem::path package_root =
      temporary.path() / "retained-package";
  const std::filesystem::path staging_parent =
      temporary.path() / "private-stages";
  ASSERT_TRUE(std::filesystem::create_directory(package_root));
  ASSERT_TRUE(std::filesystem::create_directory(staging_parent));

  constexpr std::string_view cell_id = "projection_transition_cell";
  const auto predecessor = deployment::test::
      materialize_lite6_ros2_control_motion_retained_consumer_fixture_for_cell(
          package_root, cell_id);
  const auto candidate = deployment::test::
      materialize_two_lite6_same_type_ros2_control_motion_retained_consumer_fixture_for_cell(
          package_root, cell_id);
  ASSERT_NE(predecessor.bundle, nullptr);
  ASSERT_NE(candidate.bundle, nullptr);
  ASSERT_NE(predecessor.bundle->retained_bundle_id(),
            candidate.bundle->retained_bundle_id());

  const auto load_projector =
      [&](const deployment::test::DurableLite6RetainedConsumerFixture &fixture,
          std::string model_name) {
        const auto &products = fixture.bundle->value().compiled_products;
        EXPECT_EQ(products.symbol_role_maps.size(), 1U);
        const auto retained = load_lite6_planning_model(
            package_root, {fixture.bundle->retained_bundle_id(),
                           products.planning_collision_model.product_id});
        const auto model_map = load_lite6_model_map(
            package_root, {fixture.bundle->retained_bundle_id(),
                           products.symbol_role_maps.front().product_id});
        auto model_stage = RetainedPlanningModelStage::create_verified(
            retained, staging_parent);
        const auto *target = model_map.find_target(
            core::ControllableComponentId(
                std::string(deployment::test::kLite6ControllableComponentId)),
            core::CommandTargetId(
                std::string(deployment::test::kLite6ArmTargetId)));
        EXPECT_NE(target, nullptr);
        if (target == nullptr || target->model_groups.empty()) {
          throw std::logic_error(
              "cross-bundle fixture has no Lite6 arm model group");
        }
        auto shared_model = ManyForgeCollisionEngine::load_shared_model(
            std::move(model_name), model_stage.loader_urdf_path(),
            model_stage.srdf_path(), model_stage.package_paths(),
            target->model_groups.front().compiled_group_name);
        return std::pair{
            RetainedCollisionWorldProjector::create_verified(
                shared_model, *fixture.bundle, model_map, retained),
            std::move(shared_model)};
      };

  auto [predecessor_projector, predecessor_shared_model] =
      load_projector(predecessor, "projection_predecessor");
  auto [candidate_projector, candidate_shared_model] =
      load_projector(candidate, "projection_candidate");
  const auto initial_scene = make_collision_scene_snapshot(
      core::CellId(std::string(cell_id)), 2U,
      core::SceneResourceId("cross-bundle-object"), 2.0, 0.1);
  const core::ProjectionRevisionDTO predecessor_revision{
      predecessor.bundle->retained_bundle_id(),
      predecessor.bundle->value().cell_graph.graph_revision,
      initial_scene.revision};
  const core::ProjectionRevisionDTO candidate_revision{
      candidate.bundle->retained_bundle_id(),
      candidate.bundle->value().cell_graph.graph_revision,
      initial_scene.revision};
  const core::ProjectionExecutionHostBindingDTO binding{
      core::CapabilityProviderBindingId("cross_bundle_planner_binding"),
      core::CapabilityProviderBindingRevision("cross-bundle-binding-revision"),
      core::RuntimeUnitId("cross_bundle_native_execution"),
      core::RuntimeEpoch("cross-bundle-native-epoch-1")};
  std::int64_t clock = 400;
  auto projection_result = RetainedPlannerSceneProjection::CreateInitialized(
      std::move(predecessor_projector),
      predecessor.bundle->value().compiled_products.planning_collision_model,
      binding, initial_scene,
      RetainedPlannerSceneProjectionConfig{
          "cross-bundle-transactional-projection", 8U, std::nullopt},
      [&clock] { return clock++; });
  ASSERT_TRUE(projection_result.ok()) << core::ErrorJson(projection_result.error());
  auto projection = std::move(projection_result.value());
  EXPECT_EQ(projection->collision_shared_model(), predecessor_shared_model);
  const auto predecessor_lease = projection->RetainProjection(
      predecessor_revision,
      core::ProjectionLeaseId("command-fenced-predecessor-lease"));
  ASSERT_TRUE(predecessor_lease.ok()) << core::ErrorJson(predecessor_lease.error());
  const auto predecessor_frame =
      projection->ResolveSceneFrame(core::SceneFrameResolutionQueryDTO{
          core::CellSceneFrameRefDTO{core::CellId(std::string(cell_id))},
          predecessor_lease.value().projection_binding});
  ASSERT_FALSE(predecessor_frame.ok());
  EXPECT_TRUE(core::HasReason(predecessor_frame.error(), core::ErrorReason::native_scene_frame_lease_unavailable));
  projection->ReleaseProjection(
      predecessor_lease.value().projection_binding.projection_lease_id);
  const auto predecessor_world = projection->snapshot();
  ASSERT_NE(predecessor_world, nullptr);

  const core::NativeProjectionRebuildDTO request{
      binding, candidate_revision,
      candidate.bundle->value().compiled_products.planning_collision_model,
      std::make_shared<const core::LogicalSceneSnapshotDTO>(initial_scene)};
  const auto unprepared = projection->RebuildProjection(request);
  EXPECT_EQ(unprepared.result,
            core::ProjectionCommitResultStateDTO::kRejectedRollbackProven);
  ASSERT_TRUE(unprepared.error.has_value());
  EXPECT_TRUE(core::HasReason(
      *unprepared.error,
      core::ErrorReason::native_projection_rebuild_mismatch));
  EXPECT_EQ(projection->snapshot(), predecessor_world);
  EXPECT_TRUE(
      projection->ProjectionHealth().healthy_for_target(predecessor_revision));

  // A different retained model is installed only after the old computational
  // projection is retired; it is never swapped into a healthy projection.
  projection.reset();
  auto candidate_result = RetainedPlannerSceneProjection::CreateInitialized(
      std::move(candidate_projector), request.planning_collision_model,
      binding, initial_scene,
      RetainedPlannerSceneProjectionConfig{
          "cross-bundle-candidate-projection", 8U, std::nullopt},
      [&clock] { return clock++; });
  ASSERT_TRUE(candidate_result.ok()) << core::ErrorJson(candidate_result.error());
  auto candidate_projection = std::move(candidate_result.value());
  EXPECT_TRUE(candidate_projection->ProjectionHealth().healthy_for_target(
      candidate_revision));
  EXPECT_EQ(candidate_projection->collision_shared_model(),
            candidate_shared_model);
  EXPECT_NE(candidate_projection->snapshot(), predecessor_world);
  EXPECT_NE(candidate_projection->snapshot()->publisher_id,
            predecessor_world->publisher_id);
  const auto candidate_lease = candidate_projection->RetainProjection(
      candidate_revision,
      core::ProjectionLeaseId("command-fenced-candidate-lease"));
  ASSERT_TRUE(candidate_lease.ok()) << core::ErrorJson(candidate_lease.error());
  const auto candidate_frame =
      candidate_projection->ResolveSceneFrame(core::SceneFrameResolutionQueryDTO{
          core::CellSceneFrameRefDTO{core::CellId(std::string(cell_id))},
          candidate_lease.value().projection_binding});
  ASSERT_FALSE(candidate_frame.ok());
  EXPECT_TRUE(core::HasReason(candidate_frame.error(), core::ErrorReason::native_scene_frame_lease_unavailable));
  candidate_projection->ReleaseProjection(
      candidate_lease.value().projection_binding.projection_lease_id);
}

/// Exact Lite6 retained collision projector for scene-build tests.
struct SceneProjectionFixture final {
  SceneProjectionFixture() {
    const auto package_root = temporary.path() / "retained-package";
    const auto staging_parent = temporary.path() / "private-stages";
    std::filesystem::create_directory(package_root);
    std::filesystem::create_directory(staging_parent);
    bundle = deployment::test::
                 materialize_lite6_ros2_control_retained_consumer_fixture(
                     package_root)
                     .bundle;
    if (bundle == nullptr) {
      throw std::logic_error("Lite6 scene projection fixture has no retained bundle");
    }
    const auto &products = bundle->value().compiled_products;
    planning_collision_model = products.planning_collision_model;
    const auto retained = load_lite6_planning_model(
        package_root, {bundle->retained_bundle_id(),
                       products.planning_collision_model.product_id});
    const auto model_map = load_lite6_model_map(
        package_root, {bundle->retained_bundle_id(),
                       products.symbol_role_maps.front().product_id});
    auto stage =
        RetainedPlanningModelStage::create_verified(retained, staging_parent);
    const auto *target = model_map.find_target(
        core::ControllableComponentId(
            std::string(deployment::test::kLite6ControllableComponentId)),
        core::CommandTargetId(std::string(deployment::test::kLite6ArmTargetId)));
    if (target == nullptr || target->model_groups.empty()) {
      throw std::logic_error("Lite6 scene projection fixture has no arm group");
    }
    auto shared_model = ManyForgeCollisionEngine::load_shared_model(
        "retained_lite6_lazy_scene_projection", stage.loader_urdf_path(),
        stage.srdf_path(), stage.package_paths(),
        target->model_groups.front().compiled_group_name);
    projector.emplace(RetainedCollisionWorldProjector::create_verified(
        shared_model, *bundle, model_map, retained));
  }

  [[nodiscard]] const core::CellId &cell_id() const {
    return bundle->value().cell_graph.cell_id;
  }

  [[nodiscard]] core::ProjectionRevisionDTO
  revision(const core::LogicalSceneSnapshotDTO &scene) const {
    return {bundle->retained_bundle_id(),
            bundle->value().cell_graph.graph_revision, scene.revision};
  }

  ScopedTemporaryRoot temporary;
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  core::RetainedProductDTO planning_collision_model{
      core::ProductId(""), core::RetainedProductKind::kPlanningCollisionModel,
      core::ProductContractId(""), core::ProductContractRevision(""), {}};
  std::optional<RetainedCollisionWorldProjector> projector;
};

constexpr std::string_view kObservedObject = "a-observed";
constexpr std::string_view kOtherObject = "b-other";

[[nodiscard]] core::SceneObjectProviderEvidenceDTO observed_evidence() {
  return core::SceneObjectProviderEvidenceDTO{
      core::ProviderInstanceId("isaac.pose.observer"),
      core::ProviderManifestId("manyforge.provider.logical_scene"),
      core::ProviderManifestRevision("sha256:" + std::string(64U, 'b')),
      "sha256:" + std::string(64U, 'a')};
}

[[nodiscard]] core::Pose3DTO observed_pose(const double x_m) {
  return {{x_m, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}};
}

/// Observed object at `x_m` plus one unobserved object.
[[nodiscard]] core::LogicalSceneSnapshotDTO
make_lazy_scene(const core::CellId &cell_id, const std::uint64_t scene_revision_id,
                const double x_m) {
  auto base = make_projection_runtime_shadow_snapshot(cell_id);
  core::LogicalSceneSnapshotDTO snapshot = *base.shared();
  snapshot.revision.revision_id = scene_revision_id;
  snapshot.transaction_sequence = scene_revision_id - 1U;
  snapshot.topology_epoch = scene_revision_id - 1U;
  snapshot.objects.push_back(core::SceneObjectSnapshotDTO{
      core::SceneResourceId(std::string(kObservedObject)),
      {core::BoxShapeDTO{{0.1, 0.1, 0.1}}},
      core::CellFixedSceneObjectPlacementDTO{cell_id, observed_pose(x_m)},
      observed_evidence(),
  });
  snapshot.objects.push_back(core::SceneObjectSnapshotDTO{
      core::SceneResourceId(std::string(kOtherObject)),
      {core::BoxShapeDTO{{0.1, 0.1, 0.1}}},
      core::CellFixedSceneObjectPlacementDTO{cell_id, observed_pose(12.0)},
      std::nullopt,
  });
  snapshot.revision.content_hash =
      core::logical_scene_identity::ComputeLogicalSceneContentHash(snapshot);
  if (!snapshot.locally_valid()) {
    throw std::logic_error("test lazy logical-scene snapshot is invalid");
  }
  return snapshot;
}

[[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection>
make_lazy_projection(const SceneProjectionFixture &fixture,
                     const core::LogicalSceneSnapshotDTO &initial) {
  auto created = RetainedPlannerSceneProjection::CreateInitialized(
      *fixture.projector, fixture.planning_collision_model,
      core::ProjectionExecutionHostBindingDTO{
          core::CapabilityProviderBindingId("lite6_joint_planner_binding"),
          core::CapabilityProviderBindingRevision("planner-binding-revision"),
          core::RuntimeUnitId("execution-host"),
          core::RuntimeEpoch("execution-host-epoch-1")},
      initial,
      RetainedPlannerSceneProjectionConfig{"retained-lite6-lazy-projection",
                                           8U, std::nullopt},
      [] { return std::int64_t{5'000'000'000}; });
  if (!created.ok()) {
    throw std::logic_error(core::ErrorJson(created.error()));
  }
  return created.value();
}

/// Commit one move of the observed object as an ordinary pose transaction.
core::LogicalSceneSnapshotDTO
commit_observed_move(const SceneProjectionFixture &fixture,
                     RetainedPlannerSceneProjection &projection,
                     const core::LogicalSceneSnapshotDTO &current,
                     const double x_m) {
  auto next = make_lazy_scene(fixture.cell_id(),
                              current.revision.revision_id + 1U, x_m);
  const core::SceneTransactionDTO transaction{
      core::TestRequestKey("lazy-move-" + std::to_string(next.revision.revision_id)),
      {},
      next.transaction_sequence,
      fixture.revision(current),
      fixture.revision(next),
      core::ContentDigest(std::string(kZeroDigest)),
      core::ResolvedUpsertSceneObjectDTO{next.objects.front()},
      core::ContentDigest(std::string(kZeroDigest))};
  const auto committed = projection.ApplyTransaction(transaction);
  if (committed.result != core::ProjectionCommitResultStateDTO::kCommitted) {
    throw std::logic_error("lazy projection move was not committed: " +
                           (committed.error ? core::ErrorJson(*committed.error)
                                            : std::string("no error")));
  }
  return next;
}

// OD-649 end to end: the occupancy mask of a real compiled Lite6 cell, its
// frames joined by deployment::published_link_frames from the compiled
// model map and a published_frame_prefixes row per owning component (here
// `<component>/`, so a published name differs from its compiled one), masks
// every robot geometry in its link's published TF frame: that prefix + the
// source link name; the map never sees a compiled link name.
TEST(RetainedProductCrossConsumer, OccupancyMaskOfACompiledCellUsesThePublishedLinkFrames) {
  SceneProjectionFixture fixture;
  const auto &products = fixture.bundle->value().compiled_products;
  const auto model_map = load_lite6_model_map(
      fixture.temporary.path() / "retained-package",
      {fixture.bundle->retained_bundle_id(), products.symbol_role_maps.front().product_id});
  std::vector<deployment::ros2_control_execution_runtime_contract::Configuration::RootFramePrefix>
      rows;
  std::map<std::string, std::string> expected;
  for (const auto &occurrence : model_map.model_occurrences()) {
    if (!occurrence.owner_component_id) continue;
    const auto prefix = occurrence.owner_component_id->value() + "/";
    if (std::none_of(rows.begin(), rows.end(), [&](const auto &row) {
          return row.controllable_component_id == *occurrence.owner_component_id;
        }))
      rows.push_back({*occurrence.owner_component_id, prefix});
    for (const auto &symbol : model_map.symbols())
      if (symbol.source.kind == deployment::OccurrenceSymbolKind::kLink &&
          symbol.source.model_instance_id == occurrence.model_instance_id)
        expected.emplace(symbol.compiled_name, prefix + symbol.source.source_name);
  }
  ASSERT_FALSE(rows.empty());
  OccupancyMaskBuilder builder(*fixture.projector,
                               deployment::published_link_frames(model_map, rows), false);
  core::CollisionWorldSnapshot world;
  world.revision.revision_id = 1U;
  world.bodies = fixture.projector->component_projection().component_bodies;
  ASSERT_FALSE(world.bodies.empty());
  const auto mask = builder.Build(world, 0);
  ASSERT_NE(mask, nullptr);
  std::size_t masked = 0;
  for (const auto &body : world.bodies) {
    SCOPED_TRACE(body.body_id);
    const auto published = expected.find(body.frame_id);
    ASSERT_NE(published, expected.end());
    EXPECT_NE(published->second, body.frame_id);
    for (std::size_t index = 0; index != body.geometries.size(); ++index) {
      const auto id = body.body_id + "/geometry/" + std::to_string(index);
      const auto found = std::find_if(mask->bodies.begin(), mask->bodies.end(),
                                      [&](const auto &each) { return each.id == id; });
      ASSERT_NE(found, mask->bodies.end()) << id;
      EXPECT_EQ(found->role, OccupancyMaskRole::kRobot);
      EXPECT_EQ(found->frame, published->second);
      ++masked;
    }
  }
  EXPECT_GT(masked, 0U);
  EXPECT_EQ(mask->bodies.size(), masked);
}

/// A map control over a real map core that records every mask it is sent
/// (with its incarnation); Install starts the next incarnation (a Load).
class MaskRecordingControl final : public IOccupancyMapControl {
 public:
  MaskRecordingControl() {
    occupancy_map::Config config;
    config.frame = frame_;
    config.resolution_m = 0.05;
    config.min_m = {-6.0, -6.0, -6.0};
    config.max_m = {6.0, 6.0, 6.0};
    config.max_nodes = 1U << 16U;
    config.max_snapshots = 4U;
    auto created = occupancy_map::Map::Create(config);
    if (!std::holds_alternative<std::unique_ptr<occupancy_map::Map>>(created)) {
      throw std::runtime_error("occupancy map refused its configuration");
    }
    map_ = std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created));
  }
  struct Sent final {
    std::uint64_t incarnation{};
    std::uint64_t world_revision{};
  };
  /// The first mask sent for `world_revision` (waits up to 10 s).
  [[nodiscard]] std::optional<Sent> WaitFor(const std::uint64_t world_revision) {
    std::unique_lock lock(mutex_);
    const auto found = [&]() -> std::optional<Sent> {
      for (const auto &each : sent_)
        if (each.world_revision == world_revision) return each;
      return std::nullopt;
    };
    changed_.wait_for(lock, std::chrono::seconds(10), [&] { return found().has_value(); });
    return found();
  }
  /// Whether a mask of `incarnation` is sent within 10 s.
  [[nodiscard]] bool WaitForIncarnation(const std::uint64_t incarnation) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10), [&] {
      return std::any_of(sent_.begin(), sent_.end(),
                         [&](const auto &each) { return each.incarnation == incarnation; });
    });
  }

  [[nodiscard]] OccupancyMapView Read() const noexcept override {
    return OccupancyMapView{Incarnation(), map_->Read()};
  }
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override {
    return incarnation_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override { return 1U << 20U; }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override {
    return map_->Empty();
  }
  [[nodiscard]] const std::string &Frame() const noexcept override { return frame_; }
  [[nodiscard]] CheckedOccupancyMask CheckMask(
      std::shared_ptr<const OccupancyMask> mask) const override {
    return {std::move(mask), OccupancyMaskRefusal::kNone};
  }
  [[nodiscard]] OccupancyMaskRefusal SetMask(std::uint64_t incarnation,
                                             CheckedOccupancyMask mask) override {
    {
      const std::lock_guard lock(mutex_);
      sent_.push_back({incarnation, mask.mask ? mask.mask->world_revision : 0U});
    }
    changed_.notify_all();
    return OccupancyMaskRefusal::kNone;
  }
  void SetMaskRequest(std::function<void()>) override {}
  [[nodiscard]] bool MasksSceneObjects() const override { return false; }
  std::uint64_t Clear() override { return 0U; }
  [[nodiscard]] std::uint64_t AppliedClear() const override { return 0U; }
  void Install() override { incarnation_.fetch_add(1U, std::memory_order_acq_rel); }
  void AfterCommit() noexcept override {}
  void Retire() override {}

 private:
  std::string frame_{"cell"};
  std::unique_ptr<occupancy_map::Map> map_;
  std::atomic<std::uint64_t> incarnation_{0U};
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<Sent> sent_;
};

/// The cell's map as a Load hands it to projections: its control, source,
/// authority, and a mask builder made from `projection` (every compiled
/// frame published under its own name).
struct LoadedMap final {
  explicit LoadedMap(const SceneProjectionFixture &fixture)
      : control(std::make_shared<MaskRecordingControl>()),
        source_owner(control, {}),
        authority(std::make_shared<OccupancyMaskAuthority>(
            control, OccupancyMaskAuthority::Ports{[] { return std::int64_t{1'000}; },
                                                   [] { return false; }})),
        declaration{core::ControllableComponentId("occupancy"), source_owner.source()} {
    for (const auto &body : fixture.projector->component_projection().component_bodies)
      frames.emplace(body.frame_id, body.frame_id);
  }
  [[nodiscard]] std::shared_ptr<OccupancyMaskBuilder> Builder(
      const RetainedPlannerSceneProjection &projection) const {
    return std::make_shared<OccupancyMaskBuilder>(projection.collision_world_projector(), frames,
                                                  false);
  }
  /// The designated projection's binding.
  [[nodiscard]] ProjectionOccupancyMapBinding Duty(
      const RetainedPlannerSceneProjection &projection) const {
    return {declaration, authority, Builder(projection)};
  }
  /// Any other projection's binding: the body only.
  [[nodiscard]] ProjectionOccupancyMapBinding BodyOnly() const { return {declaration, nullptr, nullptr}; }

  std::shared_ptr<MaskRecordingControl> control;
  OccupancyMapCollisionSourceOwner source_owner;
  std::shared_ptr<OccupancyMaskAuthority> authority;
  core::OccupancyMapDeclaration declaration;
  PublishedFrames frames;
};

/// The projection's current world revision, built now if a change is
/// pending (the planners' synchronous refresh).
std::uint64_t current_world_revision(RetainedPlannerSceneProjection &projection) {
  const auto inventory = projection.current_scene_snapshot_lease_inventory();
  if (!inventory || !inventory->bundle.world) throw std::logic_error("projection has no world");
  return inventory->bundle.world->revision.revision_id;
}

// OD-649 (SX DX-4834 (1)): the designated projection tags every world it
// publishes with the incarnation its install sampled, never a later one. A
// Load paused between the control's Install and the projections' install
// (the control already in its next incarnation) publishes a scene change's
// world with the old incarnation, which the map ignores as stale; the
// install then stages the current world for the new one.
TEST(RetainedProductCrossConsumer, AWorldPublishedBeforeItsProjectionsInstallKeepsTheOldIncarnation) {
  SceneProjectionFixture fixture;
  auto scene = make_lazy_scene(fixture.cell_id(), 2U, 10.0);
  const auto projection = make_lazy_projection(fixture, scene);
  LoadedMap map(fixture);

  // Load 1, as the commit runs it: the control's Install, the designation,
  // the install; after the locks, the builder's wake.
  map.control->Install();
  static_cast<void>(map.authority->Designate(projection->collision_build_wake()));
  static_cast<void>(projection->InstallOccupancyMap(map.Duty(*projection)));
  projection->AfterOccupancyMapInstall();
  const auto first = current_world_revision(*projection);
  const auto first_sent = map.control->WaitFor(first);
  ASSERT_TRUE(first_sent.has_value());
  EXPECT_EQ(first_sent->incarnation, 1U);

  // Load 2 pauses after the control's Install; a scene change publishes.
  map.control->Install();
  scene = commit_observed_move(fixture, *projection, scene, 10.1);
  const auto paused = current_world_revision(*projection);
  ASSERT_GT(paused, first);
  const auto paused_sent = map.control->WaitFor(paused);
  ASSERT_TRUE(paused_sent.has_value());
  EXPECT_EQ(paused_sent->incarnation, 1U);

  // Its install: the current world's mask for incarnation 2.
  static_cast<void>(projection->InstallOccupancyMap(map.Duty(*projection)));
  projection->AfterOccupancyMapInstall();
  EXPECT_TRUE(map.control->WaitForIncarnation(2U));
}

// OD-649 (SX DX-4834 (2)): a Load that moves the mask duty to another
// projection, with no scene event after it, still sends that projection's
// first mask. The registry (InstallOccupancyMapSet, replayed here in its
// order: no projection-level registry harness exists) designates the new
// builder before any install stages work, so a builder pass that runs
// between its install and the post-lock wake (a scene change's) submits as
// the designated builder instead of being ignored and losing the mask.
TEST(RetainedProductCrossConsumer, AMovedMaskDutySendsItsFirstMaskWithoutAnotherSceneEvent) {
  SceneProjectionFixture fixture;
  const auto scene = make_lazy_scene(fixture.cell_id(), 2U, 10.0);
  const auto first = make_lazy_projection(fixture, scene);
  const auto second = make_lazy_projection(fixture, scene);
  LoadedMap map(fixture);

  map.control->Install();
  static_cast<void>(map.authority->Designate(first->collision_build_wake()));
  static_cast<void>(first->InstallOccupancyMap(map.Duty(*first)));
  static_cast<void>(second->InstallOccupancyMap(map.BodyOnly()));
  first->AfterOccupancyMapInstall();
  second->AfterOccupancyMapInstall();
  ASSERT_TRUE(map.control->WaitForIncarnation(1U));

  // Load 2 moves the duty to `second`.
  map.control->Install();
  const auto displaced = map.authority->Designate(second->collision_build_wake());
  EXPECT_EQ(displaced, first->collision_build_wake());
  static_cast<void>(first->InstallOccupancyMap(map.BodyOnly()));
  static_cast<void>(second->InstallOccupancyMap(map.Duty(*second)));
  // A builder pass between the install and the post-lock wake.
  second->AfterOccupancyMapInstall();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  first->AfterOccupancyMapInstall();
  second->AfterOccupancyMapInstall();
  EXPECT_TRUE(map.control->WaitForIncarnation(2U));
}

TEST(RetainedProductCrossConsumer,
     PlanningAndSnapshotConsumersUseTheLatestCommittedScene) {
  SceneProjectionFixture fixture;
  auto scene = make_lazy_scene(fixture.cell_id(), 2U, 10.0);
  const auto projection = make_lazy_projection(fixture, scene);
  const auto initial = projection->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(initial.has_value());
  ASSERT_NE(initial->bundle.world, nullptr);
  const auto initial_world_revision = initial->bundle.world->revision.revision_id;

  for (const double x_m : {10.1, 10.2, 10.3}) {
    scene = commit_observed_move(fixture, *projection, scene, x_m);
  }
  EXPECT_EQ(projection->logical_snapshot()->revision, scene.revision);
  EXPECT_TRUE(projection->ProjectionHealth().healthy_for_target(
      fixture.revision(scene)));

  // The worker can run between commits. Consumers still get the exact
  // latest scene, irrespective of how much of the burst was coalesced.
  const auto built = projection->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(built.has_value());
  ASSERT_NE(built->bundle.world, nullptr);
  EXPECT_EQ(built->projection_binding.projection_revision,
            fixture.revision(scene));
  EXPECT_GT(built->bundle.world->revision.revision_id, initial_world_revision);
  const auto observed = std::find_if(
      built->bundle.world->bodies.begin(), built->bundle.world->bodies.end(),
      [](const core::CollisionWorldBody &body) {
        return body.body_id == "scene/" + std::string(kObservedObject) +
                                   "/shape/0";
      });
  ASSERT_NE(observed, built->bundle.world->bodies.end());
  EXPECT_DOUBLE_EQ(observed->pose.position_m.x_m, 10.3);

  // Unchanged scene: every consumer reuses the cache.
  EXPECT_EQ(projection->current_scene_snapshot_lease_inventory()->bundle.world,
            built->bundle.world);
  EXPECT_EQ(projection->snapshot(), built->bundle.world);
  const auto lease = projection->RetainCurrentProjection(
      core::ProjectionLeaseId("lazy.plan.after-build"));
  ASSERT_TRUE(lease.ok()) << core::ErrorJson(lease.error());
  EXPECT_EQ(lease.value().bundle.world, built->bundle.world);
  projection->ReleaseProjection(lease.value().projection_binding.projection_lease_id);

  // A planner starting after a further change gets the rebuilt world.
  scene = commit_observed_move(fixture, *projection, scene, 10.4);
  const auto planned = projection->RetainCurrentProjection(
      core::ProjectionLeaseId("lazy.plan.after-change"));
  ASSERT_TRUE(planned.ok()) << core::ErrorJson(planned.error());
  EXPECT_EQ(planned.value().projection_binding.projection_revision,
            fixture.revision(scene));
  EXPECT_EQ(planned.value().bundle.world->revision.revision_id,
            built->bundle.world->revision.revision_id + 1U);
  projection->ReleaseProjection(planned.value().projection_binding.projection_lease_id);
}

TEST(RetainedProductCrossConsumer,
     CommitsWakeTheWorkerAndCoalesceWhileRuntimeKeepsItsPreviousWorld) {
  SceneProjectionFixture fixture;
  auto scene = make_lazy_scene(fixture.cell_id(), 2U, 10.0);
  std::promise<core::RuntimeCollisionQueryBundlePtr> first_build;
  std::promise<core::RuntimeCollisionQueryBundlePtr> follow_up_build;
  auto first = first_build.get_future();
  auto follow_up = follow_up_build.get_future();
  std::size_t changed_builds = 0U;
  const auto projection = make_lazy_projection(fixture, scene);
  const auto before = projection->published_runtime_collision_query_bundle();
  ASSERT_NE(before, nullptr);
  ASSERT_NE(before->world, nullptr);

  // Destroying the promise also releases the worker if a test assertion fails.
  std::promise<void> release_first;
  const auto slot = projection->register_runtime_collision_policy(
      before, [&, before, release = release_first.get_future().share()](
                  core::RuntimeCollisionQueryBundlePtr bundle) {
        if (bundle == before) return bundle;
        const auto build = ++changed_builds;
        if (build == 1U) {
          first_build.set_value(bundle);
          release.wait();
        } else if (build == 2U) {
          follow_up_build.set_value(bundle);
        }
        return bundle;
      });
  ASSERT_NE(slot, nullptr);

  scene = commit_observed_move(fixture, *projection, scene, 10.1);
  ASSERT_EQ(first.wait_for(std::chrono::seconds(10)), std::future_status::ready)
      << "the commit did not wake the worker before any consumer read";
  const auto first_bundle = first.get();
  ASSERT_NE(first_bundle, nullptr);
  ASSERT_NE(first_bundle->world, nullptr);
  ASSERT_TRUE(first_bundle->projection_revision.has_value());
  EXPECT_EQ(*first_bundle->projection_revision, fixture.revision(scene));

  // While the worker is preparing the runtime policy for the first change,
  // the monitor still has the previous complete bundle and commits proceed.
  EXPECT_EQ(slot->load(), before);
  auto burst = std::async(std::launch::async, [&, next = scene]() mutable {
    for (const double x_m : {10.2, 10.3, 10.4}) {
      next = commit_observed_move(fixture, *projection, next, x_m);
    }
    return next;
  });
  const auto burst_status = burst.wait_for(std::chrono::seconds(10));
  EXPECT_EQ(slot->load(), before);
  release_first.set_value();
  ASSERT_EQ(burst_status, std::future_status::ready)
      << "commits waited for the pending runtime policy";
  scene = burst.get();

  ASSERT_EQ(follow_up.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  const auto latest = follow_up.get();
  ASSERT_NE(latest, nullptr);
  ASSERT_NE(latest->world, nullptr);
  ASSERT_TRUE(latest->projection_revision.has_value());
  EXPECT_EQ(*latest->projection_revision, fixture.revision(scene));
  EXPECT_EQ(first_bundle->world->revision.revision_id,
            before->world->revision.revision_id + 1U);
  EXPECT_EQ(latest->world->revision.revision_id,
            first_bundle->world->revision.revision_id + 1U);
  EXPECT_TRUE(latest->lookup_order_valid);
  EXPECT_EQ(projection->published_runtime_collision_query_bundle(), latest);
  const auto inventory = projection->current_scene_snapshot_lease_inventory();
  ASSERT_TRUE(inventory.has_value());
  EXPECT_EQ(inventory->bundle.world, latest->world);
}

template <class Prepared>
void stage_prepared_activation(const std::filesystem::path &root,
                               const Prepared &prepared) {
  deployment::FilesystemCatalogArtifactStore catalogs(root);
  for (const auto &artifact : prepared.catalog_artifacts) {
    const auto stored = catalogs.put_if_absent(
        artifact.content_addressed_store_key, artifact.content_digest, artifact.bytes);
    if (stored.content_digest != artifact.content_digest ||
        stored.byte_size != artifact.bytes.size())
      throw std::logic_error("activation catalog publication changed captured identity");
  }
  deployment::FilesystemRawArtifactStore raw(root);
  for (const auto &artifact : prepared.raw_artifacts) {
    const auto stored = raw.put_if_absent(artifact.bytes);
    if (stored.content_addressed_store_key != artifact.content_addressed_store_key ||
        stored.content_digest != artifact.content_digest)
      throw std::logic_error("activation raw publication changed captured identity");
  }
  deployment::FilesystemRetainedBundleRepository bundles(root);
  static_cast<void>(bundles.put_if_absent(prepared.bundle));
}

namespace io_resolver_tests {
using V = deployment::CanonicalValue;
V member(V root, std::string_view name, V value) {
  auto fields = root.as_object();
  for (auto &[key, selected] : fields)
    if (key == name) {
      selected = std::move(value);
      return V(std::move(fields));
    }
  fields.emplace_back(std::string(name), std::move(value));
  return V(std::move(fields));
}

class Fixture final {
public:
  Fixture() {
    const auto retained =
        deployment::test::materialize_boolean_io_retained_fixture(
            package.path(), true, false, false, false);
    bundle = retained.bundle;
    deployment::FilesystemVerifiedRetainedModelMapSource maps(package.path());
    map = maps.get_verified({bundle->retained_bundle_id(),
                             bundle->value()
                                 .compiled_products.symbol_role_maps.front()
                                 .product_id});
    if (!map)
      throw std::logic_error(
          "IO resolver fixture has no real retained model map");
    deployment::FilesystemCatalogArtifactStore catalog(package.path());
    auto root = deployment::parse_strict_json_model_yaml(R"({
      "api_version":"manyforge.program.v5",
      "program_revision":"sha256:0000000000000000000000000000000000000000000000000000000000000000",
      "program_profile":"manyforge-cell-v1",
      "catalog":{"api_version":"manyforge.node_catalog.v4","content_version":"0.0.0"},
      "blackboard":{"namespaces":[],"keys":[]},
      "tree":{"node_id":"io.check_input","instance_id":"check","parameters":{"signal":{"component_id":"device.io","signal_name":"ready"},"expected_value":true},"children":[]}
    })").root();
    root = member(root, "catalog", member(*root.find_object_member("catalog"), "content_version",
        V(bundle->value().catalogs.node_environment.content_version)));
    root = deployment::normalize_program_authoring(root);
    const auto revision = deployment::detail::compute_content_identity(
        root, {"program-revision", "manyforge.program.v5", "program_revision"});
    root = member(root, "program_revision", V(revision));
    program = deployment::verify_program_binding_contract(
        deployment::canonical_json(root), *bundle, *map, catalog);
    authored_binding = deployment::compile_program_binding(*program, *bundle, *map, catalog);
    const auto activation = deployment::test::materialize_boolean_io_retained_fixture(
        artifacts.path(), true, false, false, false);
    if (activation.bundle->retained_bundle_id() != bundle->retained_bundle_id())
      throw std::logic_error("IO activation root retained a different bundle");
    deployment::FilesystemCatalogArtifactStore activation_catalog(artifacts.path());
    deployment::FilesystemProgramRepository programs(artifacts.path());
    deployment::FilesystemProgramBindingRepository bindings(artifacts.path());
    if (!programs.put_if_absent(program, *bundle) ||
        !bindings.put_if_absent(authored_binding, *bundle, *map, activation_catalog))
      throw std::logic_error(
          "IO resolver fixture could not publish exact authored artifacts");
  }

  ScopedTemporaryRoot package, artifacts;
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  std::optional<deployment::VerifiedRetainedModelMap> map;
  std::shared_ptr<const deployment::ProgramBindingContract> program;
  std::shared_ptr<const deployment::ProgramBinding> authored_binding;
};

TEST(RetainedProductConsumerTest,
     IoResolverCapturesQualifiedProviderOnlyProductWithoutExecutionBindings) {
  Fixture fixture;
  ProductBackedRuntimeParticipantResolver resolver(
      fixture.package.path(), fixture.bundle, *fixture.map, {}, {},
      fixture.artifacts.path());
  const auto &value = fixture.authored_binding->value();
  const core::ProgramRunExecutionCaptureDTO request{
      core::CellAdmissionClaimGeneration(1U),
      core::ProgramRunNumber(107U),
      value.program_revision,
      value.program_binding_id,
      value.retained_bundle_id,
      value.graph_revision,
      {}};
  const auto capture = resolver.ResolveProgramCapture(request);
  ASSERT_TRUE(capture.ok()) << core::ErrorJson(capture.error());
  ASSERT_TRUE(capture.value().table);
  ASSERT_TRUE(capture.value().binding);
  const auto target = resolver.ResolveBoundTarget(
      *fixture.authored_binding, {core::ControllableComponentId("device.io"), core::CommandTargetId("gpio")},
      core::CapabilityId("io.gpio.get_input"));
  ASSERT_TRUE(target.ok()) << core::ErrorJson(target.error());
  EXPECT_FALSE(target.value().control_binding());
  EXPECT_FALSE(target.value().control_domain());
  const auto selected = resolver.ResolveOperationTarget(
      value.program_binding_id, {core::ControllableComponentId("device.io"), core::CommandTargetId("gpio")});
  ASSERT_TRUE(selected.ok());
  ASSERT_EQ(selected.value().signal_references.size(), 1U);
  EXPECT_EQ(selected.value().signal_references.front().signal_name, "ready");
  auto injected = request;
  injected.binding = capture.value().binding;
  EXPECT_FALSE(resolver.ResolveProgramCapture(std::move(injected)).ok());
}

TEST(RetainedProductConsumerTest,
     SealedCaptureRetainsActualSourceAliasesWithoutAResolver) {
  Fixture fixture;
  const auto &value = fixture.authored_binding->value();
  const core::ProgramRunExecutionCaptureDTO request{
      core::CellAdmissionClaimGeneration(1U),
      core::ProgramRunNumber(110U),
      value.program_revision,
      value.program_binding_id,
      value.retained_bundle_id,
      value.graph_revision,
      {}};
  const auto *table = &fixture.program->execution_table();
  const auto *declarations = &fixture.program->blackboard_key_declarations();
  const auto *binding = &fixture.authored_binding->value();
  const std::weak_ptr<const deployment::ProgramBindingContract>
      program_lifetime = fixture.program;
  const std::weak_ptr<const deployment::ProgramBinding> binding_lifetime =
      fixture.authored_binding;
  {
    const auto capture = detail::ResolveSealedProgramCapture(
        request, fixture.program, fixture.authored_binding, *fixture.bundle);
    ASSERT_TRUE(capture.ok()) << core::ErrorJson(capture.error());
    ASSERT_TRUE(capture.value().table);
    ASSERT_TRUE(capture.value().binding);
    ASSERT_TRUE(capture.value().blackboard_key_declarations);
    ASSERT_TRUE(capture.value().io_conditions);
    EXPECT_EQ(capture.value().table.get(), table);
    EXPECT_EQ(capture.value().binding.get(), binding);
    EXPECT_EQ(capture.value().blackboard_key_declarations.get(), declarations);
    EXPECT_EQ(capture.value().claim_generation, request.claim_generation);
    EXPECT_EQ(capture.value().program_run_id, request.program_run_id);
    EXPECT_TRUE(capture.value().io_conditions->program_node_conditions.empty());
    EXPECT_TRUE(capture.value()
                    .io_conditions->referenced_program_blackboard_keys.empty());
    // The aliases, rather than a resolver or another product registry, retain
    // the exact sealed source objects after their original pins are released.
    fixture.program.reset();
    fixture.authored_binding.reset();
    EXPECT_FALSE(program_lifetime.expired());
    EXPECT_FALSE(binding_lifetime.expired());
    EXPECT_EQ(capture.value().table.get(), table);
    EXPECT_EQ(capture.value().binding.get(), binding);
  }
  EXPECT_TRUE(program_lifetime.expired());
  EXPECT_TRUE(binding_lifetime.expired());
}

#ifdef MANYFORGE_RETAINED_ROS2_CONTROL_TEST_FACTORY
TEST(RetainedProductConsumerTest, PneumaticCaptureDeclaresTheBoundIoEffects) {
  ScopedTemporaryRoot package, artifacts;
  const auto empty_rules = deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root();
  const auto product = deployment::test::MaterializeMaintainedInterruptDeployment(
      package.path(), empty_rules, "examples/mock_lite6_pneumatic_pick_and_place.scenario");
  ASSERT_TRUE(product.model_map);
  const auto fixture = deployment::test::compile_pneumatic_program_fixture(package.path(), product);
  const auto &binding = fixture.binding->value();
  stage_prepared_activation(artifacts.path(), product);
  deployment::FilesystemCatalogArtifactStore activation_catalog(artifacts.path());
  deployment::FilesystemProgramRepository programs(artifacts.path());
  deployment::FilesystemProgramBindingRepository bindings(artifacts.path());
  ASSERT_TRUE(programs.put_if_absent(fixture.program, *product.bundle));
  ASSERT_TRUE(bindings.put_if_absent(fixture.binding, *product.bundle, *product.model_map, activation_catalog));
  const auto gripper = std::find_if(binding.target_bindings.begin(), binding.target_bindings.end(),
      [](const auto &row) { return row.pneumatic_io.has_value(); });
  ASSERT_NE(gripper, binding.target_bindings.end());
  ASSERT_TRUE(gripper->pneumatic_io);
  const auto &valve = gripper->pneumatic_io->outputs.front();
  const auto &sensor = gripper->pneumatic_io->inputs.front();
  core::ProgramRunExecutionCaptureDTO request{
      core::CellAdmissionClaimGeneration(1U), core::ProgramRunNumber(118U),
      binding.program_revision, binding.program_binding_id,
      binding.retained_bundle_id, binding.graph_revision, {}};
  const auto capture = detail::ResolveSealedProgramCapture(
      request, fixture.program, fixture.binding, *product.bundle);
  ASSERT_TRUE(capture.ok()) << core::ErrorJson(capture.error());
  const auto node = std::find_if(capture.value().table->nodes.begin(), capture.value().table->nodes.end(),
      [](const auto &row) { return row.instance_id.value() == "close_0"; });
  ASSERT_NE(node, capture.value().table->nodes.end());
  const auto target_of = [&](const core::ProgramSignalReferenceDTO &reference) {
    const auto signal = std::find_if(binding.signal_bindings.begin(), binding.signal_bindings.end(),
        [&](const auto &row) { return row.reference == reference; });
    if (signal == binding.signal_bindings.end()) throw std::logic_error("missing pneumatic signal binding");
    return signal->target;
  };
  const auto has_effect = [&](const core::ProgramTargetReferenceDTO &target, std::string_view capability, bool effectful) {
    return std::any_of(node->target_effects.begin(), node->target_effects.end(), [&](const auto &effect) {
      return effect.target == target && effect.capability_id.value() == capability && effect.effectful == effectful;
    });
  };
  EXPECT_TRUE(has_effect(target_of(valve.signal), "io.gpio.set_output", true));
  EXPECT_TRUE(has_effect(target_of(sensor.signal), "io.gpio.wait_for_input", false));
  EXPECT_TRUE(has_effect(target_of(sensor.signal), "io.gpio.get_input", false));
}

// The installed product and activation artifacts deliberately live under
// different roots. Catalog lookups must use the captured activation root.
TEST(RetainedProductConsumerTest, TargetResolutionUsesOnlyExactActivationCatalog) {
  namespace fixture = deployment::test::maintained_activation_fixture_detail;
  ScopedTemporaryRoot installed, valid, missing, mismatch;
  const auto product = deployment::test::MaterializeMaintainedInterruptDeployment(
      installed.path(),
      deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root());
  ASSERT_TRUE(product.model_map);
  const auto &bundle = *product.bundle;
  const auto &map = *product.model_map;
  const core::ControllableComponentId component_id("lite_gripper");
  const core::ProgramTargetReferenceDTO target{component_id, core::CommandTargetId("gripper")};

  auto authored = deployment::parse_strict_json_model_yaml(R"({
    "api_version":"manyforge.program.v5",
    "program_revision":"sha256:0000000000000000000000000000000000000000000000000000000000000000",
    "program_profile":"manyforge-cell-v1",
    "catalog":{"api_version":"manyforge.node_catalog.v4","content_version":"0.0.0"},
    "tree":{"node_id":"gripper.check_status","instance_id":"check",
      "parameters":{"target":{"component_id":"lite_gripper","command_target_id":"gripper"},
                    "expected_state":"idle"},"children":[]}
  })").root();
  auto catalog_selector = *authored.find_object_member("catalog");
  catalog_selector = fixture::With(std::move(catalog_selector), "content_version",
      deployment::CanonicalValue(bundle.value().catalogs.node_environment.content_version));
  authored = fixture::With(std::move(authored), "catalog", std::move(catalog_selector));
  authored = deployment::normalize_program_authoring(authored);
  const auto revision = deployment::detail::compute_content_identity(
      authored, {"program-revision", "manyforge.program.v5", "program_revision"});
  authored = fixture::With(std::move(authored), "program_revision", deployment::CanonicalValue(revision));
  deployment::FilesystemCatalogArtifactStore installed_catalog(installed.path());
  const auto program = deployment::verify_program_binding_contract(
      deployment::canonical_json(authored), bundle, map, installed_catalog);
  const auto binding = deployment::compile_program_binding(*program, bundle, map, installed_catalog);
  ASSERT_NE(binding, nullptr);

  const auto component = std::find_if(
      bundle.value().cell_graph.controllable_components.begin(),
      bundle.value().cell_graph.controllable_components.end(),
      [&](const auto &row) { return row.controllable_component_id == component_id; });
  ASSERT_NE(component, bundle.value().cell_graph.controllable_components.end());
  const core::ComponentTypeCatalogRecordRefDTO *record = nullptr;
  for (const auto &candidate : bundle.value().catalogs.records) {
    const auto *typed = std::get_if<core::ComponentTypeCatalogRecordRefDTO>(&candidate);
    if (typed && typed->record_id == component->component_type_id &&
        typed->record_revision == component->component_type_revision) {
      ASSERT_EQ(record, nullptr);
      record = typed;
    }
  }
  ASSERT_NE(record, nullptr);
  const auto artifact = std::find_if(product.catalog_artifacts.begin(), product.catalog_artifacts.end(),
      [&](const auto &row) { return row.content_addressed_store_key == record->content_addressed_store_key &&
                                    row.content_digest == record->content_digest; });
  ASSERT_NE(artifact, product.catalog_artifacts.end());
  ASSERT_FALSE(artifact->bytes.empty());
  const auto key = record->content_addressed_store_key;
  const auto digest = record->content_digest;
  const auto size = static_cast<std::uint64_t>(artifact->bytes.size());
  const auto package_bytes = installed_catalog.get_verified(key, digest, size);
  ASSERT_TRUE(package_bytes.has_value());
  ASSERT_EQ(*package_bytes, artifact->bytes);

  const auto publish = [&](const std::filesystem::path &root) {
    stage_prepared_activation(root, product);
    deployment::FilesystemCatalogArtifactStore catalog(root);
    deployment::FilesystemProgramRepository programs(root);
    deployment::FilesystemProgramBindingRepository bindings(root);
    ASSERT_TRUE(programs.put_if_absent(program, bundle));
    ASSERT_TRUE(bindings.put_if_absent(binding, bundle, map, catalog));
    ASSERT_EQ(catalog.get_verified(key, digest, size), std::optional(artifact->bytes));
  };
  publish(valid.path());
  publish(missing.path());
  publish(mismatch.path());

  const auto hex = deployment::detail::catalog_artifact_storage_hex(key.value());
  ASSERT_TRUE(hex.has_value());
  const auto path_for = [&](const std::filesystem::path &root) {
    return root / std::string(deployment::detail::kCatalogArtifactNamespaceDirectory) /
           std::string(deployment::detail::kCatalogArtifactDataDirectory) /
           (*hex + std::string(deployment::detail::kCatalogArtifactFileSuffix));
  };
  ASSERT_TRUE(std::filesystem::remove(path_for(missing.path())));
  {
    const auto path = path_for(mismatch.path());
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(file.good());
    file.seekg(-1, std::ios::end);
    char byte = 0;
    file.get(byte);
    ASSERT_TRUE(file.good());
    file.seekp(-1, std::ios::end);
    file.put(static_cast<char>(byte ^ 1));
    file.flush();
    ASSERT_TRUE(file.good());
  }
  const deployment::FilesystemVerifiedCatalogArtifactSource missing_catalog(missing.path());
  const deployment::FilesystemVerifiedCatalogArtifactSource mismatch_catalog(mismatch.path());
  EXPECT_FALSE(missing_catalog.get_verified(key, digest, size));
  // A present payload whose bytes do not match the digest is a typed durable-artifact
  // refusal, not an absent artifact (catalog_artifact_store_internal.hpp).
  EXPECT_THROW(static_cast<void>(mismatch_catalog.get_verified(key, digest, size)),
               deployment::RetainedBundleError);

  // The gripper is a composed physical participant of this retained cell, so
  // the resolver's composition must carry it.
  const auto gripper = make_fixture_runtime_participant(
      bundle, map, component_id, core::CommandTargetId("gripper"), std::nullopt,
      std::nullopt, std::nullopt, core::CapabilityId("tool.gripper.command"));
  const auto resolve = [&](const std::filesystem::path &root) {
    ProductBackedRuntimeParticipantResolver resolver(installed.path(), product.bundle, map,
                                                     {gripper}, {}, root);
    return resolver.ResolveOperationTarget(binding->program_binding_id(), target);
  };
  const auto accepted = resolve(valid.path());
  ASSERT_TRUE(accepted.ok()) << core::ErrorJson(accepted.error());
  EXPECT_EQ(accepted.value().target, target);
  for (const auto *root : {&missing, &mismatch}) {
    const auto rejected = resolve(root->path());
    ASSERT_FALSE(rejected.ok());
    EXPECT_EQ(rejected.error().code, "execution_operation_target_unavailable");
  }
}

// A frame's component is always its owner. On the maintained
// lite6 + lite_gripper product the real planner's inventory holds the
// gripper's TCP once, gripper-stamped; a Program move at that TCP resolves
// with the gripper as its endpoint owner (which stamps the Kernel request,
// test_resource_addressed_execution_kernel); the real RoboPlan worker plans
// it; the arm-stamped spelling and a frame outside the inventory are refused
// before transport.
TEST(RetainedProductConsumerTest, ToolTcpMoveIsOwnerStampedThroughTheRealPlanner) {
  namespace fixture = deployment::test::maintained_activation_fixture_detail;
  ScopedTemporaryRoot package, artifacts, stages;
  const auto product = deployment::test::MaterializeMaintainedInterruptDeployment(
      package.path(),
      deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root());
  ASSERT_TRUE(product.model_map);
  const auto &bundle = *product.bundle;
  const auto &model_map = *product.model_map;
  const core::ControllableComponentId arm_id("lite6_robot");
  const core::ControllableComponentId tool_id("lite_gripper");

  // An actual Program over the maintained components: the arm moves to the
  // mounted gripper's TCP entry. A mounted tool's TCP is not a frame of the
  // arm's target, so the entry is named under the gripper's own target; that
  // authored reference gives the gripper target the frame association the
  // resolver reads. The operation below stamps the same entry at run time.
  auto authored = deployment::parse_strict_json_model_yaml(R"({
    "api_version":"manyforge.program.v5",
    "program_revision":"sha256:0000000000000000000000000000000000000000000000000000000000000000",
    "program_profile":"manyforge-cell-v1",
    "catalog":{"api_version":"manyforge.node_catalog.v4","content_version":"0.0.0"},
    "tree":{"node_id":"sequence","instance_id":"root","parameters":{},"children":[
      {"node_id":"motion.move_to_joint_target","instance_id":"move",
      "parameters":{"target":{"component_id":"lite6_robot","command_target_id":"arm"},
        "base_frame":{"component_id":"lite6_robot","frame_id":"base"},
        "tcp_endpoint":{"kind":"entry",
          "target":{"component_id":"lite_gripper","command_target_id":"gripper"},
          "frame":{"component_id":"lite_gripper","frame_id":"tcp"}},
        "goal":[{"joint_name":"joint1","position_rad":0.0}]},"children":[]},
      {"node_id":"gripper.check_status","instance_id":"status",
       "parameters":{"target":{"component_id":"lite_gripper","command_target_id":"gripper"},
                     "expected_state":"idle"},"children":[]}]}
  })").root();
  auto catalog = *authored.find_object_member("catalog");
  catalog = fixture::With(std::move(catalog), "content_version",
      deployment::CanonicalValue(bundle.value().catalogs.node_environment.content_version));
  authored = fixture::With(std::move(authored), "catalog", std::move(catalog));
  authored = deployment::normalize_program_authoring(authored);
  const auto revision = deployment::detail::compute_content_identity(
      authored, {"program-revision", "manyforge.program.v5", "program_revision"});
  authored = fixture::With(std::move(authored), "program_revision", deployment::CanonicalValue(revision));
  deployment::FilesystemCatalogArtifactStore catalogs(package.path());
  const auto program = deployment::verify_program_binding_contract(
      deployment::canonical_json(authored), bundle, model_map, catalogs);
  const auto compiled = deployment::compile_program_binding(*program, bundle, model_map, catalogs);
  ASSERT_NE(compiled, nullptr);
  stage_prepared_activation(artifacts.path(), product);
  deployment::FilesystemCatalogArtifactStore activation_catalog(artifacts.path());
  deployment::FilesystemProgramRepository programs(artifacts.path());
  deployment::FilesystemProgramBindingRepository bindings(artifacts.path());
  ASSERT_TRUE(programs.put_if_absent(program, bundle));
  ASSERT_TRUE(bindings.put_if_absent(compiled, bundle, model_map, activation_catalog));

  const auto physical = make_fixture_runtime_participant(
      bundle, model_map, arm_id, core::CommandTargetId("arm"), std::nullopt, std::nullopt,
      std::nullopt, core::CapabilityId("execution.trajectory.execute"));
  ProductBackedRuntimeParticipantResolver resolver(package.path(), product.bundle, model_map,
                                                   {physical}, {}, artifacts.path());
  // The next publication's composition: a resolver of its own, which has
  // verified nothing yet (made while the files are there).
  ProductBackedRuntimeParticipantResolver next_publication(
      package.path(), product.bundle, model_map, {physical}, {}, artifacts.path());
  const auto scene = make_projection_runtime_shadow_snapshot(bundle.value().cell_graph.cell_id);
  auto operation =
      make_motion_operation(physical, scene.shared()->revision);
  operation.program_revision = compiled->value().program_revision;
  operation.program_binding_id = compiled->value().program_binding_id;
  auto &participant = operation.participants.front();
  participant.target = {arm_id, core::CommandTargetId("arm")};
  // The mounted gripper's TCP is keyed by the gripper's own target: an arm
  // target's frames never include a mounted tool's TCP (the resolver refuses
  // that as active_tcp_unknown), while the arm's TCP list carries this row.
  std::get<core::MotionParticipantIntentDTO>(participant.payload).tcp_endpoint =
      core::TcpEntryReferenceDTO{{tool_id, core::CommandTargetId("gripper")},
                                 {tool_id, core::FrameRoleId("tcp")}};
  const auto resolved = resolver.ResolveExecutionParticipant(operation, 0U);
  ASSERT_TRUE(resolved.ok()) << core::ErrorJson(resolved.error());
  const auto &selected = resolved.value().binding.value();
  EXPECT_EQ(selected.controllable_component_id, arm_id);
  ASSERT_TRUE(selected.motion_endpoint);
  EXPECT_EQ(resolved.value().motion_endpoint_owner, std::optional(tool_id));
  // DX3675: the active frame belongs to the holder, but its selected target
  // is the arm. The holder request must fail before frame membership.
  const auto &motion_endpoint = *selected.motion_endpoint;
  const core::TcpEntryReferenceDTO selected_tcp{{arm_id, core::CommandTargetId("arm")},
                                                motion_endpoint.frame.reference};
  const RobotTcp active_row{selected_tcp, motion_endpoint.frame,
                            motion_endpoint.contact_body_role_ids, true, false};
  const ActiveTcp active({active_row}, {{selected_tcp, motion_endpoint.contact_body_role_ids}});
  const auto wrong_holder = resolver.ResolveAttachActiveTcp(
      compiled->program_binding_id(), {tool_id, core::CommandTargetId("gripper")},
      [&](const auto &robot) -> std::optional<ActiveTcp> {
        return robot == arm_id ? std::optional(active) : std::nullopt;
      });
  ASSERT_FALSE(wrong_holder.ok());
  EXPECT_EQ(wrong_holder.error().code, "attach_active_tcp_not_holder");
  // OD-372: on the arm holder the same Active TCP (the mounted gripper's TCP,
  // placed by the arm's kinematics) is accepted as the gripper's frame.
  const auto arm_holder = resolver.ResolveAttachActiveTcp(
      compiled->program_binding_id(), {arm_id, core::CommandTargetId("arm")},
      [&](const auto &robot) -> std::optional<ActiveTcp> {
        return robot == arm_id ? std::optional(active) : std::nullopt;
      });
  ASSERT_TRUE(arm_holder.ok()) << core::ErrorJson(arm_holder.error());
  EXPECT_EQ(arm_holder.value(), motion_endpoint.frame.reference);
  EXPECT_EQ(arm_holder.value().component_id, tool_id);
  // OD-234: a holder of the held run's Binding resolves from that run's
  // capture; without a held run this composition answers from the Binding it
  // verified (OD-640: verified once per publication).
  const auto capture = resolver.ResolveProgramCapture(
      {core::CellAdmissionClaimGeneration(1U), core::ProgramRunNumber(1U),
       compiled->value().program_revision, compiled->program_binding_id(),
       compiled->value().retained_bundle_id, compiled->value().graph_revision, {}});
  ASSERT_TRUE(capture.ok()) << core::ErrorJson(capture.error());
  const auto &held_run = capture.value().resolution_context;
  ASSERT_TRUE(held_run);
  const auto attach = [&](const core::ProgramRunResolutionContext &context) {
    return resolver.ResolveAttachActiveTcp(
        compiled->program_binding_id(), {arm_id, core::CommandTargetId("arm")},
        [&](const auto &robot) -> std::optional<ActiveTcp> {
          return robot == arm_id ? std::optional(active) : std::nullopt;
        },
        context);
  };
  for (const auto *label : {"sources", "held_run"}) {
    double ms[3];
    for (auto &sample : ms) {
      const auto begun = std::chrono::steady_clock::now();
      const auto result = attach(std::string_view(label) == "held_run"
                                     ? held_run : core::ProgramRunResolutionContext{});
      sample = std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - begun).count();
      ASSERT_TRUE(result.ok()) << core::ErrorJson(result.error());
      EXPECT_EQ(result.value(), motion_endpoint.frame.reference);
    }
    std::cout << "{\"resolve_attach_active_tcp\":\"" << label << "\",\"ms\":[" << ms[0]
              << "," << ms[1] << "," << ms[2] << "]}" << std::endl;
  }
  const auto bindings_dir = artifacts.path() / "program-bindings";
  std::filesystem::rename(bindings_dir, artifacts.path() / "program-bindings.hidden");
  const auto verified = attach({});
  const auto held = attach(held_run);
  // The next publication's composition verifies the Binding again and finds
  // no files.
  const auto absent = next_publication.ResolveAttachActiveTcp(
      compiled->program_binding_id(), {arm_id, core::CommandTargetId("arm")},
      [&](const auto &robot) -> std::optional<ActiveTcp> {
        return robot == arm_id ? std::optional(active) : std::nullopt;
      });
  std::filesystem::rename(artifacts.path() / "program-bindings.hidden", bindings_dir);
  ASSERT_TRUE(verified.ok()) << core::ErrorJson(verified.error());
  EXPECT_EQ(verified.value(), motion_endpoint.frame.reference);
  ASSERT_FALSE(absent.ok());
  EXPECT_EQ(absent.error().code, "attach_holder_unavailable");
  ASSERT_TRUE(held.ok()) << core::ErrorJson(held.error());
  EXPECT_EQ(held.value(), motion_endpoint.frame.reference);
  const auto &endpoint = selected.motion_endpoint->frame;
  // The Kernel's TCP stamp: the endpoint frame under its owner.
  const core::ResolvedFrameDTO tool_tcp = core::ResolvedComponentModelFrameDTO{
      tool_id, endpoint.model_instance_id, endpoint.reference.frame_id, endpoint.compiled_frame_name,
      endpoint.model_revision};

  // The owner-issued inventory: every frame stamped with its owner, the
  // gripper's TCP exactly once.
  const auto frames = retained_motion_planner_frames(physical, &model_map);
  EXPECT_EQ(std::count(frames.begin(), frames.end(), tool_tcp), 1);
  for (const auto &frame : frames) {
    const auto *row = std::get_if<core::ResolvedComponentModelFrameDTO>(&frame);
    ASSERT_NE(row, nullptr);
    const auto *owner = model_map.kinematic_index().owner_of(row->model_instance_id);
    ASSERT_NE(owner, nullptr);
    EXPECT_EQ(row->controllable_component_id, *owner);
  }
  const auto base = std::find_if(frames.begin(), frames.end(), [&](const auto &frame) {
    const auto *row = std::get_if<core::ResolvedComponentModelFrameDTO>(&frame);
    return row != nullptr && row->controllable_component_id == arm_id &&
           row->frame_role_id == core::FrameRoleId("base");
  });
  ASSERT_NE(base, frames.end());

  // The real planner accepts the inventory and plans the tool-TCP move.
  auto candidate = make_candidate_binding(physical);
  candidate.permitted_frames = frames;
  const auto &products = bundle.value().compiled_products;
  const auto retained = load_lite6_planning_model(
      package.path(), deployment::RetainedPlanningModelQuery{
                          bundle.retained_bundle_id(), products.planning_collision_model.product_id});
  auto stage = RetainedPlanningModelStage::create_verified(retained, stages.path());
  ProcessContainedCandidateClientConfig candidate_config;
  candidate_config.worker_executable = MANYFORGE_ROBOPLAN_CANDIDATE_WORKER_PATH;
  std::unique_ptr<RoboPlanPlannerBackend> planner;
  ASSERT_NO_THROW(planner = std::make_unique<RoboPlanPlannerBackend>(
                      core::testing::make_test_projection_binding(), candidate,
                      std::make_unique<ProcessContainedRoboPlanCandidateClient>(
                          RoboPlanWorkerModelDTO{"b7_owner_stamped_worker",
                                                 stage.loader_urdf_path(),
                                                 stage.srdf_path(),
                                                 stage.package_paths(),
                                                 retained_joint_limit_rows(retained),
                                                 {},
                                                 {}},
                          candidate, RoboPlanCandidateComputerConfig{.rng_seed = 7U},
                          std::move(candidate_config))));
  const auto request = [&](const core::ResolvedFrameDTO &tcp_frame) {
    const auto &joints = candidate.compiled_joint_names;
    std::vector<double> start(joints.size(), 0.0);
    start.at(2) = 1.57;
    auto goal = start;
    goal.front() += 0.05;
    auto value = core::testing::make_test_plan_request(
        "move:b7-tool-tcp",
        core::ResolvedMotionSpecDTO{core::ResolvedJointGoalDTO{candidate.resources, joints, goal}},
        joints, start);
    value.controllable_component_id = candidate.controllable_component_id;
    value.command_target_id = candidate.command_target_id;
    value.model_bindings = {{candidate.model_instance_id, candidate.model_revision}};
    value.model_group_binding.model_instance_id = candidate.model_instance_id;
    value.model_group_binding.model_revision = candidate.model_revision;
    value.model_group_binding.compiled_group_name = candidate.compiled_group_name;
    value.resources = candidate.resources;
    value.start_state.controllable_component_id = candidate.controllable_component_id;
    value.start_state.command_target_id = candidate.command_target_id;
    value.start_state.resources = candidate.resources;
    value.base_frame = *base;
    value.tcp_frame = tcp_frame;
    return value;
  };
  const auto planned = planner->plan(request(tool_tcp), {});
  ASSERT_TRUE(planned.trajectory) << (planned.error ? core::ErrorJson(*planned.error) : "");
  EXPECT_FALSE(planned.trajectory->waypoints.empty());

  // The moving arm's spelling of the gripper's TCP, and a frame outside the
  // inventory, are refused before transport.
  const core::ResolvedFrameDTO arm_spelled = core::ResolvedComponentModelFrameDTO{
      arm_id, endpoint.model_instance_id, endpoint.reference.frame_id, endpoint.compiled_frame_name,
      endpoint.model_revision};
  const core::ResolvedFrameDTO outside = core::ResolvedComponentModelFrameDTO{
      tool_id, endpoint.model_instance_id, core::FrameRoleId("b7_not_in_inventory"),
      endpoint.compiled_frame_name, endpoint.model_revision};
  for (const auto &frame : {arm_spelled, outside}) {
    const auto refused = planner->plan(request(frame), {});
    EXPECT_FALSE(refused.trajectory);
    ASSERT_TRUE(refused.error.has_value());
    EXPECT_TRUE(core::HasReason(
        *refused.error,
        core::ErrorReason::native_planner_participant_binding_mismatch));
  }
}

// OD-234 (1): the run's Program and Program Binding are read and verified once,
// at its capture, and the run's operations resolve from that copy. With the
// files gone from disk the run still resolves, anything else reads the disk,
// the copy goes with the capture, and the next run's capture notices.
TEST(RetainedProductConsumerTest, HeldRunResolvesFromTheProgramVerifiedAtCapture) {
  namespace fixture = deployment::test::maintained_activation_fixture_detail;
  ScopedTemporaryRoot package, artifacts;
  const auto product = deployment::test::MaterializeMaintainedInterruptDeployment(
      package.path(),
      deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root());
  ASSERT_TRUE(product.model_map);
  const auto &bundle = *product.bundle;
  const auto &model_map = *product.model_map;
  const core::ControllableComponentId arm_id("lite6_robot");
  const core::ControllableComponentId tool_id("lite_gripper");
  auto authored = deployment::parse_strict_json_model_yaml(R"({
    "api_version":"manyforge.program.v5",
    "program_revision":"sha256:0000000000000000000000000000000000000000000000000000000000000000",
    "program_profile":"manyforge-cell-v1",
    "catalog":{"api_version":"manyforge.node_catalog.v4","content_version":"0.0.0"},
    "tree":{"node_id":"sequence","instance_id":"root","parameters":{},"children":[
      {"node_id":"motion.move_to_joint_target","instance_id":"move",
      "parameters":{"target":{"component_id":"lite6_robot","command_target_id":"arm"},
        "base_frame":{"component_id":"lite6_robot","frame_id":"base"},
        "tcp_endpoint":{"kind":"entry",
          "target":{"component_id":"lite_gripper","command_target_id":"gripper"},
          "frame":{"component_id":"lite_gripper","frame_id":"tcp"}},
        "goal":[{"joint_name":"joint1","position_rad":0.0}]},"children":[]},
      {"node_id":"gripper.check_status","instance_id":"status",
       "parameters":{"target":{"component_id":"lite_gripper","command_target_id":"gripper"},
                     "expected_state":"idle"},"children":[]}]}
  })").root();
  auto catalog = *authored.find_object_member("catalog");
  catalog = fixture::With(std::move(catalog), "content_version",
      deployment::CanonicalValue(bundle.value().catalogs.node_environment.content_version));
  authored = fixture::With(std::move(authored), "catalog", std::move(catalog));
  authored = deployment::normalize_program_authoring(authored);
  const auto revision = deployment::detail::compute_content_identity(
      authored, {"program-revision", "manyforge.program.v5", "program_revision"});
  authored = fixture::With(std::move(authored), "program_revision", deployment::CanonicalValue(revision));
  deployment::FilesystemCatalogArtifactStore catalogs(package.path());
  const auto program = deployment::verify_program_binding_contract(
      deployment::canonical_json(authored), bundle, model_map, catalogs);
  const auto compiled = deployment::compile_program_binding(*program, bundle, model_map, catalogs);
  ASSERT_NE(compiled, nullptr);
  stage_prepared_activation(artifacts.path(), product);
  {
    deployment::FilesystemCatalogArtifactStore activation_catalog(artifacts.path());
    deployment::FilesystemProgramRepository programs(artifacts.path());
    deployment::FilesystemProgramBindingRepository bindings(artifacts.path());
    ASSERT_TRUE(programs.put_if_absent(program, bundle));
    ASSERT_TRUE(bindings.put_if_absent(compiled, bundle, model_map, activation_catalog));
  }
  // The published Program and Binding leave the disk, and come back unchanged.
  const auto aside = std::filesystem::path(artifacts.path().string() + ".aside");
  const auto hide_published = [&] { std::filesystem::rename(artifacts.path(), aside); };
  const auto restore_published = [&] { std::filesystem::rename(aside, artifacts.path()); };

  const auto physical = make_fixture_runtime_participant(
      bundle, model_map, arm_id, core::CommandTargetId("arm"), std::nullopt, std::nullopt,
      std::nullopt, core::CapabilityId("execution.trajectory.execute"));
  ProductBackedRuntimeParticipantResolver resolver(package.path(), product.bundle, model_map,
                                                   {physical}, {}, artifacts.path());
  // The next publication's composition: a resolver of its own, which has
  // verified nothing yet (made while the files are there).
  ProductBackedRuntimeParticipantResolver next_publication(
      package.path(), product.bundle, model_map, {physical}, {}, artifacts.path());
  const auto &value = compiled->value();
  const core::ProgramRunExecutionCaptureDTO request{
      core::CellAdmissionClaimGeneration(1U), core::ProgramRunNumber(9131U),
      value.program_revision, value.program_binding_id,
      value.retained_bundle_id, value.graph_revision, {}};
  const auto scene = make_projection_runtime_shadow_snapshot(bundle.value().cell_graph.cell_id);
  auto operation = make_motion_operation(physical, scene.shared()->revision);
  operation.program_revision = value.program_revision;
  operation.program_binding_id = value.program_binding_id;
  operation.program_run_id = request.program_run_id;
  auto &participant = operation.participants.front();
  participant.target = {arm_id, core::CommandTargetId("arm")};
  std::get<core::MotionParticipantIntentDTO>(participant.payload).tcp_endpoint =
      core::TcpEntryReferenceDTO{{tool_id, core::CommandTargetId("gripper")},
                                 {tool_id, core::FrameRoleId("tcp")}};
  const auto read_from_disk = resolver.ResolveExecutionParticipant(operation, 0U);
  ASSERT_TRUE(read_from_disk.ok()) << core::ErrorJson(read_from_disk.error());

  // The capture carries the copy as its resolution context; the Kernel keeps
  // the capture for the run and hands the context back for the run's work.
  std::optional<core::ProgramRunExecutionCaptureDTO> held;
  {
    auto captured = resolver.ResolveProgramCapture(request);
    ASSERT_TRUE(captured.ok()) << core::ErrorJson(captured.error());
    held = std::move(captured.value());
  }
  ASSERT_TRUE(held->binding);
  ASSERT_TRUE(held->resolution_context);
  const std::weak_ptr<const core::ProgramBindingDTO> binding_lifetime = held->binding;
  const std::weak_ptr<const void> context_lifetime = held->resolution_context;
  const core::ProgramTargetReferenceDTO arm_target{arm_id, core::CommandTargetId("arm")};
  hide_published();

  // The run's work no longer touches the sources: with the files gone its
  // operations resolve exactly as before, also through a recomposed resolver,
  // and so does its operation query.
  const auto &context = held->resolution_context;
  const auto from_copy = resolver.ResolveExecutionParticipant(operation, 0U, context);
  ASSERT_TRUE(from_copy.ok()) << core::ErrorJson(from_copy.error());
  EXPECT_EQ(from_copy.value().binding.value(), read_from_disk.value().binding.value());
  EXPECT_EQ(from_copy.value().motion_endpoint_owner, read_from_disk.value().motion_endpoint_owner);
  const auto recomposed = resolver.WithComposedParticipants({physical});
  const auto recomposed_copy = recomposed->ResolveExecutionParticipant(operation, 0U, context);
  ASSERT_TRUE(recomposed_copy.ok()) << core::ErrorJson(recomposed_copy.error());
  EXPECT_EQ(recomposed_copy.value().binding.value(), read_from_disk.value().binding.value());
  const auto queried =
      resolver.ResolveOperationTarget(value.program_binding_id, arm_target, context);
  ASSERT_TRUE(queried.ok()) << core::ErrorJson(queried.error());
  EXPECT_EQ(queried.value().target, arm_target);

  // Without a context, this composition answers from the Binding and Program
  // it verified (OD-640: verified once per publication); the next
  // publication's composition verifies them again and finds no files.
  const auto held_by_resolver = resolver.ResolveExecutionParticipant(operation, 0U);
  ASSERT_TRUE(held_by_resolver.ok()) << core::ErrorJson(held_by_resolver.error());
  EXPECT_EQ(held_by_resolver.value().binding.value(), read_from_disk.value().binding.value());
  EXPECT_TRUE(resolver.ResolveOperationTarget(value.program_binding_id, arm_target).ok());
  EXPECT_FALSE(next_publication.ResolveExecutionParticipant(operation, 0U).ok());
  EXPECT_FALSE(
      next_publication.ResolveOperationTarget(value.program_binding_id, arm_target).ok());
  // A context that is not exactly the request's Binding and Program takes
  // the full path; other identities than the verified ones find no files.
  auto other_binding = operation;
  other_binding.program_binding_id = core::ProgramBindingId("held.run.other.binding");
  auto other_revision = operation;
  other_revision.program_revision = core::ProgramRevision(std::string(kZeroDigest));
  for (const auto *mismatch : {&other_binding, &other_revision})
    EXPECT_FALSE(resolver.ResolveExecutionParticipant(*mismatch, 0U, context).ok());
  EXPECT_FALSE(resolver
                   .ResolveOperationTarget(core::ProgramBindingId("held.run.other.binding"),
                                           arm_target, context)
                   .ok());

  // Run end: the Kernel drops the capture and the run's copy goes with it;
  // the Binding stays as this composition's verified one (OD-640).
  held.reset();
  EXPECT_FALSE(binding_lifetime.expired());
  EXPECT_TRUE(context_lifetime.expired());

  // The next run of this composition is captured from what it verified;
  // the next publication's composition notices the change on disk.
  auto next = request;
  next.claim_generation = core::CellAdmissionClaimGeneration(2U);
  next.program_run_id = core::ProgramRunNumber(9132U);
  EXPECT_TRUE(resolver.ResolveProgramCapture(next).ok());
  EXPECT_FALSE(next_publication.ResolveProgramCapture(next).ok());
  restore_published();
  const auto second = next_publication.ResolveProgramCapture(next);
  ASSERT_TRUE(second.ok()) << core::ErrorJson(second.error());
  ASSERT_TRUE(second.value().resolution_context);
  hide_published();
  auto next_operation = operation;
  next_operation.program_run_id = next.program_run_id;
  EXPECT_TRUE(next_publication
                  .ResolveExecutionParticipant(next_operation, 0U,
                                               second.value().resolution_context)
                  .ok());
  restore_published();
}
#endif

TEST(RetainedProductConsumerTest,
     SealedCaptureAndResolverShareIdentityAndInjectionRefusals) {
  Fixture fixture;
  ProductBackedRuntimeParticipantResolver resolver(
      fixture.package.path(), fixture.bundle, *fixture.map, {}, {},
      fixture.artifacts.path());
  const auto &value = fixture.authored_binding->value();
  const core::ProgramRunExecutionCaptureDTO request{
      core::CellAdmissionClaimGeneration(1U),
      core::ProgramRunNumber(110U),
      value.program_revision,
      value.program_binding_id,
      value.retained_bundle_id,
      value.graph_revision,
      {}};
  const auto direct = detail::ResolveSealedProgramCapture(
      request, fixture.program, fixture.authored_binding, *fixture.bundle);
  const auto delegated = resolver.ResolveProgramCapture(request);
  ASSERT_TRUE(direct.ok()) << core::ErrorJson(direct.error());
  ASSERT_TRUE(delegated.ok()) << core::ErrorJson(delegated.error());
  EXPECT_EQ(*direct.value().table, *delegated.value().table);
  EXPECT_EQ(*direct.value().binding, *delegated.value().binding);
  EXPECT_EQ(*direct.value().blackboard_key_declarations,
            *delegated.value().blackboard_key_declarations);
  EXPECT_EQ(direct.value().io_conditions->program_node_conditions.size(),
            delegated.value().io_conditions->program_node_conditions.size());
  EXPECT_EQ(
      direct.value().io_conditions->referenced_program_blackboard_keys,
      delegated.value().io_conditions->referenced_program_blackboard_keys);
  std::vector<core::ProgramRunExecutionCaptureDTO> injected(5U, request);
  injected[0].table = direct.value().table;
  injected[1].binding = direct.value().binding;
  injected[2].blackboard_key_declarations =
      direct.value().blackboard_key_declarations;
  injected[3].io_conditions = direct.value().io_conditions;
  // OD-234: the resolution context, too, comes only from the sealed pair.
  ASSERT_TRUE(direct.value().resolution_context);
  injected[4].resolution_context = direct.value().resolution_context;
  for (const auto &candidate : injected) {
    const auto pure = detail::ResolveSealedProgramCapture(
        candidate, fixture.program, fixture.authored_binding, *fixture.bundle);
    const auto loaded = resolver.ResolveProgramCapture(candidate);
    ASSERT_FALSE(pure.ok());
    ASSERT_FALSE(loaded.ok());
    EXPECT_EQ(pure.error().code, loaded.error().code);
    EXPECT_EQ(core::ErrorJson(pure.error()), core::ErrorJson(loaded.error()));
    EXPECT_EQ(pure.error().details, loaded.error().details);
    EXPECT_TRUE(core::HasReason(pure.error(), core::ErrorReason::program_capture_product_mismatch));
  }
  auto foreign = request;
  foreign.graph_revision = core::GraphRevision("foreign.graph");
  const auto bad_product = detail::ResolveSealedProgramCapture(
      foreign, fixture.program, fixture.authored_binding, *fixture.bundle);
  ASSERT_FALSE(bad_product.ok());
  EXPECT_TRUE(core::HasReason(bad_product.error(), core::ErrorReason::program_capture_product_mismatch));
  auto wrong_binding = request;
  wrong_binding.program_binding_id = core::ProgramBindingId("foreign.binding");
  const auto bad_binding = detail::ResolveSealedProgramCapture(
      wrong_binding, fixture.program, fixture.authored_binding,
      *fixture.bundle);
  ASSERT_FALSE(bad_binding.ok());
  EXPECT_TRUE(core::HasReason(bad_binding.error(), core::ErrorReason::program_capture_binding_unavailable));
  const auto missing_binding = detail::ResolveSealedProgramCapture(
      request, fixture.program, nullptr, *fixture.bundle);
  ASSERT_FALSE(missing_binding.ok());
  EXPECT_TRUE(core::HasReason(missing_binding.error(), core::ErrorReason::program_capture_binding_unavailable));
  const auto missing_program = detail::ResolveSealedProgramCapture(
      request, nullptr, fixture.authored_binding, *fixture.bundle);
  ASSERT_FALSE(missing_program.ok());
  EXPECT_TRUE(core::HasReason(missing_program.error(), core::ErrorReason::program_capture_source_unavailable));
}

} // namespace io_resolver_tests

// OD-625: the host gives every cell with standalone component views a
// product-backed resolver. A cell of lane-free components alone has no
// control domain and no physical participant: like an I/O-only cell it is a
// cell without a robot controller, so the resolver accepts it, and composing
// its (empty) participant set keeps it.
TEST(RetainedProductCrossConsumer, LaneFreeCellHasAResolverWithoutPhysicalParticipants) {
  ScopedTemporaryRoot temporary;
  const auto product = deployment::test::MaterializeLaneFreeDataExchangeCell();
  ASSERT_TRUE(product.bundle);
  ASSERT_TRUE(product.model_map);
  ASSERT_TRUE(product.bundle->value().cell_graph.control_domains.empty());
  std::shared_ptr<ProductBackedRuntimeParticipantResolver> resolver;
  ASSERT_NO_THROW(resolver = std::make_shared<ProductBackedRuntimeParticipantResolver>(
                      temporary.path(), product.bundle, *product.model_map,
                      std::vector<core::RuntimeParticipantBinding>{},
                      std::vector<core::ProgramBindingId>{}));
  EXPECT_NO_THROW((void)resolver->WithComposedParticipants({}));
}

} // namespace
} // namespace manyforge::roboplan_backend
