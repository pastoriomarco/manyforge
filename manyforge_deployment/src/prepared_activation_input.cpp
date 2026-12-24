#include <manyforge_deployment/prepared_activation_input.hpp>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <manyforge_deployment/perception_component.hpp>

#include "verified_retained_bundle_internal.hpp"
#include "prepared_catalog_source_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <variant>

namespace manyforge::deployment {
namespace {

inline constexpr std::size_t kMaxPreparedArtifactCount = 4096U;
inline constexpr std::size_t kMaxPreparedArtifactBytes = 16U * 1024U * 1024U;
inline constexpr std::size_t kMaxPreparedClosureBytes = 96U * 1024U * 1024U;

[[nodiscard]] const CanonicalValue::Object &
object(const CanonicalValue &value, const std::string_view path) {
  const auto *result = std::get_if<CanonicalValue::Object>(&value.storage());
  if (result == nullptr)
    throw core::ProblemError(std::string(path), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const CanonicalValue::Array &
array(const CanonicalValue &value, const std::string_view path) {
  const auto *result = std::get_if<CanonicalValue::Array>(&value.storage());
  if (result == nullptr)
    throw core::ProblemError(std::string(path), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const CanonicalValue &member(const CanonicalValue &value,
                                           const std::string_view name) {
  const auto *result = value.find_object_member(name);
  if (result == nullptr)
    throw core::ProblemError(std::string(name), core::ProblemKind::missing);
  return *result;
}

[[nodiscard]] const std::string &text(const CanonicalValue &value,
                                      const std::string_view name) {
  const auto *result = std::get_if<std::string>(&value.storage());
  if (result == nullptr)
    throw core::ProblemError(std::string(name), core::ProblemKind::wrong_type);
  if (result->empty())
    throw core::ProblemError(std::string(name), core::ProblemKind::empty);
  return *result;
}

/// `label` empty: the fields of the prepared input's root object.
void require_exact_fields(const CanonicalValue &value,
                          const std::set<std::string, std::less<>> &expected,
                          const std::string_view label) {
  const auto at = [&](const std::string &name) {
    return label.empty() ? name : std::string(label) + "." + name;
  };
  std::set<std::string, std::less<>> actual;
  for (const auto &[name, ignored] : object(value, label.empty() ? "$" : label)) {
    static_cast<void>(ignored);
    actual.insert(name);
  }
  if (actual == expected) return;
  for (const auto &name : expected) {
    if (!actual.contains(name))
      throw core::ProblemError(at(name), core::ProblemKind::missing);
  }
  for (const auto &name : actual) {
    if (!expected.contains(name))
      throw core::ProblemError(at(name), core::ProblemKind::unknown_member);
  }
  throw core::ProblemError(label.empty() ? "$" : std::string(label),
                           core::ProblemKind::mismatch);
}

void require_digest(const std::string &value, const std::string_view name) {
  if (!is_sha256_digest(value))
    throw core::ProblemError(std::string(name),
                             core::ProblemKind::invalid_identifier);
}

[[nodiscard]] std::size_t size_value(const CanonicalValue &value,
                                     const std::string_view label) {
  const auto *number = std::get_if<double>(&value.storage());
  if (number == nullptr || !std::isfinite(*number) || *number < 0.0 ||
      std::floor(*number) != *number ||
      *number > static_cast<double>(kMaxPreparedArtifactBytes)) {
    throw core::ProblemError(std::string(label), core::ProblemKind::out_of_range);
  }
  return static_cast<std::size_t>(*number);
}

[[nodiscard]] int base64_value(const char value) noexcept {
  if (value >= 'A' && value <= 'Z') return value - 'A';
  if (value >= 'a' && value <= 'z') return value - 'a' + 26;
  if (value >= '0' && value <= '9') return value - '0' + 52;
  if (value == '+') return 62;
  if (value == '/') return 63;
  return -1;
}

void decode_base64_chunk(const std::string_view encoded, std::string &output,
                         const std::string_view label) {
  if (encoded.empty() || encoded.size() % 4U != 0U ||
      encoded.size() > 512U * 1024U) {
    throw core::ProblemError(std::string(label), core::ProblemKind::syntax);
  }
  for (std::size_t offset = 0U; offset < encoded.size(); offset += 4U) {
    const bool third_padding = encoded[offset + 2U] == '=';
    const bool fourth_padding = encoded[offset + 3U] == '=';
    if ((third_padding && !fourth_padding) ||
        ((third_padding || fourth_padding) && offset + 4U != encoded.size())) {
      throw core::ProblemError(std::string(label), core::ProblemKind::syntax);
    }
    const int first = base64_value(encoded[offset]);
    const int second = base64_value(encoded[offset + 1U]);
    const int third = third_padding ? 0 : base64_value(encoded[offset + 2U]);
    const int fourth = fourth_padding ? 0 : base64_value(encoded[offset + 3U]);
    if (first < 0 || second < 0 || third < 0 || fourth < 0 ||
        (third_padding && (second & 0x0f) != 0) ||
        (fourth_padding && !third_padding && (third & 0x03) != 0)) {
      throw core::ProblemError(std::string(label),
                               core::ProblemKind::not_canonical);
    }
    output.push_back(static_cast<char>((first << 2) | (second >> 4)));
    if (!third_padding) {
      output.push_back(static_cast<char>(((second & 0x0f) << 4) | (third >> 2)));
    }
    if (!fourth_padding) {
      output.push_back(static_cast<char>(((third & 0x03) << 6) | fourth));
    }
  }
}

[[nodiscard]] std::vector<PreparedActivationArtifact>
parse_artifacts(const CanonicalValue &value, const std::string_view label,
                std::size_t &total_bytes) {
  const auto &rows = array(value, label);
  if (rows.size() > kMaxPreparedArtifactCount) {
    throw core::ProblemError(std::string(label), core::ProblemKind::too_large);
  }
  std::vector<PreparedActivationArtifact> result;
  result.reserve(rows.size());
  std::string previous_key;
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const auto row_label = std::string(label) + "[" + std::to_string(index) + "]";
    require_exact_fields(rows[index],
                         {"byte_size", "chunks", "content_addressed_store_key",
                          "content_digest", "encoding"},
                         row_label);
    const auto &key = text(member(rows[index], "content_addressed_store_key"),
                           row_label + ".content_addressed_store_key");
    const auto &digest = text(member(rows[index], "content_digest"),
                              row_label + ".content_digest");
    require_digest(digest, row_label + ".content_digest");
    const bool valid_key = key.size() <= 1024U && key.front() != '/' &&
                           key.find('\\') == std::string::npos &&
                           key.find("../") == std::string::npos &&
                           key.find("/..") == std::string::npos &&
                           std::ranges::all_of(key, [](const unsigned char value) {
                             return (value >= 'a' && value <= 'z') ||
                                    (value >= 'A' && value <= 'Z') ||
                                    (value >= '0' && value <= '9') ||
                                    value == '/' || value == '.' || value == '_' ||
                                    value == '-' || value == ':';
                           });
    if (!valid_key || (!previous_key.empty() && key <= previous_key)) {
      throw core::ProblemError(row_label + ".content_addressed_store_key",
                               core::ProblemKind::not_canonical);
    }
    previous_key = key;
    if (text(member(rows[index], "encoding"), row_label + ".encoding") != "base64") {
      throw core::ProblemError(row_label + ".encoding",
                               core::ProblemKind::unsupported);
    }
    const auto declared_size =
        size_value(member(rows[index], "byte_size"), row_label + ".byte_size");
    std::string bytes;
    bytes.reserve(declared_size);
    const auto &chunks = array(member(rows[index], "chunks"), row_label + ".chunks");
    if (chunks.empty() || chunks.size() > 128U) {
      throw core::ProblemError(row_label + ".chunks",
                               core::ProblemKind::cardinality);
    }
    for (std::size_t chunk = 0U; chunk < chunks.size(); ++chunk) {
      const auto chunk_label = row_label + ".chunks[" + std::to_string(chunk) + "]";
      decode_base64_chunk(text(chunks[chunk], chunk_label), bytes, chunk_label);
      if (bytes.size() > declared_size) {
        throw core::ProblemError(row_label + ".chunks",
                                 core::ProblemKind::out_of_range);
      }
    }
    if (bytes.size() != declared_size || sha256_digest(bytes) != digest) {
      throw core::ProblemError(row_label, core::ProblemKind::integrity_failed);
    }
    if (total_bytes > kMaxPreparedClosureBytes - bytes.size()) {
      throw core::ProblemError("activation_payload.artifact_closure",
                               core::ProblemKind::too_large);
    }
    total_bytes += bytes.size();
    result.push_back({core::ContentAddressedStoreKey(key),
                      core::ContentDigest(digest), std::move(bytes)});
  }
  return result;
}

[[nodiscard]] const std::string &artifact_bytes(
    const std::vector<PreparedActivationArtifact> &artifacts,
    const core::RetainedArtifactRefDTO &reference) {
  const auto found = std::find_if(artifacts.begin(), artifacts.end(),
                                  [&](const auto &artifact) {
    return artifact.content_addressed_store_key ==
               reference.content_addressed_store_key &&
           artifact.content_digest == reference.content_digest &&
           artifact.bytes.size() == reference.byte_size;
  });
  if (found == artifacts.end()) {
    throw core::ProblemError("activation_payload.raw_artifacts",
                             core::ProblemKind::missing);
  }
  return found->bytes;
}

void collect_scene_mesh_uris(const CanonicalValue &value,
                             std::set<std::string> &uris) {
  if (const auto *members = std::get_if<CanonicalValue::Object>(&value.storage())) {
    const auto *type = value.find_object_member("type");
    const auto *uri = value.find_object_member("mesh_resource_uri");
    if (type != nullptr && type->is_string() && type->as_string() == "mesh" &&
        uri != nullptr && uri->is_string()) {
      uris.insert(uri->as_string());
    }
    for (const auto &[name, child] : *members) {
      static_cast<void>(name);
      collect_scene_mesh_uris(child, uris);
    }
  } else if (const auto *items =
                 std::get_if<CanonicalValue::Array>(&value.storage())) {
    for (const auto &child : *items) collect_scene_mesh_uris(child, uris);
  }
}

/// `scene_meshes`: rows sorted by URI, each naming a carried raw artifact of
/// exactly that digest and size.
[[nodiscard]] std::vector<PreparedSceneMesh>
parse_scene_meshes(const CanonicalValue &value,
                   const std::vector<PreparedActivationArtifact> &raw_artifacts) {
  const auto &rows = array(value, "scene_meshes");
  if (rows.size() > kMaxPreparedArtifactCount) {
    throw core::ProblemError("scene_meshes", core::ProblemKind::too_large);
  }
  std::vector<PreparedSceneMesh> result;
  result.reserve(rows.size());
  for (std::size_t index = 0U; index < rows.size(); ++index) {
    const auto row_label = "scene_meshes[" + std::to_string(index) + "]";
    require_exact_fields(rows[index],
                         {"byte_size", "content_digest", "resource_uri"},
                         row_label);
    const auto &uri =
        text(member(rows[index], "resource_uri"), row_label + ".resource_uri");
    if (uri.size() > 4096U)
      throw core::ProblemError(row_label + ".resource_uri",
                               core::ProblemKind::too_large);
    if (!result.empty() && uri <= result.back().resource_uri) {
      throw core::ProblemError(row_label + ".resource_uri",
                               core::ProblemKind::not_canonical);
    }
    const auto &digest = text(member(rows[index], "content_digest"),
                              row_label + ".content_digest");
    require_digest(digest, row_label + ".content_digest");
    const auto byte_size =
        size_value(member(rows[index], "byte_size"), row_label + ".byte_size");
    if (std::none_of(raw_artifacts.begin(), raw_artifacts.end(),
                     [&](const auto &artifact) {
                       return artifact.content_digest.value() == digest &&
                              artifact.bytes.size() == byte_size;
                     })) {
      throw core::ProblemError(row_label + ".content_digest",
                               core::ProblemKind::unknown_reference);
    }
    result.push_back({uri, core::ContentDigest(digest), byte_size});
  }
  return result;
}

} // namespace

std::vector<std::string>
program_scene_mesh_uris(const CanonicalValue &normalized_program) {
  std::set<std::string> uris;
  collect_scene_mesh_uris(normalized_program, uris);
  return {uris.begin(), uris.end()};
}

std::vector<std::string>
activation_scene_mesh_uris(const CanonicalValue &normalized_program,
                           const RetainedBundle &bundle) {
  std::set<std::string> uris;
  collect_scene_mesh_uris(normalized_program, uris);
  for (const auto &perception : PerceptionSceneConfigurations(bundle))
    uris.insert(perception.workpiece_mesh_resource_uris.begin(),
                perception.workpiece_mesh_resource_uris.end());
  return {uris.begin(), uris.end()};
}

CanonicalValue prepared_scene_meshes_value(std::vector<PreparedSceneMesh> meshes) {
  std::ranges::sort(meshes, {}, &PreparedSceneMesh::resource_uri);
  CanonicalValue::Array rows;
  rows.reserve(meshes.size());
  for (auto &mesh : meshes) {
    rows.emplace_back(CanonicalValue::Object{
        {"byte_size", CanonicalValue(static_cast<double>(mesh.byte_size))},
        {"content_digest", CanonicalValue(mesh.content_digest.value())},
        {"resource_uri", CanonicalValue(std::move(mesh.resource_uri))},
    });
  }
  return CanonicalValue(std::move(rows));
}

core::Result<PreparedActivationProgramOutcomeDTO>
parse_prepared_activation_program_outcome(const CanonicalValue &prepared) {
  using Reply = core::Result<PreparedActivationProgramOutcomeDTO>;
  const auto headless = [](std::string path, const core::ProblemKind kind) {
    return core::ProblemError(std::move(path), kind)
        .AsError("headless_source_invalid");
  };
  const auto string_value =
      [&](const CanonicalValue &object,
          std::string_view field) -> core::Result<std::string> {
    const auto *value = object.find_object_member(field);
    if (!value)
      return core::Result<std::string>::Err(
          headless(std::string(field), core::ProblemKind::missing));
    if (!value->is_string() || value->as_string().empty())
      return core::Result<std::string>::Err(
          headless(std::string(field),
                   value->is_string() ? core::ProblemKind::empty
                                      : core::ProblemKind::wrong_type));
    return core::Result<std::string>::Ok(value->as_string());
  };
  const auto invalid = [](std::string path, const core::ProblemKind kind) {
    return Reply::Err(core::ProblemError(std::move(path), kind)
                          .AsError("program_applied_selection_invalid"));
  };
  const auto *outcome = prepared.find_object_member("program_outcome");
  if (!outcome) return Reply::Err(headless("program_outcome", core::ProblemKind::missing));
  const auto kind = string_value(*outcome, "kind");
  if (!kind.ok())
    return Reply::Err(kind.error());
  if (kind.value() == "no_program") {
    if (!outcome->is_object() || outcome->as_object().size() != 1U)
      return invalid("program_outcome", core::ProblemKind::mismatch);
    const auto *revision = prepared.find_object_member("program_revision");
    if (!revision)
      return Reply::Err(headless("program_revision", core::ProblemKind::missing));
    if (!revision->is_null())
      return invalid("program_outcome", core::ProblemKind::mismatch);
    return Reply::Ok({});
  }
  if (kind.value() == "bound") {
    const auto binding = string_value(*outcome, "program_binding_id");
    if (!binding.ok())
      return Reply::Err(binding.error());
    return Reply::Ok({core::ProgramBindingId(binding.value()), std::nullopt});
  }
  if (kind.value() != "non_executable")
    return invalid("program_outcome.kind", core::ProblemKind::unsupported);
  const auto *encoded = outcome->find_object_member("outcome");
  if (!encoded) return Reply::Err(headless("outcome", core::ProblemKind::missing));
  try {
    auto decoded = DecodeProgramNonExecutableOutcome(canonical_json(*encoded));
    const std::pair<std::string_view, std::string_view> fields[] = {
        {"program_revision", decoded.program_revision.value()},
        {"retained_bundle_id", decoded.retained_bundle_id.value()},
        {"graph_revision", decoded.graph_revision.value()}};
    for (const auto &[field, expected] : fields) {
      const auto actual = string_value(prepared, field);
      if (!actual.ok())
        return Reply::Err(actual.error());
      if (actual.value() != expected)
        return invalid("program_outcome", core::ProblemKind::mismatch);
    }
    return Reply::Ok({std::nullopt, std::move(decoded)});
  } catch (const core::ProblemError &error) {
    // The decoder's typed problem, nested under the outcome.
    return Reply::Err(error.Within("program_outcome")
                          .AsError("program_applied_selection_invalid"));
  }
}

PreparedScenarioOrigin
parse_prepared_activation_origin(const CanonicalValue &value) {
  if (text(member(value, "kind"), "origin.kind") != "scenario")
    throw core::ProblemError("origin.kind", core::ProblemKind::unsupported);
  require_exact_fields(
      value,
      {"kind", "scenario_id", "source_document_digest", "project_path"},
      "origin");
  const auto &scenario = text(member(value, "scenario_id"), "origin.scenario_id");
  if (scenario.size() > 256U)
    throw core::ProblemError("origin.scenario_id",
                             core::ProblemKind::too_large);
  const auto &source = text(member(value, "source_document_digest"), "origin.source_document_digest");
  require_digest(source, "origin.source_document_digest");
  const auto &project =
      text(member(value, "project_path"), "origin.project_path");
  const std::filesystem::path path(project);
  if (project.size() > 4096U || project.find('\0') != std::string::npos ||
      !path.is_absolute() ||
      path.lexically_normal().generic_string() != project ||
      (project.size() > 1U && project.back() == '/'))
    throw core::ProblemError("origin.project_path",
                             core::ProblemKind::invalid_value);
  return PreparedScenarioOrigin{scenario, core::ContentDigest(source),
                                project};
}

CanonicalValue prepared_activation_origin_value(const PreparedScenarioOrigin &origin) {
  return CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue("scenario")},
      {"scenario_id", CanonicalValue(origin.scenario_id)},
      {"source_document_digest",
       CanonicalValue(origin.source_document_digest.value())},
      {"project_path", CanonicalValue(origin.project_path)}});
}

PreparedActivationInput::PreparedActivationInput(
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
    VerifiedPreparedActivationClosure closure)
    : prepared_activation_id_(std::move(prepared_activation_id)),
      origin_(std::move(origin)),
      captured_input_digest_(std::move(captured_input_digest)),
      deployment_revision_(std::move(deployment_revision)),
      retained_bundle_id_(std::move(retained_bundle_id)),
      graph_revision_(std::move(graph_revision)),
      program_revision_(std::move(program_revision)),
      program_binding_id_(std::move(program_binding_id)),
      program_outcome_(std::move(program_outcome)),
      node_environment_digest_(std::move(node_environment_digest)),
      assistant_mode_(std::move(assistant_mode)),
      scene_meshes_(std::move(scene_meshes)),
      normalized_root_(std::move(normalized_root)), closure_(std::move(closure)) {}

PreparedActivationInput
parse_prepared_activation_input(const CanonicalValue &value) {
  // Development cutover: only the current version opens. v3/v4 carried the
  // removed launch-time typed_parameter_overrides and are refused, never
  // reinterpreted; Program parameters always take their Program defaults.
  if (const auto *schema = value.find_object_member("schema_version");
      schema != nullptr &&
      std::get_if<std::string>(&schema->storage()) != nullptr &&
      std::get<std::string>(schema->storage()) !=
          kPreparedActivationInputSchemaVersion) {
    core::ValidationProblem problem;
    problem.path = "schema_version";
    problem.problem = core::ProblemKind::version_unsupported;
    link::ExpectedTokenT expected;
    expected.token = std::string(kPreparedActivationInputSchemaVersion);
    problem.expected.Set(std::move(expected));
    throw core::ProblemError(std::move(problem));
  }
  require_exact_fields(
      value,
      {"activation_payload", "assistant_mode", "captured_input_digest",
       "deployment_revision", "graph_revision", "node_environment_digest",
       "prepared_activation_id", "program_outcome", "program_revision",
       "retained_bundle_id", "origin", "scene_meshes", "schema_version"},
      "");
  const auto &schema = text(member(value, "schema_version"), "schema_version");
  if (schema != kPreparedActivationInputSchemaVersion) {
    throw core::ProblemError("schema_version",
                             core::ProblemKind::version_unsupported);
  }
  const auto &prepared_id =
      text(member(value, "prepared_activation_id"), "prepared_activation_id");
  auto origin = parse_prepared_activation_origin(member(value, "origin"));
  const auto &captured_digest =
      text(member(value, "captured_input_digest"), "captured_input_digest");
  const auto &deployment_revision =
      text(member(value, "deployment_revision"), "deployment_revision");
  const auto &retained_bundle_id =
      text(member(value, "retained_bundle_id"), "retained_bundle_id");
  const auto &graph_revision =
      text(member(value, "graph_revision"), "graph_revision");
  // Exactly one outcome: bound, named non-executable, or explicitly absent.
  const auto &outcome_value = member(value, "program_outcome");
  const auto &outcome_kind =
      text(member(outcome_value, "kind"), "program_outcome.kind");
  std::optional<std::string> program_binding_id;
  std::optional<ProgramNonExecutableOutcomeDTO> program_outcome;
  const bool no_program = outcome_kind == "no_program";
  if (no_program) {
    require_exact_fields(outcome_value, {"kind"}, "program_outcome");
    if (!member(value, "program_revision").is_null()) {
      throw core::ProblemError("program_revision",
                               core::ProblemKind::not_allowed);
    }
  } else if (outcome_kind == "bound") {
    require_exact_fields(outcome_value, {"kind", "program_binding_id"},
                         "program_outcome");
    program_binding_id = text(member(outcome_value, "program_binding_id"),
                              "program_outcome.program_binding_id");
  } else if (outcome_kind == "non_executable") {
    require_exact_fields(outcome_value, {"kind", "outcome"}, "program_outcome");
    try {
      program_outcome = DecodeProgramNonExecutableOutcome(
          canonical_json(member(outcome_value, "outcome")));
    } catch (const core::ProblemError &error) {
      throw error.Within("program_outcome");
    }
  } else {
    throw core::ProblemError("program_outcome.kind",
                             core::ProblemKind::unsupported);
  }
  const auto &node_environment_digest =
      text(member(value, "node_environment_digest"), "node_environment_digest");
  require_digest(prepared_id, "prepared_activation_id");
  require_digest(captured_digest, "captured_input_digest");
  require_digest(deployment_revision, "deployment_revision");
  require_digest(retained_bundle_id, "retained_bundle_id");
  require_digest(graph_revision, "graph_revision");
  std::optional<core::ProgramRevision> program_revision;
  if (!no_program) {
    const auto &revision = text(member(value, "program_revision"), "program_revision");
    require_digest(revision, "program_revision");
    program_revision = core::ProgramRevision(revision);
  }
  if (program_binding_id.has_value()) {
    require_digest(*program_binding_id, "program_binding_id");
  }
  require_digest(node_environment_digest, "node_environment_digest");
  const auto &assistant_mode = text(member(value, "assistant_mode"), "assistant_mode");
  if (assistant_mode != "required" && assistant_mode != "optional") {
    throw core::ProblemError("assistant_mode", core::ProblemKind::unsupported);
  }

  CanonicalValue::Object identity;
  for (const auto &[name, field] : object(value, "$")) {
    if (name != "prepared_activation_id") identity.emplace_back(name, field);
  }
  if (sha256_digest(canonical_json(CanonicalValue(std::move(identity)))) !=
      prepared_id) {
    throw core::ProblemError("prepared_activation_id",
                             core::ProblemKind::integrity_failed);
  }

  const auto &payload = member(value, "activation_payload");
  require_exact_fields(payload,
                       {"catalog_artifacts", "program", "program_binding",
                        "raw_artifacts",
                        "retained_bundle"},
                       "activation_payload");
  auto bundle = detail::RetainedBundleReloadAuthority::reload(
      canonical_json(member(payload, "retained_bundle")));
  if (bundle == nullptr || bundle->retained_bundle_id().value() != retained_bundle_id ||
      bundle->value().deployment_revision.value() != deployment_revision ||
      bundle->value().cell_graph.graph_revision.value() != graph_revision ||
      bundle->value().catalogs.node_environment.environment_digest.value() !=
          node_environment_digest ||
      bundle->value().compiled_products.symbol_role_maps.size() > 1U) {
    throw core::ProblemError("activation_payload.retained_bundle",
                             core::ProblemKind::mismatch);
  }
  std::size_t artifact_bytes_total = 0U;
  auto raw_artifacts = parse_artifacts(member(payload, "raw_artifacts"),
                                       "activation_payload.raw_artifacts",
                                       artifact_bytes_total);
  auto catalog_artifacts = parse_artifacts(
      member(payload, "catalog_artifacts"),
      "activation_payload.catalog_artifacts", artifact_bytes_total);
  auto scene_meshes =
      parse_scene_meshes(member(value, "scene_meshes"), raw_artifacts);
  // Capture the carried Program's meshes and perception workpiece meshes.
  {
    std::vector<std::string> captured_uris;
    captured_uris.reserve(scene_meshes.size());
    for (const auto &mesh : scene_meshes) captured_uris.push_back(mesh.resource_uri);
    if (captured_uris != activation_scene_mesh_uris(member(payload, "program"), *bundle)) {
      throw core::ProblemError("scene_meshes", core::ProblemKind::mismatch);
    }
  }
  const bool only_scene_mesh_artifacts = std::all_of(
      raw_artifacts.begin(), raw_artifacts.end(), [&](const auto &artifact) {
        return std::any_of(scene_meshes.begin(), scene_meshes.end(),
                           [&](const auto &mesh) {
                             return mesh.content_digest == artifact.content_digest;
                           });
      });
  std::optional<VerifiedRetainedModelMap> model_map;
  if (!bundle->value().compiled_products.symbol_role_maps.empty()) {
    const auto &map_product =
        bundle->value().compiled_products.symbol_role_maps.front();
    if (map_product.artifact_refs.size() != 1U) {
      throw core::ProblemError("compiled_products.symbol_role_maps",
                               core::ProblemKind::cardinality);
    }
    const RetainedModelMapQuery map_query{bundle->retained_bundle_id(),
                                          map_product.product_id};
    model_map = detail::RetainedModelMapVerificationAuthority::verify(
        *bundle, map_query,
        artifact_bytes(raw_artifacts, map_product.artifact_refs.front()));
    if (!model_map.has_value()) {
      throw core::ProblemError("compiled_products.symbol_role_maps",
                               core::ProblemKind::integrity_failed);
    }
  } else if (!bundle->value().cell_graph.controllable_components.empty() ||
             !bundle->value().cell_graph.model_instances.empty() ||
             program_binding_id.has_value() || (!no_program && !program_outcome.has_value()) ||
             (!no_program && !only_scene_mesh_artifacts)) {
    throw core::ProblemError("activation_payload",
                             core::ProblemKind::not_allowed);
  }
  const detail::PreparedCatalogSource catalog_source(catalog_artifacts);
  std::shared_ptr<const ProgramBindingContract> program;
  if (no_program) {
    if (!member(payload, "program").is_null() || assistant_mode != "optional") {
      throw core::ProblemError("activation_payload.program",
                               core::ProblemKind::not_allowed);
    }
  } else {
    program = verify_program_binding_contract(
        canonical_json(member(payload, "program")), *bundle, model_map, catalog_source);
    if (program == nullptr ||
        program->value().program_revision != *program_revision) {
      throw core::ProblemError("activation_payload.program",
                               core::ProblemKind::mismatch);
    }
  }
  const auto &binding_value = member(payload, "program_binding");
  std::shared_ptr<const ProgramBinding> binding;
  if (program_binding_id.has_value()) {
    if (!model_map.has_value()) {
      throw core::ProblemError("activation_payload.program_binding",
                               core::ProblemKind::missing);
    }
    binding = reload_verified_program_binding(canonical_json(binding_value),
                                              *bundle, *model_map, catalog_source);
    if (binding == nullptr ||
        binding->program_binding_id().value() != *program_binding_id ||
        binding->value().program_revision != program->value().program_revision) {
      throw core::ProblemError("activation_payload.program_binding",
                               core::ProblemKind::mismatch);
    }
  } else if (no_program) {
    if (!binding_value.is_null()) {
      throw core::ProblemError("activation_payload.program_binding",
                               core::ProblemKind::not_allowed);
    }
  } else if (!binding_value.is_null() ||
             program_outcome->program_revision !=
                 program->value().program_revision ||
             program_outcome->retained_bundle_id !=
                 bundle->retained_bundle_id() ||
             program_outcome->graph_revision !=
                 bundle->value().cell_graph.graph_revision) {
    // A non-executable outcome is bound to this exact Program and candidate
    // and never carries (or substitutes) a binding.
    throw core::ProblemError("program_outcome", core::ProblemKind::mismatch);
  }
  const bool assistant_available = bundle->value().assistant.has_value();
  if (assistant_mode == "required" && !assistant_available) {
    throw core::ProblemError("assistant_mode", core::ProblemKind::mismatch);
  }

  VerifiedPreparedActivationClosure closure{
      bundle, std::move(model_map), std::move(program), std::move(binding),
      std::move(raw_artifacts), std::move(catalog_artifacts)};
  return PreparedActivationInput(
      core::ContentDigest(prepared_id), std::move(origin),
      core::ContentDigest(captured_digest),
      core::DeploymentRevision(deployment_revision),
      core::RetainedBundleId(retained_bundle_id),
      core::GraphRevision(graph_revision),
      std::move(program_revision),
      program_binding_id.has_value()
          ? std::optional(core::ProgramBindingId(*program_binding_id))
          : std::nullopt,
      std::move(program_outcome),
      core::ContentDigest(node_environment_digest), assistant_mode,
      std::move(scene_meshes), value, std::move(closure));
}

} // namespace manyforge::deployment
