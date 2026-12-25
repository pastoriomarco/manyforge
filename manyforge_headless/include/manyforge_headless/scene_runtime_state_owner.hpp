#pragma once

#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/scene_transaction.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>

namespace manyforge::headless {

inline constexpr std::string_view kSceneRuntimeStateSnapshotApiVersion =
    "manyforge.scene_runtime_state.v2";
/// Process ceilings (OD-526 (2)): the most configured pose bindings (= the
/// observation keys the owner holds) and pose sources (= its observer
/// sessions) one Deployment may declare. Apply refuses a Deployment above
/// either; the owner's capacity is the configuration itself.
inline constexpr std::size_t kDefaultMaximumPoseObservationKeys = 4096U;
inline constexpr std::size_t kMaximumPoseObserverSessions =
    kDefaultMaximumPoseObservationKeys;

/// One scene-runtime-owner refusal: its typed problem. The classes and their
/// std::runtime_error family are the callers' contract; the Manager boundary
/// re-throws the problem under the code it reports.
class SceneRuntimeStateError : public std::runtime_error {
public:
  explicit SceneRuntimeStateError(manyforge::core::ValidationProblem problem)
      : std::runtime_error(manyforge::core::ProblemError(problem).what()),
        problem_(std::move(problem)) {}

  [[nodiscard]] const manyforge::core::ValidationProblem &problem() const noexcept {
    return problem_;
  }

private:
  manyforge::core::ValidationProblem problem_;
};

class SceneRuntimeStateConflictError final : public SceneRuntimeStateError {
public:
  using SceneRuntimeStateError::SceneRuntimeStateError;
};

enum class SceneInitializationState {
  kOpen,
  kClosed,
  kResetting,
  kSeeding,
  kReplaying,
  kFailed,
  kRetired,
};

[[nodiscard]] std::string_view
ToString(SceneInitializationState state) noexcept;

enum class PoseSourceQuality {
  kGood,
  kUnknown,
};

[[nodiscard]] std::string_view ToString(PoseSourceQuality quality) noexcept;

enum class PoseObservationDisposition {
  kApplyNow,
  kBuffered,
  kReplacedBuffered,
  kObservedOnly,
  kDuplicate,
};

[[nodiscard]] std::string_view
ToString(PoseObservationDisposition disposition) noexcept;

struct SceneRuntimeIdentity final {
  std::string retained_bundle_id;
  std::string graph_revision;
  std::uint64_t deployment_generation{};
  std::uint64_t program_generation{};
  std::uint64_t runtime_generation{};

  [[nodiscard]] bool valid() const noexcept;
  friend bool operator==(const SceneRuntimeIdentity &,
                         const SceneRuntimeIdentity &) = default;
};

struct PoseObservationKey final {
  std::string source_id;
  std::string object_id;
  std::string policy_id;

  [[nodiscard]] bool valid() const noexcept;
  friend bool operator==(const PoseObservationKey &,
                         const PoseObservationKey &) = default;
  friend bool operator<(const PoseObservationKey &left,
                        const PoseObservationKey &right) noexcept;
};

struct PoseSourceObservation final {
  PoseObservationKey key;
  std::string source_epoch;
  std::uint64_t source_epoch_order{};
  std::uint64_t source_sequence{};
  std::int64_t observed_at_ns{};
  std::int64_t expires_at_ns{};
  PoseSourceQuality payload_quality{PoseSourceQuality::kUnknown};
  bool eligible{};
  manyforge::content_identity::CanonicalValue payload;

