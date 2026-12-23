#pragma once

#include <manyforge_component_manager/manager_active_runtime_coordinator.hpp>
#include <manyforge_component_manager/manager_problem.hpp>
#include <manyforge_component_manager/manager_apply_fence_coordinator.hpp>
#include <manyforge_component_manager/manager_apply_fence_release_coordinator.hpp>
#include <manyforge_component_manager/manager_planned_maintenance_coordinator.hpp>
#include <manyforge_component_manager/manager_runtime_convergence_coordinator.hpp>
#include <manyforge_component_manager/manager_selected_bundle_transition_coordinator.hpp>
#include <manyforge_component_manager/manager_selected_runtime_composition_coordinator.hpp>
#include <manyforge_core/ports/ikernel_cell_admission_port.hpp>
#include <manyforge_core/types/scene_transaction.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::component_manager {

/// Whether a pneumatic None component's control bindings qualify the local
/// owner of one gripper target, proven by its command binding `command`. A
/// tool has one local owner per gripper target (one per jaw pair): every
/// binding of the component is a gripper command/feedback binding of the same
/// provider runtime unit on exactly one configured target; those of
/// `command`'s target share its route, the other targets' are proven by their
/// own owners.
[[nodiscard]] bool PneumaticNoneComponentBindingsQualify(
    const std::vector<manyforge::core::ControlBindingDTO> &component_graph_bindings,
    const std::vector<manyforge::deployment::ros2_control_execution_runtime_contract::
                          Configuration::GripperTargetConfiguration> &configured_targets,
    const manyforge::core::ControlBindingDTO &command);

/// Read-only semantic join for one actual local pneumatic+None occurrence.
/// The caller first validates the actual inventory response against this exact
/// expected request, including the live host/publication/Manager epochs. This
/// function neither discovers an owner nor turns authored mode into presence.
[[nodiscard]] manyforge::core::Result<void>
ValidateManagerPneumaticNoneProcessOwner(
    const manyforge::deployment::RetainedBundle &verified_predecessor,
    const manyforge::deployment::SiteFacts &site_facts,
    const ManagerComponentProcessInventoryRequestDTO &expected_inventory_request,
    const ManagerComponentProcessOccurrenceDTO &occurrence);

class ManagerNamedApplyCoordinatorError : public ManagerProblemError {
public:
  using ManagerProblemError::ManagerProblemError;
};

/// Certain, pre-effect rejection of a new Apply while another Apply or an
/// affected operation is active. It is deliberately not caller authorization
/// and never invokes Stop.
class ManagerNamedApplyBusyError final
    : public ManagerNamedApplyCoordinatorError {
public:
  using ManagerNamedApplyCoordinatorError::ManagerNamedApplyCoordinatorError;
};

/// Exact public selection normalized by the Manager after ingress.
/// `candidate_retained_bundle_id` comes from one independently verified,
/// bounded prepared activation; the caller never authors that internal identity.
struct ManagerNamedApplyRequestDTO final {
  manyforge::core::PublicRequestContextDTO request_context;
  manyforge::core::DeploymentRevision deployment_revision;
  manyforge::core::RetainedBundleId expected_current_retained_bundle_id;
  manyforge::core::GraphRevision expected_current_graph_revision;
  manyforge::core::RetainedBundleId candidate_retained_bundle_id;
  ManagerApplyPreparedActivationDTO prepared_activation;
  std::optional<manyforge::core::AdmissionGeneration>
      expected_admission_generation;
  std::optional<manyforge::core::CellAdmissionClaimDTO>
      parent_authoring_claim;
  ManagerSceneInitialization scene_initialization{
      ManagerSceneInitialization::kPreserve};
  /// Required: a request without its kind is invalid.
  std::optional<ManagerApplyKind> apply_kind{};
  /// Required: the caller as the Apply's ingress stamped it. Kept in the
  /// intent; not part of the replay match.
  std::optional<manyforge::core::RequestAttributionDTO> request_attribution{};

  [[nodiscard]] bool valid() const noexcept;

