#include "manyforge_program_engine/node_availability.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <set>
#include <tuple>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

[[nodiscard]] const CanonicalValue *Get(const CanonicalValue *value, const std::string_view name) {
  return value != nullptr && value->is_object() ? value->find_object_member(name) : nullptr;
}

[[nodiscard]] std::string Text(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

[[nodiscard]] TypedError Incompatible(std::string message) {
  return TypedError{std::string(codes::kProgramNodeAvailabilityIncompatible), std::move(message), {}, {}};
}

/// One registry row and the engine's adapter disposition of it.
struct Row {
  std::string node_id;
  std::string engine_id;
  std::string implementation_id;
  std::string executable_package_id;
  bool adapter_build_qualified{true};
  std::string unavailable_reason;
  [[nodiscard]] auto Key() const { return std::tie(node_id, engine_id, implementation_id, executable_package_id); }
};

/// The node environment's rows (`availability.implementations`), in row
/// order (the resolver's `sorted(..., key=row)`).
[[nodiscard]] std::variant<std::vector<Row>, TypedError> Rows(const Object &node_environment) {
  const CanonicalValue environment(node_environment);
  const CanonicalValue *rows = Get(Get(&environment, "availability"), "implementations");
  if (rows == nullptr || !rows->is_array())
    return Incompatible("the node environment carries no executable registry rows");
  std::vector<Row> result;
  for (const auto &value : rows->as_array()) {
    Row row{Text(Get(&value, "node_id")),          Text(Get(&value, "engine_id")),
            Text(Get(&value, "implementation_id")), Text(Get(&value, "executable_package_id")),
            true,                                  {}};
    if (row.node_id.empty() || row.engine_id.empty() || row.implementation_id.empty() ||
        row.executable_package_id.empty())
      return Incompatible("a node environment registry row is incomplete");
    const CanonicalValue *qualified = Get(&value, "adapter_build_qualified");
    row.adapter_build_qualified = qualified == nullptr || !qualified->is_bool() || qualified->as_bool();
    if (!row.adapter_build_qualified)
      // The deferred adapter's own reason (node_environment_projection.cpp
      // `DeferredDisposition`), beside the projection's two generic ones.
      if (const CanonicalValue *reasons = Get(&value, "reason_codes"); reasons != nullptr && reasons->is_array())
        for (const auto &reason : reasons->as_array())
          if (reason.is_string() && reason.as_string() != "program_binding_unselected" &&
              reason.as_string() != "program_runtime_owner_unavailable")
            row.unavailable_reason = reason.as_string();
    if (!row.adapter_build_qualified && row.unavailable_reason.empty())
      return Incompatible("node " + row.node_id + " lacks an adapter disposition reason");
    result.push_back(std::move(row));
  }
  std::sort(result.begin(), result.end(), [](const Row &left, const Row &right) { return left.Key() < right.Key(); });
  return result;
}

[[nodiscard]] Array Strings(const std::vector<std::string> &values) {
  Array array;
  for (const auto &value : values)
    array.emplace_back(value);
  return array;
}

}  // namespace

std::optional<std::string> NodeOwnerPort(const std::string_view node_id, const std::string_view owner_api) {
  // executable_node_resolver.py `_TASK_OWNER_PORTS` / `_INVOCATION_OWNER_PORTS`.
  static const std::map<std::string, std::string, std::less<>> kPorts = {
      {"assistant.model_request", "assistant_requests"},
      {"assistant.scene_context", "assistant_requests"},
      {"assistant.scene_selection", "assistant_requests"},
      {"kernel.operation", "kernel_operations"},
      {"kernel.reset", "kernel_controls"},
      {"kernel.stop", "kernel_controls"},
      {"kernel.cell_stop", "kernel_controls"},
      {"kernel.recovery", "kernel_controls"},
      {"planning.pick_sequence", "kernel_operations"},
      {"planning.place_sequence", "kernel_operations"},
      {"simulator.control", "simulator_control"},
      {"kernel.rules", "io_signals"},
      {"model.kinematics", "model_queries"},
      {"scene.carried_attachment", "scene_transactions"},
      {"scene.query", "scene_transactions"},
      {"scene.transaction", "scene_transactions"}};
  if (owner_api == "kernel.command_target") {
    if (node_id == "gripper.command_position")
      return "kernel_operations";
    if (node_id == "gripper.check_status" || node_id == "gripper.wait_for_status")
      return "gripper_status";
    if (node_id == "io.wait_for_input")
      return "io_watches";
    return "io_signals";  // io.get_input, io.check_input, io.set_output, io.clear_outside_change
  }
  if (const auto found = kPorts.find(owner_api); found != kPorts.end())
    return found->second;
  // The run serves `orchestration.operator` and `orchestration.selection_stop`
  // itself; `geometry.compare`, `orchestration.blackboard`,
  // `orchestration.clock` and `orchestration.control_flow` are owner neutral.
  return std::nullopt;
}

