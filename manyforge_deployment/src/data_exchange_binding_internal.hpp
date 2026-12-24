#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/program_binding.hpp>
#include <manyforge_data_interfaces/description.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>

#include "compiler_semantic_limits_internal.hpp"

namespace manyforge::deployment::detail {

using DataExchangeDevices = std::map<std::string, data::Description, std::less<>>;
using DataExchangeBlackboardKeys =
    std::map<std::string_view, const CanonicalValue*, std::less<>>;

[[nodiscard]] DataExchangeBlackboardKeys data_exchange_blackboard_keys(
    const CanonicalValue& program);

/// Validate the authored request against the retained description and bind
/// the same operation and fields that the host will consume at run time.
[[nodiscard]] core::ProgramDataExchangeBindingDTO bind_data_exchange(
    const CanonicalValue& node, const DataExchangeDevices& devices,
    const DataExchangeBlackboardKeys& keys);

[[nodiscard]] inline bool data_exchange_output_fits_blackboard(const data::Field& field) {
  constexpr auto limit = static_cast<std::int64_t>(kMaximumIJsonInteger);
  return field.type != data::Type::int64 ||
         (field.min_int64 && field.max_int64 &&
          *field.min_int64 >= -limit && *field.max_int64 <= limit);
}

/// The most UTF-8 bytes one field's text holds: 0 for a field that is not a
/// string; for enumerated strings their encoded lengths, otherwise four
/// bytes per declared character.
[[nodiscard]] inline std::size_t data_exchange_field_bytes(const data::Field& field) {
  if (field.type != data::Type::string) return 0U;
  std::size_t bytes = field.values.empty() ? 4U * field.max_length : 0U;
  for (const auto& text : field.values) bytes = std::max(bytes, text.size());
  return bytes;
}

/// L1 allocates one vector and a separate string slot per field, each at
/// most the operation's longest field text.
[[nodiscard]] inline std::pair<std::uint32_t, std::uint32_t>
data_exchange_bounds(const data::Operation& op) {
  std::size_t bytes{};
  for (const auto* fields : {&op.inputs, &op.outputs})
    for (const auto& field : *fields) bytes = std::max(bytes, data_exchange_field_bytes(field));
  return {static_cast<std::uint32_t>(std::max(op.inputs.size(), op.outputs.size())),
          static_cast<std::uint32_t>(bytes)};
}

/// Read effective device descriptions from the verified host configuration.
[[nodiscard]] inline DataExchangeDevices data_exchange_devices(const RetainedBundle& retained) {
  namespace host = ros2_control_execution_runtime_contract;
  DataExchangeDevices devices;
  for (const auto& unit : retained.value().cell_graph.runtime_units) {
    if (unit.runtime_profile_id.value() != host::kRuntimeProfileId) continue;
    const auto config = host::require_configuration(retained, unit.runtime_unit_id);
    for (const auto& sensor : config.sensors) {
      const auto adapter = content_identity::parse_canonical_json(sensor.adapter_row);
      const auto* family = adapter.find_object_member("adapter");
      if (family == nullptr || !family->is_string() || family->as_string() != "data_exchange")
        continue;
      const auto settings = content_identity::parse_canonical_json(sensor.settings);
      const auto* description = settings.find_object_member("description");
      if (description == nullptr)
        throw core::ProblemError("data_exchange.description", core::ProblemKind::missing);
      auto decoded = data::DecodeDescription(*description);
      if (!decoded)
        throw core::ProblemError("data_exchange.description", core::ProblemKind::invalid_value);
      if (!devices.emplace(sensor.controllable_component_id.value(), std::move(*decoded)).second)
        throw core::ProblemError("data_exchange.target", core::ProblemKind::duplicate);
    }
  }
  return devices;
}

}  // namespace manyforge::deployment::detail
