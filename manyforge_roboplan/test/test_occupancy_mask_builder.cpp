// OccupancyMaskBuilder (OD-649): the map's mask of each published collision
// world, from the retained model's real geometry, in published TF frames.

#include <manyforge_roboplan/occupancy_mask_builder.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <gtest/gtest.h>

#include <stdlib.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <variant>

namespace manyforge::roboplan_backend {
namespace {

using collision::ManyForgeCollisionEngine;

std::string CubeObj(const double half) {
  std::ostringstream out;
  for (int corner = 0; corner < 8; ++corner)
    out << "v " << (corner & 1 ? half : -half) << ' ' << (corner & 2 ? half : -half) << ' '
        << (corner & 4 ? half : -half) << '\n';
  for (const auto &face : std::vector<std::array<int, 3>>{
           {0, 2, 1}, {1, 2, 3}, {4, 5, 6}, {5, 7, 6}, {0, 1, 4}, {1, 5, 4},
           {2, 6, 3}, {3, 6, 7}, {0, 4, 2}, {2, 4, 6}, {1, 3, 5}, {3, 7, 5}})
    out << "f " << face[0] + 1 << ' ' << face[1] + 1 << ' ' << face[2] + 1 << '\n';
  return out.str();
}

/// A cell frame `cell`, an arm link with two collision shapes (a box offset
/// along x, a sphere) on a prismatic joint, and a gripper link with a mesh.
class Rig {
 public:
  Rig() {
    auto pattern = (std::filesystem::temp_directory_path() / "occupancy-mask-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) throw std::runtime_error("no temp dir");
    root_ = pattern;
    std::ofstream(root_ / "cube.obj") << CubeObj(0.03);
    std::ofstream(root_ / "robot.urdf") << R"(<robot name="robot"><link name="cell"/>
      <link name="arm_link">
        <collision><origin xyz="0.1 0 0"/><geometry><box size="0.1 0.2 0.3"/></geometry></collision>
        <collision><geometry><sphere radius="0.05"/></geometry></collision></link>
      <link name="gripper_link"><collision><geometry><mesh filename=")"
                                        << (root_ / "cube.obj").string() << R"("/></geometry></collision></link>
      <joint name="joint" type="prismatic"><parent link="cell"/><child link="arm_link"/>
      <axis xyz="0 0 1"/><limit lower="-1" upper="1" effort="1" velocity="1"/></joint>
      <joint name="mount" type="fixed"><parent link="arm_link"/><child link="gripper_link"/>
      <origin xyz="0 0 0.4"/></joint></robot>)";
    std::ofstream(root_ / "robot.srdf")
        << R"(<robot name="robot"><group name="arm"><joint name="joint"/></group></robot>)";
    shared_ = ManyForgeCollisionEngine::load_shared_model("robot", root_ / "robot.urdf",
                                                          root_ / "robot.srdf", {}, "arm");
    const core::ControllableComponentId arm("arm");
    const core::ModelInstanceId model("arm.model");
    const core::ModelRevision revision("r1");
    RetainedCollisionModelMapInput input{core::RetainedBundleId("bundle"),
                                         core::GraphRevision("graph"),
                                         core::CellId("cell"),
                                         "cell",
                                         {{arm, model, revision, core::CollisionBodyRoleId("link"), 0U,
                                           "arm_link"},
                                          {arm, model, revision,
                                           core::CollisionBodyRoleId("gripper"), 0U,
                                           "gripper_link"}},
                                         {{arm, model, revision, core::FrameRoleId("base"), "cell"}},
                                         {"joint"},
                                         {}};
    projector_.emplace(RetainedCollisionWorldProjector::create(shared_, std::move(input)));
  }
  ~Rig() { std::filesystem::remove_all(root_); }
  Rig(const Rig &) = delete;
  Rig &operator=(const Rig &) = delete;

  [[nodiscard]] const RetainedCollisionWorldProjector &projector() const { return *projector_; }
  [[nodiscard]] const ManyForgeCollisionEngine::SharedModelPtr &shared() const { return shared_; }

