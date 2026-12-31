#pragma once

#include <map>
#include <set>

#include "component_runtime_pins.hpp"
#include "direct_control_manual_runs.hpp"
#include "mock_io_input_result.hpp"

#include "execution_host_config.hpp"
#include "execution_host_device_line_stalls.hpp"
#include <manyforge_core/execution_event_change_signal.hpp>
#include "host_component_runtime.hpp"
#include <manyforge_roboplan/occupancy_map_host.hpp>
#include <manyforge_roboplan/program_reset_position.hpp>
#include <stop_token>
#include "execution_host_scene_bridge.hpp"
#include "product_backed_runtime_participant_resolver.hpp"
#include <manyforge_core/cell_model_state.hpp>
#include <manyforge_core/pick_place_planning_owner.hpp>
#include <manyforge_core/types/program_reference.hpp>
#include <manyforge_core/types/validation.hpp>
#include <manyforge_core/ports/iio_signal_service.hpp>
#include <manyforge_core/types/io_activation_rule.hpp>
#include <manyforge_collision/manyforge_collision_engine.hpp>
#include <manyforge_deployment/cell_kinematic_index.hpp>
#include <manyforge_deployment/component_spec.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include <manyforge_roboplan/retained_execution_host.hpp>
#include <manyforge_roboplan/retained_cell_runtime.hpp>
#include <manyforge_roboplan/retained_component_owner.hpp>
#include <manyforge_roboplan/retained_gripper_runtime.hpp>
#include <manyforge_roboplan/retained_gripper_route_publication_owner.hpp>
#include <manyforge_roboplan/retained_planner_scene_projection.hpp>
#include <manyforge_roboplan/retained_planning_model_stage.hpp>
#include <manyforge_roboplan/retained_scene_frame_resolver.hpp>
#include <manyforge_roboplan/controller_launch_process.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::ros2_control_execution { class SignalRecorder; }

namespace manyforge::roboplan_backend { struct ComponentAdapterFamily; class AdapterTransportConsumer; class ISimulationRequests; class IDataExchange; }

namespace manyforge::roboplan_backend::host_detail::engine_elements { struct PerceptionElement; }

namespace manyforge::roboplan_backend::host_detail {

class SignalRecorderLane;

// Metadata classification only, on the caller's verified retained graph. A
// genuine I/O provider-only component has no physical representative to plan.
// This grants no driver installation, lifecycle/readiness or command authority.
[[nodiscard]] bool IsProviderOnlyNativeComponent(
    const core::CellGraphDTO &qualified_graph,
    const core::ControllableComponentId &component_id);

class HostIoSignalRuntime;
struct HostIoOutputChannelEntry;

struct CompositionIoResourcePreparation final {
  core::ActiveBundlePublicationGeneration publication_generation;
  bool complete{};
};

struct CellFrameStateSource final {
  RetainedSceneFrameStateSourceInput frame_source;
  std::shared_ptr<const core::ObservedRobotStatePublication> numeric_publication;
  bool gripper{};
};

// Common actual cell product data. Physical components borrow this SAME base;
// a zero-component cell owns this value directly, without a dummy component.
struct ExecutionProduct {
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  std::shared_ptr<const deployment::ProgramBindingContract> program;
  std::shared_ptr<const deployment::ProgramBinding> program_binding;
  std::shared_ptr<core::IIoSignalService> io_signal_service{};
  std::shared_ptr<const core::IoActivationRuleCatalogDTO> compiled_global_io_rules{};
  // Mutually exclusive with the actual service catalog. Same prepared product
  // ownership; no service/catalog generation exists for this waiting product.
  std::shared_ptr<const core::IoRuleWaitingForProgramCatalogDTO>
      compiled_waiting_global_io_rules{};
  std::shared_ptr<HostIoSignalRuntime> io_signal_runtime{};
  std::shared_ptr<const ProductBackedRuntimeParticipantResolver> target_resolver;
  core::ProjectionRevisionDTO projection_revision;
  core::ActiveBundlePublicationGeneration publication_generation;
  std::optional<core::NamedApplyPublicationTransactionDTO> origin_named_apply{};

