#pragma once

#include <algorithm>
#include <cmath>
#include <manyforge_core/types/carried_object_limits.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

namespace manyforge::deployment {

/// The effective attached-object limits (`policies.attached_object_limits`,
/// OD-541 (4)): closed rows of `controllable_component_id`,
/// `command_target_id` and `max_attached_objects` (an integer 1..4096), one
/// per (component, target), normalized sorted by (component, target). The compiler
/// writes one row per command target of every component: the type's limit, or
/// the Deployment's `target_settings.<target>.max_attached_objects` override.
/// Throws core::ProblemError at `attached_object_limits[i]...`.
inline std::vector<core::CarriedObjectTargetLimitDTO>
DecodeAttachedObjectLimits(const CanonicalValue &value) {
  using core::ProblemError;
  using core::ProblemKind;
  const std::string label = "attached_object_limits";
  if (!value.is_array()) throw ProblemError(label, ProblemKind::invalid_value);
  const auto &rows = value.as_array();
  if (rows.size() > 4096U) throw ProblemError(label, ProblemKind::too_large);
  std::vector<core::CarriedObjectTargetLimitDTO> result;
  result.reserve(rows.size());
  for (std::size_t index = 0U; index != rows.size(); ++index) {
    const auto path = label + "[" + std::to_string(index) + "]";
    const auto &row = rows[index];
    if (!row.is_object() || row.as_object().size() != 3U)
      throw ProblemError(path, ProblemKind::unknown_member);
    const auto text = [&](const char *name) -> std::string {
      const auto *field = row.find_object_member(name);
      if (field == nullptr || !field->is_string() || field->as_string().empty() ||
          field->as_string().size() > 128U)
        throw ProblemError(path + "." + name, ProblemKind::invalid_value);
      return field->as_string();
    };
    const auto component = text("controllable_component_id");
    const auto target = text("command_target_id");
    const auto *limit = row.find_object_member("max_attached_objects");
    const auto *number =
        limit == nullptr ? nullptr : std::get_if<double>(&limit->storage());
    if (number == nullptr || !std::isfinite(*number) ||
        std::trunc(*number) != *number || *number < 1.0 || *number > 4096.0)
      throw ProblemError(path + ".max_attached_objects",
                         ProblemKind::out_of_range);
    result.push_back({core::ControllableComponentId(component),
                      core::CommandTargetId(target),
                      static_cast<std::uint64_t>(*number)});
  }
  const auto key = [](const core::CarriedObjectTargetLimitDTO &row) {
    return std::tie(row.controllable_component_id.value(),
                    row.command_target_id.value());
  };
  std::sort(result.begin(), result.end(), [&](const auto &a, const auto &b) {
    return key(a) < key(b);
  });
  for (std::size_t index = 1U; index < result.size(); ++index) {
    if (key(result[index - 1U]) == key(result[index]))
      throw ProblemError(label + "[" + std::to_string(index) + "]",
                         ProblemKind::duplicate);
  }
  return result;
}

inline CanonicalValue EncodeAttachedObjectLimits(
    const std::vector<core::CarriedObjectTargetLimitDTO> &limits) {
  CanonicalValue::Array rows;
  rows.reserve(limits.size());
  for (const auto &row : limits)
    rows.emplace_back(CanonicalValue::Object{
        {"command_target_id", CanonicalValue(row.command_target_id.value())},
        {"controllable_component_id",
         CanonicalValue(row.controllable_component_id.value())},
        {"max_attached_objects",
         CanonicalValue(static_cast<double>(row.max_attached_objects))},
    });
  return CanonicalValue(std::move(rows));
}

}  // namespace manyforge::deployment
