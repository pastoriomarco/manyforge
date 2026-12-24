#pragma once

// Observed-set object ids (spec 210 §3.9.3, spec 100 §2.5, OD-461,
// OD-464 (2), OD-465 (7)): `<perception_component_id>.part.<observation>.<i>`,
// with `observation` >= 1 and `i` the provider's instance index from 0, both
// in plain decimal without leading zeros. One definition for the Manager (which
// checks the ids), the perception element (which makes them and continues the
// numbering) and the Mock provider (which reads which parts were taken).

#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/strong_id.hpp>

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace manyforge::core {

inline constexpr std::string_view kObservedObjectIdInfix = ".part.";

/// The id of row `index` of observation `observation` of `component`.
[[nodiscard]] inline SceneResourceId ObservedObjectId(
    const ControllableComponentId &component, const std::uint64_t observation,
    const std::uint64_t index) {
  return SceneResourceId(component.value() + std::string(kObservedObjectIdInfix) +
                         std::to_string(observation) + "." +
                         std::to_string(index));
}

struct ObservedObjectIdParts final {
  std::uint64_t observation{0U};
  std::uint64_t index{0U};

  friend bool operator==(const ObservedObjectIdParts &,
                         const ObservedObjectIdParts &) = default;
};

namespace observed_set_detail {

/// One canonical decimal: digits only, no leading zero unless it is "0".
[[nodiscard]] inline std::optional<std::uint64_t>
CanonicalDecimal(const std::string_view text) {
  if (text.empty() || (text.size() > 1U && text.front() == '0')) {
    return std::nullopt;
  }
  std::uint64_t value = 0U;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

}  // namespace observed_set_detail

/// The observation number and index of an id of `component`'s pattern;
/// nothing for any other id (another component, another shape, observation
/// 0, a non-canonical number).
[[nodiscard]] inline std::optional<ObservedObjectIdParts> ParseObservedObjectId(
    const SceneResourceId &id, const ControllableComponentId &component) {
  const std::string_view text = id.value();
  const std::string_view prefix = component.value();
  if (prefix.empty() || text.size() <= prefix.size() + kObservedObjectIdInfix.size() ||
      text.substr(0U, prefix.size()) != prefix ||
      text.substr(prefix.size(), kObservedObjectIdInfix.size()) !=
          kObservedObjectIdInfix) {
    return std::nullopt;
  }
  const auto rest = text.substr(prefix.size() + kObservedObjectIdInfix.size());
  const auto dot = rest.find('.');
  if (dot == std::string_view::npos) {
    return std::nullopt;
  }
  const auto observation =
      observed_set_detail::CanonicalDecimal(rest.substr(0U, dot));
  const auto index = observed_set_detail::CanonicalDecimal(rest.substr(dot + 1U));
  if (!observation.has_value() || *observation == 0U || !index.has_value()) {
    return std::nullopt;
  }
  return ObservedObjectIdParts{*observation, *index};
}

/// OD-465 (7): the highest observation number among the scene objects whose
/// id follows `component`'s pattern, members of its set or not (an attached
/// or placed part keeps its id); 0 when there is none. The next observation
/// is this plus one, so a new id never meets an existing one. Read from the
/// logical-scene snapshot the host already reads (`scene_owner_read`).
[[nodiscard]] inline std::uint64_t HighestObservationNumber(
    const LogicalSceneSnapshotDTO &snapshot,
    const ControllableComponentId &component) {
  std::uint64_t highest = 0U;
  for (const auto &object : snapshot.objects) {
    if (const auto parts = ParseObservedObjectId(object.scene_resource_id, component);
        parts.has_value() && parts->observation > highest) {
      highest = parts->observation;
    }
  }
  return highest;
}

}  // namespace manyforge::core