  [[nodiscard]] bool valid() const noexcept;
  friend bool operator==(const PoseSourceObservation &,
                         const PoseSourceObservation &) = default;
};

struct PoseObservationAcceptance final {
  PoseObservationDisposition disposition;
  std::uint64_t initialization_generation;
  bool fresh;
};

struct PoseSourceLifetimeSnapshot final {
  PoseSourceObservation observation;
  bool fresh;
  bool buffered;
};

struct SceneInitializationCounters final {
  std::uint64_t closed{};
  std::uint64_t buffered{};
  std::uint64_t buffer_replaced{};
  std::uint64_t replayed{};
  std::uint64_t opened{};
  std::uint64_t failed{};
  std::uint64_t retired{};
  std::uint64_t stale_completion_rejected{};
};

/// The gripper signal of one loss (OD-499 (53) W2-2): sent without waiting,
/// then the host's answer.
enum class CarriedObjectLossSignal { kSent, kPublished, kNotApplicable, kFailed };

[[nodiscard]] std::string_view ToString(CarriedObjectLossSignal signal) noexcept;

/// One `scene.carried_object_lost` event, published for the operator alarm
/// (`on_grasp_lost.raise_alarm`). The last kMaximumCarriedObjectLossEvents are
/// kept. The Program reads the gripper's system signal, not this event.
struct CarriedObjectLossEvent final {
  std::string event_id;
  std::string scene_resource_id;
  manyforge::core::ErrorDTO error;
  std::string carried_object_attachment_id;
  std::string controllable_component_id;
  std::string command_target_id;
  /// The `on_grasp_lost` applied (all four fields): the attachment's, with
  /// alarm and Stop forced when the signal publication failed.
  manyforge::core::GraspLostResponseDTO on_grasp_lost;
  /// The typed publication error when the system signal could not be
  /// published; absent otherwise.
  std::optional<std::string> signal_error{};
  /// The gripper signal's state (absent: no signal was sent).
  std::optional<CarriedObjectLossSignal> signal{};
  /// The typed error of a carrier Stop that never reached the Kernel
  /// (OD-499 (53) W2-1); absent when it was accepted or not requested.
  std::optional<std::string> stop_error{};
  friend bool operator==(const CarriedObjectLossEvent &,
                         const CarriedObjectLossEvent &) = default;
};

/// A later answer to a recorded loss (OD-499 (53) W2-1, W2-2).
struct CarriedObjectLossSettlement final {
  /// The signal's answer; kFailed also forces the alarm and the Stop.
  std::optional<CarriedObjectLossSignal> signal{};
  std::optional<std::string> signal_error{};
  /// A carrier Stop the host refused or whose reply was lost.
  std::optional<std::string> stop_error{};
};
inline constexpr std::size_t kMaximumCarriedObjectLossEvents = 16U;

struct SceneRuntimeStateSnapshot final {
  std::uint64_t initialization_generation{};
  std::optional<std::string> initialization_token;
  SceneInitializationState state{SceneInitializationState::kOpen};
  bool deferred{};
  std::optional<SceneRuntimeIdentity> runtime_identity;
  std::string reason;
  std::optional<std::string> error;
  std::int64_t started_at_ns{};
  std::int64_t updated_at_ns{};
  std::optional<std::uint64_t> active_replay_id;
  SceneInitializationCounters counters;
  std::vector<PoseSourceLifetimeSnapshot> pose_sources;
  std::vector<CarriedObjectLossEvent> carried_object_losses{};
};

struct SceneReplayBatch final {
  std::uint64_t initialization_generation;
  std::string initialization_token;
  std::uint64_t replay_id;
  std::vector<PoseSourceObservation> observations;
};

enum class SceneRuntimePoseApplicationStatus {
  kNotRequested,
  kDeferredBeforePlanning,
  kDeferredBetweenNodes,
  kBuffered,
  kCommitted,
  kAlreadyApplied,
  kSkippedAttached,
  /// A same-origin observation repeats the exact pose already in the scene:
  /// no transaction was submitted, so the carried projection revision is the
  /// unchanged current one.
  kUnchanged,
};

[[nodiscard]] std::string_view
ToString(SceneRuntimePoseApplicationStatus status) noexcept;

/// Whether the caller's retained application of its latest observation is a
/// success that the before-planning latch accepts as planning evidence. An
/// unchanged sample is a success without a scene commit.
[[nodiscard]] bool SceneRuntimePoseApplicationRetainsPlanningEvidence(
    SceneRuntimePoseApplicationStatus status) noexcept;

/// Translation and rotation between two poses.
struct SceneRuntimePoseDistance final {
  double translation_m{};
  double rotation_rad{};
};

/// One actual attachment holder, including its ManyForge target and validated
/// model gripper base link.
struct SceneRuntimePoseHolder final {
  manyforge::core::ControllableComponentId controllable_component_id;
  manyforge::core::CommandTargetId command_target_id;
  std::string gripper_link;
  friend bool operator==(const SceneRuntimePoseHolder &,
                         const SceneRuntimePoseHolder &) = default;
};

/// Rigid body used as the relative observation reference.
struct SceneRuntimeMeasuredBody final {
  std::string entity;
  std::string link;
  friend bool operator==(const SceneRuntimeMeasuredBody &,
                         const SceneRuntimeMeasuredBody &) = default;
};

/// Read-only offset facts exposed beside the matching live pose-source row.
/// `measured_against` is either a measured body or the literal "cell frame".
struct SceneRuntimePoseMeasurement final {
  std::optional<SceneRuntimePoseHolder> holder;
  std::variant<std::string, SceneRuntimeMeasuredBody> measured_against;
  std::optional<std::string> source_header_frame_id;
  manyforge::core::ComponentSceneFrameRefDTO frame;
  manyforge::core::Pose3DTO current_offset;
  std::optional<manyforge::core::Pose3DTO> baseline_offset;
  std::optional<SceneRuntimePoseDistance> drift;

