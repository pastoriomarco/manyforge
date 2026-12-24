// The occupancy map's narrow phase (OD-649): Coal's one-hit octree test for
// ordinary rejection, and the exact depth over every occupied leaf near a
// geometry for pairs that need depth, clearance or release evidence.

#include <gtest/gtest.h>

#include <octomap/OcTree.h>

#include <array>
#include <cmath>
#include <memory>
#include <numbers>
#include <utility>
#include <vector>

#include <coal/BVH/BVH_model.h>
#include <coal/octree.h>
#include <coal/shape/geometric_shapes.h>
#include <manyforge_collision/occupancy_map_query.hpp>

namespace {

namespace detail = manyforge::collision::detail;
using detail::OccupancyMapDepthStatus;
using detail::OccupancyMapQueries;

constexpr double kResolution = 0.005;

/// A tree with one hit in each point's voxel: occupied leaves exactly there
/// (OctoMap prunes eight equal siblings into their parent).
std::shared_ptr<const coal::OcTree> tree_of(const std::vector<coal::Vec3s>& points,
                                            const double resolution = kResolution) {
  auto tree = std::make_shared<octomap::OcTree>(resolution);
  for (const auto& point : points) {
    tree->updateNode(octomap::point3d(static_cast<float>(point[0]), static_cast<float>(point[1]),
                                      static_cast<float>(point[2])),
                     true);
  }
  tree->updateInnerOccupancy();
  auto map = std::make_shared<coal::OcTree>(std::shared_ptr<const octomap::OcTree>(tree));
  map->computeLocalAABB();
  return map;
}

/// The centre of the voxel with index (i, j, k).
coal::Vec3s voxel(const int i, const int j, const int k) {
  return {(i + 0.5) * kResolution, (j + 0.5) * kResolution, (k + 0.5) * kResolution};
}

coal::Transform3s at(const coal::Vec3s& translation) {
  return coal::Transform3s(coal::Matrix3s::Identity(), translation);
}

coal::Transform3s about_z(const double angle, const coal::Vec3s& translation) {
  return coal::Transform3s(
      Eigen::AngleAxis<double>(angle, coal::Vec3s::UnitZ()).toRotationMatrix(), translation);
}

struct Bound {
  std::shared_ptr<coal::CollisionGeometry> shape;
  OccupancyMapQueries queries;

