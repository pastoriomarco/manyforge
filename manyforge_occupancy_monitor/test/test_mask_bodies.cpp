#include <gtest/gtest.h>

#include "occupancy_test_support.hpp"

#include <cstdio>
#include <string>
#include <variant>

namespace manyforge::occupancy_monitor {
namespace {

using roboplan_backend::OccupancyMask;
using roboplan_backend::OccupancyMaskBody;
using roboplan_backend::OccupancyMaskRefusal;
using roboplan_backend::OccupancyMaskRole;

std::shared_ptr<const roboplan_backend::OccupancyMaskMesh> Tetrahedron() {
  auto mesh = std::make_shared<roboplan_backend::OccupancyMaskMesh>();
  mesh->vertices = {{0, 0, 0}, {0.1, 0, 0}, {0, 0.1, 0}, {0, 0, 0.1}};
  mesh->triangles = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
  return mesh;
}

/// Robot link a (sphere), link b (cylinder), link a again (mesh, not
/// adjacent), a scene box in the map frame.
OccupancyMask World() {
  OccupancyMask mask;
  mask.world_revision = 4;
  mask.required_ids = {"a/0", "a/1", "b/0", "scene/box"};
  mask.bodies.push_back(
      {"a/0", OccupancyMaskRole::kRobot, "a", {}, roboplan_backend::OccupancyMaskSphere{0.05}});
  mask.bodies.push_back({"b/0", OccupancyMaskRole::kTool, "b", {},
                         roboplan_backend::OccupancyMaskCylinder{0.03, 0.2}});
  mask.bodies.push_back(
      {"a/1", OccupancyMaskRole::kAttachment, "a", {{0, 0, 0.1}, {}}, Tetrahedron()});
  mask.bodies.push_back({"scene/box", OccupancyMaskRole::kSceneObject, "world", {{1, 0, 0}, {}},
                         roboplan_backend::OccupancyMaskBox{{0.2, 0.2, 0.2}}});
  return mask;
}

/// `count` spheres, each with its own id (sorted) and frame `frame(i)`.
template <class Frame>
OccupancyMask Spheres(const std::size_t count, Frame frame) {
  OccupancyMask mask;
  for (std::size_t body = 0; body != count; ++body) {
    char id[16];
    std::snprintf(id, sizeof(id), "s%06zu", body);
    mask.required_ids.emplace_back(id);
    mask.bodies.push_back(
        {id, OccupancyMaskRole::kRobot, frame(body), {}, roboplan_backend::OccupancyMaskSphere{0.01}});
  }
  return mask;
}

TEST(OccupancyMask, KeepsEveryShapeAndLooksUpEachFrameOnce) {
  test::FakeTransforms transforms;
  transforms.poses["a"] = core::Pose3DTO{{0.5, 0, 0}, {}};
  transforms.poses["b"] = core::Pose3DTO{{0, 0.5, 0}, {}};
  const auto mask = World();
  FramePoses poses;
  std::vector<occupancy_map::Body> bodies;
  ASSERT_TRUE(AssembleMaskBodies(mask, true, transforms, "world", 7, poses, bodies));
  EXPECT_EQ(transforms.lookups, 2);  // a and b; the map frame needs none
  ASSERT_EQ(bodies.size(), 4U);
  EXPECT_TRUE(std::holds_alternative<occupancy_map::Sphere>(bodies[0].shape));
  EXPECT_TRUE(std::holds_alternative<occupancy_map::Cylinder>(bodies[1].shape));
  const auto &mesh = std::get<occupancy_map::Mesh>(bodies[2].shape);
  EXPECT_EQ(mesh.vertices.size(), 4U);
  EXPECT_EQ(mesh.triangles.size(), 4U);
  EXPECT_NE(mesh.identity, nullptr);
  EXPECT_DOUBLE_EQ(bodies[2].pose.position_m.z_m, 0.1);
  EXPECT_DOUBLE_EQ(bodies[2].pose.position_m.x_m, 0.5);
  EXPECT_TRUE(bodies[0].robot_body);
  EXPECT_FALSE(bodies[3].robot_body);
}

TEST(OccupancyMask, ImmediateClearUsesOnlySceneObjectsInTheMapFrame) {
  auto mask = World();
  mask.bodies.push_back({"scene/other", OccupancyMaskRole::kSceneObject, "link", {},
                         roboplan_backend::OccupancyMaskSphere{0.05}});
  std::vector<occupancy_map::Body> bodies;
  FixedSceneBodies(mask, "world", bodies);
  ASSERT_EQ(bodies.size(), 1U);
  EXPECT_FALSE(bodies.front().robot_body);
  EXPECT_DOUBLE_EQ(bodies.front().pose.position_m.x_m, 1.0);
}

TEST(OccupancyMask, LeavesSceneObjectsOutWhenTheSettingIsOff) {
  test::FakeTransforms transforms;
  transforms.poses["a"] = core::Pose3DTO{};
  transforms.poses["b"] = core::Pose3DTO{};
  FramePoses poses;
  std::vector<occupancy_map::Body> bodies;
  ASSERT_TRUE(AssembleMaskBodies(World(), false, transforms, "world", 7, poses, bodies));
  EXPECT_EQ(bodies.size(), 3U);
}

TEST(OccupancyMask, AMissingFrameFailsTheImage) {
  test::FakeTransforms transforms;
  transforms.poses["a"] = core::Pose3DTO{};
  FramePoses poses;
  std::vector<occupancy_map::Body> bodies;
  std::string missing;
  EXPECT_FALSE(AssembleMaskBodies(World(), true, transforms, "world", 7, poses, bodies, &missing));
  EXPECT_EQ(missing, "b");
  EXPECT_TRUE(bodies.empty());
}

TEST(OccupancyMask, CoversExactlyTheRequiredIdsEachOnce) {
  EXPECT_EQ(CheckMask(World()), OccupancyMaskRefusal::kNone);
  auto missing = World();
  missing.bodies.pop_back();  // the scene box masking requires
  EXPECT_EQ(CheckMask(missing), OccupancyMaskRefusal::kIncomplete);
  auto extra = World();
  extra.bodies.back().id = "scene/other";
  EXPECT_EQ(CheckMask(extra), OccupancyMaskRefusal::kIncomplete);
  auto twice = World();
  twice.bodies[1].id = "a/0";  // replaces b/0
  EXPECT_EQ(CheckMask(twice), OccupancyMaskRefusal::kDuplicate);
  auto unsorted = World();
  std::swap(unsorted.required_ids[0], unsorted.required_ids[1]);
  EXPECT_EQ(CheckMask(unsorted), OccupancyMaskRefusal::kDuplicate);
}

TEST(OccupancyMask, IsEmptyOnlyForAnEmptyWorld) {
  OccupancyMask defaulted;
  EXPECT_EQ(CheckMask(defaulted), OccupancyMaskRefusal::kIncomplete);
  OccupancyMask empty;
  empty.empty_world = true;
  EXPECT_EQ(CheckMask(empty), OccupancyMaskRefusal::kNone);
  auto not_empty = World();
  not_empty.empty_world = true;
  EXPECT_EQ(CheckMask(not_empty), OccupancyMaskRefusal::kIncomplete);
}

TEST(OccupancyMask, IsCheckedAgainstItsBoundsAndItsGeometry) {
  auto bad_index = World();
  auto mesh = std::make_shared<roboplan_backend::OccupancyMaskMesh>(*Tetrahedron());
  mesh->triangles.push_back({0, 1, 9});
  bad_index.bodies[2].shape = std::shared_ptr<const roboplan_backend::OccupancyMaskMesh>(mesh);
  EXPECT_EQ(CheckMask(bad_index), OccupancyMaskRefusal::kInvalidGeometry);
  auto flat = World();
  flat.bodies[0].shape = roboplan_backend::OccupancyMaskSphere{0.0};
  EXPECT_EQ(CheckMask(flat), OccupancyMaskRefusal::kInvalidGeometry);
  EXPECT_EQ(CheckMask(Spheres(roboplan_backend::kMaxOccupancyMaskBodies + 1,
                              [](std::size_t) { return std::string("a"); })),
            OccupancyMaskRefusal::kTooManyBodies);
  EXPECT_EQ(CheckMask(Spheres(roboplan_backend::kMaxOccupancyMaskFrames + 1,
                              [](std::size_t body) { return "f" + std::to_string(body); })),
            OccupancyMaskRefusal::kTooManyBodies);
}

TEST(OccupancyMask, CountsASharedMeshOnce) {
  auto big = std::make_shared<roboplan_backend::OccupancyMaskMesh>();
  big->vertices.assign(roboplan_backend::kMaxOccupancyMaskMeshVertices * 3 / 4,
                       core::Vector3DTO{0.0, 0.0, 0.0});
  big->vertices[1] = {0.1, 0, 0};
  big->vertices[2] = {0, 0.1, 0};
  big->triangles = {{0, 1, 2}};
  auto shared = Spheres(3, [](std::size_t) { return std::string("a"); });
  for (auto &body : shared.bodies)
    body.shape = std::shared_ptr<const roboplan_backend::OccupancyMaskMesh>(big);
  EXPECT_EQ(CheckMask(shared), OccupancyMaskRefusal::kNone);
  auto copies = shared;
  copies.bodies[1].shape = std::make_shared<const roboplan_backend::OccupancyMaskMesh>(*big);
  EXPECT_EQ(CheckMask(copies), OccupancyMaskRefusal::kMeshTooLarge);
}

}  // namespace
}  // namespace manyforge::occupancy_monitor