  friend bool operator==(const SceneRuntimePoseMeasurement &,
                         const SceneRuntimePoseMeasurement &) = default;
};

struct SceneRuntimePoseApplicationResult final {
  SceneRuntimePoseApplicationStatus status;
  std::optional<manyforge::core::RequestKey> scene_request_key;
  std::optional<manyforge::core::ProjectionRevisionDTO> projection_revision;
  std::optional<manyforge::core::SceneUpdateStatusDTO> update_status;
  std::optional<SceneRuntimePoseMeasurement> pose_measurement;

  [[nodiscard]] bool valid() const noexcept;
  friend bool operator==(const SceneRuntimePoseApplicationResult &,
                         const SceneRuntimePoseApplicationResult &) = default;
};

/// One binding an observer session declares (sorted by object and policy).
struct PoseObserverBinding final {
  std::string object_id;
  std::string policy_id;
  bool eligible{};

  friend bool operator==(const PoseObserverBinding &,
                         const PoseObserverBinding &) = default;
  friend bool operator<(const PoseObserverBinding &left,
                        const PoseObserverBinding &right) noexcept {
    return std::tie(left.object_id, left.policy_id) <
           std::tie(right.object_id, right.policy_id);
  }
};

/// One open observer session of a pose source, scoped to one runtime.
struct PoseObserverSession final {
  SceneRuntimeIdentity runtime_identity;
  std::string source_epoch;
  std::uint64_t source_epoch_order{};
  std::vector<PoseObserverBinding> bindings;
};

/// The retained answer of one admitted observation: an exact repeat is
/// answered from it; its application is written back only while it is
/// current (`StorePoseReplayIfCurrent`).
struct PoseObservationReplay final {
  SceneRuntimeIdentity runtime_identity;
  std::uint64_t requested_lifetime_ns{};
  PoseSourceObservation observation;
  PoseObservationAcceptance acceptance;
  std::optional<SceneRuntimePoseApplicationResult> application;
  std::optional<std::uint64_t> publication_generation;
};

/// One configured pose binding of the active bundle's pose-source rows.
struct ConfiguredPoseBinding final {
  PoseObservationKey key;
  bool eligible{};
  friend bool operator==(const ConfiguredPoseBinding &,
                         const ConfiguredPoseBinding &) = default;
};

/// One configured joint-state row of the active bundle's pose sources.
struct ConfiguredJointStateSource final {
  std::string source_id;
  std::string object_id;
  std::string policy_id;
  std::string topic;
  friend bool operator==(const ConfiguredJointStateSource &,
                         const ConfiguredJointStateSource &) = default;
};

/// The active bundle's pose-source configuration as the owner keeps it.
struct ConfiguredPoseSourceSet final {
  std::vector<ConfiguredPoseBinding> bindings;
  std::vector<ConfiguredJointStateSource> joint_states;
};

/// The `viewer_pose_sessions` value of one owner state, numbered by the
/// owner (the status board keeps the newest number, OD-302).
struct PoseObserverSessionsView final {
  std::uint64_t read_sequence{};
  std::optional<SceneRuntimeIdentity> runtime_identity;
  struct Row final {
    std::string source_id;
    std::string source_epoch;
    std::uint64_t source_epoch_order{};
  };
  std::vector<Row> sessions;
};

/// Why an observer open was refused (the Manager maps each to its code).
enum class PoseObserverOpenRefusal {
  kIdentityChanged,
  /// A requested source or binding is not in the active configuration (the
  /// offender is `PoseObserverOpenResult::unconfigured`).
  kNotConfigured,
  kRequestConflict,
  kEpochExhausted,
  kWriterConflict,
};

struct PoseObserverOpenRequest final {
  SceneRuntimeIdentity expected_runtime_identity;
  std::string source_id;
  std::string source_epoch;
  std::vector<PoseObserverBinding> bindings;
};

struct PoseObserverOpenResult final {
  std::optional<PoseObserverOpenRefusal> refusal;
  /// With `kNotConfigured`: the first requested binding the configuration
  /// does not carry.
  PoseObservationKey unconfigured;
  /// When opened: the runtime, the session's epoch order and the sessions
  /// value to publish.
  SceneRuntimeIdentity runtime_identity{};
  std::uint64_t source_epoch_order{};
  PoseObserverSessionsView sessions{};
};

/// The active policy bundle's facts for one observation, read by the caller
/// (absent while no bundle is active).
struct PosePolicyBundleFacts final {
  std::string retained_bundle_id;
  std::string graph_revision;
  std::string apply_policy;
};

struct PoseSessionObservationRequest final {
  SceneRuntimeIdentity expected_runtime_identity;
  PoseObservationKey key;
  std::string source_epoch;
  std::uint64_t source_sequence{};
  std::uint64_t lifetime_ns{};
  PoseSourceQuality payload_quality{PoseSourceQuality::kUnknown};
  bool eligible{};
  manyforge::content_identity::CanonicalValue payload;
  /// The caller's clock at receipt; used for a new observation only.
  std::int64_t observed_at_ns{};
  std::optional<PosePolicyBundleFacts> policy_bundle;
};

/// Why a session observation was refused (the Manager maps each to its code).
enum class PoseSessionObservationRefusal {
  kIdentityChanged,
  kSessionStale,
  kNotDeclared,
  kRequestConflict,
  kExpiryInvalid,
  /// No exact current policy bundle (an internal invariant breach).
  kPolicyBundleMismatch,
};

struct PoseSessionObservationResult final {
  std::optional<PoseSessionObservationRefusal> refusal;
  /// When admitted: a copy of the retained replay record.
  std::optional<PoseObservationReplay> replay;
};

/// The owner state with the observer sessions, replays and provider origins,
/// read in one hold: a source's latest observation and its replay belong
/// together.
struct PoseSessionState final {
  SceneRuntimeStateSnapshot owner;
  std::map<std::string, PoseObserverSession> sessions;
  std::map<PoseObservationKey, PoseObservationReplay> replays;
  std::map<PoseObservationKey, manyforge::core::SceneObjectProviderEvidenceDTO>
      provider_origins;
};

/// One numbered read for the `scene_runtime` section: the owner state, the
/// current runtime's replays that carry a pose measurement, and the
/// configured joint states.
/// What a scene-runtime read reflects (OD-497 (20) M5): the owner's change
/// revision (it rises with every mutating call) and the earliest expiry of
/// a source that was fresh, after which the value differs by time alone.
struct SceneRuntimeChangeMark final {
  std::uint64_t change_revision{};
  std::optional<std::int64_t> fresh_until_ns;
};

struct SceneRuntimeRead final {
  std::uint64_t read_sequence{};
  SceneRuntimeChangeMark change;
  SceneRuntimeStateSnapshot snapshot;
  std::map<PoseObservationKey, PoseObservationReplay> measured_replays;
  std::vector<ConfiguredJointStateSource> joint_states;
};

/// One non-real-time logical-scene/runtime owner state machine.
///
/// This owner only commits bounded state and returns immutable work batches.
/// Callers perform backend reset, authored-scene seed, and pose application
/// after its lock is released, then report the exact generation/token/batch
/// completion. A stale completion cannot open a newer runtime generation.
class SceneRuntimeStateOwner final {
public:
  using Clock = std::function<std::int64_t()>;
  using TokenFactory = std::function<std::string()>;

