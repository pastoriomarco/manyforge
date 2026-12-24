#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include "activation_camera_internal.hpp"
#include "activation_component_profile_internal.hpp"
#include "frame_publisher_internal.hpp"
#include "activation_deployment_intent_internal.hpp"

// Spec 100 §6.9, spec 430 §3.2 (BIN_PICKING_PHASE2_PLAN §4.5): a camera
// component compiles to one `sensors` row: its model's lane row as adapter
// row and, as settings, its lane, frame prefix, compiled optical frame and
// its `camera` configuration, checked per lane (real: a serial; isaac: the
// simulator's topics; mock: nothing).
namespace {
namespace detail = manyforge::deployment::detail;
using Value = manyforge::deployment::CanonicalValue;
using Object = Value::Object;
namespace ci = manyforge::content_identity;

Value LaneRow(const char *lane) {
  return Value(Object{{"adapter", Value("realsense")}, {"lane_marker", Value(lane)}});
}

Value Topics(const char *color = "/rgb/image_rect_color") {
  return Value(Object{{"color_camera_info", Value("/rgb/camera_info")},
                      {"color_image", Value(color)},
                      {"depth_camera_info", Value("/rgb/camera_info")},
                      {"depth_image", Value("/depth_uint16")}});
}

Value Settings(const Value &row) {
  return ci::parse_canonical_json(row.find_object_member("settings")->as_string());
}

std::string Field(const std::string &lane, const Value &authored) {
  try {
    static_cast<void>(detail::camera_sensor_row("wrist_camera", lane, LaneRow(lane.c_str()),
                                                "", "camera_color_optical_frame", &authored));
  } catch (const manyforge::core::TypedError &error) {
    EXPECT_EQ(error.code(), "sensor_configuration_invalid");
    const auto *details = error.error().details.Ascomponent_reference();
    if (details != nullptr && details->problem) return details->problem->path;
    return {};
  }
  return "accepted";
}

TEST(ActivationCamera, RealRowCarriesSerialPrefixAndOpticalFrame) {
  const Value authored(Object{{"serial", Value("230322270012")}});
  const auto row = detail::camera_sensor_row("wrist_camera", "real", LaneRow("real"), "left_",
                                             "camera_color_optical_frame", &authored);
  EXPECT_EQ(row.find_object_member("controllable_component_id")->as_string(), "wrist_camera");
  EXPECT_EQ(ci::parse_canonical_json(row.find_object_member("adapter_row")->as_string()),
            LaneRow("real"));
  const auto settings = Settings(row);
  EXPECT_EQ(settings.find_object_member("lane")->as_string(), "real");
  EXPECT_EQ(settings.find_object_member("serial")->as_string(), "230322270012");
  EXPECT_EQ(settings.find_object_member("frame_prefix")->as_string(), "left_");
  EXPECT_EQ(settings.find_object_member("optical_frame")->as_string(),
            "left_camera_color_optical_frame");
  EXPECT_EQ(settings.find_object_member("topics"), nullptr);
}

TEST(ActivationCamera, IsaacRowCarriesTopicsAndMockNothing) {
  const Value isaac(Object{{"topics", Topics()}});
  const auto settings = Settings(detail::camera_sensor_row(
      "wrist_camera", "isaac", LaneRow("isaac"), "", "camera_color_optical_frame", &isaac));
  EXPECT_EQ(*settings.find_object_member("topics"), Topics());
  EXPECT_EQ(settings.find_object_member("serial"), nullptr);
  // An absent `camera` configuration is `{}`: the Mock camera's.
  const auto mock = Settings(detail::camera_sensor_row(
      "wrist_camera", "mock", LaneRow("mock"), "", "camera_color_optical_frame", nullptr));
  EXPECT_EQ(mock.find_object_member("lane")->as_string(), "mock");
  EXPECT_EQ(mock.find_object_member("serial"), nullptr);
  EXPECT_EQ(mock.find_object_member("topics"), nullptr);
}

TEST(ActivationCamera, LaneRulesRefuseTypedWithTheField) {
  const Value empty(Object{});
  const Value serial(Object{{"serial", Value("230322270012")}});
  const Value topics(Object{{"topics", Topics()}});
  EXPECT_EQ(Field("real", empty), "accepted");  // OD-653 (A): the serial is optional
  EXPECT_EQ(Field("real", Value(Object{{"serial", Value("23-03")}})),
            "runtime_configuration.camera.serial");
  EXPECT_EQ(Field("real", Value(Object{{"serial", Value("1")}, {"topics", Topics()}})),
            "runtime_configuration.camera.topics");
  EXPECT_EQ(Field("isaac", empty), "runtime_configuration.camera.topics");
  EXPECT_EQ(Field("isaac", Value(Object{{"topics", Topics("rgb/relative")}})),
            "runtime_configuration.camera.topics.color_image");
  EXPECT_EQ(Field("isaac", Value(Object{{"topics", Topics()}, {"serial", Value("1")}})),
            "runtime_configuration.camera.serial");
  EXPECT_EQ(Field("mock", serial), "runtime_configuration.camera.serial");
  EXPECT_EQ(Field("mock", topics), "runtime_configuration.camera.topics");
  // The closed schema: no other field.
  EXPECT_EQ(Field("mock", Value(Object{{"profile", Value("1280x720x30")}})),
            "runtime_configuration.camera");
  EXPECT_EQ(Field("real", serial), "accepted");
}

// OD-471 F4: a camera's hand-eye record beside its mount pose: closed,
// bounded, and describing exactly that pose.
constexpr const char *kPose =
    R"({"position_m":[0.06,-0.02,0.03],"orientation_xyzw":[0,0,0,1]})";

std::string Record(const std::string &mount_pose = kPose,
                   const std::string &id = "0123456789abcdef0123456789abcdef") {
  const std::string pose = kPose;
  const std::string residuals =
      R"({"sample_count":12,"translation_rms_mm":0.4,"translation_max_mm":0.9,)"
      R"("rotation_rms_deg":0.1,"rotation_max_deg":0.2,"reprojection_rms_px":0.3})";
  return R"({"schema_version":"manyforge.handeye_calibration.v1","calibration_id":")" + id +
         R"(","setup":"eye_in_hand","method":"park",)"
         R"("frames":{"base_frame":"link_base","flange_frame":"link_eef",)"
         R"("optical_frame":"camera_color_optical_frame","mount_frame":"camera_bottom_screw_frame",)"
         R"("mount_parent_frame":"link_eef"},)"
         R"("board":{"squares_x":7,"squares_y":5,"square_length_m":0.03,"marker_length_m":0.022,)"
         R"("dictionary":"DICT_5X5_100"},)"
         R"("camera":{"image_width":1280,"image_height":720,"k":[640,0,640,0,640,360,0,0,1],"d":[]},)"
         R"("mount_pose":)" + mount_pose + R"(,"optical_pose":)" + pose + R"(,"fixed_pose":)" + pose +
         R"(,"methods":[{"method":"park","failed":false,"optical_pose":)" + pose +
         R"(,"deviation_mm":0.2,"deviation_deg":0.05},{"method":"li","failed":true},)"
         R"({"method":"reproj","failed":false,"optical_pose":)" + pose + R"(,"validation":)" +
         residuals + R"(,"robot_correction_rms_mm":0.2,"robot_correction_rms_deg":0.04}],)"
         R"("agreement":{"max_translation_mm":0.3,"max_rotation_deg":0.1},)"
         R"("calibration":)" + residuals + R"(,"validation":)" + residuals +
         R"(,"motion":{"max_relative_rotation_deg":40,"rotation_axis_spread":0.8},)"
         R"("acceptance":{"min_calibration_samples":8,"min_validation_samples":3,)"
         R"("max_method_deviation_mm":5,"max_method_deviation_deg":1,)"
         R"("max_validation_translation_mm":3,"max_validation_rotation_deg":1,)"
         R"("max_validation_reprojection_px":3},)"
         R"("refinement":{"sigma_px":0.2,"sigma_robot_mm":0.3,"sigma_robot_deg":0.05},)"
         R"("accepted":true,"reasons":[],)"
         R"("samples":[{"sample_id":0,"role":"calibration","planned_index":2,)"
         R"("stamp_s":1764787200.125,"excluded":false,"corner_count":24,)"
         R"("base_T_flange":)" + pose + R"(,"camera_T_board":)" + pose + R"(}],)"
         R"("touch_points":[{"corner_id":3,"position_m":[0.4,0.0,0.01]}]})";
}

