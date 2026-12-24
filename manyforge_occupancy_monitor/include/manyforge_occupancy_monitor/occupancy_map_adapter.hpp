#pragma once

#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/types/component_state.hpp>
#include <manyforge_occupancy_monitor/occupancy_monitor.hpp>
#include <manyforge_occupancy_monitor/occupancy_settings.hpp>
#include <manyforge_occupancy_monitor/occupancy_viewer.hpp>
#include <manyforge_roboplan/component_process.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::occupancy_monitor {

/// The occupancy map component (adapter family `occupancy_map`, OD-649): an
/// OccupancyMonitor in the execution host, fed by the cameras' raw depth
/// images. ROS-free here; the ROS side is RosDepthCameraLink.

/// The cameras' ROS side: the depth and camera_info subscriptions that
/// feed an inbox (each binding tagged, with its own transforms). Every call
/// returns at once.
class IDepthCameraLink {
 public:
  virtual ~IDepthCameraLink() = default;
  /// (Re)creates the subscriptions, feeding `inbox`; the previous ones are
  /// retired (their queued images and camera_info with them).
  virtual void Subscribe(std::shared_ptr<OccupancyInbox> inbox) = 0;
  /// Retires them.
  virtual void Unsubscribe() = 0;
};

/// The component's state: `not_prepared` until Prepare subscribes the
/// cameras; then `enabled` while integrating, `prepared` otherwise. A
/// fault when the map's owner ended (OwnerWaitFault) and, with
/// `viewer_failure: component_fault`, when the viewer's bridge failed
/// (ViewerBridgeFault); a camera that stops is a stale stream, a refused
/// update a counted drop. One stream per camera, named by its component id, freshness of
/// arrival only: `none` while not integrating or for a camera without
/// streams (Mock), `stale` until the first image and when the last is older
/// than the budget, `fresh` otherwise; whether images are usable shows in
/// the details (`<camera>.last_integrated_stamp_ns`, drops by reason).
/// The viewer bridge's typed status (DX-4830 (5a)), shown as the
/// `viewer_bridge` detail (ViewerBridgeStatusName); none without a bridge.
/// By default (`viewer_failure: report_only`) display only, never a fault,
/// since the map serves the planner and the collision checks whether or
/// not the viewer shows it; with `component_fault` an exit or a failed stop
/// is the component's fault (OD-649 D6).
enum class ViewerBridgeStatus : std::uint8_t {
  kNone = 0,
  kRunning,
  kExited,
  kStartFailed,
  kStopFailed,
};
[[nodiscard]] std::string_view ViewerBridgeStatusName(ViewerBridgeStatus status) noexcept;

/// The owner's fault (DX-4830 (5b), DX-4831; OD-649 D7, D8): an unexpected
/// futex wait error ended the map's owner thread. `component_owner_failed`
/// with reason `occupancy_owner_wait_failed`, clearable by Recover, which
/// starts a new owner with an empty map; the errno's text as the outside
/// text; onset `since_ns` (the component clock when the wait failed).
[[nodiscard]] std::shared_ptr<const core::Fault> OwnerWaitFault(int error, std::int64_t since_ns);

/// The fault of a failed viewer bridge under `viewer_failure:
/// component_fault`, as the point-cloud source reports its own bridge:
/// `fault_process_exited` with the bridge's last output lines (`tail`), or
/// `component_process_stop_failed`; clearable by Recover (which restarts the
/// bridge); onset `now_ns` (the adapter latches it at the first State that
/// shows the failure). Null for any other status.
[[nodiscard]] std::shared_ptr<const core::Fault> ViewerBridgeFault(ViewerBridgeStatus status,
                                                                   core::ExternalText tail,
                                                                   std::int64_t now_ns);

/// The owner's fault, built once per failure from the first status that
/// shows it and returned unchanged on every later State of that failure
/// (one onset); a restarted owner's failure is a new one.
class OwnerFaultLatch final {
 public:
  [[nodiscard]] std::shared_ptr<const core::Fault> Get(const MonitorStatus &status);

 private:
  std::mutex mutex_;
  std::shared_ptr<const core::Fault> fault_;
  std::uint64_t owner_restarts_{};
};

/// `fault` (the owner's, OwnerFaultLatch, else the bridge's,
/// ViewerBridgeFault), when set, is the component's fault.
[[nodiscard]] core::ComponentState OccupancyMapState(
    const OccupancyMapSettings &settings, bool prepared, const MonitorStatus &status,
    const std::optional<ViewerStatus> &viewer, ViewerBridgeStatus bridge,
    std::shared_ptr<const core::Fault> fault, std::int64_t now_ns);

/// The viewer's bridge process (pointcloud_source.launch.py, mode:=voxels):
/// it subscribes to the viewer topic while a Composer viewer wants the map
/// and posts each message as an MFOB VOXELS packet.
struct ViewerBridge final {
  roboplan_backend::ComponentProcessLauncher start_process;
  roboplan_backend::ComponentProcessCommand command;
};