  SceneRuntimeStateOwner(Clock clock, TokenFactory token_factory);

  /// Establishes the already-durable active runtime after external bootstrap.
  /// It is allowed exactly once before any candidate initialization starts.
  void EstablishOpenRuntime(SceneRuntimeIdentity identity,
                            std::uint64_t initialization_generation,
                            std::string reason);

  /// Idempotently advances the open projection to an externally finalized
  /// Apply result. The logical-scene owner has already completed its durable
  /// transition, so this performs no reset, seed, replay, or robot effect.
  /// A stale or conflicting generation is rejected.
  [[nodiscard]] bool
  AdoptFinalizedOpenRuntime(SceneRuntimeIdentity identity,
                            std::uint64_t initialization_generation,
                            std::string reason);

  /// Internal Manager transition after exact observer retirement, before any
  /// replacement Open. Clears only that source's retained poses in the exact
  /// already-open runtime; never resets Scene or an initialization/replay.
  void RetirePoseSource(const SceneRuntimeIdentity &expected_runtime_identity,
                        std::string_view source_id);

  [[nodiscard]] std::string BeginInitialization(SceneRuntimeIdentity candidate,
                                                bool deferred,
                                                std::string reason);
  void PrepareReset(std::string_view token, std::string reason);
  void MarkSeeded(std::string_view token);
  [[nodiscard]] SceneReplayBatch BeginReplay(std::string_view token);
  void CompleteReplay(const SceneReplayBatch &batch, std::size_t applied_count);
  void FailReplay(const SceneReplayBatch &batch, std::string error);
  void FailInitialization(std::string_view token, std::string error);
  void Retire(std::string_view token, std::string reason);

