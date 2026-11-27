#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/activation_preparation_request.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/build_manifest.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <manyforge_deployment/initial_scene_projection.hpp>
#include <manyforge_deployment/model_source.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/activation_content_collection.hpp>
#include <manyforge_deployment/prepared_activation_repository.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
#include <manyforge_deployment/program_io_stop_response_validation.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/program_reference_diagnostics.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/runtime_program_binding.hpp>
#include <manyforge_deployment/scenario_program_admission.hpp>

#include "activation_component_profile_internal.hpp"
#include "build_manifest_internal.hpp"
#include "canonical_empty_admission_internal.hpp"
#include "activation_deployment_intent_internal.hpp"
#include "activation_model_source_closure_internal.hpp"
#include "activation_prepared_model_closure_internal.hpp"
#include "activation_prepared_model_internal.hpp"
#include "prepared_activation_materialization_internal.hpp"
#include "prepared_catalog_source_internal.hpp"
#include "verified_retained_bundle_internal.hpp"

namespace {

namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

// Headless enforces the same stdout bound, including the trailing newline.
constexpr std::size_t kReferenceRefusalOutputBytes = 1024U * 1024U;

class ProgramReferenceRefusal final : public std::exception {
 public:
  explicit ProgramReferenceRefusal(
      const std::vector<deployment::ProgramReferenceDiagnostic> &diagnostics)
      : output_(encode(diagnostics)) {}
  [[nodiscard]] const char *what() const noexcept override {
    return "Program references are invalid for the candidate Deployment";
  }
  [[nodiscard]] const std::string &output() const noexcept { return output_; }

