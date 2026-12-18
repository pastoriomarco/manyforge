#pragma once

// The applied Program's projections, read from the Manager's sections and
// the retained package (industrial execution S1.10, OD-416 D5): the applied
// selection, its status, the committed Scenario activation and the node
// environment. One implementation for both of their readers:
// - the Manager, which serves them as the run-start reads (manager-command.sock
//   and the engine link L2) and checks a run start against them, from its own
//   sections (OwnerRuntimeRoot, every section fresh);
// - Headless (HeadlessApiCore), from its mirror of the Manager's status
//   stream (authoring, the assistant's contexts, its REST reads).
// Moved out of headless_api_core.cpp unchanged; refusals keep their codes
// (OperatorAlarmError).
//
// Both answer from AppliedRunStart (OD-497 (20) M1): one immutable object per
// active publication holding everything these reads take from the retained
// package. Its build verifies the publication's retained products once and
// shares each outcome among all its answers (OD-640: damage is refused at
// the next publication). A read checks against the value it reads only what
// changes after Apply (freshness, the runtime converged and the Manager
// ready, the active Apply's record) and answers, in the projection's order,
// the values and refusals reading the package gave. A read naming another
// Program, binding or frame-facts identity than the active Apply's reads
// the store, as before.
//
// The reads of a runtime root never build: without the publication's object
// they throw RunStartMissing, and the caller builds it with BuildRunStart
// (const, the immutable sources only: callable outside the caller's lock,
// beside its other reads) and installs it with InstallRunStart.
//
// Not thread-safe apart from BuildRunStart: each owner
// serializes its calls (HeadlessApiCore under its core lock; the Manager
// keeps one instance per thread that reads, inside its
// AppliedRunStartReader, sharing the object between them).

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_headless/node_environment_projection.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {

class AppliedRunStart;
class AppliedRunStartReader;
class RetainedReads;

/// Thrown by a run-start read whose publication has no run-start object
/// yet, where its caller builds one (OD-640: the retained products are
/// verified once per Manager publication): Headless outside its core lock,
/// the Manager on its run-start worker. The publication's input, captured.
struct RunStartMissing final {
  std::shared_ptr<const content_identity::CanonicalValue> manager_payload;
  /// The manager section's `source_owner_id` (null: none).
  content_identity::CanonicalValue source_owner_id;
  /// The Manager value's generation (Headless: 0).
  std::uint64_t generation{};
};

inline constexpr std::string_view kAppliedProgramSelectionSchemaVersion =
    "manyforge.applied_program_selection.v5";
inline constexpr std::string_view kAppliedProgramStatusSchemaVersion =
    "manyforge.applied_program_status.v2";
inline constexpr std::string_view kCommittedScenarioActivationSchemaVersion =
    "manyforge.committed_scenario_activation.v6";

struct AppliedProgramProjectionConfig final {
  /// The installed package root (Headless: its pinned procfd root).
  std::filesystem::path package_root;
  std::filesystem::path artifact_root;
  std::filesystem::path node_catalog_path;
  std::filesystem::path node_environment_manifest_path;
  std::string cell_id;
  /// The reader's role text; the node environment's source owner is
  /// `<owner_id>.node-environment`.
  std::string owner_id;
  /// `A` of this application start.
  std::string application_start_id;
};

class AppliedProgramProjection final {
public:
  /// With a run-start object of its own.
  explicit AppliedProgramProjection(AppliedProgramProjectionConfig config);
  /// With the run-start object `shared` with the other readers of the same
  /// values (the Manager's reading threads).
  AppliedProgramProjection(AppliedProgramProjectionConfig config,
                           std::atomic<std::shared_ptr<const AppliedRunStart>> &shared);

  AppliedProgramProjection(const AppliedProgramProjection &) = delete;
  AppliedProgramProjection &operator=(const AppliedProgramProjection &) = delete;

  /// `runtime_root` is a runtime snapshot root: `{sections: {manager,
  /// logical_scene, scene_runtime, ...}}`, each section as
  /// HeadlessRuntimeSnapshot carries it.

  /// The active Apply's record (fresh, converged, succeeded); a reference
  /// into `runtime_root`.
  [[nodiscard]] const content_identity::CanonicalValue &
  ActiveAppliedRecord(const content_identity::CanonicalValue &runtime_root);
  /// `manyforge.applied_program_selection.v5`. Without its artifacts (the
  /// Manager's read, S1.10: each artifact read on its own within its declared
  /// bound), `program` is the Program revision and `program_binding` the
  /// binding id, as text; Headless reads them with Program() and Binding()
  /// and puts the value together again.
  [[nodiscard]] content_identity::CanonicalValue
  Selection(const content_identity::CanonicalValue &runtime_root,
            bool include_artifacts = true);
  /// `manyforge.applied_program_status.v2`; without its artifacts, `program`
  /// is the Program revision (text) when it is carried.
  [[nodiscard]] content_identity::CanonicalValue
  Status(const content_identity::CanonicalValue &runtime_root,
         bool include_artifacts = true);
  /// `manyforge.committed_scenario_activation.v6`; without its artifacts,
  /// `program` is the Program revision (text) when it is carried.
  [[nodiscard]] content_identity::CanonicalValue
  CommittedActivation(const content_identity::CanonicalValue &runtime_root,
                      bool include_artifacts = true);
  /// The Program revision a first read named (`{program, program_revision}`,
  /// one artifact, at most 16 MiB), from the content-addressed store; refused
  /// `program_applied_selection_unavailable` only when it is no longer
  /// retained.
  [[nodiscard]] content_identity::CanonicalValue
  Program(const content_identity::CanonicalValue &runtime_root,
          const std::string &program_revision);
  /// The Program binding a first read named (`{program_binding,
  /// program_binding_id}`), likewise.
  [[nodiscard]] content_identity::CanonicalValue
  Binding(const content_identity::CanonicalValue &runtime_root,
          const std::string &program_binding_id);
  /// `manyforge.component_frame_lookup.v1` -> `_result.v1`: whether a
  /// component frame exists in the active retained model (Headless's lookup
  /// and the Manager's `component_frame_lookup` read; one implementation).
  [[nodiscard]] content_identity::CanonicalValue
  ComponentFrameLookup(const content_identity::CanonicalValue &runtime_root,
                       const content_identity::CanonicalValue &request);
  /// The engine's run-start read `program_frame_facts` (OD-470 (x)): the
  /// frame facts of `identities` ({record_digest, program_binding_id,
  /// program_revision, retained_bundle_id, graph_revision}) as the run-start
  /// object captures them, refused `program_applied_selection_unavailable` when the
  /// named bundle is not the active one or is no longer retained.
  [[nodiscard]] content_identity::CanonicalValue
  ActiveFrameFacts(const content_identity::CanonicalValue &runtime_root,
                   const content_identity::CanonicalValue &identities);
  /// The active node environment of `runtime_root`'s Applied selection
  /// (the run-start `node_environment` read), from the installed catalog and
  /// manifest this projection verified at construction.
  [[nodiscard]] content_identity::CanonicalValue
  NodeEnvironment(const content_identity::CanonicalValue &runtime_root);
  /// The environment digest of that installed catalog and manifest.
  [[nodiscard]] const std::string &InstalledEnvironmentDigest() const noexcept {
    return node_environment_projection_.InstalledEnvironmentDigest();
  }

  /// The run-start object of `input`'s publication: every retained product
  /// verified once. Reads only the immutable sources (no state of this
  /// instance), so it runs outside the caller's lock, beside its reads.
  [[nodiscard]] std::shared_ptr<const AppliedRunStart>
  BuildRunStart(const RunStartMissing &input) const;
  /// Installs `built` when it is the object of `current`'s publication (the
  /// one a read still misses), keeping an installed one of the same
  /// publication; false (nothing installed) for another publication.
  bool InstallRunStart(const std::shared_ptr<const AppliedRunStart> &built,
                       const RunStartMissing &current);

  /// The run-start object of `runtime_root`'s publication (its Apply record
  /// not needed): the installed one, else RunStartMissing (never built here).
  [[nodiscard]] std::shared_ptr<const AppliedRunStart>
  PublicationOf(const content_identity::CanonicalValue &runtime_root);
  /// The publication's retained bundle from `run`'s one verification
  /// (OD-640): the bundle (null: not retained, or the publication names
  /// none), or its refusal thrown again as the store threw it.
  [[nodiscard]] static std::shared_ptr<const manyforge::deployment::RetainedBundle>
  PublicationBundle(const AppliedRunStart &run);
  /// `left` and `right` are of the same publication.
  [[nodiscard]] static bool SamePublication(const AppliedRunStart &left,
                                            const AppliedRunStart &right);

private:
  friend class AppliedRunStart;
  friend class AppliedRunStartReader;
  friend class RetainedReads;

  [[nodiscard]] std::shared_ptr<const manyforge::deployment::RetainedBundle>
  VerifiedActiveBundle(RetainedReads &reads, std::string_view retained_bundle_id,
                       std::string_view graph_revision,
                       std::string_view invalid_code,
                       std::string_view unavailable_code) const;
  /// The node environment of `active_bundle` (refusals
  /// `node_environment_projection_invalid`), without its source.
  [[nodiscard]] content_identity::CanonicalValue
  ProjectNodeEnvironment(const manyforge::deployment::RetainedBundle &active_bundle,
                         bool manager_converged) const;

  // The reads after the active Apply's check (ActiveAppliedRecord): `record`
  // is its record, `manager_section` / `manager_payload` the Manager value
  // that lists it; `reads` the retained products they verify (one outcome
  // each per build). Selection's node environment is `environment_of`'s; a
  // runtime root (Headless) is checked for its scene sections too.
  [[nodiscard]] content_identity::CanonicalValue
  SelectionOf(RetainedReads &reads, const content_identity::CanonicalValue &manager_section,
              const content_identity::CanonicalValue &record,
              const std::function<content_identity::CanonicalValue()> &environment_of,
              const content_identity::CanonicalValue *runtime_root) const;
  [[nodiscard]] content_identity::CanonicalValue
  StatusOf(RetainedReads &reads, const content_identity::CanonicalValue &record) const;
  [[nodiscard]] content_identity::CanonicalValue
  CommittedActivationOf(RetainedReads &reads,
                        const content_identity::CanonicalValue &manager_payload,
                        const content_identity::CanonicalValue &record) const;
  [[nodiscard]] content_identity::CanonicalValue
  ProgramOf(RetainedReads &reads, const content_identity::CanonicalValue &record,
            const std::string &program_revision) const;
  [[nodiscard]] content_identity::CanonicalValue
  BindingOf(RetainedReads &reads, const content_identity::CanonicalValue &record,
            const std::string &program_binding_id) const;
  /// The frame facts of `identities` from the store (the run-start object's build, and identities
  /// it does not hold).
  [[nodiscard]] content_identity::CanonicalValue
  FrameFactsFromStore(RetainedReads &reads,
                      const content_identity::CanonicalValue &identities) const;
  /// The frame facts of `identities`: `run`'s capture when they are its
  /// own, else from the store.
  [[nodiscard]] content_identity::CanonicalValue
  FrameFactsFrom(const AppliedRunStart *run,
                 const content_identity::CanonicalValue &identities) const;

  /// The run-start object serving `manager_payload` of the manager section
  /// named `source_owner_id` (null: none) (with its Apply-record reads when
  /// `records`). Without one: built and installed here when `build` (the
  /// Manager's run-start worker), else RunStartMissing is thrown.
  [[nodiscard]] std::shared_ptr<const AppliedRunStart>
  RunStartFor(const content_identity::CanonicalValue *source_owner_id,
              const content_identity::CanonicalValue &manager_payload,
              std::uint64_t generation, bool records, bool build);
  /// Installs `built` unless an installed object is of the same publication
  /// (that one is kept and returned) or of a newer Manager value (`built`
  /// is returned, not installed).
  std::shared_ptr<const AppliedRunStart> Install(std::shared_ptr<const AppliedRunStart> built);
  /// The node environment read of `manager_payload`, its source from the
  /// members of the manager section `manager_section_of` gives (asked only
  /// once the environment is answered; its `payload` is not read).
  [[nodiscard]] content_identity::CanonicalValue NodeEnvironmentOf(
      const content_identity::CanonicalValue *source_owner_id,
      const content_identity::CanonicalValue &manager_payload, std::uint64_t generation,
      bool build,
      const std::function<const content_identity::CanonicalValue &()> &manager_section_of);
  // The record reads answered from `run`, after the active Apply's check.
  [[nodiscard]] content_identity::CanonicalValue
  SelectionFrom(const AppliedRunStart &run, bool include_artifacts,
                const content_identity::CanonicalValue *runtime_root);
  [[nodiscard]] content_identity::CanonicalValue
  ProgramFrom(const AppliedRunStart &run, const content_identity::CanonicalValue &record,
              const std::string &program_revision, bool l2);
  [[nodiscard]] content_identity::CanonicalValue
  BindingFrom(const AppliedRunStart &run, const content_identity::CanonicalValue &record,
              const std::string &program_binding_id);
  /// Counts an answered node environment of `digest` (the source generation).
  void CountNodeEnvironment(const std::string &digest);

  AppliedProgramProjectionConfig config_;
  manyforge::deployment::FilesystemVerifiedRetainedBundleSource
      retained_bundle_source_;
  manyforge::deployment::FilesystemProgramRepository program_repository_;
  manyforge::deployment::FilesystemProgramBindingRepository binding_repository_;
  manyforge::deployment::FilesystemVerifiedRetainedModelMapSource
      retained_model_map_source_;
  ActiveNodeEnvironmentProjection node_environment_projection_;
  std::uint64_t node_environment_generation_{};
  std::string previous_node_environment_digest_;
  std::atomic<std::shared_ptr<const AppliedRunStart>> own_run_start_;
  std::atomic<std::shared_ptr<const AppliedRunStart>> &run_start_;
};

/// The Manager's own `manager` section value as its status board holds it
/// (the newest; OD-497 (20) M1): what its run-start reads check per read.
struct OwnManagerSection final {
  std::uint64_t generation{};
  std::int64_t observed_at_ns{};
  std::shared_ptr<const content_identity::CanonicalValue> payload;
};

/// One Manager thread's run-start reads (S1.10; OD-497 (20) M1): the
/// engine link thread's and the run-start worker's, of the Manager's newest
/// own value (no runtime root: the value is the owner's, so fresh when
/// present). They answer as the projection's reads of the Manager's own
/// runtime root, from the AppliedRunStart shared by the readers
/// (`current`). Only the run-start worker builds it: at a new publication
/// (Refresh), or for a read whose publication it does not serve yet. Not
/// thread-safe: one instance per reading thread (the link thread's reader
/// is used by the worker only for the link reads handed to it, while the
/// link thread does not read).
class AppliedRunStartReader final {
public:
  AppliedRunStartReader(
      AppliedProgramProjectionConfig config,
      std::atomic<std::shared_ptr<const AppliedRunStart>> &current);
  ~AppliedRunStartReader();

  AppliedRunStartReader(const AppliedRunStartReader &) = delete;
  AppliedRunStartReader &operator=(const AppliedRunStartReader &) = delete;

  /// The run-start read `kind` (`applied_selection`, `applied_status`,
  /// `committed_activation`, `applied_program`, `applied_binding`,
  /// `component_frame_lookup`, `program_frame_facts`, `node_environment`)
  /// with its `members`, of the Manager's value `section` (null: none
  /// published yet). `l2`: the value as L2 carries it (L2RunStartValue).
  /// `build`: a read without its publication's object builds it (the
  /// run-start worker); else RunStartMissing is thrown (the engine link
  /// thread, which never builds: it hands the read to the worker).
  [[nodiscard]] content_identity::CanonicalValue
  Read(std::string_view kind,
       const std::optional<content_identity::CanonicalValue> &members,
       const std::shared_ptr<const OwnManagerSection> &section, bool l2, bool build);

  /// Builds the object of `section`'s publication when the current one is
  /// of another (the run-start worker, at each Manager publication).
  void Refresh(const OwnManagerSection &section);

  /// The environment digest of the installed catalog and manifest.
  [[nodiscard]] const std::string &InstalledEnvironmentDigest() const noexcept {
    return projection_.InstalledEnvironmentDigest();
  }

private:
  AppliedProgramProjection projection_;
};

/// `manyforge.manager_status_projection.v2` of a runtime root (S1.10: the
/// Manager's `manager_status` read, Headless's `/api/manager/status`):
/// `{schema_version, source, status}`. Refused `manager_source_unavailable`
/// without a payload and `manager_source_invalid` for another version or a
/// non-boolean `active.canonical_empty`.
[[nodiscard]] content_identity::CanonicalValue
ManagerStatusProjection(const content_identity::CanonicalValue &runtime_root);

/// `manyforge.manager_graph_projection.v2` (`manager_graph`,
/// `/api/manager/graph`): the active graph with the status's source, and the
/// Manager-derived `component_simulator_dependencies` when published.
[[nodiscard]] content_identity::CanonicalValue
ManagerGraphProjection(const content_identity::CanonicalValue &runtime_root);

/// A run-start read's value as L2 carries it (OD-470 (y): "L2 carries only
/// what the engine uses"; S0e B3, OD-493), from the value the one-shot socket
/// answers. `applied_program`: no node or scene `metadata`; `manager_graph`:
/// each runtime unit's `configuration` reduced to L2RuntimeConfiguration
/// (the ros2_control units' controller profile components, omitted for
/// other profiles); `manager_status`: `status` reduced to
/// `active.{canonical_empty, publication, retained_bundle_id,
/// graph_revision}`; `node_environment`: without the catalog and the
/// manifest (only their identity stays, OD-493), with
/// `installed_environment_digest` (the reading projection's
/// InstalledEnvironmentDigest, the engine's palette check). Other reads
/// unchanged.
[[nodiscard]] content_identity::CanonicalValue
L2RunStartValue(std::string_view read, content_identity::CanonicalValue value,
                std::string_view installed_environment_digest);

/// The active bundle's one exact model map (`program_applied_selection_invalid`
/// when it has none or it does not verify).
[[nodiscard]] manyforge::deployment::VerifiedRetainedModelMap
LoadActiveProgramModelMap(
    const manyforge::deployment::RetainedBundle &bundle,
    const manyforge::deployment::FilesystemVerifiedRetainedModelMapSource &source);

/// The Applied Program selection's `assistant_projection.ai_models`: every AI
/// model component row of `graph` (`controllable_component_id`, `base_url`,
/// `model`, `api_key_env` or null) in retained (id) order; empty when none.
[[nodiscard]] content_identity::CanonicalValue
AssistantAiModels(const manyforge::core::CellGraphDTO &graph);

} // namespace manyforge::headless