  /// The published frames of the two links (an arm prefix and the source
  /// names, as the arm's robot_state_publisher publishes them).
  [[nodiscard]] static PublishedFrames Frames() {
    return {{"arm_link", "arm/link_1"}, {"gripper_link", "arm/gripper"}};
  }

  /// The projection's component bodies, a carried box on the gripper, a
  /// detached box in the cell and the map's body.
  [[nodiscard]] core::CollisionWorldSnapshot World(const std::uint64_t revision = 7U) const {
    core::CollisionWorldSnapshot world;
    world.revision.revision_id = revision;
    world.bodies = projector().component_projection().component_bodies;
    const auto box = [](const core::CollisionBodyId &id, const core::CollisionOwnerKind kind) {
      core::CollisionGeometryDescriptor geometry;
      geometry.body_id = id;
      geometry.owner_kind = kind;
      geometry.geometry_kind = core::CollisionGeometryKind::kBox;
      geometry.box_dimensions_m = core::Vector3DTO{0.05, 0.05, 0.05};
      return geometry;
    };
    core::CollisionWorldBody carried;
    carried.body_id = "scene/part/shape/0";
    carried.owner_kind = core::CollisionOwnerKind::kSceneResource;
    carried.parent_body_id = GripperBody();
    carried.frame_id = "gripper_link";
    carried.pose.position_m = {0.0, 0.0, 0.08};
    carried.geometries.push_back(box(carried.body_id, carried.owner_kind));
    world.bodies.push_back(carried);
    core::CollisionWorldBody table;
    table.body_id = "scene/table/shape/0";
    table.owner_kind = core::CollisionOwnerKind::kSceneResource;
    table.frame_id = "cell";
    table.pose.position_m = {1.0, 0.0, 0.0};
    table.geometries.push_back(box(table.body_id, table.owner_kind));
    world.bodies.push_back(table);
    core::CollisionWorldBody map;
    map.body_id = core::make_occupancy_collision_body_id(core::ControllableComponentId("map"));
    map.owner_kind = core::CollisionOwnerKind::kOccupancyMap;
    map.frame_id = "cell";
    core::CollisionGeometryDescriptor octree;
    octree.body_id = map.body_id;
    octree.owner_kind = map.owner_kind;
    octree.geometry_kind = core::CollisionGeometryKind::kOcTree;
    map.geometries.push_back(octree);
    world.bodies.push_back(map);
    return world;
  }

  [[nodiscard]] static core::CollisionBodyId ArmBody() {
    return "component/arm/model/arm.model/body/link/collision/0";
  }
  [[nodiscard]] static core::CollisionBodyId GripperBody() {
    return "component/arm/model/arm.model/body/gripper/collision/0";
  }