 private:
  static std::string encode(
      const std::vector<deployment::ProgramReferenceDiagnostic> &diagnostics) {
    return deployment::bounded_program_reference_refusal(
        diagnostics, kReferenceRefusalOutputBytes);
  }
  std::string output_;
};

struct Options final {
  std::filesystem::path input;
  std::filesystem::path capability_root;
  std::filesystem::path activation_root;
  bool publish_canonical_empty{false};
  /// Store mode: one runtime-captured scene mesh file to store in the
  /// activation raw-artifact store (no preparation).
  std::filesystem::path store_scene_mesh;
};

[[nodiscard]] Options parse_options(int argc, char **argv) {
  Options result;
  for (int index = 1; index < argc;) {
    const std::string_view option(argv[index]);
    if (option == "--publish-canonical-empty" &&
        !result.publish_canonical_empty) {
      result.publish_canonical_empty = true;
      ++index;
      continue;
    }
    if (index + 1 >= argc) {
      throw std::invalid_argument("preparation option has no value");
    }
    const std::string value(argv[index + 1]);
    if (option == "--input" && result.input.empty()) {
      result.input = value;
    } else if (option == "--capability-root" &&
               result.capability_root.empty()) {
      result.capability_root = value;
    } else if (option == "--activation-root" &&
               result.activation_root.empty()) {
      result.activation_root = value;
    } else if (option == "--store-scene-mesh" &&
               result.store_scene_mesh.empty()) {
      result.store_scene_mesh = value;
    } else {
      throw std::invalid_argument("invalid or repeated preparation option");
    }
    index += 2;
  }
  const bool store_mode = !result.store_scene_mesh.empty();
  if (result.activation_root.empty() ||
      (store_mode && (!result.input.empty() || !result.capability_root.empty() ||
                      result.publish_canonical_empty)) ||
      (!store_mode && (result.input.empty() || result.capability_root.empty()))) {
    throw std::invalid_argument(
        "usage: manyforge_prepare_activation --input <request> "
        "--capability-root <root> --activation-root <root> "
        "[--publish-canonical-empty] | manyforge_prepare_activation "
        "--store-scene-mesh <file> --activation-root <root>");
  }
  return result;
}

void materialize_activation(
    const deployment::PreparedActivationInput &prepared,
    const std::filesystem::path &activation_root) {
  const auto &closure = prepared.closure();
  {
    std::vector<std::string_view> values;
    values.reserve(closure.raw_artifacts.size());
    for (const auto &artifact : closure.raw_artifacts) {
      values.emplace_back(artifact.bytes);
    }
    deployment::FilesystemRawArtifactStore store(activation_root);
    const auto stored = store.put_all_if_absent(values);
    for (std::size_t index = 0U; index < stored.size(); ++index) {
      const auto &artifact = closure.raw_artifacts[index];
      if (stored[index].content_addressed_store_key !=
              artifact.content_addressed_store_key ||
          stored[index].content_digest != artifact.content_digest ||
          stored[index].byte_size != artifact.bytes.size()) {
        throw std::runtime_error(
            "prepared raw artifact materialized with another identity");
      }
    }
  }
  {
    std::vector<deployment::CatalogArtifactPublication> artifacts;
    artifacts.reserve(closure.catalog_artifacts.size());
    for (const auto &artifact : closure.catalog_artifacts) {
      artifacts.push_back({artifact.content_addressed_store_key,
                           artifact.content_digest, artifact.bytes});
    }
    deployment::FilesystemCatalogArtifactStore store(activation_root);
    const auto stored = store.put_all_if_absent(artifacts);
    for (std::size_t index = 0U; index < stored.size(); ++index) {
      const auto &artifact = closure.catalog_artifacts[index];
      if (stored[index].content_addressed_store_key !=
              artifact.content_addressed_store_key ||
          stored[index].content_digest != artifact.content_digest ||
          stored[index].byte_size != artifact.bytes.size()) {
        throw std::runtime_error(
            "prepared catalog artifact materialized with another identity");
      }
    }
  }
  {
    deployment::FilesystemRetainedBundleRepository store(activation_root);
    static_cast<void>(store.put_if_absent(closure.retained_bundle));
  }
  if (closure.program != nullptr) {
    deployment::FilesystemProgramRepository store(activation_root);
    static_cast<void>(
        store.put_if_absent(closure.program, *closure.retained_bundle));
  }
  if (closure.program_binding != nullptr) {
    if (!closure.retained_model_map.has_value()) {
      throw std::logic_error(
          "prepared Program binding has no retained model map");
    }
    deployment::FilesystemProgramBindingRepository store(activation_root);
    deployment::FilesystemCatalogArtifactStore catalogs(activation_root);
    static_cast<void>(store.put_if_absent(
        closure.program_binding, *closure.retained_bundle,
        *closure.retained_model_map, catalogs));
  }
}

[[nodiscard]] std::string read_file(const std::filesystem::path &path,
                                    const std::uint64_t maximum_bytes,
                                    const std::string_view label) {
  if (std::filesystem::is_symlink(path) ||
      !std::filesystem::is_regular_file(path)) {
    throw std::invalid_argument(std::string(label) + " is not one plain file");
  }
  const auto size = std::filesystem::file_size(path);
  if (size == 0U || size > maximum_bytes) {
    throw std::invalid_argument(std::string(label) + " violates its byte bound");
  }
  std::ifstream stream(path, std::ios::binary);
  std::string bytes(static_cast<std::size_t>(size), '\0');
  stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!stream || stream.peek() != std::char_traits<char>::eof()) {
    throw std::runtime_error(std::string(label) + " changed during capture");
  }
  return bytes;
}

[[nodiscard]] const deployment::CanonicalValue &
member(const deployment::CanonicalValue &value, std::string_view name,
       std::string_view label) {
  const auto *result = value.find_object_member(name);
  if (result == nullptr) {
    throw std::invalid_argument(std::string(label) + " is missing " +
                                std::string(name));
  }
  return *result;
}

[[nodiscard]] const std::string &text(const deployment::CanonicalValue &value,
                                      std::string_view label) {
  const auto *result = std::get_if<std::string>(&value.storage());
  if (result == nullptr || result->empty()) {
    throw std::invalid_argument(std::string(label) + " must be non-empty text");
  }
  return *result;
}

