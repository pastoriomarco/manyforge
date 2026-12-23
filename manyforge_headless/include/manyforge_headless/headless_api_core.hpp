#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_headless/applied_program_projection.hpp>
#include <manyforge_headless/assistant_mode_projection.hpp>
#include <manyforge_headless/event_historian.hpp>
#include <manyforge_headless/node_environment_projection.hpp>
#include <manyforge_headless/operator_alarm_owner.hpp>
#include <manyforge_headless/runtime_snapshot.hpp>
#include <manyforge_headless/source_model_projection.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless {

inline constexpr std::string_view kHeadlessApiMutationResponseSchemaVersion =
    "manyforge.headless_api_mutation_response.v1";
inline constexpr std::string_view kViewerModelAssetSchemaVersion =
    "manyforge.viewer_model_asset.v1";
inline constexpr std::string_view kSourceModelContextSchemaVersion =
    "manyforge.source_model_context.v1";
inline constexpr std::string_view kAssistantModeContextSchemaVersion =
    "manyforge.assistant_mode_context.v1";
inline constexpr std::size_t kMaximumViewerModelResourceUriBytes = 4096U;
/// The existing execution response envelope bound also covers its current
/// runtime-fault snapshot. Per-field owner contracts remain independently checked.
inline constexpr std::size_t kMaximumRuntimeFaultSnapshotBytes =
    manyforge::core::kMaximumCellAdmissionJsonResponseBytes;
/// The event stream's frame bound (`execution_event_stream.v6`) also bounds
/// the operations table it carries.
inline constexpr std::size_t kMaximumOperationTableBytes = 4U * 1024U * 1024U;
inline constexpr std::string_view kAlarmSourceRefreshSchemaVersion =
    "manyforge.alarm_source_refresh.v1";
/// Alarm-source currency. Source health, the scene adapter and
/// the active resource registry that decide motion-attention reconciliation
/// are re-evaluated by `RefreshAlarmSources` at most once per period R; the
/// execution event pump calls it on every pump iteration.
inline constexpr std::int64_t kAlarmSourceRefreshPeriodNs = 250'000'000;
/// How long a component that went offline must be back before its alarm
/// returns: one that flaps faster is one occurrence.
inline constexpr std::int64_t kComponentBackOnlineNs = 10'000'000'000;
/// Bound C on the age of the last completed alarm-source refresh. A read of
/// the motion-attention projection that finds the refresh older than C names
/// owner health `operator_alarm_source_refresh_overdue`, so the projection
/// reports not-reconciled (a new generation) instead of silently old facts.
inline constexpr std::int64_t kAlarmSourceCurrencyBoundNs = 2'000'000'000;
inline constexpr std::string_view kAlarmSourceRefreshOverdueHealthCode =
    "operator_alarm_source_refresh_overdue";

class HeadlessApiOwnerLock;

/// Immutable byte view into one exact active retained viewer product.
///
/// The shared model keeps the selected immutable closure alive after the core
/// mutex is released and even if a later request observes a new Apply. The
/// view carries its original bundle/product identities, so a response can
/// never relabel old bytes as the successor selection.
class ViewerModelAsset final {
public:
  ViewerModelAsset(const ViewerModelAsset &) = default;
  ViewerModelAsset &operator=(const ViewerModelAsset &) = default;
  ViewerModelAsset(ViewerModelAsset &&) noexcept = default;
  ViewerModelAsset &operator=(ViewerModelAsset &&) noexcept = default;
  ~ViewerModelAsset() = default;