 private:
  std::filesystem::path root_;
  ManyForgeCollisionEngine::SharedModelPtr shared_;
  std::optional<RetainedCollisionWorldProjector> projector_;
};

const OccupancyMaskBody *Find(const OccupancyMask &mask, const std::string &id) {
  const auto found = std::find_if(mask.bodies.begin(), mask.bodies.end(),
                                  [&](const auto &body) { return body.id == id; });
  return found == mask.bodies.end() ? nullptr : &*found;
}

std::vector<std::string> Ids(const OccupancyMask &mask) {
  std::vector<std::string> ids;
  for (const auto &body : mask.bodies) ids.push_back(body.id);
  std::sort(ids.begin(), ids.end());
  return ids;
}

TEST(OccupancyMaskBuilder, MasksEachRobotGeometryAtItsPoseInItsPublishedFrame) {
  Rig rig;
  OccupancyMaskBuilder builder(rig.projector(), Rig::Frames(), false);
  const auto mask = builder.Build(rig.World(), 42);
  EXPECT_EQ(mask->world_revision, 7U);
  EXPECT_EQ(mask->valid_from_ns, 42);
  EXPECT_FALSE(mask->empty_world);

  // Two shapes on one link: two ids, each with its own local placement.
  const auto *box = Find(*mask, Rig::ArmBody() + "/geometry/0");
  const auto *sphere = Find(*mask, Rig::ArmBody() + "/geometry/1");
  ASSERT_NE(box, nullptr);
  ASSERT_NE(sphere, nullptr);
  EXPECT_EQ(box->role, OccupancyMaskRole::kRobot);
  EXPECT_EQ(box->frame, "arm/link_1");
  EXPECT_NEAR(box->pose_in_frame.position_m.x_m, 0.1, 1e-12);
  const auto *size = std::get_if<OccupancyMaskBox>(&box->shape);
  ASSERT_NE(size, nullptr);
  EXPECT_NEAR(size->size_m.y_m, 0.2, 1e-12);
  EXPECT_EQ(sphere->frame, "arm/link_1");
  EXPECT_NEAR(sphere->pose_in_frame.position_m.x_m, 0.0, 1e-12);
  ASSERT_NE(std::get_if<OccupancyMaskSphere>(&sphere->shape), nullptr);

  // The gripper's mesh, converted once, in its own published frame.
  const auto *gripper = Find(*mask, Rig::GripperBody() + "/geometry/0");
  ASSERT_NE(gripper, nullptr);
  EXPECT_EQ(gripper->frame, "arm/gripper");
  const auto *mesh = std::get_if<std::shared_ptr<const OccupancyMaskMesh>>(&gripper->shape);
  ASSERT_NE(mesh, nullptr);
  ASSERT_NE(*mesh, nullptr);
  EXPECT_GE((*mesh)->vertices.size(), 8U);
  EXPECT_EQ((*mesh)->triangles.size(), 12U);
}

// The links a tool without feedback publishes on TF at its assumed position
// (retained_moved_link_poses): every link the joint moves, in its parent.
TEST(OccupancyMaskBuilder, AJointsMovedLinksArePosedInTheirParentsAtAPosition) {
  Rig rig;
  const auto moved =
      ManyForgeCollisionEngine::retained_moved_link_poses(rig.shared(), "joint", 0.25);
  ASSERT_EQ(moved.size(), 2U);
  const auto find = [&](const std::string &frame) {
    return std::find_if(moved.begin(), moved.end(),
                        [&](const auto &link) { return link.frame_name == frame; });
  };
  const auto arm = find("arm_link");
  ASSERT_NE(arm, moved.end());
  EXPECT_EQ(arm->parent_frame_name, "cell");
  EXPECT_NEAR(arm->parent_from_frame.position_m.z_m, 0.25, 1e-12);
  const auto gripper = find("gripper_link");  // fixed below the moved link
  ASSERT_NE(gripper, moved.end());
  EXPECT_EQ(gripper->parent_frame_name, "arm_link");
  EXPECT_NEAR(gripper->parent_from_frame.position_m.z_m, 0.4, 1e-12);
  EXPECT_TRUE(ManyForgeCollisionEngine::retained_moved_link_poses(rig.shared(), "mount", 0.0)
                  .empty());  // not a scalar joint
}

TEST(OccupancyMaskBuilder, AnAttachedObjectMovesWithTheGripperOnceAndTheMapIsNeverMasked) {
  Rig rig;
  OccupancyMaskBuilder builder(rig.projector(), Rig::Frames(), false);
  const auto mask = builder.Build(rig.World(), 0);
  const auto *part = Find(*mask, "scene/part/shape/0/geometry/0");
  ASSERT_NE(part, nullptr);
  EXPECT_EQ(part->role, OccupancyMaskRole::kAttachment);
  EXPECT_EQ(part->frame, "arm/gripper");
  EXPECT_NEAR(part->pose_in_frame.position_m.z_m, 0.08, 1e-12);
  EXPECT_EQ(std::count(mask->required_ids.begin(), mask->required_ids.end(),
                       "scene/part/shape/0/geometry/0"),
            1);
  for (const auto &id : mask->required_ids) EXPECT_EQ(id.rfind("occupancy/", 0), std::string::npos);
}

TEST(OccupancyMaskBuilder, MasksASceneObjectOnlyWhenTheMapMasksThem) {
  Rig rig;
  OccupancyMaskBuilder without(rig.projector(), Rig::Frames(), false);
  const auto unmasked = without.Build(rig.World(), 0);
  EXPECT_EQ(Find(*unmasked, "scene/table/shape/0/geometry/0"), nullptr);
  EXPECT_FALSE(std::binary_search(unmasked->required_ids.begin(), unmasked->required_ids.end(),
                                  "scene/table/shape/0/geometry/0"));

  OccupancyMaskBuilder with(rig.projector(), Rig::Frames(), true);
  const auto masked = with.Build(rig.World(), 0);
  const auto *table = Find(*masked, "scene/table/shape/0/geometry/0");
  ASSERT_NE(table, nullptr);
  EXPECT_EQ(table->role, OccupancyMaskRole::kSceneObject);
  // The cell frame is published under its compiled name.
  EXPECT_EQ(table->frame, "cell");
  EXPECT_NEAR(table->pose_in_frame.position_m.x_m, 1.0, 1e-12);
}

TEST(OccupancyMaskBuilder, RequiresExactlyTheBodiesItGivesSortedAndUnique) {
  Rig rig;
  OccupancyMaskBuilder builder(rig.projector(), Rig::Frames(), true);
  const auto mask = builder.Build(rig.World(), 0);
  EXPECT_TRUE(std::is_sorted(mask->required_ids.begin(), mask->required_ids.end()));
  EXPECT_EQ(std::adjacent_find(mask->required_ids.begin(), mask->required_ids.end()),
            mask->required_ids.end());
  EXPECT_EQ(Ids(*mask), mask->required_ids);
}

TEST(OccupancyMaskBuilder, AnUnpreparedSceneMeshStaysRequiredWithoutABody) {
  Rig rig;
  OccupancyMaskBuilder builder(rig.projector(), Rig::Frames(), true);
  auto world = rig.World();
  auto &table = world.bodies[world.bodies.size() - 2U];
  table.geometries.front().geometry_kind = core::CollisionGeometryKind::kTriangleMesh;
  table.geometries.front().source_uri = "package://cell/table.obj";
  table.geometries.front().source_hash = "sha256:" + std::string(64U, 'a');
  const auto mask = builder.Build(world, 0);
  // The map refuses it as incomplete: nothing is integrated (fail closed).
  EXPECT_TRUE(std::binary_search(mask->required_ids.begin(), mask->required_ids.end(),
                                 "scene/table/shape/0/geometry/0"));
  EXPECT_EQ(Find(*mask, "scene/table/shape/0/geometry/0"), nullptr);
}

TEST(OccupancyMaskBuilder, RefusesALinkWithoutAPublishedFrame) {
  Rig rig;
  auto frames = Rig::Frames();
  frames.erase("gripper_link");
  try {
    OccupancyMaskBuilder builder(rig.projector(), std::move(frames), false);
    FAIL() << "a link without a published frame was accepted";
  } catch (const core::ProblemError &error) {
    EXPECT_EQ(error.problem().problem, core::ProblemKind::missing);
    EXPECT_EQ(error.problem().path, "occupancy_mask.frames[gripper_link]");
  }
}

TEST(OccupancyMaskBuilder, RebuildsReuseTheConvertedGeometry) {
  Rig rig;
  OccupancyMaskBuilder builder(rig.projector(), Rig::Frames(), false);
  const auto first = builder.Build(rig.World(7U), 0);
  const auto second = builder.Build(rig.World(8U), 0);
  const auto id = Rig::GripperBody() + "/geometry/0";
  const auto *before = Find(*first, id);
  const auto *after = Find(*second, id);
  ASSERT_NE(before, nullptr);
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(std::get<std::shared_ptr<const OccupancyMaskMesh>>(before->shape).get(),
            std::get<std::shared_ptr<const OccupancyMaskMesh>>(after->shape).get());
  EXPECT_EQ(second->world_revision, 8U);
}

}  // namespace
}  // namespace manyforge::roboplan_backend
