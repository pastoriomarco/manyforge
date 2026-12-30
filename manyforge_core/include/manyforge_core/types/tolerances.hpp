#pragma once

#include <cmath>

namespace manyforge::core {

/// Joint positions all use the command's unit (rad or m).
struct PartHeldRangeDTO {
  double min_position;
  double max_position;
  double expected_position;

  [[nodiscard]] bool contains(double position) const noexcept {
    return min_position <= position && position <= max_position;
  }
  [[nodiscard]] bool valid_for(double target, double tolerance) const noexcept {
    return std::isfinite(min_position) && std::isfinite(max_position) &&
           min_position < max_position && contains(expected_position) &&
           std::isfinite(target) && std::isfinite(tolerance) && tolerance >= 0.0 &&
           (min_position - target > tolerance || target - max_position > tolerance);
  }
  friend bool operator==(const PartHeldRangeDTO&, const PartHeldRangeDTO&) = default;
};

/// Tolerances DTO
struct TolerancesDTO {
    double joint_position_tol_rad;  // >= 0
    double translation_tol_m;       // >= 0
    double rotation_tol_rad;        // >= 0
    friend bool operator==(const TolerancesDTO&, const TolerancesDTO&) = default;
};

}  // namespace manyforge::core