  ExecutionProduct(std::shared_ptr<const deployment::RetainedBundle> selected_bundle,
      std::shared_ptr<const deployment::ProgramBindingContract> selected_program,
      std::shared_ptr<const deployment::ProgramBinding> selected_binding,
      core::ProjectionRevisionDTO selected_projection,
      core::ActiveBundlePublicationGeneration selected_generation);
  ~ExecutionProduct();
  ExecutionProduct(const ExecutionProduct&) = delete;
  ExecutionProduct& operator=(const ExecutionProduct&) = delete;
};

struct Composition final : ExecutionProduct {
  core::ControllableComponentId controllable_component_id;
  // One actual generic transport holder shared by all generic devices and
  // retained across Apply; physical transport holders remain independent.
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> io_transport{};
  // The host's one component-stream sample bridge (Python sinks), pinned
  // by every composition hosting a pose source; on `io_transport`'s node.
  std::shared_ptr<void> component_stream_sample_bridge{};
  // The actual output leaves, shared across retained Apply. Metadata lives in
  // each leaf; this is only its existing composition lifetime pin.
  std::vector<std::shared_ptr<HostIoOutputChannelEntry>> io_output_channels{};
  // Completion of actual resource construction only, never lifecycle/readiness.
  // A partial failure remains pinned and cannot become an inert successful replay.
  std::optional<CompositionIoResourcePreparation> io_resource_preparation{};
  // Complete actual driver ownership, retained as this SAME immutable pin
  // only after exact component/domain/membership retention is established.
  std::shared_ptr<const IoProviderDriverGroup> io_provider_drivers{};
  std::shared_ptr<const ComponentRuntimePins> component_runtime_pins{};
  // Sealed logical input inventory; these bindings create no physical owner.
  std::vector<std::shared_ptr<const deployment::ProgramBinding>>
      direct_control_io_program_bindings{};
  std::shared_ptr<const deployment::ProgramBinding> direct_control_binding;
  std::shared_ptr<const deployment::ProgramBinding>
      direct_control_gripper_program_binding;
  // Construction-time physical target identity (component, target,
  // capability, resources). Route publication later rebinds the runtime's
  // control path (route, activation set, active configuration generation)
  // without updating these copies: read route-specific facts from the
  // runtime's current binding (RetainedExecutionHost::CurrentPhysicalBindings,
  // RetainedGripperRuntime::binding), never from here.
  std::optional<core::RuntimeParticipantBinding> direct_control_motion_binding;
  std::optional<core::RuntimeParticipantBinding>
      direct_control_gripper_binding;
  std::optional<core::JointLimitsDTO> direct_control_joint_limits;
  CanonicalValue direct_control_motion_descriptor;
  CanonicalValue direct_control_gripper_descriptor;
  // The staged cell planning-model files of this composition's product. The
  // runtime's RoboPlan worker reloads them by path whenever it restarts, so a
  // retained runtime shares this stage with every composition that retains it
  // while the cell planning model is unchanged.
  std::shared_ptr<const RetainedPlanningModelStage> stage;
  // Present only for a retained component whose candidate product carries
  // another cell planning model. Every model-dependent computation is
  // prepared from `stage` before the fence and installed under it: a motion
  // controller's worker base model and its complete kinematic generation
  // (scene, state projector, kinematics, validator, collision projector); an
  // independently owned model-backed gripper's state projector.
  std::optional<RoboPlanWorkerModelDTO> candidate_planner_model;
  std::shared_ptr<const RetainedKinematicModelGeneration>
      candidate_model_generation;
  std::shared_ptr<RetainedKinematicStateProjector>
      candidate_tool_state_projector;
  // A retained motion controller's candidate planner settings (cell
  // context), installed under the Apply fence with the model.
  std::optional<deployment::PlannerSettings> candidate_planner_settings;
  std::shared_ptr<RetainedExecutionHost> runtime;
  // Managed native cells keep this owner independently of any motion engine.
  // A component view may instead hold an independently managed gripper.
  RetainedCellRuntime *cell_runtime{};
  std::shared_ptr<RetainedGripperRuntime> gripper_runtime;
  // On the root composition of a cell without an arm runtime: the route
  // publication owner over the cell's grippers (`open_routes`).
  std::shared_ptr<RetainedGripperRoutePublicationOwner> gripper_route_owner;
  // Candidate metadata for an owner retained from the predecessor. The
  // runtime's registrations are re-sealed only at fenced installation.
  std::vector<core::RuntimeParticipantBinding>
      candidate_control_representatives;
  std::vector<core::RuntimeParticipantExecutionRegistration>
      candidate_component_registrations;
  RetainedRuntimeParticipantResolverFactory
      candidate_participant_resolver_factory;
  std::shared_ptr<core::ICollisionWorldSnapshotPublisher>
      candidate_collision_publisher;
  collision::ManyForgeCollisionEngine::SharedModelPtr
      candidate_collision_model;
  collision::ManyForgeCollisionEngine::SharedSceneCachePtr
      candidate_geometric_contact_scene_cache;
  std::shared_ptr<core::ICollisionQueryEngine>
      candidate_runtime_collision_engine;
  std::vector<std::shared_ptr<core::ICollisionQueryEngine>>
      candidate_validation_collision_engines;
  std::vector<std::shared_ptr<core::ICollisionQueryEngine>>
      candidate_lookahead_collision_engines;
  std::optional<core::ProgramTargetReferenceDTO> status_motion_target;
  std::optional<core::ProgramTargetReferenceDTO> status_gripper_target;
  std::shared_ptr<ManagerSceneAuthorityProxy> scene_authority_proxy;
  // Declared before dependent projection/frame owners, including participant
  // compositions, so their destruction completes before these pins are freed.
  std::vector<std::shared_ptr<RetainedPlannerSceneProjection>> required_projection_pins;
  std::shared_ptr<RetainedPlannerSceneProjection> planner_scene_projection;
  std::shared_ptr<RetainedSceneFrameResolver> scene_frame_resolver;
  // Same qualified physical sources as the cell frame resolver, including
  // numeric channel metadata for authorities that must remain unavailable.
  std::vector<CellFrameStateSource> cell_frame_state_sources;
  // The observed-state publication of every component of this cell that has
  // model coordinates (set on the cell root). Installed with the composition:
  // every robot's collision checks and planner place the other components
  // where these sources observe them.
  std::shared_ptr<const core::CellModelStateSources> cell_model_state_sources;
#if defined(MANYFORGE_ENABLE_FOCUSED_PICK_PLACE_PLANNING_FIXTURE)
  std::shared_ptr<void> pick_place_planning_fixture_lifetime;
#endif
  std::unique_ptr<core::AddressedPickPlacePlanningOwner>
      pick_place_planning_owner;
  std::unique_ptr<deployment::FilesystemVerifiedRetainedProductArtifactSource>
      artifact_source;
  std::shared_ptr<deployment::FilesystemVerifiedRetainedProviderManifestSource>
      provider_manifest_source;
  std::shared_ptr<RetainedRos2ControlRuntimeHandle> ros2_control_runtime_handle;
  // An arm's component runtime identity as a simulated arm's reset-position
  // target names it (no site fact): derived once when the arm's composition
  // is built (Apply), never per read (OD-456; F19 and the Reset compare it).
  std::optional<core::ContentDigest> reset_position_runtime_identity;
  // Prepared with the candidate; published only when this composition is selected.
  HostRobotTcpReader staged_robot_tcp_reader;
  void StageRobotTcpReader();
  // Build-owned selected lane metadata; current route authority remains in
  // the existing runtime publisher and is rechecked for every source view.
  std::optional<RetainedMeasuredJointStateLane> measured_joint_state_lane;
  std::shared_ptr<ControllerLaunchProcess> controller_process;
  /// An I/O device's own process (simulated PLC, pose source, AI model):
  /// after the driver-restart entry started it again, awaits it as its Apply
  /// does and makes its exit the device drivers' fault again; a typed error
  /// otherwise. Set by the Apply that builds the device.
  std::function<core::Result<void>(const std::shared_ptr<ControllerLaunchProcess> &,
                                   const IoProviderDriverGroup &, std::stop_token)>
      restarted_process_ready;
  std::string controller_request_context;
  std::optional<ControllerLaunchSupervisor::Ensured> prepared_controller_launch;
  bool controller_launch_adopted{};
  /// This component's adapter, coordinated by the host's one
  /// component runtime (made from the adapter registry, or the generic I/O
  /// driver for an I/O provider component).
  std::shared_ptr<core::IComponentAdapter> component_adapter;
  // Existing family-owned consumers, attributed to each component they
  // serve. Several components can pin the same shared consumer.
  std::vector<std::pair<std::string, std::shared_ptr<AdapterTransportConsumer>>>
      adapter_transport_consumers;
  /// A simulator component's Program requests (its family's
  /// `ComponentAdapters::simulation_requests`, OD-427): the clients the
  /// host's simulator element calls; null for every other component.
  std::shared_ptr<ISimulationRequests> simulation_requests;
  std::shared_ptr<IDataExchange> data_exchange;
  /// A perception component's element (contract §5.11, OD-459): its
  /// family's `ComponentAdapters::perception_requests` with its part list;
  /// null for every other component.
  std::shared_ptr<engine_elements::PerceptionElement> perception;
  /// The occupancy map component's reader and controls (OD-649), with its
  /// mask authority and collision source owner, made once with its
  /// family's `ComponentAdapters::occupancy_map` (an exact view refresh
  /// keeps all; a full Load makes them anew);
  /// null for every other component. The collision world, the planner and
  /// "Clear map" reach the one map of the cell through it.
  std::shared_ptr<OccupancyMapHost> occupancy_map;
  /// The root composition only: the cell's occupancy map (the one view's
  /// `occupancy_map`), set while the candidate is built, so the commit
  /// installs it and retires the predecessor's without indexing the views.
  std::shared_ptr<OccupancyMapHost> cell_occupancy_map;
  /// The root composition only, with `cell_occupancy_map` and a Scene
  /// projection: the map's mask builder (OD-649), made with the candidate,
  /// outside every lock, from the designated projection's projector and the
  /// cell's published link frames (deployment::published_link_frames); its
  /// refusal refuses the Load before any effect. The commit only copies the
  /// pointer into the designated projection's binding.
  std::shared_ptr<OccupancyMaskBuilder> cell_occupancy_mask_builder;
  /// This component's owner (robot controller) and member role, when
  /// it is a member; absent otherwise.
  std::optional<std::string> owner_id;
  std::optional<std::string> member_role;
  /// On an arm member's composition (the
  /// robot controller's process runs here), its owner component, built before the arm;
  /// with a lane row, also the owner's family and the handle its members get.
  /// With the arm deactivated the owner is a view of its own and these name
  /// that view (it then runs the robot controller's process).
  std::optional<core::CoordinatedComponent> owner_component;
  std::shared_ptr<void> owner_handle;
  const ComponentAdapterFamily *owner_family{};
  std::vector<std::unique_ptr<Composition>> participant_compositions;

