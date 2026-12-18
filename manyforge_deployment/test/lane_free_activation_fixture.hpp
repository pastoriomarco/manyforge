#pragma once

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include "activation_component_profile_internal.hpp"
#include "activation_deployment_intent_internal.hpp"
#include "activation_prepared_model_internal.hpp"
#include "prepared_activation_materialization_internal.hpp"

// OD-625: a cell of lane-free components alone (sensors, the assistant, data
// exchange devices; no control domain), prepared by the normal activation
// path. Its one component is the shipped data exchange template row on Mock.
namespace manyforge::deployment::test {

inline CanonicalValue DataExchangeTemplateRow() {
  const auto path = std::filesystem::path(MANYFORGE_WORKSPACE_ROOT) /
                    "components/templates/data_exchange/deployment_component.yaml";
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::logic_error("data exchange template missing: " + path.string());
  const std::string source{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
  return parse_strict_json_model_yaml(source).root();
}

/// The data-exchange-only cell's prepared activation.
inline detail::PreparedActivationMaterialization
MaterializeLaneFreeDataExchangeCell() {
  const std::filesystem::path workspace(MANYFORGE_WORKSPACE_ROOT);
  const CanonicalValue authored(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.deployment_intent.v4")},
      {"collision_rules",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
           {"clearance_m", CanonicalValue(0.001)},
           {"rule_id", CanonicalValue("everything")}})})},
      {"attachments", CanonicalValue(CanonicalValue::Array{})},
      {"components", CanonicalValue(CanonicalValue::Array{DataExchangeTemplateRow()})},
      {"policies", CanonicalValue(CanonicalValue::Object{})}});
  const auto intent = detail::parse_activation_deployment_intent(authored, {});
  const auto profiles = detail::resolve_activation_component_profiles(workspace, intent);
  auto result = detail::materialize_prepared_activation(
      workspace, detail::qualify_activation_prepared_models(intent, profiles, {}),
      intent, core::CellId("lane_free_cell"), profiles);
  if (!result.bundle || !result.model_map)
    throw std::logic_error("lane-free activation lost its bundle/model map");
  return result;
}

} // namespace manyforge::deployment::test