[[nodiscard]] const deployment::CanonicalValue::Object &
object(const deployment::CanonicalValue &value, std::string_view label) {
  const auto *result =
      std::get_if<deployment::CanonicalValue::Object>(&value.storage());
  if (result == nullptr) {
    throw std::invalid_argument(std::string(label) + " must be an object");
  }
  return *result;
}

void require_exact_fields(const deployment::CanonicalValue &value,
                          std::initializer_list<std::string_view> expected,
                          std::string_view label) {
  const auto &members = object(value, label);
  std::set<std::string, std::less<>> actual;
  for (const auto &[name, _] : members) {
    actual.insert(name);
  }
  const std::set<std::string, std::less<>> wanted(expected.begin(),
                                                  expected.end());
  if (actual != wanted) {
    for (const auto &name : wanted) {
      if (!actual.contains(name)) {
        throw std::invalid_argument(std::string(label) + " is missing " + name);
      }
    }
    for (const auto &name : actual) {
      if (!wanted.contains(name)) {
        throw std::invalid_argument(std::string(label) +
                                    " has unexpected field " + name);
      }
    }
    throw std::logic_error("preparation field comparison is inconsistent");
  }
}

[[nodiscard]] deployment::ScenarioAssistantMode
assistant_mode(const deployment::CanonicalValue &program) {
  const auto &compatibility = member(program, "compatibility", "Program");
  const auto &mode = text(member(compatibility, "assistant", "compatibility"),
                          "compatibility.assistant");
  if (mode == "required")
    return deployment::ScenarioAssistantMode::kRequired;
  if (mode == "optional")
    return deployment::ScenarioAssistantMode::kOptional;
  if (mode == "forbidden")
    return deployment::ScenarioAssistantMode::kForbidden;
  throw std::invalid_argument(
      "Program has an unsupported assistant disposition");
}

[[nodiscard]] std::string_view
assistant_mode_text(deployment::ScenarioAssistantMode value) {
  switch (value) {
  case deployment::ScenarioAssistantMode::kRequired:
    return "required";
  case deployment::ScenarioAssistantMode::kOptional:
    return "optional";
  case deployment::ScenarioAssistantMode::kForbidden:
    return "forbidden";
  }
  throw std::logic_error("unknown assistant mode");
}

[[nodiscard]] std::vector<deployment::PreparedActivationArtifact> artifact_rows(
    const std::vector<deployment::detail::PreparedActivationArtifact> &artifacts) {
  std::vector<deployment::PreparedActivationArtifact> rows;
  rows.reserve(artifacts.size());
  for (const auto &artifact : artifacts) {
    rows.push_back({artifact.content_addressed_store_key,
                    artifact.content_digest, artifact.bytes});
  }
  return rows;
}

[[nodiscard]] deployment::CanonicalValue artifact_payload(
    const std::vector<deployment::detail::PreparedActivationArtifact> &artifacts) {
  return deployment::prepared_activation_artifact_rows(artifact_rows(artifacts));
}

constexpr std::string_view kSceneMeshClosureSchema =
    "manyforge.activation_scene_mesh_closure.v1";
constexpr std::size_t kMaximumSceneMeshes = 4096U;

struct CapturedSceneMesh final {
  std::string resource_uri;
  core::ContentDigest content_digest;
  std::string bytes;
};

