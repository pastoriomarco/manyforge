// Copyright 2026 Marco Pastorio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// The Isaac ROS provider's sequencer (BIN_PICKING_PHASE2_PLAN §4.3, the N1
// graph): it answers EstimateInstances (OD-466) by gating the graph. Per goal:
// the next synchronised RGB-D capture (capture `next`) goes once into the
// detector chain (RF-DETR-Seg TensorRT + the ManyForge decoder); the selected
// detections are posed best first, each through the FoundationPose node of its
// class's mesh (OD-469 P2-5) with its decoder mask, then flip-checked (P2-3).
// With a reuse policy (OD-472 X1, OD-477 N1) a detection matching a cached
// prior of the same mesh is refined instead, through that mesh's tracking node
// seeded with the prior, or reused; the model's warm start decides the route.
// Poses are answered in the capture's optical frame with the capture header;
// the host converts them to the cell frame (P2-1).
//
// States (OD-466 (8)): loaded at start, not accepting, its first status echo
// sent once the graph is constructed (OD-478 Q2); the adapter's latched
// `enabled` Bool turns accepting and the camera subscriptions on and off; the
// applied state is echoed on the latched `status` (ProviderStatus). A goal
// while not accepting is rejected. OD-477: a configuration found invalid (a
// graph node that did not load, or the decoder's report that the engine's
// outputs do not fit the configured model) is reported CONFIGURATION_INVALID
// with its reason; the provider keeps running, rejects every goal and
// subscribes no camera until it is restarted.
//
// The default mutually exclusive group owns the model and action handles.
// A single worker owns depth upload and verification. Only the executor
// consumes its stamped answer, including a late answer after cancellation.
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cmath>
#include <iomanip>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include "manyforge_perception_provider/host_bytes.hpp"
#include "manyforge_perception_provider/native_translation.hpp"
#include "manyforge_perception_provider/verification/flip_check.hpp"
#include "pose_pair_handoff.hpp"
#include "sequencer_flip_operations.hpp"
#include <composition_interfaces/srv/list_nodes.hpp>
#include <message_filters/subscriber.hpp>
#include <message_filters/sync_policies/exact_time.hpp>
#include <message_filters/synchronizer.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp/executors/executor_notify_waitable.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <rclcpp_components/register_node_macro.hpp>
#include <manyforge_perception_interfaces/msg/provider_status.hpp>
#include <std_msgs/msg/bool.hpp>

namespace manyforge::perception
{
namespace
{

namespace verification = manyforge::perception::verification;

// Subscriptions whose uint8[] payload may be in device memory (Isaac ROS
// output, or a camera image) read every backend (native_translation.cpp,
// host_bytes.hpp); between processes the RMW then delivers it as published.
rclcpp::SubscriptionOptions AnyBackend()
{
  rclcpp::SubscriptionOptions options;
  options.acceptable_buffer_backends = "any";
  return options;
}

// OD-471 C1: the flip check's rejection (instance reason) and its own failure
// (request reason).
constexpr const char * kPoseRejected = "pose_rejected";

Nanoseconds Now()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string Session()
{
  std::random_device random;
  std::ostringstream session;
  session << std::hex << std::setfill('0');
  for (unsigned i = 0; i < 16; ++i) {
    session << std::setw(2) << (random() & 0xff);
  }
  return session.str();
}

verification::Rigid RigidOf(const Pose & pose)
{
  const auto [x, y, z, w] = pose.orientation;
  verification::Rigid rigid;
  rigid.rotation = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
    2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
    2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
  rigid.translation = pose.position;
  return rigid;
}

// The kept pose of the flip check (its rotation is a proper rotation).
Pose PoseOf(const verification::Rigid & rigid, const Pose & original)
{
  const auto & r = rigid.rotation;
  std::array<double, 4> q{};  // x, y, z, w
  const auto trace = r[0] + r[4] + r[8];
  if (trace > 0) {
    const auto s = std::sqrt(trace + 1.0) * 2;
    q = {(r[7] - r[5]) / s, (r[2] - r[6]) / s, (r[3] - r[1]) / s, 0.25 * s};
  } else if (r[0] > r[4] && r[0] > r[8]) {
    const auto s = std::sqrt(1.0 + r[0] - r[4] - r[8]) * 2;
    q = {0.25 * s, (r[1] + r[3]) / s, (r[2] + r[6]) / s, (r[7] - r[5]) / s};
  } else if (r[4] > r[8]) {
    const auto s = std::sqrt(1.0 + r[4] - r[0] - r[8]) * 2;
    q = {(r[1] + r[3]) / s, 0.25 * s, (r[5] + r[7]) / s, (r[2] - r[6]) / s};
  } else {
    const auto s = std::sqrt(1.0 + r[8] - r[0] - r[4]) * 2;
    q = {(r[2] + r[6]) / s, (r[5] + r[7]) / s, 0.25 * s, (r[3] - r[1]) / s};
  }
  const auto norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  Pose pose = original;
  pose.position = rigid.translation;
  pose.orientation = {q[0] / norm, q[1] / norm, q[2] / norm, q[3] / norm};
  return pose;
}

detail::FlipOperations CreateGpuFlipCheck(
  rclcpp::Node &, const verification::FlipCheckConfig & config,
  const std::vector<verification::MeshSpec> & specs)
{
  auto created = verification::FlipCheck::Create(config, specs);
  if (!created.check) {
    throw std::runtime_error("flip check unavailable (configuration error " +
            std::to_string(static_cast<int>(created.error)) + ")");
  }
  std::shared_ptr<verification::FlipCheck> check(std::move(created.check));
  return {
    [check](const verification::DepthView & depth) {return check->LoadDepth(depth);},
    [check](std::uint32_t mesh, const verification::Intrinsics & intrinsics,
      const verification::Rigid & pose, const verification::MaskView & mask) {
      return check->Check(mesh, intrinsics, pose, mask);
    }};
}

}  // namespace

class InstancePoseSequencer : public rclcpp::Node {
public:
  explicit InstancePoseSequencer(const rclcpp::NodeOptions & options)
  : InstancePoseSequencer(options, CreateGpuFlipCheck) {}

