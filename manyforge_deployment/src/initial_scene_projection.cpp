#include <manyforge_deployment/initial_scene_projection.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace manyforge::deployment {
namespace {

using content_identity::CanonicalValue;
using core::ProblemKind;

/// The bound initial Scene's typed problem at `path` (relative to its Scene
/// row; the row loop nests it under `scene[<scene_resource_id>]`).
[[noreturn]] void Fail(std::string path, const ProblemKind kind) {
  throw core::ProblemError(std::move(path), kind);
}

std::string At(std::string_view parent, std::string_view name) {
  return parent.empty() ? std::string(name)
                        : std::string(parent) + "." + std::string(name);
}

/// `parent`: the path of `value`.
const CanonicalValue &Member(const CanonicalValue &value, std::string_view name,
                             std::string_view parent = {}) {
  if (!value.is_object())
    Fail(std::string(parent), ProblemKind::wrong_type);
  const auto *member = value.find_object_member(name);
  if (member == nullptr)
    Fail(At(parent, name), ProblemKind::missing);
  return *member;
}

std::string Text(const CanonicalValue &value, std::string_view field,
                 std::size_t maximum_bytes = 512U) {
  if (!value.is_string())
    Fail(std::string(field), ProblemKind::wrong_type);
  if (value.as_string().empty())
    Fail(std::string(field), ProblemKind::empty);
  if (value.as_string().size() > maximum_bytes)
    Fail(std::string(field), ProblemKind::too_large);
  return value.as_string();
}

double Number(const CanonicalValue &value, std::string_view field) {
  if (!value.is_number())
    Fail(std::string(field), ProblemKind::wrong_type);
  if (!std::isfinite(value.as_number()))
    Fail(std::string(field), ProblemKind::not_finite);
  return value.as_number();
}

std::array<double, 3U> Triple(const CanonicalValue &value,
                              std::string_view field) {
  if (!value.is_array())
    Fail(std::string(field), ProblemKind::wrong_type);
  if (value.as_array().size() != 3U)
    Fail(std::string(field), ProblemKind::cardinality);
  const auto item = [&](std::size_t index) {
    return Number(value.as_array()[index],
                  std::string(field) + "[" + std::to_string(index) + "]");
  };
  return {item(0U), item(1U), item(2U)};
}

core::Vector3DTO Vector(const CanonicalValue &value,
                        std::string_view field) {
  const auto xyz = Triple(value, field);
  return {xyz[0], xyz[1], xyz[2]};
}

core::QuaternionDTO Orientation(const CanonicalValue &value) {
  if (!value.is_object())
    Fail("pose.orientation", ProblemKind::wrong_type);
  if (value.as_object().size() != 1U)
    Fail("pose.orientation", ProblemKind::cardinality);
  if (const auto *xyzw = value.find_object_member("xyzw")) {
    if (!xyzw->is_array())
      Fail("pose.orientation.xyzw", ProblemKind::wrong_type);
    if (xyzw->as_array().size() != 4U)
      Fail("pose.orientation.xyzw", ProblemKind::cardinality);
    std::array<double, 4U> q{};
    for (std::size_t i = 0U; i < q.size(); ++i)
      q[i] = Number(xyzw->as_array()[i],
                    "pose.orientation.xyzw[" + std::to_string(i) + "]");
    const double norm = std::sqrt(q[0] * q[0] + q[1] * q[1] +
                                  q[2] * q[2] + q[3] * q[3]);
    if (!std::isfinite(norm) || norm < 1e-12)
      Fail("pose.orientation.xyzw", ProblemKind::invalid_value);
    return {q[0] / norm, q[1] / norm, q[2] / norm, q[3] / norm};
  }
  const auto rpy = Triple(Member(value, "rpy_deg", "pose.orientation"),
                          "pose.orientation.rpy_deg");
  const double scale = std::numbers::pi / 360.0;
  const double cr = std::cos(rpy[0] * scale), sr = std::sin(rpy[0] * scale);
  const double cp = std::cos(rpy[1] * scale), sp = std::sin(rpy[1] * scale);
  const double cy = std::cos(rpy[2] * scale), sy = std::sin(rpy[2] * scale);
  return {sr * cp * cy - cr * sp * sy,
          cr * sp * cy + sr * cp * sy,
          cr * cp * sy - sr * sp * cy,
          cr * cp * cy + sr * sp * sy};
}

core::CollisionShapeDTO Shape(const CanonicalValue &value) {
  const auto kind = Text(Member(value, "type", "shape"), "shape.type");
  const auto members = [&](std::size_t count) {
    if (value.as_object().size() != count)
      Fail("shape", ProblemKind::unknown_member);
  };
  if (kind == "box") {
    members(2U);
    return core::BoxShapeDTO{Vector(Member(value, "box_dimensions_m", "shape"),
                                    "shape.box_dimensions_m")};
  }
  if (kind == "sphere") {
    members(2U);
    return core::SphereShapeDTO{
        Number(Member(value, "sphere_radius_m", "shape"), "shape.sphere_radius_m")};
  }
  if (kind == "cylinder") {
    members(3U);
    return core::CylinderShapeDTO{
        Number(Member(value, "cylinder_radius_m", "shape"),
               "shape.cylinder_radius_m"),
        Number(Member(value, "cylinder_height_m", "shape"),
               "shape.cylinder_height_m")};
  }
  if (kind == "mesh") {
    members(3U);
    return core::MeshShapeDTO{
        Text(Member(value, "mesh_resource_uri", "shape"), "shape.mesh_resource_uri",
             4096U),
        Vector(Member(value, "mesh_scale", "shape"), "shape.mesh_scale"),
        // The Manager fills the content the Apply captured for this URI.
        {}};
  }
  Fail("shape.type", ProblemKind::unsupported);
}

core::SceneTransactionFrameRefDTO Frame(
    const CanonicalValue &value,
    const std::vector<core::ProgramFrameBindingDTO> &frames,
    const core::CellId &cell_id) {
  const auto kind = Text(Member(value, "kind", "pose.frame_ref"),
                         "pose.frame_ref.kind");
  if (kind == "cell_frame" && value.as_object().size() == 1U)
    return core::CellSceneFrameRefDTO{cell_id};
  if (kind != "component_frame")
    Fail("pose.frame_ref.kind", ProblemKind::unsupported);
  if (value.as_object().size() != 2U)
    Fail("pose.frame_ref", ProblemKind::unknown_member);
  const auto &reference = Member(value, "frame", "pose.frame_ref");
  if (!reference.is_object())
    Fail("pose.frame_ref.frame", ProblemKind::wrong_type);
  if (reference.as_object().size() != 2U)
    Fail("pose.frame_ref.frame", ProblemKind::cardinality);
  const auto component =
      Text(Member(reference, "component_id", "pose.frame_ref.frame"),
           "pose.frame_ref.frame.component_id");
  const auto frame_id = Text(Member(reference, "frame_id", "pose.frame_ref.frame"),
                             "pose.frame_ref.frame.frame_id");
  const core::ProgramFrameBindingDTO *match = nullptr;
  for (const auto &row : frames) {
    if (row.reference.component_id.value() != component ||
        row.reference.frame_id.value() != frame_id)
      continue;
    if (match != nullptr)
      Fail("pose.frame_ref.frame", ProblemKind::ambiguous_reference);
    match = &row;
  }
  if (match == nullptr)
    Fail("pose.frame_ref.frame", ProblemKind::unknown_reference);
  return core::ComponentSceneFrameRefDTO{
      match->reference.component_id, match->model_instance_id,
      match->reference.frame_id};
}

double MassKg(const CanonicalValue &row) {
  const auto *metadata = row.find_object_member("metadata");
  if (metadata == nullptr || metadata->is_null())
    return 0.0;
  if (!metadata->is_object())
    Fail("metadata", ProblemKind::wrong_type);
  const auto *mass = metadata->find_object_member("mass_kg");
  if (mass == nullptr)
    return 0.0;
  const auto value = Number(*mass, "metadata.mass_kg");
  if (value < 0.0 || value > 1000.0)
    Fail("metadata.mass_kg", ProblemKind::out_of_range);
  return value;
}

/// The Scene row's `scene_resource_id`, its path key; before it is known the
/// row is named by its index.
std::string SceneRowId(const CanonicalValue &row, std::size_t index) {
  try {
    return Text(Member(row, "scene_resource_id"), "scene_resource_id");
  } catch (const core::ProblemError &error) {
    throw error.Within("scene[" + std::to_string(index) + "]");
  }
}

} // namespace