  explicit Bound(std::shared_ptr<coal::CollisionGeometry> geometry) : shape(std::move(geometry)) {
    shape->computeLocalAABB();
    const std::vector<std::shared_ptr<const coal::CollisionGeometry>> shapes{shape};
    queries.bind(shapes);
  }
};

/// A 10 x 10 x 2 cm plate. At z = 0.009 its underside is at z = -0.001.
std::shared_ptr<coal::CollisionGeometry> plate() {
  return std::make_shared<coal::Box>(0.1, 0.1, 0.02);
}
constexpr double kPlateZ = 0.009;

/// Two leaves under the plate: one 1 mm into it (top at z = 0), one wholly
/// inside it, its underside 6 mm above the plate's (top at z = 0.005).
std::vector<coal::Vec3s> shallow_and_deep(const int shallow_x, const int deep_x) {
  return {voxel(shallow_x, 0, -1), voxel(deep_x, 0, 0)};
}

TEST(OccupancyMapQuery, TheDeepestLeafWinsWhicheverIsVisitedFirst) {
  Bound plate_bound(plate());
  for (const auto& [shallow_x, deep_x] : {std::pair{-4, 4}, std::pair{4, -4}}) {
    const auto map = tree_of(shallow_and_deep(shallow_x, deep_x));
    ASSERT_TRUE(plate_bound.queries.collide(0, at({0, 0, kPlateZ}), *map, at({0, 0, 0})));
    const auto depth = plate_bound.queries.depth(0, at({0, 0, kPlateZ}), *map, at({0, 0, 0}), 0.0);
    ASSERT_EQ(depth.status, OccupancyMapDepthStatus::kOk);
    EXPECT_NEAR(depth.distance_m, -0.006, 1e-6);
    // From the plate toward the map: the leaf leaves by moving down.
    EXPECT_NEAR(depth.normal_geometry_to_map[2], -1.0, 1e-6);
  }
  // The shallow leaf alone: 1 mm, either side of a 3 mm depth limit.
  const auto shallow = tree_of({voxel(-4, 0, -1)});
  const auto alone = plate_bound.queries.depth(0, at({0, 0, kPlateZ}), *shallow, at({0, 0, 0}), 0.0);
  ASSERT_EQ(alone.status, OccupancyMapDepthStatus::kOk);
  EXPECT_NEAR(alone.distance_m, -0.001, 1e-6);
}

TEST(OccupancyMapQuery, MapAndGeometryPosesAreHonoured) {
  Bound plate_bound(plate());
  // The same two leaves in the world, in a map frame turned a quarter about
  // z and moved; the plate turned and moved with it in the world.
  const auto map_pose = about_z(std::numbers::pi / 2.0, {0.5, -0.3, 0.1});
  std::vector<coal::Vec3s> in_map;
  for (const auto& world : shallow_and_deep(-4, 4)) {
    in_map.push_back(map_pose.inverseTransform(world + coal::Vec3s(0.5, -0.3, 0.1)));
  }
  const auto map = tree_of(in_map);
  const auto plate_pose = about_z(std::numbers::pi / 4.0, {0.5, -0.3, 0.1 + kPlateZ});
  ASSERT_TRUE(plate_bound.queries.collide(0, plate_pose, *map, map_pose));
  const auto depth = plate_bound.queries.depth(0, plate_pose, *map, map_pose, 0.0);
  ASSERT_EQ(depth.status, OccupancyMapDepthStatus::kOk);
  EXPECT_NEAR(depth.distance_m, -0.006, 1e-6);
  EXPECT_NEAR(depth.normal_geometry_to_map[2], -1.0, 1e-6);
}

TEST(OccupancyMapQuery, APrunedLeafCountsAtItsOwnSize) {
  // Eight sibling voxels prune into one 1 cm leaf spanning z 0..0.01.
  std::vector<coal::Vec3s> cube;
  for (int i = 0; i < 2; ++i)
    for (int j = 0; j < 2; ++j)
      for (int k = 0; k < 2; ++k) cube.push_back(voxel(i, j, k));
  const auto map = tree_of(cube);
  const auto* root = map->getRoot();
  ASSERT_NE(root, nullptr);
  ASSERT_LT(map->getTree()->getNumLeafNodes(), 8U);

  Bound plate_bound(plate());
  // The plate's underside 1 mm below the pruned leaf's top.
  const auto pose = at({0, 0, 0.009 + 0.01});
  const auto depth = plate_bound.queries.depth(0, pose, *map, at({0, 0, 0}), 0.0);
  ASSERT_EQ(depth.status, OccupancyMapDepthStatus::kOk);
  EXPECT_NEAR(depth.distance_m, -0.001, 1e-6);
}

TEST(OccupancyMapQuery, ClearanceIsMeasuredOnlyWithinTheReach) {
  Bound plate_bound(plate());
  // One leaf 2 mm below the plate (top at z = 0, underside at z = 0.002).
  const auto map = tree_of({voxel(0, 0, -1)});
  const auto pose = at({0, 0, 0.012});
  EXPECT_FALSE(plate_bound.queries.collide(0, pose, *map, at({0, 0, 0})));
  EXPECT_EQ(plate_bound.queries.depth(0, pose, *map, at({0, 0, 0}), 0.0).status,
            OccupancyMapDepthStatus::kNoLeafWithinReach);
  EXPECT_EQ(plate_bound.queries.depth(0, pose, *map, at({0, 0, 0}), 0.0015).status,
            OccupancyMapDepthStatus::kNoLeafWithinReach);
  const auto within = plate_bound.queries.depth(0, pose, *map, at({0, 0, 0}), 0.003);
  ASSERT_EQ(within.status, OccupancyMapDepthStatus::kOk);
  EXPECT_NEAR(within.distance_m, 0.002, 1e-6);

  // A 3 mm security margin makes the collision test see it; 1 mm does not.
  plate_bound.queries.set_security_margin(0, 0.003);
  EXPECT_TRUE(plate_bound.queries.collide(0, pose, *map, at({0, 0, 0})));
  plate_bound.queries.set_security_margin(0, 0.001);
  EXPECT_FALSE(plate_bound.queries.collide(0, pose, *map, at({0, 0, 0})));
}

TEST(OccupancyMapQuery, MoreLeavesThanTheCapAreInconclusive) {
  // A checkerboard (no two siblings alike, so nothing prunes) of more than
  // the cap's occupied leaves under a large plate.
  std::vector<coal::Vec3s> points;
  for (int i = -12; i < 12; ++i)
    for (int j = -12; j < 12; ++j)
      for (int k = -16; k < 0; ++k)
        if ((i + j + k) % 2 == 0) points.push_back(voxel(i, j, k));
  ASSERT_GT(points.size(), detail::kOccupancyMapLeafCap);
  // And one leaf far from it, 1 mm into a plate.
  points.push_back(voxel(100, 0, -1));
  const auto map = tree_of(points);

  // Two geometries of one context: the first meets the cap, the second,
  // measured after it on the same storage and solver, has its depth.
  std::shared_ptr<coal::CollisionGeometry> large = std::make_shared<coal::Box>(0.2, 0.2, 0.2);
  std::shared_ptr<coal::CollisionGeometry> small = plate();
  large->computeLocalAABB();
  small->computeLocalAABB();
  OccupancyMapQueries queries;
  const std::vector<std::shared_ptr<const coal::CollisionGeometry>> shapes{large, small};
  queries.bind(shapes);
  EXPECT_EQ(queries.depth(0, at({0, 0, 0.0}), *map, at({0, 0, 0}), 0.0).status,
            OccupancyMapDepthStatus::kLeafCapReached);
  const auto after = queries.depth(1, at({voxel(100, 0, -1)[0], 0, kPlateZ}), *map,
                                   at({0, 0, 0}), 0.0);
  ASSERT_EQ(after.status, OccupancyMapDepthStatus::kOk);
  EXPECT_NEAR(after.distance_m, -0.001, 1e-6);
  // And the first again: still typed, nothing carried over.
  EXPECT_EQ(queries.depth(0, at({0, 0, 0.0}), *map, at({0, 0, 0}), 0.0).status,
            OccupancyMapDepthStatus::kLeafCapReached);
}

/// A closed box surface of half-size `half` around the origin.
std::shared_ptr<coal::CollisionGeometry> shell(const double half) {
  auto mesh = std::make_shared<coal::BVHModel<coal::OBBRSS>>();
  std::vector<coal::Vec3s> vertices;
  for (int corner = 0; corner < 8; ++corner) {
    vertices.emplace_back(corner & 1 ? half : -half, corner & 2 ? half : -half,
                          corner & 4 ? half : -half);
  }
  const std::vector<coal::Triangle> triangles{
      {0, 2, 1}, {1, 2, 3}, {4, 5, 6}, {5, 7, 6}, {0, 1, 4}, {1, 5, 4},
      {2, 6, 3}, {3, 6, 7}, {0, 4, 2}, {2, 4, 6}, {1, 3, 5}, {3, 7, 5}};
  mesh->beginModel();
  mesh->addSubModel(vertices, triangles);
  mesh->endModel();
  return mesh;
}

TEST(OccupancyMapQuery, AMeshIsItsSurfaceAndAPrimitiveOrHullIsSolid) {
  // One voxel wholly inside a 6 cm closed shell, touching none of its faces.
  const auto map = tree_of({voxel(0, 0, 0)});
  Bound surface(shell(0.03));
  EXPECT_FALSE(surface.queries.collide(0, at({0, 0, 0}), *map, at({0, 0, 0})));
  const auto depth = surface.queries.depth(0, at({0, 0, 0}), *map, at({0, 0, 0}), 0.0);
  EXPECT_EQ(depth.status, OccupancyMapDepthStatus::kNoLeafWithinReach);

  Bound solid(std::make_shared<coal::Box>(0.06, 0.06, 0.06));
  EXPECT_TRUE(solid.queries.collide(0, at({0, 0, 0}), *map, at({0, 0, 0})));

  const auto* mesh = dynamic_cast<const coal::BVHModelBase*>(surface.shape.get());
  ASSERT_NE(mesh, nullptr);
  auto points = mesh->vertices;
  std::shared_ptr<coal::CollisionGeometry> hull(
      coal::ConvexBase::convexHull(points, mesh->num_vertices, false, nullptr));
  Bound convex(hull);
  EXPECT_TRUE(convex.queries.collide(0, at({0, 0, 0}), *map, at({0, 0, 0})));
}

/// A closed 10 x 10 x 2 cm box surface whose triangles are added in `order`
/// (indices into its 12 triangles, two per face: +x, -x, +y, -y, +z, -z).
std::shared_ptr<coal::CollisionGeometry> box_surface(const std::array<int, 12>& order) {
  constexpr double kHalf[3] = {0.05, 0.05, 0.01};
  // Corner c: x sign bit 2, y bit 1, z bit 0.
  const auto corner = [&](const int c) {
    return coal::Vec3s(c & 4 ? kHalf[0] : -kHalf[0], c & 2 ? kHalf[1] : -kHalf[1],
                       c & 1 ? kHalf[2] : -kHalf[2]);
  };
  // Each face's outward counter-clockwise quad, split into (a, b, c) and
  // (a, c, d).
  constexpr int kQuads[6][4] = {{4, 6, 7, 5}, {0, 1, 3, 2}, {2, 3, 7, 6},
                                {0, 4, 5, 1}, {1, 5, 7, 3}, {0, 2, 6, 4}};
  std::array<std::array<int, 3>, 12> triangles{};
  for (int face = 0; face < 6; ++face) {
    const auto& q = kQuads[face];
    triangles[2 * face] = {q[0], q[1], q[2]};
    triangles[2 * face + 1] = {q[0], q[2], q[3]};
  }
  auto mesh = std::make_shared<coal::BVHModel<coal::OBBRSS>>();
  mesh->beginModel(12, 36);
  for (const int index : order) {
    const auto& t = triangles[index];
    mesh->addTriangle(corner(t[0]), corner(t[1]), corner(t[2]));
  }
  mesh->endModel();
  return mesh;
}

TEST(OccupancyMapQuery, WithinOneVoxelAMeshMayReportTheShallowerFace) {
  // A characterization of the pinned library (Coal 3.0.3), not a property
  // the engine promises: a mesh's depth is not independent of its triangle
  // order. OD-649 kept the engine's ordinary geometry-against-box depth for
  // the map, as for every object. One voxel
  // crossing the top face 0.5 mm and the +x face 2 mm of the same closed
  // mesh. Coal's mesh-against-box distance stops at a face once the bounding
  // volumes left cannot beat it, so which face it reports depends on the
  // mesh's bounding-volume tree, here on the order its triangles were added:
  // added as listed (and reversed, which builds the same tree) the 0.5 mm top
  // face; rotated by one, the 2 mm +x face. A 1 mm depth limit lies between:
  // the first passes it. Values measured with Coal 3.0.3.
  const auto map = tree_of({voxel(10, 0, 1)});  // Centre (0.0525, 0.0025, 0.0075).
  const auto pose = at({0.002, 0.0025, -0.0005});
  constexpr double kLimit = -0.001;
  const std::array<int, 12> listed{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
  const std::array<int, 12> reversed{11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
  const std::array<int, 12> rotated{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0};
  for (const auto& order : {listed, reversed}) {
    Bound surface(box_surface(order));
    ASSERT_TRUE(surface.queries.collide(0, pose, *map, at({0, 0, 0})));
    const auto depth = surface.queries.depth(0, pose, *map, at({0, 0, 0}), 0.0);
    ASSERT_EQ(depth.status, OccupancyMapDepthStatus::kOk);
    EXPECT_NEAR(depth.distance_m, -0.0005, 1e-6);
    EXPECT_NEAR(std::abs(depth.normal_geometry_to_map[2]), 1.0, 1e-6);
    EXPECT_GT(depth.distance_m, kLimit);
  }
  Bound surface(box_surface(rotated));
  const auto depth = surface.queries.depth(0, pose, *map, at({0, 0, 0}), 0.0);
  ASSERT_EQ(depth.status, OccupancyMapDepthStatus::kOk);
  EXPECT_NEAR(depth.distance_m, -0.002, 1e-6);
  EXPECT_NEAR(std::abs(depth.normal_geometry_to_map[0]), 1.0, 1e-6);
  EXPECT_LT(depth.distance_m, kLimit);
}

}  // namespace