  ~Composition();

  // A failed fence keeps engine/runtime pins, but its uninstalled process
  // has no active owner. Borrowed and already-adopted launches remain owned.
  void discard_unadopted_controller_launches();

  [[nodiscard]] core::ResourceAddressedExecutionKernel *
  active_addressed_kernel() const noexcept;

  /// What identifies this view among its cell's: its component and, for a
  /// gripper view, its gripper target (empty otherwise). A component has one
  /// view, except a tool with several gripper targets: one view per target.
  [[nodiscard]] std::pair<core::ControllableComponentId, std::string> owner_key() const;
  [[nodiscard]] const void *component_runtime_identity() const noexcept;

  [[nodiscard]] std::vector<core::RuntimeUnitEpochBindingDTO>
  host_runtime_unit_epochs() const;

  [[nodiscard]] std::vector<core::RuntimeParticipantExecutionRegistration>
  component_registrations() const;

  Composition(
      core::ControllableComponentId selected_component_id,
      std::shared_ptr<const deployment::RetainedBundle> selected_bundle,
      std::shared_ptr<const deployment::ProgramBindingContract>
          selected_program,
      std::shared_ptr<const deployment::ProgramBinding> selected_binding,
      std::shared_ptr<const deployment::ProgramBinding>
          selected_direct_control_binding,
      std::shared_ptr<const deployment::ProgramBinding>
          selected_direct_control_gripper_program_binding,
      std::optional<core::RuntimeParticipantBinding>
          selected_direct_control_motion_binding,
      std::optional<core::RuntimeParticipantBinding>
          selected_direct_control_gripper_binding,
      std::optional<core::JointLimitsDTO> selected_direct_control_joint_limits,
      CanonicalValue selected_direct_control_motion_descriptor,
      CanonicalValue selected_direct_control_gripper_descriptor,
      std::shared_ptr<const RetainedPlanningModelStage> selected_stage,
      std::shared_ptr<RetainedExecutionHost> selected_runtime,
      core::ProjectionRevisionDTO selected_projection,
      core::ActiveBundlePublicationGeneration selected_generation,
      std::optional<core::ProgramTargetReferenceDTO> selected_status_motion_target,
      std::optional<core::ProgramTargetReferenceDTO> selected_status_gripper_target);
};

/// The robot controller owners that ride on a member's view (an armed
/// robot controller's owner is built on its arm's composition, with no view of its
/// own), sorted. A retained member keeps its carried owner.
[[nodiscard]] std::vector<core::ControllableComponentId>
MemberCarriedOwnerIds(const Composition &cell);

[[nodiscard]] core::Result<MockIoInputSetResult> SetCompositionMockInput(
    Composition &composition, const core::IoSignalId &signal,
    const core::IoSourceIncarnation &expected_source_epoch, bool value);

struct InstalledGenericIoMembership final {
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::vector<core::ControllableComponentId> components;
  std::map<std::string, core::Duration> lifecycle_timeout_by_component;
};

struct InstalledAdapterTransportMembership final {
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner;
  std::vector<std::pair<std::string, std::shared_ptr<AdapterTransportConsumer>>> consumers;
  std::map<std::string, core::Duration> lifecycle_timeout_by_component;
};

struct InstalledRetainedTransportMembership final {
  struct Entry final {
    std::string component;
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
    /// Every gripper target's runtime on that handle (a generated tool has
    /// one per jaw pair; OD-467 b).
    std::vector<std::shared_ptr<RetainedGripperRuntime>> grippers;
  };
  std::vector<Entry> entries;
};

/// The composition's lock (std::shared_mutex's interface). Every exclusive
/// hold (an Apply's install, its failure paths, a transport recovery's
/// commit, a driver restart's swap) ends with a mark of every engine-fact
/// kind, on success and failure alike (the release is the guard's): a fact
/// read the facts publisher held while the composition was busy is read again
/// and answered at that wake (OD-470 (bg), C11). An exclusive hold counts in
/// the thread's lock depth (core::KernelLockDepth), as the Apply lock below
/// does, so the mark is posted only once the thread holds neither lock (no
/// post under a ManyForge lock). Shared holds post nothing and are not
/// counted.
class CompositionMutex final {
 public:
  void lock() {
    mutex_.lock();
    core::KernelLockDepth::Entered();
  }
  [[nodiscard]] bool try_lock() {
    if (!mutex_.try_lock()) return false;
    core::KernelLockDepth::Entered();
    return true;
  }
  void unlock() {
    core::PostExecutionFactMarks(core::kFactMarkAll);  // Kept until depth 0.
    mutex_.unlock();
    core::KernelLockDepth::Left();
  }
  void lock_shared() { mutex_.lock_shared(); }
  [[nodiscard]] bool try_lock_shared() { return mutex_.try_lock_shared(); }
  void unlock_shared() { mutex_.unlock_shared(); }

