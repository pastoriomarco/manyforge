#include <manyforge_deployment/perception_component.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <tuple>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

namespace manyforge::deployment {
namespace {

const CanonicalValue &setting(const CanonicalValue &value, std::string_view name) {
  const auto *found = value.find_object_member(name);
  if (found == nullptr)
    throw core::ProblemError("perception.runtime_configuration." + std::string(name),
                             core::ProblemKind::missing);
  return *found;
}

/// Calls `visit(sensor, settings)` for every perception component of
/// `bundle`, read from its compiled `sensors` row (the normalized
/// configuration is the row's settings, spec 430 §3.2).
template <typename Visit>
void ForEachPerceptionComponent(const RetainedBundle &bundle, Visit visit) {
  namespace runtime = ros2_control_execution_runtime_contract;
  const auto &graph = bundle.value().cell_graph;
  const auto is_perception = [](const auto &component) {
    return component.component_type_id.value().starts_with(kPerceptionComponentTypePrefix);
  };
  if (std::ranges::none_of(graph.controllable_components, is_perception))
    return;
  for (const auto &unit : graph.runtime_units) {
    if (unit.runtime_profile_id.value() != runtime::kRuntimeProfileId) continue;
    for (const auto &sensor :
         runtime::require_configuration(bundle, unit.runtime_unit_id).sensors) {
      const auto component = std::find_if(
          graph.controllable_components.begin(), graph.controllable_components.end(),
          [&](const auto &row) {
            return row.controllable_component_id == sensor.controllable_component_id;
          });
      if (component == graph.controllable_components.end() ||
          !is_perception(*component))
        continue;
      const auto parsed = parse_strict_json_model_yaml(sensor.settings);
      visit(sensor, parsed.root());
    }
  }
}

/// A fixed-length number vector (its length is fixed by the closed schema).
template <std::size_t N>
std::array<double, N> Numbers(const CanonicalValue &value) {
  const auto &items = value.as_array();
  std::array<double, N> result{};
  for (std::size_t index = 0; index != N; ++index) result[index] = items[index].as_number();
  return result;
}

core::QuaternionDTO Quaternion(const CanonicalValue &value) {
  const auto xyzw = Numbers<4>(value);
  return {xyzw[0], xyzw[1], xyzw[2], xyzw[3]};
}

bool CameraPlacementChanged(const core::CellGraphDTO &predecessor,
                            const core::CellGraphDTO &candidate,
                            const core::ControllableComponentId &camera) {
  const auto find_component = [](const core::CellGraphDTO &graph,
                                 const core::ControllableComponentId &id) {
    return std::ranges::find(graph.controllable_components, id,
                            &core::ControllableComponentDTO::controllable_component_id);
  };
  const auto find_mount = [](const core::CellGraphDTO &graph,
                             const core::ControllableComponentId &id) {
    return std::ranges::find_if(graph.component_attachments, [&](const auto &edge) {
      return edge.child.controllable_component_id == id;
    });
  };
  // Both graphs are qualified attachment forests. An unchanged edge leads to
  // the same parent in both, up to the cell root.
  auto component = camera;
  for (;;) {
    const auto before = find_component(predecessor, component);
    const auto after = find_component(candidate, component);
    if (before == predecessor.controllable_components.end() ||
        after == candidate.controllable_components.end()) {
      throw core::ProblemError("perception.camera.component_id",
                               core::ProblemKind::unknown_reference);
    }
    if (before->root_pose_in_cell != after->root_pose_in_cell) return true;
    const auto before_mount = find_mount(predecessor, component);
    const auto after_mount = find_mount(candidate, component);
    const bool mounted_before = before_mount != predecessor.component_attachments.end();
    const bool mounted_after = after_mount != candidate.component_attachments.end();
    if (mounted_before != mounted_after) return true;
    if (!mounted_before) return false;
    if (before_mount->parent != after_mount->parent ||
        before_mount->child != after_mount->child ||
        before_mount->child_interface_pose_in_parent_interface !=
            after_mount->child_interface_pose_in_parent_interface)
      return true;
    component = before_mount->parent.controllable_component_id;
  }
}

} // namespace

std::vector<PerceptionSceneConfiguration>
PerceptionSceneConfigurations(const RetainedBundle &bundle) {
  std::vector<PerceptionSceneConfiguration> result;
  ForEachPerceptionComponent(bundle, [&](const auto &sensor, const CanonicalValue &settings) {
    const auto &id = sensor.controllable_component_id;
    std::vector<std::string> uris;
    for (const auto &mesh : setting(setting(settings, "workpiece_model"), "meshes").as_array())
      uris.push_back(setting(mesh, "mesh_resource_uri").as_string());
    result.push_back(
        {id, static_cast<std::uint32_t>(setting(settings, "max_instances").as_number()),
         std::move(uris)});
  });
  std::sort(result.begin(), result.end(), [](const auto &left, const auto &right) {
    return left.controllable_component_id < right.controllable_component_id;
  });
  return result;
}

std::vector<core::ControllableComponentId>
perception_observed_set_invalidations(const RetainedBundle &predecessor,
                                      const RetainedBundle &candidate,
                                      const ApplyComponentDeltaDTO &delta) {
  std::vector<core::ControllableComponentId> invalidated;
  ForEachPerceptionComponent(predecessor, [&](const auto &sensor, const CanonicalValue &settings) {
    const auto &id = sensor.controllable_component_id;
    const auto change = std::ranges::lower_bound(
        delta.components, id, {}, &ApplyComponentChangeDTO::controllable_component_id);
    if (change == delta.components.end() || change->controllable_component_id != id) {
      throw core::ProblemError("apply.component_delta", core::ProblemKind::missing);
    }
    if (change->disposition == ApplyComponentDisposition::kRemove) return;
    if (change->disposition == ApplyComponentDisposition::kReplace ||
        CameraPlacementChanged(
            predecessor.value().cell_graph, candidate.value().cell_graph,
            core::ControllableComponentId(
                setting(setting(settings, "camera"), "component_id").as_string()))) {
      invalidated.push_back(id);
    }
  });
  std::sort(invalidated.begin(), invalidated.end());
  return invalidated;
}

std::vector<core::PerceptionGraspModelDTO>
PerceptionGraspModels(const RetainedBundle &bundle) {
  std::vector<core::PerceptionGraspModelDTO> result;
  ForEachPerceptionComponent(bundle, [&](const auto &sensor, const CanonicalValue &settings) {
    const auto &id = sensor.controllable_component_id;
    const auto &meshes = setting(setting(settings, "workpiece_model"), "meshes").as_array();
    for (std::size_t mesh_index = 0; mesh_index != meshes.size(); ++mesh_index) {
      const auto &mesh = meshes[mesh_index];
      const auto *grasp_set = mesh.find_object_member("grasp_set");
      if (grasp_set == nullptr) continue;
      core::PartGraspModelDTO grasps;
      for (const auto &grasp : grasp_set->as_array()) {
        const auto &pose = setting(grasp, "tcp_pose_in_part");
        const auto position = Numbers<3>(setting(pose, "position_m"));
        grasps.grasps.push_back({{{position[0], position[1], position[2]},
                                  Quaternion(setting(pose, "orientation_xyzw"))},
                                 Numbers<3>(setting(grasp, "approach_direction"))});
      }
      const auto &symmetry = setting(mesh, "symmetry");
      for (const auto &rotation : setting(symmetry, "discrete_rotations_xyzw").as_array())
        grasps.discrete_rotations.push_back(Quaternion(rotation));
      // The closed schema keeps `continuous_axes` a set in its canonical order.
      for (const auto &axis : setting(symmetry, "continuous_axes").as_array()) {
        const auto &name = axis.as_string();
        grasps.continuous_axes.push_back({name == "x" ? 1.0 : 0.0, name == "y" ? 1.0 : 0.0,
                                          name == "z" ? 1.0 : 0.0});
      }
      result.push_back({id, static_cast<std::uint32_t>(mesh_index), std::move(grasps)});
    }
  });
  std::sort(result.begin(), result.end(), [](const auto &left, const auto &right) {
    return std::tie(left.perception_component_id, left.mesh_index) <
           std::tie(right.perception_component_id, right.mesh_index);
  });
  return result;
}

} // namespace manyforge::deployment
