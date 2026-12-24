#pragma once

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/ports/icomponent_adapter_port.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_roboplan/component_process.hpp>
#include <manyforge_roboplan/io_anomaly_history.hpp>
#include <manyforge_roboplan/adapter_transport_consumer.hpp>
#include <manyforge_roboplan/launch_contribution.hpp>
#include <manyforge_roboplan/occupancy_map_control.hpp>
#include <manyforge_roboplan/tool_context_hook.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <map>
#include <memory>
#include <rclcpp/node.hpp>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::ros2_control_execution { class Ros2TransportResources; }

namespace manyforge::roboplan_backend {

class RetainedRos2ControlRuntimeHandle;
struct Ros2ControlLaneHooks;
class ISimulationRequests;
class IDataExchange;
class IPerceptionRequests;

/// I/O update sink (the host's I/O ingress): one acquisition of
/// a component's I/O signals, stamped at receipt on the host clock.
using ComponentIoUpdateSink = std::function<void(
    const std::string &component_id, const std::vector<core::IoSignalUpdateDTO> &updates,
    std::int64_t received_at_ns)>;

/// Where an I/O device's merged anomaly records go: the host writes the
/// record to History and returns its id (empty when it was not kept).
using ComponentIoAnomalySink = IoAnomalyRecordSink;

/// Beside the sink: an I/O device's anomaly counters changed (the host hands
/// them to the Program's keys and to the rules' slots).
using ComponentIoAnomalyChanged = IoAnomalyChanged;

/// What the execution host hands an adapter family to
/// make the adapter of one component (an owner, a member or an owner-less
/// component alike). `row` is the model's `lanes.<lane>` row the Deployment's
/// lane selected (scalar keys typed; an owner's is its robot controller model's row);
/// `lane_row` is the whole row, for an adapter's non-scalar keys. An I/O
/// member's row is its model's lane row plus its declared signals:
/// `{adapter, bank, inputs: [name], outputs: [name]}`.
struct ComponentAdapterContext final {
  core::ControllableComponentId component_id;
  /// The component's lane; empty for a sensor (it has none).
  std::string lane;
  ModelLaneRow row;
  content_identity::CanonicalValue lane_row;
  /// The member slot (`arm`, `controller_io`, `tool_io`, ...);
  /// empty for an owner and for an owner-less component.
  std::string role;
  /// The owner's handle (`ComponentAdapters::owner_handle` of
  /// the owner's factory call) for a member; null for an owner and for an
  /// owner-less component. The host never looks inside.
  std::shared_ptr<void> owner;
  /// The absolute ROS namespace of the component's driver.
  std::string ros_namespace;
  /// The device address from the site settings; empty when none.
  std::string address;
  rclcpp::Node::SharedPtr node;
  std::shared_ptr<core::IClock> clock;
  /// The component's ros2_control connection when it runs on a ros2_control
  /// lane (Mock, Isaac, Real); null otherwise.
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> ros2_control;
  /// The ros2_control lane adapter of that connection, which a vendor
  /// adapter composes; null otherwise.
  std::shared_ptr<core::IComponentAdapter> lane_adapter;
  /// The lane's latest fresh measured joints in axis order (joint state
  /// broadcaster); empty without a ros2_control connection.
  std::function<std::optional<std::vector<double>>()> measured_joints;
  /// Driver-restart entry: restarts the component's driver
  /// process (its controller launch) on the same command; for a driver that
  /// doesn't reconnect by itself (e.g. after a controller reboot).
  std::function<core::Result<void>(std::stop_token)> restart_driver;
  /// I/O update sink: where the family's I/O components hand
  /// their stream samples.
  ComponentIoUpdateSink io_updates;
  /// Whether this call makes a robot controller's owner: `role` is
  /// empty and its members get `ComponentAdapters::owner_handle`.
  bool robot_controller_owner{};
  /// The component's compiled lifecycle command time
  /// (`lifecycle_command_timeout_ns`): the deadline of each of its prepare,
  /// enable, disable and recover actions, counted from the action's start.
  std::chrono::nanoseconds lifecycle_command_timeout{};
  /// The cell's id (instance value of a component that reports to the cell,
  /// e.g. a sensor bridge).
  std::string cell_id;
  /// Component process: the host's launcher of the component's
  /// own process (`component_process.hpp`); a family that runs one starts it
  /// here, never by itself.
  ComponentProcessLauncher start_process;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> ros_entity_owner{};
  /// The host scheduler: an I/O device's device tick runs on its
  /// controller-command lane (OD-498 (h)).
  std::shared_ptr<core::IScheduler> scheduler{};
  /// The I/O anomaly sink, beside `io_updates`: an I/O device's merged
  /// anomaly records, written by its background flush.
  ComponentIoAnomalySink io_anomalies;
  /// The counters changed hand-off, beside `io_anomalies`.
  ComponentIoAnomalyChanged io_anomaly_changed;
  /// The compiled cell frame's name (a perception provider answers in it);
  /// empty where the host does not set it (every family but `perception`).
  std::string cell_frame_id{};
  /// The Manager's run root (its command socket), which a perception
  /// provider reads the scene through; empty for the other families.
  std::string manager_run_root{};
  /// The component's own artifacts folder (its process output and a
  /// provider's configuration file); empty for the other families.
  std::string artifacts_root{};
  /// Read the currently installed camera's own streams on its receipt clock.
  std::function<std::vector<core::ComponentStream>(const std::string &)> camera_streams{};
  /// The occupancy map's reader budget (OD-649), which the host computes
  /// from the Load's configuration (OccupancyMapReaders): how many
  /// published revisions the host's readers may hold at once. Only the
  /// `occupancy_map` family reads it; 0 for the others.
  std::size_t occupancy_map_readers{};
};

/// The cell map's reader budget (OD-649; ComponentAdapterContext::
/// occupancy_map_readers): how many published revisions the host's readers
/// may hold at once, besides the map's current one and the one it is
/// publishing. It counts holders, not threads: each holder below is
/// serialized by its own lock, takes its pin and releases every copy of it
/// before that lock is released (the pool's call lock, the engine's scene
/// lock, the feed's lock), so it holds at most one revision at any time and
/// no release tail of one call overlaps the next call's read:
///   - per execution kernel, 5:
///       - its validation pool's pass (a pass pins after admission, so
///         callers waiting for the pool hold nothing; an abandoned pass's
///         workers keep the pool refusing until they returned);
///       - its lookahead session's pool's pass, likewise;
///       - the pass a replaced lookahead session's abandoned workers may
///         still hold (at most one retiring session per kernel: a
///         replacement runs under its Apply's fence and joins the old
///         session's workers, abandoned ones included, before it returns);
///       - its runtime collision engine (the tick and the immediate
///         queries share that engine and its scene lock);
///       - its first validation engine's direct queries (the motion
///         preview's geometry, the carried-start contact and the start
///         clearance), which read the newest revision under that engine's
///         scene lock while a pass on the pool may hold another;
///     (a pass's workers query the validation and lookahead engines with
///     their pass's revision: no further holder);
///   - 1 per geometric-contact I/O source (its own engine, one query at a
///     time under its scene lock);
///   - 1 for the planner's encoding (PlannerOccupancyMapFeed, one at a
///     time).
/// The viewer's encoding is the adapter's own (MapConfig). A predecessor's
/// readers do not overlap these: a full Load makes a new map (with a new
/// adapter); only an exact view refresh keeps one, with its readers.
/// With every holder counted, the map's owner is never refused a slot, so
/// there is never a sleeping capacity waiter: a reader's release makes no
/// futex call (at most an atomic add while the owner, awake, has its
/// capacity wait armed for an attempt).
[[nodiscard]] constexpr std::size_t OccupancyMapReaders(
    const std::size_t kernels, const std::size_t geometric_contact_sources) noexcept {
  return 5U * kernels + geometric_contact_sources + 1U;
}

/// What one sample of a display joint source is good for, by the family's
/// check.
enum class DisplayJointSampleUse : std::uint8_t {
  /// Not a pose (e.g. a vendor's e-stop signature): the display keeps the
  /// last valid pose.
  kIgnore,
  /// The display only.
  kDisplay,
  /// Also the `measured_joints` stream's liveness and the planning previews'
  /// start, while the joint state broadcaster is off (e.g. the re-arm after
  /// a TCP offset send).
  kLeads,
};

/// Display joint source: a vendor driver's own joint topic,
/// which the arm's live view follows in every mode (also while the joint
/// state broadcaster is off), and the family's check of one sample (in the
/// arm's joint order).
struct DisplayJointSource final {
  std::string topic;
  std::function<DisplayJointSampleUse(std::int64_t now_ns, const std::vector<double> &positions)>
      use;
};

/// What one factory call returns: the component's adapter; for an owner, the
/// opaque handle the host passes to its members' factory calls;
/// the tool-context hook (TCP offset and payload, e.g.
/// xArm `ApplyToolContext`) and the display joint source of an arm, which the
/// host sets on its ros2_control connection; a simulator's Program requests.
struct ComponentAdapters final {
  std::shared_ptr<core::IComponentAdapter> component;
  std::shared_ptr<void> owner_handle;
  std::optional<ToolContextHook> tool_context;
  std::optional<DisplayJointSource> display_joints;
  std::shared_ptr<AdapterTransportConsumer> ros_transport_consumer{};
  /// A simulator family's Program requests (`simulator_component_adapter.hpp`,
  /// OD-427), which the host's simulator element serves; null otherwise.
  std::shared_ptr<ISimulationRequests> simulation_requests{};
  std::shared_ptr<IDataExchange> data_exchange{};
  /// A perception family's request path (`perception_component_adapter.hpp`,
  /// OD-460), which the host's perception element serves; null otherwise.
  std::shared_ptr<IPerceptionRequests> perception_requests{};
  /// An occupancy map's reader and controls (OD-649): the collision engine
  /// reads it; the host sets its mask on collision-world revisions and
  /// clears it on Load and for "Clear map"; null otherwise.
  std::shared_ptr<IOccupancyMapControl> occupancy_map{};
};

/// One adapter family as its library exports it: the
/// family id (the model row's `adapter`), the factory of one
/// component's adapter (called once per component: owners before their
/// members) and, for a family that runs on a ros2_control lane,
/// its launch contribution (null otherwise). A lane family
/// with its own ros2_control execution configuration (Mock, Isaac) also
/// exports `lane` (`ros2_control_lane_family.hpp`); without it a ros2_control
/// component runs the generic configuration of a driver that reports its own
/// measured state (a vendor's Real driver). Each throws
/// `std::invalid_argument` for adapter data it can't use. A vendor family
/// also exports `controllers`: its controllers template for a model row (the
/// vendor base plus ManyForge's additions, command interfaces as
/// `[__command_interfaces__]`), which a lane row naming `vendor: <family>`
/// runs on its lane's hardware (Mock and Isaac rows of a vendor's model).
struct ComponentAdapterFamily final {
  std::string_view family;
  ComponentAdapters (*make)(const ComponentAdapterContext &context);
  LaunchContribution (*launch_contribution)(const ModelLaneRow &row, bool arm);
  const Ros2ControlLaneHooks *lane{};
  std::string (*controllers)(const ModelLaneRow &row){};
  /// An I/O device family's declared send period (docs/reference/IO_ARCHITECTURE.md, "The I/O model")
  /// for a model's real lane row plus the device settings of its Deployment
  /// row; the Mock and Isaac lanes' Mock I/O sends at it (OD-494 (9)). Null
  /// for a family without I/O devices. Throws `std::invalid_argument` for a
  /// row it refuses.
  std::int64_t (*io_send_period_ns)(const content_identity::CanonicalValue &lane_row){};
};

/// The symbol every adapter library exports.
inline constexpr std::string_view kComponentAdapterFamilySymbol =
    "manyforge_component_adapter_family";
using ComponentAdapterFamilyEntry = const ComponentAdapterFamily *(*)();

/// Adapters register through the ament resource index: one
/// resource per family under this type, named after the family, whose content
/// is the adapter library's file name under the package prefix's `lib/`.
inline constexpr std::string_view kComponentAdapterResourceType =
    "manyforge_component_adapters";

/// The adapter families of this installation. The core keeps no list of
/// vendors or lanes; the host loads whatever the index registers.
class ComponentAdapterRegistry final {
 public:
  /// Loads every family the ament resource index registers. A library that
  /// can't be loaded, or whose exported family id differs from its resource
  /// name, refuses with `component_adapter_load_failed`.
  [[nodiscard]] static core::Result<ComponentAdapterRegistry> LoadInstalled();

