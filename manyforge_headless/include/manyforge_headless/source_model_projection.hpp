#pragma once

#include <cstdint>
#include <filesystem>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/cell_graph.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace manyforge::headless {

inline constexpr std::string_view kSourceModelProjectionApiVersion =
    "manyforge.source_model_projection.v4";
inline constexpr std::uint64_t kMaximumSourceModelProjectionBytes = 64ULL * 1024ULL * 1024ULL;

/// One source-model projection refusal: its typed problem. The class and its
/// std::runtime_error family are the boundary's contract: the Headless API
/// re-throws the problem with its scope (`Within("projection")`) as
/// `source_model_projection_invalid`.
class SourceModelProjectionError : public std::runtime_error {
 public:
  explicit SourceModelProjectionError(manyforge::core::ValidationProblem problem)
      : std::runtime_error(manyforge::core::ProblemError(problem).what()),
        problem_(std::move(problem)) {}

  [[nodiscard]] const manyforge::core::ValidationProblem &problem() const noexcept {
    return problem_;
  }

 private:
  manyforge::core::ValidationProblem problem_;
};

/// The projection's `components[]` rows: one per graph component, sorted by
/// id, each `{component_id, mounted_on}` where `mounted_on` is the parent
/// `{component_id, interface_id}` of its mount edge, or null.
[[nodiscard]] manyforge::content_identity::CanonicalValue SourceModelComponents(
    const manyforge::core::CellGraphDTO& graph);

/// Verified authoring projection of one exact retained model namespace.
///
/// The projection exposes source-local URDF/SRDF semantics and exact
/// occurrence/target selection only. Compiler-generated names, ResourceIds,
/// control routes, and Program-Binding construction never cross this boundary.
class ActiveSourceModelProjection final {
 public:
  explicit ActiveSourceModelProjection(
      std::filesystem::path package_root,
      std::optional<std::filesystem::path> activation_root =
          std::nullopt);

  [[nodiscard]] manyforge::content_identity::CanonicalValue Project(
      const manyforge::deployment::RetainedBundle& active_bundle) const;

 private:
  manyforge::deployment::FilesystemVerifiedRetainedModelMapSource model_maps_;
};

}  // namespace manyforge::headless
