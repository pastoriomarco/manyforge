#pragma once

#include "execution_event_stream.hpp"
#include "execution_host_commands.hpp"
#include "execution_host_engine_elements.hpp"
#include "execution_host_perception.hpp"
#include "execution_host_request_key_minter.hpp"
#include "execution_host_engine_facts.hpp"
#include "execution_host_engine_routing.hpp"
#include "execution_host_planning_jobs.hpp"
#include "execution_host_posix.hpp"
#include "execution_host_reply.hpp"
#include "execution_host_typed_values.hpp"
#include "ros_host_composition.hpp"
#include "manager_liveness_rpc_internal.hpp"
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_roboplan/io_output_writer.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_link_schema/urgent_control_generated.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <atomic>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <string_view>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

class ExecutionCommandSurface;

/// Declared before a command's composition lock: once it is released, a
/// Reset-position move (which changes the reset writer's state) marks F19
/// (OD-456; never a second lock under the composition's).
struct ResetCapabilityMarkAfterUnlock final {
  explicit ResetCapabilityMarkAfterUnlock(const bool selected) noexcept : due(selected) {}
  ResetCapabilityMarkAfterUnlock(const ResetCapabilityMarkAfterUnlock &) = delete;
  ResetCapabilityMarkAfterUnlock &operator=(const ResetCapabilityMarkAfterUnlock &) = delete;
  ~ResetCapabilityMarkAfterUnlock() {
    if (due) core::PostExecutionFactMarks(core::kFactMarkResetCapability);
  }

 private:
  bool due;
};

/// OD-541 (6): the one frame bound of the urgent-control links (UrgentFrame's
/// byte bounds, urgent_control.fbs); a datagram above it is a peer defect.
inline constexpr std::size_t kMaxUrgentFrameBytes = link::catalog::kUrgentFrameRequestBytes;
static_assert(link::catalog::kUrgentFrameAnswerBytes == kMaxUrgentFrameBytes);

/// OD-541 (1): the host's ends of the three urgent-control socketpairs
/// (ManagedRuntimeChildConfig `urgent_*_fd`); -1: no such link (a surface
/// built without the Manager, the tests). The surface owns them once built.
struct UrgentLinkFds final {
  int manager{-1};
  int headless{-1};
  int engine{-1};
};

/// OD-589 (c), design step 3: the host's event subscriptions, outside the
/// command surface. The surface starts them and lends its state and progress
/// reads while it runs; at its end it hands them off at a loop boundary
/// (state frozen at its last read, progress empty: the planned Halt has
/// ended every motion) and nothing calls into it again. The sessions keep
/// the stable journal's reader (not the composition's pointer, which the
/// owner detach clears) and the process's change signal, so they keep
/// serving rows while the host tears down. After the Kernel's Close the host
/// seals: the tail T is read, the Headless session sends every row through
/// it, the Manager observer is sent `sealed {T}`, then the acceptor stops.
/// No owner waits on a socket here: only the host's last teardown step
/// (`SealAndFinish`) waits for the final sends (no time limit; the
/// Manager's force ends the process).
class HostEventSessions final {
public:
  HostEventSessions() = default;
  HostEventSessions(const HostEventSessions &) = delete;
  HostEventSessions &operator=(const HostEventSessions &) = delete;
  ~HostEventSessions() { Stop(); }

  /// The stable journal, at its creation (configuration).
  void SetJournal(core::SqliteOperationJournal &journal) noexcept { journal_ = &journal; }
  /// Binds `execution-events.sock` and starts the acceptor (once; the
  /// surface's start). Later calls do nothing.
  void Start(const std::filesystem::path &run_root, std::string_view start_id_text,
             const std::filesystem::path &manager_run_root);
  /// The running surface lends its state and progress reads.
  void Attach(ExecutionCommandSurface &surface);
  /// The surface's end: freezes the state at its last read and waits only
  /// for a read in progress (memory, no socket).
  void HandOff() noexcept;
  /// After the Kernel's Close: reads T, seals, waits for every open role
  /// session's final sends, stops the acceptor. True when the final export
  /// succeeded (ExecutionEventStream::AwaitFinalSends). Without a started
  /// stream: true when no row remains (T == 0).
  [[nodiscard]] bool SealAndFinish() noexcept;
  /// Stops the acceptor and every subscription (idempotent).
  void Stop() noexcept;

private:
  [[nodiscard]] flatbuffers::Offset<link::ExecutionEventState> WriteState(flatbuffers::FlatBufferBuilder &fbb);
  [[nodiscard]] ExecutionEventProgressRows WriteProgress(flatbuffers::FlatBufferBuilder &fbb);
  [[nodiscard]] core::OperationJournalEventPageDTO ReadPage(std::uint64_t after) const;

  core::SqliteOperationJournal *journal_{};
  std::optional<CommandSocket> socket_;
  std::unique_ptr<ExecutionEventStream> stream_;
  std::jthread acceptor_;
  /// The lent reads: the surface while it runs, the reads in progress.
  std::mutex mutex_;
  std::condition_variable reads_done_;
  ExecutionCommandSurface *surface_{};
  std::size_t reads_{};
  /// The state after the hand-off (its last read), a finished message; empty:
  /// none.
  flatbuffers::DetachedBuffer frozen_;
};

struct ManagedExecutionSurfaceControl final {
  std::filesystem::path run_root;
  /// The Manager run root (the host's History records, OD-506 (77) S1).
  std::filesystem::path manager_run_root;
  /// The event subscriptions (OD-589); null: the surface serves none.
  HostEventSessions *event_sessions{};
  ExecutionCompositionAccess *composition_access{};
  component_manager::detail::ManagerLivenessCommandAdmission
      *manager_liveness_admission{};
  core::ApplicationStartId application_start_id;
  UrgentLinkFds urgent_links;
  RequestKeyMinter *request_keys{};
  std::mutex state_mutex;
  std::condition_variable state_changed;
  bool ready{};
  std::exception_ptr failure;
  // The running surface, guarded by `state_mutex`; null before it is ready
  // and once it has stopped.
  ExecutionCommandSurface *surface{};
  // Counter pushes running on the surface outside the lock (guarded by
  // `state_mutex`); the surface is unpublished and destroyed only at zero.
  std::size_t io_anomaly_pushes_running{};

  ManagedExecutionSurfaceControl(
      std::filesystem::path selected_run_root,
      ExecutionCompositionAccess *selected_composition_access,
      component_manager::detail::ManagerLivenessCommandAdmission
          *selected_manager_liveness_admission,
      core::ApplicationStartId selected_application_start_id,
      RequestKeyMinter *selected_request_keys);
};

void RunManagedExecutionCommandSurface(ManagedExecutionSurfaceControl &control,
                                       std::stop_token stop_token) noexcept;

/// Preempts the running surface's advisory planning and planning jobs for a
/// Program Reset claim, and releases the planning jobs of the run it ends; a
/// no-op while no surface runs.
void PreemptManagedExecutionSurfacePlanning(
    ManagedExecutionSurfaceControl &control,
    const component_manager::detail::KernelCellAdmissionRpcPacket
        &packet) noexcept;

/// An I/O device's anomaly counters changed: handed to the running surface
/// (the Program's keys and the rules' slots); a no-op while none runs.
void PushManagedExecutionSurfaceIoAnomalyCounters(ManagedExecutionSurfaceControl &control,
                                                  const std::string &component_id) noexcept;

/// `query_operation`'s reply for a declared target: its one resident
/// operation of the run, with its runtime scale (the ordinary socket's
/// QueryOperationResponse and the engine's stable query).
[[nodiscard]] ReplyOutcome ResidentOperationReply(const ProgramOperationQuery &query,
                                                  const core::ResourceAddressedExecutionKernel &kernel,
                                                  flatbuffers::FlatBufferBuilder &fbb);

