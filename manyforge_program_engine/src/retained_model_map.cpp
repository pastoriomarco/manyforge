#include "manyforge_program_engine/retained_model_map.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_deployment/program_reference_facts.hpp>

#include <exception>
#include <string>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;

[[nodiscard]] std::string Text(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name && value.is_string())
      return value.as_string();
  return {};
}

[[nodiscard]] TypedError Invalid(std::string message) {
  TypedError error;
  error.code = std::string(codes::kProgramAppliedSelectionInvalid);
  error.message = std::move(message);
  return error;
}

}  // namespace

std::variant<deployment::RetainedFrameFactsMap, TypedError> DecodeRetainedModelMap(
    const Object &read_value) {
  const std::string bundle_id = Text(read_value, "retained_bundle_id");
  const std::string product_id = Text(read_value, "model_map_product_id");
  const std::string digest = Text(read_value, "model_map_content_digest");
  const CanonicalValue *value = nullptr;
  for (const auto &[member, carried] : read_value)
    if (member == "model_map")
      value = &carried;
  if (bundle_id.empty() || product_id.empty() || digest.empty() || value == nullptr ||
      !value->is_object())
    return Invalid("the retained model map read omitted a member");
  try {
    // Carried as its JSON value; its exact stored bytes are its canonical
    // JSON (the map's verifier refuses any other spelling).
    const std::string map = content_identity::canonical_json(*value);
    return deployment::RetainedFrameFactsMap::from_scene_owner_read(
        core::RetainedBundleId(bundle_id), core::ProductId(product_id), digest, map);
  } catch (const std::exception &error) {
    return Invalid(std::string("the retained model map is not the named product: ") + error.what());
  }
}

std::variant<CanonicalValue, TypedError> EngineProgramFrameFacts(
    const core::ProgramBindingContractDTO &contract,
    const deployment::RetainedFrameFactsMap &model_map, const Object &applied) {
  std::string record_digest;
  for (const auto &[member, value] : applied)
    if (member == "source" && value.is_object())
      record_digest = Text(value.as_object(), "record_digest");
  const std::string binding = Text(applied, "program_binding_id");
  const std::string revision = Text(applied, "program_revision");
  const std::string bundle = Text(applied, "retained_bundle_id");
  const std::string graph = Text(applied, "graph_revision");
  if (record_digest.empty() || binding.empty() || revision.empty() || bundle.empty() || graph.empty())
    return Invalid("the Applied selection omitted an identity of its frame facts");
  try {
    return deployment::CaptureProgramFrameFacts(contract, model_map, record_digest, binding,
                                                revision, bundle, graph);
  } catch (const std::exception &error) {
    return Invalid(std::string("the Program frame facts cannot be captured: ") + error.what());
  }
}

}  // namespace manyforge::program_engine
