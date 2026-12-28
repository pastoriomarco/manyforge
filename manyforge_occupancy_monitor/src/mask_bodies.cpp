#include <manyforge_occupancy_monitor/depth_deprojection.hpp>
#include <manyforge_occupancy_monitor/mask_bodies.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <string_view>
#include <type_traits>

namespace manyforge::occupancy_monitor {
namespace {

using roboplan_backend::OccupancyMaskRefusal;
using roboplan_backend::OccupancyMaskRole;

bool Positive(const double value) { return std::isfinite(value) && value > 0.0; }

bool Finite(const core::Vector3DTO &value) {
  return std::isfinite(value.x_m) && std::isfinite(value.y_m) && std::isfinite(value.z_m);
}

bool Finite(const core::Pose3DTO &pose) {
  const auto &q = pose.orientation;
  return Finite(pose.position_m) && std::isfinite(q.x) && std::isfinite(q.y) &&
         std::isfinite(q.z) && std::isfinite(q.w);
}

}  // namespace

std::string_view MaskRefusalName(const OccupancyMaskRefusal refusal) {
  switch (refusal) {
    case OccupancyMaskRefusal::kNone:
      return "none";
    case OccupancyMaskRefusal::kStale:
      return "stale";
    case OccupancyMaskRefusal::kIncomplete:
      return "incomplete";
    case OccupancyMaskRefusal::kDuplicate:
      return "duplicate";
    case OccupancyMaskRefusal::kTooManyBodies:
      return "too_many_bodies";
    case OccupancyMaskRefusal::kMeshTooLarge:
      return "mesh_too_large";
    case OccupancyMaskRefusal::kInvalidGeometry:
      return "invalid_geometry";
  }
  return "unknown";
}

OccupancyMaskRefusal CheckMask(const roboplan_backend::OccupancyMask &mask) {
  using roboplan_backend::OccupancyMaskMesh;
  if (mask.bodies.size() > roboplan_backend::kMaxOccupancyMaskBodies ||
      mask.required_ids.size() > roboplan_backend::kMaxOccupancyMaskBodies)
    return OccupancyMaskRefusal::kTooManyBodies;
  if (mask.bodies.empty() != mask.empty_world || mask.required_ids.empty() != mask.empty_world)
    return OccupancyMaskRefusal::kIncomplete;
  if (std::adjacent_find(mask.required_ids.begin(), mask.required_ids.end(),
                         [](const auto &a, const auto &b) { return !(a < b); }) !=
      mask.required_ids.end())
    return OccupancyMaskRefusal::kDuplicate;
  // Sizes first, each distinct mesh once, before any geometry is scanned.
  std::set<std::string_view> frames;
  std::set<const OccupancyMaskMesh *> meshes;
  std::size_t vertices = 0;
  std::size_t triangles = 0;
  for (const auto &body : mask.bodies) {
    if (body.id.empty() || body.frame.empty()) return OccupancyMaskRefusal::kInvalidGeometry;
    frames.insert(body.frame);
    if (const auto *mesh = std::get_if<std::shared_ptr<const OccupancyMaskMesh>>(&body.shape)) {
      if (!*mesh) return OccupancyMaskRefusal::kInvalidGeometry;
      if (meshes.insert(mesh->get()).second) {
        vertices += (*mesh)->vertices.size();
        triangles += (*mesh)->triangles.size();
      }
    }
  }
  if (frames.size() > roboplan_backend::kMaxOccupancyMaskFrames)
    return OccupancyMaskRefusal::kTooManyBodies;
  if (vertices > roboplan_backend::kMaxOccupancyMaskMeshVertices ||
      triangles > roboplan_backend::kMaxOccupancyMaskMeshTriangles)
    return OccupancyMaskRefusal::kMeshTooLarge;
  for (const auto *mesh : meshes) {
    const auto count = mesh->vertices.size();
    if (count == 0 || mesh->triangles.empty() ||
        !std::all_of(mesh->vertices.begin(), mesh->vertices.end(),
                     [](const auto &vertex) { return Finite(vertex); }) ||
        !std::all_of(mesh->triangles.begin(), mesh->triangles.end(),
                     [count](const auto &triangle) {
                       return triangle[0] < count && triangle[1] < count && triangle[2] < count;
                     }))
      return OccupancyMaskRefusal::kInvalidGeometry;
  }
  for (const auto &body : mask.bodies) {
    if (!Finite(body.pose_in_frame)) return OccupancyMaskRefusal::kInvalidGeometry;
    const bool valid = std::visit(
        [](const auto &shape) {
          using Shape = std::decay_t<decltype(shape)>;
          if constexpr (std::is_same_v<Shape, roboplan_backend::OccupancyMaskBox>) {
            return Positive(shape.size_m.x_m) && Positive(shape.size_m.y_m) &&
                   Positive(shape.size_m.z_m);
          } else if constexpr (std::is_same_v<Shape, roboplan_backend::OccupancyMaskSphere>) {
            return Positive(shape.radius_m);
          } else if constexpr (std::is_same_v<Shape, roboplan_backend::OccupancyMaskCylinder>) {
            return Positive(shape.radius_m) && Positive(shape.height_m);
          } else {
            return true;  // checked once above
          }
        },
        body.shape);
    if (!valid) return OccupancyMaskRefusal::kInvalidGeometry;
  }
  // Coverage: exactly the required ids, each once.
  std::vector<std::string_view> ids;
  ids.reserve(mask.bodies.size());
  for (const auto &body : mask.bodies) ids.emplace_back(body.id);
  std::sort(ids.begin(), ids.end());
  if (std::adjacent_find(ids.begin(), ids.end()) != ids.end())
    return OccupancyMaskRefusal::kDuplicate;
  if (!std::equal(ids.begin(), ids.end(), mask.required_ids.begin(), mask.required_ids.end()))
    return OccupancyMaskRefusal::kIncomplete;
  return OccupancyMaskRefusal::kNone;
}

namespace {
occupancy_map::Shape MaskShape(const roboplan_backend::OccupancyMaskBody &body) {
  return std::visit(
      [](const auto &shape) -> occupancy_map::Shape {
        using Shape = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<Shape, roboplan_backend::OccupancyMaskBox>) {
          return occupancy_map::Box{shape.size_m};
        } else if constexpr (std::is_same_v<Shape, roboplan_backend::OccupancyMaskSphere>) {
          return occupancy_map::Sphere{shape.radius_m};
        } else if constexpr (std::is_same_v<Shape,
                                            roboplan_backend::OccupancyMaskCylinder>) {
          return occupancy_map::Cylinder{shape.radius_m, shape.height_m};
        } else {
          return occupancy_map::Mesh{shape->vertices, shape->triangles, shape};
        }
      },
      body.shape);
}
}  // namespace

