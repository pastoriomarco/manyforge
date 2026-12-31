#include "self_filter.hpp"
#include "scene_mesh.hpp"

#include <coal/collision.h>
#include <coal/shape/geometric_shapes.h>
#include <libqhull_r/qhull_ra.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <utility>
#include <variant>

namespace manyforge::occupancy_map {
namespace {

Eigen::Vector3d Vector(const Point &point) {
  return {point.x_m, point.y_m, point.z_m};
}

bool Positive(double value) { return value > 0.0 && std::isfinite(value); }

// One reentrant Qhull context per construction. Qhull borrows the coordinates.
struct Hull {
  qhT state{};
  Hull() { qh_zero(&state, stderr); }
  Hull(const Hull &) = delete;
  Hull &operator=(const Hull &) = delete;
  ~Hull() {
    qh_freeqhull(&state, !qh_ALL);
    int blocks, bytes;
    qh_memfreeshort(&state, &blocks, &bytes);
  }

  bool Build(std::vector<coordT> &xyz) {
    char flags[] = "qhull";
    return qh_new_qhull(&state, 3, static_cast<int>(xyz.size() / 3), xyz.data(),
                        false, flags, nullptr, stderr) == qh_ERRnone;
  }
};

} // namespace

bool SelfFilter::PreparedHull::Matches(const Mesh &mesh) const {
  if (identity || mesh.identity) {
    return identity == mesh.identity && !identity.owner_before(mesh.identity) &&
           !mesh.identity.owner_before(identity);
  }
  return std::ranges::equal(vertices, mesh.vertices) &&
         std::ranges::equal(triangles, mesh.triangles);
}

std::shared_ptr<const SelfFilter::PreparedHull>
SelfFilter::PrepareHull(const Mesh &mesh, double padding_m, double scale) {
  // Match by geometry across poses, body order changes and repeated instances.
  for (const auto *batch : {&masks_, &previous_}) {
    for (const auto &mask : *batch) {
      if (mask.hull && mask.hull->padding_m == padding_m &&
          mask.hull->scale == scale && mask.hull->Matches(mesh)) {
        return mask.hull;
      }
    }
  }
  auto hull = std::make_shared<PreparedHull>();
  hull->scale = scale;
  hull->padding_m = padding_m;
  if (!hull->Build(mesh)) {
    return {};
  }
  if (mesh.identity) {
    hull->identity = mesh.identity;
  } else {
    hull->vertices.assign(mesh.vertices.begin(), mesh.vertices.end());
    hull->triangles.assign(mesh.triangles.begin(), mesh.triangles.end());
  }
  return hull;
}

bool SelfFilter::PreparedHull::Build(const Mesh &mesh) {
  if (mesh.vertices.size() > std::numeric_limits<int>::max()) {
    return false;
  }
  std::vector<bool> used(mesh.vertices.size());
  std::vector<coordT> coordinates;
  coordinates.reserve(3 * mesh.vertices.size());
  for (const auto &triangle : mesh.triangles) {
    for (const auto index : triangle) {
      if (index >= mesh.vertices.size()) {
        return false;
      }
      if (used[index]) {
        continue;
      }
      used[index] = true;
      const auto point = Vector(mesh.vertices[index]);
      if (!point.allFinite()) {
        return false;
      }
      coordinates.insert(coordinates.end(), point.data(), point.data() + 3);
    }
  }
  if (coordinates.size() < 12) {
    return false;
  }
  Hull original;
  if (!original.Build(coordinates)) {
    return false;
  }
  qhT *qh = &original.state;
  vertexT *vertex;
  center.setZero();
  FORALLvertices { center += Eigen::Map<const Eigen::Vector3d>(vertex->point); }
  center /= qh->num_vertices;

  // Scale around the mean of the extreme vertices. MoveIt padding is radial,
  // so unequal vertex radii can change face normals. Only then rebuild.
  std::vector<coordT> expanded;
  if (padding_m > 0) {
    expanded.reserve(3 * static_cast<std::size_t>(qh->num_vertices));
  }
  FORALLvertices {
    Eigen::Vector3d v =
        Eigen::Map<const Eigen::Vector3d>(vertex->point) - center;
    const double length = v.norm();
    if (!Positive(length)) {
      return false;
    }
    v *= scale + padding_m / length;
    if (!v.allFinite()) {
      return false;
    }
    radius_squared = std::max(radius_squared, v.squaredNorm());
    half_size = half_size.cwiseMax(v.cwiseAbs());
    if (padding_m > 0) {
      expanded.insert(expanded.end(), v.data(), v.data() + 3);
    }
  }
  std::optional<Hull> padded;
  if (padding_m > 0) {
    if (!padded.emplace().Build(expanded)) {
      return false;
    }
    qh = &padded->state;
  }
  planes.reserve(qh->num_facets);
  facetT *facet;
  FORALLfacets {
    const Eigen::Vector3d normal =
        Eigen::Map<const Eigen::Vector3d>(facet->normal);
    double offset = facet->offset - qh->DISTround;
    if (padding_m == 0) {
      offset = scale * (offset + normal.dot(center));
    }
    if (!std::isfinite(offset) || !normal.allFinite()) {
      return false;
    }
    planes.emplace_back(normal, offset);
  }
  return !planes.empty();
}

bool SelfFilter::Prepare(std::span<const Body> bodies, double padding_m,
                         double scale) {
  previous_.swap(masks_);
  bounds_.clear();
  if (!PrepareMasks(bodies, padding_m, scale)) {
    masks_.clear();
    previous_.clear();
    bounds_.clear();
    return false;
  }
  previous_.clear();
  return true;
}

bool SelfFilter::PrepareMasks(std::span<const Body> bodies, double padding_m,
                              double scale) {
  if (!Positive(scale) || !std::isfinite(padding_m) || padding_m < 0.0) {
    return false;
  }
  masks_.reserve(bodies.size());
  bounds_.reserve(bodies.size());
  for (const auto &body : bodies) {
    const auto &q = body.pose.orientation;
    const Eigen::Quaterniond rotation(q.w, q.x, q.y, q.z);
    if (!Positive(rotation.squaredNorm())) {
      return false;
    }
    Mask mask;
    mask.center = Vector(body.pose.position_m);
    mask.cell_to_local = rotation.normalized().conjugate().toRotationMatrix();
    if (const auto *box = std::get_if<Box>(&body.shape)) {
      mask.half_size = 0.5 * Vector(box->size_m);
      if (!(mask.half_size.array() > 0.0).all()) {
        return false;
      }
    } else if (const auto *sphere = std::get_if<Sphere>(&body.shape)) {
      if (!Positive(sphere->radius_m)) {
        return false;
      }
      mask.kind = Kind::kSphere;
      mask.half_size.setConstant(sphere->radius_m);
    } else if (const auto *cylinder = std::get_if<Cylinder>(&body.shape)) {
      if (!Positive(cylinder->radius_m) || !Positive(cylinder->height_m)) {
        return false;
      }
      mask.kind = Kind::kCylinder;
      mask.half_size = {cylinder->radius_m, cylinder->radius_m,
                        0.5 * cylinder->height_m};
    } else {
      const auto *mesh = std::get_if<Mesh>(&body.shape);
      if (!mesh) {
        return false;
      }
      mask.hull = PrepareHull(*mesh, padding_m, scale);
      if (!mask.hull) {
        return false;
      }
      mask.kind = Kind::kHull;
      mask.center += mask.cell_to_local.transpose() * mask.hull->center;
      mask.half_size = mask.hull->half_size;
      mask.radius_squared = mask.hull->radius_squared;
      if (!body.robot_body) {
        // The hull identity already accounts for scale, padding and mesh
        // lifetime. Only Scene meshes need the triangle index.
        for (const auto *batch : {&masks_, &previous_}) {
          for (const auto &other : *batch) {
            if (other.scene && other.hull == mask.hull) {
              mask.scene = other.scene;
              break;
            }
          }
          if (mask.scene) break;
        }
        if (!mask.scene) {
          auto scene = std::make_shared<SceneMesh>();
          if (!scene->Build(*mesh, mask.hull->center, scale, padding_m))
            return false;
          mask.scene = std::move(scene);
        }
        mask.half_size = mask.scene->HalfSize();
        mask.radius_squared = mask.half_size.squaredNorm();
      }
    }
    if (!mask.hull) {
      mask.half_size.array() = mask.half_size.array() * scale + padding_m;
    }
    if (mask.kind == Kind::kSphere || mask.kind == Kind::kCylinder) {
      mask.radius_squared = mask.half_size.x() * mask.half_size.x();
    }
    if (!mask.center.allFinite() || !mask.half_size.allFinite() ||
        !std::isfinite(mask.radius_squared)) {
      return false;
    }
    Eigen::Vector3d extent = mask.half_size;
    if (mask.kind != Kind::kSphere) {
      extent = mask.cell_to_local.transpose().cwiseAbs() * mask.half_size;
    }
    const Eigen::Vector3d low = mask.center - extent;
    const Eigen::Vector3d high = mask.center + extent;
    if (!low.allFinite() || !high.allFinite()) {
      return false;
    }
    bounds_.push_back({Point{low.x(), low.y(), low.z()},
                       Point{high.x(), high.y(), high.z()}});
    masks_.push_back(std::move(mask));
  }
  return true;
}

bool SelfFilter::Contains(const Point &point) const noexcept {
  const auto cell = Vector(point);
  return std::any_of(masks_.begin(), masks_.end(),
                     [&](const Mask &mask) { return mask.Contains(cell); });
}

bool SelfFilter::ContainsBody(std::size_t index,
                               const Point &point) const noexcept {
  return index < masks_.size() && masks_[index].Contains(Vector(point));
}

bool SelfFilter::TouchesVoxel(std::size_t index, const Point &centre, double half) const {
  const auto &mask = masks_.at(index);
  const Eigen::Vector3d delta = Vector(centre) - mask.center;
  if (mask.scene)
    return mask.scene->TouchesVoxel(mask.cell_to_local * delta, mask.cell_to_local, half);
  if (mask.kind == Kind::kSphere)
    return (delta.cwiseAbs().array() - half).max(0.).matrix().squaredNorm() <= mask.radius_squared;
  // Use the planner's primitive pair test, including rotated cylinders.
  const double side = 2 * half;
  const coal::Box voxel(side, side, side);
  const coal::Transform3s pose(mask.cell_to_local.transpose(), coal::Vec3s::Zero());
  const coal::Transform3s cell(coal::Matrix3s::Identity(), delta);
  const auto touches = [&](const coal::CollisionGeometry &body) {
    coal::CollisionResult result;
    coal::collide(&body, pose, &voxel, cell, coal::CollisionRequest{}, result);
    return result.isCollision();
  };
  const auto &h = mask.half_size;
  if (mask.kind == Kind::kCylinder)
    return touches(coal::Cylinder(h.x(), 2 * h.z()));
  return mask.kind == Kind::kBox && touches(coal::Box(2 * h.x(), 2 * h.y(), 2 * h.z()));
}

bool SelfFilter::Mask::Contains(const Eigen::Vector3d &cell) const noexcept {
  const Eigen::Vector3d delta = cell - center;
  if (kind == Kind::kSphere) {
    return delta.squaredNorm() <= radius_squared;
  }
  if (kind == Kind::kHull && delta.squaredNorm() > radius_squared) {
    return false;
  }
  const Eigen::Vector3d local = cell_to_local * delta;
  if (kind == Kind::kHull) {
    if (scene) return scene->Contains(local);
    return std::all_of(
        hull->planes.begin(), hull->planes.end(),
        [&](const auto &plane) { return plane.signedDistance(local) <= 0; });
  }
  if (kind == Kind::kCylinder) {
    return std::abs(local.z()) <= half_size.z() &&
           local.head<2>().squaredNorm() <= radius_squared;
  }
  return (local.cwiseAbs().array() <= half_size.array()).all();
}

} // namespace manyforge::occupancy_map