/// Decode and verify the scene-mesh closure: rows uniquely sorted by URI,
/// each decoding to bytes of its declared size and digest, within the
/// per-mesh and aggregate source-closure bounds.
[[nodiscard]] std::vector<CapturedSceneMesh>
parse_scene_mesh_closure(const deployment::CanonicalValue &value) {
  require_exact_fields(value, {"meshes", "schema_version"},
                       "scene_mesh_closure");
  if (text(member(value, "schema_version", "scene_mesh_closure"),
           "scene_mesh_closure.schema_version") != kSceneMeshClosureSchema) {
    throw std::invalid_argument(
        "scene_mesh_closure has an unsupported schema version");
  }
  const auto *rows = std::get_if<deployment::CanonicalValue::Array>(
      &member(value, "meshes", "scene_mesh_closure").storage());
  if (rows == nullptr || rows->size() > kMaximumSceneMeshes) {
    throw std::invalid_argument(
        "scene_mesh_closure.meshes must be an array within its count bound");
  }
  std::vector<CapturedSceneMesh> result;
  result.reserve(rows->size());
  std::uint64_t total_bytes = 0U;
  for (const auto &row : *rows) {
    const auto &uri = text(member(row, "resource_uri", "scene mesh"),
                           "scene mesh resource_uri");
    if (uri.size() > 4096U) {
      throw std::invalid_argument("scene mesh resource_uri exceeds its bound");
    }
    if (!result.empty() && uri <= result.back().resource_uri) {
      throw std::invalid_argument(
          "scene_mesh_closure.meshes are not uniquely sorted by resource_uri");
    }
    deployment::CanonicalValue::Object artifact;
    for (const auto &[name, field] : object(row, "scene mesh")) {
      if (name != "resource_uri") artifact.emplace_back(name, field);
    }
    auto decoded =
        deployment::detail::parse_activation_model_source_transfer_artifact(
            deployment::CanonicalValue(std::move(artifact)), uri,
            deployment::kMaxModelSourceOpaqueArtifactBytes, "scene mesh " + uri);
    if (decoded.media_type != "application/octet-stream") {
      throw std::invalid_argument("scene mesh " + uri +
                                  " must use application/octet-stream");
    }
    total_bytes += decoded.bytes.size();
    if (total_bytes > deployment::kMaxModelSourceClosureBytes) {
      throw std::invalid_argument(
          "scene_mesh_closure exceeds the decoded byte bound");
    }
    result.push_back({uri, std::move(decoded.content_digest),
                      std::move(decoded.bytes)});
  }
  return result;
}

/// Require the closure to capture exactly the Program's scene meshes.
void require_program_scene_meshes(const std::vector<CapturedSceneMesh> &meshes,
                                  const deployment::CanonicalValue &program) {
  const auto wanted = deployment::program_scene_mesh_uris(program);
  for (const auto &uri : wanted) {
    if (std::none_of(meshes.begin(), meshes.end(), [&](const auto &mesh) {
          return mesh.resource_uri == uri;
        })) {
      throw std::invalid_argument(
          "scene_mesh_closure does not capture the Program's scene mesh " + uri);
    }
  }
  for (const auto &mesh : meshes) {
    if (!std::binary_search(wanted.begin(), wanted.end(), mesh.resource_uri)) {
      throw std::invalid_argument("scene_mesh_closure captures " +
                                  mesh.resource_uri +
                                  ", which the Program does not name");
    }
  }
}

