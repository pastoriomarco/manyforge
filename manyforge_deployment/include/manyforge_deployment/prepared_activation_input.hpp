#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/program_contract.hpp>
#include <manyforge_core/types/retained_product.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_binding_outcome.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

namespace manyforge::deployment {

inline constexpr std::string_view kPreparedActivationInputSchemaVersion =
    "manyforge.prepared_activation_input.v8";

struct PreparedScenarioOrigin final {
  std::string scenario_id;
  core::ContentDigest source_document_digest;
  /// Resolved absolute project folder; stable persistence scope, not content
  /// identity.
  std::string project_path;
  friend bool operator==(const PreparedScenarioOrigin &, const PreparedScenarioOrigin &) = default;
};

/// Every prepared activation comes from a Scenario, the empty cell (Close,
/// New) included: an empty Deployment prepares like any other.
[[nodiscard]] PreparedScenarioOrigin parse_prepared_activation_origin(const CanonicalValue &value);
[[nodiscard]] CanonicalValue prepared_activation_origin_value(const PreparedScenarioOrigin &origin);

/// Pure projection of the Program outcome in an immutable Apply receipt.
/// This grants no Applied/currentness authority. Existing Headless ingress
/// error codes are retained so both consumers share the same interpretation.
struct PreparedActivationProgramOutcomeDTO final {
  std::optional<core::ProgramBindingId> program_binding_id;
  std::optional<ProgramNonExecutableOutcomeDTO> non_executable;
};
[[nodiscard]] core::Result<PreparedActivationProgramOutcomeDTO>
parse_prepared_activation_program_outcome(const CanonicalValue &prepared);

class PreparedActivationInputError final : public std::invalid_argument {
public:
  using std::invalid_argument::invalid_argument;
};

/// One Program scene mesh captured into the activation: its bytes are a raw
/// artifact of the prepared activation, stored content-addressed at
/// `raw-artifacts/sha256/<hex>.blob` below the activation root. The Program
/// keeps the URI unchanged; consumers read the bytes by the digest only.
struct PreparedSceneMesh final {
  std::string resource_uri;
  core::ContentDigest content_digest;
  std::uint64_t byte_size{0U};
  friend bool operator==(const PreparedSceneMesh &, const PreparedSceneMesh &) = default;
};

/// The scene-mesh URIs of one normalized Program: the `mesh_resource_uri`
/// text of every object whose `type` is "mesh", anywhere in the Program (the
/// initial Scene and Scene-node shape parameters alike), sorted and unique.
/// None for a null value (no Program).
[[nodiscard]] std::vector<std::string>
program_scene_mesh_uris(const CanonicalValue &normalized_program);

/// The scene-mesh URIs a prepared activation captures: the Program's
/// (`program_scene_mesh_uris`) and every perception component's workpiece
/// meshes (`workpiece_model.meshes[].mesh_resource_uri`, OD-460, OD-469 P2-5), sorted and unique.
[[nodiscard]] std::vector<std::string>
activation_scene_mesh_uris(const CanonicalValue &normalized_program,
                           const RetainedBundle &bundle);

/// The `scene_meshes` value of a prepared activation: rows sorted by
/// resource URI.
[[nodiscard]] CanonicalValue
prepared_scene_meshes_value(std::vector<PreparedSceneMesh> meshes);

struct PreparedActivationArtifact final {
  core::ContentAddressedStoreKey content_addressed_store_key;
  core::ContentDigest content_digest;
  std::string bytes;
};

struct VerifiedPreparedActivationClosure final {
  std::shared_ptr<const RetainedBundle> retained_bundle;
  /// A candidate with no retained model products has no symbol-role map.
  /// The candidate may have no selected Program, or a non-executable Program.
  std::optional<VerifiedRetainedModelMap> retained_model_map;
  std::shared_ptr<const ProgramBindingContract> program;
  /// Null for no Program or a non-executable Program.
  std::shared_ptr<const ProgramBinding> program_binding;
  std::vector<PreparedActivationArtifact> raw_artifacts;
  std::vector<PreparedActivationArtifact> catalog_artifacts;
};

/// Strict, content-addressed in-memory handoff from preparation to activation.
/// It owns the exact verified closure; no catalog selection, mutable lookup or
/// filesystem repository is needed to recover the prepared values.
class PreparedActivationInput final {
public:
  [[nodiscard]] const core::ContentDigest &prepared_activation_id() const
      noexcept {
    return prepared_activation_id_;
  }
  [[nodiscard]] const PreparedScenarioOrigin &origin() const noexcept {
    return origin_;
  }
  [[nodiscard]] const core::ContentDigest &captured_input_digest() const
      noexcept {
    return captured_input_digest_;
  }
  [[nodiscard]] const core::DeploymentRevision &deployment_revision() const
      noexcept {
    return deployment_revision_;
  }
  [[nodiscard]] const core::RetainedBundleId &retained_bundle_id() const
      noexcept {
    return retained_bundle_id_;
  }
  [[nodiscard]] const core::GraphRevision &graph_revision() const noexcept {
    return graph_revision_;
  }
  [[nodiscard]] const std::optional<core::ProgramRevision> &program_revision() const noexcept {
    return program_revision_;
  }
  /// The candidate binding identity; absent exactly when
  /// a non-executable Program or no Program is selected.
  [[nodiscard]] const std::optional<core::ProgramBindingId> &
  program_binding_id() const noexcept {
    return program_binding_id_;
  }
  [[nodiscard]] const std::optional<ProgramNonExecutableOutcomeDTO> &
  program_outcome() const noexcept {
    return program_outcome_;
  }
  [[nodiscard]] const core::ContentDigest &node_environment_digest() const
      noexcept {
    return node_environment_digest_;
  }
  [[nodiscard]] std::string_view assistant_mode() const noexcept {
    return assistant_mode_;
  }
  /// The captured Program scene meshes, sorted by URI: exactly the carried
  /// Program's mesh URIs, each a carried raw artifact of that digest and size.
  [[nodiscard]] const std::vector<PreparedSceneMesh> &scene_meshes() const
      noexcept {
    return scene_meshes_;
  }
  [[nodiscard]] const CanonicalValue &normalized_root() const noexcept {
    return normalized_root_;
  }
  [[nodiscard]] const VerifiedPreparedActivationClosure &closure() const
      noexcept {
    return closure_;
  }

private:
  PreparedActivationInput(
      core::ContentDigest prepared_activation_id,
      PreparedScenarioOrigin origin,
      core::ContentDigest captured_input_digest,
      core::DeploymentRevision deployment_revision,
      core::RetainedBundleId retained_bundle_id,
      core::GraphRevision graph_revision,
      std::optional<core::ProgramRevision> program_revision,
      std::optional<core::ProgramBindingId> program_binding_id,
      std::optional<ProgramNonExecutableOutcomeDTO> program_outcome,
      core::ContentDigest node_environment_digest, std::string assistant_mode,
      std::vector<PreparedSceneMesh> scene_meshes,
      CanonicalValue normalized_root,
      VerifiedPreparedActivationClosure closure);