  InstancePoseSequencer(const rclcpp::NodeOptions & options, detail::FlipFactory make_flip)
  : Node("instance_pose_sequencer", options)
  {
    const auto latched = rclcpp::QoS(1).reliable().transient_local();
    status_pub_ = create_publisher<ProviderStatus>("status", latched);
    // Every check of the configuration (parameters, meshes, the flip check's
    // GPU setup) runs before any graph entity is created. A failure is
    // reported CONFIGURATION_INVALID with its reason (OD-477), as the decoder's
    // report is: the node stays loaded with no camera, no graph entity and no
    // action server, so Prepare/Enable fail typed instead of never hearing
    // from the provider.
    std::uint32_t buffer_frames{};
    std::uint32_t meshes{};
    try {
      const auto error = declare_parameter<std::string>("configuration_error", "");
      if (!error.empty()) {throw std::invalid_argument(error);}
      auto config = ReadConfig();
      buffer_frames = config.buffer_frames;
      meshes = config.mesh_count;
      provider_session_ = config.provider_session;
      model_ = std::make_unique<ProviderModel>(std::move(config), 1, Now);
      goal_admission_ = std::make_unique<PendingGoalAdmission>(*model_);
      container_name_ = RequiredText("component_container");
      declare_parameter("expected_nodes", rclcpp::ParameterType::PARAMETER_STRING_ARRAY);
      const auto expected = get_parameter("expected_nodes").as_string_array();
      expected_nodes_ = std::set<std::string>(expected.begin(), expected.end());
      if (expected_nodes_.size() != expected.size() || expected_nodes_.empty()) {
        throw std::invalid_argument("expected_nodes must list distinct node names");
      }
      full_mask_.assign(static_cast<std::size_t>(width_) * height_, 0);
      CreateFlipCheck(meshes, make_flip);
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Perception provider configuration invalid: %s", error.what());
      configuration_invalid_ = error.what();
      if (configuration_invalid_.empty()) {
        configuration_invalid_ = "the perception provider configuration is invalid";
      }
      PublishStatus();
      enabled_sub_ = create_subscription<std_msgs::msg::Bool>("enabled", latched,
          [this](const std_msgs::msg::Bool &) {PublishStatus();});
      return;
    }

    const auto reliable = rclcpp::QoS(1).reliable();
    detect_rgb_ = create_publisher<sensor_msgs::msg::Image>("native/detect/image", reliable);
    detect_camera_ = create_publisher<sensor_msgs::msg::CameraInfo>("native/detect/camera_info",
        reliable);
    // OD-472 X2: the detector kind the configuration selects.
    if (boxes_side_) {
      boxes_sub_ = create_subscription<vision_msgs::msg::Detection2DArray>("native/detections",
          reliable, [this](vision_msgs::msg::Detection2DArray::ConstSharedPtr message) {
            OnDetections(message->header.stamp, [this, message](const Capture & capture) {
              return FromDetections(*message, capture, *boxes_side_);
            });
          });
    } else {
      detections_sub_ = create_subscription<InstanceMasks>("native/detections", reliable,
          [this](InstanceMasks::ConstSharedPtr message) {
            OnDetections(message->header.stamp, [message](const Capture & capture) {
              return FromInstanceMasks(*message, capture);
            });
          });
    }
    meshes_.resize(meshes);
    for (std::uint32_t m = 0; m < meshes; ++m) {
      const auto prefix = "native/mesh_" + std::to_string(m) + "/";
      auto & mesh = meshes_[m];
      mesh.rgb = create_publisher<sensor_msgs::msg::Image>(prefix + "image", reliable);
      mesh.depth = create_publisher<sensor_msgs::msg::Image>(prefix + "depth", reliable);
      mesh.camera = create_publisher<sensor_msgs::msg::CameraInfo>(prefix + "camera_info",
          reliable);
      mesh.mask = create_publisher<sensor_msgs::msg::Image>(prefix + "mask", reliable);
      mesh.pose = create_subscription<vision_msgs::msg::Detection3DArray>(prefix + "pose",
          reliable, [this, m](vision_msgs::msg::Detection3DArray::ConstSharedPtr message) {
            OnPose(m, NativeWork::Estimate, std::move(message));
          });
      mesh.matrix = create_subscription<isaac_ros_tensor_msgs::msg::TensorList>(
        prefix + "matrix", reliable,
        [this, m](isaac_ros_tensor_msgs::msg::TensorList::ConstSharedPtr message) {
          OnMatrix(m, NativeWork::Estimate, std::move(message));
        }, AnyBackend());
      if (!warm_start_) {continue;}
      // The refine route (OD-477 N1): the mesh's tracking node, seeded with
      // the instance's prior pose matrix.
      const auto track = prefix + "track/";
      mesh.track_rgb = create_publisher<sensor_msgs::msg::Image>(track + "image", reliable);
      mesh.track_depth = create_publisher<sensor_msgs::msg::Image>(track + "depth", reliable);
      mesh.track_camera = create_publisher<sensor_msgs::msg::CameraInfo>(track + "camera_info",
          reliable);
      mesh.track_seed = create_publisher<isaac_ros_tensor_msgs::msg::TensorList>(track + "seed",
          reliable);
      mesh.track_pose = create_subscription<vision_msgs::msg::Detection3DArray>(track + "pose",
          reliable, [this, m](vision_msgs::msg::Detection3DArray::ConstSharedPtr message) {
            OnPose(m, NativeWork::Refine, std::move(message));
          });
      mesh.track_matrix = create_subscription<isaac_ros_tensor_msgs::msg::TensorList>(
        track + "matrix", reliable,
        [this, m](isaac_ros_tensor_msgs::msg::TensorList::ConstSharedPtr message) {
          OnMatrix(m, NativeWork::Refine, std::move(message));
        }, AnyBackend());
    }

    // Camera: subscribed only while enabled (OD-466 (8): Disable stops streaming).
    captures_ = std::make_unique<message_filters::Synchronizer<ExactCapture>>(
      ExactCapture(buffer_frames), rgb_sub_, depth_sub_, camera_sub_);
    captures_->registerCallback([this](auto rgb, auto depth, auto camera) {
        OnCapture(std::move(rgb), std::move(depth), std::move(camera));
      });

    PublishStatus();
    // OD-477: the decoder's report that the engine's outputs do not fit the
    // configured model (latched, once).
    decoder_report_sub_ = create_subscription<ProviderStatus>(
      "native/configuration_invalid", latched, [this](const ProviderStatus & message) {
        DrainCancelTerminal();
        if (message.state == ProviderStatus::CONFIGURATION_INVALID) {
          ReportConfigurationInvalid(message.reason);
        }
      });
    enabled_sub_ = create_subscription<std_msgs::msg::Bool>("enabled", latched,
        [this](const std_msgs::msg::Bool & message) {OnEnabled(message.data);});

    composition_client_ = create_client<composition_interfaces::srv::ListNodes>(
      container_name_ + "/_container/list_nodes");
    RCLCPP_INFO(get_logger(), "Awaiting composition service discovery; action unavailable");
    // The construction read is sent once the container's service is matched;
    // the action is offered only when every graph node is constructed.
    timer_ = create_wall_timer(std::chrono::milliseconds(100), [this] {
          if (!composition_client_->service_is_ready()) {return;}
          timer_->cancel();
          BeginConstructionRead();
      });
  }

private:
  using GoalHandle = rclcpp_action::ServerGoalHandle<EstimateInstances>;
  using InstanceMasks = manyforge_perception_interfaces::msg::InstanceMasks;
  using ProviderStatus = manyforge_perception_interfaces::msg::ProviderStatus;
  using ExactCapture = message_filters::sync_policies::ExactTime<
    sensor_msgs::msg::Image, sensor_msgs::msg::Image, sensor_msgs::msg::CameraInfo>;

