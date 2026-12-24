#include "data_exchange_binding_internal.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <set>
#include <string_view>

namespace manyforge::deployment::detail {
namespace {

using Kind = core::ProblemKind;

[[noreturn]] void fail(const std::string_view path, const Kind kind) {
  throw core::ProblemError(std::string(path), kind);
}

const std::string& member_text(const CanonicalValue& value, const std::string_view member,
                               const std::string_view path) {
  const auto* text = value.find_object_member(member);
  if (!text || !text->is_string()) fail(path, Kind::wrong_type);
  return text->as_string();
}

}  // namespace

DataExchangeBlackboardKeys data_exchange_blackboard_keys(const CanonicalValue& program) {
  DataExchangeBlackboardKeys keys;
  const auto* blackboard = program.find_object_member("blackboard");
  if (!blackboard) return keys;
  if (!blackboard->is_object()) fail("program.blackboard", Kind::wrong_type);
  const auto* declarations = blackboard->find_object_member("keys");
  if (!declarations) return keys;
  if (!declarations->is_array()) fail("program.blackboard.keys", Kind::wrong_type);
  for (const auto& key : declarations->as_array())
    keys.emplace(member_text(key, "key", "program.blackboard.keys.key"), &key);
  return keys;
}

core::ProgramDataExchangeBindingDTO bind_data_exchange(
    const CanonicalValue& node, const DataExchangeDevices& devices,
    const DataExchangeBlackboardKeys& keys) {
  core::ProgramDataExchangeBindingDTO binding;
  binding.node_instance_id = member_text(node, "instance_id", "program.tree.instance_id");
  const auto node_path = "program.tree." + binding.node_instance_id;
  const auto path = node_path + ".parameters.";
  const auto* parameters = node.find_object_member("parameters");
  if (!parameters || !parameters->is_object())
    fail(node_path + ".parameters", Kind::wrong_type);
  const auto text = [&](const CanonicalValue& from, const char* name) -> const std::string& {
    return member_text(from, name, path + name);
  };
  binding.component_id = text(*parameters, "target");
  binding.operation = text(*parameters, "operation");
  const auto device = devices.find(binding.component_id);
  if (device == devices.end()) fail(path + "target", Kind::unknown_reference);
  const auto& operations = device->second.operations;
  const auto op = std::find_if(operations.begin(), operations.end(),
      [&](const auto& row) { return row.name == binding.operation; });
  if (op == operations.end()) fail(path + "operation", Kind::unknown_reference);
  binding.operation_index = static_cast<std::uint32_t>(op - operations.begin());
  binding.cancellable = op->stop == data::Stop::cancellable;
  // OD-642: every string field of the operation travels as a Program value
  // text, at most the fixed TextCapacity program_value; a field declared
  // larger is refused here, at Apply.
  for (const auto* fields : {&op->inputs, &op->outputs}) {
    const char* side = fields == &op->inputs ? "inputs." : "outputs.";
    for (const auto& field : *fields)
      if (data_exchange_field_bytes(field) > link::catalog::kProgramValueBytes)
        fail(path + side + field.key, Kind::too_large);
  }
  const auto [fields, bytes] = detail::data_exchange_bounds(*op);
  binding.max_fields = fields;
  binding.max_text_bytes = bytes;
  const auto* inputs = parameters->find_object_member("inputs");
  const auto* outputs = parameters->find_object_member("outputs");
  const auto* sources = node.find_object_member("value_sources");
  if (!inputs || !inputs->is_object()) fail(path + "inputs", Kind::wrong_type);
  if (!outputs || !outputs->is_object()) fail(path + "outputs", Kind::wrong_type);
  if (sources && !sources->is_object())
    fail(node_path + ".value_sources", Kind::wrong_type);
  const auto type_of = [](const data::Field& field) {
    return std::string(data::schema::types[static_cast<std::size_t>(field.type)]);
  };
  const auto check_key = [&](const std::string& name, const std::string& type,
                             const std::string& field_path) -> const CanonicalValue& {
    const auto key = keys.find(name);
    if (key == keys.end()) fail(field_path, Kind::unknown_reference);
    if (member_text(*key->second, "type", field_path) != type)
      fail(field_path, Kind::wrong_type);
    return *key->second;
  };
  for (std::size_t i = 0; i < op->inputs.size(); ++i) {
    const auto& field = op->inputs[i];
    const auto name = "inputs." + field.key;
    const auto* literal = inputs->find_object_member(field.key);
    const auto* source = sources ? sources->find_object_member(name) : nullptr;
    if (literal && source) fail(path + name, Kind::duplicate);
    if (!literal && !source) {
      if (field.presence == data::Presence::required) fail(path + name, Kind::missing);
      // The binding carries only the supplied inputs, so the goal omits this field.
      continue;
    }
    if (source) {
      if (text(*source, "kind") != "blackboard_key") fail(path + name, Kind::not_allowed);
      const auto& key = check_key(text(*source, "reference"), type_of(field), path + name);
      const auto& access = member_text(key, "access", path + name);
      if (access != "read" && access != "read_write") fail(path + name, Kind::not_allowed);
    } else if (!data::DecodeValue(field, *literal)) {
      fail(path + name, Kind::invalid_value);
    }
    binding.inputs.push_back({field.key, static_cast<std::uint32_t>(i), type_of(field)});
  }
  const auto source_count = sources ? sources->as_object().size() : 0U;
  if (inputs->as_object().size() + source_count != binding.inputs.size())
    fail(path + "inputs", Kind::unknown_member);
  std::set<std::string_view> written;
  for (std::size_t i = 0; i < op->outputs.size(); ++i) {
    const auto& field = op->outputs[i];
    const auto* mapped = outputs->find_object_member(field.key);
    if (!mapped) continue;
    const auto name = path + "outputs." + field.key;
    if (!mapped->is_string()) fail(name, Kind::wrong_type);
    const auto& key = check_key(mapped->as_string(), type_of(field), name);
    const auto& access = member_text(key, "access", name);
    if (access != "write" && access != "read_write")
      fail(name, Kind::not_allowed);
    if (!detail::data_exchange_output_fits_blackboard(field))
      fail(name, Kind::out_of_range);
    if (!written.insert(mapped->as_string()).second) fail(name, Kind::duplicate);
    binding.outputs.push_back({static_cast<std::uint32_t>(i), mapped->as_string(), type_of(field)});
  }
  if (outputs->as_object().size() != binding.outputs.size())
    fail(path + "outputs", Kind::unknown_member);
  return binding;
}

}  // namespace manyforge::deployment::detail
