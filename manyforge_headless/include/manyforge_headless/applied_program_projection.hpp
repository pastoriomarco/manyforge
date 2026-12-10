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
// Not thread-safe: each owner serializes its calls (HeadlessApiCore under its
// core lock; the Manager keeps one instance per thread that reads). The
// reads verify retained files on the first lookup of an identity and reuse
// the verified values after.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_headless/node_environment_projection.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {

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
  explicit AppliedProgramProjection(AppliedProgramProjectionConfig config);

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
  /// program_revision, retained_bundle_id, graph_revision}) as FrameFacts
  /// captures them, refused `program_applied_selection_unavailable` when the
  /// named bundle is not the active one or is no longer retained.
  [[nodiscard]] content_identity::CanonicalValue
  ActiveFrameFacts(const content_identity::CanonicalValue &runtime_root,
                   const content_identity::CanonicalValue &identities);
  /// The frame facts of the identities a read without artifacts names in
  /// `program_frame_facts.identities` (the capture the full read carries).
  [[nodiscard]] content_identity::CanonicalValue
  FrameFacts(const content_identity::CanonicalValue &identities);
  /// The active node environment of `runtime_root`'s Applied selection
  /// (the run-start `node_environment` read), from the installed catalog and
  /// manifest this projection verified at construction.
  [[nodiscard]] content_identity::CanonicalValue
  NodeEnvironment(const content_identity::CanonicalValue &runtime_root);
  /// The environment digest of that installed catalog and manifest.
  [[nodiscard]] const std::string &InstalledEnvironmentDigest() const noexcept {
    return node_environment_projection_.InstalledEnvironmentDigest();
  }

private:
  [[nodiscard]] std::shared_ptr<const manyforge::deployment::RetainedBundle>
  VerifiedActiveBundle(std::string_view retained_bundle_id,
                       std::string_view graph_revision,
                       std::string_view invalid_code,
                       std::string_view unavailable_code);

  AppliedProgramProjectionConfig config_;
  manyforge::deployment::FilesystemVerifiedRetainedBundleSource
      retained_bundle_source_;
  manyforge::deployment::FilesystemProgramRepository program_repository_;
  manyforge::deployment::FilesystemProgramBindingRepository binding_repository_;
  manyforge::deployment::FilesystemVerifiedRetainedModelMapSource
      retained_model_map_source_;
  ActiveNodeEnvironmentProjection node_environment_projection_;
  // The single current Applied capture.
  std::optional<std::pair<std::string, content_identity::CanonicalValue>>
      applied_program_frame_facts_;
  std::shared_ptr<const manyforge::deployment::RetainedBundle>
      verified_active_bundle_;
  std::uint64_t node_environment_generation_{};
  std::string previous_node_environment_digest_;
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
/// (the ros2_control units' controller profile components and gripper
/// targets, omitted for other profiles); `manager_status`: `status` reduced to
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