  friend bool operator==(const ManagerNamedApplyRequestDTO &,
                         const ManagerNamedApplyRequestDTO &) = default;
};

enum class ManagerApplySettlementAttempt { kInitial, kOrdinaryHeartbeat };

enum class FailedApplyAcknowledgementState { kAvailable, kAcknowledged, kUnavailable };
[[nodiscard]] const char *ToString(FailedApplyAcknowledgementState state) noexcept;

enum class ManagerNamedApplyResultState {
  kPending,
  kSucceeded,
  kFailed,
  kUnknownEffect,
};

struct ManagerNamedApplyResult final {
  manyforge::core::ApplyId apply_id;
  manyforge::core::ApplyGeneration apply_generation;
  ManagerNamedApplyResultState state;
  bool request_replayed;
  std::optional<ManagerApplyTerminalOutcomeDTO> terminal_outcome;
  // A durable successful Apply can still retain its original parent claim.
  // Only the ordinary heartbeat retries this settlement, not Apply progression.
  bool settlement_pending{false};
};

/// Single-progression-owner composition of the named-Apply phase owners.
///
/// This class adds no replacement state machine: it routes each durable phase
/// to the already qualified coordinator that owns it. A new request first
/// resolves the exact current publication and sealed bundles. It samples the
/// Kernel admission state once before the first Acquire; Acquire then performs
/// the atomic reject-if-busy compare-and-swap. Same-process progression reuses
/// one captured pair of verified bundles and never repeats a completed external
/// effect. A restarted Manager cannot reconstruct that capture and records the
/// interrupted operation as unknown rather than resuming it automatically.
class ManagerNamedApplyCoordinator final {
public:
  /// Fresh caller continuation after the host accepted the Apply. It
  /// runs before Scene Begin and publication. Retained or recovered
  /// acceptance cannot reconstruct this callback.
  using OriginalPrepareAcknowledgement = std::function<void(
      const ManagerApplyIntentDTO &,
      const manyforge::deployment::RetainedBundle &,
      const HostApplyResult &)>;
  using ApplyIdFactory = std::function<manyforge::core::ApplyId()>;
  using ApplyProgressObserver =
      std::function<void(const ManagerApplyIntentDTO &)>;
  /// Prepare actual successor required-owner renewal before successful parent
  /// release. Heartbeat retries may only reuse that heartbeat's current proof.
  /// This callback never authorizes release; the exact Kernel guards still run.
  using SuccessfulSettlementPreparation = std::function<bool(
      const ManagerApplyIntentDTO &, ManagerApplySettlementAttempt)>;
  /// The Manager's writer of the errors it sends (OD-547 (1)): records a
  /// terminal Apply failure's error whole once, when the failure is decided,
  /// and returns it naming that record (its `reference`), as the journal
  /// retains it and the Apply status carries it (`apply_terminal_failure`).
  /// It also records, under its own event type, what an ended Apply could
  /// not release: `apply_settlement_deferred` (its admission claim or fence;
  /// once per distinct error) and `scene_adoption_not_ended`. Empty: no
  /// History.
  using FailureRecorder = std::function<manyforge::core::ErrorDTO(
      const manyforge::core::ErrorDTO &, std::string_view event_type)>;

  ManagerNamedApplyCoordinator(
      SqliteManagerApplyJournal &apply_journal,
      IManagerActiveRuntimePlanSource &active_plan_source,
      const manyforge::deployment::IVerifiedRetainedBundleSource
          &retained_bundle_source,
      const manyforge::deployment::IVerifiedRetainedProductArtifactSource
          &artifact_source,
      manyforge::core::IActiveBundlePublicationStore &publication_store,
      manyforge::core::IManagerSceneProjectionMaintenancePort &scene_owner,
      manyforge::core::IManagerKernelApplyFencePort &kernel_fence,
      manyforge::core::IKernelCellAdmissionPort &cell_admission,
      IManagerSelectedRuntimeCompositionPort &runtime_composition,
      IRuntimeUnitProcessPort &process_port,
      IRuntimeUnitProgressPort &progress_port,
      ManagerPlannedMaintenanceCoordinator &planned_maintenance,
      std::string operating_system,
      std::vector<std::string> launch_environment_contracts,
      RuntimeObservationReducer::Clock clock_ns,
      ApplyIdFactory apply_id_factory,
      ApplyProgressObserver apply_progress_observer = {},
      SuccessfulSettlementPreparation successful_settlement_preparation = {},
      manyforge::deployment::SiteFacts site_facts = {},
      FailureRecorder failure_recorder = {});

