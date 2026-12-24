#pragma once

#include <manyforge_occupancy_monitor/occupancy_monitor.hpp>

#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::occupancy_monitor::test {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kMillisecond = 1'000'000;

/// Transforms from a table (by source frame), the same at every stamp
/// unless `at` is set; counts lookups.
class FakeTransforms final : public IStampedTransforms {
 public:
  std::map<std::string, core::Pose3DTO> poses;
  std::function<std::optional<core::Pose3DTO>(const std::string &, std::int64_t)> at;
  mutable int lookups = 0;
  std::optional<core::Pose3DTO> Lookup(const std::string &, const std::string &source,
                                       std::int64_t stamp_ns) const override {
    ++lookups;
    if (stamp_ns <= 0) return std::nullopt;
    if (at) return at(source, stamp_ns);
    const auto found = poses.find(source);
    if (found == poses.end()) return std::nullopt;
    return found->second;
  }
  /// The newest stamp the fake holds transforms for: a later stamp is
  /// awaited (none: nothing is awaited).
  std::optional<std::int64_t> newest;
  bool Awaiting(const std::string &, const std::string &, std::int64_t stamp_ns) const override {
    return newest && stamp_ns > *newest;
  }
};

/// The camera at the origin looking along +z; the robot's one link far away.
inline std::shared_ptr<FakeTransforms> Transforms() {
  auto transforms = std::make_shared<FakeTransforms>();
  transforms->poses["cam_optical"] = core::Pose3DTO{};
  transforms->poses["link"] = core::Pose3DTO{{1.5, 1.5, -1.5}, {}};
  return transforms;
}

/// Bytes in host memory, or a failed device copy (null).
class FakePayload final : public IDepthPayload {
 public:
  explicit FakePayload(std::shared_ptr<const std::vector<std::uint8_t>> bytes,
                       std::size_t size = 0)
      : bytes_(std::move(bytes)), size_(bytes_ ? bytes_->size() : size) {}
  std::size_t Size() const noexcept override { return size_; }
  std::shared_ptr<const std::vector<std::uint8_t>> Host() const override { return bytes_; }

 private:
  std::shared_ptr<const std::vector<std::uint8_t>> bytes_;
  std::size_t size_;
};

/// Hand-driven clocks: the stamp clock and the steady clock. A non-zero
/// `stamp_step_ns` advances the stamp clock after every read of it (a
/// clock that moves between two reads of one pass).
struct FakeClocks final {
  std::int64_t stamp_ns = 100 * kSecond;
  std::int64_t steady_ns = 5 * kSecond;
  std::int64_t stamp_step_ns = 0;
  /// Runs once, at the next read of the stamp clock, before it is read
  /// (an event landing inside an owner pass).
  std::function<void()> before_stamp;
  void Advance(std::int64_t ns) {
    stamp_ns += ns;
    steady_ns += ns;
  }
};

struct Drops final {
  std::vector<FrameDrop> logged;
  int state_changes = 0;
  std::vector<std::pair<roboplan_backend::OccupancyMaskRefusal, std::uint64_t>> mask_refusals;
};

inline MonitorPorts Ports(const std::shared_ptr<FakeClocks> &clocks,
                          const std::shared_ptr<Drops> &drops = std::make_shared<Drops>()) {
  MonitorPorts ports;
  ports.stamp_now_ns = [clocks] {
    if (clocks->before_stamp) std::exchange(clocks->before_stamp, nullptr)();
    const auto now = clocks->stamp_ns;
    if (clocks->stamp_step_ns != 0) clocks->stamp_ns += clocks->stamp_step_ns;
    return now;
  };
  ports.steady_now_ns = [clocks] { return clocks->steady_ns; };
  ports.drop_reason_changed = [drops](std::size_t, FrameDrop reason, const std::string &) {
    drops->logged.push_back(reason);
  };
  ports.state_changed = [drops] { ++drops->state_changes; };
  ports.mask_refused = [drops](roboplan_backend::OccupancyMaskRefusal refusal,
                               std::uint64_t revision) {
    drops->mask_refusals.emplace_back(refusal, revision);
  };
  return ports;
}

/// One camera "cam" in frame "cam_optical", map 5 cm in a 4 m cube around
/// the origin.
/// A host reader budget for tests (MapConfig): one tick, lookahead and
/// validation pass and the planner's encoding.
inline constexpr std::size_t kReaders = 4;