namespace detail {
std::vector<core::AddObjectRequestDTO>
project_initial_scene_references_value(
    const CanonicalValue &normalized_program,
    const std::vector<core::ProgramFrameBindingDTO> &frames,
    const core::CellId &cell_id) {
  if (cell_id.empty())
    Fail("cell_id", ProblemKind::empty);
  const auto &scene = Member(normalized_program, "scene", "program");
  if (!scene.is_array())
    Fail("scene", ProblemKind::wrong_type);
  if (scene.as_array().size() > 4096U)
    Fail("scene", ProblemKind::too_large);
  std::vector<core::AddObjectRequestDTO> result;
  result.reserve(scene.as_array().size());
  std::string previous_id;
  for (std::size_t index = 0U; index != scene.as_array().size(); ++index) {
    const auto &row = scene.as_array()[index];
    const auto id = SceneRowId(row, index);
    try {
      if (!previous_id.empty() && id <= previous_id)
        Fail("scene_resource_id", ProblemKind::not_canonical);
      previous_id = id;
      const auto &pose = Member(row, "pose");
      result.push_back(core::AddObjectRequestDTO{
          core::SceneResourceId(id), Shape(Member(row, "shape")),
          core::Pose3DTO{Vector(Member(pose, "position_m", "pose"),
                                "pose.position_m"),
                         Orientation(Member(pose, "orientation", "pose"))},
          Frame(Member(pose, "frame_ref", "pose"), frames, cell_id),
          MassKg(row)});
    } catch (const core::ProblemError &error) {
      throw error.Within("scene[" + id + "]");
    }
  }
  return result;
}

std::vector<core::AddObjectRequestDTO>
project_bound_initial_scene_value(const CanonicalValue &normalized_program,
                                  const core::ProgramBindingDTO &binding,
                                  const core::CellId &cell_id) {
  return project_initial_scene_references_value(
      normalized_program, binding.frame_bindings, cell_id);
}
} // namespace detail