/// OD-510 (6), amending OD-505 (72) A; C16: the host's capacities of one
/// publication (shared.fbs HostRuntimeCapacities, carried by the L1 `cell`
/// fact; each member's source as common.fbs RuntimeCapacity names it), and
/// that publication (ExecutionIdentity.active_publication_generation, the
/// physical or logical product's; 0 with none). Every capacity is 0 with no
/// physical composition, as the logical `targets` reply has no target.
struct HostCapacities final {
  std::uint64_t publication_generation{};
  std::size_t components{};
  std::size_t participants{};
  std::size_t participant_resources{};
  std::size_t resources{};
  std::size_t io_signals{};
  std::size_t rules{};
  std::size_t rule_read_keys{};
  std::size_t rule_inputs{};
  std::size_t stop_participants{};
  std::size_t component_streams{};
  std::size_t scene_resources{};
  std::size_t component_targets{};
  std::size_t program_bindings{};
  std::size_t system_signals{};
  std::size_t target_frames{};
  std::size_t target_joints{};
  std::size_t planning_capabilities{};
  std::size_t control_domains{};
  std::size_t target_tcps{};
  std::size_t tcp_contact_bodies{};
  std::size_t target_providers{};
  std::size_t gripper_frames{};
  std::size_t gripper_followers{};
  std::size_t gripper_presets{};
  std::size_t preset_coordinates{};
  std::size_t gripper_description_bytes{};
  /// OD-650 round 4: the distinct keys the installed global rules read
  /// together (HostRuleCatalog::read_keys).
  std::size_t rule_catalog_keys{};
};

/// OD-650 round 4: one publication's installed global rule catalog as its
/// `cell` fact carries it (l1_values.fbs RuleCatalogSnapshot), derived once
/// per publication with its capacities: the Applied identities, the rule ids
/// and the union of the keys they read (core::GlobalRuleReadKeys, F6's
/// per-rule `read_keys`), each sorted and unique.
struct HostRuleCatalog final {
  std::string retained_bundle_id;
  std::string graph_revision;
  std::optional<std::string> program_binding_id;
  std::vector<std::string> rule_ids;
  std::vector<std::string> read_keys;
};

class ExecutionCommandSurface final {
  friend struct ExecutionHostControlEndTestAccess;
  friend struct ExecutionHostUrgentLinksTestAccess;
  friend class HostEventSessions;
  // The Manager channel's component-lifecycle claim preempts planning as
  // the ordinary socket's does.
  friend void PreemptManagedExecutionSurfacePlanning(
      ManagedExecutionSurfaceControl &control,
      const component_manager::detail::KernelCellAdmissionRpcPacket
          &packet) noexcept;
  friend void PushManagedExecutionSurfaceIoAnomalyCounters(
      ManagedExecutionSurfaceControl &control, const std::string &component_id) noexcept;

public:
  /// `manager_run_root`: empty without a Manager (no History).
  ExecutionCommandSurface(
      std::filesystem::path run_root,
      ExecutionCompositionAccess &composition_access,
      component_manager::detail::ManagerLivenessCommandAdmission
          &manager_liveness_admission,
      core::ApplicationStartId application_start_id,
      std::filesystem::path manager_run_root, RequestKeyMinter &request_keys,
      UrgentLinkFds urgent_links = {});

