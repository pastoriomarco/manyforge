#include <manyforge_roboplan/occupancy_mask_builder.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <coal/BVH/BVH_model.h>
#include <coal/shape/convex.h>

#include <Eigen/Geometry>

#include <algorithm>
#include <string_view>
#include <utility>

namespace manyforge::roboplan_backend {
namespace {

using collision::ManyForgeCollisionEngine;

/// `parent_from_frame` * `frame_from_object`. A degenerate orientation gives
/// a non-finite pose, which the map's check refuses (fail closed).
core::Pose3DTO Compose(const core::Pose3DTO &parent_from_frame,
                       const core::Pose3DTO &frame_from_object) {
  const auto rotation = [](const core::QuaternionDTO &value) {
    return Eigen::Quaterniond(value.w, value.x, value.y, value.z).normalized();
  };
  const auto translation = [](const core::Vector3DTO &value) {
    return Eigen::Vector3d(value.x_m, value.y_m, value.z_m);
  };
  const Eigen::Quaterniond parent = rotation(parent_from_frame.orientation);
  const Eigen::Vector3d position =
      translation(parent_from_frame.position_m) + parent * translation(frame_from_object.position_m);
  const Eigen::Quaterniond orientation =
      (parent * rotation(frame_from_object.orientation)).normalized();
  return {{position.x(), position.y(), position.z()},
          {orientation.x(), orientation.y(), orientation.z(), orientation.w()}};
}

std::string MaskId(const core::CollisionBodyId &body, const std::size_t geometry) {
  return std::string(body) + "/geometry/" + std::to_string(geometry);
}

/// A primitive descriptor's shape (a capsule as its enclosing cylinder: the
/// mask has no capsule); false for meshes, compounds and missing sizes.
bool PrimitiveShape(const core::CollisionGeometryDescriptor &geometry, OccupancyMaskShape &shape) {
  using Kind = core::CollisionGeometryKind;
  switch (geometry.geometry_kind) {
    case Kind::kBox:
      if (!geometry.box_dimensions_m) return false;
      shape = OccupancyMaskBox{*geometry.box_dimensions_m};
      return true;
    case Kind::kSphere:
      if (!geometry.sphere_radius_m) return false;
      shape = OccupancyMaskSphere{*geometry.sphere_radius_m};
      return true;
    case Kind::kCylinder:
      if (!geometry.cylinder_radius_m || !geometry.cylinder_height_m) return false;
      shape = OccupancyMaskCylinder{*geometry.cylinder_radius_m, *geometry.cylinder_height_m};
      return true;
    case Kind::kCapsule:
      if (!geometry.capsule_radius_m || !geometry.capsule_height_m) return false;
      shape = OccupancyMaskCylinder{*geometry.capsule_radius_m,
                                    *geometry.capsule_height_m + 2.0 * *geometry.capsule_radius_m};
      return true;
    default:
      return false;
  }
}

/// A triangle mesh or a triangle convex as a mask mesh (its vertices
/// already scaled by the loader); null for anything else.
std::shared_ptr<const OccupancyMaskMesh> MeshOf(const coal::CollisionGeometry &geometry) {
  auto mesh = std::make_shared<OccupancyMaskMesh>();
  const auto vertex = [](const coal::Vec3s &point) {
    return core::Vector3DTO{static_cast<double>(point.x()), static_cast<double>(point.y()),
                            static_cast<double>(point.z())};
  };
  if (const auto *bvh = dynamic_cast<const coal::BVHModelBase *>(&geometry)) {
    if (!bvh->vertices || !bvh->tri_indices || bvh->num_tris == 0U) return nullptr;
    mesh->vertices.reserve(bvh->num_vertices);
    for (unsigned int index = 0; index != bvh->num_vertices; ++index)
      mesh->vertices.push_back(vertex((*bvh->vertices)[index]));
    mesh->triangles.reserve(bvh->num_tris);
    for (unsigned int index = 0; index != bvh->num_tris; ++index) {
      const auto &triangle = (*bvh->tri_indices)[index];
      mesh->triangles.push_back({static_cast<std::uint32_t>(triangle[0]),
                                 static_cast<std::uint32_t>(triangle[1]),
                                 static_cast<std::uint32_t>(triangle[2])});
    }
    return mesh;
  }
  if (const auto *convex = dynamic_cast<const coal::Convex<coal::Triangle> *>(&geometry)) {
    if (!convex->points || !convex->polygons || convex->num_polygons == 0U) return nullptr;
    mesh->vertices.reserve(convex->num_points);
    for (unsigned int index = 0; index != convex->num_points; ++index)
      mesh->vertices.push_back(vertex((*convex->points)[index]));
    mesh->triangles.reserve(convex->num_polygons);
    for (unsigned int index = 0; index != convex->num_polygons; ++index) {
      const auto &triangle = (*convex->polygons)[index];
      mesh->triangles.push_back({static_cast<std::uint32_t>(triangle[0]),
                                 static_cast<std::uint32_t>(triangle[1]),
                                 static_cast<std::uint32_t>(triangle[2])});
    }
    return mesh;
  }
  return nullptr;
}

bool EndsWith(const std::string_view text, const std::string_view suffix) {
  return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

}  // namespace

OccupancyMaskBuilder::OccupancyMaskBuilder(const RetainedCollisionWorldProjector &projector,
                                           PublishedFrames frames, const bool mask_scene_objects)
    : shared_model_(projector.shared_model()),
      cell_frame_(projector.model_map().compiled_cell_frame_name),
      frames_(std::move(frames)),
      mask_scene_objects_(mask_scene_objects) {
  const auto &geometry_model = ManyForgeCollisionEngine::retained_collision_geometry(shared_model_);
  for (const auto &body : projector.component_projection().component_bodies) {
    const auto *frame = Published(body.frame_id);
    if (frame == nullptr)
      throw core::ProblemError("occupancy_mask.frames[" + body.frame_id + "]",
                               core::ProblemKind::missing);
    for (std::size_t index = 0; index != body.geometries.size(); ++index) {
      const auto &geometry = body.geometries[index];
      auto id = MaskId(body.body_id, index);
      RobotGeometry converted{*frame, {}};
      if (!PrimitiveShape(geometry, converted.shape)) {
        // A retained mesh or convex: its geometry object, by the descriptor's
        // generated source (`.../frame/<compiled>/geometry/<name>`).
        std::shared_ptr<const OccupancyMaskMesh> mesh;
        if (geometry.source_uri)
          for (const auto &object : geometry_model.geometryObjects) {
            if (object.geometry == nullptr ||
                ManyForgeCollisionEngine::retained_frame_name(shared_model_, object.parentFrame) !=
                    body.frame_id ||
                !EndsWith(*geometry.source_uri,
                          "/frame/" + body.frame_id + "/geometry/" + object.name))
              continue;
            mesh = MeshOf(*object.geometry);
            break;
          }
        if (!mesh)
          throw core::ProblemError("occupancy_mask.geometry[" + id + "]",
                                   core::ProblemKind::unsupported);
        converted.shape = std::move(mesh);
      }
      robot_.emplace(std::move(id), std::move(converted));
    }
  }
}

OccupancyMaskBuilder::~OccupancyMaskBuilder() = default;

const std::string *OccupancyMaskBuilder::Published(const std::string &compiled) const noexcept {
  if (compiled == cell_frame_) return &cell_frame_;
  const auto found = frames_.find(compiled);
  return found == frames_.end() ? nullptr : &found->second;
}

bool OccupancyMaskBuilder::SceneShape(const core::CollisionGeometryDescriptor &geometry,
                                      OccupancyMaskShape &shape) {
  if (PrimitiveShape(geometry, shape)) return true;
  auto prepared = ManyForgeCollisionEngine::prepared_scene_mesh(shared_model_, geometry);
  if (!prepared) return false;
  auto found = scene_meshes_.find(prepared.get());
  if (found == scene_meshes_.end()) {
    auto mesh = MeshOf(*prepared);
    if (!mesh) return false;
    const auto *key = prepared.get();
    found = scene_meshes_.emplace(key, std::make_pair(std::move(prepared), std::move(mesh))).first;
  }
  shape = found->second.second;
  return true;
}

std::shared_ptr<const OccupancyMask> OccupancyMaskBuilder::Build(
    const core::CollisionWorldSnapshot &world, const std::int64_t valid_from_ns) {
  auto mask = std::make_shared<OccupancyMask>();
  mask->world_revision = world.revision.revision_id;
  mask->valid_from_ns = valid_from_ns;
  for (const auto &body : world.bodies) {
    OccupancyMaskRole role{};
    switch (body.owner_kind) {
      case core::CollisionOwnerKind::kComponentModelBody:
        role = OccupancyMaskRole::kRobot;
        break;
      case core::CollisionOwnerKind::kSceneResource:
        if (body.parent_body_id) {
          role = OccupancyMaskRole::kAttachment;
          break;
        }
        [[fallthrough]];
      case core::CollisionOwnerKind::kRuntimeObject:
        if (!mask_scene_objects_) continue;
        role = OccupancyMaskRole::kSceneObject;
        break;
      case core::CollisionOwnerKind::kOccupancyMap:
        continue;
    }
    const auto *frame = Published(body.frame_id);
    for (std::size_t index = 0; index != body.geometries.size(); ++index) {
      const auto &geometry = body.geometries[index];
      auto id = MaskId(body.body_id, index);
      OccupancyMaskBody masked{id, role, {}, Compose(body.pose, geometry.local_pose), {}};
      bool shaped = false;
      if (role == OccupancyMaskRole::kRobot) {
        if (const auto robot = robot_.find(id); robot != robot_.end()) {
          masked.frame = robot->second.frame;
          masked.shape = robot->second.shape;
          shaped = true;
        }
      } else if (frame != nullptr) {
        masked.frame = *frame;
        shaped = SceneShape(geometry, masked.shape);
      }
      mask->required_ids.push_back(std::move(id));
      // No shape: required without a body, so the map refuses it.
      if (shaped) mask->bodies.push_back(std::move(masked));
    }
  }
  std::sort(mask->required_ids.begin(), mask->required_ids.end());
  mask->required_ids.erase(std::unique(mask->required_ids.begin(), mask->required_ids.end()),
                           mask->required_ids.end());
  mask->empty_world = mask->required_ids.empty();
  return mask;
}

}  // namespace manyforge::roboplan_backend
