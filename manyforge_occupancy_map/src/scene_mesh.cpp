#include "scene_mesh.hpp"

#include <algorithm>
#include <coal/internal/intersect.h>
#include <map>
#include <numeric>

namespace manyforge::occupancy_map {
namespace {
using Vec = Eigen::Vector3d;

// Shared edges must have exactly two incident triangles. A hole in one
// component must not remove the interior of a separate closed component.
std::vector<bool> ClosedFaces(const std::vector<coal::Triangle> &faces) {
  struct Edge {
    size_t first;
    size_t count;
  };
  std::map<std::pair<size_t, size_t>, Edge> edges;
  std::vector<size_t> parent(faces.size());
  std::iota(parent.begin(), parent.end(), size_t{0});
  auto root = [&](size_t i) {
    while (parent[i] != i) {
      parent[i] = parent[parent[i]];
      i = parent[i];
    }
    return i;
  };
  for (size_t i = 0; i < faces.size(); ++i) {
    const auto &f = faces[i];
    for (int k = 0; k < 3; ++k) {
      size_t a = f[k], b = f[(k + 1) % 3];
      if (a > b)
        std::swap(a, b);
      auto &edge = edges[{a, b}];
      if (edge.count++ == 0)
        edge.first = i;
      else
        parent[root(i)] = root(edge.first);
    }
  }
  std::vector<bool> closed(faces.size(), true);
  for (const auto &item : edges)
    if (item.second.count != 2)
      closed[root(item.second.first)] = false;
  for (size_t i = 0; i < faces.size(); ++i)
    closed[i] = closed[root(i)];
  return closed;
}

// Triangle against the actual map cube, in cell axes about the cube
// centre. The separating axes are the three face axes, the triangle
// normal and nine edge cross products. Equality is contact.
bool TouchesTriangle(const Vec &a, const Vec &b, const Vec &c, double half) {
  if ((a.cwiseMin(b).cwiseMin(c).array() > half).any() ||
      (a.cwiseMax(b).cwiseMax(c).array() < -half).any())
    return false;
  const auto separates = [&](const Vec &axis) {
    const double r = half * axis.cwiseAbs().sum();
    const double x = a.dot(axis), y = b.dot(axis), z = c.dot(axis);
    return std::min({x, y, z}) > r || std::max({x, y, z}) < -r;
  };
  if (separates((b - a).cross(c - a))) return false;
  for (const Vec &edge : std::array<Vec, 3>{b - a, c - b, a - c})
    for (int i = 0; i < 3; ++i)
      if (separates(edge.cross(Vec::Unit(i)))) return false;
  return true;
}

// +X ray. A half-open convention in the YZ projection counts a shared
// diagonal only once, independently of triangle winding.
bool Crosses(Vec a, Vec b, Vec c) {
  auto edge = [](const Vec &u, const Vec &v) {
    return u.y() * v.z() - u.z() * v.y();
  };
  const double area = edge(b - a, c - a);
  if (area == 0)
    return false;
  if (area < 0)
    std::swap(b, c);
  auto accepts = [](double e, const Vec &u, const Vec &v) {
    return e > 0 ||
           (e == 0 && (u.z() < v.z() || (u.z() == v.z() && u.y() < v.y())));
  };
  double ab = edge(a, b), bc = edge(b, c), ca = edge(c, a);
  return accepts(ab, a, b) && accepts(bc, b, c) && accepts(ca, c, a) &&
         bc * a.x() + ca * b.x() + ab * c.x() > 0;
}
} // namespace

bool SceneMesh::Build(const Mesh &mesh, const Vec &center, double scale,
                      double padding) {
  padding_ = padding;
  // STL and OBJ exporters may duplicate identical positions at seams.
  // Never weld nearby vertices across a real opening.
  std::map<std::array<double, 3>, size_t> ids;
  std::vector<Vec> points;
  std::vector<coal::Triangle> faces;
  for (const auto &face : mesh.triangles) {
    std::array<size_t, 3> index;
    for (int k = 0; k < 3; ++k) {
      const auto &p = mesh.vertices[face[k]]; // validated in PrepareHull
      const std::array key{p.x_m, p.y_m, p.z_m};
      auto [it, added] = ids.try_emplace(key, points.size());
      if (added)
        points.push_back(scale * (Vec(p.x_m, p.y_m, p.z_m) - center));
      index[k] = it->second;
    }
    const auto &a = points[index[0]];
    if ((points[index[1]] - a).cross(points[index[2]] - a).squaredNorm() > 0)
      faces.emplace_back(index[0], index[1], index[2]);
  }
  if (faces.empty())
    return false;
  solid_ = ClosedFaces(faces);
  has_solid_ = std::find(solid_.begin(), solid_.end(), true) != solid_.end();
  return tree_.beginModel(faces.size(), points.size()) == 0 &&
         tree_.addSubModel(points, faces) == 0 && tree_.endModel() == 0;
}

Vec SceneMesh::HalfSize() const {
  const auto &box = tree_.getBV(0).bv;
  return box.max_.cwiseMax(-box.min_).array() + padding_;
}

bool SceneMesh::Contains(const Vec &point) const noexcept {
  bool inside = false;
  return Query(0, point, inside, nullptr) || inside;
}

bool SceneMesh::TouchesVoxel(const Vec &point, const Eigen::Matrix3d &cell_to_local,
                             double half) const noexcept {
  const Voxel voxel{cell_to_local, cell_to_local.cwiseAbs().rowwise().sum() * half, half};
  bool inside = false;
  return Query(0, point, inside, &voxel) || inside;
}

bool SceneMesh::Query(unsigned node, const Vec &p,
                      bool &inside, const Voxel *voxel) const noexcept {
  const auto &n = tree_.getBV(node);
  const auto &box = n.bv;
  const bool ray = has_solid_ && p.x() <= box.max_.x() &&
                   p.y() >= box.min_.y() && p.y() <= box.max_.y() &&
                   p.z() >= box.min_.z() && p.z() <= box.max_.z();
  const double limit = padding_ * padding_;
  const Vec separation = (box.min_ - p).cwiseMax(p - box.max_);
  const bool near = voxel ? (separation.array() <= voxel->extent.array()).all()
                          : separation.cwiseMax(0.).squaredNorm() <= limit;
  if (!near && !ray)
    return false;
  if (!n.isLeaf())
    return Query(n.leftChild(), p, inside, voxel) ||
           Query(n.rightChild(), p, inside, voxel);
  const auto i = n.primitiveId();
  const auto &t = (*tree_.tri_indices)[i];
  const auto &v = *tree_.vertices;
  const auto &a = v[t[0]], &b = v[t[1]], &c = v[t[2]];
  if (near && voxel) {
    const auto to_cell = voxel->cell_to_local.transpose();
    if (TouchesTriangle(to_cell * (a - p), to_cell * (b - p), to_cell * (c - p), voxel->half))
      return true;
  } else if (near) {
    const double d = coal::Project::projectTriangle(a, b, c, p).sqr_distance;
    if (d >= 0 && d <= limit)
      return true;
  }
  if (ray && solid_[i] && Crosses(a - p, b - p, c - p))
    inside = !inside;
  return false;
}
} // namespace manyforge::occupancy_map