  int Run(const std::stop_token stop_token = {});

private:
  /// `response_capacity` is the client's AtomicResponseCapacity; it bounds an
  /// inline trace, never a disk snapshot.
  /// An operator mark: one memory write on the signal recorder (OD-550 (4)).
  [[nodiscard]] ReplyOutcome MarkSignalRecording(const Command &command,
                                                 flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome
  ReadVolatileMotionTrace(const Command &command,
                          std::size_t response_capacity, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] CanonicalValue
  DirectControlTargetValue(Composition &composition) const;

  struct ResolvedObservationOwner final {
    Composition *composition;
    std::shared_ptr<RetainedObservedStateChannel> channel;
    core::RuntimeParticipantBinding physical;
    ResolvedTargetObservation resolved;
  };

  /// Why no unique owner qualified (OD-521 (1), OD-547 (1)): the refusal's
  /// candidates (each with its failed step's code and reason), each step's
  /// whole typed error (aligned with the candidates; nullopt for a step
  /// without one) for the one History record only, and whether several
  /// owners qualified.
  struct ObservationOwnerFailures final {
    link::ErrorDetailsProgramRunT run;
    std::vector<std::optional<core::ErrorDTO>> step_errors;
    bool ambiguous{};
  };

  [[nodiscard]] std::optional<ResolvedObservationOwner>
  ResolveObservationOwner(const core::ProgramBindingId &program_binding_id,
                          const core::ProgramTargetReferenceDTO &target,
                          const core::CapabilityId &capability_id,
                          const bool motion, Composition &composition,
                          ObservationOwnerFailures *failures = nullptr) const;

  [[nodiscard]] Composition *
  FindBindingComposition(const core::RuntimeParticipantBindingDTO &binding,
                         Composition &composition) const;

  [[nodiscard]] core::Result<core::GripperCommandStatusDTO>
  ReadCurrentGripperStatus(
      Composition &component,
      const core::RuntimeParticipantBinding &observation_binding) const;

  [[nodiscard]] ReplyOutcome
  FrameTransformResponse(const TargetObservationQuery &query,
                         Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome IoSignalQueryResponse(
      const TargetObservationQuery& query, Composition& composition, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] core::Result<core::IoSignalObservationDTO> ReadBoundIoSignal(
      const TargetObservationQuery& query, Composition& composition) const;
  /// `query_target`'s io_signal arm; `set_mock_io_input` writes the same
  /// observation (typed_values::WriteIoSignalTargetObservation).
  [[nodiscard]] ReplyOutcome IoSignalResponse(
      const TargetObservationQuery& query,
      const core::IoSignalObservationDTO& observation,
      flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome MockIoInputResponse(
      const MockIoInputSetRequest& request, Composition& composition, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome MockRunPauseResponse(
      const core::ProgramRunMockSimulationPauseRequestDTO& request,
      core::ResourceAddressedExecutionKernel& owner, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome MockNodeSimulationResponse(
      const core::ProgramNodeMockSimulationScopeDTO& requested_scope,
      const std::vector<core::ProgramMockSimulationSignalDTO>* requested_signals,
      ExecutionProduct& product, core::ResourceAddressedExecutionKernel& owner,
      flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome
  IoWatchResponse(const Command &command,
                  core::ResourceAddressedExecutionKernel &owner, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome ProgramBlackboardResponse(
      const core::IoProgramBlackboardPublicationDTO &publication,
      core::ResourceAddressedExecutionKernel &owner, flatbuffers::FlatBufferBuilder &fbb) const;

  /// `keep_history`: a refusal keeps its one History record (OD-521 (1), OD-547 (1));
  /// false for the host's own reads whose refusal is never sent.
  [[nodiscard]] ReplyOutcome
  QueryTargetResponse(const TargetObservationQuery &query,
                      Composition &composition, flatbuffers::FlatBufferBuilder &fbb,
                      bool keep_history = true) const;

  [[nodiscard]] ReplyOutcome
  QueryOperationResponse(const ProgramOperationQuery &query,
                         Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] CanonicalValue DirectControlObservedValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO &observed_state) const;

  [[nodiscard]] CanonicalValue DirectControlStatusValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO &observed_state) const;

  [[nodiscard]] CanonicalValue
  DirectControlGripperTargetValue(Composition &composition) const;

  [[nodiscard]] CanonicalValue DirectControlGripperObservedValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO *observed_state) const;

  [[nodiscard]] CanonicalValue DirectControlGripperStatusValue(
      Composition &composition,
      const core::ObservedStateSnapshotDTO *observed_state) const;

  struct CurrentControlState final {
    std::optional<core::ObservedStateSnapshotDTO> motion;
    std::optional<core::ObservedStateSnapshotDTO> gripper;
  };

  [[nodiscard]] CurrentControlState
  ReadCurrentControlState(Composition &composition) const;

  [[nodiscard]] CanonicalValue::Object
  IdentityFields(ExecutionProduct &composition,
                 const core::ProjectionRevisionDTO &projection) const;

  [[nodiscard]] CanonicalValue
  IdentityValue(ExecutionProduct &composition,
                const core::ProjectionRevisionDTO &projection) const;
  /// The typed `ExecutionIdentity` of IdentityValue.
  [[nodiscard]] flatbuffers::Offset<link::ExecutionIdentity>
  WriteIdentity(ExecutionProduct &composition, const core::ProjectionRevisionDTO &projection,
                flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] static std::optional<core::ErrorDTO> CaptureRunDevices(
      const Composition *composition, const core::ProgramBindingDTO &binding,
      std::shared_ptr<const engine_elements::ExchangeDevices> &devices);
  [[nodiscard]] std::optional<ReplyOutcome>
  ExecuteProgramCommand(const Command &command, ExecutionProduct &product, const Composition *composition,
                        core::ResourceAddressedExecutionKernel *owner, flatbuffers::FlatBufferBuilder &fbb);

  [[nodiscard]] ReplyOutcome
  ExecuteLogicalProduct(const Command &command, ExecutionProduct &product, flatbuffers::FlatBufferBuilder &fbb);

  [[nodiscard]] ReplyOutcome
  StatusResponse(Composition &composition,
                 const core::ProjectionRevisionDTO &projection, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome
  IdentityResponse(ExecutionProduct &composition,
                   const core::ProjectionRevisionDTO &projection, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome ResetRobotPositionCapabilityResponse(
      Composition &composition, const core::ProjectionRevisionDTO &projection,
      flatbuffers::FlatBufferBuilder &fbb) const;

  /// `reset_robot_position` and `reset_active_tcp`, on a deferred lane
  /// (OD-523): admitted under `composition_lock`, which is released while the
  /// effect waits on ROS (the effect holds its handles and transport
  /// permits) and taken again. The answer belongs to the publication the
  /// reset was admitted for; after an Apply changed it, a typed refusal.
  [[nodiscard]] ReplyOutcome ResetEffectResponse(const Command &command,
                                                 std::shared_lock<CompositionMutex> &composition_lock,
                                                 std::stop_token stop_token, flatbuffers::FlatBufferBuilder &fbb);

  [[nodiscard]] ReplyOutcome
  TargetsResponse(Composition &composition,
                  const core::ProjectionRevisionDTO &projection, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome
  ControlStateResponse(Composition &composition,
                       const core::ProjectionRevisionDTO &projection, flatbuffers::FlatBufferBuilder &fbb) const;

  /// One observed target row (`ObservationTargetRow`), keyed by
  /// {component, command target, capability}.
  struct ObservationRowValue final {
    std::tuple<std::string, std::string, std::string> key;
    std::vector<std::string> source_joint_names;
    std::vector<std::string> compiled_joint_names;
    std::vector<link::ObservedCoordinateKind> coordinate_kinds;
    std::vector<double> positions_si;
    std::string source_epoch;
    std::uint64_t source_sequence{};
  };

  /// The cell observation (`ExecutionObservation`), written by
  /// WriteObservation.
  struct ObservationValue final {
    std::string cell_id;
    std::string graph_revision;
    std::string retained_bundle_id;
    std::vector<ObservationRowValue> targets;
    std::vector<ObservationRowValue> measured_targets;
    std::vector<core::SpringCompressionDTO> spring_compressions;
  };

  struct ObservationProjection final {
    ObservationValue observation;
    std::shared_ptr<IRetainedObservedStateChannel> channel;
    std::string source_epoch;
    std::uint64_t source_sequence{};
    std::uint64_t change_generation{};
  };

  [[nodiscard]] ObservationProjection
  BuildObservationProjection(Composition &composition) const;
  /// The typed `observation` reply of a projection.
  [[nodiscard]] ReplyOutcome WriteObservation(const ObservationProjection &projection,
                                              flatbuffers::FlatBufferBuilder &fbb) const;

  /// Typed `targets` / `control_state` values (TargetsResponse,
  /// ControlStateResponse, StatusResponse) and their rows.
  [[nodiscard]] flatbuffers::Offset<link::ExecutionTargets>
  WriteTargets(Composition &composition, const core::ProjectionRevisionDTO &projection,
               flatbuffers::FlatBufferBuilder &fbb) const;
  /// The host's capacities of `composition` (OD-510 (6): the `cell` fact
  /// carries them): the sizes of the rows WriteTargets writes, counted from
  /// the composition without writing them.
  [[nodiscard]] HostCapacities CountHostCapacities(Composition &composition) const;
  [[nodiscard]] flatbuffers::Offset<link::MotionTargetCommand>
  WriteMotionTargetCommand(Composition &composition, Composition &owner, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] flatbuffers::Offset<link::GripperTargetCommand>
  WriteGripperTargetCommand(Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] flatbuffers::Offset<link::ExecutionControlState>
  WriteControlState(Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] flatbuffers::Offset<link::JointPositionsObserved>
  WriteMotionObserved(Composition &composition, const core::ObservedStateSnapshotDTO &observed_state,
                      flatbuffers::FlatBufferBuilder &fbb) const;
  /// Null for a component-local gripper without a state.
  [[nodiscard]] flatbuffers::Offset<link::CoordinateObserved>
  WriteGripperObserved(Composition &composition, const core::ObservedStateSnapshotDTO *observed_state,
                       flatbuffers::FlatBufferBuilder &fbb) const;
  /// Robot control's `active_tcp`; null without a ROS runtime handle.
  [[nodiscard]] flatbuffers::Offset<link::ActiveTcpStatus>
  WriteActiveTcpStatus(Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome
  ObservationResponse(Composition &composition, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome
  ObservationResponseAfter(const Command &command, const int client_fd,
                           const std::stop_token stop_token, flatbuffers::FlatBufferBuilder &fbb) const;

  [[nodiscard]] ReplyOutcome
  ExecuteStop(const Command &command,
              core::ResourceAddressedExecutionKernel &addressed_kernel, flatbuffers::FlatBufferBuilder &fbb);

  /// A Stop form's acceptance by the Kernel (never refused, G2): the
  /// accepted event, or a Program-selection Stop's whole acceptance.
  static void SubmitStop(const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel,
                         core::UrgentProgramSelection &storage);
  struct StopReader {
    StopReader();
    StopCommandDecoder decoder;
    core::UrgentProgramSelection storage;
  };
  static StopReader &ThreadStopReader();

  /// `read_stop` (component socket): the Stop's status. A held
  /// read (OD-499 (48): the command names the state the client knows) whose
  /// Stop is still in that state is not answered here: `hold` is set and the
  /// caller hands the connection to the held Stop reads (HoldStopRead).
  [[nodiscard]] ReplyOutcome
  ReadStop(const Command &command,
           core::ResourceAddressedExecutionKernel &addressed_kernel, flatbuffers::FlatBufferBuilder &fbb,
           bool &hold) const;

  /// Held Stop reads (OD-499 (48), OD-214): a `read_stop` naming the state
  /// its client knows is answered once the Stop's state differs from it,
  /// woken by the Kernel's change signal, with no time limit; it ends when
  /// its connection closes or the host stops. The component lane hands the
  /// connection over (memory only, under `mutex`) and is free at once; the
  /// held reads' own thread answers them. At most
  /// kComponentLaneClientCapacity reads can be outstanding. Further
  /// requests that would need to wait receive
  /// `execution_command_lane_busy`.
  struct HeldStopRead final {
    FileDescriptor client;
    core::StopEventId event_id{0U};
    bool known_complete{};
  };
  struct HeldStopReads final {
    std::mutex mutex;
    /// Handed over by the component lane, not yet taken by the held reads' thread.
    std::vector<HeldStopRead> handed;
    /// Handed and held; read by the change-signal waiter, which wakes the
    /// held reads' thread only while one is held.
    std::atomic<std::size_t> count{0U};
    /// The held reads' thread's wake: a hand-over, a change, the host's stop.
    FileDescriptor wake{::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)};
  };
  /// The component lane's hand-over; false when
  /// kComponentLaneClientCapacity reads are already held (the client is
  /// then still the caller's).
  [[nodiscard]] bool HoldStopRead(FileDescriptor &client, core::StopEventId event_id, bool known_complete);
  void WakeHeldStopReads() noexcept;
  /// The held reads' own thread: answers each held read whose Stop changed
  /// (or that can no longer be read), drops each whose connection closed.
  void RunHeldStopReads(std::stop_token stop_token) noexcept;
  /// Waits on the Kernel's change signal (no period) and wakes the held
  /// reads' thread while one is held.
  void RunStopChangeWaiter(std::stop_token stop_token) noexcept;

  /// `read_component_model` (component socket):
  /// `component_states`, `cell_latch`, `signal_samples`, `rule_holds` and
  /// `required_signal_ids` (the inputs the Applied Program reads).
  [[nodiscard]] ReplyOutcome ReadComponentModelResponse(
      core::ResourceAddressedExecutionKernel &addressed_kernel, flatbuffers::FlatBufferBuilder &fbb) const;
  /// Starts one component action (`component_action`).
  [[nodiscard]] ReplyOutcome ComponentActionResponse(const Command &command, flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome ComponentRecoveryPreflightResponse(const Command &command,
                                                                flatbuffers::FlatBufferBuilder &fbb) const;
  /// `set_runtime_scale_control` on the speed-scaling lane (handed over by
  /// the urgent-control links, OD-541 (3)), from the stable
  /// Kernel without the composition lock, as Stop is served (OD-414):
  /// refused `apply_in_progress` during an Apply, `execution_owner_not_ready`
  /// with no physical cell; otherwise the Kernel records the latest value.
  [[nodiscard]] ReplyOutcome SetRuntimeScaleControlResponse(
      const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel,
      flatbuffers::FlatBufferBuilder &fbb) const;
  /// `set_io_output`: the Kernel admits the write
  /// (`cell_latched`, `rule_holds`), then the component's adapter writes it.
  /// A refusal is an error reply; the write's outcome is `result`.
  /// OD-330 (a): `write` gets the component's Stop epoch token current at
  /// admission; a Stop covering the component before the send prevents it.
  /// `admitted`: the token of a write that waited on its device's line
  /// (EngineHostPort::WriteStop); empty for one admitted now.
  [[nodiscard]] ReplyOutcome WriteOutputs(
      const std::vector<core::IoSignalId> &signals, bool manual,
      core::ResourceAddressedExecutionKernel &addressed_kernel,
      const std::function<SetOutputResult(IIoOutputWriter &, std::stop_token)> &write,
      const std::stop_token &admitted, link::Reply type,
      flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome SetIoOutputsResponse(
      const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel, std::stop_token admitted,
      flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] ReplyOutcome SetIoOutputResponse(
      const Command &command, core::ResourceAddressedExecutionKernel &addressed_kernel, std::stop_token admitted,
      flatbuffers::FlatBufferBuilder &fbb) const;
  /// Who reads the component model fields.
  enum class ComponentModelRead {
    /// `read_component_model` (component socket): every field, samples with
    /// their age; never waits for an Apply holding the composition.
    kControl,
    /// The `events` reply and the event stream's `state`: the signal samples
    /// without their age, so only a value, source or freshness change makes a
    /// new state.
    kState,
  };
  [[nodiscard]] typed_values::ComponentModelFacts ReadComponentModel(
      core::ResourceAddressedExecutionKernel &addressed_kernel, ComponentModelRead read) const;
  /// The `runtime_faults` inputs, read from the Kernel's memory.
  [[nodiscard]] static typed_values::RuntimeFaultFacts ReadRuntimeFaults(
      const core::ResourceAddressedExecutionKernel &owner);

  [[nodiscard]] ReplyOutcome EventsResponse(const Command &command, flatbuffers::FlatBufferBuilder &fbb) const;

  /// Active TCP: each robot's `{component_id, entry | null,
  /// registration_generation, sequence}`, read under its owner's lock; a
  /// reader keeps the greatest pair per robot from results, reads and
  /// `active_tcp_changed` rows.
  [[nodiscard]] CanonicalValue ActiveTcpBaselineValue() const;
  [[nodiscard]] static CanonicalValue ActiveTcpBaselineValue(Composition &composition);
  /// The typed baseline (`[ActiveTcpRobot]`): no composition, no robots.
  [[nodiscard]] static flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ActiveTcpRobot>>>
  WriteActiveTcpRobots(const Composition *composition, flatbuffers::FlatBufferBuilder &fbb);
  /// `read_active_tcp` / `reset_active_tcp` replies: every robot's Active
  /// TCP (after the reset, ResetEffectResponse).
  [[nodiscard]] ReplyOutcome ActiveTcpResponse(const Composition *composition, link::Reply type,
                                              flatbuffers::FlatBufferBuilder &fbb) const;
  /// Robot control's `active_tcp: {entry, display} | null`.
  [[nodiscard]] CanonicalValue ActiveTcpStatusValue(Composition &composition) const;

  /// Event stream reads (HostEventSessions): the `events` reply facts
  /// without page and progress.
  [[nodiscard]] flatbuffers::Offset<link::ExecutionEventState>
  WriteEventStreamState(flatbuffers::FlatBufferBuilder &fbb) const;
  /// The executing direct-control operations' progress rows, as in the
  /// `events` reply's `operation_progress`.
  [[nodiscard]] ExecutionEventProgressRows WriteEventStreamProgress(flatbuffers::FlatBufferBuilder &fbb) const;
  [[nodiscard]] std::vector<typed_values::OperationProgressRow>
  OperationProgressRows(core::ResourceAddressedExecutionKernel &owner) const;

  /// `latched_scene`: a preview's or pick/place plan's before-planning
  /// scene latch, taken by the caller with no lock held (OD-420 (A)).
  [[nodiscard]] ReplyOutcome
  Execute(const Command &command, Composition &composition,
          const core::ProjectionRevisionDTO &projection,
          const std::stop_token planning_stop_token, flatbuffers::FlatBufferBuilder &fbb,
          const std::optional<core::ProjectionRevisionDTO> &latched_scene = std::nullopt);

  [[nodiscard]] std::optional<core::ErrorDTO> LastReconcileError() const;

  void RunReconciliationLane(std::stop_token stop_token) noexcept;

  /// A socket lane's accepted connections that have not yet sent their
  /// (next) request, in serving order, and the poll set built from them.
  /// Owned by the lane's one thread; no time limit applies to them.
  struct LaneConnections final {
    /// Reserved to `lane`'s fixed client capacity (LaneClientCapacity).
    explicit LaneConnections(CommandLane lane);
    std::vector<FileDescriptor> waiting;
    std::vector<pollfd> descriptors;
  };

  /// Socket lanes only wait for clients; they need no periodic wakeup.
  /// Every reason to leave a lane (its stop request, a failed lane, a process
  /// stop signal) makes one of these descriptors readable. Waits on the
  /// listening `socket` and on every waiting connection of `lane`;
  /// `lane.descriptors[0]` is the listening socket's (-1, ignored, once
  /// `command_lane`'s accept failed).
  [[nodiscard]] int WaitForLane(const int socket, const CommandLane command_lane,
                                LaneConnections &lane) const;

  /// Ends every socket-lane wait. The wake stays readable: it is raised only
  /// when this surface is stopping.
  void WakeLanes() noexcept;

  [[nodiscard]] bool LanesWoken() const noexcept;

  void RunObservationLane(std::stop_token stop_token) noexcept;

  void RunComponentLane(std::stop_token stop_token) noexcept;

  /// After a WaitForLane: drops the waiting connections that hung up,
  /// serves the oldest one whose request has arrived, then accepts one new
  /// connection if the listening socket is readable. One request at a time.
  void ServeLaneTurn(const CommandSocket &socket, const CommandLane lane,
                     LaneConnections &connections,
                     const std::stop_token stop_token = {}) noexcept;

  /// Accepts one connection of this process's user onto `waiting`. Any
  /// failure but "no client now" is RecordAcceptFault's (V-H1a).
  void AcceptClient(const CommandSocket &socket, const CommandLane lane,
                    std::vector<FileDescriptor> &waiting) noexcept;

  /// The lane stops polling its listening socket and the cell's components
  /// report the latched `kCommunication` fault (reason
  /// `execution_command_accept_failed`) through
  /// `ExecutionCompositionAccess::command_accept_fault`. Never ends the host.
  void RecordAcceptFault(CommandLane lane, int error) noexcept;

  /// OD-470 (bf): the connections `lane` holds at once
  /// (execution_host_config.hpp); a client beyond it is answered
  /// `execution_command_lane_busy` and closed.
  [[nodiscard]] static std::size_t LaneClientCapacity(CommandLane lane) noexcept;

  /// Receives, handles or hands off, and answers one request of `client`.
  /// True when the connection stays open for its next request (the
  /// observation lane after its reply).
  [[nodiscard]] bool ServeRequest(FileDescriptor &client, const CommandLane lane,
                                  const std::stop_token stop_token) noexcept;

  /// Sends one reply without waiting (V-H1b). False when the client is to be
  /// closed: it is gone, or the reply did not fit (it does not read its
  /// replies; logged once, `execution_command_client_not_reading`).
  [[nodiscard]] bool SendResponse(
      const int client, flatbuffers::FlatBufferBuilder &fbb, const ReplyOutcome &response,
      std::optional<link::RefusedCommand> cell_admission_command) const;

  /// Lane and ordering contract of the execution sockets.
  ///
  /// Every ordinary and component connection carries one request and
  /// its response, so a client that needs A before B already waits for A's
  /// response; requests on different connections or sockets are ordered by
  /// nothing but the owner fences below, never by arrival. Each socket's
  /// thread handles one request at a time, from whichever connection has
  /// sent one (oldest connection first); a connection that has not sent its
  /// request yet waits without a time limit and holds up no other.
  ///
  /// - Urgent-control links (OD-541, not sockets with clients: three
  ///   inherited socketpairs, `mf_urgent_links`): Stop, Program Stop,
  ///   Program-selection Stop, full and recognized Stop, and the speed
  ///   hand-off to the runtime-scale lane. They never take the composition
  ///   lock, so neither planning, an Apply nor a component request delays
  ///   them. Each request is a bounded in-memory step.
  /// - Observation socket: observation sessions and the volatile trace.
  /// - Component socket: Stop status and planning-job control read the
  ///   stable Kernel and job table directly. Unchanged Stop reads move
  ///   to the held reads thread. Component actions, recovery preflight,
  ///   the component model and operator-alarm attention share this lane.
  ///   It takes the composition only by try_lock.
  /// - Ordinary socket: operation controls (Reset,
  ///   acknowledgement), events, reads, Program selection and capture, cell
  ///   admission and recovery. It never waits for planning, submission
  ///   ordering, a Manager round trip or an output write; those go to
  ///   deferred lanes.
  /// - Submission-ordered lane: requests whose Kernel entry takes submission
  ///   ordering (IsSubmissionOrdered), pick/place planning jobs among them:
  ///   their client is answered at accept, the outcome is read from the job
  ///   table (PlanningJobTable) on the component socket. One worker,
  ///   FIFO in accept order, one in flight, as the single ordinary lane
  ///   executed them before.
  /// - Scene-read lane: projections that first read the live Scene revision
  ///   from Manager (ReadsManagerScene). One worker, FIFO.
  /// - Output lane: `set_io_output`, manual and Program alike. One worker,
  ///   FIFO in accept order, one in flight; the Kernel admits each write
  ///   when it starts, and a started write completes.
  /// - Motion-trace lane: ordinary requests copy the volatile ring under
  ///   its lock, then encode and write the snapshot on a dedicated worker.
  ///
  /// Cross-lane fences: Reset and recovery name the exact operation
  /// revision, or Stop id and generation they act on, and their clients issue
  /// them only after reading that state. A stale name is refused (the Program
  /// owner also refuses a cycle Reset while its Stop is not terminal); a
  /// Kernel Reset of a participant still stopping hard-stops it first, so no
  /// ordering of the sockets lets Reset restart motion or release a newer Stop. Alarm
  /// attention is fenced by host boot and monotonic generation
  /// and evaluated at admission only by age, so admission on another lane
  /// observes either the previous or the new publication, both valid. Event
  /// pages are journal-sequence ordered.
  [[nodiscard]] core::ResourceAddressedExecutionKernel &StableKernel() const;

  [[nodiscard]] ReplyOutcome
  OwnerNotReadyResponse(const Command &command) const;

  /// A deferred speed reply's way back (OD-541 (3)): the urgent link (its
  /// descriptor stays the surface's; never moved, never closed while the
  /// surface lives) and the request it answers.
  struct UrgentReplyHandle final {
    std::size_t link{};
    std::uint64_t request_seq{};
  };

  struct PendingDeferredCommand final {
    FileDescriptor client;
    Command command;
    std::stop_source cancellation;
    /// Set for a request of an urgent link: answered there, once, without
    /// waiting (`client` is then empty).
    std::optional<UrgentReplyHandle> urgent{};
  };

  struct DeferredLane final {
    explicit DeferredLane(const std::string_view busy) : busy_code(busy) {}
    const std::string_view busy_code;
    std::mutex mutex;
    std::condition_variable_any ready;
    std::deque<PendingDeferredCommand> queue;
    std::optional<std::stop_source> in_flight;
  };

  [[nodiscard]] bool EnqueueDeferred(DeferredLane &lane, FileDescriptor &client,
                                     Command command);
  /// The same for an urgent link's request (`set_runtime_scale_control`).
  [[nodiscard]] bool EnqueueUrgentDeferred(DeferredLane &lane, UrgentReplyHandle handle,
                                           Command command);

  /// Cancels every advisory planning query already accepted, executing or
  /// queued; a queued one then reaches the Kernel already cancelled. Only
  /// planning consults the token: a queued submit or read is unaffected, and
  /// a pick/place planning job plans with its own source (PreemptPlanningJobs).
  /// Called before a Stop or a component-lifecycle cell-admission claim is
  /// dispatched and after a Reset is accepted; none waits for the cancelled
  /// planning to return. (The Kernel's own
  /// Reset of a participant additionally preempts that participant's preview
  /// before taking its lifecycle lock.)
  void PreemptPlanning() noexcept;

  /// Pick/place planning jobs (OD-213 (1)). A job is accepted at once and
  /// planned on the submission-ordered lane; read, cancel and release are
  /// served on the component socket, memory only (on the ordinary socket a
  /// value publication waiting for the submission lock can hold them for a
  /// whole plan). A Stop never reaches a job; a Program Reset claim, a reset-position
  /// move and an accepted Reset preempt every job (their own reasons, as for
  /// PreemptPlanning), and a Program Reset claim releases its run's jobs.
  [[nodiscard]] ReplyOutcome AcceptPlanningJob(const Command &command,
                                               Composition &composition, flatbuffers::FlatBufferBuilder &fbb);
  [[nodiscard]] ReplyOutcome PlanningJobResponse(const Command &command, flatbuffers::FlatBufferBuilder &fbb);
  void RunPlanningJob(const Command &command,
                      const std::stop_token lane_stop_token) noexcept;
  void PreemptPlanningJobs(
      const component_manager::detail::KernelCellAdmissionRpcPacket
          &packet) noexcept;

  [[nodiscard]] ReplyOutcome
  DeferredResponse(const Command &command, const std::stop_token cancellation,
                   const std::stop_token lane_stop_token, flatbuffers::FlatBufferBuilder &fbb);

  /// The deferred lanes' way into the current composition: under its shared
  /// lock, after the Manager Scene read and the before-planning scene latch
  /// (each with the lock released), `run(composition_lock, composition,
  /// projection, latched_scene)`; without a product or a physical composition, the
  /// owner-not-ready or logical-product answer.
  template <class Body>
  [[nodiscard]] ReplyOutcome WithDeferredComposition(const Command &command, std::stop_token lane_stop_token,
                                                     flatbuffers::FlatBufferBuilder &fbb, Body &&run);

  /// Plans one pick or place (Execute's plan, a planning job's run).
  [[nodiscard]] PlanningJobOutcome
  PlanPickPlace(const Command &command, Composition &composition, std::stop_token planning_stop_token,
                const std::optional<core::ProjectionRevisionDTO> &latched_scene);

  void RunDeferredLane(DeferredLane &lane,
                       const std::stop_token stop_token) noexcept;

  // --- The urgent-control links (OD-541; execution_host_urgent_links.cpp) ---

  /// One urgent link (OD-541 (1)): its producer and the host's end.
  struct UrgentLink final {
    link::UrgentProducer producer{link::UrgentProducer::manager};
    FileDescriptor fd;
    /// Reader thread only: the producer's Hello arrived (C22).
    bool hello_seen{};
    /// Reader thread only: closed in a planned stop, no longer read.
    bool ended{};
  };

  /// Startup (C16, C17, OD-541 (2)): the link's measured socket buffers
  /// (`SO_SNDBUF`, `SO_RCVBUF`) hold `frames` frames of kMaxUrgentFrameBytes;
  /// otherwise the typed refusal `urgent_link_capacity_exceeded`. The only
  /// literal ceiling of the urgent links (the frame counts are derived by
  /// their producers' configuration).
  [[nodiscard]] static std::optional<core::ErrorDTO> UrgentLinkCapacityRefusal(
      int fd, std::size_t frames, link::UrgentProducer producer);

  /// `mf_urgent_links` (OD-541 (6)): a static poll set {wake, Manager,
  /// Headless, engine}; one frame per ready source per turn, round-robin;
  /// the stop and a lost link are checked between dispatches. Transport and
  /// memory-only acceptance only: no ROS wait, no composition lock.
  void RunUrgentLinks(std::stop_token stop_token) noexcept;
  /// Receives and serves one frame of `link` (`revents` from the poll).
  void ServeUrgentFrame(std::size_t link, short revents, std::uint8_t *buffer) noexcept;
  /// The Hello each way (C22): sent by the host at the reader's start.
  void SendUrgentHello(std::size_t link) noexcept;
  /// A Stop form's memory-only acceptance on the reader thread
  /// (PreemptPlanning, then the Kernel's Stop); an engine Stop
  /// (`engine` set) is kept on its L1 route first (Engine cross-link).
  [[nodiscard]] ReplyOutcome UrgentStop(const Command &command,
                                        const link::UrgentEngineCorrelation *engine,
                                        flatbuffers::FlatBufferBuilder &fbb);
  /// Sends `response` as the UrgentReply to `request_seq`, without waiting
  /// (MSG_DONTWAIT). A reply that does not fit (the producer does not read)
  /// or a gone peer is the link's loss.
  void SendUrgentReply(std::size_t link, std::uint64_t request_seq, flatbuffers::FlatBufferBuilder &fbb,
                       const ReplyOutcome &response) noexcept;
  /// C21: a peer defect: one UrgentClose (non-blocking), then the link is
  /// lost.
  void CloseUrgentLink(std::size_t link, const core::ErrorDTO &error) noexcept;
  /// The link's loss (OD-541 (5)): a component fault that ends the host
  /// (Run throws `urgent_link_lost`; the Manager records the application's
  /// end). The first loss is kept; the lanes are woken.
  void UrgentLinkLost(std::size_t link, core::ErrorReason reason) noexcept;
  [[nodiscard]] core::ErrorDTO UrgentLinkLostError() const;

  /// `A` (contract 1.1) and its 16-hex text, the one form on every wire.
  core::ApplicationStartId application_start_id_;
  std::string start_id_text_;
  /// The Manager run root (`manager-history.sock`): where the host keeps its
  /// own free text in History (OD-506 (77) S1); empty without a Manager.
  std::filesystem::path manager_run_root_;
  ExecutionCompositionAccess &composition_access_;
  component_manager::detail::ManagerLivenessCommandAdmission
      &manager_liveness_admission_;
  /// The execution host's minter (OD-468 (2)): the keys of the requests the
  /// host itself sends (the observed-set commit).
  RequestKeyMinter &request_keys_;
  HostLock host_lock_;
  CommandSocket command_socket_;
  CommandSocket observation_socket_;
  CommandSocket component_socket_;
  mutable std::atomic<bool> client_not_reading_logged_{false};
  // V-H1a: per lane (CommandLane order), its accept failed; it then stops
  // polling its listening socket (RecordAcceptFault).
  std::array<std::atomic<bool>, 3> accept_failed_{};
  FileDescriptor lane_wake_{::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK)};
  std::atomic<bool> component_socket_failed_{false};
  std::atomic<bool> reconciliation_lane_failed_{false};
  mutable std::mutex reconcile_error_mutex_;
  std::optional<core::ErrorDTO> last_reconcile_error_;
  std::exception_ptr reconciliation_lane_failure_;
  DeferredLane submission_ordered_lane_{"execution_submission_lane_busy"};
  PlanningJobTable planning_jobs_;
  DeferredLane scene_read_lane_{"execution_scene_read_lane_busy"};
  DeferredLane runtime_scale_lane_{"execution_runtime_scale_lane_busy"};
  DeferredLane io_output_lane_{"execution_io_output_lane_busy"};
  // Motion-trace snapshot encoding and file writes; its own thread.
  DeferredLane motion_trace_lane_{"motion_trace_store_busy"};
  HeldStopReads held_stop_reads_;
  /// OD-541: Manager, Headless, engine (UrgentProducer order).
  std::array<UrgentLink, 3> urgent_links_;
  /// Reader thread only: the Stop event of the Manager's own Halt. It halts
  /// only to stop the application; once that Stop is complete with everything
  /// stopped, the Program engine exits before this host.
  std::optional<core::StopEventId> planned_stop_;
  [[nodiscard]] bool PlannedStopComplete() const;
  /// Only the urgent reader fills this reply. Each frame is encoded before
  /// it reads the next command, including an exact replay.
  core::UrgentProgramSelection urgent_acceptance_;
  StopCommandDecoder urgent_stop_decoder_;
  /// The first urgent link lost and why (written once, by the thread that
  /// set `urgent_link_lost_claimed_`, before `urgent_link_failed_`).
  std::atomic<bool> urgent_link_lost_claimed_{false};
  std::atomic<bool> urgent_link_failed_{false};
  std::size_t urgent_lost_link_{};
  core::ErrorReason urgent_lost_reason_{};

  /// The engine's link L1 (contract §1): its own socket, served by its own
  /// link thread; one link per host lifetime, after the hello names the
  /// engine and this application start.
  CommandSocket engine_link_socket_;
  engine_link::EngineLinkReceiver engine_link_;

  /// The engine's pushed facts (contract §4, S1.6): the sources of one cut,
  /// read on the publisher thread from memory (never the journal). Each
  /// takes its own short section; composition reads use try_lock.
  [[nodiscard]] engine_facts::Source EngineFactSource();
  /// F8: the cell's value written into the publisher's builder; nullopt
  /// with no Kernel installed.
  [[nodiscard]] std::optional<flatbuffers::Offset<link::CellValue>>
  EngineFactCell(flatbuffers::FlatBufferBuilder &fbb) const;
  /// OD-510 (6), C16: the active publication's capacities, derived once per
  /// publication on the fact publisher's thread (EngineFactCell). Read under
  /// the composition's shared lock, by try_lock: while an Apply holds it, the
  /// fact keeps the previous publication with its own capacities (the engine
  /// matches the publication to its `targets` reply and waits for the new
  /// one).
  mutable HostCapacities published_capacities_{};
  /// OD-650 round 4: that publication's rule catalog (none with no product),
  /// derived with `published_capacities_` and replaced with them.
  mutable std::optional<HostRuleCatalog> published_rule_catalog_{};
  /// F19: today's `reset_robot_position_capability` reply as a fact.
  [[nodiscard]] std::optional<engine_facts::ResetCapabilityRead> EngineFactResetPositionCapability() const;
  [[nodiscard]] engine_facts::RunScopeRead EngineFactRunScope();
  /// The claimed run's scope (F3's value), whether or not it is answered.
  [[nodiscard]] engine_facts::RunScopeRead ReadRunScope() const;
  [[nodiscard]] std::optional<core::StopEventStatusDTO> EngineFactStop(std::uint64_t event_id) const;
  [[nodiscard]] std::vector<engine_facts::OperationRead>
  EngineFactOperations(const std::vector<std::uint64_t> &operation_ids) const;
  [[nodiscard]] std::vector<core::IoRuleStateFactDTO> EngineFactRuleStates() const;
  [[nodiscard]] std::optional<engine_facts::SystemValuesRead> EngineFactSystemValues() const;
  [[nodiscard]] std::vector<engine_facts::JobRead> EngineFactJobs() const;
  /// F18 baseline (OD-422 (1)): every gripper's current status. The
  /// composition by try_lock only to pin the backends; each read after it is
  /// released, under the gripper's own mutex.
  [[nodiscard]] std::optional<std::vector<engine_facts::GripperStatusRead>>
  EngineFactGripperStatuses() const;

  /// L1's facts publisher (S1.6): publishes the facts into the link's queue
  /// and sequences the router's results with them (R1, R3, R4). Declared
  /// after `engine_link_` and before `engine_router_`: the router's workers
  /// hand to it, so they are joined first, and it ends before the link.
  /// Mutable: a const write path hands its counters over (`PushIoAnomalyCounters`).
  mutable engine_facts::EngineFactPublisher engine_facts_;
  /// The counters last handed to `engine_facts_`, per I/O device (a leaf
  /// lock, memory only).
  mutable std::mutex io_anomaly_mutex_;
  mutable std::map<std::string, IoAnomalyCountersRead> io_anomaly_pushed_;

  /// The engine link's request handler, on the link thread; never blocks:
  /// hands the request to `engine_router_`.
  void RouteEngineRequest(engine_link::ReceivedRequest request);

  /// Today's command for an engine request (S1.7), on `lane`: the stable
  /// Kernel at once, the composition at once only by try_lock
  /// (`apply_in_progress` while an Apply holds it), or, on a pool or line
  /// worker, the deferred lanes' way (planning, with the latch first).
  [[nodiscard]] ReplyOutcome EngineResponse(const Command &command,
                                            engine_elements::Lane lane,
                                            std::stop_token stop, flatbuffers::FlatBufferBuilder &fbb);
  /// `set_rule_active`, `reset_rule_activation`, `clear_outside_change`:
  /// Program node effects on core-held state (ordinary socket and L1).
  [[nodiscard]] ReplyOutcome RuleEffectResponse(const Command &command, flatbuffers::FlatBufferBuilder &fbb);
  /// OD-422 (2): a carried-object loss as F7 `grasp_lost`, every one.
  void PushCarriedObjectLost(const CarriedObjectLostSetRequest &request);
  /// F7 `io_anomaly`: the device's counters as the Program reads them, handed
  /// to the engine link's publisher when they differ from the last ones
  /// handed over (`force`: always, after the run-open reset). A write calls
  /// it before its result, so the link carries a raised counter ahead of the
  /// failed write's result; the model's own events call it for the anomalies
  /// that no write meets. Memory only.
  void PushIoAnomalyCounters(const std::string &component_id, bool force = false) const;
  void PushAllIoAnomalyCounters() const;

  /// The element tables' host port (S1.7): today's commands and the
  /// memory reads the tables need, on this surface. Defined in
  /// execution_host_surface_engine.cpp.
  class EngineHostPort final : public engine_elements::EngineHost {
   public:
    explicit EngineHostPort(ExecutionCommandSurface &surface) : surface_(surface) {}
    ReplyOutcome Run(link::Command type, const void *body, engine_elements::Lane lane,
                     flatbuffers::FlatBufferBuilder &builder, std::stop_token stop) noexcept override;
    std::variant<core::PreparedJoinResult, core::ErrorDTO> PrepareTarget(
        std::uint64_t run, std::uint64_t id, const link::PrepareMembers &members,
        std::optional<std::uint64_t> predecessor, std::stop_token stop) noexcept override;
    std::optional<core::ErrorDTO> DiscardTargetPreparation(
        std::uint64_t run, std::uint64_t id, std::string_view component, std::string_view target) noexcept override;
    std::optional<link::PreparationDiscardReason> ReadPreparationDiscard(
        std::uint64_t run, std::uint64_t id, std::string_view component,
        std::string_view target) noexcept override;
    ReplyOutcome SubmitTarget(std::uint64_t run, const link::SubmitCommand &submit, std::optional<std::uint64_t> id,
                              std::shared_ptr<core::IExecutionMotionEffects> effects,
                              engine_elements::Lane lane, flatbuffers::FlatBufferBuilder &builder,
                              std::stop_token stop) noexcept override;
    std::variant<double, core::ErrorDTO> OutputLag(
        std::uint64_t run, const engine_elements::SignalKey &output) noexcept override;
    ReplyOutcome ArmTarget(std::uint64_t run, std::uint64_t arm_request_id,
                           std::uint64_t predecessor_operation, const link::ArmMembers &members,
                           std::shared_ptr<core::ExecutionDispatchToken> dispatch, flatbuffers::FlatBufferBuilder &builder,
                           std::stop_token stop) noexcept override;
    core::BlendDisposition BlendState(
        std::uint64_t operation_id,
        const std::shared_ptr<core::ExecutionDispatchToken> &dispatch) noexcept override;
    std::variant<engine_elements::ConfirmBinding, core::ErrorDTO> BindConfirm(
        std::uint64_t run, std::span<const core::IoConfirmItemDTO> items) noexcept override;
    std::optional<engine_elements::MotionEndRead> MotionEnd(std::uint64_t operation_id) noexcept override;
    std::optional<core::ErrorDTO> CancelMotion(std::uint64_t operation_id, const core::RequestKey &submit_key,
                                               const link::RequestAttribution *attribution) noexcept override;
    bool StopForLateFailure(std::uint64_t operation_id, const core::RequestKey &submit_key) noexcept override;
    std::stop_token WriteStop(const std::string &device) noexcept override;
    /// The Kernel Stop of one operation at `state`'s revision.
    std::optional<core::ErrorDTO> StopMotion(const core::OperationStateDTO &state, const std::string &request_key,
                                             std::string_view reason_text,
                                             const link::RequestAttribution *attribution);
    std::optional<engine_elements::ServoGraspCheck> GraspCheckOf(
        const link::SubmitCommand &submit) noexcept override;
    bool ReadServoGrasp(const engine_elements::ServoGraspCheck &check) noexcept override;
    std::variant<std::optional<core::Pose3DTO>, core::ErrorDTO> StopTcpPose(
        const core::ParticipantFinalStateDTO &final_state, std::string_view component_id) noexcept override;
    std::optional<engine_elements::StopEndRead> StopEnd(std::uint64_t event_id) noexcept override;
    std::optional<engine_elements::ControlEndRead> ControlEnd(
        std::uint64_t operation_id, const core::RequestKey &request_key,
        std::uint64_t revision_after_acceptance) noexcept override;
    std::variant<flatbuffers::Offset<link::PlanningJob>, core::ErrorDTO> PlanJob(
        link::Command type, const void *body, flatbuffers::FlatBufferBuilder &builder,
        const JobAccepted &accepted, std::stop_token stop) noexcept override;
    std::variant<engine_elements::OpenRunRead, core::ErrorDTO> OpenRun(
        std::uint64_t program_run_id, const link::OpenRunMembers &members,
        engine_routing::RunCapacities &capacities) noexcept override;
    std::optional<core::ErrorDTO> CloseRunGate() noexcept override;
    void RunAnswered(std::uint64_t program_run_id) noexcept override;
    /// OD-429: the run's `open_run` answer was sent (its F3 may be pushed).
    [[nodiscard]] bool RunFactsOpen(std::uint64_t program_run_id);
    std::optional<core::ErrorDTO> RetireRunOperations(std::uint64_t program_run_id,
                                                      std::stop_token stop) noexcept override;
    std::optional<core::ErrorDTO> ReleaseManualOperations(const core::PublicRequestContextDTO &context,
                                                          std::stop_token stop) noexcept override;
    std::variant<std::uint64_t, core::ErrorDTO> RegisterRuleWatch(std::uint64_t program_run_id,
                                                                 std::string_view rule_id,
                                                                 core::IoGlobalRuleState expected, bool not_equal,
                                                                 bool edge) noexcept override;
    void ReleaseRuleWatch(std::uint64_t watch_id) noexcept override;
    void ReleaseRunRuleWatches(std::uint64_t program_run_id) noexcept override;
    engine_facts::WatchRead RuleWatchReader(std::uint64_t watch_id) override;
    engine_facts::WatchRead IoWatchReader(const link::IoWatchRegistration &registration) override;
    engine_facts::ReadyProbe ValueSourceProbe(std::uint64_t program_run_id,
                                              const link::PublishProgramBbkeysCommand &frame) override;
    std::variant<engine_elements::PneumaticPlan, core::ErrorDTO> ResolvePneumatic(
        std::uint64_t program_run_id, const link::GripperCommandMembers &members) noexcept override;
    std::optional<core::ErrorDTO> AdmitValves(const engine_elements::PneumaticPlan &plan) noexcept override;
    bool NodeHeld(std::uint64_t program_run_id, const engine_elements::NodeKey &node) noexcept override;
    std::shared_ptr<IDataExchange> ExchangeDevice(std::uint64_t run, std::string_view component) override;
    engine_elements::ValveWriteResult WriteValve(
        std::uint64_t program_run_id, const engine_elements::NodeKey &node,
        const engine_elements::PneumaticValve &valve, const std::stop_token &stop) noexcept override;
    std::variant<bool, core::ErrorDTO> AwaitInput(std::uint64_t program_run_id, const engine_elements::NodeKey &node,
                                                  const engine_elements::PneumaticInput &input,
                                                  std::optional<std::chrono::steady_clock::time_point> deadline,
                                                  std::stop_token cancel) noexcept override;
    std::variant<bool, core::ErrorDTO> ReadInput(std::uint64_t program_run_id, const engine_elements::NodeKey &node,
                                                 const engine_elements::PneumaticInput &input) noexcept override;
    std::variant<engine_elements::LogicalPositionEnd, core::ErrorDTO> RecordLogicalPosition(
        const link::SubmitCommand &logical_operation, std::stop_token cancel) noexcept override;
    bool Dwell(std::chrono::nanoseconds dwell, std::stop_token cancel) noexcept override;
    std::variant<engine_elements::SimulationEnd, core::ErrorDTO> Simulate(link::L1Request row, const void *body,
                                                                          std::stop_token cancel) noexcept override;
    engine_elements::PerceptionAccess Perception(
        const std::string &component_id, bool at_once) noexcept override;
    engine_elements::PerceptionScene &PerceptionSceneOwner() noexcept override { return scene_owner_; }
    void ClosePerceptionRun(bool scene_reloaded) noexcept override;

   private:
    /// What `open_run` registered: the verified Binding (the pneumatic
    /// route), the captured table (its node indices), the run's claim
    /// generation and Binding id (its watches).
    struct RunCapture {
      std::shared_ptr<const core::ProgramBindingDTO> binding;
      std::shared_ptr<const core::ProgramExecutionTableDTO> table;
      std::uint64_t claim_generation{};
      std::string program_binding_id;
      std::shared_ptr<const engine_elements::ExchangeDevices> devices;
      /// The declared lag of every output of the cell.
      std::shared_ptr<const std::map<core::IoSignalId, double>> output_lags;
    };
    /// Its own mutex: map work only, nothing called under it.
    [[nodiscard]] std::optional<RunCapture> FindRun(std::uint64_t run);
    /// What the grasp decisions read of a gripper target's descriptor (the
    /// retained artifact, a schema `Value` in today's `targets` reply,
    /// production_ports.py:1713-1795): its `grasp_confirmation` policy is
    /// `required`, its `actuation_kind` is `pneumatic`, and the master
    /// positions of its `open` and `closed` named presets.
    struct GripperPolicy {
      bool grasp_required{};
      bool pneumatic{};
      std::optional<double> open_position;
      std::optional<double> closed_position;
    };
    /// The gripper target's descriptor in today's `targets` reply (a line
    /// or pool worker: may wait for the composition's shared lock); nullopt
    /// without one.
    [[nodiscard]] std::optional<GripperPolicy> GripperDescriptor(std::string_view component,
                                                                 std::string_view target);
    /// The descriptor's grasp policy is `required`.
    [[nodiscard]] bool GraspRequired(std::string_view component, std::string_view target);
    /// Waits for the Kernel's next change (or `cancel`); no lock held.
    void WaitForChange(core::WakeGeneration &seen, std::stop_token cancel);
    void WaitForChange(core::WakeGeneration &seen, std::chrono::steady_clock::time_point deadline,
                       std::stop_token cancel);
    /// The perception elements' scene side: the observed-set commit on
    /// the Manager (`scene_commit`, spec 210 §3.9.3) and its scene read.
    class PerceptionSceneOwnerPort final : public engine_elements::PerceptionScene {
     public:
      explicit PerceptionSceneOwnerPort(ExecutionCommandSurface &surface) : surface_(surface) {}
      std::variant<std::uint64_t, core::ErrorDTO> HighestObservation(
          const std::string &component_id) noexcept override;
      std::variant<engine_elements::ObservedSetCommitted, core::ErrorDTO> ReplaceObservedSet(
          const engine_elements::ObservedSetCommit &commit) noexcept override;

     private:
      ExecutionCommandSurface &surface_;
    };
    ExecutionCommandSurface &surface_;
    PerceptionSceneOwnerPort scene_owner_{surface_};
    std::mutex runs_mutex_;
    std::map<std::uint64_t, RunCapture> run_captures_;
    std::set<std::uint64_t> answered_runs_;
  };
  EngineHostPort engine_host_{*this};

  /// The element tables (S1.7): the router's handlers. Declared before
  /// `engine_router_`, so the router's workers are joined first.
  engine_elements::EngineElements engine_elements_;

  /// Routing, lines and capacities of L1 (S1.5). Declared after
  /// `engine_link_`, so its workers are joined before the link goes.
  engine_routing::EngineRequestRouter engine_router_;

  /// OD-418 (1): the stable Kernel plans a motion after `accepted` on
  /// `engine_router_`'s planner pool. Installed with the surface and taken
  /// back before the router is destroyed (declared after it). One atomic
  /// store each way; no lock.
  struct KernelPlanningPoolInstallation final {
    KernelPlanningPoolInstallation(ExecutionCompositionAccess &access,
                                   const engine_routing::EngineRequestRouter &router)
        : access(access) {
      if (auto *kernel = access.addressed_kernel.load(std::memory_order_acquire))
        kernel->SetPlanningPool(router.PlanningPool());
    }
    ~KernelPlanningPoolInstallation() {
      if (auto *kernel = access.addressed_kernel.load(std::memory_order_acquire))
        kernel->SetPlanningPool(nullptr);
    }
    KernelPlanningPoolInstallation(const KernelPlanningPoolInstallation &) = delete;
    KernelPlanningPoolInstallation &operator=(const KernelPlanningPoolInstallation &) = delete;
    ExecutionCompositionAccess &access;
  };
  KernelPlanningPoolInstallation kernel_planning_pool_{composition_access_, engine_router_};

  /// OD-422 (2): every confirmed Active TCP change is pushed as F7, in
  /// commit order (the link keeps the latest per robot). Installed into the stable Kernel
  /// with the surface, taken back before `engine_facts_` goes.
  struct KernelActiveTcpObserverInstallation final {
    KernelActiveTcpObserverInstallation(ExecutionCompositionAccess &access,
                                        engine_facts::EngineFactPublisher &facts);
    ~KernelActiveTcpObserverInstallation();
    KernelActiveTcpObserverInstallation(const KernelActiveTcpObserverInstallation &) = delete;
    KernelActiveTcpObserverInstallation &operator=(const KernelActiveTcpObserverInstallation &) =
        delete;
    ExecutionCompositionAccess &access;
  };
  KernelActiveTcpObserverInstallation kernel_active_tcp_observer_{composition_access_,
                                                                  engine_facts_};

  /// OD-422 (1): every gripper status change is pushed as F18, in order (the
  /// link keeps the latest with its edges, 145 A). Installed as the gripper backends' one observer with
  /// the surface, taken back before `engine_facts_` goes.
  struct GripperStatusObserverInstallation final {
    explicit GripperStatusObserverInstallation(engine_facts::EngineFactPublisher &facts);
    ~GripperStatusObserverInstallation();
    GripperStatusObserverInstallation(const GripperStatusObserverInstallation &) = delete;
    GripperStatusObserverInstallation &operator=(const GripperStatusObserverInstallation &) =
        delete;
  };
  GripperStatusObserverInstallation gripper_status_observer_{engine_facts_};
};
} // namespace manyforge::roboplan_backend::host_detail