  std::string RequiredText(const char * name)
  {
    declare_parameter(name, rclcpp::ParameterType::PARAMETER_STRING);
    auto value = get_parameter(name).as_string();
    if (value.empty()) {throw std::invalid_argument(std::string(name) + " is required");}
    return value;
  }

  std::uint32_t Integer(const char * name, std::optional<std::int64_t> default_value = std::nullopt)
  {
    if (default_value) {declare_parameter<std::int64_t>(name, *default_value);} else {
      declare_parameter(name, rclcpp::ParameterType::PARAMETER_INTEGER);
    }
    const auto value = get_parameter(name).as_int();
    if (value < 0 || value > std::numeric_limits<std::uint32_t>::max()) {
      throw std::invalid_argument(std::string(name) + " outside uint32");
    }
    return static_cast<std::uint32_t>(value);
  }

  // Every value comes from the component's Deployment configuration, through
  // the provider launch (no command-line tuning).
  Config ReadConfig()
  {
    Config config;
    config.model_id = RequiredText("model_id");
    config.model_revision = RequiredText("model_revision");
    config.provider_session = Session();
    config.buffer_frames = Integer("buffer_frames", 2);
    config.mask_margin_px = 0;
    config.settle_frames = Integer("settle_frames");
    const auto capture_wait_ns = Number("capture_wait_s") * 1e9;
    if (!std::isfinite(capture_wait_ns) || capture_wait_ns < 1 ||
      capture_wait_ns >= static_cast<double>(std::numeric_limits<Nanoseconds>::max()))
    {
      throw std::invalid_argument("capture_wait_s must be a positive representable duration");
    }
    config.capture_wait_ns = static_cast<Nanoseconds>(std::llround(capture_wait_ns));
    // RF-DETR-Seg needs no box suppression (the decoder's set is final): an IoU
    // above 1 never occurs.
    config.duplicate_iou = 1.0;
    config.mesh_count = Integer("mesh_count");
    declare_parameter("class_mesh", rclcpp::ParameterType::PARAMETER_INTEGER_ARRAY);
    const rclcpp::Parameter class_mesh = get_parameter("class_mesh");
    for (const auto mesh : class_mesh.as_integer_array()) {
      if (mesh < 0 || mesh >= config.mesh_count) {
        throw std::invalid_argument("class_mesh names a mesh outside mesh_count");
      }
      config.class_mesh.push_back(static_cast<std::uint32_t>(mesh));
    }
    if (config.class_mesh.empty()) {throw std::invalid_argument("class_mesh is required");}
    width_ = Integer("image_width");
    height_ = Integer("image_height");
    if (width_ == 0 || height_ == 0) {throw std::invalid_argument("image size is required");}
    // OD-472 X2: the detector kind; a box detector's boxes are in its square
    // letterboxed input.
    declare_parameter("detector_kind", rclcpp::ParameterType::PARAMETER_STRING);
    const auto kind = get_parameter("detector_kind").as_string();
    if (kind == "boxes") {
      boxes_side_ = Integer("detector_input_side");
      if (*boxes_side_ == 0) {throw std::invalid_argument("detector_input_side is required");}
    } else if (kind != "instance_masks") {
      throw std::invalid_argument("detector_kind must be instance_masks or boxes");
    }
    // OD-472 X1, OD-477 N1: the warm start's thresholds, from the component's
    // `warm_start` (the launch passes them only with a reuse policy); with
    // them the graph has one tracking node per mesh (the refine route).
    warm_start_ = declare_parameter<bool>("warm_start", false);
    if (warm_start_) {config.warm = ReadWarm(config.mesh_count);}
    return config;
  }

  double Number(const char * name)
  {
    declare_parameter(name, rclcpp::ParameterType::PARAMETER_DOUBLE);
    return get_parameter(name).as_double();
  }

