#include "manyforge_deployment/structural_model_preparation.hpp"
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "content_identity_internal.hpp"
#include "embedded_structural_model_preparation.hpp"
#include "manyforge_deployment/artifact_codec.hpp"
#include "manyforge_deployment/canonical_value.hpp"
#include "manyforge_deployment/content_identity.hpp"

namespace manyforge::deployment {
namespace {

using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

[[noreturn]] void fail(std::string_view path,
                       const core::ProblemKind kind) {
  throw core::ProblemError(std::string(path), kind);
}

/// The path of member `name` under `label` (the receipt root is the empty
/// label; the boundary adds `preparation_receipt`).
[[nodiscard]] std::string join(std::string_view label, std::string_view name) {
  if (label.empty()) {
    return std::string(name);
  }
  return std::string(label) + "." + std::string(name);
}

[[nodiscard]] std::string at(std::string_view label, std::size_t index) {
  return std::string(label) + "[" + std::to_string(index) + "]";
}

[[nodiscard]] const Object &require_object(const CanonicalValue &value,
                                           std::string_view label) {
  const auto *object = std::get_if<Object>(&value.storage());
  if (object == nullptr) {
    fail(label, core::ProblemKind::wrong_type);
  }
  return *object;
}

[[nodiscard]] const Array &require_array(const CanonicalValue &value,
                                         std::string_view label) {
  const auto *array = std::get_if<Array>(&value.storage());
  if (array == nullptr) {
    fail(label, core::ProblemKind::wrong_type);
  }
  return *array;
}

[[nodiscard]] const CanonicalValue &require_member(const Object &object,
                                                   std::string_view name,
                                                   std::string_view label) {
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [name](const auto &member) { return member.first == name; });
  if (found == object.end()) {
    fail(join(label, name), core::ProblemKind::missing);
  }
  return found->second;
}

void require_shape(const Object &object,
                   std::initializer_list<std::string_view> expected,
                   std::string_view label) {
  for (const auto &member : object) {
    if (std::find(expected.begin(), expected.end(), member.first) ==
        expected.end()) {
      fail(join(label, member.first), core::ProblemKind::unknown_member);
    }
  }
  for (const auto name : expected) {
    (void)require_member(object, name, label);
  }
}

[[nodiscard]] const std::string &require_string(const CanonicalValue &value,
                                                std::string_view label) {
  const auto *text = std::get_if<std::string>(&value.storage());
  if (text == nullptr) {
    fail(label, core::ProblemKind::wrong_type);
  }
  return *text;
}

[[nodiscard]] std::uint64_t
require_nonnegative_integer(const CanonicalValue &value, std::uint64_t maximum,
                            std::string_view label) {
  const auto *number = std::get_if<double>(&value.storage());
  if (number == nullptr) {
    fail(label, core::ProblemKind::wrong_type);
  }
  if (!std::isfinite(*number) || *number < 0.0 ||
      std::floor(*number) != *number ||
      *number > static_cast<double>(maximum)) {
    fail(label, core::ProblemKind::out_of_range);
  }
  return static_cast<std::uint64_t>(*number);
}

[[nodiscard]] bool portable_character(char value) noexcept {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
         (value >= '0' && value <= '9') || value == '.' || value == '_' ||
         value == '-';
}

[[nodiscard]] bool alphanumeric(char value) noexcept {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
         (value >= '0' && value <= '9');
}

void require_safe_segment(std::string_view segment, std::string_view label) {
  if (segment.empty() || segment.size() > 128U ||
      !alphanumeric(segment.front()) ||
      !std::all_of(segment.begin(), segment.end(), portable_character)) {
    fail(label, core::ProblemKind::invalid_identifier);
  }
}

void require_safe_relative_path(std::string_view path, std::string_view label) {
  if (path.empty() || path.size() > 2048U || path.front() == '/' ||
      path.back() == '/' || path.find('\\') != std::string_view::npos) {
    fail(label, core::ProblemKind::invalid_identifier);
  }
  std::size_t offset = 0U;
  while (offset < path.size()) {
    const std::size_t separator = path.find('/', offset);
    const auto segment = path.substr(offset, separator == std::string_view::npos
                                                 ? path.size() - offset
                                                 : separator - offset);
    require_safe_segment(segment, label);
    if (separator == std::string_view::npos) {
      break;
    }
    offset = separator + 1U;
  }
}

void require_package_prefix(std::string_view prefix) {
  constexpr std::string_view kScheme = "package://";
  if (!prefix.starts_with(kScheme) || !prefix.ends_with('/') ||
      prefix.size() > 2048U) {
    fail("accepted_package_uri_prefix", prefix.size() > 2048U
                                             ? core::ProblemKind::too_large
                                             : core::ProblemKind::invalid_identifier);
  }
  require_safe_relative_path(
      prefix.substr(kScheme.size(), prefix.size() - kScheme.size() - 1U),
      "accepted_package_uri_prefix");
}

void require_exact_raw_identity(const CanonicalValue &candidate,
                                std::string_view bytes,
                                std::string_view label) {
  const auto &object = require_object(candidate, label);
  require_shape(object, {"byte_size", "content_digest"}, label);
  const auto size = require_nonnegative_integer(
      require_member(object, "byte_size", label),
      static_cast<std::uint64_t>(kMaxArtifactSafeInteger),
      join(label, "byte_size"));
  const auto &digest =
      require_string(require_member(object, "content_digest", label),
                     join(label, "content_digest"));
  if (size != static_cast<std::uint64_t>(bytes.size()) ||
      !is_sha256_digest(digest) || sha256_digest(bytes) != digest) {
    fail(label, core::ProblemKind::invalid_value);
  }
}

[[nodiscard]] std::string_view
expected_resource_kind(ModelSourceArtifactKind kind, std::string_view label) {
  switch (kind) {
  case ModelSourceArtifactKind::kStlMesh:
  case ModelSourceArtifactKind::kColladaMesh:
    return "mesh";
  case ModelSourceArtifactKind::kPngTexture:
  case ModelSourceArtifactKind::kJpegTexture:
    return "texture";
  case ModelSourceArtifactKind::kUrdfXmlEntrypoint:
  case ModelSourceArtifactKind::kSrdfXmlEntrypoint:
    break;
  }
  fail(label, core::ProblemKind::invalid_value);
}

struct ReceiptArtifact final {
  std::string logical_uri;
  std::string media_type;
  std::uint64_t byte_size;
  core::ContentDigest content_digest;
};

struct SourceReferenceOccurrences final {
  std::string_view kind;
  std::uint64_t count;
};

void add_source_reference(
    std::map<std::string, SourceReferenceOccurrences, std::less<>> &occurrences,
    std::string_view logical_uri, std::string_view kind) {
  const auto found = occurrences.find(logical_uri);
  if (found == occurrences.end()) {
    occurrences.emplace(logical_uri, SourceReferenceOccurrences{kind, 1U});
    return;
  }
  if (found->second.kind != kind ||
      found->second.count == std::numeric_limits<std::uint64_t>::max()) {
    // The original URDF references this logical URI as both a mesh and a
    // texture (or more often than counted).
    fail("original_source.urdf", core::ProblemKind::ambiguous_reference);
  }
  ++found->second.count;
}

void add_geometry_reference(
    std::map<std::string, SourceReferenceOccurrences, std::less<>> &occurrences,
    const UrdfGeometryIr &geometry) {
  const auto *mesh = std::get_if<UrdfMeshGeometryIr>(&geometry);
  if (mesh != nullptr) {
    add_source_reference(occurrences, mesh->logical_uri, "mesh");
  }
}

void add_material_reference(
    std::map<std::string, SourceReferenceOccurrences, std::less<>> &occurrences,
    const UrdfMaterialIr &material) {
  if (material.texture.has_value()) {
    add_source_reference(occurrences, material.texture->logical_uri, "texture");
  }
}

[[nodiscard]] std::map<std::string, SourceReferenceOccurrences, std::less<>>
source_reference_occurrences(
    const SourceVerifiedModelAsset &verified_model_asset) {
  std::map<std::string, SourceReferenceOccurrences, std::less<>> occurrences;
  const auto &urdf = verified_model_asset.source_ir().urdf();
  for (const auto &material : urdf.materials) {
    add_material_reference(occurrences, material);
  }
  for (const auto &link : urdf.links) {
    for (const auto &visual : link.visuals) {
      add_geometry_reference(occurrences, visual.geometry);
      if (visual.material.has_value()) {
        add_material_reference(occurrences, *visual.material);
      }
    }
    for (const auto &collision : link.collisions) {
      add_geometry_reference(occurrences, collision.geometry);
    }
  }
  return occurrences;
}

[[nodiscard]] ReceiptArtifact parse_artifact(const CanonicalValue &candidate,
                                             std::string_view label) {
  const auto &object = require_object(candidate, label);
  require_shape(object,
                {"logical_uri", "media_type", "byte_size", "content_digest"},
                label);
  const auto &logical_uri = require_string(
      require_member(object, "logical_uri", label), join(label, "logical_uri"));
  const auto &media_type = require_string(
      require_member(object, "media_type", label), join(label, "media_type"));
  const auto byte_size = require_nonnegative_integer(
      require_member(object, "byte_size", label),
      static_cast<std::uint64_t>(kMaxArtifactSafeInteger),
      join(label, "byte_size"));
  const auto &digest =
      require_string(require_member(object, "content_digest", label),
                     join(label, "content_digest"));
  if (byte_size == 0U) {
    fail(join(label, "byte_size"), core::ProblemKind::out_of_range);
  }
  if (!is_sha256_digest(digest)) {
    fail(join(label, "content_digest"), core::ProblemKind::invalid_value);
  }
  return {logical_uri, media_type, byte_size, core::ContentDigest(digest)};
}

void verify_prepared_artifacts(
    const Object &prepared_source,
    const SourceVerifiedModelAsset &verified_model_asset) {
  require_shape(prepared_source,
                {"artifacts", "srdf_logical_uri", "urdf_logical_uri"},
                "prepared_source");
  const auto &asset = verified_model_asset.value();
  const auto &urdf_uri = require_string(
      require_member(prepared_source, "urdf_logical_uri", "prepared_source"),
      "prepared_source.urdf_logical_uri");
  if (urdf_uri != asset.expanded_source.urdf_logical_uri) {
    fail("prepared_source.urdf_logical_uri", core::ProblemKind::mismatch);
  }
  const auto &srdf_candidate =
      require_member(prepared_source, "srdf_logical_uri", "prepared_source");
  if (asset.expanded_source.srdf_logical_uri.has_value()) {
    const auto &srdf_uri =
        require_string(srdf_candidate, "prepared_source.srdf_logical_uri");
    if (srdf_uri != *asset.expanded_source.srdf_logical_uri) {
      fail("prepared_source.srdf_logical_uri", core::ProblemKind::mismatch);
    }
  } else if (!std::holds_alternative<std::nullptr_t>(
                 srdf_candidate.storage())) {
    fail("prepared_source.srdf_logical_uri", core::ProblemKind::not_allowed);
  }

  const auto &artifact_candidates = require_array(
      require_member(prepared_source, "artifacts", "prepared_source"),
      "prepared_source.artifacts");
  const auto &plan = verified_model_asset.retrieval_plan().artifacts();
  const auto &verified = verified_model_asset.verified_artifacts();
  if (artifact_candidates.size() != plan.size() ||
      verified.size() != plan.size()) {
    fail("prepared_source.artifacts", core::ProblemKind::cardinality);
  }

  std::map<std::string, const ModelSourceRetrievalPlanRow *, std::less<>>
      plan_by_uri;
  for (const auto &row : plan) {
    plan_by_uri.emplace(row.logical_uri, &row);
  }
  std::map<std::string, const VerifiedModelSourceArtifact *, std::less<>>
      verified_by_uri;
  for (const auto &row : verified) {
    verified_by_uri.emplace(row.logical_uri, &row);
  }

  std::string previous;
  for (std::size_t index = 0U; index < artifact_candidates.size(); ++index) {
    const auto row_path = at("prepared_source.artifacts", index);
    const auto artifact = parse_artifact(artifact_candidates[index], row_path);
    if (!previous.empty() && artifact.logical_uri <= previous) {
      fail(row_path, core::ProblemKind::not_canonical);
    }
    previous = artifact.logical_uri;
    const auto expected = plan_by_uri.find(artifact.logical_uri);
    const auto proof = verified_by_uri.find(artifact.logical_uri);
    if (expected == plan_by_uri.end() || proof == verified_by_uri.end()) {
      fail(join(row_path, "logical_uri"), core::ProblemKind::unknown_reference);
    }
    const auto &plan_row = *expected->second;
    const auto &verified_row = *proof->second;
    if (artifact.media_type != plan_row.media_type ||
        artifact.byte_size != plan_row.byte_size ||
        artifact.content_digest != plan_row.content_digest ||
        verified_row.media_type != plan_row.media_type ||
        verified_row.byte_size != plan_row.byte_size ||
        verified_row.content_digest != plan_row.content_digest ||
        verified_row.resolved_store_key != plan_row.expected_store_key) {
      fail(row_path, core::ProblemKind::stale);
    }
  }
}

void verify_resource_rewrites(
    const CanonicalValue &candidate, std::string_view package_prefix,
    const SourceVerifiedModelAsset &verified_model_asset) {
  const auto &rewrites = require_array(candidate, "resource_rewrites");
  std::map<std::string, const ModelSourceRetrievalPlanRow *, std::less<>>
      dependencies;
  const auto &asset = verified_model_asset.value();
  for (const auto &row : verified_model_asset.retrieval_plan().artifacts()) {
    if (row.logical_uri != asset.expanded_source.urdf_logical_uri &&
        (!asset.expanded_source.srdf_logical_uri.has_value() ||
         row.logical_uri != *asset.expanded_source.srdf_logical_uri)) {
      dependencies.emplace(row.logical_uri, &row);
    }
  }
  if (rewrites.size() != dependencies.size()) {
    fail("resource_rewrites", core::ProblemKind::cardinality);
  }
  const auto occurrences = source_reference_occurrences(verified_model_asset);
  if (occurrences.size() != dependencies.size()) {
    // The original URDF's resource references differ from the verified
    // source's dependency closure.
    fail("original_source.urdf", core::ProblemKind::stale);
  }

  std::set<std::string, std::less<>> covered;
  std::string previous;
  for (std::size_t index = 0U; index < rewrites.size(); ++index) {
    const auto label = at("resource_rewrites", index);
    const auto &rewrite = require_object(rewrites[index], label);
    require_shape(rewrite,
                  {"asset_uri", "byte_size", "content_digest", "kind",
                   "media_type", "occurrence_count", "original_package_uri",
                   "relative_path"},
                  label);
    const auto &asset_uri =
        require_string(require_member(rewrite, "asset_uri", label),
                       join(label, "asset_uri"));
    if (!previous.empty() && asset_uri <= previous) {
      fail(label, core::ProblemKind::not_canonical);
    }
    previous = asset_uri;
    const auto expected = dependencies.find(asset_uri);
    if (expected == dependencies.end()) {
      fail(join(label, "asset_uri"), core::ProblemKind::unknown_reference);
    }
    if (!covered.emplace(asset_uri).second) {
      fail(join(label, "asset_uri"), core::ProblemKind::duplicate);
    }
    const auto &row = *expected->second;
    const auto source_occurrence = occurrences.find(asset_uri);
    if (source_occurrence == occurrences.end()) {
      fail(join(label, "asset_uri"), core::ProblemKind::unknown_reference);
    }
    const auto byte_size = require_nonnegative_integer(
        require_member(rewrite, "byte_size", label),
        static_cast<std::uint64_t>(kMaxArtifactSafeInteger),
        join(label, "byte_size"));
    const auto &digest = require_string(
        require_member(rewrite, "content_digest", label),
        join(label, "content_digest"));
    const auto &kind =
        require_string(require_member(rewrite, "kind", label),
                       join(label, "kind"));
    const auto &media_type = require_string(
        require_member(rewrite, "media_type", label),
        join(label, "media_type"));
    const auto occurrence_count = require_nonnegative_integer(
        require_member(rewrite, "occurrence_count", label),
        kMaxModelSourceXmlElementCount, join(label, "occurrence_count"));
    const auto &original_uri = require_string(
        require_member(rewrite, "original_package_uri", label),
        join(label, "original_package_uri"));
    const auto &relative_path = require_string(
        require_member(rewrite, "relative_path", label),
        join(label, "relative_path"));
    require_safe_relative_path(relative_path, join(label, "relative_path"));
    if (occurrence_count != source_occurrence->second.count ||
        kind != source_occurrence->second.kind || byte_size != row.byte_size ||
        digest != row.content_digest.value() || media_type != row.media_type ||
        kind != expected_resource_kind(row.artifact_kind,
                                       join(label, "kind")) ||
        original_uri != std::string(package_prefix) + relative_path) {
      fail(label, core::ProblemKind::stale);
    }
  }
  if (covered.size() != dependencies.size()) {
    fail("resource_rewrites", core::ProblemKind::missing);
  }
}

void verify_removed_top_level_counts(const CanonicalValue &candidate) {
  const auto &counts = require_object(candidate, "removed_top_level_elements");
  require_shape(counts, {"gazebo", "ros2_control", "transmission"},
                "removed_top_level_elements");
  std::uint64_t aggregate = 0U;
  for (const auto name : {"gazebo", "ros2_control", "transmission"}) {
    const auto count = require_nonnegative_integer(
        require_member(counts, name, "removed_top_level_elements"),
        kMaxModelSourceXmlElementCount, join("removed_top_level_elements", name));
    if (count > kMaxModelSourceXmlElementCount - aggregate) {
      fail(join("removed_top_level_elements", name), core::ProblemKind::too_large);
    }
    aggregate += count;
  }
}

void verify_removed_nested_counts(const CanonicalValue &candidate) {
  const auto &counts = require_object(candidate, "removed_nested_elements");
  require_shape(counts, {"collision.surface"}, "removed_nested_elements");
  static_cast<void>(require_nonnegative_integer(
      require_member(counts, "collision.surface", "removed_nested_elements"),
      kMaxModelSourceXmlElementCount,
      "removed_nested_elements.collision.surface"));
}

void verify_removed_duplicate_srdf_counts(const CanonicalValue &candidate) {
  const auto &counts =
      require_object(candidate, "removed_duplicate_srdf_elements");
  require_shape(counts, {"disable_collisions"},
                "removed_duplicate_srdf_elements");
  static_cast<void>(require_nonnegative_integer(
      require_member(counts, "disable_collisions",
                     "removed_duplicate_srdf_elements"),
      kMaxModelSourceXmlElementCount,
      "removed_duplicate_srdf_elements.disable_collisions"));
}

} // namespace

