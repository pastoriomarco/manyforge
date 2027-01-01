#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <manyforge_core/cache/trajectory_cache.hpp>
#include <manyforge_core/collision/collision_resource_manager.hpp>
#include <manyforge_core/collision/collision_validation_coordinator.hpp>
#include <manyforge_core/collision/i_collision_query_engine.hpp>
#include <manyforge_core/collision/i_collision_world_snapshot_publisher.hpp>
#include <manyforge_core/collision/parallel_collision_validation_worker_pool.hpp>
#include <manyforge_core/execution_collision_support.hpp>
#include <manyforge_core/execution_correlation_tracker.hpp>
#include <manyforge_core/execution_recovery_support.hpp>
#include <manyforge_core/execution_snapshot_publisher.hpp>
#include <manyforge_core/execution_worker_signals.hpp>
#include <manyforge_core/kernel_event_publisher.hpp>
#include <manyforge_core/kernel_flight_recorder.hpp>
#include <manyforge_core/resource_slot_table.hpp>
#include <manyforge_core/ports/icollision_trajectory_projector.hpp>
#include <manyforge_core/ports/iexecution_backend.hpp>
#include <manyforge_core/ports/imotion_preview.hpp>
#include <manyforge_core/ports/iobserved_robot_state_provider.hpp>
#include <manyforge_core/ports/iplanner_backend.hpp>
#include <manyforge_core/ports/iplanning_scene_synchronizer.hpp>
#include <manyforge_core/ports/ireference_pose_resolver.hpp>
#include <manyforge_core/ports/iresolved_participant_execution_engine.hpp>
#include <manyforge_core/ports/iresolved_prepared_participant_execution_engine.hpp>
#include <manyforge_core/ports/irobot_kinematics.hpp>
#include <manyforge_core/ports/itrajectory_validator.hpp>
#include <manyforge_core/runtime_collision_lookahead_session.hpp>
#include <manyforge_core/runtime_collision_monitor.hpp>
#include <manyforge_core/runtime_collision_query_session.hpp>
#include <manyforge_core/state_machine.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/time/ischeduler.hpp>
#include <manyforge_core/types/collision.hpp>
#include <manyforge_core/types/configuration_fence.hpp>
#include <manyforge_core/types/execute_request.hpp>
#include <manyforge_core/types/execution_result.hpp>
#include <manyforge_core/types/kernel_event.hpp>
#include <manyforge_core/types/metrics.hpp>
#include <manyforge_core/types/motion_interrupt.hpp>
#include <manyforge_core/types/motion_preview.hpp>
#include <manyforge_core/types/recovery.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::core {

inline constexpr std::string_view kExecutionKernelValidationRevision =
    "manyforge.core.trajectory-validation.v1";

/// A move that starts within the clearance of an obstacle may not come
/// closer to it than its start clearance less this tolerance, which covers
/// the planner model and the start-state match tolerance.
inline constexpr double kClearanceStartReleaseToleranceM = 0.0005;

struct ExecutionKernelConfig {
  Duration collision_monitor_period_ns = 50'000'000;  // 50 ms / 20 Hz

  // Names this robot in typed log lines (the component id); nothing else.
  std::string log_label;

  // Takes the reports of late current-state checks (`log_label`, the check
  // period, the report) on the Monitoring lane, or directly while the engine
  // is taken down; memory only, it never waits. Without it the first late
  // check of each monitoring run is one log line.
  std::function<void(const std::string&, Duration, const RuntimeCollisionMonitorLateEpisode&)>
      late_collision_checks;

  // Lower-priority, bounded future-trajectory collision checking. This never
  // replaces or borrows from the reserved current-state monitor above.
  Duration runtime_collision_lookahead_cycle_budget_ns = 200'000'000;
  Duration runtime_collision_lookahead_horizon_ns = 2'000'000'000;  // 2 s
  std::size_t runtime_collision_lookahead_max_samples = 32;
  int runtime_collision_lookahead_workers = 2;
  bool runtime_collision_lookahead_workers_declared = false;
  int runtime_collision_lookahead_min_waypoints_for_parallel = 8;
  Duration runtime_collision_lookahead_query_budget_ns = 75'000'000;

  // Recovery readiness policy. Measured-observation enforcement is
  // fail-closed until the dedicated observed-state publication is wired:
  // observation-dependent recovery remains waiting rather than substituting
  // lifecycle state. The dwell/sample values are conservative placeholders.
  bool recovery_require_measured_observation = true;
  std::int64_t recovery_ready_dwell_ns = 200'000'000;  // 200 ms
  std::uint32_t recovery_ready_min_samples = 2;
  std::string recovery_observed_joint_order_token;
  double recovery_at_rest_velocity_threshold_rad_s = 0.01;
  Duration recovery_observation_poll_period_ns = 20'000'000;  // 20 ms

  // Hard per-tick budget for the observed runtime collision query after the
  // live collision-world snapshot has been acquired. This is intentionally
  // separate from the monitor cadence: the industrial performance target is
  // p95 <= 50% of `collision_monitor_period_ns`, but the fail-closed timeout
  // must allow contact-rich distance queries to complete within the full
  // configured monitor period before preempting execution.
  Duration runtime_collision_immediate_query_budget_ns = 50'000'000;  // 50 ms

  // Pre-dispatch trajectory collision validation may perform cold
  // collision-world snapshot synchronization before any robot motion is
  // dispatched. Keep this separate from the runtime monitor budget: the
  // runtime monitor runs while motion may be active, while pre-dispatch
  // validation is allowed a larger bounded proof window.
  Duration validation_collision_query_timeout_ns = 250'000'000;  // 250 ms

  // Wall-clock budget for one authoritative pre-dispatch collision validation
  // attempt, including worker scheduling and all per-waypoint engine queries.
  // This is deliberately distinct from `validation_collision_query_timeout_ns`:
  // that field is a per-query budget handed to engines, while this field is
  // the caller liveness bound that lets stop/reset/intervention avoid waiting
  // forever on a wedged validation worker. Must be > 0.
  Duration validation_collision_wall_timeout_ns = 5'000'000'000;  // 5 s

  // When true, a collision-validation rejection re-runs the failing waypoint
  // through the dedicated non-authoritative diagnostic comparator and appends
  // `collision_diagnostic_compare_*` engine-parity keys to the error details.
  // Default OFF: the duplicate check costs a full collision query on every
  // rejection and the parity evidence belongs to qualification runs, not
  // production rejections.
  bool enable_collision_diagnostic_compare = false;

  // Per-call budget (seconds) for single-shot IK resolution
  // (`IPlannerBackend::solve_ik`), used by the RoboPlan/ros2_control factories
  // to size the dedicated single-shot SimpleIk solver. This is deliberately
  // tighter than the planning-IK budget so interactive solve_ik calls fail
  // fast rather than stalling the caller; deployments needing more restart
  // headroom on hard targets can raise it. Must be > 0.
  double single_shot_ik_timeout_s = 0.05;

  // Authoritative collision validation worker-pool sizing. The concrete
  // engines are injected through core-owned ports; this knob only selects how
  // many injected workers the kernel asks the pool to use. Four workers is the
  // production default pending target qualification. A deployment declaration
  // is authoritative and validated in [1, 64]. The environment override is a
  // development/CI input only and is considered solely when no deployment
  // value was declared.
  int validation_collision_workers = 4;
  bool validation_collision_workers_declared = false;

  // The cell's collision rules (the Deployment's `collision_rules`) for
  // validation and planning. Row 0 has no selections: its clearance (coal
  // security margin, in [0, kMaxCollisionClearanceM] m, default 1 mm, 0
  // disables it) holds every robot x environment pair; the other rows give
  // their value to their pairs. Static-static pairs and an attachment's grip
  // pairs are outside the rules, and self pairs keep 0 unless a row names
  // them. A motion's own `collision_rules` replace the values of its pairs
  // for that move. The runtime monitor and lookahead keep clearance 0.
  std::vector<CollisionRule> collision_rules{CollisionRule{
      std::string(kEverythingCollisionRuleId), {}, {},
      CollisionClearanceRule{kDefaultCollisionClearanceM}}};

  // Whether a fresh plan without contact or release rules gets the
  // pre-dispatch waypoint check (ManyForge's collision engine on every timed
  // waypoint) like a cached trajectory or a move with such rules; a failing
  // plan is replanned within the authoritative-validation attempts. Off: the
  // planner's own checks stand for it (Deployment
  // `collision_check_fresh_plans`).
  bool collision_check_fresh_plans = kDefaultCollisionCheckFreshPlans;
  int validation_collision_min_waypoints_for_parallel = 8;