void FixedSceneBodies(const roboplan_backend::OccupancyMask &mask, const std::string &map_frame,
                      std::vector<occupancy_map::Body> &out) {
  out.clear();
  for (const auto &body : mask.bodies)
    if (body.role == OccupancyMaskRole::kSceneObject && body.frame == map_frame)
      out.push_back({MaskShape(body), body.pose_in_frame, false});
}

bool AssembleMaskBodies(const roboplan_backend::OccupancyMask &mask, const bool scene_objects,
                        const IStampedTransforms &transforms, const std::string &map_frame,
                        const std::int64_t stamp_ns, FramePoses &poses,
                        std::vector<occupancy_map::Body> &out, std::string *missing_frame) {
  out.clear();
  poses.clear();
  for (const auto &body : mask.bodies) {
    const bool scene = body.role == OccupancyMaskRole::kSceneObject;
    if (scene && !scene_objects) continue;
    // At most kMaxOccupancyMaskFrames entries: a linear search is cheaper
    // than hashing.
    const auto cached = std::find_if(poses.begin(), poses.end(),
                                     [&](const auto &entry) { return *entry.first == body.frame; });
    const core::Pose3DTO *frame_pose = nullptr;
    if (cached != poses.end()) {
      frame_pose = &cached->second;
    } else {
      std::optional<core::Pose3DTO> pose;
      if (body.frame == map_frame)
        pose = core::Pose3DTO{};
      else
        pose = transforms.Lookup(map_frame, body.frame, stamp_ns);
      if (!pose) {
        out.clear();
        if (missing_frame != nullptr) *missing_frame = body.frame;
        return false;
      }
      poses.emplace_back(&body.frame, *pose);
      frame_pose = &poses.back().second;
    }
    occupancy_map::Body converted{MaskShape(body), Compose(*frame_pose, body.pose_in_frame), !scene};
    out.push_back(std::move(converted));
  }
  return true;
}

}  // namespace manyforge::occupancy_monitor