std::vector<core::AddObjectRequestDTO>
project_bound_initial_scene(const ProgramBindingContract &program,
                            const ProgramBinding &binding,
                            const core::CellId &cell_id) {
  if (binding.value().program_revision != program.value().program_revision ||
      binding.value().retained_bundle_id.empty())
    Fail("program_binding.program_revision", ProblemKind::mismatch);
  return detail::project_bound_initial_scene_value(
      program.normalized_program_root(), binding.value(), cell_id);
}

std::vector<core::AddObjectRequestDTO>
project_resolved_initial_scene(const ProgramBindingContract &program,
                               const ProgramResolvedReferencesDTO &resolved_references,
                               const core::CellId &cell_id) {
  // The partial reference resolution is a Scene placement view, never a fabricated
  // Program binding that could be mistaken for execution authority.
  const auto &scene = Member(program.normalized_program_root(), "scene", "program");
  if (!scene.is_array())
    Fail("scene", ProblemKind::wrong_type);
  for (std::size_t index = 0U; index != scene.as_array().size(); ++index) {
    const auto &row = scene.as_array()[index];
    const auto id = SceneRowId(row, index);
    try {
      const auto &frame = Member(Member(row, "pose"), "frame_ref", "pose");
      if (Text(Member(frame, "kind", "pose.frame_ref"), "pose.frame_ref.kind") ==
          "cell_frame")
        continue;
      // An object on a component frame that did not resolve in this
      // Deployment is refused by name (`pose.frame_ref.frame`,
      // unknown_reference), never dropped.
      static_cast<void>(Frame(frame, resolved_references.frame_bindings, cell_id));
    } catch (const core::ProblemError &error) {
      throw error.Within("scene[" + id + "]");
    }
  }
  return detail::project_initial_scene_references_value(
      program.normalized_program_root(), resolved_references.frame_bindings, cell_id);
}

} // namespace manyforge::deployment