  WarmSettings ReadWarm(std::uint32_t meshes)
  {
    WarmSettings warm;
    warm.prior_age_enabled = declare_parameter<bool>("prior_age_enabled", true);
    warm.prior_max_age_ns = static_cast<Nanoseconds>(std::llround(Number("prior_max_age_s") * 1e9));
    warm.crop_side = Integer("crop_side");
    warm.max_reuse = Integer("max_reuse");
    warm.matching = {Number("prior_iou"), Number("prior_center_px"), Number("prior_size_ratio")};
    warm.gate = {Number("unchanged_tol_m"), Number("unchanged_max_fraction"),
      Number("small_change_max_fraction"), Number("small_change_max_m"), Number("colour_tol"),
      Number("colour_unchanged_max_fraction"), Number("colour_small_change_max_fraction")};
    const auto translation = Number("refine_max_translation_m");
    const auto rotation = Number("refine_max_rotation_rad");
    // Per mesh: 3 continuous-axis flags, its count of discrete rotations (xyzw).
    declare_parameter("refine_continuous_axes", rclcpp::ParameterType::PARAMETER_BOOL_ARRAY);
    declare_parameter("refine_discrete_counts", rclcpp::ParameterType::PARAMETER_INTEGER_ARRAY);
    declare_parameter("refine_discrete_rotations", rclcpp::ParameterType::PARAMETER_DOUBLE_ARRAY);
    const auto axes = get_parameter("refine_continuous_axes").as_bool_array();
    const auto counts = get_parameter("refine_discrete_counts").as_integer_array();
    const auto rotations = get_parameter("refine_discrete_rotations").as_double_array();
    if (axes.size() != 3U * meshes || counts.size() != meshes) {
      throw std::invalid_argument("refinement symmetries must have one entry per mesh");
    }
    std::size_t next = 0;
    for (std::uint32_t m = 0; m < meshes; ++m) {
      RefinementLimits limits{translation, rotation, {axes[3 * m], axes[3 * m + 1],
          axes[3 * m + 2]}, {}};
      if (counts[m] < 0 || next + 4U * static_cast<std::size_t>(counts[m]) > rotations.size()) {
        throw std::invalid_argument("refine_discrete_rotations is shorter than its counts");
      }
      for (std::int64_t r = 0; r < counts[m]; ++r, next += 4) {
        limits.discrete_symmetries.push_back(
          {rotations[next], rotations[next + 1], rotations[next + 2], rotations[next + 3]});
      }
      warm.refinement.push_back(std::move(limits));
    }
    if (next != rotations.size()) {
      throw std::invalid_argument("refine_discrete_rotations is longer than its counts");
    }
    return warm;
  }

  // One FlipCheck for the meshes whose workpiece model declares the check
  // (OD-469 P2-3); none when no model does. Mesh index = FoundationPose node.
  void CreateFlipCheck(std::uint32_t meshes, detail::FlipFactory make_flip)
  {
    declare_parameter("mesh_files", rclcpp::ParameterType::PARAMETER_STRING_ARRAY);
    declare_parameter("flip_check_enabled", rclcpp::ParameterType::PARAMETER_BOOL_ARRAY);
    declare_parameter("flip_check_accept_scores", rclcpp::ParameterType::PARAMETER_DOUBLE_ARRAY);
    // Per mesh: axis x, y, z, angle_deg, point x, y, z; angle 0 = no ambiguity.
    declare_parameter("flip_check_ambiguities", rclcpp::ParameterType::PARAMETER_DOUBLE_ARRAY);
    const auto depth_tolerance = declare_parameter<double>("flip_check_depth_tolerance_m", 0.002);
    const auto files = get_parameter("mesh_files").as_string_array();
    const auto enabled = get_parameter("flip_check_enabled").as_bool_array();
    const auto scores = get_parameter("flip_check_accept_scores").as_double_array();
    const auto ambiguities = get_parameter("flip_check_ambiguities").as_double_array();
    if (files.size() != meshes || enabled.size() != meshes || scores.size() != meshes ||
      ambiguities.size() != 7U * meshes)
    {
      throw std::invalid_argument("flip check settings must have one entry per mesh");
    }
    flip_checked_ = std::vector<bool>(enabled.begin(), enabled.end());
    if (std::none_of(enabled.begin(), enabled.end(), [](bool value) {return value;})) {return;}
    std::vector<verification::MeshSpec> specs(meshes);
    for (std::uint32_t m = 0; m < meshes; ++m) {
      specs[m].obj_path = files[m];
      specs[m].accept_score = scores[m];
      const auto * a = ambiguities.data() + 7U * m;
      if (enabled[m] && a[3] != 0.0) {
        specs[m].ambiguity = verification::AmbiguityFromAxisAngle(
          {a[0], a[1], a[2]}, a[3], {a[4], a[5], a[6]});
      }
    }
    verification::FlipCheckConfig check;
    check.max_width = width_;
    check.max_height = height_;
    check.depth_tolerance_m = depth_tolerance;
    flip_check_ = make_flip(*this, check, specs);
    check_mask_.resize(full_mask_.size());
    const auto context = get_node_base_interface()->get_context();
    flip_guard_ = std::make_shared<rclcpp::GuardCondition>(context);
    flip_ready_ = std::make_shared<rclcpp::executors::ExecutorNotifyWaitable>(
      [this] {FinishFlip();});
    flip_ready_->add_guard_condition(flip_guard_);
    get_node_waitables_interface()->add_waitable(flip_ready_, nullptr);
    flip_thread_ = std::jthread([this](std::stop_token stop) {RunFlipChecks(stop);});
  }

  // OD-478 (Q2): the first report means the model is loaded: nothing is
  // echoed before every graph node is constructed (the host's Prepare waits
  // for it), except an invalid configuration.
  void PublishStatus()
  {
    if (!constructed_ && configuration_invalid_.empty()) {return;}
    ProviderStatus status;
    if (!configuration_invalid_.empty()) {
      status.state = ProviderStatus::CONFIGURATION_INVALID;
      status.reason = configuration_invalid_;
    } else {
      status.state = accepting_ ? ProviderStatus::ACCEPTING : ProviderStatus::NOT_ACCEPTING;
    }
    status_pub_->publish(status);
  }