  /// Validate and durably accept one exact request without advancing any
  /// runtime effect. Exact replay returns terminal evidence when it already
  /// exists; otherwise the sole progression owner resumes it through
  /// RecoverIncompleteApply(). Never waits behind an Apply step (OD-270): a
  /// replay is answered from the journal and SuccessSettlementPending(), a
  /// success whose claim release is still pending replaying as pending
  /// (OD-387); a new request is refused `apply_busy` with `effect: none`
  /// while a step runs.
  [[nodiscard]] ManagerNamedApplyResult
  AcceptOrReplay(const ManagerNamedApplyRequestDTO &request,
                 OriginalPrepareAcknowledgement original_prepare_acknowledgement = {});

  /// Resume the sole nonterminal Apply, if any. More than one nonterminal
  /// transaction is an integrity failure because this coordinator owns one
  /// serialized progression lane. An Apply progresses only with this
  /// process's captured original claim and inputs. A step that fails
  /// unexpectedly ends the Apply `apply_progression_failed` with unknown
  /// effect (OD-188 P1). An Apply has no overall time limit: a step ends only
  /// on its own events (OD-270).
  [[nodiscard]] std::optional<ManagerNamedApplyResult> RecoverIncompleteApply();

  /// Advisory availability of acknowledgement for a failed, before-effect
  /// Apply. The release path must check the current owner facts again.
  [[nodiscard]] FailedApplyAcknowledgementState FailedApplyAcknowledgementStatus(
      const manyforge::core::ApplyId &apply_id,
      manyforge::core::ApplyGeneration apply_generation);

  /// Release only this acknowledged, proven-before-effect Apply's held fence
  /// and claim. The original terminal failure is retained. While an Apply
  /// step is in progress it is refused at once, `apply_busy` with
  /// `effect: none` (OD-145); so is ReleaseFailedApplyForNew.
  void AcknowledgeFailedApply(const manyforge::core::ApplyId &apply_id,
                              manyforge::core::ApplyGeneration apply_generation,
                              const manyforge::core::RequestKey &request_key,
                              const std::string &source_label);

  /// New: release the fence and claim that every ended, failed Apply still
  /// holds, whatever it changed in the cell; New's own Apply then stops and
  /// removes everything the host has. Returns the last released Apply, or
  /// none when no failed Apply holds the cell. The original failures are retained.
  [[nodiscard]] std::optional<manyforge::core::NamedApplyPublicationTransactionDTO>
  ReleaseFailedApplyForNew(const manyforge::core::RequestKey &request_key,
                           const std::string &source_label);

  /// Lock-free (OD-387): true from before this Apply's success is journaled
  /// until its admission claim release completed, so `succeeded` is answered
  /// only once the cell is usable. A reader reads the journal first, then
  /// this. Apply ids are never reused (MintApplyId), so the id alone names
  /// the Apply. Memory-only, like the pending settlement it covers.
  [[nodiscard]] bool SuccessSettlementPending(
      const manyforge::core::ApplyId &apply_id) const noexcept;
  /// The same fact for a publication of the whole Apply inventory.
  [[nodiscard]] std::optional<manyforge::core::ApplyId>
  SuccessSettlementPendingApply() const noexcept;

  /// Nonblocking metadata read by the ordinary heartbeat. An earlier beat
  /// cannot schedule a later Apply's settlement; this is only a scheduling tag.
  [[nodiscard]] std::optional<manyforge::core::NamedApplyPublicationTransactionDTO>
  PendingSettlementForHeartbeat();
  /// The existing Apply progress lane consumes this exact heartbeat tag. It
  /// reuses the journal/claim replay protocol without repeating Apply effects.
  /// A release that fails stays pending for the next heartbeat (OD-188 P1).
  [[nodiscard]] std::optional<ManagerNamedApplyResult>
  RetryPendingSettlementOnHeartbeat(
      const manyforge::core::NamedApplyPublicationTransactionDTO &expected);