std::vector<std::string> NodeOwnerPorts(const Object &node_environment, const CatalogParameterRules &catalog) {
  std::set<std::string> ports;
  if (auto rows = Rows(node_environment); std::holds_alternative<std::vector<Row>>(rows))
    for (const auto &row : std::get<std::vector<Row>>(rows))
      if (const auto *execution = catalog.Execution(row.node_id))
        if (auto port = NodeOwnerPort(row.node_id, execution->owner_api))
          ports.insert(*port);
  return {ports.begin(), ports.end()};
}

std::variant<CanonicalValue, TypedError> ProjectNodeAvailability(
    const Object &node_environment, const CatalogParameterRules &catalog, const std::string &program_binding_id,
    const std::map<std::string, AvailabilityFact, std::less<>> &owner_by_port,
    const std::vector<std::string> &required_node_ids) {
  auto read = Rows(node_environment);
  if (auto *refused = std::get_if<TypedError>(&read))
    return std::move(*refused);
  const auto &rows = std::get<std::vector<Row>>(read);
  std::set<std::string> node_ids;
  std::set<std::string> ports;
  std::map<std::string, std::optional<std::string>, std::less<>> port_of;
  for (const auto &row : rows) {
    const auto *execution = catalog.Execution(row.node_id);
    if (execution == nullptr)
      return Incompatible("node " + row.node_id + " is not in the catalog");
    node_ids.insert(row.node_id);
    auto port = NodeOwnerPort(row.node_id, execution->owner_api);
    if (port.has_value())
      ports.insert(*port);
    port_of[row.node_id] = std::move(port);
  }
  std::set<std::string> named;
  for (const auto &[port, fact] : owner_by_port)
    named.insert(port);
  if (named != ports)
    return Incompatible("owner facts is not exact");
  if (!std::is_sorted(required_node_ids.begin(), required_node_ids.end()) ||
      std::adjacent_find(required_node_ids.begin(), required_node_ids.end()) != required_node_ids.end() ||
      std::any_of(required_node_ids.begin(), required_node_ids.end(),
                  [&](const std::string &id) { return id.empty() || !node_ids.contains(id); }))
    return Incompatible("required_node_ids must be a unique canonical registry subset");

  Array implementations;
  std::map<std::string, std::pair<bool, std::vector<std::string>>, std::less<>> by_node;
  for (const auto &row : rows) {
    const auto &port = port_of.at(row.node_id);
    AvailabilityFact owner;
    if (!row.adapter_build_qualified)
      owner = {false, {"program_runtime_owner_unavailable"}};
    else if (port.has_value())
      owner = owner_by_port.find(*port)->second;
    std::set<std::string> reasons;
    if (!row.adapter_build_qualified)
      reasons.insert(row.unavailable_reason);
    // The admitted binding serves every row (program_run_owner.py).
    if (!owner.available)
      reasons.insert(owner.reason_codes.begin(), owner.reason_codes.end());
    const bool available = row.adapter_build_qualified && owner.available;
    std::vector<std::string> reason_codes(reasons.begin(), reasons.end());
    by_node[row.node_id] = {available, reason_codes};
    implementations.emplace_back(Object{
        {"node_id", CanonicalValue(row.node_id)},
        {"engine_id", CanonicalValue(row.engine_id)},
        {"implementation_id", CanonicalValue(row.implementation_id)},
        {"executable_package_id", CanonicalValue(row.executable_package_id)},
        {"authoring_available", CanonicalValue(true)},
        {"adapter_build_qualified", CanonicalValue(row.adapter_build_qualified)},
        {"binding_available", CanonicalValue(true)},
        {"owner_port_name", port.has_value() ? CanonicalValue(*port) : CanonicalValue()},
        {"owner_health_available", CanonicalValue(owner.available)},
        {"execution_available", CanonicalValue(available)},
        {"implementation_identity_resolved", CanonicalValue(true)},
        {"reason_codes", CanonicalValue(Strings(reason_codes))}});
  }
  bool available = !program_binding_id.empty() && !required_node_ids.empty();
  std::set<std::string> aggregate;
  for (const auto &id : required_node_ids) {
    const auto &[node_available, reasons] = by_node.at(id);
    available = available && node_available;
    aggregate.insert(reasons.begin(), reasons.end());
  }
  if (program_binding_id.empty())
    aggregate.insert("program_binding_unselected");
  const CanonicalValue *digest = nullptr;
  for (const auto &[name, value] : node_environment)
    if (name == "environment_digest")
      digest = &value;
  return CanonicalValue(Object{
      {"schema_version", CanonicalValue(std::string(kNodeExecutionAvailabilityApi))},
      {"environment_digest", digest != nullptr ? *digest : CanonicalValue()},
      {"program_binding_id", program_binding_id.empty() ? CanonicalValue() : CanonicalValue(program_binding_id)},
      {"required_node_ids", CanonicalValue(Strings(required_node_ids))},
      {"portable_authoring_available", CanonicalValue(true)},
      {"execution_available", CanonicalValue(available)},
      {"reason_codes", CanonicalValue(Strings({aggregate.begin(), aggregate.end()}))},
      {"implementations", CanonicalValue(std::move(implementations))}});
}

}  // namespace manyforge::program_engine
