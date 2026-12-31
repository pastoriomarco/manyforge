#pragma once

#include "manyforge_occupancy_map/occupancy_map.hpp"
#include <coal/BV/AABB.h>
#include <coal/BVH/BVH_model.h>

namespace manyforge::occupancy_map {
// Immutable in body coordinates after Build. Queries allocate no storage.
class SceneMesh {
public:
  bool Build(const Mesh &mesh, const Eigen::Vector3d &center, double scale,
             double padding);
  bool Contains(const Eigen::Vector3d &point) const noexcept;
  bool TouchesVoxel(const Eigen::Vector3d &point,
                    const Eigen::Matrix3d &cell_to_local, double half) const noexcept;
  Eigen::Vector3d HalfSize() const;

private:
  struct Voxel {
    const Eigen::Matrix3d &cell_to_local;
    Eigen::Vector3d extent;
    double half;
  };
  bool Query(unsigned node, const Eigen::Vector3d &point,
             bool &inside, const Voxel *voxel) const noexcept;
  coal::BVHModel<coal::AABB> tree_;
  std::vector<bool> solid_;
  bool has_solid_ = false;
  double padding_ = 0;
};
} // namespace manyforge::occupancy_map