  void OnEnabled(bool enabled)
  {
    // A configuration found invalid stays reported (OD-477): no camera, no goal.
    if (enabled != accepting_ && configuration_invalid_.empty()) {
      if (enabled) {
        const auto camera_qos = rclcpp::SensorDataQoS();
        rgb_sub_.subscribe(this, "camera/image", camera_qos, AnyBackend());
        depth_sub_.subscribe(this, "camera/depth", camera_qos, AnyBackend());
        camera_sub_.subscribe(this, "camera/camera_info", camera_qos);
      } else {
        rgb_sub_.unsubscribe();
        depth_sub_.unsubscribe();
        camera_sub_.unsubscribe();
      }
      accepting_ = enabled;
    }
    PublishStatus();
  }

  void OnCapture(
    sensor_msgs::msg::Image::ConstSharedPtr rgb, sensor_msgs::msg::Image::ConstSharedPtr depth,
    sensor_msgs::msg::CameraInfo::ConstSharedPtr camera)
  {
    DrainCancelTerminal();
    Capture capture;
    try {
      capture = FromCapture(std::move(rgb), std::move(depth), std::move(camera),
          CaptureSize{width_, height_});
    } catch (const CaptureConfigurationMismatch & error) {
      ReportConfigurationInvalid(error.what());
      return;
    } catch (const std::exception & error) {
      RCLCPP_ERROR_THROTTLE(get_logger(), *get_clock(), 5000, "capture rejected: %s",
        error.what());
      return;
    }
    Update update;
    try {
      update = model_->ReceiveCapture(std::move(capture), Now());
    } catch (const std::invalid_argument & error) {
      RCLCPP_ERROR_THROTTLE(get_logger(), *get_clock(), 5000, "capture rejected: %s",
        error.what());
      return;
    }
    Apply(std::move(update));
  }

  // OD-477: a configuration found invalid (a graph node that did not load,
  // e.g. the decoder refusing its parameters, or the decoder's report at the
  // first frame) is reported on the status echo with its reason; the host's
  // Enable fails `perception_configuration_invalid`. The provider keeps
  // running: not accepting, cameras unsubscribed, a request in flight fails
  // `invalid_native_detection` (its detection never comes). The first report
  // stays until the provider is restarted (Prepare or Recover).
  void ReportConfigurationInvalid(const std::string & what)
  {
    if (!configuration_invalid_.empty()) {return;}
    RCLCPP_ERROR(get_logger(), "Perception provider configuration invalid: %s", what.c_str());
    configuration_invalid_ = what.empty() ? "the perception provider configuration is invalid" : what;
    if (accepting_) {
      rgb_sub_.unsubscribe();
      depth_sub_.unsubscribe();
      camera_sub_.unsubscribe();
      accepting_ = false;
    }
    PublishStatus();
    if (model_->busy() && current_goal_) {
      native_.reset();
      pose_pair_.ClearPair();
      Apply(model_->FailJob(FailureReason::kInvalidNativeDetection, Now()));
    }
  }

  void BeginConstructionRead()
  {
    construction_read_started_ = true;
    RCLCPP_INFO(get_logger(), "Awaiting one composition construction read; action unavailable");
    try {
      composition_client_->async_send_request(
        std::make_shared<composition_interfaces::srv::ListNodes::Request>(),
        [this](rclcpp::Client<composition_interfaces::srv::ListNodes>::SharedFuture future) {
          try {
            const auto response = future.get();
            if (!response || response->full_node_names.size() != expected_nodes_.size() ||
            response->unique_ids.size() != expected_nodes_.size() ||
            std::set<std::string>(response->full_node_names.begin(),
              response->full_node_names.end()) != expected_nodes_ ||
            std::set<std::uint64_t>(response->unique_ids.begin(),
              response->unique_ids.end()).size() != expected_nodes_.size())
            {
              throw std::runtime_error(
                "the perception graph differs from the expected nodes; inspect load errors");
            }
            StartActionServer();
            constructed_ = true;
            PublishStatus();
            RCLCPP_INFO(get_logger(), "Perception graph constructed; action available");
          } catch (const std::exception & error) {
            ReportConfigurationInvalid(error.what());
          }
        });
    } catch (const std::exception & error) {
      ReportConfigurationInvalid(error.what());
    }
  }

  void StartActionServer()
  {
    action_ = rclcpp_action::create_server<EstimateInstances>(this, "estimate_instances",
        [this](const auto & id, const auto goal) {
          DrainCancelTerminal();
          if (!accepting_) {return rclcpp_action::GoalResponse::REJECT;}
          try {
            auto request = FromGoal(*goal);
            if (auto reason = goal_admission_->Prepare(std::move(request), id, Now())) {
              RCLCPP_WARN(get_logger(), "Goal rejected: %s", reason->c_str());
              return rclcpp_action::GoalResponse::REJECT;
            }
          // A failed framework goal-response send can omit the accepted
          // callback. This decision therefore owns no model job or effects.
            return rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE;
          } catch (const std::exception & error) {
            RCLCPP_WARN(get_logger(), "Goal rejected: %s", error.what());
            return rclcpp_action::GoalResponse::REJECT;
          }
      },
        [this](const std::shared_ptr<GoalHandle> handle) {
          DrainCancelTerminal();
          Apply(model_->Tick(Now()));
          if (handle != current_goal_) {return rclcpp_action::CancelResponse::REJECT;}
          auto update = model_->Cancel(Now());
          if (update.results.size() != 1 || update.results.front().outcome != Outcome::Cancelled) {
            Apply(std::move(update));
            return rclcpp_action::CancelResponse::REJECT;
          }
          pending_cancel_ = CancelTerminal{handle, std::move(update.results.front())};
          current_goal_.reset();
          native_.reset();
          pose_pair_.ClearPair();
          Schedule();
          return rclcpp_action::CancelResponse::ACCEPT;
      },
        [this](const std::shared_ptr<GoalHandle> handle) {
        // rclcpp_action invokes accepted synchronously after its goal callback
        // in the same default callback group, so there is only one pending one.
          auto update = goal_admission_->Commit(handle->get_goal_id(), Now());
          if (!update.accepted) {
            Result rejected;
            rejected.request_id = handle->get_goal()->request_id;
            rejected.attempt = handle->get_goal()->attempt;
            rejected.provider_session = provider_session_;
            handle->abort(std::make_shared<EstimateInstances::Result>(ToResult(rejected)));
            return;
          }
          if (current_goal_) {
            if (update.results.empty()) {
              throw std::logic_error("accepted goal did not retire old job");
            }
            DeliverResult(update.results.front());
            update.results.erase(update.results.begin());
          }
          current_goal_ = handle;
          Apply(std::move(update));
      });
  }