Value Json(const std::string &text) {
  return manyforge::deployment::parse_strict_json_model_yaml(text).root();
}

TEST(ActivationCamera, CalibrationRecordBesideItsPoseIsAccepted) {
  const auto pose = Json(kPose);
  EXPECT_NO_THROW(detail::check_camera_calibration(Json(Record()), &pose, "wrist.calibration"));
}

TEST(ActivationCamera, CalibrationRecordIsRefusedWhenItDoesNotDescribeThePose) {
  const auto pose = Json(kPose);
  // No pose beside it, or another pose (edited by hand).
  EXPECT_THROW(detail::check_camera_calibration(Json(Record()), nullptr, "c"),
               manyforge::core::ProblemError);
  const auto moved = Json(R"({"position_m":[0.07,-0.02,0.03],"orientation_xyzw":[0,0,0,1]})");
  EXPECT_THROW(detail::check_camera_calibration(Json(Record()), &moved, "c"),
               manyforge::core::ProblemError);
  // Closed: an unknown field, a bad id.
  auto extra = Record();
  extra.insert(extra.size() - 1U, R"(,"note":"x")");
  EXPECT_THROW(detail::check_camera_calibration(Json(extra), &pose, "c"), manyforge::core::ProblemError);
  EXPECT_THROW(detail::check_camera_calibration(
                   Json(Record(kPose, "0123456789ABCDEF0123456789ABCDEF")), &pose, "c"),
               manyforge::core::ProblemError);
  EXPECT_THROW(detail::check_camera_calibration(Json(Record(kPose, "0123")), &pose, "c"),
               manyforge::core::ProblemError);
  // OD-471 G3: the refinement's sigmas are required and positive.
  auto unrefined = Record();
  const auto refinement = unrefined.find(R"("refinement":)");
  unrefined.erase(refinement, unrefined.find("},", refinement) + 2U - refinement);
  EXPECT_THROW(detail::check_camera_calibration(Json(unrefined), &pose, "c"),
               manyforge::core::ProblemError);
  auto zero_sigma = Record();
  zero_sigma.replace(zero_sigma.find(R"("sigma_px":0.2)"), 14U, R"("sigma_px":0.0)");
  EXPECT_THROW(detail::check_camera_calibration(Json(zero_sigma), &pose, "c"),
               manyforge::core::ProblemError);
}