BuildQualifiedStructuralModelPreparation
verify_build_qualified_structural_model_preparation(
    std::string_view canonical_receipt_bytes,
    std::string_view original_urdf_bytes,
    std::optional<std::string_view> original_srdf_bytes,
    const SourceVerifiedModelAsset &verified_model_asset) {
  try {
    const auto parsed = parse_strict_json_model_yaml(canonical_receipt_bytes);
    const auto &root = parsed.root();
    const auto &object = require_object(root, "");
    require_shape(object,
                  {"accepted_package_uri_prefix", "api_version", "build_digest",
                   "configuration_digest", "generator_id", "generator_version",
                   "model_asset_id", "original_source", "prepared_source",
                   "removed_duplicate_srdf_elements", "removed_nested_elements",
                   "removed_top_level_elements", "resource_rewrites"},
                  "");
    if (canonical_json(root) != canonical_receipt_bytes) {
      fail("", core::ProblemKind::not_canonical);
    }

    const auto &api_version = require_string(
        require_member(object, "api_version", ""),
        "api_version");
    const auto &generator_id = require_string(
        require_member(object, "generator_id", ""),
        "generator_id");
    const auto &generator_version = require_string(
        require_member(object, "generator_version", ""),
        "generator_version");
    const auto &build_digest = require_string(
        require_member(object, "build_digest", ""),
        "build_digest");
    const auto &configuration_digest = require_string(
        require_member(object, "configuration_digest", ""),
        "configuration_digest");
    if (api_version != kStructuralModelPreparationApiVersion) {
      fail("api_version", core::ProblemKind::invalid_value);
    }
    if (generator_id != kStructuralModelPreparationGeneratorId) {
      fail("generator_id", core::ProblemKind::invalid_value);
    }
    if (generator_version != kStructuralModelPreparationGeneratorVersion) {
      fail("generator_version", core::ProblemKind::invalid_value);
    }
    if (build_digest !=
        detail::kStructuralModelPreparationGeneratorBuildDigest) {
      fail("build_digest", core::ProblemKind::invalid_value);
    }
    if (!is_sha256_digest(configuration_digest)) {
      fail("configuration_digest", core::ProblemKind::invalid_value);
    }
    const detail::ContentIdentitySpec identity_spec{
        std::string(kStructuralModelPreparationConfigurationIdentityDomain),
        std::string(kStructuralModelPreparationApiVersion),
        "configuration_digest", detail::ContentIdentityRootShape::kDocument};
    if (!detail::verify_content_identity(root, identity_spec)) {
      fail("configuration_digest", core::ProblemKind::stale);
    }

    const auto &model_asset_id = require_string(
        require_member(object, "model_asset_id", ""),
        "model_asset_id");
    if (model_asset_id != verified_model_asset.value().model_asset_id.value()) {
      fail("model_asset_id", core::ProblemKind::mismatch);
    }
    const auto &package_prefix =
        require_string(require_member(object, "accepted_package_uri_prefix",
                                      ""),
                       "accepted_package_uri_prefix");
    require_package_prefix(package_prefix);

    const auto &original_source = require_object(
        require_member(object, "original_source", ""),
        "original_source");
    require_shape(original_source, {"srdf", "urdf"}, "original_source");
    require_exact_raw_identity(
        require_member(original_source, "urdf", "original_source"),
        original_urdf_bytes, "original_source.urdf");
    const auto &srdf =
        require_member(original_source, "srdf", "original_source");
    if (original_srdf_bytes.has_value() !=
        verified_model_asset.value()
            .expanded_source.srdf_logical_uri.has_value()) {
      fail("original_source.srdf", core::ProblemKind::stale);
    }
    if (original_srdf_bytes.has_value()) {
      require_exact_raw_identity(srdf, *original_srdf_bytes,
                                 "original_source.srdf");
    } else if (!std::holds_alternative<std::nullptr_t>(srdf.storage())) {
      fail("original_source.srdf", core::ProblemKind::not_allowed);
    }

    const auto &prepared_source = require_object(
        require_member(object, "prepared_source", ""),
        "prepared_source");
    verify_prepared_artifacts(prepared_source, verified_model_asset);
    verify_resource_rewrites(
        require_member(object, "resource_rewrites", ""),
        package_prefix, verified_model_asset);
    verify_removed_top_level_counts(require_member(
        object, "removed_top_level_elements", ""));
    verify_removed_nested_counts(require_member(
        object, "removed_nested_elements", ""));
    verify_removed_duplicate_srdf_counts(require_member(
        object, "removed_duplicate_srdf_elements", ""));

    return BuildQualifiedStructuralModelPreparation(
        core::RetainedGeneratorRecordDTO{
            core::GeneratorId(generator_id),
            core::GeneratorVersion(generator_version),
            core::ContentDigest(build_digest),
            core::ContentDigest(configuration_digest),
        },
        verified_model_asset, std::string(canonical_receipt_bytes));
  } catch (const core::ProblemError &error) {
    throw error.Within("preparation_receipt");
  } catch (const std::invalid_argument &error) {
    throw core::ProblemError("preparation_receipt", core::ProblemKind::syntax,
                             error.what());
  }
}

} // namespace manyforge::deployment