  void DrainCancelTerminal()
  {
    if (!pending_cancel_) {return;}
    // The framework enters canceling after returning from our cancel callback,
    // before any other callback in this mutually exclusive group can execute.
    auto terminal = std::move(*pending_cancel_);
    pending_cancel_.reset();
    terminal.handle->canceled(std::make_shared<EstimateInstances::Result>(ToResult(
        terminal.result)));
  }

  void DeliverResult(const Result & result)
  {
    if (!current_goal_) {throw std::logic_error("result has no current action handle");}
    auto message = std::make_shared<EstimateInstances::Result>(ToResult(result));
    if (result.outcome == Outcome::Failed || result.outcome == Outcome::Cancelled) {
      // Server preemption has no client cancel transition. Its authoritative
      // payload is CANCELLED; use the standard abort API, never private state.
      current_goal_->abort(message);
    } else {current_goal_->succeed(message);}
    current_goal_.reset();
    native_.reset();
    pose_pair_.ClearPair();
  }

  void Apply(Update update)
  {
    for (const auto & feedback : update.feedback) {
      if (!current_goal_) {throw std::logic_error("feedback has no current action handle");}
      current_goal_->publish_feedback(std::make_shared<EstimateInstances::Feedback>(ToFeedback(
          feedback)));
    }
    for (const auto & result : update.results) {DeliverResult(result);}
    if (update.admission) {Publish(std::move(*update.admission));}
    Schedule();
  }

  // The camera freshness deadline applies until capture. The independent
  // best-effort work budget applies only after detection (OD-466 (2)).
  void Schedule()
  {
    if (!construction_read_started_) {return;}
    if (timer_) {timer_->cancel();}
    auto deadline = model_->next_deadline();
    if (pending_cancel_) {deadline = Now();}
    if (!deadline) {return;}
    const auto delay = std::max(Nanoseconds(1), *deadline - Now());
    timer_ = create_wall_timer(std::chrono::nanoseconds(delay), [this] {
          timer_->cancel();
          DrainCancelTerminal();
          Apply(model_->Tick(Now()));
      });
  }

  void Publish(Admission admission)
  {
    bool publication_started = false;
    try {
      const bool estimate = admission.work == NativeWork::Estimate;
      const bool refine = admission.work == NativeWork::Refine;
      // The model admits Refine only with warm settings, which the graph's
      // tracking nodes come with (OD-477 N1).
      if (refine && !warm_start_) {
        throw std::logic_error("a refine admission without the tracking route");
      }
      // The instance mask: FoundationPose's input (estimate) and the flip
      // check's, which checks a refined pose too.
      if ((estimate || refine) && admission.detection && admission.detection->mask) {
        painted_ = PaintMask(*admission.detection->mask, width_, height_, painted_, full_mask_);
      }
      auto packet = MakeNativeInputs(admission, 0,
          estimate && admission.detection && admission.detection->mask ? &full_mask_ : nullptr);
      // Construct all outgoing owned messages before the final model check.
      auto rgb = std::make_unique<sensor_msgs::msg::Image>(std::move(packet.rgb));
      auto camera = std::make_unique<sensor_msgs::msg::CameraInfo>(std::move(packet.camera));
      auto depth =
        packet.depth ? std::make_unique<sensor_msgs::msg::Image>(std::move(*packet.depth)) :
        nullptr;
      auto mask =
        packet.mask ? std::make_unique<sensor_msgs::msg::Image>(std::move(*packet.mask)) : nullptr;
      auto seed = packet.seed ?
        std::make_unique<isaac_ros_tensor_msgs::msg::TensorList>(std::move(*packet.seed)) :
        nullptr;
      auto confirmation = model_->ConfirmAdmission(admission.processing_stamp_ns, Now());
      if (!confirmation.accepted) {Apply(std::move(confirmation)); return;}
      native_ = admission;
      pose_pair_.ClearPair();
      publication_started = true;
      if (estimate) {
        auto & mesh = meshes_.at(admission.mesh);
        mesh.mask->publish(std::move(mask));
        mesh.camera->publish(std::move(camera));
        mesh.depth->publish(std::move(depth));
        mesh.rgb->publish(std::move(rgb));
      } else if (refine) {
        auto & mesh = meshes_.at(admission.mesh);
        mesh.track_seed->publish(std::move(seed));
        mesh.track_camera->publish(std::move(camera));
        mesh.track_depth->publish(std::move(depth));
        mesh.track_rgb->publish(std::move(rgb));
      } else {
        detect_camera_->publish(std::move(camera));
        detect_rgb_->publish(std::move(rgb));
      }
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Native publication failed: %s", error.what());
      Apply(model_->FailNative(admission.processing_stamp_ns, FailureReason::kNativePublicationFailed,
          publication_started, Now()));
    }
  }