  /// A registry of the given families (tests and in-process families).
  explicit ComponentAdapterRegistry(std::vector<ComponentAdapterFamily> families);

  ComponentAdapterRegistry(ComponentAdapterRegistry &&) noexcept;
  ComponentAdapterRegistry &operator=(ComponentAdapterRegistry &&) noexcept;
  ~ComponentAdapterRegistry();

  /// The adapters of one component. `component_adapter_unknown` when no
  /// family is registered under `context.row.adapter`;
  /// `component_adapter_invalid` when the family refuses the context.
  [[nodiscard]] core::Result<ComponentAdapters> Make(const ComponentAdapterContext &context) const;

  /// The family's launch contribution for one model row; a row naming
  /// `vendor` gets that family's `controllers` first
  /// (`ModelLaneRow::vendor_controllers_yaml`). Throws
  /// `ControllerLaunchArtifactError` when no installed family contributes
  /// one, or the family refuses the row.
  [[nodiscard]] LaunchContribution LaunchContributionOf(const ModelLaneRow &row, bool arm) const;

  /// The family registered under `adapter`, or null.
  [[nodiscard]] const ComponentAdapterFamily *Find(std::string_view adapter) const;

  [[nodiscard]] std::vector<std::string> families() const;

 private:
  struct Library;
  std::map<std::string, ComponentAdapterFamily, std::less<>> families_;
  /// Loaded libraries stay open for the registry's lifetime.
  std::vector<std::shared_ptr<Library>> libraries_;
};

} // namespace manyforge::roboplan_backend
