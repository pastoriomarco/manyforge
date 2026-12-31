#pragma once

#include "manyforge_occupancy_map/occupancy_map.hpp"

#include <Eigen/Geometry>

#include <array>
#include <memory>
#include <span>
#include <vector>

namespace manyforge::occupancy_map {
class SceneMesh;

// Prepared once per stamped cloud. No borrowed geometry survives Prepare().
class SelfFilter {
public:
  [[nodiscard]] bool Prepare(std::span<const Body> bodies, double padding_m,
                             double scale);
  [[nodiscard]] bool Contains(const Point &point) const noexcept;
  // Scene bodies only, prepared without sensor padding or scale.
  [[nodiscard]] bool TouchesVoxel(std::size_t index, const Point &centre, double half) const;
  [[nodiscard]] bool ContainsBody(std::size_t index,
                                   const Point &point) const noexcept;
  [[nodiscard]] std::span<const std::array<Point, 2>> Bounds() const noexcept {
    return bounds_;
  }

private:
  friend struct SelfFilterTestAccess;
  struct PreparedHull {
    std::shared_ptr<const void> identity;
    std::vector<Point> vertices;
    std::vector<std::array<std::uint32_t, 3>> triangles;
    double padding_m, scale;
    Eigen::Vector3d center;
    Eigen::Vector3d half_size = Eigen::Vector3d::Zero();
    double radius_squared = 0.0;
    std::vector<Eigen::Hyperplane<double, 3>> planes;

    bool Matches(const Mesh &mesh) const;
    bool Build(const Mesh &mesh);
  };
  enum class Kind { kBox, kSphere, kCylinder, kHull };
  struct Mask {
    Kind kind = Kind::kBox;
    Eigen::Vector3d center;
    Eigen::Matrix3d cell_to_local;
    Eigen::Vector3d half_size = Eigen::Vector3d::Zero();
    double radius_squared = 0.0;
    std::shared_ptr<const PreparedHull> hull;
    std::shared_ptr<const SceneMesh> scene;
    bool Contains(const Eigen::Vector3d &cell) const noexcept;
  };
  std::shared_ptr<const PreparedHull>
  PrepareHull(const Mesh &mesh, double padding_m, double scale);
  bool PrepareMasks(std::span<const Body> bodies, double padding_m,
                    double scale);
  std::vector<Mask> masks_;
  std::vector<Mask> previous_;
  std::vector<std::array<Point, 2>> bounds_;
};

} // namespace manyforge::occupancy_map