  [[nodiscard]] std::string_view asset_kind() const noexcept {
    return resource_index_.has_value() ? "resource" : "urdf";
  }
  [[nodiscard]] std::string_view cell_id() const noexcept { return cell_id_; }
  [[nodiscard]] std::string_view graph_revision() const noexcept {
    return graph_revision_;
  }
  [[nodiscard]] const manyforge::core::RetainedBundleId &
  retained_bundle_id() const noexcept {
    return model_->query().retained_bundle_id;
  }
  [[nodiscard]] const manyforge::core::ProductId &product_id() const noexcept {
    return model_->query().product_id;
  }
  [[nodiscard]] const manyforge::core::ProductContractId &
  product_contract_id() const noexcept {
    return model_->product_contract_id();
  }
  [[nodiscard]] const manyforge::core::ProductContractRevision &
  product_contract_revision() const noexcept {
    return model_->product_contract_revision();
  }
  [[nodiscard]] const manyforge::core::ContentDigest &
  viewer_model_revision() const noexcept {
    return viewer_model_revision_;
  }
  [[nodiscard]] std::optional<std::string_view> logical_uri() const noexcept {
    if (!resource_index_.has_value()) {
      return std::nullopt;
    }
    return model_->resources()[*resource_index_].logical_uri();
  }
  [[nodiscard]] std::string_view media_type() const noexcept {
    if (!resource_index_.has_value()) {
      return model_->urdf_artifact_ref().media_type;
    }
    return model_->resources()[*resource_index_].media_type();
  }
  [[nodiscard]] std::uint64_t byte_size() const noexcept {
    if (!resource_index_.has_value()) {
      return model_->urdf_artifact_ref().byte_size;
    }
    return model_->resources()[*resource_index_].byte_size();
  }
  [[nodiscard]] const manyforge::core::ContentDigest &
  content_digest() const noexcept {
    if (!resource_index_.has_value()) {
      return model_->urdf_artifact_ref().content_digest;
    }
    return model_->resources()[*resource_index_].content_digest();
  }
  [[nodiscard]] std::string_view bytes() const noexcept {
    if (!resource_index_.has_value()) {
      return model_->urdf_bytes();
    }
    return model_->resources()[*resource_index_].bytes();
  }

private:
  ViewerModelAsset(
      std::shared_ptr<const manyforge::deployment::VerifiedRetainedViewerModel>
          model,
      std::string cell_id, std::string graph_revision,
      manyforge::core::ContentDigest viewer_model_revision,
      std::optional<std::size_t> resource_index)
      : model_(std::move(model)), cell_id_(std::move(cell_id)),
        graph_revision_(std::move(graph_revision)),
        viewer_model_revision_(std::move(viewer_model_revision)),
        resource_index_(resource_index) {}

  std::shared_ptr<const manyforge::deployment::VerifiedRetainedViewerModel>
      model_;
  std::string cell_id_;
  std::string graph_revision_;
  manyforge::core::ContentDigest viewer_model_revision_;
  std::optional<std::size_t> resource_index_;

  friend class HeadlessApiCore;
};

struct HeadlessApiCoreConfig final {
  std::filesystem::path install_root;
  std::filesystem::path artifact_root;
  std::filesystem::path node_catalog_path;
  std::filesystem::path node_environment_manifest_path;
  std::filesystem::path alarm_catalog_path;
  /// Directory holding the History store (``history.v<N>.sqlite3``).
  std::filesystem::path historian_directory;
  std::string cell_id;
  /// Headless's role text (``headless``); the base of its sub-role ids
  /// until P-1 maps each of them to a role.
  std::string owner_id;
  /// ``A``: 16 lowercase hex characters, handed over at launch.
  std::string application_start_id;
  RuntimeSnapshotFreshnessPolicy freshness_policy;
  std::size_t historian_queue_capacity{kDefaultHistorianQueueCapacity};
  /// The Manager run root, where the Manager serves History
  /// (`manager-history.sock`, S1.10b, OD-416 D4): Headless's records,
  /// queries, health and disk signals go there.
  std::filesystem::path history_socket_root{};
  /// A test's own store in place of the Manager's (test code only; the
  /// product never sets it).
  std::function<std::shared_ptr<IRetainedHistoryStore>()> history_store_for_test{};
};

struct HeadlessApiCoreClocks final {
  /// UTC nanoseconds since the epoch (History's and the alarms' UTC times).
  std::function<std::int64_t()> wall_time_ns;
  std::function<std::int64_t()> monotonic_time_ns;
};

/// C++ semantic core hosted by the independently restartable FastAPI process.
/// HTTP and CLI layers consume canonical values and cannot instantiate an
/// alternate alarm reducer or historian.
class HeadlessApiCore final {
  // Tests wait for the History writer to be idle before reading History.
  friend class HeadlessApiCoreTestAccess;

public:
  explicit HeadlessApiCore(
      HeadlessApiCoreConfig config,
      HeadlessApiCoreClocks clocks = HeadlessApiCoreClocks{});
  ~HeadlessApiCore();

