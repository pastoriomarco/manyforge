#pragma once

#include <algorithm>
#include <cstdint>
#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <vector>

namespace manyforge::core {

/// The effective attached-object limit of one (holder component, command
/// target): the component type's `max_attached_objects`, or the Deployment's
/// override of it (OD-541 (4)).
struct CarriedObjectTargetLimitDTO final {
  ControllableComponentId controllable_component_id;
  CommandTargetId command_target_id;
  std::uint64_t max_attached_objects = 1U;

  friend bool operator==(const CarriedObjectTargetLimitDTO&,
                         const CarriedObjectTargetLimitDTO&) = default;
};

/// The sum of the limits: the most carried objects the cell can hold, and so
/// the capacity of the scene attachment table and of the Manager's
/// carrier-loss senders (C3, C16).
[[nodiscard]] inline std::uint64_t SumAttachedObjectLimits(
    const std::vector<CarriedObjectTargetLimitDTO>& rows) {
  std::uint64_t total = 0U;
  for (const auto& row : rows) total += row.max_attached_objects;
  return total;
}

/// The limit of `(component, target)`; 0 when no row names it (the compiler
/// writes a row for every command target, so a target without one holds
/// nothing).
[[nodiscard]] inline std::uint64_t AttachedObjectLimitOf(
    const std::vector<CarriedObjectTargetLimitDTO>& rows,
    const ControllableComponentId& component, const CommandTargetId& target) {
  const auto found = std::find_if(rows.begin(), rows.end(), [&](const auto& row) {
    return row.controllable_component_id == component &&
           row.command_target_id == target;
  });
  return found == rows.end() ? 0U : found->max_attached_objects;
}

/// Apply-time refusal (C16): the rows are each >= 1 and their sum fits the
/// ceiling, the measured urgent-socket send capacity. The urgent agents own
/// the ceiling and pass it in.
inline void RequireAttachedObjectLimits(
    const std::vector<CarriedObjectTargetLimitDTO>& rows,
    const std::uint64_t ceiling) {
  for (const auto& row : rows) {
    if (row.max_attached_objects < 1U) {
      throw ProblemError("max_attached_objects", ProblemKind::out_of_range);
    }
  }
  if (SumAttachedObjectLimits(rows) > ceiling) {
    throw ProblemError("max_attached_objects", ProblemKind::too_large);
  }
}

}  // namespace manyforge::core
