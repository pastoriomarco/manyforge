#pragma once

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <utility>

namespace manyforge::core::detail {

/// Cold codec projection of the Stop fallback list: a Stop qualification or
/// profile writes `fallback_stop_modes` only when the list is not empty.
inline content_identity::CanonicalValue stop_fallback_wire_fields(
    const content_identity::CanonicalValue& value) {
  using V = content_identity::CanonicalValue;
  if (value.is_array()) {
    V::Array result;
    for (const auto& item : value.as_array()) result.push_back(stop_fallback_wire_fields(item));
    return V(std::move(result));
  }
  if (!value.is_object()) return value;
  const auto* requested = value.find_object_member("requested_stop_mode");
  const bool qualification =
      requested != nullptr && value.find_object_member("provider_contract_ref") != nullptr;
  const bool profile = value.find_object_member("profile_id") != nullptr ||
                       value.find_object_member("per_resource_limits") != nullptr;
  const auto* primary = qualification ? requested
                        : profile     ? value.find_object_member("stop_mode")
                                      : nullptr;
  const auto* modes = value.find_object_member("fallback_stop_modes");
  const bool stop_object = primary != nullptr && modes != nullptr;
  V::Object result;
  for (const auto& [key, item] : value.as_object()) {
    if (stop_object && key == "fallback_stop_modes") continue;
    result.emplace_back(key, stop_fallback_wire_fields(item));
  }
  if (!stop_object) return V(std::move(result));
  if (!primary->is_string())
    throw ProblemError(qualification ? "requested_stop_mode" : "stop_mode",
                       ProblemKind::wrong_type);
  if (!modes->is_array()) throw ProblemError("fallback_stop_modes", ProblemKind::wrong_type);
  if (modes->as_array().size() > 2U)
    throw ProblemError("fallback_stop_modes", ProblemKind::too_large);
  if (!modes->as_array().empty()) result.emplace_back("fallback_stop_modes", *modes);
  return V(std::move(result));
}

}  // namespace manyforge::core::detail