/// The adapter. The map lives as long as the adapter: Prepare and Recover
/// (re)subscribe the cameras and keep the map, except that Recover of a
/// failed owner starts a new owner with an empty map
/// (OccupancyMonitor::RestartFailedOwner); Enable/Disable switch
/// integration. It is also the host's IOccupancyMapControl. Prepare and
/// Recover also (re)start the viewer bridge when there is one; the host
/// stops it through RetireProcess. With `viewer_failure: component_fault`
/// a bridge that does not start (or whose predecessor does not stop) fails
/// the action, typed (`component_process_start_failed`,
/// `component_process_stop_failed`). Nothing waits or retries; its destructor
/// is the teardown owner: it retires the subscriptions, then stops and
/// joins the viewer and the map's owner thread while it still holds them.
class OccupancyMapAdapter final : public core::IComponentAdapter,
                                  public roboplan_backend::IOccupancyMapControl,
                                  public roboplan_backend::IComponentProcessOwner {
 public:
  /// Throws core::ProblemError (typed: the registry reports
  /// `component_adapter_invalid` with the problem) when the map refuses its
  /// configuration (the compiler refuses what it can first).
  /// `readers`: the host's reader budget (MapConfig; the adapter adds its
  /// viewer's encoding). `viewer_topic` may be null (no viewer): otherwise
  /// the adapter runs an OccupancyViewer on it (ViewerMaxVoxels), silent until Install (an adapter built for a
  /// candidate that is never installed never publishes). `bridge` without
  /// a launcher: no bridge process.
  OccupancyMapAdapter(OccupancyMapSettings settings, std::shared_ptr<IDepthCameraLink> link,
                      MonitorPorts ports, std::size_t readers,
                      std::shared_ptr<IViewerTopic> viewer_topic = nullptr,
                      ViewerBridge bridge = {});
  ~OccupancyMapAdapter() override;

  [[nodiscard]] core::ComponentState State(std::int64_t now_ns) const override;
  [[nodiscard]] std::optional<std::int64_t> NextStateChangeAt(std::int64_t now_ns) const override;
  [[nodiscard]] core::ActionResult Run(core::ComponentAction action,
                                       std::stop_token stop) override;
  [[nodiscard]] std::vector<core::Capability> capabilities() const override;

  [[nodiscard]] roboplan_backend::OccupancyMapView Read() const noexcept override;
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override;
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override {
    return max_serialized_bytes_;
  }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override;
  [[nodiscard]] const std::string &Frame() const noexcept override { return settings_.frame; }
  [[nodiscard]] roboplan_backend::CheckedOccupancyMask CheckMask(
      std::shared_ptr<const roboplan_backend::OccupancyMask> mask) const override;
  [[nodiscard]] roboplan_backend::OccupancyMaskRefusal SetMask(
      std::uint64_t incarnation, roboplan_backend::CheckedOccupancyMask mask) override;
  void SetMaskRequest(std::function<void()> request) override;
  [[nodiscard]] bool MasksSceneObjects() const override { return settings_.mask_scene_objects; }
  std::uint64_t Clear() override;
  [[nodiscard]] std::uint64_t AppliedClear() const override;
  void Install() override;
  void AfterCommit() noexcept override;
  void Retire() override;

  [[nodiscard]] core::Result<void> RetireProcess() override;

 private:
  /// Stops the bridge (outside the adapter's lock); a failed stop is kept
  /// as `stop_failed` and returned.
  core::Result<void> StopBridge();
  /// The predecessor's failed stop or the start's failure (the spawn's
  /// text as outside text); Ok without a bridge.
  core::Result<void> StartBridge();
  /// One sample of the bridge: its status and the process it was taken
  /// from (null without one).
  struct BridgeSample final {
    ViewerBridgeStatus status{ViewerBridgeStatus::kNone};
    std::shared_ptr<roboplan_backend::IComponentProcess> process;
  };
  /// `tail`, when given, receives an exited bridge's last output lines (or
  /// its exit reason when it printed nothing). The process is asked outside
  /// the lock.
  [[nodiscard]] BridgeSample BridgeState(core::ExternalText *tail = nullptr) const;

  const OccupancyMapSettings settings_;
  const std::shared_ptr<IDepthCameraLink> link_;
  const ViewerBridge bridge_;
  /// Capacity::serialized_bytes of the settings (validated by Create).
  std::size_t max_serialized_bytes_{};
  std::unique_ptr<OccupancyMonitor> monitor_;
  std::unique_ptr<OccupancyViewer> viewer_;
  std::atomic<bool> prepared_{false};
  mutable OwnerFaultLatch owner_fault_;
  mutable std::mutex bridge_mutex_;
  std::shared_ptr<roboplan_backend::IComponentProcess> bridge_process_;
  bool bridge_start_failed_{};
  bool bridge_stop_failed_{};
  /// The bridge's latched fault and the status it was built for (null while
  /// none); reset when a bridge starts. Only a sample of the installed
  /// process is latched.
  mutable std::shared_ptr<const core::Fault> bridge_fault_;
  mutable ViewerBridgeStatus bridge_fault_status_{ViewerBridgeStatus::kNone};
  friend struct OccupancyMapAdapterTestAccess;
};

}  // namespace manyforge::occupancy_monitor
