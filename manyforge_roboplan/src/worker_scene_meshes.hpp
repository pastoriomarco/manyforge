#pragma once

#include <array>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

#include <Eigen/Core>
#include <roboplan/core/geometry_wrappers.hpp>

namespace manyforge::roboplan_backend {

// Local to one scene build. Each body has already verified its own descriptor.
// Only the mesh is shared; names, placements and collision pairs belong to Scene.
class WorkerSceneMeshes {
 public:
  [[nodiscard]] std::pair<const roboplan::Mesh&, bool> load(
      const std::string& digest, const Eigen::Vector3d& scale,
      const std::filesystem::path& verified_path) {
    // Construct the BVH in place only on a miss, while the descriptor is open.
    const auto [it, built] = meshes_.try_emplace(
        Key{digest, {scale.x(), scale.y(), scale.z()}}, verified_path, scale);
    return {it->second, built};
  }

 private:
  using Key = std::pair<std::string, std::array<double, 3>>;
  std::map<Key, roboplan::Mesh> meshes_;
};

}  // namespace manyforge::roboplan_backend