  HeadlessApiCore(const HeadlessApiCore &) = delete;
  HeadlessApiCore &operator=(const HeadlessApiCore &) = delete;

  [[nodiscard]] manyforge::content_identity::CanonicalValue RuntimeSnapshot();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  NodeEnvironmentProjection();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  SourceModelProjection();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  SourceModelContext();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AssistantModeContext(std::string_view mode_id);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AppliedProgramSelection();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  LookupComponentFrame(const manyforge::content_identity::CanonicalValue &request);
  /// Derived executable/non-executable status of the active Applied Program.
  /// For a non-executable Program it carries the preserved authored Program
  /// and the named unresolved references; it never carries a binding.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AppliedProgramStatus();
  /// The committed Scenario activation Manager currently publishes: its
  /// publication generation and Apply (identity and record digest), the
  /// authored Program (null when the Scenario has none) and its Scenario
  /// origin, all read from one Manager source snapshot.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  CommittedScenarioActivation();
  [[nodiscard]] ViewerModelAsset ViewerModelUrdf();
  [[nodiscard]] ViewerModelAsset
  ViewerModelResource(std::string_view expected_retained_bundle_id,
                      std::string_view logical_uri);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AssistantModeIndex();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AssistantModeProjection(std::string_view mode_id);
  [[nodiscard]] manyforge::content_identity::CanonicalValue AlarmSnapshot(
      std::optional<std::size_t> limit = 32U,
      const std::set<AlarmLifecycleState> &states = {},
      AlarmSnapshotOrdering ordering = AlarmSnapshotOrdering::kDefault);
  [[nodiscard]] manyforge::content_identity::CanonicalValue AlarmMetrics();
  /// The generation-fenced motion-attention projection the native Kernel
  /// evaluates at admission (`manyforge.operator_alarm_motion_attention.v4`).
  /// Reads the alarm owner's published projection without the core
  /// coordination lock and without refreshing sources; its currency is
  /// bounded by `kAlarmSourceCurrencyBoundNs` instead.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  OperatorAlarmMotionAttention();
  /// Re-evaluate the alarm sources (runtime health, scene, active resource
  /// registry) when the last completed refresh is at least
  /// `kAlarmSourceRefreshPeriodNs` old; otherwise return without the core
  /// lock. Reports whether it refreshed and the current refresh time.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  RefreshAlarmSources();
  /// OD-216: applies one frame of the Manager's status stream to the one
  /// mirror (the stream's follower thread only; no core lock). Returns
  /// `{control_changed, scene_change, tick_advanced, viewer_changed}`;
  /// throws `ManagerStatusStreamError` for an `error` or invalid frame.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ApplyManagerStatusFrame(std::string_view frame);
  /// The status subscription ended: the Manager is not answering at once.
  /// Returns true when it was connected.
  bool MarkManagerStatusDisconnected();
  /// The viewer's scene-runtime payload and pose sessions while the Manager
  /// answers (no core lock).
  [[nodiscard]] std::optional<std::pair<std::string, std::string>>
  ViewerPoseSources() const;

