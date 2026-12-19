#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_occupancy_monitor/occupancy_settings.hpp>

#include <stdexcept>
#include <string>

namespace manyforge::occupancy_monitor {
namespace {

using content_identity::CanonicalValue;
using content_identity::parse_canonical_json;

std::string Resolve(const std::string &camera, const std::string &topic) {
  return topic.front() == '/' ? topic : "/manyforge/" + camera + "/" + topic;
}

std::string Camera(const std::string &id, const std::string &lane = "real",
                   const std::string &topics_info = "camera/depth/camera_info",
                   const std::string &topics_depth = "camera/depth/image_rect_raw") {
  return R"({"camera_info_topic":")" + topics_info + R"(","component_id":")" + id +
         R"(","decimation":4,"depth_topic":")" + topics_depth +
         R"(","edge_jump_ratio":0.05,"lane":")" + lane +
         R"(","max_angular_speed_rad_s":0.5,"max_range_m":1.5,"max_rate_hz":10,"max_speed_m_s":0.2,"min_range_m":0.1,"moving_mount":true,"optical_frame":"wrist_camera_depth_optical_frame","padding_m":0.02,"pose_trusted":true,"scale":1})";
}

std::string Row(const std::string &cameras) {
  return R"({"adapter":"occupancy_map","at_capacity":"evict_oldest","cameras":[)" + cameras +
         R"(],"clamp_max":0.971,"clamp_min":0.1192,"clear_robot_volume":true,"frame":"world","mask_scene_objects":true,"max_m":[1,1,1],"max_nodes":1000000,"min_m":[-1,-1,0],"occupancy_threshold":0.5,"prob_hit":0.7,"prob_miss":0.4,"publish_period_s":0.1,"resolution_m":0.02,"retention":"permanent","stream_budget_s":1,"viewer_failure":"report_only"})";
}

OccupancyMapSettings Parse(const std::string &json) {
  return occupancy_map_settings(parse_canonical_json(json), &Resolve);
}

TEST(OccupancySettings, ParsesTheCompiledRowAndResolvesRelativeTopics) {
  const auto settings = Parse(Row(Camera("wrist") + "," + Camera("bin", "real")));
  EXPECT_EQ(settings.frame, "world");
  EXPECT_DOUBLE_EQ(settings.resolution_m, 0.02);
  EXPECT_DOUBLE_EQ(settings.min_m.z_m, 0.0);
  EXPECT_EQ(settings.max_nodes, 1'000'000U);
  EXPECT_FALSE(settings.retention_s.has_value());
  EXPECT_TRUE(settings.evict_oldest_at_capacity);
  ASSERT_EQ(settings.cameras.size(), 2U);
  EXPECT_EQ(settings.cameras[0].depth_topic, "/manyforge/wrist/camera/depth/image_rect_raw");
  EXPECT_EQ(settings.cameras[1].camera_info_topic, "/manyforge/bin/camera/depth/camera_info");
  EXPECT_EQ(settings.cameras[0].decimation, 4U);
  EXPECT_TRUE(settings.cameras[0].pose_trusted);
  EXPECT_TRUE(settings.cameras[0].moving_mount);
  EXPECT_DOUBLE_EQ(settings.cameras[0].max_rate_hz, 10.0);
  EXPECT_DOUBLE_EQ(settings.cameras[0].max_speed_m_s, 0.2);
  EXPECT_DOUBLE_EQ(settings.prob_hit, 0.7);
  EXPECT_DOUBLE_EQ(settings.clamp_max, 0.971);
  EXPECT_TRUE(settings.clear_robot_volume);
  EXPECT_EQ(settings.viewer_failure, ViewerFailure::kReportOnly);
}

TEST(OccupancySettings, RoundTripsThroughItsRow) {
  auto json = Row(Camera("wrist"));
  json.replace(json.find(R"("retention":"permanent")"), 23,
               R"("retention":"expire","retention_s":30)");
  json.replace(json.find(R"("at_capacity":"evict_oldest")"), 28, R"("at_capacity":"refuse")");
  json.replace(json.find(R"("viewer_failure":"report_only")"), 30,
               R"("viewer_failure":"component_fault")");
  const auto settings = Parse(json);
  ASSERT_TRUE(settings.retention_s.has_value());
  EXPECT_DOUBLE_EQ(*settings.retention_s, 30.0);
  EXPECT_FALSE(settings.evict_oldest_at_capacity);
  EXPECT_EQ(settings.viewer_failure, ViewerFailure::kComponentFault);
  const auto again = occupancy_map_settings(occupancy_map_settings_row(settings), &Resolve);
  EXPECT_EQ(content_identity::canonical_json(occupancy_map_settings_row(again)),
            content_identity::canonical_json(occupancy_map_settings_row(settings)));
}

TEST(OccupancySettings, OnlyAMockCameraHasNoTopics) {
  const auto settings = Parse(Row(Camera("mock_cam", "mock", "", "")));
  EXPECT_TRUE(settings.cameras[0].depth_topic.empty());
  EXPECT_TRUE(settings.cameras[0].camera_info_topic.empty());
  EXPECT_THROW(static_cast<void>(Parse(Row(Camera("mock_cam", "mock")))), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(Parse(Row(Camera("sim", "isaac", "", "")))),
               std::invalid_argument);
}