 private:
  std::shared_mutex mutex_;
};

/// The host's Apply lock (`managed_composition_mutex`, outside the
/// composition's): a std::mutex counted in the thread's lock depth, so a mark
/// raised while it is held (the composition's exclusive release above) is
/// posted only after it is released too.
class ManagedCompositionMutex final {
 public:
  void lock() {
    mutex_.lock();
    core::KernelLockDepth::Entered();
  }
  [[nodiscard]] bool try_lock() {
    if (!mutex_.try_lock()) return false;
    core::KernelLockDepth::Entered();
    return true;
  }
  void unlock() {
    mutex_.unlock();
    core::KernelLockDepth::Left();
  }

 private:
  std::mutex mutex_;
};

struct ExecutionCompositionAccess final {
 private:
  // Declared first so action workers and their permits are destroyed before
  // the admission state they release.
  std::atomic<std::uint64_t> transport_admission_{0};

 public:
  // Existing host authority for Apply and consumer effects. Ordinary effects
  // can coexist; a shared ROS-owner recovery is exclusive with all of them.
  // Neither side waits or queues. The guard is retained only for the actual
  // effect/rebuild transaction.
  class TransportAdmission final {
   public:
    TransportAdmission(const TransportAdmission &) = delete;
    TransportAdmission &operator=(const TransportAdmission &) = delete;
    TransportAdmission(TransportAdmission &&other) noexcept
        : state_(std::exchange(other.state_, nullptr)), recovery_(other.recovery_) {}
    TransportAdmission &operator=(TransportAdmission &&) = delete;
    ~TransportAdmission() {
      if (state_)
        state_->fetch_sub(recovery_ ? kRecoveryBit : 1U, std::memory_order_release);
    }
   private:
    friend struct ExecutionCompositionAccess;
    static constexpr std::uint64_t kRecoveryBit = std::uint64_t{1} << 63;
    TransportAdmission(std::atomic<std::uint64_t> &state, bool recovery)
        : state_(&state), recovery_(recovery) {}
    std::atomic<std::uint64_t> *state_;
    bool recovery_;
  };