  /// Current committed History watermark, as canonical JSON.
  [[nodiscard]] std::optional<std::string> HistoryWatermark() const;
  /// The logical scene's active projection revision (canonical JSON) from
  /// the mirror's last valid value, whatever its freshness (no core lock;
  /// OD-378).
  [[nodiscard]] std::optional<std::string> LogicalSceneActiveProjection() const;
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AcknowledgeAlarm(std::string condition_id, std::string activation_id,
                   std::uint64_t expected_record_revision,
                   AlarmCallerAttribution caller,
                   std::optional<std::string> reason, bool confirmed);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AcknowledgeAllAlarms(std::vector<AlarmAcknowledgementMember> members,
                       std::uint64_t expected_generation,
                       AlarmCallerAttribution caller,
                       std::optional<std::string> reason, bool confirmed);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  HistoryPage(const HistorianQuery &query);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  HistoryQueryPage(const HistorianQuery &query, bool full_records = false);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  HistoryDiscovery(const std::string &kind, const std::string &after,
                   std::size_t limit,
                   const std::optional<std::string> &application_start_id = std::nullopt);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  HistoryCapturePage(std::optional<std::uint64_t> before_capture_id,
                     std::size_t limit);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  HistoryDetail(std::uint64_t sequence);
  /// The record of one `event_id` (OD-547 (1)), as HistoryDetail.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  HistoryEvent(const std::string &event_id);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  RecordClientIncident(std::string incident_id, std::string incident_kind,
                       std::string phase,
                       std::optional<std::uint64_t> control_session_number,
                       std::string client_incarnation, std::string source_label,
                       std::string reason_code, std::uint64_t occurrence_count,
                       std::optional<std::uint64_t> maximum_delay_ns,
                       std::uint64_t first_observed_ns,
                       std::uint64_t last_observed_ns,
                       std::map<std::string, std::string> causal_context = {});
  /// C25, OD-549 (9): one source's requests rejected at Headless's edge in
  /// one closed window (`requests_rejected` under `manyforge.headless`,
  /// WARN): the source's client address (none: the "other sources" entry),
  /// the window's start and end (wall ns), the count and the window's first
  /// rejection whole as it was answered (no reference: edge rejections are
  /// not recorded one by one). Memory work under the core lock; the record
  /// is written behind.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  RecordRequestRejections(std::optional<std::string> source,
                          std::uint64_t window_start_ns,
                          std::uint64_t window_end_ns, std::uint32_t count,
                          manyforge::content_identity::CanonicalValue first_rejection);
  /// OD-550 (7), OD-591 Q-13: one History export run (the export route's first
  /// page), recorded as `history_exported` under `manyforge.headless` (class 3,
  /// INFO): the run's filters (`filters`: up to 32 `{name, value}` texts) and
  /// the request's caller (`caller`, the ManagerHistoryCaller members, when
  /// known). Memory work under the core lock; the record is written behind.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  RecordHistoryExport(manyforge::content_identity::CanonicalValue record);
  [[nodiscard]] manyforge::content_identity::CanonicalValue HistorianHealth();
  /// Startup-only launcher evidence, committed before a pending file is finalized.
  /// Never opens or imports an archived owner journal.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AppendWorkbenchPreviousSessionReport(manyforge::content_identity::CanonicalValue report);
  /// Register only the current predecessor with the existing alarm owner.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ObserveWorkbenchPreviousSessionReport(manyforge::content_identity::CanonicalValue report);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  CommitProgramModelAttempt(manyforge::content_identity::CanonicalValue record);
  /// One finished component action, Program Reset terminal, Program
  /// node attempt (stamped at its end on the Runner's clocks) or scene change
  /// outside a Program node
  /// (`manyforge.activity_event.v2`): `component_action_finished` under the
  /// component's id, `program_reset_finished` under `manyforge.program_runner` (OD-305),
  /// `program_node_attempt_finished` under `manyforge.program_runner` (WARN
  /// when failed, else INFO) and `scene_change_finished` under
  /// `manyforge.scene` (OD-375, OD-378). The record keeps its error whole;
  /// an error without a reference gets Headless's next one, written as the
  /// record's top-level `error_reference` and returned as `reference` when
  /// recorded (OD-547 (1), OD-549 (4)).
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  RecordActivity(manyforge::content_identity::CanonicalValue record);
  void SetOperationRoomWake(std::function<void()> wake) {
    historian_.SetOperationRoomWake(std::move(wake));
  }
  [[nodiscard]] std::uint64_t CommittedOperationSequence() const noexcept {
    return historian_.CommittedOperationSequence();
  }
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  IngestOperationEvent(
      std::uint64_t source_sequence,
      std::string record_kind, std::optional<std::string> request_key,
      std::optional<std::uint64_t> operation_id,
      std::optional<std::uint64_t> operation_revision,
      std::int64_t occurred_at_ns, std::int64_t occurred_at_utc_ns,
      manyforge::content_identity::CanonicalValue journal_payload,
      std::string payload_digest);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  CompleteOperationEventSnapshot(std::uint64_t through_source_sequence);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  MarkOperationEventSourceUnknown();
  /// OD-205 (b): the operation alarms (motion fault, runtime collision,
  /// lost measured state) are raised and cleared from the event stream's
  /// `operations` table, read from Kernel memory (level reading). Returns
  /// `{changed}`. A table that lists fewer entries than it counts, or an
  /// entry without its alarm facts, keeps the present alarms and marks the
  /// operation source not fully read (quality unknown).
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ObserveOperationTable(manyforge::content_identity::CanonicalValue operations);
  /// Observe the bounded current native-owner fault facts. A Runner loss
  /// clears when its fact ends; the others remain active for this Workbench
  /// lifetime, including across reconnects.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ObserveRuntimeFaultConditions(
      manyforge::content_identity::CanonicalValue current_runtime_faults);
  /// OD-247/OD-248: the operator alarm for component faults. `faults` is
  /// the list of the components whose published state shows a fault (the
  /// simulators left out), each `{component_id, fault}`. One alarm per
  /// component, raised on its fault and returned to normal when the fault
  /// ends; a changed code while the fault lasts returns the earlier
  /// occurrence and raises a new one. Submits on edges only; returns
  /// `{changed}`. A complete `component_states` snapshot, each
  /// `{component_id, lifecycle, reason, stop?}`, also observes data-exchange
  /// peer conditions, e-stops (`stop`, the published stop without its times:
  /// raised while it is there) and an enabled component that goes offline
  /// unasked (returned once it was back for kComponentBackOnlineNs, so a
  /// flapping one stays one occurrence).
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ObserveComponentFaults(
      manyforge::content_identity::CanonicalValue faults,
      std::optional<manyforge::content_identity::CanonicalValue>
          component_states = std::nullopt);
  /// OD-215, for the disk check's own thread: History's "queue full" level
  /// and whether its loss episode's cause is a full disk
  /// (`{queue_full, storage_full}`). Deliberately outside the core lock: it
  /// takes only History's writer lock, which is never held across a write.
  [[nodiscard]] manyforge::content_identity::CanonicalValue HistoryDiskSignals();
  /// OD-215: raise (`active`, with the details fixed at entry) or clear the
  /// cell's `manyforge.runtime.disk_cannot_keep_records` alarm. Memory work
  /// under the core lock; an unchanged condition is not resubmitted.
  /// Returns `{changed}`.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ObserveDiskRecordsCondition(manyforge::content_identity::CanonicalValue condition);
  /// Internal accepted Program source; absence/owner replacement never clears an occurrence.
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ObserveProgramFailureCondition(manyforge::content_identity::CanonicalValue condition);
  void Shutdown();