  // Deployment-configured RRT planning budget ceiling. Per-request
  // `planning_timeout_s` can lower this budget; deployments that need longer
  // planning windows must raise this value explicitly so the authority surface
  // is visible in the deployment artifact.
  double planner_max_planning_time_s = 5.0;

  // Optional deployment-side planner RNG seed. This is a reproducibility
  // input for stochastic candidate producers, not part of portable program
  // intent and not a safety authority. Backends that can honor it must reset
  // their per-request RNG from this value; unsupported backends must reject a
  // declared seed rather than silently ignoring it.
  std::optional<std::uint32_t> planner_rng_seed;

  // Additional planning attempts allowed when the authoritative
  // manyforge_collision validator rejects a freshly planned candidate for a
  // blocking collision. RRT planning is probabilistic and its internal
  // validity checker is not yet the same object as the final validation
  // authority, so the kernel treats an authoritative rejection as "candidate
  // invalid" and asks the planner for another candidate before failing
  // closed. Zero preserves single-shot behavior.
  int authoritative_validation_collision_replan_attempts = 2;

  // Optional deployment-baseline collision policy. Factories synthesize the
  // historical `default_free_space` policy only when this is absent.
  std::optional<CollisionPolicySnapshot> baseline_collision_policy_snapshot;

  // Runtime collision monitoring must run against live observed robot state,
  // not authored/observed-state provider sample. A backend snapshot older than this
  // budget causes a runtime collision fault with a freshness reason before
  // the collision engine is queried. Zero disables the age check for
  // deterministic tests only; production deployments must keep this positive.
  Duration runtime_observed_state_max_age_ns = 100'000'000;  // 100 ms

  /// Exact implementation revision of the Kernel-owned validation pipeline
  /// recorded in every prepared motion participant. A changed pipeline
  /// contract rotates this value; operation callers never supply it.
  ValidationRevision validation_revision{std::string(kExecutionKernelValidationRevision)};
};

enum class RuntimeCollisionMonitorRelease {
  kTerminalQuiesced,
  kResetOrTeardown,
  kFailClosedTerminal,
  kWorkerRetirement,
};

/// One spring pair's current compression for the live view (OD-358). The a
/// side is a component's link or a carried scene object.
struct SpringCompressionDTO {
  enum class SideKind { kComponentLink, kSceneObject };
  std::string rule_id;
  SideKind a_kind = SideKind::kComponentLink;
  /// kComponentLink: the component and the compiled link of its body.
  std::string a_component_id;
  std::string a_link;
  /// kSceneObject: the carried object.
  std::string a_scene_resource_id;
  double depth_m = 0.0;
  /// Unit vector (world frame) that moves side a out of side b.
  std::array<double, 3> push_direction{};
};

/// The live view's rows of one spring-compression snapshot (OD-358): one per
/// compressed spring pair, its side-a body. A grouped spring in contact
/// (OD-371) gives every side-a body of its rule, touching or not, its deepest
/// pair's depth and direction. NRT.
[[nodiscard]] std::vector<SpringCompressionDTO> spring_compression_rows(
    const RuntimeSpringCompressionSnapshot& snapshot);

struct RuntimeCollisionProtectionSnapshot {
  bool active = false;
  std::uint64_t generation = 0;
  std::uint64_t execution_id = 0;
  ExecutionState state_at_acquire = ExecutionState::kIdle;
  std::string reason;
};

/// Focused, non-owning kernel dependencies for planning admission and
/// validation. Each reference has one authority; no member is a combined
/// scene/state/planner facade. Owners must outlive ExecutionKernel.
// Required port owners are nonnull; optional diagnostic/synchronizer may be absent.
struct ExecutionKernelPorts {
  std::shared_ptr<IObservedRobotStateProvider> observed_state;
  std::shared_ptr<IRobotKinematics> kinematics;
  std::shared_ptr<IReferencePoseResolver> reference_resolver;
  std::shared_ptr<ITrajectoryValidator> trajectory_validator;
  std::shared_ptr<ICollisionTrajectoryProjector> collision_projector;
  std::shared_ptr<const ICollisionDiagnosticComparator> collision_diagnostic_comparator{};
  std::shared_ptr<IPlanningSceneSynchronizer> planning_scene_synchronizer{};
  /// OD-217: the robot's own collision-check thread (its RuntimeSafety lane
  /// runs only this engine's per-period check). The engine owns it, so the
  /// thread ends with the engine. Empty: the engine's scheduler runs the
  /// checks (fixtures).
  std::shared_ptr<IScheduler> runtime_collision_check_scheduler{};
  /// The cell's observed-state sources: the other components (other robots,
  /// grippers) are placed where they are observed in this robot's collision
  /// validation, runtime collision checks and look-ahead. Empty: a cell whose
  /// only model coordinates are this robot's (and fixtures).
  std::shared_ptr<const CellModelStateHandle> cell_model_state{};
};