  [[nodiscard]] std::optional<TransportAdmission> TryTransportEffect() noexcept {
    const auto previous = transport_admission_.fetch_add(1U, std::memory_order_acquire);
    if ((previous & TransportAdmission::kRecoveryBit) != 0U) {
      transport_admission_.fetch_sub(1U, std::memory_order_release);
      return std::nullopt;
    }
    return TransportAdmission(transport_admission_, false);
  }
  [[nodiscard]] std::optional<TransportAdmission> TryTransportRecovery() noexcept {
    std::uint64_t expected = 0;
    if (!transport_admission_.compare_exchange_strong(
            expected, TransportAdmission::kRecoveryBit, std::memory_order_acquire,
            std::memory_order_relaxed))
      return std::nullopt;
    return TransportAdmission(transport_admission_, true);
  }

  // Stable host diagnostic owner; independent of component/rebind lifetime.
  std::shared_ptr<ros2_control_execution::SignalRecorder> motion_trace{};
  // The recorder's lane: saves its recordings to History. The host's clean
  // shutdown calls `SaveOpenRecordingsTruncated()` on it (OD-589 / Q-9).
  std::shared_ptr<SignalRecorderLane> signal_recorder_lane{};
  // Stable for the host: every robot's Kernel and planner hold it, and read
  // through it the installed cell's observed-state sources. replace_current
  // replaces the list together with the composition.
  std::shared_ptr<core::CellModelStateHandle> cell_model_state{
      std::make_shared<core::CellModelStateHandle>()};
  // Stable for the host: every robot's planner offers the cell's occupancy
  // map from it (OD-649); rebound to the installed map after each commit.
  std::shared_ptr<PlannerOccupancyMapSlot> planner_occupancy_map{
      std::make_shared<PlannerOccupancyMapSlot>()};
  mutable CompositionMutex mutex;
  Composition *current{};
  // `current`'s direct-control targets, published with it (replace_current)
  // and read without `mutex` (audit R5: the run-readiness read).
  PublishedDirectControlTargets<core::ProgramTargetReferenceDTO> direct_control_targets;
  // Mutually exclusive with current, changed under this SAME mutex. No
  // physical owner/engine/controllable component is invented for logic alone.
  std::shared_ptr<ExecutionProduct> logical_product{};
  // Caller holds mutex. Invalid parallel physical/logical selections refuse;
  // there is no precedence fallback to a stale copy.
  [[nodiscard]] ExecutionProduct *product() const;
  // Read without `mutex` by the speed-change lane (OD-414). `physical_cell`:
  // `current` is set; changed with it, under `mutex`. `apply_in_progress`:
  // the host is installing an Apply (no motion runs meanwhile), so a speed
  // change is refused at once instead of waiting for the lock.
  std::atomic<bool> physical_cell{};
  std::atomic<bool> apply_in_progress{};
  // The stable cell Kernel. It is installed once and outlives every
  // composition; the urgent links and cell admission read it without the
  // composition lock.
  std::atomic<core::ResourceAddressedExecutionKernel *> addressed_kernel{};
  // Installed with the stable Kernel and retained independently of products.
  std::atomic<core::SqliteOperationJournal *> operation_journal{};
  // The cell's component runtime, installed once with the
  // stable Kernel and kept across Apply. The urgent links and the host tick read
  // it without the composition lock.
  std::shared_ptr<HostComponentRuntime> component_runtime{};
  std::atomic<std::weak_ptr<HostIoSignalRuntime>> applied_grip_signals{};
  // The I/O devices whose engine-link line counts as stalled (O10): set by
  // the command surface's router, read by the component runtime's
  // shared-transport fault hook without a lock.
  std::shared_ptr<DeviceLineStalls> engine_line_stalls{std::make_shared<DeviceLineStalls>()};
  // V-H1a: set once by the command surface when an execution socket's accept
  // fails (RecordAcceptFault); every component's fault hook reports it, read
  // lock-free. Latched: only the host's restart clears it.
  std::atomic<std::shared_ptr<const core::Fault>> command_accept_fault{};

