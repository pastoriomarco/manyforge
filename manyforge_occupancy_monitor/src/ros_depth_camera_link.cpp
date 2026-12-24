#include "ros_depth_camera_link.hpp"

#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_perception_provider/host_bytes.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <sensor_msgs/msg/camera_info.hpp>
#include <sensor_msgs/msg/image.hpp>
#include <sensor_msgs/msg/point_cloud2.hpp>
#include <sensor_msgs/msg/point_field.hpp>
#include <tf2/buffer_core.hpp>
#include <tf2/exceptions.hpp>

#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace manyforge::occupancy_monitor {
namespace {

/// The header stamp in nanoseconds; 0 for a malformed one (refused as
/// invalid_stamp), checked before any rclcpp::Time is built.
std::int64_t StampNs(const builtin_interfaces::msg::Time &stamp) {
  if (stamp.sec < 0 || stamp.nanosec >= 1'000'000'000U) return 0;
  return static_cast<std::int64_t>(stamp.sec) * 1'000'000'000 +
         static_cast<std::int64_t>(stamp.nanosec);
}

/// One binding's transforms: the host buffer of that binding, at the exact
/// stamp (tf2 reads zero as "latest": refused), never waiting.
class BufferTransforms final : public IStampedTransforms {
 public:
  explicit BufferTransforms(std::shared_ptr<tf2::BufferCore> buffer)
      : buffer_(std::move(buffer)) {}
  std::optional<core::Pose3DTO> Lookup(const std::string &target, const std::string &source,
                                       const std::int64_t stamp_ns) const override {
    if (stamp_ns <= 0 || !buffer_) return std::nullopt;
    try {
      const auto stamped = buffer_->lookupTransform(
          target, source, tf2::TimePoint(std::chrono::nanoseconds(stamp_ns)));
      const auto &t = stamped.transform;
      return core::Pose3DTO{{t.translation.x, t.translation.y, t.translation.z},
                            {t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w}};
    } catch (const tf2::TransformException &) {
      return std::nullopt;
    }
  }
  bool Awaiting(const std::string &target, const std::string &source,
                const std::int64_t stamp_ns) const override {
    if (stamp_ns <= 0 || !buffer_) return false;
    try {
      // Time zero: the chain at its newest common time (tf2 stamps the
      // result with it; zero for a chain of static transforms only).
      const auto newest = buffer_->lookupTransform(target, source, tf2::TimePointZero);
      const auto newest_ns = StampNs(newest.header.stamp);
      return newest_ns > 0 && newest_ns < stamp_ns;
    } catch (const tf2::TransformException &) {
      return false;
    }
  }

 private:
  const std::shared_ptr<tf2::BufferCore> buffer_;
};

/// The received message itself; its bytes reach host memory on the owner.
class ImagePayload final : public IDepthPayload {
 public:
  explicit ImagePayload(std::shared_ptr<const sensor_msgs::msg::Image> image)
      : image_(std::move(image)) {}
  std::size_t Size() const noexcept override { return image_->data.size(); }
  std::shared_ptr<const std::vector<std::uint8_t>> Host() const override {
    try {
      // CPU: aliased (the message stays alive); another backend: one copy.
      return perception::HostBytes(image_, image_->data);
    } catch (const perception::DeviceCopyFailed &) {
      return nullptr;  // dropped as device_copy_failed
    }
  }

 private:
  const std::shared_ptr<const sensor_msgs::msg::Image> image_;
};


}  // namespace

/// One set of subscriptions: one binding of the inbox.
struct RosDepthCameraLink::State final {
  /// The host's rebind gate (callbacks run only once it is open).
  std::shared_ptr<std::atomic<bool>> active;
  std::shared_ptr<OccupancyInbox> inbox;
  std::uint64_t binding{};
  std::vector<rclcpp::SubscriptionBase::SharedPtr> subscriptions;
  /// The viewer's topic; null without one.
  rclcpp::Publisher<sensor_msgs::msg::PointCloud2>::SharedPtr viewer;
};

struct RosDepthCameraLink::Rebind final {
  std::shared_ptr<State> old_state;
  std::shared_ptr<State> replacement;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
  rclcpp::Node::SharedPtr node;
  rclcpp::Clock::SharedPtr stamp_clock;
  std::shared_ptr<tf2::BufferCore> buffer;
};

RosDepthCameraLink::RosDepthCameraLink(
    rclcpp::Node::SharedPtr node, OccupancyMapSettings settings,
    std::shared_ptr<core::IClock> clock,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
    std::string viewer_topic)
    : settings_(std::move(settings)),
      clock_(std::move(clock)),
      viewer_topic_(std::move(viewer_topic)),
      node_(std::move(node)),
      owner_(owner),
      buffer_(owner ? owner->transform_buffer() : nullptr) {
  if (!node_) throw core::ProblemError("node", core::ProblemKind::missing);
  if (!clock_) throw core::ProblemError("clock", core::ProblemKind::missing);
  stamp_clock_ = node_->get_clock();
  // ROS entities are created and destroyed on the host's entity owner only;
  // a link without one (a non-ROS fixture, Mock) has no streams.
  const bool streams = std::any_of(settings_.cameras.begin(), settings_.cameras.end(),
                                   [](const auto &camera) { return !camera.depth_topic.empty(); });
  if ((streams || !viewer_topic_.empty()) && !owner)
    throw core::ProblemError("ros_entity_owner", core::ProblemKind::missing);
}

std::int64_t RosDepthCameraLink::StampNow() const {
  rclcpp::Clock::SharedPtr clock;
  {
    const std::lock_guard lock(state_mutex_);
    clock = stamp_clock_;
  }
  return clock->now().nanoseconds();
}

std::shared_ptr<RosDepthCameraLink::State> RosDepthCameraLink::CreateState(
    rclcpp::Node::SharedPtr node,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner,
    std::shared_ptr<std::atomic<bool>> active, std::shared_ptr<OccupancyInbox> inbox,
    std::shared_ptr<tf2::BufferCore> buffer) {
  std::shared_ptr<State> result;
  auto create = [&] {
    auto state = std::make_shared<State>();
    state->active = std::move(active);
    state->inbox = inbox;
    state->binding = inbox->ReserveBinding();
    const std::shared_ptr<const IStampedTransforms> transforms =
        std::make_shared<BufferTransforms>(buffer);
    const auto budget = static_cast<std::int64_t>(settings_.stream_budget_s * 1e9);
    const auto qos = rclcpp::SensorDataQoS().keep_last(1);
    for (std::size_t index = 0; index != settings_.cameras.size(); ++index) {
      const auto &camera = settings_.cameras[index];
      if (camera.depth_topic.empty()) continue;  // no streams (Mock)
      // Callbacks hold the inbox only and hand on: the latest image
      // replaces a waiting one.
      state->subscriptions.push_back(node->create_subscription<sensor_msgs::msg::Image>(
          camera.depth_topic, qos,
          [active = state->active, inbox, binding = state->binding, index, transforms,
           clock = clock_, budget](std::shared_ptr<const sensor_msgs::msg::Image> image) {
            if (!active->load(std::memory_order_acquire)) return;
            DepthFrame frame;
            frame.stamp_ns = StampNs(image->header.stamp);
            frame.frame_id = image->header.frame_id;
            frame.width = image->width;
            frame.height = image->height;
            frame.step = image->step;
            frame.encoding = image->encoding;
            frame.big_endian = image->is_bigendian != 0U;
            const auto received = clock->now();
            frame.received_ns = received;
            frame.transforms = transforms;
            frame.payload = std::make_shared<ImagePayload>(std::move(image));
            const auto offered = inbox->OfferDepth(binding, index, std::move(frame));
            // OD-499 (57) F11: the current binding's stream turns fresh
            // (stale is timed by NextStateChangeAt); not once per image,
            // never for a retired binding.
            if (offered.accepted && (!offered.previous_received_ns ||
                                     received - *offered.previous_received_ns > budget))
              core::NotifyComponentChange();
          }));
      state->subscriptions.push_back(node->create_subscription<sensor_msgs::msg::CameraInfo>(
          camera.camera_info_topic, qos,
          [active = state->active, inbox, binding = state->binding,
           index](const sensor_msgs::msg::CameraInfo &info) {
            if (!active->load(std::memory_order_acquire)) return;
            CameraInfoFrame frame;
            // The rectified projection (the depth topics are rectified);
            // an uncalibrated camera (p all zero) falls back to k.
            const bool projected = info.p[0] != 0.0;
            frame.intrinsics = projected
                                   ? PinholeIntrinsics{info.p[0], info.p[5], info.p[2], info.p[6],
                                                       info.width, info.height}
                                   : PinholeIntrinsics{info.k[0], info.k[4], info.k[2], info.k[5],
                                                       info.width, info.height};
            frame.monocular = !projected || (info.p[3] == 0.0 && info.p[7] == 0.0);
            frame.frame_id = info.header.frame_id;
            inbox->OfferCameraInfo(binding, index, std::move(frame));
          }));
    }
    // The viewer's messages are large and only the newest matters: one
    // kept, reliable (the bridge subscribes best effort).
    if (!viewer_topic_.empty())
      state->viewer =
          node->create_publisher<sensor_msgs::msg::PointCloud2>(viewer_topic_, rclcpp::QoS(1));
    result = owner ? owner->retain_entity(std::move(state)) : std::move(state);
  };
  // On the entity owner; without one there is no subscription to create
  // (the constructor refuses streams without an owner).
  if (owner)
    owner->invoke_creation(create);
  else
    create();
  return result;
}

void RosDepthCameraLink::Subscribe(std::shared_ptr<OccupancyInbox> inbox) {
  rclcpp::Node::SharedPtr node;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::shared_ptr<tf2::BufferCore> buffer;
  {
    const std::lock_guard lock(state_mutex_);
    node = node_;
    owner = owner_.lock();
    buffer = buffer_;
  }
  auto state = CreateState(node, owner, std::make_shared<std::atomic<bool>>(true), inbox, buffer);
  std::shared_ptr<State> replaced;  // released after the lock
  const std::lock_guard lock(state_mutex_);
  // Only this binding's images and camera_info are taken from here on.
  inbox->ActivateBinding(state->binding);
  replaced = std::exchange(state_, std::move(state));
}

void RosDepthCameraLink::Unsubscribe() {
  std::shared_ptr<State> replaced;
  const std::lock_guard lock(state_mutex_);
  replaced = std::move(state_);
  state_.reset();
  if (replaced) replaced->inbox->Retire();
}

bool RosDepthCameraLink::Subscribed() const {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  return state && state->viewer && state->active->load(std::memory_order_acquire) &&
         state->viewer->get_subscription_count() != 0U;
}

void RosDepthCameraLink::Publish(const std::span<const std::uint8_t> records,
                                 const std::size_t leaves, const std::int64_t stamp_ns) {
  std::shared_ptr<State> state;
  {
    const std::lock_guard lock(state_mutex_);
    state = state_;
  }
  if (!state || !state->viewer || !state->active->load(std::memory_order_acquire)) return;
  auto message = std::make_unique<sensor_msgs::msg::PointCloud2>();
  message->header.frame_id = settings_.frame;
  message->header.stamp.sec = static_cast<std::int32_t>(stamp_ns / 1'000'000'000);
  message->header.stamp.nanosec = static_cast<std::uint32_t>(stamp_ns % 1'000'000'000);
  message->height = 1;
  message->width = static_cast<std::uint32_t>(leaves);
  message->point_step = static_cast<std::uint32_t>(kViewerLeafBytes);
  message->row_step = static_cast<std::uint32_t>(leaves * kViewerLeafBytes);
  message->is_bigendian = std::endian::native == std::endian::big;
  message->is_dense = true;
  std::uint32_t offset = 0;
  for (const char *name : {"x", "y", "z", "size"}) {
    sensor_msgs::msg::PointField field;
    field.name = name;
    field.offset = offset;
    field.datatype = sensor_msgs::msg::PointField::FLOAT32;
    field.count = 1;
    message->fields.push_back(std::move(field));
    offset += 4;
  }
  message->data.assign(records.begin(), records.end());
  state->viewer->publish(std::move(message));
}

std::shared_ptr<void> RosDepthCameraLink::Stage(const std::shared_ptr<Owner> &expected,
                                                const std::shared_ptr<Owner> &owner, Gate active) {
  if (!expected || !owner || !active || active->load(std::memory_order_acquire))
    throw std::invalid_argument("occupancy camera ROS rebind requires an inactive gate and owner");
  std::shared_ptr<State> old;
  {
    const std::lock_guard lock(state_mutex_);
    if (owner_.lock() != expected)
      throw std::invalid_argument("occupancy camera ROS rebind owner changed");
    old = state_;
  }
  // Everything Commit sets is made here (Commit must not allocate).
  auto buffer = owner->transform_buffer();
  // Unsubscribed (not prepared): the rebind only moves the node and buffer.
  auto replacement =
      old ? CreateState(owner->node(), owner, std::move(active), old->inbox, buffer) : nullptr;
  auto node = owner->node();
  auto stamp_clock = node->get_clock();
  return std::make_shared<Rebind>(Rebind{std::move(old), std::move(replacement), owner,
                                         std::move(node), std::move(stamp_clock),
                                         std::move(buffer)});
}

bool RosDepthCameraLink::Validate(const std::shared_ptr<void> &staged) const {
  const auto rebind = std::static_pointer_cast<Rebind>(staged);
  if (!rebind ||
      (rebind->replacement && rebind->replacement->active->load(std::memory_order_acquire)))
    return false;
  const std::lock_guard lock(state_mutex_);
  return state_ == rebind->old_state;
}

void RosDepthCameraLink::Commit(const std::shared_ptr<void> &staged) noexcept {
  const auto rebind = std::static_pointer_cast<Rebind>(staged);
  const std::lock_guard lock(state_mutex_);
  // A callback of the old binding still past its gate is refused by the
  // inbox; its queued images and camera_info are retired here.
  if (rebind->replacement) rebind->replacement->inbox->ActivateBinding(rebind->replacement->binding);
  state_ = rebind->replacement;
  owner_ = rebind->owner;
  node_ = rebind->node;
  // The map's stamp clock follows the node and the transforms together.
  stamp_clock_ = rebind->stamp_clock;
  buffer_ = rebind->buffer;
}

}  // namespace manyforge::occupancy_monitor