  template<typename Translate>
  void OnDetections(const builtin_interfaces::msg::Time & header_stamp, Translate translate)
  {
    DrainCancelTerminal();
    const auto parsed_stamp = OutputStamp(header_stamp, "detector");
    if (!parsed_stamp) {Apply(model_->DiscardNativeOutput(Now())); return;}
    const auto stamp = *parsed_stamp;
    if (!native_ || native_->work != NativeWork::Detect ||
      native_->processing_stamp_ns != stamp || model_->awaited_stamp() != stamp)
    {
      Apply(model_->DiscardNativeOutput(Now()));
      return;
    }
    std::vector<Detection> detections;
    try {
      detections = translate(*native_->capture);
    } catch (const DeviceCopyFailed & error) {
      // OD-471 C1: the matching request fails gpu_failure; nothing is latched.
      RCLCPP_ERROR(get_logger(), "Detector output unreadable: %s", error.what());
      Apply(model_->FailJob(FailureReason::kGpuFailure, Now()));
      return;
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Detector instances rejected: %s", error.what());
      Apply(model_->FailNative(stamp, FailureReason::kInvalidNativeDetection, true, Now()));
      return;
    }
    Apply(model_->ReceiveDetections(stamp, std::move(detections), Now()));
  }

  // `work`: the node the output came from, the mesh's estimator (Estimate)
  // or its tracking node (Refine).
  bool CurrentPose(std::uint32_t mesh, NativeWork work, Nanoseconds stamp) const
  {
    return native_ && native_->work == work && native_->mesh == mesh &&
           native_->processing_stamp_ns == stamp && model_->awaited_stamp() == stamp;
  }

  void OnPose(
    std::uint32_t mesh, NativeWork work,
    vision_msgs::msg::Detection3DArray::ConstSharedPtr message)
  {
    DrainCancelTerminal();
    const auto parsed_stamp = OutputStamp(message->header.stamp, "pose");
    if (!parsed_stamp) {Apply(model_->DiscardNativeOutput(Now())); return;}
    if (!CurrentPose(mesh, work, *parsed_stamp) || pose_pair_.has_pose()) {
      // Another job's output frees its node (it may release a held estimate).
      Apply(model_->DiscardNativeOutput(Now(), *parsed_stamp));
      return;
    }
    pose_pair_.SetPose(std::move(message));
    CompletePosePair();
  }

  void OnMatrix(
    std::uint32_t mesh, NativeWork work,
    isaac_ros_tensor_msgs::msg::TensorList::ConstSharedPtr message)
  {
    DrainCancelTerminal();
    const auto parsed_stamp = OutputStamp(message->header.stamp, "matrix");
    if (!parsed_stamp) {Apply(model_->DiscardNativeOutput(Now())); return;}
    if (!CurrentPose(mesh, work, *parsed_stamp) || pose_pair_.has_matrix()) {
      Apply(model_->DiscardNativeOutput(Now(), *parsed_stamp));
      return;
    }
    pose_pair_.SetMatrix(std::move(message));
    CompletePosePair();
  }

  std::optional<Nanoseconds> OutputStamp(
    const builtin_interfaces::msg::Time & stamp,
    const char * source)
  {
    try {return SourceTime(stamp);} catch (const std::invalid_argument & error) {
      RCLCPP_ERROR(get_logger(), "Discarding malformed %s header: %s", source, error.what());
      return std::nullopt;
    }
  }

  void CompletePosePair()
  {
    // When a withdrawn check is finishing, the new pair stays in the normal
    // input slots. Cancel and preempt already clear those slots.
    const auto pair = pose_pair_.TakePair();
    if (!pair) {return;}
    const auto stamp = native_->processing_stamp_ns;
    std::optional<Pose> pose;
    try {
      pose = FromNativePose(*pair->first, *pair->second, stamp, native_->capture->frame_id);
    } catch (const DeviceCopyFailed & error) {
      // OD-471 C1: a GPU failure fails the request; it is never an absent pose.
      RCLCPP_ERROR(get_logger(), "Native pose matrix unreadable: %s", error.what());
      Apply(model_->FailJob(FailureReason::kGpuFailure, Now()));
      return;
    } catch (const std::exception & error) {
      RCLCPP_ERROR(get_logger(), "Native pose pair rejected: %s", error.what());
    }
    if (!pose || !flip_check_ || !flip_checked_[native_->mesh]) {
      Apply(model_->ReceivePose(stamp, std::move(pose), Now()));
      return;
    }
    pose_pair_.BeginCheck(full_mask_, check_mask_, painted_, check_box_);
    {
      std::lock_guard lock(flip_mutex_);
      flip_request_.emplace(FlipRequest{stamp, native_->mesh, native_->capture, *pose});
    }
    native_.reset();
    flip_wake_.notify_one();
  }

  struct FlipRequest
  {
    Nanoseconds stamp;
    std::uint32_t mesh;
    std::shared_ptr<const Capture> capture;
    Pose pose;
  };
  struct FlipAnswer
  {
    Nanoseconds stamp;
    Pose original;
    verification::CheckResult result;
  };

  void RunFlipChecks(std::stop_token stop)
  {
    std::weak_ptr<const Capture> uploaded;
    while (!stop.stop_requested()) {
      std::unique_lock lock(flip_mutex_);
      if (!flip_wake_.wait(lock, stop, [this] {return flip_request_.has_value();})) {return;}
      auto request = std::move(*flip_request_);
      flip_request_.reset();
      lock.unlock();
      const auto & image = request.capture->depth;
      verification::CheckResult checked;
      if (uploaded.lock() != request.capture) {
        checked.status = flip_check_->load_depth(verification::DepthView{
            reinterpret_cast<const float *>(image.data->data()), image.width, image.height,
            image.step, verification::Memory::Host});
        if (checked.status == verification::CheckStatus::Checked) {uploaded = request.capture;}
      }
      if (checked.status == verification::CheckStatus::Checked) {
        const auto & k = request.capture->intrinsics;
        const auto & box = check_box_;
        checked = flip_check_->check(request.mesh,
            verification::Intrinsics{k[0], k[4], k[2], k[5]}, RigidOf(request.pose),
            verification::MaskView{check_mask_.data(), width_,
              verification::PixelBox{static_cast<std::uint32_t>(box.x),
                static_cast<std::uint32_t>(box.y), static_cast<std::uint32_t>(box.x + box.width),
                static_cast<std::uint32_t>(box.y + box.height)},
              verification::Memory::Host});
      }
      lock.lock();
      flip_answer_.emplace(FlipAnswer{request.stamp, request.pose, checked});
      lock.unlock();
      flip_guard_->trigger();
    }
  }

