#pragma once

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

namespace manyforge::headless {

inline constexpr std::string_view kNodeEnvironmentProjectionApiVersion =
    "manyforge.node_environment_projection.v4";

/// One node-environment projection refusal: its typed problem and, for a file
/// the operating system refused, that outside text (kept whole here, cut once
/// where the error is built). The class keeps its std::runtime_error family;
/// the caller re-throws the problem as
/// `node_environment_projection_{invalid,unavailable}`.
class NodeEnvironmentProjectionError final : public std::runtime_error {
public:
  explicit NodeEnvironmentProjectionError(
      manyforge::core::ValidationProblem problem, std::string external_text = {})
      : std::runtime_error(manyforge::core::ProblemError(problem).what()),
        problem_(std::move(problem)), external_text_(std::move(external_text)) {}

  [[nodiscard]] const manyforge::core::ValidationProblem &problem() const noexcept {
    return problem_;
  }
  /// Text from outside ManyForge (the operating system), or empty.
  [[nodiscard]] std::string_view external_text() const noexcept {
    return external_text_;
  }

private:
  manyforge::core::ValidationProblem problem_;
  std::string external_text_;
};

/// Read-only projection of the immutable NodeEnvironment selected by the
/// Manager's active retained bundle.
///
/// The projection independently reopens the build-qualified environment
/// manifest from the deployment package, verifies the packaged v2 catalog
/// against that manifest and the active bundle, and adds only dynamic
/// availability facts. It owns no catalog meaning, implementation factory,
/// Program Binding, or execution admission.
class ActiveNodeEnvironmentProjection final {
public:
  ActiveNodeEnvironmentProjection(std::filesystem::path package_root,
                                  std::filesystem::path node_catalog_path,
                                  std::filesystem::path node_environment_manifest_path);
  ~ActiveNodeEnvironmentProjection();

  ActiveNodeEnvironmentProjection(const ActiveNodeEnvironmentProjection &) =
      delete;
  ActiveNodeEnvironmentProjection &
  operator=(const ActiveNodeEnvironmentProjection &) = delete;
  ActiveNodeEnvironmentProjection(ActiveNodeEnvironmentProjection &&) = delete;
  ActiveNodeEnvironmentProjection &
  operator=(ActiveNodeEnvironmentProjection &&) = delete;

  [[nodiscard]] manyforge::content_identity::CanonicalValue
  Project(const manyforge::deployment::RetainedBundle &active_bundle,
          bool manager_runtime_converged) const;

  /// The environment digest of the installed catalog and manifest this
  /// projection verified at construction (its `environment_digest`).
  [[nodiscard]] const std::string &InstalledEnvironmentDigest() const noexcept;

private:
  struct Storage;
  std::unique_ptr<Storage> storage_;
};

} // namespace manyforge::headless
