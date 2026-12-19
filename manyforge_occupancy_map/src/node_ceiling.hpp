#pragma once

#include <octomap/OcTreeStamped.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace manyforge::occupancy_map {

/// Count the distinct prefixes intersecting the inclusive interval of leaf
/// keys, at every depth from voxels up to the root. No tree walk is needed.
[[nodiscard]] inline std::optional<std::size_t>
NodeCeiling(const octomap::OcTreeStamped &tree, const octomap::point3d &first,
            const octomap::point3d &last) {
  const auto depth = tree.getTreeDepth();
  const double resolution = tree.getResolution();
  const double inverse_resolution = 1.0 / resolution;
  if (depth == 0U || depth > std::numeric_limits<octomap::key_type>::digits ||
      !(resolution > 0.0) || !std::isfinite(resolution) ||
      !std::isfinite(inverse_resolution))
    return std::nullopt;

  // coordToKeyChecked converts the floored value to int before checking its
  // range. Guard that conversion, including on nonfinite input.
  const double half_key_range = std::ldexp(1.0, static_cast<int>(depth) - 1);
  const auto valid_coordinate = [&](double coordinate) {
    const double scaled = inverse_resolution * coordinate;
    return scaled >= -half_key_range && scaled < half_key_range;
  };
  for (unsigned int axis = 0; axis < 3U; ++axis) {
    if (!valid_coordinate(first(axis)) || !valid_coordinate(last(axis)) ||
        first(axis) > last(axis))
      return std::nullopt;
  }

  octomap::OcTreeKey low, high;
  if (!tree.coordToKeyChecked(first, low) ||
      !tree.coordToKeyChecked(last, high))
    return std::nullopt;
  constexpr auto limit = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t total = 0U;
  for (unsigned int shift = 0; shift <= depth; ++shift) {
    std::uint64_t prefixes = 1U;
    for (unsigned int axis = 0; axis < 3U; ++axis) {
      const auto width = (std::uint64_t(high[axis]) >> shift) -
                         (std::uint64_t(low[axis]) >> shift) + 1U;
      if (prefixes > limit / width)
        return std::nullopt;
      prefixes *= width;
    }
    if (total > limit - prefixes)
      return std::nullopt;
    total += prefixes;
  }
  if (total > std::numeric_limits<std::size_t>::max())
    return std::nullopt;
  return static_cast<std::size_t>(total);
}

} // namespace manyforge::occupancy_map