  void FinishFlip()
  {
    std::optional<FlipAnswer> answer;
    {
      std::lock_guard lock(flip_mutex_);
      answer.swap(flip_answer_);
    }
    if (!answer) {return;}
    DrainCancelTerminal();
    const auto stamp = answer->stamp;
    if (!pose_pair_.FinishCheck(stamp, model_->awaited_stamp())) {
      Apply(model_->DiscardNativeOutput(Now(), stamp));
      CompletePosePair();
      return;
    }
    const auto & checked = answer->result;
    if (checked.status == verification::CheckStatus::Checked &&
      checked.verdict != verification::Verdict::Rejected)
    {
      Apply(model_->ReceivePose(stamp, PoseOf(checked.pose, answer->original), Now(), checked.score));
    } else if (checked.status == verification::CheckStatus::Checked ||
      checked.status == verification::CheckStatus::NoDepth)
    {
      Apply(model_->ReceivePose(stamp, std::nullopt, Now(), std::nullopt, kPoseRejected));
    } else {
      Apply(model_->FailJob(FailureReason::kGpuFailure, Now()));
    }
  }

  struct MeshNode
  {
    rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr rgb, depth, mask;
    rclcpp::Publisher<sensor_msgs::msg::CameraInfo>::SharedPtr camera;
    rclcpp::Subscription<vision_msgs::msg::Detection3DArray>::SharedPtr pose;
    rclcpp::Subscription<isaac_ros_tensor_msgs::msg::TensorList>::SharedPtr matrix;
    // The refine route (OD-477 N1): set only with warm settings.
    rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr track_rgb, track_depth;
    rclcpp::Publisher<sensor_msgs::msg::CameraInfo>::SharedPtr track_camera;
    rclcpp::Publisher<isaac_ros_tensor_msgs::msg::TensorList>::SharedPtr track_seed;
    rclcpp::Subscription<vision_msgs::msg::Detection3DArray>::SharedPtr track_pose;
    rclcpp::Subscription<isaac_ros_tensor_msgs::msg::TensorList>::SharedPtr track_matrix;
  };
  struct CancelTerminal
  {
    std::shared_ptr<GoalHandle> handle;
    Result result;
  };
  std::unique_ptr<ProviderModel> model_;
  std::unique_ptr<PendingGoalAdmission> goal_admission_;
  std::string container_name_;
  std::set<std::string> expected_nodes_;
  std::string provider_session_;
  std::uint32_t width_{}, height_{};
  // OD-477 N1: the warm settings and the tracking nodes are configured.
  bool warm_start_{};
  bool construction_read_started_{};
  bool accepting_{};
  // OD-477: the reason the configuration is invalid; empty while it is valid.
  std::string configuration_invalid_;
  bool constructed_{};
  // The estimate's full-image instance mask (FoundationPose input and the flip
  // check's), sized at configuration; `painted_` is its painted rectangle.
  std::vector<std::uint8_t> full_mask_;
  Box painted_;
  std::optional<detail::FlipOperations> flip_check_;
  std::vector<bool> flip_checked_;
  std::vector<std::uint8_t> check_mask_;
  Box check_box_;
  std::mutex flip_mutex_;
  std::condition_variable_any flip_wake_;
  std::optional<FlipRequest> flip_request_;
  std::optional<FlipAnswer> flip_answer_;
  std::shared_ptr<rclcpp::GuardCondition> flip_guard_;
  std::shared_ptr<rclcpp::executors::ExecutorNotifyWaitable> flip_ready_;
  rclcpp::Publisher<sensor_msgs::msg::Image>::SharedPtr detect_rgb_;
  rclcpp::Publisher<sensor_msgs::msg::CameraInfo>::SharedPtr detect_camera_;
  rclcpp::Subscription<InstanceMasks>::SharedPtr detections_sub_;
  rclcpp::Subscription<vision_msgs::msg::Detection2DArray>::SharedPtr boxes_sub_;
  // OD-472 X2: a box detector's square input side; absent for instance masks.
  std::optional<std::uint32_t> boxes_side_;
  std::vector<MeshNode> meshes_;
  message_filters::Subscriber<sensor_msgs::msg::Image> rgb_sub_, depth_sub_;
  message_filters::Subscriber<sensor_msgs::msg::CameraInfo> camera_sub_;
  std::unique_ptr<message_filters::Synchronizer<ExactCapture>> captures_;
  rclcpp::Publisher<ProviderStatus>::SharedPtr status_pub_;
  rclcpp::Subscription<ProviderStatus>::SharedPtr decoder_report_sub_;
  rclcpp::Subscription<std_msgs::msg::Bool>::SharedPtr enabled_sub_;
  rclcpp::Client<composition_interfaces::srv::ListNodes>::SharedPtr composition_client_;
  rclcpp_action::Server<EstimateInstances>::SharedPtr action_;
  rclcpp::TimerBase::SharedPtr timer_;
  std::shared_ptr<GoalHandle> current_goal_;
  std::optional<CancelTerminal> pending_cancel_;
  std::optional<Admission> native_;
  PosePairHandoff<vision_msgs::msg::Detection3DArray::ConstSharedPtr,
    isaac_ros_tensor_msgs::msg::TensorList::ConstSharedPtr> pose_pair_;
  // Last member: stop and join before releasing the guard, mask or GPU state.
  std::jthread flip_thread_;
};

std::shared_ptr<rclcpp::Node> detail::MakeInstancePoseSequencer(
  const rclcpp::NodeOptions & options, detail::FlipFactory make_flip)
{
  return std::make_shared<InstancePoseSequencer>(options, make_flip);
}

}  // namespace manyforge::perception

RCLCPP_COMPONENTS_REGISTER_NODE(manyforge::perception::InstancePoseSequencer)