[[nodiscard]] deployment::CanonicalValue prepare(const Options &options) {
  const auto request =
      deployment::parse_strict_json_model_yaml(
          read_file(options.input,
                    deployment::kMaxActivationPreparationRequestBytes,
                    "preparation input"),
          deployment::kMaxActivationPreparationRequestBytes);
  const auto &root = request.root();
  if (text(member(root, "schema_version", "request"), "schema_version") !=
      "manyforge.activation_preparation_request.v5") {
    throw std::invalid_argument(
        "unsupported activation preparation request version (only v5)");
  }
  require_exact_fields(root,
                       {"schema_version", "runtime_cell_id",
                        "source_document_digest", "scenario_id", "project_path",
                        "captured_input_digest", "deployment",
                        "model_source_closure", "prepared_model_closure",
                        "program", "scene_mesh_closure"},
                       "activation preparation request");
  const auto &source_digest =
      text(member(root, "source_document_digest", "request"),
           "source_document_digest");
  const auto &captured_digest =
      text(member(root, "captured_input_digest", "request"),
           "captured_input_digest");
  const auto &scenario_id =
      text(member(root, "scenario_id", "request"), "scenario_id");
  const auto &project_path =
      text(member(root, "project_path", "request"), "project_path");
  const auto scenario_origin = deployment::parse_prepared_activation_origin(
      deployment::prepared_activation_origin_value(
          deployment::PreparedScenarioOrigin{
              scenario_id, core::ContentDigest(source_digest), project_path}));
  if (scenario_id.size() > 256U) {
    throw std::invalid_argument("scenario_id exceeds its byte bound");
  }
  if (!deployment::is_sha256_digest(source_digest) ||
      !deployment::is_sha256_digest(captured_digest)) {
    throw std::invalid_argument(
        "preparation digests must be SHA-256 identities");
  }
  const auto &deployment_value = member(root, "deployment", "request");
  // Startup configuration owns this identity, never the portable Scenario.
  const core::CellId runtime_cell_id(text(
      member(root, "runtime_cell_id", "request"), "runtime_cell_id"));
  const auto &cell_text = runtime_cell_id.value();
  if (cell_text.size() > 128U || cell_text.front() < 'a' || cell_text.front() > 'z' ||
      !std::all_of(cell_text.begin(), cell_text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-' || c == '.';
      })) {
    throw std::invalid_argument("runtime_cell_id must be a bounded portable identifier");
  }
  const auto &model_source_closure =
      member(root, "model_source_closure", "request");
  const auto &prepared_model_closure =
      member(root, "prepared_model_closure", "request");
  const auto &program_value = member(root, "program", "request");
  const auto &scene_mesh_closure =
      member(root, "scene_mesh_closure", "request");
  static_cast<void>(object(deployment_value, "deployment"));
  static_cast<void>(object(model_source_closure, "model_source_closure"));
  static_cast<void>(object(prepared_model_closure, "prepared_model_closure"));
  if (!program_value.is_null()) {
    static_cast<void>(object(program_value, "program"));
    deployment::require_supported_program_format(program_value);
  }
  const deployment::CanonicalValue captured(deployment::CanonicalValue::Object{
      {"deployment", deployment_value},
      {"model_source_closure", model_source_closure},
      {"program", program_value},
      {"scenario_id", deployment::CanonicalValue(scenario_id)},
      {"project_path", deployment::CanonicalValue(project_path)},
      {"scene_mesh_closure", scene_mesh_closure},
      {"source_document_digest", deployment::CanonicalValue(source_digest)},
  });
  if (deployment::sha256_digest(deployment::canonical_json(captured)) !=
      captured_digest) {
    throw std::invalid_argument("captured_input_digest does not match request");
  }
  const auto scene_meshes = parse_scene_mesh_closure(scene_mesh_closure);
  const auto candidate = deployment::detail::build_prepared_activation_candidate(
      options.capability_root, deployment_value, model_source_closure,
      prepared_model_closure, runtime_cell_id, options.publish_canonical_empty);
  const auto &materialized = *candidate;
  std::shared_ptr<const deployment::ProgramBindingContract> program;
  const auto mode = program_value.is_null()
                        ? deployment::ScenarioAssistantMode::kOptional
                        : assistant_mode(program_value);
  const deployment::detail::PreparedCatalogSource catalog_store(materialized.catalog_artifacts);
  // Bind the preserved authored Program to this candidate. Malformed input
  // and unexpected failures abort preparation before publication.
  deployment::ProgramBindingOutcome outcome;
  if (!program_value.is_null()) {
    program = deployment::verify_program_binding_contract(
        deployment::canonical_json(program_value), *materialized.bundle,
        materialized.model_map, catalog_store);
    deployment::verify_scenario_program_admission(
        program->normalized_program_root(), materialized.bundle->value(),
        materialized.deployment_compatibility, mode);
    outcome = deployment::compile_program_binding_outcome(
        *program, *materialized.bundle, materialized.model_map, catalog_store);
  }
  const auto &binding = outcome.binding;
  require_program_scene_meshes(
      scene_meshes, program != nullptr ? program->normalized_program_root()
                                       : deployment::CanonicalValue(nullptr));
  auto raw_artifact_rows = artifact_rows(materialized.raw_artifacts);
  // Each captured mesh is one raw artifact (once per content), stored by
  // materialize_activation with the rest of the closure.
  std::vector<deployment::PreparedSceneMesh> scene_mesh_rows;
  scene_mesh_rows.reserve(scene_meshes.size());
  for (const auto &mesh : scene_meshes) {
    const core::ContentAddressedStoreKey key(
        deployment::detail::retained_store_key_for_digest(
            mesh.content_digest.value()));
    if (std::none_of(raw_artifact_rows.begin(), raw_artifact_rows.end(),
                     [&](const auto &row) {
                       return row.content_addressed_store_key == key;
                     })) {
      raw_artifact_rows.push_back({key, mesh.content_digest, mesh.bytes});
    }
    scene_mesh_rows.push_back({mesh.resource_uri, mesh.content_digest,
                               static_cast<std::uint64_t>(mesh.bytes.size())});
  }
  // The complete assembled input is independently verified below, including
  // strict absence of identities for no_program.
  deployment::CanonicalValue program_outcome(nullptr);
  deployment::CanonicalValue program_binding_payload(nullptr);
  if (program == nullptr) {
    program_outcome = deployment::CanonicalValue(deployment::CanonicalValue::Object{
        {"kind", deployment::CanonicalValue("no_program")},
    });
  } else if (binding != nullptr) {
    if (!materialized.model_map.has_value()) {
      throw std::logic_error(
          "prepared Program binding has no retained model map");
    }
    const auto reverified_binding = deployment::reload_verified_program_binding(
        binding->canonical_bytes(), *materialized.bundle,
        *materialized.model_map, catalog_store);
    if (reverified_binding == nullptr ||
        reverified_binding->program_binding_id() !=
            binding->program_binding_id()) {
      throw std::logic_error(
          "prepared Program binding failed independent in-memory reload");
    }
    const auto stop_refs = deployment::required_program_io_stop_artifacts(
        *program, *binding, *materialized.bundle);
    if (!stop_refs.ok())
      throw std::invalid_argument(stop_refs.error().details.at("reason"));
    if (!stop_refs.value().empty()) {
      if (!materialized.model_map)
        throw std::invalid_argument("io_rule_stop_model_map_mismatch");
      const auto valid = deployment::validate_program_io_stop_responses(
          *program, *binding, *materialized.bundle, *materialized.model_map,
          raw_artifact_rows);
      if (!valid.ok())
        throw std::invalid_argument(valid.error().details.at("reason"));
    }
    program_binding_payload = binding->normalized_root();
    program_outcome =
        deployment::CanonicalValue(deployment::CanonicalValue::Object{
            {"kind", deployment::CanonicalValue("bound")},
            {"program_binding_id",
             deployment::CanonicalValue(binding->program_binding_id().value())},
        });
  } else {
    if (!outcome.non_executable.has_value()) {
      throw std::logic_error("prepared Program has no typed outcome");
    }
    // Refuse rather than drop an authored Scene object that needs a binding.
    static_cast<void>(deployment::project_resolved_initial_scene(
        *program, *outcome.resolved_references,
        materialized.bundle->value().cell_graph.cell_id));
    program_outcome = deployment::CanonicalValue(deployment::CanonicalValue::Object{
        {"kind", deployment::CanonicalValue("non_executable")},
        {"outcome",
         deployment::parse_strict_json_model_yaml(
             deployment::EncodeProgramNonExecutableOutcome(
                 *outcome.non_executable))
             .root()},
    });
  }
  deployment::CanonicalValue::Object identity{
      {"activation_payload",
       deployment::CanonicalValue(deployment::CanonicalValue::Object{
           {"catalog_artifacts",
            artifact_payload(materialized.catalog_artifacts)},
           {"program", program != nullptr
                           ? program->normalized_program_root()
                           : deployment::CanonicalValue(nullptr)},
           {"program_binding", std::move(program_binding_payload)},
           {"raw_artifacts", deployment::prepared_activation_artifact_rows(
                                 std::move(raw_artifact_rows))},
           {"retained_bundle", materialized.bundle->normalized_root()},
       })},
      {"assistant_mode",
       deployment::CanonicalValue(std::string(assistant_mode_text(mode)))},
      {"captured_input_digest", deployment::CanonicalValue(captured_digest)},
      {"deployment_revision",
       deployment::CanonicalValue(materialized.deployment_revision.value())},
      {"graph_revision",
       deployment::CanonicalValue(
           materialized.bundle->value().cell_graph.graph_revision.value())},
      {"node_environment_digest",
       deployment::CanonicalValue(
           materialized.bundle->value()
               .catalogs.node_environment.environment_digest.value())},
      {"program_outcome", std::move(program_outcome)},
      {"program_revision", program != nullptr
                               ? deployment::CanonicalValue(
                                     program->value().program_revision.value())
                               : deployment::CanonicalValue(nullptr)},
      {"retained_bundle_id",
       deployment::CanonicalValue(
           materialized.bundle->retained_bundle_id().value())},
      {"origin", deployment::prepared_activation_origin_value(scenario_origin)},
      {"scene_meshes",
       deployment::prepared_scene_meshes_value(std::move(scene_mesh_rows))},
      {"schema_version",
       deployment::CanonicalValue(
           std::string(deployment::kPreparedActivationInputSchemaVersion))},
  };
  const auto prepared_id = deployment::sha256_digest(
      deployment::canonical_json(deployment::CanonicalValue(identity)));
  identity.emplace_back("prepared_activation_id",
                        deployment::CanonicalValue(prepared_id));
  const deployment::CanonicalValue result(std::move(identity));
  auto prepared = deployment::parse_prepared_activation_input(result);
  // The recorded Program outcome must be exactly what recompilation yields.
  deployment::verify_prepared_program_outcome(prepared);
  // Hold the writer lock from the first content write until everything it
  // wrote is named by a published prepared activation or admission: the
  // Manager's content collection never runs in between.
  const deployment::ActivationContentWriterLock writing(
      options.activation_root);
  materialize_activation(prepared, options.activation_root);
  // Publish the whole prepared value last, after everything it references:
  // the Manager accepts an Apply only for a stored, reverified value.
  static_cast<void>(
      deployment::FilesystemPreparedActivationRepository(options.activation_root)
          .put_if_absent(prepared));
  if (options.publish_canonical_empty) {
    if (materialized.canonical_empty_bundle == nullptr) {
      throw std::logic_error(
          "prepared activation omitted its canonical empty predecessor");
    }
    // The ordinary activation store above publishes the candidate only.
    // Publish its separately qualified empty predecessor before admitting it.
    deployment::FilesystemRetainedBundleRepository bundles(
        options.activation_root);
    static_cast<void>(
        bundles.put_if_absent(materialized.canonical_empty_bundle));
    // The in-memory preparer qualified these same build authorities. The
    // package verifier reads their persisted form before admitting the empty
    // predecessor, so publish them in this package before its commit record.
    deployment::FilesystemBuildManifestRepository manifests(
        options.activation_root);
    static_cast<void>(
        deployment::detail::BuildQualifiedRetentionAuthority::qualify_persisted(
            manifests));
    const auto admission_filename =
        deployment::cell_scoped_canonical_empty_admission_filename(
            materialized.canonical_empty_bundle->value().cell_graph.cell_id);
    const auto admission =
        deployment::detail::publish_cell_scoped_canonical_empty_admission(
            options.activation_root, admission_filename,
            *materialized.canonical_empty_bundle);
    if (admission.retained_bundle_id() !=
        materialized.canonical_empty_bundle->retained_bundle_id()) {
      throw std::logic_error(
          "prepared canonical empty predecessor did not reload exactly");
    }
  }
  // The compact receipt: every prepared field except the payload. Its
  // prepared_activation_id names the stored product published above, which
  // consumers read instead of a second full copy on stdout.
  deployment::CanonicalValue::Object receipt;
  for (const auto &[name, value] : prepared.normalized_root().as_object()) {
    if (name != "activation_payload") {
      receipt.emplace_back(name, value);
    }
  }
  return deployment::CanonicalValue(std::move(receipt));
}