  [[nodiscard]] PoseObservationAcceptance
  ObservePose(PoseSourceObservation observation,
              std::string_view apply_policy = {});

  /// Appends one loss event, dropping the oldest beyond the bound.
  void RecordCarriedObjectLoss(CarriedObjectLossEvent event);
  /// Applies a later answer to the kept loss `event_id` (memory only, one
  /// owner lock); false when it is no longer kept.
  bool SettleCarriedObjectLoss(std::string_view event_id,
                               const CarriedObjectLossSettlement &settlement);

  [[nodiscard]] SceneRuntimeStateSnapshot Snapshot() const;

  // Observer sessions, observation replays and provider origins: scoped to
  // the runtime identity this owner holds, so they are checked and changed
  // under its one lock.

  /// The Manager's runtime publication: establishes the open runtime when
  /// none is (EstablishOpenRuntime), else adopts the finalized one
  /// (AdoptFinalizedOpenRuntime). Returns the observer sessions value when
  /// the runtime was established or changed (a change clears the sessions
  /// and replays).
  [[nodiscard]] std::optional<PoseObserverSessionsView>
  EstablishOrAdoptFinalizedOpenRuntime(SceneRuntimeIdentity identity,
                                       std::uint64_t initialization_generation,
                                       std::string reason);

  /// Opens (or re-opens idempotently) the observer session of one pose
  /// source on the exact current runtime.
  [[nodiscard]] PoseObserverOpenResult
  OpenPoseObserver(const PoseObserverOpenRequest &request);

  /// Admits one observation of an open session: an exact repeat returns its
  /// retained replay; a new one is observed (ObservePose) and retained.
  /// Throws as ObservePose for an observation the pose records refuse.
  [[nodiscard]] PoseSessionObservationResult
  ObserveSessionPose(const PoseSessionObservationRequest &request);

  /// Whether `record` is still the retained replay of its key, of the open
  /// session and the current runtime it was admitted for.
  [[nodiscard]] bool PoseReplayIsCurrent(const PoseObservationReplay &record) const;

  /// Stores `record` as its key's replay when it is current; false if not.
  bool StorePoseReplayIfCurrent(const PoseObservationReplay &record);

  [[nodiscard]] PoseSessionState ReadPoseSessions() const;

  /// Replaces the configured pose sources with the active bundle's, in the
  /// caller's order (`order` rises with each bundle change; an older one is
  /// ignored), drops provider origins of bindings no longer configured
  /// eligible, and ends the sessions (with their replays and poses) of a
  /// source or binding the new configuration no longer carries.
  /// The configuration is the owner's capacity: every observation key is a
  /// configured binding and every session a configured source.
  void ConfigurePoseSources(std::uint64_t order, ConfiguredPoseSourceSet sources);

