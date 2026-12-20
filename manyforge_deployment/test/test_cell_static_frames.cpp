// The cell's static transforms the execution host publishes on /tf_static
// (OD-471 F1, spec 100 §6.8 "Cell frames").
//
// - A root component hangs from the cell frame at its root pose, under its
//   frame prefix; one with its own process publishes the rest itself.
// - A root component without one (a fixed camera, a fixture) gets its fixed
//   links, offset frames and mounts published here.
// - Every example: every root component has its one cell → root transform.
// - A root pose edit changes this set and no component spec (no restart).
#include <gtest/gtest.h>

#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/cell_graph_codec.hpp>
#include <manyforge_deployment/cell_static_frames.hpp>
#include <manyforge_deployment/component_spec.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/runtime_profile_codec.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_core/types/retained_product.hpp>

#include "component_static_frames_internal.hpp"
#include "frame_publisher_internal.hpp"
#include "content_identity_internal.hpp"
#include "ros2_control_execution_runtime_unit_internal.hpp"
#include "verified_retained_bundle_internal.hpp"

namespace manyforge::deployment {
namespace {

namespace core = manyforge::core;
namespace host_contract = ros2_control_execution_runtime_contract;
using Array = CanonicalValue::Array;
using Object = CanonicalValue::Object;

constexpr const char *kCell = "mf1_cell_fixture";

[[nodiscard]] OccurrenceSymbolRewrite Link(const std::string &model, const std::string &source,
                                           const std::string &compiled) {
  return {{core::ModelInstanceId(model), OccurrenceSymbolKind::kLink, "", source}, compiled};
}

[[nodiscard]] CompositionFixedConnection Anchor(const std::string &component,
                                                const std::string &model,
                                                const std::string &compiled_root,
                                                const core::PlacementPoseDTO &pose) {
  return {CompositionDirectComponentAnchor{core::ControllableComponentId(component),
                                           core::ModelInstanceId(model), pose},
          "anchor_" + component, kCell, compiled_root, pose};
}

[[nodiscard]] core::ModelInstanceDTO Instance(const std::string &model, const std::string &asset) {
  return {core::ModelInstanceId(model), core::ModelAssetId(asset), core::ModelRevision("1.0.0"),
          std::nullopt, {}};
}

void ExpectPose(const core::PlacementPoseDTO &actual, const core::PlacementPoseDTO &expected) {
  for (std::size_t i = 0; i < 3U; ++i) EXPECT_NEAR(actual.position_m[i], expected.position_m[i], 1e-12);
  for (std::size_t i = 0; i < 4U; ++i)
    EXPECT_NEAR(actual.orientation_xyzw[i], expected.orientation_xyzw[i], 1e-12);
}

const core::PlacementPoseDTO kTilted{{0.4, -0.25, 0.1}, {0.0, 0.0, 0.38268343236508984, 0.9238795325112867}};

TEST(CellStaticFrames, ControllerProfileDoesNotMakeANoOutputToolPublishFrames) {
  const auto configuration = CanonicalValue(Object{
      {"controller_profiles", CanonicalValue(Array{
          CanonicalValue(Object{{"controllable_component_id", CanonicalValue("quiet")}}),
          CanonicalValue(Object{{"controllable_component_id", CanonicalValue("output")}}),
      })},
      {"gripper_target_configurations", CanonicalValue(Array{
          CanonicalValue(Object{{"controllable_component_id", CanonicalValue("quiet")},
                                {"output_mode", CanonicalValue("none")}}),
          CanonicalValue(Object{{"controllable_component_id", CanonicalValue("mapped")},
                                {"output_mode", CanonicalValue("commanded")},
                                {"pneumatic_io", CanonicalValue(Object{})}}),
          CanonicalValue(Object{{"controllable_component_id", CanonicalValue("output")},
                                {"output_mode", CanonicalValue("commanded")}}),
      })},
      {"motion_target_limits", CanonicalValue(Array{
          CanonicalValue(Object{{"controllable_component_id", CanonicalValue("arm")}}),
      })},
  });
  const auto graph = CanonicalValue(Object{{"runtime_units", CanonicalValue(Array{
      CanonicalValue(Object{
          {"runtime_profile_id", CanonicalValue(std::string(host_contract::kRuntimeProfileId))},
          {"configuration", configuration},
      }),
  })}});
  EXPECT_FALSE(detail::component_publishes_own_frames(graph, "quiet"));
  EXPECT_FALSE(detail::component_publishes_own_frames(graph, "mapped"));
  EXPECT_TRUE(detail::component_publishes_own_frames(graph, "output"));
  EXPECT_TRUE(detail::component_publishes_own_frames(graph, "arm"));
}

// A robot whose launch publishes its own frames: the cell frame → its root
// link (`world` in the robot URDFs) at the authored, non-identity root pose.
TEST(CellStaticFrames, RootArmAtANonIdentityPoseHangsFromTheCellFrame) {
  const core::ControllableComponentId arm("arm");
  const std::string prefix;
  const std::vector symbols{Link("arm_model", "world", "c_arm_world"),
                            Link("arm_model", "link_base", "c_arm_base")};
  const std::vector connections{Anchor("arm", "arm_model", "c_arm_world", kTilted)};
  const auto frames = detail::root_component_static_frames(
      kCell, {arm, prefix, kTilted, true, nullptr}, symbols, connections, {});
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(frames[0].parent_frame, kCell);
  EXPECT_EQ(frames[0].child_frame, "world");
  EXPECT_EQ(frames[0].pose_in_parent, kTilted);
}

// A prefixed robot: its root under its prefix, as its robot_state_publisher
// names it (`frame_prefix`).
TEST(CellStaticFrames, PrefixedArmHangsFromTheCellFrameUnderItsPrefix) {
  const core::ControllableComponentId arm("left_arm");
  const std::string prefix = "left/";
  const core::PlacementPoseDTO pose{{0.0, 0.5, 0.0}, {0.0, 0.0, 0.0, 1.0}};
  const std::vector symbols{Link("left_model", "world", "c_left_world")};
  const std::vector connections{Anchor("other_arm", "other_model", "c_other_world", kTilted),
                                Anchor("left_arm", "left_model", "c_left_world", pose)};
  const auto frames = detail::root_component_static_frames(
      kCell, {arm, prefix, pose, true, nullptr}, symbols, connections, {});
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(frames[0], (CellStaticFrame{kCell, "left/world", pose}));
}

constexpr const char *kCameraUrdf =
    "<robot name=\"d405\"><link name=\"camera_mount\"/><link name=\"camera_link\"/>"
    "<link name=\"camera_color_optical_frame\"/>"
    "<joint name=\"m\" type=\"fixed\"><parent link=\"camera_mount\"/><child link=\"camera_link\"/>"
    "<origin xyz=\"0 0 0.02\"/></joint>"
    "<joint name=\"o\" type=\"fixed\"><parent link=\"camera_link\"/>"
    "<child link=\"camera_color_optical_frame\"/>"
    "<origin xyz=\"0.01 0 0\" rpy=\"-1.5707963267948966 0 -1.5707963267948966\"/></joint>"
    "</robot>";

// A camera on a fixed stand runs no process that publishes TF: the host
// publishes its root at its root pose and its links fixed below it, under
// its prefix, so the image frame (prefix + optical link) is in the cell TF.
TEST(CellStaticFrames, FixedCameraPublishesItsLinks) {
  const core::ControllableComponentId camera("cam");
  const std::string prefix = "cam/";
  const std::vector symbols{Link("cam_model", "camera_mount", "c_cam_mount"),
                            Link("cam_model", "camera_link", "c_cam_link"),
                            Link("cam_model", "camera_color_optical_frame", "c_cam_optical")};
  const std::vector connections{Anchor("cam", "cam_model", "c_cam_mount", kTilted)};
  const ComponentDescriptionFacts facts{{Instance("cam_model", "realsense_d405")}, {}};
  const std::vector<VerifiedRetainedModelSourceUrdf> sources{
      {core::ModelAssetId("realsense_d405"), core::ModelRevision("1.0.0"), kCameraUrdf, {}, {}}};
  const auto frames = detail::root_component_static_frames(
      kCell, {camera, prefix, kTilted, false, &facts}, symbols, connections, sources);
  ASSERT_EQ(frames.size(), 3U);
  EXPECT_EQ(frames[0], (CellStaticFrame{kCell, "cam/camera_mount", kTilted}));
  EXPECT_EQ(frames[1].parent_frame, "cam/camera_mount");
  EXPECT_EQ(frames[1].child_frame, "cam/camera_link");
  ExpectPose(frames[1].pose_in_parent, {{0.0, 0.0, 0.02}, {0.0, 0.0, 0.0, 1.0}});
  EXPECT_EQ(frames[2].parent_frame, "cam/camera_link");
  EXPECT_EQ(frames[2].child_frame, "cam/camera_color_optical_frame");
  // URDF fixed-axis roll, pitch, yaw (-90°, 0, -90°): the optical convention.
  ExpectPose(frames[2].pose_in_parent, {{0.01, 0.0, 0.0}, {-0.5, 0.5, -0.5, 0.5}});
}

// A process-less fixture with a camera mounted on it: the fixture's fixed
// links and the mount with the camera's fixed links, all under the
// fixture's prefix (the rule of a mounted process-less child).
TEST(CellStaticFrames, FixtureCarriesItsMountedCamera) {
  const core::ControllableComponentId stand("stand");
  const std::string prefix;
  constexpr const char *kStandUrdf =
      "<robot name=\"stand\"><link name=\"stand_base\"/><link name=\"stand_top\"/>"
      "<joint name=\"t\" type=\"fixed\"><parent link=\"stand_base\"/><child link=\"stand_top\"/>"
      "<origin xyz=\"0 0 1.2\"/></joint></robot>";
  const core::PlacementPoseDTO mount{{0.0, 0.0, 0.05}, {0.0, 0.0, 0.0, 1.0}};
  const std::vector symbols{Link("stand_model", "stand_base", "c_stand_base"),
                            Link("stand_model", "stand_top", "c_stand_top"),
                            Link("cam_model", "camera_mount", "c_cam_mount")};
  const std::vector connections{
      Anchor("stand", "stand_model", "c_stand_base", kTilted),
      CompositionFixedConnection{
          CompositionComponentAttachment{core::ComponentAttachmentId("stand_cam"), stand,
                                         core::ControllableComponentId("cam"), mount},
          "attach_cam", "c_stand_top", "c_cam_mount", mount}};
  const ComponentDescriptionFacts facts{
      {Instance("stand_model", "stand")},
      {ComponentSpecMount{core::ControllableComponentId("cam"),
                          {Instance("cam_model", "realsense_d405")}, true}}};
  const std::vector<VerifiedRetainedModelSourceUrdf> sources{
      {core::ModelAssetId("realsense_d405"), core::ModelRevision("1.0.0"), kCameraUrdf, {}, {}},
      {core::ModelAssetId("stand"), core::ModelRevision("1.0.0"), kStandUrdf, {}, {}}};
  const auto frames = detail::root_component_static_frames(
      kCell, {stand, prefix, kTilted, false, &facts}, symbols, connections, sources);
  std::vector<std::pair<std::string, std::string>> edges;
  for (const auto &frame : frames) edges.emplace_back(frame.parent_frame, frame.child_frame);
  EXPECT_EQ(edges, (std::vector<std::pair<std::string, std::string>>{
                       {kCell, "stand_base"},
                       {"stand_base", "stand_top"},
                       {"stand_top", "camera_mount"},
                       {"camera_mount", "camera_link"},
                       {"camera_link", "camera_color_optical_frame"}}));
  ExpectPose(frames[2].pose_in_parent, mount);
}

TEST(CellStaticFrames, ACameraOnAPassiveBracketUsesTheOwnersFrameTree) {
  const core::ControllableComponentId stand("stand"), bracket("bracket"), camera("cam");
  const std::string prefix = "cell_side/";
  const core::PlacementPoseDTO identity{};
  const std::vector symbols{Link("stand_model", "stand_base", "c_stand_base"),
                            Link("bracket_model", "bracket_base", "c_bracket_base"),
                            Link("cam_model", "camera_mount", "c_cam_mount")};
  const std::vector connections{
      Anchor("stand", "stand_model", "c_stand_base", identity),
      CompositionFixedConnection{
          CompositionComponentAttachment{core::ComponentAttachmentId("stand_bracket"), stand,
                                         bracket, identity},
          "attach_bracket", "c_stand_base", "c_bracket_base", identity},
      CompositionFixedConnection{
          CompositionComponentAttachment{core::ComponentAttachmentId("bracket_cam"), bracket,
                                         camera, kTilted},
          "attach_cam", "c_bracket_base", "c_cam_mount", kTilted}};
  const ComponentDescriptionFacts facts{
      {Instance("stand_model", "stand")},
      {{bracket, {Instance("bracket_model", "bracket")}, true},
       {camera, {Instance("cam_model", "realsense_d405")}, true}}};
  const std::vector<VerifiedRetainedModelSourceUrdf> sources{
      {core::ModelAssetId("stand"), core::ModelRevision("1.0.0"),
       "<robot name=\"stand\"><link name=\"stand_base\"/></robot>", {}, {}},
      {core::ModelAssetId("bracket"), core::ModelRevision("1.0.0"),
       "<robot name=\"bracket\"><link name=\"bracket_base\"/></robot>", {}, {}},
      {core::ModelAssetId("realsense_d405"), core::ModelRevision("1.0.0"), kCameraUrdf, {}, {}}};
  const auto frames = detail::root_component_static_frames(
      kCell, {stand, prefix, identity, false, &facts}, symbols, connections, sources);
  ASSERT_EQ(frames.size(), 5U);
  EXPECT_EQ(frames[1], (CellStaticFrame{"cell_side/stand_base", "cell_side/bracket_base", identity}));
  EXPECT_EQ(frames[2].parent_frame, "cell_side/bracket_base");
  EXPECT_EQ(frames[2].child_frame, "cell_side/camera_mount");
  ExpectPose(frames[2].pose_in_parent, kTilted);
  EXPECT_EQ(frames[4].child_frame, "cell_side/camera_color_optical_frame");
}

// The prefix a root's frames are published under: its published_frame_prefixes
// row, the compiler's one resolution (the occupancy mask reads the same rows),
// never a second derivation from the controller profile, sensor or
// root_frame_prefixes rows. Where those disagree the row wins; a root without
// a row (a bundle compiled before the field) is refused, typed.
TEST(CellStaticFrames, ARootPublishesUnderThePrefixItsBundleRowCarries) {
  host_contract::Configuration configuration;
  configuration.controller_profiles.push_back(
      {core::ControllableComponentId("arm"), "mock", "{}", "lite6", "left/"});
  configuration.sensors.push_back({core::ControllableComponentId("cam"), "{}",
                                   R"({"frame_prefix":"cam/","lane":"mock"})"});
  configuration.root_frame_prefixes.push_back(
      {core::ControllableComponentId("stand"), "stand/"});
  // Sorted by component, as the runtime unit's decode leaves them.
  configuration.published_frame_prefixes = {
      {core::ControllableComponentId("arm"), "left/"},
      {core::ControllableComponentId("cam"), "cam/"},
      // No profile, sensor or root row: the old derivation said none.
      {core::ControllableComponentId("fixture"), "fixture/"},
      {core::ControllableComponentId("stand"), "stand/"}};
  EXPECT_EQ(detail::root_frame_prefix(configuration, core::ControllableComponentId("arm")), "left/");
  EXPECT_EQ(detail::root_frame_prefix(configuration, core::ControllableComponentId("cam")), "cam/");
  EXPECT_EQ(detail::root_frame_prefix(configuration, core::ControllableComponentId("stand")),
            "stand/");
  EXPECT_EQ(detail::root_frame_prefix(configuration, core::ControllableComponentId("fixture")),
            "fixture/");
  try {
    static_cast<void>(detail::root_frame_prefix(configuration, core::ControllableComponentId("rail")));
    ADD_FAILURE() << "a root without a published prefix row was accepted";
  } catch (const core::ProblemError &problem) {
    EXPECT_EQ(problem.problem().path, "published_frame_prefixes[rail]");
  }
  // The root tool's links then hang from the cell frame under that prefix.
  const core::ControllableComponentId stand("stand");
  const auto prefix = detail::root_frame_prefix(configuration, stand);
  const std::vector symbols{Link("stand_model", "stand_base", "c_stand_base")};
  const std::vector connections{Anchor("stand", "stand_model", "c_stand_base", kTilted)};
  const ComponentDescriptionFacts facts{{Instance("stand_model", "stand")}, {}};
  const std::vector<VerifiedRetainedModelSourceUrdf> sources{
      {core::ModelAssetId("stand"), core::ModelRevision("1.0.0"),
       "<robot name=\"stand\"><link name=\"stand_base\"/><link name=\"stand_top\"/>"
       "<joint name=\"t\" type=\"fixed\"><parent link=\"stand_base\"/>"
       "<child link=\"stand_top\"/><origin xyz=\"0 0 1.2\"/></joint></robot>",
       {}, {}}};
  const auto frames = detail::root_component_static_frames(
      kCell, {stand, prefix, kTilted, false, &facts}, symbols, connections, sources);
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(frames[0], (CellStaticFrame{kCell, "stand/stand_base", kTilted}));
  EXPECT_EQ(frames[1].parent_frame, "stand/stand_base");
  EXPECT_EQ(frames[1].child_frame, "stand/stand_top");
}

TEST(CellStaticFrames, ARootWithoutAnchorIsRefused) {
  const core::ControllableComponentId arm("arm");
  const std::string prefix;
  EXPECT_THROW(static_cast<void>(detail::root_component_static_frames(
                   kCell, {arm, prefix, kTilted, true, nullptr}, {}, {}, {})),
               std::invalid_argument);
}

// ===========================================================================
// Published link frames (OD-649): the occupancy mask's TF names
// ===========================================================================

[[nodiscard]] CompositionModelOccurrence Owned(const std::string &model,
                                               std::optional<std::string> owner) {
  return {core::ModelInstanceId(model),
          core::ModelAssetId(model),
          core::ModelRevision("1.0.0"),
          owner ? std::optional(core::ControllableComponentId(*owner)) : std::nullopt,
          std::nullopt,
          "",
          "",
          ""};
}

// The rows as the compiler writes them (published_frame_prefix): the arm
// publishes its own frames, its mounted process-less camera is published
// under the arm's prefix, a root fixed camera under its own. Each compiled
// link maps to its row's prefix + source link name, the cell frame to
// itself; a model without an owner (a scene object) or an owner without a
// row has no entry.
TEST(CellStaticFrames, PublishedLinkFramesJoinTheCompiledPrefixRows) {
  const std::vector occurrences{Owned("arm_model", "arm"), Owned("wrist_model", "wrist_camera"),
                                Owned("bin_model", "bin_camera"), Owned("box_model", std::nullopt),
                                Owned("stray_model", "stray")};
  const std::vector symbols{
      Link("arm_model", "link_base", "c_arm_base"), Link("arm_model", "link6", "c_arm_link6"),
      Link("wrist_model", "camera_link", "c_wrist_camera_link"),
      Link("bin_model", "camera_link", "c_bin_camera_link"),
      Link("box_model", "box", "c_box"), Link("stray_model", "base", "c_stray_base"),
      OccurrenceSymbolRewrite{
          {core::ModelInstanceId("arm_model"), OccurrenceSymbolKind::kJoint, "", "joint1"},
          "c_arm_joint1"}};
  const std::vector<host_contract::Configuration::RootFramePrefix> rows{
      {core::ControllableComponentId("arm"), "left/"},
      {core::ControllableComponentId("bin_camera"), "bin/"},
      {core::ControllableComponentId("wrist_camera"), "left/"}};
  const auto frames = detail::published_link_frames(kCell, occurrences, symbols, rows);
  const std::map<std::string, std::string, std::less<>> expected{
      {kCell, kCell},
      {"c_arm_base", "left/link_base"},
      {"c_arm_link6", "left/link6"},
      {"c_wrist_camera_link", "left/camera_link"},
      {"c_bin_camera_link", "bin/camera_link"}};
  EXPECT_EQ(frames, expected);
}

// ===========================================================================
// Every example
// ===========================================================================

struct Example final {
  std::string name;
  std::shared_ptr<const RetainedBundle> bundle;
  std::filesystem::path package_root;
};

[[nodiscard]] const std::vector<Example> &Examples() {
  static const std::vector<Example> examples = [] {
    std::vector<Example> result;
    const std::filesystem::path root(MANYFORGE_EXAMPLE_BUNDLE_ROOT);
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(root))
      if (entry.path().extension() == ".json") files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    for (const auto &file : files) {
      std::ifstream stream(file, std::ios::binary);
      std::ostringstream bytes;
      bytes << stream.rdbuf();
      result.push_back({file.stem().string(),
                        detail::RetainedBundleReloadAuthority::reload(canonical_json(
                            parse_strict_json_model_yaml(bytes.str()).root())),
                        root / "packages" / file.stem() / "activation"});
    }
    if (result.empty()) throw std::logic_error("no example bundle was produced");
    return result;
  }();
  return examples;
}

struct Loaded final {
  VerifiedRetainedModelMap model_map;
  VerifiedRetainedPlanningModel planning;
  core::RuntimeUnitId host;
};

[[nodiscard]] std::optional<Loaded> Load(const Example &example) {
  const auto &bundle = *example.bundle;
  const auto &products = bundle.value().compiled_products;
  if (products.symbol_role_maps.empty()) return std::nullopt;
  const auto unit = std::find_if(
      bundle.value().cell_graph.runtime_units.begin(), bundle.value().cell_graph.runtime_units.end(),
      [](const auto &row) { return row.runtime_profile_id.value() == host_contract::kRuntimeProfileId; });
  if (unit == bundle.value().cell_graph.runtime_units.end()) return std::nullopt;
  const FilesystemVerifiedRetainedModelMapSource map_source(example.package_root);
  auto model_map = map_source.get_verified(
      {bundle.retained_bundle_id(), products.symbol_role_maps.front().product_id});
  const FilesystemVerifiedRetainedPlanningModelSource planning_source(example.package_root);
  auto planning = planning_source.get_verified(
      {bundle.retained_bundle_id(), products.planning_collision_model.product_id});
  if (!model_map || !planning) throw std::logic_error(example.name + ": products are unreadable");
  return Loaded{std::move(*model_map), std::move(*planning), unit->runtime_unit_id};
}

[[nodiscard]] std::vector<CellStaticFrame> FramesOf(const RetainedBundle &bundle, const Loaded &loaded) {
  return cell_static_frames(bundle, loaded.host, loaded.model_map, [&] {
    return std::span<const VerifiedRetainedModelSourceUrdf>(loaded.planning.model_source_urdfs());
  });
}

TEST(CellStaticFrames, EveryRootComponentOfEveryExampleHangsFromTheCellFrame) {
  std::size_t roots = 0;
  for (const auto &example : Examples()) {
    SCOPED_TRACE(example.name);
    const auto loaded = Load(example);
    if (!loaded) continue;
    const auto &bundle = *example.bundle;
    const auto &cell = loaded->model_map.cell_frame().compiled_frame_name;
    // One name for the cell frame: the planning model's root and the TF's.
    EXPECT_EQ(compiled_cell_frame_name(bundle.value().cell_graph.cell_id), cell);
    const auto configuration = host_contract::require_configuration(bundle, loaded->host);
    const auto frames = FramesOf(bundle, *loaded);
    for (const auto &component : bundle.value().cell_graph.controllable_components) {
      if (!component.root_pose_in_cell) continue;
      ++roots;
      const auto &id = component.controllable_component_id;
      SCOPED_TRACE(id.value());
      const auto &prefix = detail::root_frame_prefix(configuration, id);
      const auto count = std::count_if(frames.begin(), frames.end(), [&](const auto &frame) {
        return frame.parent_frame == cell && frame.pose_in_parent == *component.root_pose_in_cell &&
               frame.child_frame.starts_with(prefix);
      });
      EXPECT_GE(count, 1);
    }
    // Every transform from the cell frame is a root's; none has another parent
    // frame unless a process-less root's links follow.
    const auto from_cell = std::count_if(frames.begin(), frames.end(),
                                         [&](const auto &frame) { return frame.parent_frame == cell; });
    EXPECT_EQ(static_cast<std::size_t>(from_cell),
              static_cast<std::size_t>(std::count_if(
                  bundle.value().cell_graph.controllable_components.begin(),
                  bundle.value().cell_graph.controllable_components.end(),
                  [](const auto &component) { return component.root_pose_in_cell.has_value(); })));
  }
  EXPECT_GT(roots, 0U);
}

// Every example's compiled bundle: each component-owned model has a
// published_frame_prefixes row naming the prefix of the component that
// publishes its frames (frame_publisher over the compiled graph: itself, or
// the publishing ancestor of a mounted process-less child), and every link of
// it maps to that prefix + its source link name; the cell frame to itself.
TEST(CellStaticFrames, EveryExampleLinkMapsToItsPublishersFrame) {
  std::size_t links = 0;
  for (const auto &example : Examples()) {
    SCOPED_TRACE(example.name);
    const auto loaded = Load(example);
    if (!loaded) continue;
    const auto &bundle = *example.bundle;
    const auto *graph = bundle.normalized_root().find_object_member("cell_graph");
    ASSERT_NE(graph, nullptr);
    const auto configuration = host_contract::require_configuration(bundle, loaded->host);
    const auto frames =
        published_link_frames(loaded->model_map, configuration.published_frame_prefixes);
    const auto &cell = loaded->model_map.cell_frame().compiled_frame_name;
    ASSERT_TRUE(frames.contains(cell));
    EXPECT_EQ(frames.find(cell)->second, cell);
    const auto parent_of = [&](const std::string &child) -> std::optional<std::string> {
      for (const auto &edge : bundle.value().cell_graph.component_attachments)
        if (edge.child.controllable_component_id.value() == child)
          return edge.parent.controllable_component_id.value();
      return std::nullopt;
    };
    const auto publishes_own_frames = [&](const std::string &id) {
      return detail::component_publishes_own_frames(*graph, id);
    };
    for (const auto &occurrence : loaded->model_map.model_occurrences()) {
      if (!occurrence.owner_component_id) continue;
      const auto &owner = *occurrence.owner_component_id;
      SCOPED_TRACE(owner.value());
      const auto *row = host_contract::find_published_frame_prefix(configuration, owner);
      ASSERT_NE(row, nullptr);
      const auto publisher = detail::frame_publisher(owner.value(), parent_of, publishes_own_frames);
      // A mounted process-less child's row is its publisher's.
      const auto *publisher_row = host_contract::find_published_frame_prefix(
          configuration, core::ControllableComponentId(publisher));
      ASSERT_NE(publisher_row, nullptr);
      EXPECT_EQ(row->frame_prefix, publisher_row->frame_prefix);
      for (const auto &symbol : loaded->model_map.symbols()) {
        if (symbol.source.kind != OccurrenceSymbolKind::kLink ||
            symbol.source.model_instance_id != occurrence.model_instance_id)
          continue;
        ++links;
        const auto frame = frames.find(symbol.compiled_name);
        ASSERT_NE(frame, frames.end()) << symbol.compiled_name;
        EXPECT_EQ(frame->second, row->frame_prefix + symbol.source.source_name);
      }
    }
  }
  EXPECT_GT(links, 0U);
}

// ===========================================================================
// A root pose edit: cell context only
// ===========================================================================

[[nodiscard]] CanonicalValue With(const CanonicalValue &object, std::string_view name,
                                  CanonicalValue value) {
  Object fields;
  bool set = false;
  for (const auto &[member, current] : object.as_object()) {
    if (member == name) {
      fields.emplace_back(member, value);
      set = true;
    } else {
      fields.emplace_back(member, current);
    }
  }
  if (!set) fields.emplace_back(std::string(name), std::move(value));
  return CanonicalValue(std::move(fields));
}

[[nodiscard]] const CanonicalValue &At(const CanonicalValue &object, std::string_view name) {
  const auto *member = object.find_object_member(name);
  if (member == nullptr) throw std::logic_error("missing member " + std::string(name));
  return *member;
}

[[nodiscard]] std::vector<QualifiedRuntimeProfile> HostProfiles(const RetainedBundle &bundle) {
  std::vector<QualifiedRuntimeProfile> profiles;
  for (const auto &record : bundle.value().catalogs.records) {
    const auto *profile = std::get_if<core::RuntimeProfileCatalogRecordRefDTO>(&record);
    if (profile == nullptr) continue;
    profiles.push_back(resolve_and_qualify_runtime_profile(
        *profile, profile->content_addressed_store_key,
        detail::ros2_control_execution_runtime_profile_document()));
  }
  return profiles;
}

/// The bundle with `component`'s root pose set to `pose`, sealed again (as
/// test_component_spec's Reseal: graph revision, then bundle id).
[[nodiscard]] std::shared_ptr<const RetainedBundle>
WithRootPose(const RetainedBundle &bundle, const std::string &component, const CanonicalValue &pose) {
  const auto &graph = At(bundle.normalized_root(), "cell_graph");
  Array components;
  for (const auto &row : At(graph, "controllable_components").as_array())
    components.push_back(At(row, "controllable_component_id").as_string() == component
                             ? With(row, "root_pose_in_cell", pose)
                             : row);
  const auto edited = With(graph, "controllable_components", CanonicalValue(std::move(components)));
  const auto typed =
      decode_cell_graph_candidate(parse_strict_json_model_yaml(canonical_json(edited)));
  const auto ready = prepare_cell_graph_identity(validate_intrinsic_cell_graph_candidate(typed),
                                                 HostProfiles(bundle));
  auto root = With(bundle.normalized_root(), "cell_graph", compute_graph_revision(ready).normalized_root());
  const auto identity = detail::compute_content_identity(
      root, detail::ContentIdentitySpec{.identity_domain = "retained-bundle-id",
                                        .api_version = std::string(core::kRetainedBundleApiVersion),
                                        .own_field = "retained_bundle_id"});
  root = With(root, "retained_bundle_id", CanonicalValue(identity));
  return detail::RetainedBundleReloadAuthority::reload(canonical_json(root));
}

// Moving a root component republishes its cell → root transform at the new
// pose; no component spec changes, so Apply retains every component (no
// arm restart; spec 100 §11.3).
TEST(CellStaticFrames, ARootPoseChangeChangesOnlyTheStaticFrames) {
  std::size_t moved = 0;
  for (const auto &example : Examples()) {
    SCOPED_TRACE(example.name);
    const auto loaded = Load(example);
    if (!loaded) continue;
    const auto &bundle = *example.bundle;
    const auto root = std::find_if(
        bundle.value().cell_graph.controllable_components.begin(),
        bundle.value().cell_graph.controllable_components.end(),
        [](const auto &component) { return component.root_pose_in_cell.has_value(); });
    if (root == bundle.value().cell_graph.controllable_components.end()) continue;
    const auto &id = root->controllable_component_id;
    const core::PlacementPoseDTO pose{{0.3, -0.2, 0.05},
                                      {0.0, 0.0, 0.7071067811865476, 0.7071067811865476}};
    const auto moved_bundle = WithRootPose(
        bundle, id.value(),
        CanonicalValue(Object{
            {"orientation_xyzw", CanonicalValue(Array{CanonicalValue(0.0), CanonicalValue(0.0),
                                                      CanonicalValue(pose.orientation_xyzw[2]),
                                                      CanonicalValue(pose.orientation_xyzw[3])})},
            {"position_m", CanonicalValue(Array{CanonicalValue(0.3), CanonicalValue(-0.2),
                                                CanonicalValue(0.05)})}}));
    for (const auto &component : bundle.value().cell_graph.controllable_components)
      EXPECT_EQ(component_spec_fingerprint(component_spec(bundle, SiteFacts{}, component.controllable_component_id)),
                component_spec_fingerprint(component_spec(*moved_bundle, SiteFacts{},
                                                          component.controllable_component_id)))
          << component.controllable_component_id.value();
    const auto before = FramesOf(bundle, *loaded);
    const auto after = FramesOf(*moved_bundle, *loaded);
    ASSERT_EQ(before.size(), after.size());
    const auto &cell = loaded->model_map.cell_frame().compiled_frame_name;
    std::size_t changed = 0;
    for (std::size_t i = 0; i < before.size(); ++i) {
      if (before[i] == after[i]) continue;
      ++changed;
      EXPECT_EQ(after[i].parent_frame, cell);
      EXPECT_EQ(after[i].child_frame, before[i].child_frame);
      ExpectPose(after[i].pose_in_parent, pose);
    }
    EXPECT_EQ(changed, 1U);
    ++moved;
  }
  EXPECT_GT(moved, 0U);
}

} // namespace
} // namespace manyforge::deployment