TEST(OccupancySettings, RefusesBoundsBeyondOctoMapsRayBuffer) {
  auto json = Row(Camera("wrist"));
  json.replace(json.find(R"("max_m":[1,1,1])"), 15, R"("max_m":[100,100,100])");
  json.replace(json.find(R"("min_m":[-1,-1,0])"), 17, R"("min_m":[-100,-100,-100])");
  json.replace(json.find(R"("resolution_m":0.02)"), 19, R"("resolution_m":0.005)");
  EXPECT_THROW(static_cast<void>(Parse(json)), std::invalid_argument);
  EXPECT_TRUE(OccupancyBoundsFit(0.02, {-1, -1, 0}, {1, 1, 1}));
  EXPECT_FALSE(OccupancyBoundsFit(0.005, {-100, -100, -100}, {100, 100, 100}));
  EXPECT_FALSE(OccupancyBoundsFit(0.001, {0, 0, 0}, {40, 1, 1}));  // beyond the key range
}

struct Refusal {
  std::string name;
  std::string from;
  std::string to;
};

class OccupancySettingsRefusal : public ::testing::TestWithParam<Refusal> {};

TEST_P(OccupancySettingsRefusal, RefusesTyped) {
  auto json = Row(Camera("wrist") + "," + Camera("bin"));
  const auto &refusal = GetParam();
  const auto at = json.find(refusal.from);
  ASSERT_NE(at, std::string::npos) << refusal.from;
  json.replace(at, refusal.from.size(), refusal.to);
  EXPECT_THROW(static_cast<void>(Parse(json)), std::invalid_argument) << refusal.name;
}

INSTANTIATE_TEST_SUITE_P(
    Settings, OccupancySettingsRefusal,
    ::testing::Values(
        Refusal{"no frame", R"("frame":"world",)", ""},
        Refusal{"resolution too fine", R"("resolution_m":0.02)", R"("resolution_m":0.001)"},
        Refusal{"empty bounds", R"("min_m":[-1,-1,0])", R"("min_m":[-1,-1,1])"},
        Refusal{"bounds not a point", R"("max_m":[1,1,1])", R"("max_m":[1,1])"},
        Refusal{"fractional nodes", R"("max_nodes":1000000)", R"("max_nodes":1000.5)"},
        Refusal{"too few nodes", R"("max_nodes":1000000)", R"("max_nodes":500)"},
        Refusal{"too many nodes", R"("max_nodes":1000000)", R"("max_nodes":5000000)"},
        Refusal{"period too short", R"("publish_period_s":0.1)", R"("publish_period_s":0.01)"},
        Refusal{"hit not above even", R"("prob_hit":0.7)", R"("prob_hit":0.5)"},
        Refusal{"miss not below even", R"("prob_miss":0.4)", R"("prob_miss":0.6)"},
        Refusal{"threshold above the clamp", R"("occupancy_threshold":0.5)",
                R"("occupancy_threshold":0.98)"},
        Refusal{"volume clearing not a flag", R"("clear_robot_volume":true)",
                R"("clear_robot_volume":"yes")"},
        Refusal{"rate zero", R"("max_rate_hz":10)", R"("max_rate_hz":0)"},
        Refusal{"moving mount not a flag", R"("moving_mount":true)", R"("moving_mount":1)"},
        Refusal{"unknown retention", R"("retention":"permanent")", R"("retention":"forever")"},
        Refusal{"expire without duration", R"("retention":"permanent")", R"("retention":"expire")"},
        Refusal{"unknown capacity policy", R"("at_capacity":"evict_oldest")",
                R"("at_capacity":"grow")"},
        Refusal{"unknown viewer failure", R"("viewer_failure":"report_only")",
                R"("viewer_failure":"restart")"},
        Refusal{"no viewer failure", R"(,"viewer_failure":"report_only")", ""},
        Refusal{"camera twice", R"("component_id":"bin")", R"("component_id":"wrist")"},
        Refusal{"depth without info", R"("camera_info_topic":"camera/depth/camera_info")",
                R"("camera_info_topic":"")"},
        Refusal{"near beyond far", R"("min_range_m":0.1)", R"("min_range_m":2)"},
        Refusal{"fractional decimation", R"("decimation":4)", R"("decimation":2.5)"},
        Refusal{"unknown lane", R"("lane":"real")", R"("lane":"gazebo")"},
        Refusal{"mask setting not a flag", R"("mask_scene_objects":true)",
                R"("mask_scene_objects":1)"}),
    [](const auto &info) {
      auto name = info.param.name;
      for (auto &c : name)
        if (c == ' ') c = '_';
      return name;
    });

TEST(OccupancySettings, RefusesNoCameras) {
  EXPECT_THROW(static_cast<void>(Parse(Row(""))), std::invalid_argument);
}

TEST(OccupancySettings, RefusesRealWithIsaacCameras) {
  EXPECT_THROW(static_cast<void>(Parse(Row(Camera("wrist") + "," + Camera("sim", "isaac")))),
               std::invalid_argument);
}

}  // namespace
}  // namespace manyforge::occupancy_monitor