private:
  class PackageRootDescriptor;

  struct AdapterCursor final {
    std::string source_id;
    std::string domain;
    std::string adapter_id;
    std::string source_epoch;
    std::uint64_t source_epoch_order{};
    std::uint64_t source_sequence{};
    std::string last_condition_fingerprint;
    std::optional<AlarmConditionUpdate> last_update;
  };

  [[nodiscard]] HeadlessRuntimeSnapshot RefreshLocked();
  /// OD-529: raises the Manager's fault alarm once its status section
  /// carries `fault` (follower thread; memory work under the core lock).
  void ObserveManagerFault();
  /// The Headless products of one Manager publication (OD-640): its
  /// retained bundle is its run-start object's one verification; the viewer
  /// model and source model are read from it once, outside the core lock;
  /// the assistant mode projections are made from it. Replaced, never
  /// carried over, when the publication changes. Under the core mutex.
  struct PublicationAssets;
  /// A publication product a read needs and its assets lack: built outside
  /// the core lock (BuildPublicationProduct), then installed while that
  /// publication is still the one read.
  struct PublicationProductMissing;
  struct PublicationProduct;
  /// The current publication's assets (a new publication starts empty);
  /// RunStartMissing when its run-start object is not built.
  [[nodiscard]] PublicationAssets &
  PublicationAssetsLocked(const HeadlessRuntimeSnapshot &runtime);
  /// The publication's bundle as its one verification read it, with the
  /// read's own refusal codes; checked against the Manager's selection.
  [[nodiscard]] std::shared_ptr<const manyforge::deployment::RetainedBundle>
  PublicationBundleOf(const AppliedRunStart &run,
                      std::string_view retained_bundle_id,
                      std::string_view graph_revision,
                      std::string_view invalid_code,
                      std::string_view unavailable_code) const;
  /// Outside the core lock: the immutable sources only.
  [[nodiscard]] PublicationProduct
  BuildPublicationProduct(const PublicationProductMissing &need) const;
  /// Installs `built` when the current assets are still of its publication.
  bool InstallPublicationProductLocked(PublicationProduct &built,
                                       const PublicationProductMissing &need);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  NodeEnvironmentProjectionLocked(const HeadlessRuntimeSnapshot &runtime);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  SourceModelProjectionLocked(const HeadlessRuntimeSnapshot &runtime);
  [[nodiscard]] ViewerModelAsset ViewerModelAssetLocked(
      const HeadlessRuntimeSnapshot &runtime,
      std::optional<std::string_view> expected_retained_bundle_id,
      std::optional<std::string_view> logical_uri);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AssistantModeIndexLocked(const HeadlessRuntimeSnapshot &runtime);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  AssistantModeProjectionLocked(const HeadlessRuntimeSnapshot &runtime,
                                std::string_view mode_id);
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  ActiveProgramSelectionLocked(const HeadlessRuntimeSnapshot &runtime);
  /// `read` of the refreshed runtime under the core lock. A read missing its
  /// publication's run-start object (RunStartMissing) or one of its
  /// Headless products (PublicationProductMissing) is answered once that is
  /// built outside the lock (OD-640: the publication's retained products
  /// verified once, never under the core lock) and installed while that
  /// publication is still the one read; counters stay under the lock.
  template <class Read> [[nodiscard]] auto WithAppliedRunStart(Read &&read);
  [[nodiscard]] const manyforge::content_identity::CanonicalValue &
  ActiveAppliedRecordLocked(const HeadlessRuntimeSnapshot &runtime);
  void
  RefreshRuntimeHealthAdapterLocked(const HeadlessRuntimeSnapshot &runtime);
  void RefreshSceneAdapterLocked(const HeadlessRuntimeSnapshot &runtime);
  void RegisterOperationSourceLocked();
  /// Call-local facts parsed once from one immutable committed capture.
  struct ParsedOperationFacts final {
    bool captured_origin{};
    bool terminal_facts_present{};
    bool preemption_present{};
  };
  [[nodiscard]] static ParsedOperationFacts
  ParseOperationFacts(const manyforge::content_identity::CanonicalValue &state,
                      const manyforge::content_identity::CanonicalValue *intent,
                      bool captured_origin_allowed, bool terminal_facts_allowed,
                      bool preemption_allowed);
  /// One listed entry of the operations table: the three alarms by level.
  void ReconcileOperationTableEntryLocked(
      const manyforge::content_identity::CanonicalValue &entry);
  /// Which adapter-local record an admitted operation condition updates.
  enum class OperationConditionKind {
    kExecutionFault,
    kRuntimeCollision,
    kProgramFailure,
  };
  /// A still-current activation the alarm owner refused for its scope. It is
  /// reconsidered once whenever the active configuration changes.
  struct RefusedOperationCondition final {
    AlarmConditionUpdate update;
    OperationConditionKind kind;
    std::string tracking_id;
  };

  /// Installs the alarm resource inventory Manager publishes with the active
  /// identity (`active.alarm_resources`, OD-641); memory only.
  void SynchronizeAlarmResourceRegistryLocked(
      const HeadlessRuntimeSnapshot &runtime);
  /// Submit one operation-derived condition. A scope the alarm owner refuses
  /// (stale or invalid resources) is recorded as a named, historian-visible
  /// rejection and returns no mutation; it never fails the operation feed.
  /// A refused activation is retained for reconsideration after the next
  /// active-configuration change; any later update of it supersedes that.
  [[nodiscard]] std::optional<AlarmMutation>
  SubmitOperationConditionLocked(AlarmConditionUpdate update,
                                 OperationConditionKind kind,
                                 std::string tracking_id);
  void TrackAdmittedOperationConditionLocked(OperationConditionKind kind,
                                             const std::string &tracking_id,
                                             const AlarmConditionUpdate &update);
  void ForgetRefusedOperationConditionLocked(std::string_view definition_id,
                                             std::string_view tracking_id);
  /// One operation condition update from the operations table, at the
  /// observation time; a clear returns the adapter-local record.
  void SubmitOperationTableConditionLocked(
      std::string definition_id, AlarmSubject subject, bool active,
      manyforge::content_identity::CanonicalValue details,
      manyforge::content_identity::CanonicalValue correlations,
      OperationConditionKind kind, const std::string &operation_id);
  void ReconsiderRefusedOperationConditionsLocked();
  /// Hold the cell-scoped alarm-scope condition active exactly while at least
  /// one refused operation condition is retained, naming each of them. Called
  /// after every change of the retained refusals; unchanged state is not
  /// resubmitted.
  void SynchronizeAlarmScopeConditionLocked();
  void RegisterAdapterEpochLocked(AdapterCursor &cursor,
                                  std::string source_epoch);
  /// OD-579 (10): the operator alarm of one committed anomaly record
  /// (reaction `alarm`), on the I/O anomaly source, active then returned.
  /// Takes `mutex_`. A refused activation is counted by the alarm owner and
  /// dropped here; the committed row stays.
  void RaiseIoAnomalyAlarm(const std::string &component_id, const std::string &anomaly,
                           const std::string &error_reference, const std::string &event_id);
  [[nodiscard]] AlarmMutation SubmitAdapterUpdateLocked(
      AdapterCursor &cursor, std::string definition_id, AlarmSubject subject,
      bool active, manyforge::content_identity::CanonicalValue details,
      manyforge::content_identity::CanonicalValue correlations,
      std::vector<std::string> evidence_refs = {});
  /// One component's condition on the component-fault source: whether it
  /// changed, nullopt when the owner refused it (submitted again later).
  [[nodiscard]] std::optional<bool> SubmitComponentConditionLocked(
      std::string_view definition, const std::string &component, bool active,
      manyforge::content_identity::CanonicalValue::Object details);
  /// Returns the offline alarms whose component stayed back; true: changed.
  bool ReturnComponentOfflinesLocked();
  [[nodiscard]] std::vector<std::string>
  DeliverFactsLocked(const std::vector<AlarmLifecycleFact> &facts);
  /// Hold the cell-scoped "History is missing records" alarm active exactly
  /// while History is in a loss episode. It gates nothing and needs no
  /// acknowledgement; unchanged state is not resubmitted.
  void SynchronizeHistoryLossAlarmLocked();
  [[nodiscard]] manyforge::content_identity::CanonicalValue
  MutationResponse(const AlarmMutation &mutation,
                   const std::vector<std::string> &audit_event_ids);

  HeadlessApiCoreConfig config_;
  HeadlessApiCoreClocks clocks_;
  std::unique_ptr<HeadlessApiOwnerLock> owner_lock_;
  std::unique_ptr<PackageRootDescriptor> package_root_descriptor_;
  // The applied selection, status, committed activation and node
  // environment (the one implementation the Manager also runs), under the
  // core mutex.
  AppliedProgramProjection applied_projection_;
  manyforge::deployment::FilesystemVerifiedRetainedModelMapSource
      retained_model_map_source_;
  ActiveSourceModelProjection source_model_projection_;
  manyforge::deployment::FilesystemVerifiedRetainedViewerModelSource
      viewer_model_source_;
  std::unique_ptr<PublicationAssets> publication_assets_;
  /// Headless as an error writer (OD-547 (1), OD-549 (4)): its own epoch,
  /// drawn at start, and its record sequence. An error a Headless record
  /// keeps whole without a writer's reference gets the next one. Before the store,
  /// which sends the epoch with its losses.
  manyforge::core::ErrorReferenceSource error_references_{
      manyforge::core::DrawWriterEpoch()};
  std::shared_ptr<IRetainedHistoryStore> history_store_;
  /// OD-589 (c): the Manager's written watermark W, answered when the
  /// operation writer's connection opened (before the writer's thread runs:
  /// the connection is that thread's afterwards); none without a Manager.
  std::optional<std::uint64_t> history_written_at_open_;
  AsyncEventHistorian historian_;
  ManagerStatusMirror manager_status_;
  RuntimeSnapshotAggregator runtime_aggregator_;
  AlarmLifecycleOwner alarm_owner_;
  /// (retained bundle, graph revision) whose resources the alarm owner
  /// currently admits (none when its inventory failed); empty until Manager
  /// publishes an active configuration.
  std::optional<std::pair<std::string, std::string>> alarm_registry_identity_;
  /// The active configuration whose published inventory was last judged
  /// (installed or named unavailable, OD-641).
  std::optional<std::pair<std::string, std::string>> alarm_registry_judged_;
  std::map<std::string, RefusedOperationCondition> refused_operation_conditions_;
  AdapterCursor runtime_health_adapter_;
  AdapterCursor runtime_fault_adapter_;
  std::set<std::string> active_runtime_fault_kinds_;
  /// Component-fault alarm source, registered at the first fault.
  AdapterCursor component_fault_adapter_;
  /// The fault code currently alarmed, per component id.
  std::map<std::string, std::string> active_component_faults_;
  /// Active data-exchange peer conditions, keyed by component id and code.
  std::set<std::pair<std::string, std::string>> active_data_exchange_peer_faults_;
  /// Components whose e-stop is alarmed.
  std::set<std::string> active_component_stops_;
  /// Components last seen enabled: only these can go offline unexpectedly.
  std::set<std::string> enabled_components_;
  /// The alarmed unexpected offlines: since when each is back, if it is.
  std::map<std::string, std::optional<std::int64_t>> active_component_offlines_;
  AdapterCursor data_exchange_occurrence_adapter_;
  bool runtime_health_baseline_observed_{};
  AdapterCursor scene_adapter_;
  /// Scene-domain alarm source: `scene.carried_object_lost` events.
  AdapterCursor scene_pose_adapter_;
  /// Event ids of the published losses already alarmed.
  std::set<std::string> raised_carried_object_losses_;
  AdapterCursor operation_adapter_;
  AdapterCursor program_failure_adapter_;
  std::uint64_t program_failure_control_revision_{};
  std::uint64_t program_failure_run_revision_{};
  std::uint64_t program_failure_run_id_{}; // 0: none
  AdapterCursor alarm_scope_adapter_;
  AdapterCursor workbench_session_adapter_;
  AdapterCursor history_loss_adapter_;
  /// OD-215: "the disk cannot keep ManyForge's records", raised and cleared
  /// by the Headless disk check.
  AdapterCursor disk_records_adapter_;
  /// OD-529: the Manager's own fault, from its status section.
  AdapterCursor manager_fault_adapter_;
  bool engine_silence_alarmed_{};
  /// OD-579 (9): the I/O anomaly alarms' own source (not the component faults').
  AdapterCursor io_anomaly_adapter_;
  std::optional<std::string> workbench_previous_session_id_;
  std::map<std::string, AlarmSubject> active_operation_faults_;
  /// The last observed operations-table entry per listed operation (its
  /// canonical JSON): an unchanged entry is not re-evaluated. At most the
  /// table's listed entries.
  std::map<std::string, std::string> observed_operation_table_entries_;
  /// A runtime-monitor Stop alarm: a collision, or lost measured robot state.
  /// `stop_event_id` names the Stop that raised it: later revisions of the
  /// same Stop are no new occurrence (OD-463 (2)).
  struct RuntimeMonitorStopCondition final {
    std::string definition_id;
    AlarmSubject subject;
    manyforge::content_identity::CanonicalValue stop_event_id;
  };
  std::map<std::string, RuntimeMonitorStopCondition> active_runtime_collisions_;
  mutable std::mutex mutex_;
  std::uint64_t source_model_generation_{};
  std::string previous_source_model_digest_;
  /// Monotonic observation time of the last completed `RefreshLocked`;
  /// negative before the first. Read without `mutex_` by the attention read.
  std::atomic<std::int64_t> alarm_sources_refreshed_at_ns_{-1};
  std::atomic<bool> shutdown_{};
};

[[nodiscard]] HeadlessApiCoreClocks ProductionHeadlessApiClocks();

} // namespace manyforge::headless