  ManagerNamedApplyCoordinator(const ManagerNamedApplyCoordinator &) = delete;
  ManagerNamedApplyCoordinator &
  operator=(const ManagerNamedApplyCoordinator &) = delete;

private:
  struct CapturedApplyInputs final {
    manyforge::core::ApplyId apply_id;
    manyforge::core::ApplyGeneration apply_generation;
    std::shared_ptr<const manyforge::deployment::RetainedBundle> predecessor;
    std::shared_ptr<const manyforge::deployment::RetainedBundle> candidate;
    OriginalPrepareAcknowledgement original_prepare_acknowledgement{};
    bool prepare_acknowledgement_consumed{};
    std::optional<manyforge::core::CellAdmissionClaimDTO> original_parent_claim{};
    bool original_preparation_completed{};
    std::optional<manyforge::core::ActiveBundlePublicationReceiptDTO> original_predecessor_publication{};
    std::optional<manyforge::core::QualifiedSceneConfigurationAdoptionRequestDTO> original_configuration_adoption{};
    bool original_scene_stage_consumed{};
    bool original_scene_stage_completed{};
    bool original_scene_begin_consumed{};
    bool original_scene_complete_consumed{};
    std::optional<manyforge::core::ProjectionMaintenanceInitializationStatusDTO> original_scene_completed{};
    // The fence is held and the admission close posted; its result is picked
    // up on the next drive (OD-295 (3)(a)).
    bool maintenance_close_pending{};
  };

  [[nodiscard]] ManagerNamedApplyResult
  Continue(const ManagerApplyIntentDTO &intent, bool request_replayed);
  [[nodiscard]] bool HasOriginalConfigurationCapture(const ManagerApplyIntentDTO &intent) const;
  [[nodiscard]] manyforge::core::QualifiedSceneConfigurationAdoptionRequestDTO
  CaptureOriginalConfigurationAdoption(const ManagerApplyIntentDTO &intent,
      const std::optional<manyforge::core::ApplyFenceAcquireAttemptQueryDTO> &staging_attempt = std::nullopt);
  [[nodiscard]] ManagerNamedApplyResult ContinueOriginalConfiguration(
      const PersistedManagerApplyIntent &intent, bool request_replayed);
  [[nodiscard]] ManagerNamedApplyResult FinishOriginalConfigurationPublication(
      const PersistedManagerApplyIntent &intent, bool request_replayed);
  [[nodiscard]] manyforge::core::ApplyId MintApplyId();
  /// The release of AcknowledgeFailedApply (before effect) or of
  /// ReleaseFailedApplyForNew (`for_new`, whatever the Kernel still holds for
  /// any ended failure), for a caller holding operation_mutex_. False: New
  /// found nothing held and recorded nothing.
  bool ReleaseFailedApply(const manyforge::core::ApplyId &apply_id,
                          manyforge::core::ApplyGeneration apply_generation,
                          const manyforge::core::RequestKey &request_key,
                          const std::string &source_label, bool for_new);
  [[nodiscard]] bool SettleSuccessfulAdmission(
      const PersistedManagerApplyIntent &intent,
      const PersistedManagerApplyTerminalOutcome &terminal,
      ManagerApplySettlementAttempt attempt);
  [[nodiscard]] ManagerNamedApplyResult PendingSettlementResult(
      const ManagerApplyIntentDTO &intent, bool replayed) const;
  /// A claim release after the terminal outcome was written failed: keep it
  /// as the pending settlement the heartbeat retries (OD-188 P1).
  void DeferSettlement(const ManagerApplyIntentDTO &intent, const std::exception &error);
  /// Retain a terminal failure; a known one also releases this Apply's own
  /// admission claim (or defers that release to the heartbeat).
  [[nodiscard]] ManagerNamedApplyResult RetainPreEffectFailure(
      const PersistedManagerApplyIntent &durable, manyforge::core::ErrorDTO error,
      ManagerApplyEffectDisposition disposition, ManagerApplyEffectBoundary boundary,
      bool request_replayed);
  /// The Manager ends this Apply itself (OD-188 P1, P2): before a fence
  /// attempt nothing outside the Manager's records changed, so it is a known
  /// before-effect failure that releases its claim; from the fence attempt
  /// on its effect is unknown.
  [[nodiscard]] ManagerNamedApplyResult EndApplyByManager(
      const PersistedManagerApplyIntent &durable, manyforge::core::ErrorDTO error);
  /// Records what an ended Apply could not release; without History one log
  /// line.
  void RecordNotReleased(const manyforge::core::ErrorDTO &error, std::string_view event_type,
                         const manyforge::core::ApplyId &apply_id) const;
  /// Record a failed settlement retry once per distinct error.
  std::optional<std::string> last_settlement_retry_error_;
  /// For a command that would wait for operation_mutex_: refused at once,
  /// `apply_busy` with `effect: none`, while an Apply step holds it (OD-145).
  [[nodiscard]] std::unique_lock<std::mutex> LockUnlessStepInProgress();
  /// The same single look, without the refusal: the lock is not owned while
  /// an Apply step holds it.
  [[nodiscard]] std::unique_lock<std::mutex> TryLockUnlessStepInProgress();