  /// Keeps `evidence` as the provider origin of `key` when `key` is a
  /// configured binding with this eligibility.
  void RetainPoseProviderOrigin(
      const PoseObservationKey &key, bool eligible,
      manyforge::core::SceneObjectProviderEvidenceDTO evidence);

  [[nodiscard]] SceneRuntimeRead ReadSceneRuntime() const;
  /// True when a read now would differ from the read that gave `mark`: a
  /// mutating call since, or a fresh source's expiry passed.
  [[nodiscard]] bool SceneRuntimeChangedSince(const SceneRuntimeChangeMark &mark) const;

private:
  struct PoseRecord final {
    PoseSourceObservation observation;
    bool buffered{};
  };

  [[nodiscard]] std::int64_t Now() const;
  void EstablishOpenRuntimeLocked(SceneRuntimeIdentity identity,
                                  std::uint64_t initialization_generation,
                                  std::string reason, std::int64_t now);
  [[nodiscard]] bool
  AdoptFinalizedOpenRuntimeLocked(SceneRuntimeIdentity identity,
                                  std::uint64_t initialization_generation,
                                  std::string reason, std::int64_t now);
  [[nodiscard]] PoseObservationAcceptance
  ObservePoseLocked(PoseSourceObservation observation,
                    std::string_view apply_policy, std::int64_t now);
  [[nodiscard]] SceneRuntimeStateSnapshot SnapshotLocked(std::int64_t now) const;
  [[nodiscard]] PoseObserverSessionsView SessionsViewLocked() const;
  [[nodiscard]] bool PoseReplayIsCurrentLocked(const PoseObservationReplay &record) const;
  /// The first of `bindings` the configuration does not carry for
  /// `source_id` (a declared eligibility must be configured eligible).
  [[nodiscard]] std::optional<PoseObservationKey>
  FirstUnconfiguredBindingLocked(
      std::string_view source_id,
      const std::vector<PoseObserverBinding> &bindings) const;
  void RequireCurrentTokenLocked(std::string_view token);
  void RestoreReplayLocked(const SceneReplayBatch &batch);

  Clock clock_;
  TokenFactory token_factory_;
  mutable std::mutex mutex_;
  std::uint64_t initialization_generation_{};
  std::optional<std::string> initialization_token_;
  SceneInitializationState state_{SceneInitializationState::kOpen};
  bool deferred_{};
  std::optional<SceneRuntimeIdentity> runtime_identity_;
  std::string reason_{"startup"};
  std::optional<std::string> error_;
  std::int64_t started_at_ns_{};
  std::int64_t updated_at_ns_{};
  std::uint64_t next_replay_id_{};
  std::optional<std::uint64_t> active_replay_id_;
  std::optional<std::string> active_replay_digest_;
  SceneInitializationCounters counters_;
  std::map<PoseObservationKey, PoseRecord> pose_records_;
  std::vector<CarriedObjectLossEvent> carried_object_losses_;
  std::map<std::string, PoseObserverSession> pose_observer_sessions_;
  std::map<PoseObservationKey, PoseObservationReplay> pose_observation_replays_;
  ConfiguredPoseSourceSet configured_pose_sources_;
  std::uint64_t configured_pose_sources_order_{};
  std::map<PoseObservationKey, manyforge::core::SceneObjectProviderEvidenceDTO>
      pose_provider_origins_;
  // Number the reads of the two status sections built from this owner.
  mutable std::uint64_t pose_sessions_read_sequence_{};
  mutable std::uint64_t scene_runtime_read_sequence_{};
  // Rises under mutex_ with every mutating call (SceneRuntimeChangedSince).
  std::uint64_t change_revision_{};
};

[[nodiscard]] manyforge::content_identity::CanonicalValue
SceneRuntimeStateValue(const SceneRuntimeStateSnapshot &snapshot);

/// The `viewer_pose_sessions` section value.
[[nodiscard]] manyforge::content_identity::CanonicalValue
PoseObserverSessionsValue(const PoseObserverSessionsView &view);

} // namespace manyforge::headless