  // Publish the installed transport membership while the existing Apply
  // mutation pin is held, before component state is refreshed. The callback
  // only reads immutable driver ownership metadata and publishes a snapshot.
  std::function<void(const Composition *)> publish_transport_membership;
  std::function<core::Result<std::shared_ptr<void>>(const std::string &)>
      enter_transport_effect;
  std::function<std::optional<core::ErrorDTO>(
      const std::string &, const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &)>
      transport_output_fault;
  std::function<std::optional<core::ErrorDTO>(const std::string &)> adapter_output_fault;

  std::function<core::Result<ProgramResetPositionCapability>(Composition&)>
      reset_robot_position_capability;
  // Admits a position reset under the composition lock. The effect it
  // returns holds what it moves and runs with that lock released (it waits
  // on ROS, OD-523).
  using ResetRobotPositionEffect = std::function<core::Result<void>(std::stop_token)>;
  std::function<core::Result<ResetRobotPositionEffect>(Composition&, const ProgramResetPositionRequest&)>
      reset_robot_position;

  // Runs slow verified source preparation before a frame's final shared pin.
  // Installed once with the stable host; no callback is invoked under Kernel.
  std::function<core::Result<void>(const core::IoProgramBlackboardScopeDTO &)>
      prepare_program_blackboard_context;

