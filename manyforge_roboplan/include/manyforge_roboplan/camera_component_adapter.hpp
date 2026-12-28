#pragma once

// The camera component (component kind `camera`, adapter family `realsense`;
// spec 100 §6.9, spec 430 §3.2; BIN_PICKING_PHASE2_PLAN §4.5). One family
// serves every lane:
// - real: the RealSense driver in its own container (OD-345), started by the
//   OD-344 container starter at Prepare and Recover; its exit not asked for
//   is the component's `fault_process_exited`;
// - isaac: the simulator's camera topics, watched only;
// - mock: passive (no driver, no streams).
// On real and isaac the `color` and `depth` streams are fresh while their
// camera_info arrived within the stream budget: freshness only, never a fault
// (spec 100 §8.4). The camera's frames are its model's, published by
// ManyForge (the driver's TF is off). ROS-free here; the ROS side is
// RosCameraStreamLink.

#include <atomic>
#include <cstdint>
#include <functional>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_roboplan/component_process.hpp>
#include <manyforge_roboplan/container_starter_client.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::roboplan_backend {

/// The camera's two streams.
inline constexpr std::string_view kCameraColorStreamId = "color";
inline constexpr std::string_view kCameraDepthStreamId = "depth";

/// The camera's topics, absolute (a relative lane-row topic resolved against
/// the component's namespace).
struct CameraTopics final {
  std::string color_image;
  std::string color_camera_info;
  std::string depth_image;
  std::string depth_camera_info;
};

/// What the real lane's driver container is started with (the starter's
/// `realsense_driver` template, OD-344): the lane row's `container` object
/// as is, and the instance values.
struct CameraDriverStart final {
  content_identity::CanonicalValue container;
  std::string camera_model;
  /// The label/SDK serial the starter resolves to the camera (OD-653 (A));
  /// none: the only supported RealSense camera on the host.
  std::optional<std::string> camera_serial;
  std::string ros_namespace;
  /// The component's frame prefix: the driver's tf_prefix, so its image
  /// headers name the frames ManyForge publishes.
  std::string frame_prefix;
};

/// The effective settings: the model's lane row with the compiled settings
/// (spec 430 §3.2) set over it.
struct CameraSettings final {
  std::string lane;
  /// The compiled frame its colour and aligned depth images are in.
  std::string optical_frame;
  /// Empty on the mock lane.
  CameraTopics topics;
  /// Zero on the mock lane.
  double stream_budget_s{};
  /// Real lane only.
  std::optional<CameraDriverStart> driver;

  [[nodiscard]] std::int64_t StreamBudgetNs() const noexcept {
    return static_cast<std::int64_t>(stream_budget_s * 1e9);
  }
};

/// Parses the merged row of component `ros_namespace`; throws
/// std::invalid_argument for a missing or malformed setting (the registry
/// reports `component_adapter_invalid`). The compiler checked the
/// configuration already; this reads it.
[[nodiscard]] CameraSettings camera_settings(const content_identity::CanonicalValue &merged_row,
                                             std::string_view ros_namespace);

/// The latest CameraInfo stamp for one stream. Only first arrival and
/// recovery need to wake the host. Expiry is scheduled by the adapter.
class CameraInfoArrival final {
 public:
  void Record(std::int64_t now_ns, std::int64_t budget_ns) noexcept;
  [[nodiscard]] std::optional<std::int64_t> Last() const noexcept;

 private:
  std::atomic<std::int64_t> received_ns_{INT64_MIN};
};

/// When each stream's camera_info last arrived (host clock); empty before the
/// first.
struct CameraStreamObservation final {
  std::optional<std::int64_t> color_received_ns;
  std::optional<std::int64_t> depth_received_ns;
};

/// The camera's topics, ROS-free.
class ICameraStreamLink {
 public:
  virtual ~ICameraStreamLink() = default;
  [[nodiscard]] virtual CameraStreamObservation Observed() const = 0;
};

/// Starts the real lane's driver container through the container starter;
/// returns once it runs (its exit is then `exited()`). Throws
/// std::runtime_error when it can't start.
using CameraDriverLauncher =
    std::function<std::unique_ptr<IComponentProcess>(const CameraDriverStart &)>;

using HandEyeLauncher = std::function<std::unique_ptr<IComponentProcess>()>;
[[nodiscard]] ContainerRequest handeye_container_request(std::string component_id,
                                                        const CameraTopics &topics);

/// The component's state. Lifecycle: real — no driver → `not_prepared`, an
/// exited driver → `fault_process_exited` (Recover restarts it; the fault
/// carries the output tail as external text), else `enabled` or `prepared`; isaac and mock — what its
/// own actions set. Activity idle. Streams (real and isaac): `color` and
/// `depth`, `none` while not prepared, then `fresh` while their camera_info
/// arrived within the budget, `stale` otherwise; mock has none.
[[nodiscard]] core::ComponentState CameraComponentState(
    const CameraSettings &settings, core::ComponentLifecycle lifecycle,
    const std::optional<std::string> &exit_reason, core::ExternalText output_tail,
    const CameraStreamObservation &observed, std::int64_t now_ns);

/// The adapter: real `prepare`/`recover` (re)start the driver container;
/// isaac and mock `prepare`/`recover` only mark the component prepared;
/// `enable`/`disable` mark it enabled or prepared (the driver keeps streaming
/// from Prepare until the owner retires the component).
/// Retaining the camera across Loads keeps its optional hand-eye session.
class CameraComponentAdapter final : public core::IComponentAdapter, public IComponentProcessOwner {
 public:
  /// `start_driver` is used on the real lane only; `link` is null on mock.
  CameraComponentAdapter(CameraSettings settings, CameraDriverLauncher start_driver,
                         std::shared_ptr<ICameraStreamLink> link, HandEyeLauncher start_handeye = {});

  [[nodiscard]] core::ComponentState State(std::int64_t now_ns) const override;
  [[nodiscard]] std::optional<std::int64_t> NextStateChangeAt(std::int64_t now_ns) const override;
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action,
                                       std::stop_token stop) override;
  [[nodiscard]] std::vector<core::Capability> capabilities() const override;
  [[nodiscard]] core::Result<void> RetireProcess() override;

 private:
  [[nodiscard]] core::Result<void> StopProcess(bool retiring);
  const CameraSettings settings_;
  const CameraDriverLauncher start_driver_;
  const std::shared_ptr<ICameraStreamLink> link_;
  const HandEyeLauncher start_handeye_;
  mutable std::mutex mutex_;  // guards the members below only (memory-only work)
  std::shared_ptr<IComponentProcess> driver_;
  std::shared_ptr<IComponentProcess> handeye_;
  std::shared_ptr<const core::ErrorDTO> handeye_stop_failure_;
  std::shared_ptr<const core::ErrorDTO> stop_failure_;  // cleared only after a successful Recover stop
  core::ComponentLifecycle lifecycle_{core::ComponentLifecycle::kNotPrepared};
};

}  // namespace manyforge::roboplan_backend