  SqliteManagerApplyJournal &apply_journal_;
  IManagerActiveRuntimePlanSource &active_plan_source_;
  const manyforge::deployment::IVerifiedRetainedBundleSource
      &retained_bundle_source_;
  const manyforge::deployment::IVerifiedRetainedProductArtifactSource
      &artifact_source_;
  // Borrow the existing constructor-supplied publication store as a reader.
  // Its lifetime already covers this coordinator and the nested consumers.
  const manyforge::core::IActiveBundlePublicationReader &publication_reader_;
  manyforge::core::IManagerSceneProjectionMaintenancePort &scene_owner_;
  manyforge::core::IManagerKernelApplyFencePort &kernel_fence_;
  manyforge::core::IKernelCellAdmissionPort &cell_admission_;
  IManagerSelectedRuntimeCompositionPort &runtime_composition_port_;
  ApplyIdFactory apply_id_factory_;
  ApplyProgressObserver apply_progress_observer_;
  SuccessfulSettlementPreparation successful_settlement_preparation_;
  /// This machine's site facts: every component spec is derived with them.
  manyforge::deployment::SiteFacts site_facts_;
  FailureRecorder failure_recorder_;
  ManagerApplyFenceCoordinator fence_coordinator_;
  ManagerPlannedMaintenanceCoordinator &planned_maintenance_;
  ManagerApplyRuntimeConvergenceCoordinator runtime_coordinator_;
  ManagerSelectedRuntimeCompositionCoordinator runtime_composition_coordinator_;
  ManagerSelectedBundleTransitionCoordinator selected_bundle_coordinator_;
  ManagerApplyFenceReleaseCoordinator fence_release_coordinator_;
  std::optional<CapturedApplyInputs> captured_apply_inputs_;
  // Scheduling reference only. Intent, terminal and exact parent remain owned
  // by the existing journal/capture; no duplicate settlement result is cached.
  std::optional<manyforge::core::NamedApplyPublicationTransactionDTO>
      pending_settlement_;
  /// The Apply id (0: none) whose success is, or is about to be, journaled
  /// while its admission claim release has not completed (OD-387). Written
  /// only by the Apply lane under operation_mutex_; read lock-free.
  std::atomic<std::uint64_t> success_settlement_apply_id_{0U};
  std::mutex operation_mutex_;
  /// Memory-only: true while the Apply lane runs a step or a settlement
  /// retry, from before it takes operation_mutex_ until after it releases it.
  std::atomic<bool> step_in_progress_{false};
};

} // namespace manyforge::component_manager