/// Store mode: one runtime-captured scene mesh, stored under the writer lock
/// so no content collection runs while it is written. Prints its identity.
[[nodiscard]] deployment::CanonicalValue store_scene_mesh(const Options &options) {
  const auto bytes =
      read_file(options.store_scene_mesh,
                deployment::kMaxModelSourceOpaqueArtifactBytes, "scene mesh");
  const deployment::ActivationContentWriterLock writing(
      options.activation_root);
  deployment::FilesystemRawArtifactStore store(options.activation_root);
  const auto stored = store.put_if_absent(bytes);
  if (stored.byte_size != bytes.size() ||
      stored.content_digest.value() != deployment::sha256_digest(bytes)) {
    throw std::runtime_error("scene mesh was stored with another identity");
  }
  return deployment::CanonicalValue(deployment::CanonicalValue::Object{
      {"byte_size",
       deployment::CanonicalValue(static_cast<double>(stored.byte_size))},
      {"content_digest",
       deployment::CanonicalValue(stored.content_digest.value())},
  });
}

} // namespace

int main(int argc, char **argv) {
  try {
    auto options = parse_options(argc, argv);
    if (!options.store_scene_mesh.empty()) {
      options.store_scene_mesh =
          std::filesystem::canonical(options.store_scene_mesh);
      options.activation_root =
          std::filesystem::canonical(options.activation_root);
      std::cout << deployment::canonical_json(store_scene_mesh(options)) << '\n';
      return 0;
    }
    options.input = std::filesystem::canonical(options.input);
    options.capability_root =
        std::filesystem::canonical(options.capability_root);
    options.activation_root =
        std::filesystem::canonical(options.activation_root);
    std::cout << deployment::canonical_json(prepare(options)) << '\n';
    return 0;
  } catch (const ProgramReferenceRefusal &error) {
    std::cout << error.output() << '\n';
    return 2;
  } catch (const deployment::ProgramReferenceValidationRefusal &error) {
    std::cout << deployment::bounded_program_reference_refusal(
        error.diagnostics(), kReferenceRefusalOutputBytes) << '\n';
    return 2;
  } catch (const deployment::ProgramContractError &error) {
    if (error.unsupported_format()) {
      const auto &format = *error.unsupported_format();
      const deployment::CanonicalValue refusal(deployment::CanonicalValue::Object{
          {"code", deployment::CanonicalValue(error.code())},
          {"details", deployment::CanonicalValue(deployment::CanonicalValue::Object{
              {"actual_api_version", deployment::CanonicalValue(format.actual_api_version)},
              {"supported_api_version", deployment::CanonicalValue(format.supported_api_version)},
          })},
      });
      std::cout << deployment::canonical_json(refusal) << '\n';
    } else if (error.node_timing_unsupported()) {
      const auto &timing = *error.node_timing_unsupported();
      deployment::CanonicalValue::Array accepted;
      for (const auto &value : timing.accepted)
        accepted.emplace_back(value);
      const deployment::CanonicalValue refusal(deployment::CanonicalValue::Object{
          {"code", deployment::CanonicalValue(error.code())},
          {"details", deployment::CanonicalValue(deployment::CanonicalValue::Object{
              {"node_id", deployment::CanonicalValue(timing.node_id)},
              {"instance_id", deployment::CanonicalValue(timing.instance_id)},
              {"timing", deployment::CanonicalValue(timing.timing)},
              {"accepted", deployment::CanonicalValue(std::move(accepted))},
          })},
      });
      std::cout << deployment::canonical_json(refusal) << '\n';
    }
    std::cerr << "manyforge_prepare_activation: " << error.what() << '\n';
    return 2;
  } catch (const core::TypedError &error) {
    // A typed refusal: its catalog code on stdout (nothing else is written
    // there on failure) for the preparer; the same text on stderr.
    deployment::CanonicalValue::Object cause;
    cause.emplace_back("cause_code", deployment::CanonicalValue(error.code()));
    std::cout << deployment::canonical_json(deployment::CanonicalValue(std::move(cause))) << '\n';
    std::cerr << "manyforge_prepare_activation: " << error.what() << '\n';
    return 2;
  } catch (const std::exception &error) {
    std::cerr << "manyforge_prepare_activation: " << error.what() << '\n';
    return 2;
  }
}