/// Per-participant motion execution: planning, validation, preview,
/// collision look-ahead, prepared-command lifetime, execution realization and
/// participant evidence. It keeps working phases only and reports facts about
/// how each execution ended (`ExecutionStatus::fact`, kParticipantSettled);
/// the addressed Kernel owns operation identity, outcomes and Stop.
///
/// All operations are ROS-free.
class ExecutionKernel : public IResolvedParticipantExecutionEngine,
                        public IResolvedPreparedParticipantExecutionEngine,
                        public IMotionPreview {
 public:
  // Planner, backend, clock and cache owners are nonnull construction preconditions.
  ExecutionKernel(std::shared_ptr<IPlannerBackend> planner, ExecutionKernelPorts ports,
                  std::shared_ptr<IExecutionBackend> execution_backend, std::shared_ptr<IClock> clock,
                  IScheduler& scheduler, std::shared_ptr<TrajectoryCache> cache,
                  ExecutionKernelConfig config = {});

  ~ExecutionKernel() override;

  // Host teardown driver only: call before scheduler close/discard.
  // Admission wait observes deadline; internal cooperative joins use the host watchdog.
  [[nodiscard]] Result<void> detach(std::chrono::steady_clock::time_point deadline);

  AddressedParticipantStopFenceResult fence_addressed_participant_stop(
      std::uint64_t execution_id) noexcept override;
  void complete_addressed_participant_stop_fence(std::uint64_t execution_id,
                                                 std::uint8_t closed_gates) noexcept override;

  Result<AddressedParticipantStopSettlementDTO> settle_addressed_participant_stop(
      const AddressedParticipantStopSettlementRequestDTO& request) override;

  Result<std::uint64_t> PrepareMotion(ResolvedPreparedMotionExecutionRequestDTO request) override;
  bool SupportsScheduledReplacement() const noexcept override {
    return execution_backend_.SupportsScheduledReplacement();
  }
  Result<void> PrepareSpeculativeMotion(
      std::uint64_t prepare_request_id, ExecuteRequestDTO request,
      std::optional<std::uint64_t> predecessor_execution_id,
      std::optional<SceneRevision> scene_revision, std::stop_token stop = {},
      double blend_zone_m = 0.0, bool blend_recheck_goal = false) override;
  PreparedJoinResult JoinedPathStatus(std::uint64_t prepare_request_id) const noexcept override;
  void DiscardSpeculativeMotion(
      std::optional<std::uint64_t> prepare_request_id = std::nullopt) noexcept override;
  Result<ResolvedPreparedMotionExecutionSnapshotDTO> ObservePreparedMotion(
      std::uint64_t execution_id) const override;
  Result<void> DispatchPreparedMotion(std::uint64_t execution_id,
                                      const ContentDigest& prepared_contract_digest) override;
  Result<void> CancelPreparedMotion(std::uint64_t execution_id) override;
  Result<bool> RetireCancelledPreparedMotion(std::uint64_t candidate_id) override;
  Result<bool> RetireRebuiltUnknownPreparedMotion(std::uint64_t source_id,
                                                   std::uint64_t candidate_id) override;
  Result<PreparedMotionReplacementSourceDTO> CaptureMotionReplacementSource(
      std::uint64_t execution_id) const override;
  bool AwaitMotionReplacementSource(std::uint64_t execution_id) override;
  Result<bool> ProvePreparedMotionReplacement(
      std::uint64_t candidate_id, const PreparedMotionReplacementSourceDTO& source) override;
  bool CloseMotionReplacementHazard(
      const PreparedMotionReplacementSourceDTO& source) noexcept override;
  void ApplyPreparedMotionReplacement(std::uint64_t candidate_id) override;
  Result<bool> PrepareColdMotionAfterStop(std::uint64_t candidate_id,
                                          const ParticipantStopOutcomeDTO& incumbent) override;

  Result<std::uint64_t> PrepareCapabilityCommand(
      ResolvedPreparedCapabilityCommandExecutionRequestDTO request) override;
  Result<ResolvedPreparedCapabilityCommandSnapshotDTO> ObservePreparedCapabilityCommand(
      std::uint64_t preparation_id) const override;
  Result<GripperCommandResultDTO> DispatchPreparedCapabilityCommand(
      std::uint64_t preparation_id, const ContentDigest& prepared_contract_digest,
      const ControllerGoalId& controller_goal_id) override;
  Result<void> CancelPreparedCapabilityCommand(std::uint64_t preparation_id) override;

  /// Plan and authoritatively validate one already-resolved motion without
  /// dispatching, journaling, caching, publishing execution state, or
  /// mutating the retained scene. The caller supplies both the exact start
  /// state and retained projection so chained candidate legs cannot reread a
  /// newer mutable state or scene between phases.
  ///
  /// Preview is admitted only while this participant is Idle and is
  /// serialized by the ordinary lifecycle boundary. Cancellation requests
  /// the same planner and collision-validation cancellation paths used by
  /// execution.
  Result<RobotStateDTO> current_preview_state(std::int64_t now_ns) const override;

  Result<std::vector<Pose3DTO>> resolve_preview_reference_poses(
      ExecuteRequestDTO request, std::vector<ReferenceDTO> references,
      const CollisionWorldLeaseInventory& projection_inventory,
      const RobotStateDTO& start_state) override;

  Result<MotionPreviewResultDTO> preview_motion(ExecuteRequestDTO request,
                                                CollisionWorldLeaseInventory projection_inventory,
                                                RobotStateDTO start_state,
                                                std::uint32_t planning_attempt_index = 0U,
                                                std::stop_token stop_token = {},
                                                std::optional<MotionPathPreview>* path_preview = nullptr) override;

  /// Motion-free retirement after the addressed owner certified containment:
  /// retires the prepared membership and local bookkeeping; never resets the
  /// backend or commands motion, so positions are preserved.
  ResetResultDTO reset_after_certified_containment(
      std::uint64_t execution_id,
      std::optional<std::uint64_t> expected_epoch = std::nullopt) override;

  /// Gripper commands belong to the separate gripper participant; this motion
  /// participant reports them as not configured.
  GripperCommandResultDTO command_gripper(const GripperCommandRequestDTO& request) override;
  Result<void> validate_gripper_command(const GripperCommandRequestDTO& request) const override;
  GripperCommandStatusDTO get_gripper_status(const std::string& gripper_id) const override;
  Result<void> reset_gripper(const std::string& gripper_id, std::uint64_t expected_command_id,
                             std::uint64_t expected_generation) override;
  /// Motion-free retirement of a computed-completion fact; returns to Idle.
  ///
  /// Valid only when the current execution is exactly `execution_id` and its
  /// fact is computed completion. Other facts retire through Reset/recovery.
  AcknowledgeCompletedResultDTO acknowledge_completed(
      uint64_t execution_id, std::optional<std::uint64_t> expected_epoch = std::nullopt) override;

  /// The only kernel statement of
  /// recovery admissibility. Pure bounded read of the latest published
  /// assessment revision.
  KernelRecoveryAssessmentDTO get_recovery_assessment() const;
  /// Wake existing observation monitoring after the retained owner rebuilds.
  void NotifyOwnerRebuilt() noexcept;

  /// Single generation-bound recovery command. Holds the lifecycle
  /// admission boundary across the coherent re-check and interrupt
  /// disposition; rejections are side-effect-free and return the newest
  /// assessment. `reset_cycle` is deliberately not an action here.
  KernelRecoveryActionResultDTO apply_recovery_action(
      const KernelRecoveryActionRequestDTO& request);
  /// Joins the ended execution's worker and returns to Idle: no motion, no
  /// backend Reset. Decided again on the facts after the join.
  KernelCloseResultDTO close_execution(const KernelCloseRequestDTO& request) override;

  Result<ResolvedRuntimeScaleAcceptedDTO> set_runtime_scale(
      const ResolvedRuntimeScaleCommandDTO& command) override;
  void store_runtime_scale_setting(double scale, std::uint64_t sequence) override;
  Result<ResolvedRuntimeScaleStatusDTO> runtime_scale_status(
      const OperationNumber& operation_id, const ControlBindingId& control_binding_id) const override;
  [[nodiscard]] RuntimeScaleMechanismAvailability runtime_scale_availability()
      const noexcept override;

  /// Get current kernel status.
  ExecutionStatus get_status() const override;

  /// Get the latest observer-safe execution snapshot published by the kernel.
  ExecutionSnapshot get_execution_snapshot() const;

  /// Run a single collision monitoring tick.
  /// Called externally (e.g., by a scheduler) during Executing.
  Result<void> collision_check_tick();

  /// Install (or replace) the collision policy snapshot used by the
  /// authoritative CollisionValidationCoordinator path.
  ///
  /// The kernel takes ownership of the snapshot via copy; per-pass support-
  /// contact state lives in a coordinator instance constructed inside
  /// validate_trajectory(). Passing nullopt is allowed only for tests or
  /// bootstrap error paths; execution validation then fails closed because
  /// there is no authoritative collision policy.
  void set_collision_validation_policy_snapshot(std::optional<CollisionPolicySnapshot> snapshot);

  /// Replace the cell's collision rules (the Deployment's `collision_rules`,
  /// cell context): a retained component takes the new rules at Apply. A
  /// move already validated keeps its table. Throws std::invalid_argument
  /// when the rules are malformed, when row 0 is not the row without
  /// selections, or when a row selects one Scene object.
  void set_collision_rules(std::vector<CollisionRule> rules);

  /// Replace the fresh-plan pre-dispatch check setting (Deployment
  /// `collision_check_fresh_plans`, cell context): a retained component takes
  /// the new value at Apply; a move already validated keeps its evidence.
  void set_collision_check_fresh_plans(bool enabled) noexcept;

  /// Install role-owned collision resources. Production composition roots should
  /// use this once while constructing a private Kernel. Retained Kernel
  /// replacements require the exact held Apply-fence API below. The bootstrap
  /// publisher is borrowed and its composition owner must keep it alive until
  /// an owned replacement has completed (and through Kernel teardown if none
  /// is performed).
  /// The publisher is a nonnull, shared-owned construction precondition.
  void set_collision_resources(
      std::shared_ptr<ICollisionWorldSnapshotPublisher> publisher,
      std::shared_ptr<ICollisionQueryEngine> runtime_monitor_engine,
      std::vector<std::shared_ptr<ICollisionQueryEngine>> validation_engines,
      std::vector<std::shared_ptr<ICollisionQueryEngine>> runtime_lookahead_engines = {});

  /// Replace collision resources on a retained Kernel while its exact Apply
  /// fence is held. The call is accepted only at Idle with no active monitor
  /// or operation, and candidate validation completes before publication.
  /// Returned shared owners are the installed objects; generation identifies
  /// this exact Kernel-local publication for immediate readback comparison.
  [[nodiscard]] Result<CollisionPipelineResourceReadbackDTO>
  replace_collision_resources_under_apply_fence(
      const ConfigurationFenceId& apply_fence_id,
      const ConfigurationFenceScopeDTO& apply_fence_scope,
      const IResourceOperationAdmissionGate& admission_gate,
      CollisionPipelineResourceOwners candidate);

  /// The refusal the replacement above would give now (OD-370 (B)): Apply
  /// asks it of every kept owner before any effect. NRT.
  [[nodiscard]] std::optional<ErrorDTO> collision_resource_replacement_refusal();

  /// Return the currently installed exact owned resource set. Initial legacy
  /// bootstrap resources without a shared publisher owner cannot be returned
  /// through this API.
  [[nodiscard]] Result<CollisionPipelineResourceReadbackDTO>
  collision_resource_set_readback() const;

  /// Check whether a non-dispatch validation surface may run against the
  /// current collision resources. Preview callers use this before direct
  /// planner/context work so they defer loudly instead of borrowing a runtime
  /// monitor resource.
  std::optional<ErrorDTO> collision_validation_admission_error() const;

  /// Subscribe to kernel events.
  /// @param callback Called for each event. Must be thread-safe.
  /// @return Handle for unsubscribing.
  SubscriptionHandle subscribe_events(EventCallback callback) override;

  /// Unsubscribe from kernel events.
  void unsubscribe_events(SubscriptionHandle handle) override;

  /// Block until the current execution worker has finished (its fact is reported).
  /// Useful for tests and synchronous callers.
  /// @param timeout_ns Maximum time to wait (0 = wait forever).
  /// @return true if execution completed, false if timed out.
  bool wait_for_completion(int64_t timeout_ns = 0);

  /// Get current metrics snapshot.
  MetricsSnapshot get_metrics() const;

  /// OD-217: this robot's collision-check timing counters since the engine
  /// was built, for the diagnostics reply. Relaxed loads of the check
  /// monitor's own atomics only: no lock, no work for the check thread or
  /// the motion worker.
  [[nodiscard]] RuntimeCollisionMonitorTimingMetrics runtime_collision_check_timing()
      const noexcept;
  /// The configured check period (fixed at construction).
  [[nodiscard]] Duration runtime_collision_check_period_ns() const noexcept;
  /// OD-358: the spring pairs that overlapped at the last clear check of the
  /// current position, while a move's monitor runs, as
  /// `spring_compression_rows`; empty otherwise. NRT; presentation only.
  [[nodiscard]] std::vector<SpringCompressionDTO> spring_compressions() const;

 private:
  Result<bool> retire_prepared_motion_membership_for_recovery(std::uint64_t candidate_id,
                                                             std::uint64_t rebuilt_source_id);
  struct PreparedMotionSession;
  struct ActiveMotionExecution;
  [[nodiscard]] std::shared_ptr<PreparedMotionSession> failed_preparation_never_dispatched_locked();
  [[nodiscard]] bool failed_preparation_settled_locked();
  [[nodiscard]] std::optional<ErrorDTO>
  collision_resource_replacement_refusal_locked();
  /// Motion-free retirement of the prepared membership through the backend's
  /// RetirePreparedExecution; never moves the robot or resets the backend.
  [[nodiscard]] Result<void> retire_prepared_motion_membership(
      const PreparedMotionSession* preserve_pending = nullptr);
  /// Recovery classification input derived from the participant facts and
  /// the addressed Stop evidence. Recovery moves to the addressed Kernel next.
  [[nodiscard]] ExecutionState recovery_execution_state_locked(const ExecutionStatus& status) const;
  struct PlanningSuccess;
  struct ValidatedMotionPlan;
  struct ExecuteWorkerPlanPhaseResult;
  struct ExecuteWorkerValidationPhaseResult;

  /// `latched_scene` is the before-planning scene latch's revision, taken by
  /// the caller with no lock held (OD-420 (A)); planning uses it.
  Result<std::uint64_t> execute_impl(const ExecuteRequestDTO& request,
                                     std::shared_ptr<PreparedMotionSession> prepared_session,
                                     std::optional<ProjectionRevisionDTO> latched_scene);
  Result<std::uint64_t> prepare_motion_replacement(std::shared_ptr<PreparedMotionSession> session);
  Result<std::uint64_t> prepare_spring_motion_attachment(
      ResolvedPreparedMotionExecutionRequestDTO request);
  Result<void> launch_motion_replacement_preparation(
      const std::shared_ptr<PreparedMotionSession>& session);
  void compute_motion_replacement(std::stop_token stop_token,
                                  std::shared_ptr<PreparedMotionSession> session);
  Result<void> compute_spring_motion_replacement(
      std::stop_token stop_token, const std::shared_ptr<PreparedMotionSession>& session);
  Result<void> qualify_spring_motion_replacement(
      ResolvedPreparedMotionExecutionRequestDTO& candidate, const PreparedMotionSession& source);
  bool service_motion_replacement(std::stop_token stop_token, ActiveMotionExecution& current);
  Result<void> check_motion_replacement_scene(const PreparedMotionSession& session) const;
  /// OD-671: B's authored goal resolved again in the latest Scene from A's
  /// end; true when it moved or no longer resolves.
  [[nodiscard]] bool blend_goal_moved(PreparedMotionSession& session);

  Result<PlanRequestDTO> make_plan_request(const ExecuteRequestDTO& request,
                                           const CollisionWorldLeaseInventory& projection_inventory,
                                           std::uint32_t planning_attempt_index,
                                           const RobotStateDTO* start_state_override = nullptr,
                                           const MovingReplacementInputDTO* replacement = nullptr);
  Result<PlanningSuccess> plan_trajectory_with_evidence(
      const ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& projection_inventory,
      std::stop_token planner_stop, std::uint32_t planning_attempt_index = 0, const RobotStateDTO* start_state_override = nullptr,
      const MovingReplacementInputDTO* replacement = nullptr,
      std::optional<std::int64_t> suffix_planning_deadline_ns = std::nullopt,
      std::unique_ptr<PlanningSuccess>* failed_evidence = nullptr);
  Result<PlanningSuccess> plan_motion_continuation(
      ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& projection_inventory,
      const detail::MotionResumeIntent& continuation, std::stop_token planner_stop);
  Result<std::size_t> discover_dynamic_carried_start_contacts(
      CollisionWorldLeaseInventory& projection_inventory, const RobotStateDTO& observed_start,
      std::uint64_t execution_id);
  /// Install the clearance margins of the move's resolved rule table into the
  /// inventory, after the start-in-margin release.
  void install_collision_clearance(std::shared_ptr<const CollisionClearanceMargins> margins,
                                   CollisionWorldLeaseInventory& projection_inventory,
                                   const RobotStateDTO& observed_start,
                                   std::uint64_t execution_id);
  [[nodiscard]] std::shared_ptr<const std::vector<CollisionRule>> cell_collision_rules() const;

  /// Move-only ownership of one retained scene/projection revision. Destruction
  /// releases the publisher lookup entry on every success, rejection,
  /// cancellation, exception, and worker-start race; immutable snapshot handles
  /// already copied out of the inventory remain valid by contract.
  class RetainedSceneSnapshotLease {
   public:
    RetainedSceneSnapshotLease() = default;
    RetainedSceneSnapshotLease(ICollisionWorldSnapshotPublisher& publisher,
                               CollisionWorldLeaseInventory inventory);
    ~RetainedSceneSnapshotLease();
    RetainedSceneSnapshotLease(const RetainedSceneSnapshotLease&) = delete;
    RetainedSceneSnapshotLease& operator=(const RetainedSceneSnapshotLease&) = delete;
    RetainedSceneSnapshotLease(RetainedSceneSnapshotLease&& other) noexcept;
    RetainedSceneSnapshotLease& operator=(RetainedSceneSnapshotLease&& other) noexcept;

    [[nodiscard]] const CollisionWorldLeaseInventory& inventory() const { return inventory_; }
    [[nodiscard]] CollisionWorldLeaseInventory& mutable_inventory() { return inventory_; }
    [[nodiscard]] ProjectionLeaseBindingDTO binding() const;
    void capture_cell_rules(std::shared_ptr<const std::vector<CollisionRule>> rules) {
      cell_rules_ = std::move(rules);
    }
    [[nodiscard]] const std::shared_ptr<const std::vector<CollisionRule>>& cell_rules() const {
      return cell_rules_;
    }

   private:
    void release() noexcept;
    ICollisionWorldSnapshotPublisher* publisher_ = nullptr;
    CollisionWorldLeaseInventory inventory_;
    std::shared_ptr<const std::vector<CollisionRule>> cell_rules_;
  };

  struct CollisionValidationSuccess {
    CollisionWorldRevision collision_world_revision;
    CollisionPolicyRevision collision_policy_revision;
    ValidationResultDTO noncollision_result;
    CollisionDecision collision_decision;
    TrajectoryDTO collision_trajectory;
    ParallelValidationTelemetry telemetry;
    std::size_t dynamically_discovered_start_contact_count = 0;
    // True when planning's collision check stands for this trajectory and no
    // pre-dispatch collision pass ran.
    bool collision_checked_by_planning = false;
  };

  Result<CollisionValidationSuccess> validate_trajectory(
      const TrajectoryDTO& trajectory, const ExecuteRequestDTO& request,
      CollisionWorldLeaseInventory& scene_snapshot_lease_inventory,
      const RobotStateDTO* start_state_override = nullptr, std::stop_token external_stop_token = {},
      bool* conclusive_collision_failure = nullptr,
      std::shared_ptr<CollisionCancellationToken> validation_cancellation = {},
      const MovingReplacementInputDTO* replacement = nullptr,
      bool collision_checked_by_planning = false,
      std::optional<MotionPathPreview>* path_preview = nullptr,
      bool diagnostic_preview = false,
      std::optional<std::int64_t> diagnostic_deadline_ns = std::nullopt,
      std::optional<RetainedTrajectoryPrefixValidationOptionsDTO> blend_prefix = std::nullopt);

  /// The trajectory on the collision model's coordinates, with every other
  /// component of the cell at its observed position at this moment. Refused
  /// with that component's stream condition when its state is stale or absent.
  Result<TrajectoryDTO> expand_for_collision_in_cell(
      const TrajectoryDTO& trajectory, const RobotStateDTO& start_state,
      const std::optional<PreviewToolPosition>& tool,
      std::shared_ptr<const CellModelStateSources>* checked_sources = nullptr);
  [[nodiscard]] std::shared_ptr<const CellModelStateSources> cell_model_state_sources() const;

  /// Shared computation only. The caller owns planner serialization, the
  /// deadline/cancellation registration, projection lifetime and admission.
  /// Explicit validation ownership never replaces an incumbent's token.
  Result<ValidatedMotionPlan> compute_validated_motion_plan(
      const ExecuteRequestDTO& request, CollisionWorldLeaseInventory& projection_inventory,
      const RobotStateDTO& start_state, std::uint32_t planning_attempt_index,
      std::int64_t planning_start_ns, std::optional<std::int64_t> planning_timeout_ns,
      std::stop_token stop_token, std::stop_token planner_stop,
      std::shared_ptr<CollisionCancellationToken> validation_cancellation = {},
      const MovingReplacementInputDTO* replacement = nullptr,
      std::optional<std::int64_t> suffix_planning_deadline_ns = std::nullopt,
      std::optional<MotionPathPreview>* path_preview = nullptr);

  /// Async execution worker function.
  void async_execute_worker(std::stop_token st, ExecuteRequestDTO request, uint64_t exec_id,
                            std::optional<TrajectoryDTO> cached_trajectory,
                            std::uint32_t cached_planning_attempt_index,
                            RetainedSceneSnapshotLease retained_scene,
                            std::shared_ptr<PreparedMotionSession> prepared_session = {});

  /// Build immutable authority/evidence only; no backend Prepare, session,
  /// lifecycle, snapshot or monitoring mutation belongs in this computation.
  static Result<std::shared_ptr<const PreparedOperationParticipantDTO>>
  assemble_prepared_motion_participant(
      const ResolvedPreparedMotionExecutionRequestDTO& authority,
      const ExecuteRequestDTO& request, const TrajectoryDTO& trajectory,
      const PlanRequestDTO& plan_request, const PlanResultDTO& planning_result,
      const PreparedMotionValidationEvidenceDTO& validation_evidence,
      std::optional<double> blend_cut_s = {}, std::optional<double> prefix_tcp_limit = {},
      std::optional<double> blend_rejoin_s = {});

  /// The motion's own TCP path on `trajectory`, for its output triggers.
  Result<ExecutionTriggerPath> measure_trigger_path(
      const ExecuteRequestDTO& request, const TrajectoryDTO& trajectory,
      const std::optional<MovingReplacementInputDTO>& moving,
      const PreparedMotionSession& session) const;

  Result<std::shared_ptr<const PreparedOperationParticipantDTO>>
  make_and_prepare_motion_participant(
      const ExecuteRequestDTO& request, const TrajectoryDTO& trajectory,
      const ExecuteWorkerPlanPhaseResult& plan_phase,
      const ExecuteWorkerValidationPhaseResult& validation_phase,
      const std::shared_ptr<PreparedMotionSession>& prepared_session);

  /// Emit an event to all subscribers.
  void emit_event(KernelEvent event);
  void emit_event_immediate(KernelEvent event);
  void prepare_event(KernelEvent& event) const;
  void dispatch_prepared_event(KernelEvent& event);
  class EventDeferralScope;
  static thread_local EventDeferralScope* active_event_deferral_;
  void set_active_request_correlation(const ExecuteRequestDTO& request);
  void clear_active_request_correlation();
  void stamp_active_request_correlation(std::map<std::string, std::string>& details) const;
  void stamp_active_request_correlation(ExecutionSnapshot& snapshot) const;

  /// Record the participant fact of the current execution (first fact wins)
  /// with its error, final progress, final state and final snapshot in one
  /// step under the state machine's one lock (OD-444); then emit kErrorRaised (when
  /// `raise_error`) and kParticipantSettled. Returns false, publishing and
  /// emitting nothing, when the execution already carries a fact.
  bool settle_execution(std::uint64_t exec_id, const std::string& move_id,
                        ParticipantExecutionFact fact, const char* reason,
                        std::optional<ExecutionSnapshot> final_snapshot = std::nullopt,
                        std::optional<double> final_progress = std::nullopt,
                        bool raise_error = false);

  /// The status as observers see it: a computed completion stays masked
  /// until its publication guard is released.
  ExecutionStatus masked_completion_status(ExecutionStatus status) const;
  /// Publish an observer-safe execution snapshot, with the execution's
  /// progress when given. Refused (nothing published) once the execution has
  /// ended: its final snapshot stays the last one (OD-444).
  void publish_execution_snapshot(ExecutionSnapshot snapshot,
                                  std::optional<double> progress = std::nullopt);
  /// Flight recorder note and metric of a published snapshot.
  void note_published_snapshot(const ExecutionStateMachine::PublishedIdentity& published);
  struct CollisionMonitoringStart {
    std::uint64_t generation = 0;
    std::optional<ErrorDTO> prepare_error;
  };
  /// A prepare failure leaves the generation active but unarmed; the caller
  /// must stop it fail-closed and must not dispatch.
  CollisionMonitoringStart start_collision_monitoring(
      std::string reason, const CollisionWorldLeaseInventory* admission_inventory,
      RuntimeCollisionPolicyResolver resolver = {});
  void stop_collision_monitoring(RuntimeCollisionMonitorRelease release,
                                 std::optional<std::uint64_t> expected_generation = std::nullopt,
                                 bool drain_callbacks = false);
  void arm_runtime_collision_lookahead(std::uint64_t execution_id,
                                       std::uint64_t execution_generation,
                                       std::shared_ptr<const TrajectoryDTO> collision_trajectory,
                                       const CollisionWorldLeaseInventory& admission_inventory);
  void revoke_runtime_collision_lookahead_clear_permits() noexcept;
  void apply_runtime_collision_lookahead_result(
      RuntimeCollisionLookaheadResult result,
      const RuntimeCollisionLookaheadSession* source_session = nullptr);
  RuntimeCollisionLookaheadAuthorityDisposition apply_runtime_collision_lookahead_authority(
      RuntimeCollisionLookaheadResult& result,
      const RuntimeCollisionLookaheadSession* source_session);
  void emit_runtime_collision_lookahead_evidence(RuntimeCollisionLookaheadResult result);
  // Emits kContactRuleViolation with `error` when its collision facts hold a
  // contact-rule violation (`contact_rule`); `response_override` replaces
  // the violation's response.
  void emit_contact_rule_violation_event(
      std::uint64_t execution_id, const ErrorDTO& error,
      std::optional<ContactRuleResponse> response_override = std::nullopt);
  // The runtime monitor's fault fact (a collision, lost position feedback,
  // or OD-217 checks that did not run), an `execution_aborted` error: the
  // addressed Kernel opens its containment Stop. Callers first revoke the
  // look-ahead clear permits.
  void emit_runtime_monitor_fault(ErrorDTO error);
  RuntimeCollisionProtectionSnapshot runtime_collision_protection_snapshot() const;
  bool refresh_published_runtime_collision_snapshot(
      std::optional<ErrorDTO>* failure = nullptr,
      RuntimeCollisionQueryBundlePtr* bundle = nullptr);
  void set_runtime_collision_state_projection(RuntimeCollisionStateProjection projection);
  void clear_runtime_collision_state_projection();
  void clear_runtime_collision_state_projection_unlocked();
  Result<RetainedSceneSnapshotLease> retain_current_scene_snapshot_lease_inventory(
      std::uint64_t exec_id, const std::string& move_id);
  /// The before-planning scene latch (a Manager round trip, OD-420 (A)):
  /// called only with no lock held, as the first step of a preparation.
  Result<std::optional<ProjectionRevisionDTO>> synchronize_scene_before_planning(
      std::span<const SceneResourceId> between_nodes_resources = {});
  /// D27: the executing motion's joint names and TCP frames (set at
  /// admission; an atomic swap, no lock). Where its execution ended is
  /// recorded with its fact (`ExecutionStatus::final_state`).
  struct ExecutingFrames {
    std::uint64_t execution_id{};
    std::vector<std::string> joint_names;
    std::string tcp_frame;
    std::string base_frame;
  };
  std::atomic<std::shared_ptr<const ExecutingFrames>> executing_frames_;
  /// Judge per-body freshness (source timestamp against its declared budget)
  /// on the latest published scene. Typed refusal when a source is stale or
  /// the latest scene is unavailable.
  std::shared_ptr<CollisionCancellationToken> install_validation_cancel_token();
  void clear_validation_cancel_token(const std::shared_ptr<CollisionCancellationToken>& token);
  void request_active_validation_cancel(std::string reason);
  /// One planner call's stop (OD-603); a stop of `caller` stops it too.
  /// Built before the call, so a stop requested at any time reaches the call
  /// through its token. With an `execution_id` it is, for its lifetime, the
  /// call request_active_planning_cancel(execution_id) stops.
  class PlanningStop final {
   public:
    PlanningStop(ExecutionKernel& kernel, std::stop_token caller,
                 std::uint64_t execution_id = 0U);
    ~PlanningStop();
    PlanningStop(const PlanningStop&) = delete;
    PlanningStop& operator=(const PlanningStop&) = delete;
    [[nodiscard]] std::stop_token token() const noexcept { return source_.get_token(); }
    /// A handle a deadline timer copies to stop the call from its own thread.
    [[nodiscard]] std::stop_source source() const noexcept { return source_; }
    void request_stop() noexcept { source_.request_stop(); }
    /// A deadline callback for this call only: it holds the call's own stop
    /// and expiry fact, so a run the scheduler could no longer retract never
    /// reaches a later call.
    [[nodiscard]] std::function<void()> deadline();
    [[nodiscard]] bool deadline_expired() const noexcept {
      return expired_ && expired_->load(std::memory_order_acquire);
    }

   private:
    struct Forward {
      std::stop_source target;
      void operator()() noexcept { target.request_stop(); }
    };
    ExecutionKernel& kernel_;
    const std::uint64_t execution_id_;
    std::stop_source source_;
    std::stop_callback<Forward> forward_;
    std::shared_ptr<std::atomic<bool>> expired_;
  };
  /// Stops the execute worker's planner call for `execution_id`, if one is
  /// active (Reset, a pre-dispatch cancel, the Stop fence).
  void request_active_planning_cancel(std::uint64_t execution_id);

  // Recovery authority internals.
  RecoveryAuthorityCapture capture_execution_authority_locked();
  RecoveryAuthorityCapture capture_recovery_authority_locked();
  Result<void> apply_acknowledge_and_continue_locked(const std::string& principal_id,
                                                     const std::string& reason);
  Result<void> apply_retry_after_scene_repair_locked(const std::string& principal_id,
                                                     const std::string& reason);
  RecoveryReadinessPolicy recovery_readiness_policy() const;
  KernelRecoveryAssessmentDTO refresh_recovery_assessment_locked(const char* trigger);
  KernelRecoveryAssessmentDTO publish_recovery_assessment_locked(RecoveryAuthorityCapture capture,
                                                                 const char* trigger);
  void schedule_recovery_assessment_refresh(const char* trigger) noexcept;
  void schedule_recovery_freshness_deadline_locked(const KernelRecoveryAssessmentDTO& assessment);
  void schedule_recovery_observation_poll_locked(const KernelRecoveryAssessmentDTO& assessment);
  KernelRecoveryActionResultDTO apply_recovery_action_impl(KernelRecoveryActionRequestDTO request);
  /// The participant returns to Idle; `reason` names the transition.
  void retire_execution_locked(const RecoveryAuthorityCapture& capture, const char* reason);
  /// The event of a refused or accepted recovery action or close. Call after
  /// the lifecycle lock is released.
  void emit_recovery_rejected(const RequestKey& request_key, const std::string& principal_id,
                              const KernelRecoveryAssessmentDTO& assessment, const ErrorDTO& error);
  void emit_recovery_accepted(const RequestKey& request_key, const char* action,
                              const std::string& principal_id,
                              const KernelRecoveryAssessmentDTO& assessment,
                              ExecutionState from_state);
  bool control_command_epoch_matches(std::optional<std::uint64_t> expected_epoch) const;

  // Worker-local terminal record. Every worker terminal exit records exactly
  // once (first record wins); a recorded error is the exact cause handed to
  // the prepared-motion owner when the worker exits before dispatch.
  struct ActiveMotionExecution {
    explicit ActiveMotionExecution(ExecuteRequestDTO supplied) : request(std::move(supplied)) {}

    // One worker's current context. Replacement adopts these existing values
    // only at that worker's safe point, never by starting another presenter.
    ExecuteRequestDTO request;
    std::uint64_t execution_id{};
    RetainedSceneSnapshotLease retained_scene;
    std::shared_ptr<PreparedMotionSession> prepared_session;
    ExecutionHandle execution_handle;
    // Worker-only: order a reply that woke A against A's own terminal checks.
    std::shared_ptr<ExecutionDispatchToken> pending_blend_response;
    std::int64_t exec_start_ns{};
    std::int64_t exec_timeout_ns{};
    ExecutionSnapshot latest_backend_snapshot;
    std::int64_t last_runtime_scale_sample_ns{};
    double runtime_scaled_execution_ns{};
    std::int64_t zero_speed_hold_timeout_ns{};
    bool zero_speed_holding{};
    std::int64_t zero_speed_hold_started_ns{};
    bool zero_speed_hold_stop_requested{};
    // OD-217: the deadman asked for this motion's Stop.
    bool runtime_checks_stopped_stop_requested{};
    bool terminal_recorded = false;
    std::optional<ErrorDTO> terminal_error;
    std::uint64_t runtime_collision_protection_generation = 0;
    std::uint64_t execution_progress_generation = 0;

    void record_terminal(std::optional<ErrorDTO> error) {
      if (terminal_recorded) {
        return;
      }
      terminal_recorded = true;
      terminal_error = std::move(error);
    }
  };

  enum class ExecuteWorkerPhaseStatus {
    kContinue,
    kTerminal,
  };

  struct ExecuteWorkerPlanPhaseResult {
    ExecuteWorkerPhaseStatus status = ExecuteWorkerPhaseStatus::kContinue;
    TrajectoryDTO trajectory;
    std::optional<PlanRequestDTO> plan_request;
    std::optional<PlanResultDTO> planning_result;
    bool active_trajectory_from_cache = false;
  };

  struct ExecuteWorkerValidationPhaseResult {
    ExecuteWorkerPhaseStatus status = ExecuteWorkerPhaseStatus::kContinue;
    CollisionWorldRevision collision_world_revision;
    std::shared_ptr<const TrajectoryDTO> collision_trajectory;
    std::optional<PreparedMotionValidationEvidenceDTO> validation_evidence;
  };

  struct ExecuteWorkerDispatchPhaseResult {
    ExecuteWorkerPhaseStatus status = ExecuteWorkerPhaseStatus::kContinue;
    ExecutionHandle execution_handle;
    std::int64_t exec_start_ns = 0;
    std::int64_t exec_timeout_ns = 0;
    ExecutionSnapshot latest_backend_snapshot;
  };

  void finish_execute_worker();
  bool retire_execute_worker(std::unique_lock<std::mutex>& lifecycle_lock,
                             bool containment_already_certified = false);

  static bool prepared_motion_cancel_requested(
      const std::shared_ptr<PreparedMotionSession>& prepared_session);
  /// Report an exact pre-dispatch cancellation as the participant's
  /// cancelled-before-dispatch fact before a cancelled planner/validator can
  /// be mistaken for a local failure. Returns true when cancellation was
  /// requested; the execution then has ended.
  bool finalize_prepared_motion_cancellation_if_requested(
      const std::shared_ptr<PreparedMotionSession>& prepared_session,
      const ExecuteRequestDTO& request, std::uint64_t exec_id, ActiveMotionExecution& motion_state,
      const char* reason);

  /// Report a local failure fact for the current execution.
  void settle_local_failure(const ExecuteRequestDTO& request, std::uint64_t exec_id,
                            ActiveMotionExecution& motion_state, ErrorDTO error,
                            ParticipantEffectKnowledge effect, const char* reason,
                            std::optional<ExecutionSnapshot> final_snapshot = std::nullopt,
                            std::optional<double> final_progress = std::nullopt,
                            bool raise_error = false);

  /// The backend refused the committed send (or its tool-context step)
  /// because a Stop stage of this participant came first, and an addressed
  /// Stop fence names this execution.
  [[nodiscard]] bool send_refused_by_addressed_stop(std::uint64_t exec_id,
                                                    const ErrorDTO& refusal) const;
  /// End that refused send as cancelled before dispatch (no effect), the
  /// fact the Stop's no-effect settlement requires; no local failure.
  void end_send_refused_by_addressed_stop(const ExecuteRequestDTO& request,
                                          std::uint64_t exec_id,
                                          ActiveMotionExecution& motion_state);
  /// The worker's report of its committed send's outcome: marks it known
  /// and, when an addressed Stop fence names this execution, emits
  /// `kParticipantDispatchOutcome`. Non-blocking for the worker beyond the
  /// event dispatch every worker event already makes; holds no lock.
  void report_dispatch_outcome(PreparedMotionSession& session, std::uint64_t exec_id,
                               bool dispatched) noexcept;

  ExecuteWorkerPlanPhaseResult execute_worker_plan_phase(
      std::stop_token st, ExecuteRequestDTO& request,
      const CollisionWorldLeaseInventory& projection_inventory, std::uint64_t exec_id,
      std::optional<TrajectoryDTO> cached_trajectory, std::uint32_t cached_planning_attempt_index,
      ActiveMotionExecution& motion_state,
      const std::shared_ptr<PreparedMotionSession>& prepared_session);

  ExecuteWorkerValidationPhaseResult execute_worker_validate_replan_phase(
      std::stop_token st, const ExecuteRequestDTO& request, std::uint64_t exec_id,
      TrajectoryDTO& trajectory, std::optional<PlanRequestDTO>& plan_request,
      std::optional<PlanResultDTO>& planning_result, bool& active_trajectory_from_cache,
      CollisionWorldLeaseInventory& scene_snapshot_lease_inventory,
      ActiveMotionExecution& motion_state,
      const std::shared_ptr<PreparedMotionSession>& prepared_session);

  ExecuteWorkerDispatchPhaseResult execute_worker_dispatch_phase(
      const ExecuteRequestDTO& request, std::uint64_t exec_id, const TrajectoryDTO& trajectory,
      bool active_trajectory_from_cache,
      const RetainedSceneSnapshotLease& retained_scene,
      std::shared_ptr<const TrajectoryDTO> collision_trajectory,
      std::shared_ptr<const PreparedOperationParticipantDTO> prepared_participant,
      ActiveMotionExecution& motion_state, std::uint32_t planning_attempt_index);

  void store_validated_trajectory(const ExecuteRequestDTO& request,
                                  const TrajectoryDTO& trajectory,
                                  std::uint32_t planning_attempt_index);

  void execute_worker_finalize_phase(const ExecuteRequestDTO& request, std::uint64_t exec_id,
                                     ExecutionHandle& execution_handle,
                                     ActiveMotionExecution& motion_state);

  std::shared_ptr<IPlannerBackend> planner_owner_;
  ExecutionKernelPorts ports_owner_;
  std::shared_ptr<IExecutionBackend> execution_backend_owner_;
  std::shared_ptr<TrajectoryCache> cache_owner_;
  IPlannerBackend& planner_;
  IObservedRobotStateProvider& observed_state_;
  IRobotKinematics& kinematics_;
  IReferencePoseResolver& reference_resolver_;
  ITrajectoryValidator& trajectory_validator_;
  ICollisionTrajectoryProjector& collision_projector_;
  const ICollisionDiagnosticComparator* collision_diagnostic_comparator_;
  IPlanningSceneSynchronizer* planning_scene_synchronizer_;
  IExecutionBackend& execution_backend_;
  std::shared_ptr<IClock> clock_owner_;
  IClock& clock_;
  IScheduler& scheduler_;
  TrajectoryCache& cache_;
  ExecutionKernelConfig config_;
  // config_.collision_rules as last set (set_collision_rules). Leaf lock: held
  // only to copy or replace the pointer.
  mutable std::mutex collision_rules_mutex_;
  std::shared_ptr<const std::vector<CollisionRule>> collision_rules_;
  // config_.collision_check_fresh_plans as last set
  // (set_collision_check_fresh_plans).
  std::atomic<bool> collision_check_fresh_plans_;

  ExecutionStateMachine sm_;

  // Authoritative collision validation pipeline. Missing policy,
  // publisher, snapshot, or engines are configuration errors and fail closed;
  // the previous planner-context collision_check fallback is not a supported
  // execution path.
  mutable std::mutex coordinator_mutex_;
  std::shared_ptr<const CollisionPolicySnapshot> coordinator_policy_snapshot_;
  std::shared_ptr<const CollisionPolicyIndex> coordinator_policy_index_;
  PoseSourceRetryConfig coordinator_retry_config_{};
  std::int64_t coordinator_per_state_timeout_ns_ = 0;
  CollisionResourceManager collision_resources_;
  mutable std::mutex collision_resource_set_mutex_;
  std::uint64_t collision_resource_set_generation_{};
  std::unique_ptr<ParallelCollisionValidationWorkerPool> collision_validation_worker_pool_;
  std::atomic<std::uint64_t> validation_collision_workers_effective_{0};
  mutable std::mutex runtime_collision_protection_mutex_;
  RuntimeCollisionProtectionSnapshot runtime_collision_protection_;
  std::uint64_t runtime_collision_protection_next_generation_ = 0;
  // A moving replacement checks hazard and protection under the protection
  // mutex, captures these two generations, releases every lock, and re-checks
  // them lock-free immediately before its send (service_motion_replacement).
  // Bumped under runtime_collision_protection_mutex_ whenever the protection
  // state changes or hazard authority is claimed.
  std::atomic<std::uint64_t> runtime_collision_protection_epoch_{0};
  // Bumped by every Stop-side revocation (revoke_runtime_collision_lookahead_
  // clear_permits, also from complete_addressed_participant_stop_fence); lock-free.
  std::atomic<std::uint64_t> stop_revocation_generation_{0};

  // Recovery authority state. Lock order (documented at the admission
  // site): lifecycle_mutex_ -> exactly one of
  // {recovery_certificate_mutex_, recovery_assessment_mutex_,
  //  recovery_refresh_mutex_}; the leaf
  // locks are never nested and no
  // publisher takes lifecycle_mutex_ while holding one. The refresh scheduler
  // may take recovery_refresh_mutex_ alone before its callback later acquires
  // lifecycle_mutex_; it never holds the leaf across callback execution.
  mutable std::mutex recovery_certificate_mutex_;
  mutable std::mutex recovery_assessment_mutex_;
  KernelRecoveryAssessmentDTO recovery_assessment_;
  std::atomic<bool> recovery_assessment_dirty_{false};
  mutable std::mutex recovery_refresh_mutex_;
  ScheduleHandle recovery_refresh_handle_ = 0;
  bool recovery_refresh_scheduled_ = false;
  ObservedReadinessTracker recovery_readiness_tracker_;
  std::optional<std::pair<std::uint64_t, std::uint64_t>> recovery_rebuild_marker_;
  bool recovery_rebuild_rest_qualified_{false};
  ScheduleHandle recovery_freshness_deadline_handle_ = 0;  // lifecycle-guarded
  std::int64_t recovery_freshness_deadline_ns_ = 0;        // lifecycle-guarded
  ScheduleHandle recovery_observation_poll_handle_ = 0;    // lifecycle-guarded
  // Process-local reference to the addressed owner's aggregate Stop. This is
  // recovery evidence only; the participant never publishes a second
  // certificate for the same physical containment.
  std::optional<AddressedMotionStopRecoveryEvidenceDTO>
      addressed_motion_stop_recovery_evidence_;  // lifecycle-guarded
  // Retain the exact process-local handoff result so replaying the same
  // addressed request returns the same fact rather than resampling recovery
  // state from a later lifecycle generation.
  std::optional<AddressedParticipantStopSettlementDTO>
      addressed_participant_stop_settlement_;  // lifecycle-guarded
  // The containing stage result the addressed owner handed over with that
  // settlement. A spring successor activates only when this exact stage was
  // its spring return and the provider reported the spring-back hold mode.
  std::optional<ParticipantStopStageResultDTO>
      addressed_stop_containment_;  // lifecycle-guarded
  // Exact process-local eligibility fence installed synchronously by the
  // addressed owner after Stop acceptance and before physical Stop dispatch.
  // It prevents late work from the replaced trajectory from competing with
  // the aggregate Stop terminal; it is not containment evidence.
  std::atomic<std::uint64_t> addressed_stop_fence_execution_id_{0};
  // OD-662: the execution whose first progress report a hand-over awaits.
  // Stored (seq_cst) before the check; the motion worker reads it after each
  // wait and reports once (`kReplacementSourceReported`).
  std::atomic<std::uint64_t> replacement_source_awaited_execution_id_{0};
  struct ReplacementSourceIdentity final {
    std::uint64_t generation{};
    ControllerGoalId goal;
    ContentDigest digest{std::string{}};
  };
  [[nodiscard]] Result<ReplacementSourceIdentity> replacement_source_identity(
      std::uint64_t execution_id) const;
  [[nodiscard]] bool replacement_source_awaits_report(std::uint64_t execution_id) const;
  /// `ended`: the execution ended in the wait just made (no report then).
  void report_awaited_replacement_source(std::uint64_t execution_id, bool ended);
  mutable std::mutex runtime_collision_state_projection_mutex_;
  std::optional<RuntimeCollisionStateProjection> runtime_collision_state_projection_;
  std::atomic<std::uint64_t> runtime_collision_snapshot_invalidation_epoch_{0};
  std::atomic<std::shared_ptr<RuntimeCollisionQuerySession>> runtime_collision_query_session_;
  // Leaf lock: the check thread only try-locks it (a busy reader skips one
  // publication), the reader copies under it.
  mutable std::mutex spring_compression_mutex_;
  RuntimeSpringCompressionSnapshot spring_compression_;
  std::atomic<std::shared_ptr<RuntimeCollisionLookaheadSession>>
      runtime_collision_lookahead_session_;
  // Held across an admission timeout; serialized by scheduler_detach_mutex_.
  std::shared_ptr<RuntimeCollisionLookaheadSession> detach_pending_lookahead_;
  mutable std::mutex validation_cancel_mutex_;
  std::weak_ptr<CollisionCancellationToken> active_validation_cancel_token_;
  // Leaf lock: guards only the handle copy; the stop runs outside it.
  std::mutex planning_stop_mutex_;
  std::stop_source active_planning_stop_{std::nostopstate};
  std::uint64_t active_planning_execution_id_{0U};

  // Serializes low-rate lifecycle authority transitions across admission,
  // certified-containment reset, recovery and acknowledge.
  std::mutex lifecycle_mutex_;
  std::condition_variable lifecycle_worker_retirement_cv_;
  /// A native preview holds lifecycle_mutex_ for exclusive planner access
  /// while it plans. Lifecycle commands that must not wait for that planning
  /// (certified-containment reset, recovery) announce themselves here and cancel the active
  /// preview before blocking on lifecycle_mutex_.
  struct LifecyclePreemption;
  std::atomic<std::uint32_t> lifecycle_preemption_waiters_{0U};
  std::mutex preview_cancellation_mutex_;
  // Sequential consistency fences scheduler borrows against detach without a
  // mutex on admission or release.
  std::mutex scheduler_detach_mutex_;
  std::atomic<bool> scheduler_detach_started_{false};
  std::atomic<bool> scheduler_cancels_closed_{false};
  bool scheduler_detach_complete_{false};
  std::atomic<std::size_t> scheduler_calls_in_flight_{0};
  // OD-217: one typed line per late collision-check episode, written by the
  // cell scheduler's Monitoring lane (the check thread does no stream I/O).
  void report_runtime_collision_late_episode(const RuntimeCollisionMonitorLateEpisode& episode);
  [[nodiscard]] std::optional<ScheduleHandle> schedule_scoped_deadline_if_attached(
      TimePoint deadline, std::function<void()> callback, SchedulerPriority priority);
  bool cancel_scoped_deadline_if_attached(ScheduleHandle handle);
  bool cancel_recovery_deadline_if_attached(ScheduleHandle handle);
  bool start_collision_monitor_if_attached();
  bool stop_collision_monitor_if_attached(RuntimeCollisionMonitor::StopWait wait);
  struct SchedulerCallAdmission {
    ExecutionKernel& owner;
    bool admitted{false};
    explicit SchedulerCallAdmission(ExecutionKernel& value, bool cancel = false);
    ~SchedulerCallAdmission();
  };
  std::optional<std::stop_source> active_preview_cancellation_;
  // Lifecycle/recovery command epoch, bumped by each settled addressed Stop and
  // captured into the recovery assessment.
  std::atomic<std::uint64_t> control_command_epoch_{0};
  std::atomic<uint64_t> next_execution_id_{1};
  // Exact normal-completion event batch currently being published. Matching
  // observer reads retain the prior status and acknowledgement is transiently
  // rejected until terminal evidence precedes externally visible Completed.
  std::atomic<std::uint64_t> completion_publication_execution_id_{0};
  mutable std::mutex completion_publication_status_mutex_;
  ExecutionStatus completion_publication_previous_status_;
  ExecutionCorrelationTracker active_correlation_;
  std::mutex resolved_runtime_scale_submission_mutex_;
  mutable std::mutex resolved_runtime_scale_mutex_;
  std::optional<ResolvedRuntimeScaleCommandDTO> accepted_resolved_runtime_scale_command_;
  std::optional<ResolvedRuntimeScaleAcceptedDTO> accepted_resolved_runtime_scale_result_;
  std::uint64_t runtime_scale_acceptance_sequence_ = 0;

  // Event subscription and copy-on-write callback dispatch.
  KernelEventPublisher event_publisher_;
  // Dispatch-order event sequence (loss detection downstream); wait-free.
  std::atomic<std::uint64_t> event_sequence_{0};

  // Bounded in-process flight ring of recent events, dumped by the
  // fail-closed teardown paths. Telemetry only: fixed-cost recording behind
  // its own leaf mutex, never held across I/O or callbacks.
  KernelFlightRecorder flight_recorder_;

  // Async execution state
  std::jthread worker_thread_;
  std::uint64_t execute_worker_generation_ = 0;  // guarded by lifecycle_mutex_
  ExecutionWorkerSignals worker_signals_;
  // Retirement's cancellation of an admitted planner is owned by retirement,
  // not by the worker's local planning-failure fact. It remains asserted until
  // the old worker is retired.
  std::atomic<bool> planning_reset_requested_{false};
  // Set by the planning-deadline watchdog for the current planning attempt.
  // Protected by lifecycle_mutex_: preserve exact member identity while joined
  // outside the lock, so observations do not mistake a moved worker for idle.
  bool execution_worker_retiring_{false};
  // Requested at detach: ends a Reset's wait for backend quiescence.
  std::stop_source reset_wait_teardown_;
  bool replacement_worker_retiring_{false};
  std::size_t lookahead_retiring_{0};
  [[nodiscard]] bool worker_retirement_in_progress_locked() const noexcept {
    return execution_worker_retiring_ || replacement_worker_retiring_;
  }
  // Set before requesting worker retirement only after the addressed owner has
  // committed its immutable Stop certificate. The retiring worker must then
  // release local state without issuing a duplicate backend Stop.
  std::atomic<bool> certified_containment_retirement_{false};
  // Metrics. `metrics_` covers low-rate counters. Runtime-monitor cadence
  // counters stay atomic so telemetry reads cannot block the safety lane.
  mutable std::mutex metrics_mutex_;
  mutable MetricsSnapshot metrics_;
  std::atomic<std::uint64_t> runtime_collision_ticks_started_{0};
  std::atomic<std::uint64_t> runtime_collision_ticks_completed_{0};
  std::atomic<std::uint64_t> runtime_collision_ticks_faulted_{0};
  std::atomic<std::uint64_t> runtime_collision_tick_max_ns_{0};
  RuntimeCollisionStopCoverageTracker runtime_collision_stop_coverage_;
  std::atomic<std::uint64_t> validation_deferred_runtime_monitor_active_{0};

  mutable std::mutex prepared_motion_session_mutex_;
  std::shared_ptr<PreparedMotionSession> active_prepared_motion_session_;
  std::shared_ptr<PreparedMotionSession> pending_prepared_motion_session_;
  ActiveMotionExecution* active_motion_execution_{};  // same mutex; existing worker's stack
  std::jthread replacement_preparation_thread_;  // computation only; never a physical presenter
  /// W12 (OD-470 (az)): the last successful motion preview of this robot,
  /// reused by the next submit of the same resolved intent from an unchanged
  /// robot state and scene; guarded by lifecycle_mutex_.
  struct PreviewedTrajectory final {
    std::string intent_identity;
    ProjectionRevisionDTO scene_revision;
    TrajectoryDTO trajectory;
    std::uint32_t planning_attempt_index{};
  };
  std::optional<PreviewedTrajectory> previewed_trajectory_;
  // OD-603. Admission is serialized by lifecycle_mutex_; computation drops
  // it so an executing predecessor can finish and retire without waiting.
  struct SpeculativeMotion;
  struct JoinedPath;
  std::unique_ptr<JoinedPath> prepare_joined_path(
      const PreparedMotionExecutionDTO& active, std::uint64_t generation,
      const ExecuteRequestDTO& request, const ValidatedMotionPlan& successor,
      const CollisionWorldLeaseInventory& inventory, double zone_m, std::stop_token stop,
      const std::shared_ptr<CollisionCancellationToken>& validation, PreparedJoinResult& miss);
  mutable std::mutex speculative_mutex_;
  std::shared_ptr<SpeculativeMotion> speculative_;
  bool speculative_worker_active_{};
  std::size_t speculative_retirement_waiters_{};
  std::optional<std::uint64_t> last_completed_execution_id_;
  void discard_speculative_successor(std::uint64_t execution_id) noexcept;
  std::shared_ptr<SpeculativeMotion> take_speculative_motion(
      std::unique_lock<std::mutex>& lifecycle,
      std::optional<std::uint64_t> prepare_request_id = std::nullopt);

  // Declared last so its destructor runs first after the kernel destructor body.
  // The destructor body already stops/drains it explicitly; this member order is
  // a second guard that prevents scheduled callbacks from observing partially
  // destroyed kernel state if future teardown code changes.
  RuntimeCollisionMonitor runtime_collision_monitor_;
};

}  // namespace manyforge::core