  // O20 (S1.7 (b)): whether the installed product's NamedApply is still
  // pending (memory, the composition by try_lock; nullopt while busy).
  std::function<std::optional<bool>()> program_blackboard_apply_pending;

  // Retire borrowed Kernel/journal pointers and quiesce in-flight shared
  // call leases before their actual owners begin destruction.
  void detach_addressed_owner();

  // Both run under the exclusive `mutex` and return the removed components'
  // interrupted action threads (HostComponentRuntime::SetComponents): the
  // caller destroys them only after releasing `mutex`, which those actions
  // take (route opening inside `enable`, a driver restart).
  [[nodiscard]] std::vector<std::jthread> replace_current(Composition *replacement);
  [[nodiscard]] std::vector<std::jthread> replace_logical_product(
      std::shared_ptr<ExecutionProduct> replacement);

};
/// The cell's observed-state sources for collision checks and planning, from
/// the cell's qualified physical sources: every source that has a coordinate
/// observation, with its component's stream-stale flag from `stream_stale`.
/// A source without one (a pneumatic gripper: no coordinate observation
/// exists) is left out, so its coordinates keep the model's value and it
/// never makes another component's state "absent".
[[nodiscard]] std::shared_ptr<const core::CellModelStateSources> CellModelStateSourcesOf(
    std::span<const CellFrameStateSource> sources,
    const deployment::CellKinematicIndex &index,
    const std::function<std::shared_ptr<const core::ComponentStreamStaleFlag>(
        const core::ControllableComponentId &)> &stream_stale);

/// Every component of `cell` with its adapter, in cell order: each view's
/// owner (on an arm member's view), its component adapter, then the I/O
/// provider components of its driver group; members carry owner and role.
/// Owners come before their members (the arm builds the owner; I/O member
/// views follow the robot views). The owner of a robot controller with its arm
/// deactivated is a view of its own (`owner_component` names the view
/// itself): it is listed once, as the owner.
[[nodiscard]] std::vector<core::CoordinatedComponent> CoordinatedComponentsOf(
    const Composition *cell);

/// Actual family-owned consumers and their offside stages. Keep these pins
/// until after the host has released its composition locks.
struct StagedAdapterTransportRecovery final {
  struct Entry final {
    std::shared_ptr<AdapterTransportConsumer> consumer;
    std::shared_ptr<void> stage;
  };
  std::vector<Entry> entries;
  std::shared_ptr<std::atomic<bool>> active;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> failed;
  std::shared_ptr<ros2_control_execution::Ros2TransportResources> replacement;
  bool committed{};
};
[[nodiscard]] core::Result<std::shared_ptr<StagedAdapterTransportRecovery>>
StageAdapterTransportRecovery(
    std::span<const std::pair<std::string, std::shared_ptr<AdapterTransportConsumer>>> consumers,
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &failed,
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &replacement);
[[nodiscard]] core::Result<void> CommitAdapterTransportRecovery(
    StagedAdapterTransportRecovery &stage);
[[nodiscard]] core::Result<void> ActivateAdapterTransportRecovery(
    StagedAdapterTransportRecovery &stage,
    const std::shared_ptr<ros2_control_execution::Ros2TransportResources> &published_owner);

// Callback setup only. No source/readiness/command authority is created.
void BindHostIoRuleEvidenceProcessor(
    ExecutionProduct &product,
    const std::shared_ptr<ExecutionCompositionAccess> &actual_access);

// The installed cell's ROS transport membership: one entry per component
// (its transport and its lifecycle are the component's). The views of a tool
// with several gripper targets share their handle; its entry holds every
// target's gripper runtime (OD-467 b).
[[nodiscard]] std::shared_ptr<InstalledRetainedTransportMembership>
RetainedTransportMembershipOf(const Composition &cell);

// Use one snapshot of each installed membership and the existing recovery gate.
[[nodiscard]] core::Result<std::shared_ptr<void>> EnterInstalledTransportEffect(
    ExecutionCompositionAccess &access, const std::string &component_id,
    const std::shared_ptr<const InstalledGenericIoMembership> &generic,
    const std::shared_ptr<const InstalledAdapterTransportMembership> &adapter,
    const std::shared_ptr<const InstalledRetainedTransportMembership> &retained);

// A reset of the Active TCP of every arm of a composition, admitted whole
// under the composition lock: it holds each member's handle and transport
// permit, so it runs with that lock released (its tool-offset sends wait on
// ROS, OD-523) and never touches the composition again.
class AdmittedActiveTcpReset final {
public:
  // Admits every affected member first and returns the first refusal (no
  // member reset then).
  [[nodiscard]] static core::Result<AdmittedActiveTcpReset> Admit(
      const Composition &composition, ExecutionCompositionAccess &access);
  // Resets the members in order and returns the first refusal.
  [[nodiscard]] core::Result<void> Run() const;

private:
  struct Member final {
    std::shared_ptr<RetainedRos2ControlRuntimeHandle> handle;
    std::shared_ptr<void> permit;  // none: the handle admits itself
  };
  std::vector<Member> members_;
};

// OD-579 (10): at host shutdown the I/O components of a composition (its own
// adapter, its provider drivers' write models and its members') post their
// open anomaly records to the Kernel (alive) and detach their sinks, so no
// component destruction posts after it.
inline void DetachIoAnomalyRecords(const Composition &composition) {
  if (auto *writer = dynamic_cast<IIoOutputWriter *>(composition.component_adapter.get()))
    writer->DetachAnomalyRecords();
  if (composition.io_provider_drivers) DetachIoAnomalyRecords(*composition.io_provider_drivers);
  for (const auto &member : composition.participant_compositions)
    if (member) DetachIoAnomalyRecords(*member);
}

} // namespace manyforge::roboplan_backend::host_detail