// P2-I (OD-471 F1), OD-475: a component's frames are published under the
// prefix of the nearest component (itself or an ancestor) that runs a process
// publishing its frames, else of the root of its chain. A mounted camera's
// links are in its parent's description, through any passive tool between
// (OD-478 Q5: arm → D435 bracket → camera); a fixed camera keeps its own.
// Its sensors row's frame_prefix (the driver's tf_prefix) and optical_frame
// follow.
TEST(ActivationCamera, FramesUseThePrefixOfTheNearestComponentThatPublishesThem) {
  detail::ActivationDeploymentIntent intent;
  std::vector<detail::ActivationComponentProfile> profiles;
  const auto add = [&](const char *id, const char *prefix, bool lane,
                       bool arm = false, const char *output_mode = nullptr) {
    detail::ActivationDeploymentComponent component;
    component.component_id = id;
    component.frame_prefix = prefix;
    if (output_mode != nullptr) {
      component.configuration = Value(Object{{"runtime_configuration", Value(Object{
          {"gripper_target_configurations", Value(Value::Array{Value(Object{
              {"controllable_component_id", Value(id)}, {"output_mode", Value(output_mode)},
          })})},
      })}});
    }
    intent.components.push_back(std::move(component));
    detail::ActivationComponentProfile profile{};
    profile.component_id = id;
    profile.runtime_kind = detail::ActivationRuntimeKind::kRos2Control;
    profile.model_family = Value(Object{{"semantics", Value(Object{
        {"resource_role_bindings", Value(arm ? Value::Array{Value(Object{
            {"resource_role_id", Value("arm_joints")},
            {"source_joint_names", Value(Value::Array{Value("joint1")})},
        })} : Value::Array{})},
    })}});
    if (lane) profile.lane = "mock";
    profiles.push_back(std::move(profile));
  };
  add("lite6_robot", "left/", true, true);
  add("wrist_camera", "cam/", false);
  add("bracket", "br/", false);
  add("seat_camera", "seat/", false);
  add("gripper", "grip/", true, false, "commanded");
  add("no_output_tool", "quiet/", true, false, "none");
  add("tool_camera", "tool_cam/", false);
  add("bin_camera", "bin/", false);
  add("stand", "stand/", false);
  add("stand_camera", "sc/", false);
  const auto end = [](const char *id, const char *interface) {
    return Value(Object{{"component_id", Value(id)}, {"interface", Value(interface)}});
  };
  const auto mount = [&](const char *child, const char *parent, const char *interface) {
    return Value(Object{{"child", end(child, "mount")}, {"parent", end(parent, interface)}});
  };
  intent.attachments = Value(Value::Array{
      mount("wrist_camera", "lite6_robot", "flange"), mount("bracket", "lite6_robot", "flange"),
      mount("seat_camera", "bracket", "camera_seat"), mount("gripper", "bracket", "flange"),
      mount("no_output_tool", "lite6_robot", "flange"),
      mount("tool_camera", "no_output_tool", "camera_seat"),
      mount("stand_camera", "stand", "camera_seat")});
  const auto prefix = [&](const char *id) {
    return detail::published_frame_prefix(intent, profiles, id);
  };
  EXPECT_EQ(prefix("lite6_robot"), "left/");
  EXPECT_EQ(prefix("wrist_camera"), "left/");
  EXPECT_EQ(prefix("bracket"), "left/");
  EXPECT_EQ(prefix("seat_camera"), "left/");
  EXPECT_EQ(prefix("gripper"), "grip/");
  EXPECT_EQ(prefix("no_output_tool"), "left/");
  EXPECT_EQ(prefix("tool_camera"), "left/");
  EXPECT_EQ(prefix("bin_camera"), "bin/");
  EXPECT_EQ(prefix("stand"), "stand/");
  EXPECT_EQ(prefix("stand_camera"), "stand/");
  const auto mounted = Settings(detail::camera_sensor_row(
      "seat_camera", "mock", LaneRow("mock"), prefix("seat_camera"),
      "camera_color_optical_frame", nullptr));
  EXPECT_EQ(mounted.find_object_member("frame_prefix")->as_string(), "left/");
  EXPECT_EQ(mounted.find_object_member("optical_frame")->as_string(),
            "left/camera_color_optical_frame");
}

}  // namespace