inline OccupancyMapSettings Settings() {
  OccupancyMapSettings settings;
  settings.frame = "world";
  settings.resolution_m = 0.05;
  settings.min_m = {-2.0, -2.0, -2.0};
  settings.max_m = {2.0, 2.0, 2.0};
  settings.max_nodes = 100'000;
  settings.publish_period_s = 0.5;
  settings.stream_budget_s = 1.0;
  settings.mask_scene_objects = true;
  OccupancyCameraSettings camera;
  camera.component_id = "cam";
  camera.lane = "isaac";
  camera.optical_frame = "cam_optical";
  camera.depth_topic = "/cam/depth";
  camera.camera_info_topic = "/cam/info";
  camera.min_range_m = 0.1;
  camera.max_range_m = 1.5;
  camera.decimation = 1;
  camera.max_rate_hz = 30.0;
  camera.pose_trusted = true;
  settings.cameras.push_back(camera);
  return settings;
}

/// A `width` x `height` 16UC1 image of `millimetres` everywhere.
inline std::shared_ptr<const std::vector<std::uint8_t>> Millimetres(std::uint32_t width,
                                                                    std::uint32_t height,
                                                                    std::uint16_t millimetres) {
  auto bytes = std::make_shared<std::vector<std::uint8_t>>(width * height * 2U);
  for (std::size_t pixel = 0; pixel != width * height; ++pixel)
    std::memcpy(bytes->data() + 2U * pixel, &millimetres, 2U);
  return bytes;
}

inline DepthFrame Frame(std::int64_t stamp_ns,
                        std::shared_ptr<const IStampedTransforms> transforms,
                        std::uint16_t millimetres = 1000, std::string frame_id = "cam_optical") {
  DepthFrame frame;
  frame.stamp_ns = stamp_ns;
  frame.frame_id = std::move(frame_id);
  frame.width = 4;
  frame.height = 4;
  frame.step = 8;
  frame.encoding = "16UC1";
  frame.received_ns = stamp_ns;
  frame.payload = std::make_shared<FakePayload>(Millimetres(4, 4, millimetres));
  frame.transforms = std::move(transforms);
  return frame;
}

inline CameraInfoFrame Info(std::string frame_id = "cam_optical") {
  return {{4.0, 4.0, 1.5, 1.5, 4, 4}, std::move(frame_id), true};
}

/// A complete mask: the robot's one link, a 10 cm box in frame "link".
inline std::shared_ptr<roboplan_backend::OccupancyMask> Mask(std::uint64_t revision = 1,
                                                             std::int64_t valid_from_ns = 0) {
  auto mask = std::make_shared<roboplan_backend::OccupancyMask>();
  mask->world_revision = revision;
  mask->valid_from_ns = valid_from_ns;
  mask->required_ids = {"link/0"};
  mask->bodies.push_back({"link/0", roboplan_backend::OccupancyMaskRole::kRobot, "link", {},
                          roboplan_backend::OccupancyMaskBox{{0.1, 0.1, 0.1}}});
  return mask;
}

/// A mask as the world owner hands it to SetMask: checked once, the same
/// object.
inline roboplan_backend::CheckedOccupancyMask Checked(
    std::shared_ptr<const roboplan_backend::OccupancyMask> mask) {
  return OccupancyMonitor::CheckMask(std::move(mask));
}

}  // namespace manyforge::occupancy_monitor::test

namespace manyforge::occupancy_monitor {

/// Ends a running owner thread as a failed futex wait does (DX-4830 (5)):
/// the thread leaves its loop and has ended; the error and its onset are
/// kept for the adapter's fault. The real failure needs an invalid futex
/// deadline, which the owner never computes.
struct OccupancyMonitorTestAccess final {
  static void FailOwner(OccupancyMonitor &monitor, const int error, const std::int64_t at_ns) {
    // The thread leaves its loop (its stop token; the inbox's stop stays
    // unset, as for a failed wait) and has ended.
    monitor.thread_.request_stop();
    monitor.wake_->Notify();
    monitor.thread_.join();
    monitor.wake_failed_at_ns_.store(at_ns, std::memory_order_relaxed);
    monitor.wake_error_.store(error, std::memory_order_release);
  }
};

}  // namespace manyforge::occupancy_monitor