  core::ContentDigest prepared_activation_id_;
  PreparedScenarioOrigin origin_;
  core::ContentDigest captured_input_digest_;
  core::DeploymentRevision deployment_revision_;
  core::RetainedBundleId retained_bundle_id_;
  core::GraphRevision graph_revision_;
  std::optional<core::ProgramRevision> program_revision_;
  std::optional<core::ProgramBindingId> program_binding_id_;
  std::optional<ProgramNonExecutableOutcomeDTO> program_outcome_;
  core::ContentDigest node_environment_digest_;
  std::string assistant_mode_;
  std::vector<PreparedSceneMesh> scene_meshes_;
  CanonicalValue normalized_root_;
  VerifiedPreparedActivationClosure closure_;

  friend PreparedActivationInput
  parse_prepared_activation_input(const CanonicalValue &value);
};

/// Parse the closed prepared-input schema and independently verify its content
/// identity. Unknown, missing, empty, or incorrectly typed fields fail closed.
///
/// This structural verifier cannot depend on the binding compiler, so a parsed
/// Program outcome is consistent but not yet proven. Admission evidence must
/// come from `verify_prepared_program_outcome` (prepared_activation_repository
/// .hpp), which recompiles the outcome from the carried Program, role
/// assignment and candidate bundle and requires the exact binding or named
/// non-executable result; `FilesystemPreparedActivationRepository::get_verified`
/// always applies it.
[[nodiscard]] PreparedActivationInput
parse_prepared_activation_input(const CanonicalValue &value);

} // namespace manyforge::deployment
