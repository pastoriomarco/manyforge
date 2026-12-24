// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The canonical edge is used by Apply and component construction only.
#include <charconv>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_data_interfaces/data.hpp>
#include <type_traits>

namespace manyforge::data {
namespace detail {
using Json = content_identity::CanonicalValue;
inline constexpr std::int64_t safe = 9007199254740991LL;

inline std::optional<std::int64_t> Integer(const Json &v) {
  if (v.is_number()) {
    const auto n = v.as_number();
    if (std::abs(n) <= safe && n == std::trunc(n)) return static_cast<std::int64_t>(n);
  } else if (v.is_string()) {
    const auto &text = v.as_string();
    std::int64_t n{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), n);
    if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && (n > safe || n < -safe) &&
        std::to_string(n) == text)
      return n;
  }
  return {};
}
inline bool Shape(const Json &row, std::span<const std::string_view> names,
                  std::span<const std::string_view> required) {
  if (!row.is_object()) return false;
  for (const auto &[key, value] : row.as_object())
    if (std::ranges::find(names, key) == names.end()) return false;
  for (const auto key : required)
    if (!row.find_object_member(key)) return false;
  return true;
}
inline bool Shape(const Json &row, std::initializer_list<std::string_view> names) { return Shape(row, names, names); }
inline std::string Text(const Json &row, std::string_view key) {
  const auto *v = row.find_object_member(key);
  return v && v->is_string() ? v->as_string() : std::string{};
}
inline bool Strings(const Json &row, std::vector<std::string> &values) {
  if (!row.is_array() || row.as_array().empty()) return false;
  for (const auto &v : row.as_array()) {
    if (!v.is_string()) return false;
    values.push_back(v.as_string());
  }
  return true;
}
inline bool ReadFields(const Json &rows, std::vector<Field> &fields) {
  if (!rows.is_array() || rows.as_array().size() > schema::maxFields) return false;
  for (const auto &row : rows.as_array()) {
    if (!Shape(row, schema::FieldKeys, schema::FieldRequired)) return false;
    auto &f = fields.emplace_back();
    f.key = Text(row, "key");
    const auto type = Parse<Type>(schema::types, Text(row, "type"));
    if (!type) return false;
    f.type = *type;
    if (row.find_object_member("presence")) {
      const auto p = Parse<Presence>(schema::presences, Text(row, "presence"));
      if (!p) return false;
      f.presence = *p;
    }
    if (const auto *v = row.find_object_member("values"); v && !Strings(*v, f.values)) return false;
    if (const auto *v = row.find_object_member("max_length")) {
      const auto n = Integer(*v);
      if (!n || *n <= 0 || *n > static_cast<std::int64_t>(schema::maxCharacters)) return false;
      f.max_length = *n;
    }
    for (const bool low : {true, false}) {
      const auto *v = row.find_object_member(low ? "min" : "max");
      if (!v) continue;
      if (!v->is_number()) return false;
      if (*type == Type::int64) {
        const auto n = Integer(*v);
        if (!n) return false;
        (low ? f.min_int64 : f.max_int64) = n;
      } else {
        (low ? f.min_float64 : f.max_float64) = v->as_number();
      }
    }
  }
  return true;
}
template <std::size_t N>
inline bool ReadVector(const Json &row, std::array<double, N> &out) {
  if (!row.is_array() || row.as_array().size() != N) return false;
  for (std::size_t i = 0; i < N; ++i) {
    if (!row.as_array()[i].is_number()) return false;
    out[i] = row.as_array()[i].as_number();
  }
  return true;
}
inline Json Vector(const auto &array) {
  Json::Array out;
  for (const auto v : array) out.emplace_back(v == 0 ? 0.0 : v);
  return Json(std::move(out));
}
}  // namespace detail

// Apply only. Match SqliteOperationJournal::WriteDataExchangeCompleted's
// named arrays. An invalid reply can carry received_outputs and error_details
// together. The caller budgets the envelope, including its empty outputs.
inline std::size_t MaxNamedValuesBytes(const Operation &operation) {
  using namespace std::literals;
  const auto quoted = [](const std::string &text) {
    return content_identity::canonical_json(content_identity::CanonicalValue(text)).size();
  };
  const auto size_of = [&](const Field &field) -> std::size_t {
    constexpr std::size_t number = 24;  // generate_link_schema.py JSON_NUMBER
    constexpr std::size_t escape = 6;   // longest JSON escape of a Unicode scalar
    switch (field.type) {
      case Type::boolean:
        return "false"sv.size();
      case Type::int64:
      case Type::float64:
        return number;
      case Type::string: {
        if (field.values.empty()) return 2U + escape * field.max_length;
        std::size_t longest = 0;
        for (const auto &text : field.values) longest = std::max(longest, quoted(text));
        return longest;
      }
      case Type::stored_pose:
        return R"({"frame_ref":{"frame":{"component_id":"","frame_id":""},"kind":"target_frame"},"orientation":{"xyzw":[,,,]},"position_m":[,,]})"sv
                   .size() +
               2U * schema::nameBytes * escape + 7U * number;
    }
    return 0U;
  };
  const auto named = [&](const std::vector<Field> &rows) {
    std::size_t bytes = 2U;
    for (const auto &field : rows) bytes += R"({"name":,"value":})"sv.size() + quoted(field.key) + size_of(field);
    if (!rows.empty()) bytes += rows.size() - 1U;
    return bytes;
  };
  std::size_t details = 2U;
  for (const auto &error : operation.errors) details = std::max(details, named(error.details));
  return named(operation.outputs) + details;
}

inline std::optional<Description> DecodeDescription(const content_identity::CanonicalValue &source) {
  using namespace detail;
  if (!Shape(source, schema::DeviceDescriptionKeys, schema::DeviceDescriptionRequired)) return {};
  const auto &device = *source.find_object_member("device");
  const auto &ops = *source.find_object_member("operations");
  if (!Shape(device, schema::DeviceKeys, schema::DeviceRequired) || !ops.is_array() ||
      ops.as_array().size() > schema::maxFields)
    return {};
  Description out;
  out.interface_version = Text(source, "interface");
  out.device = {Text(device, "vendor"), Text(device, "model"), Text(device, "adapter_version")};
  for (const auto &item : ops.as_array()) {
    if (!Shape(item, schema::OperationKeys, schema::OperationRequired)) return {};
    auto &op = out.operations.emplace_back();
    op.name = Text(item, "name");
    const auto stop = Parse<Stop>(schema::stops, Text(item, "stop"));
    if (!stop || !ReadFields(*item.find_object_member("inputs"), op.inputs) ||
        !ReadFields(*item.find_object_member("outputs"), op.outputs))
      return {};
    op.stop = *stop;
    const auto &errors = *item.find_object_member("errors");
    if (!errors.is_array() || errors.as_array().size() > schema::maxFields) return {};
    for (const auto &error : errors.as_array()) {
      if (!Shape(error, schema::DataErrorDeclarationKeys, schema::DataErrorDeclarationRequired)) return {};
      auto &e = op.errors.emplace_back();
      e.code = Text(error, "code");
      e.alarm = Text(error, "alarm");
      const auto outcome = Parse<Outcome>(schema::outcomes, Text(error, "outcome"));
      if (!outcome || !Strings(*error.find_object_member("reasons"), e.reasons)) return {};
      e.outcome = *outcome;
      if (const auto *rows = error.find_object_member("details"); rows && !ReadFields(*rows, e.details)) return {};
    }
  }
  if (!CheckDescription(out)) return {};
  return out;
}

inline std::optional<Value> DecodeValue(const Field &f, const content_identity::CanonicalValue &source) {
  using namespace detail;
  Value value;
  switch (f.type) {
    case Type::boolean:
      if (!source.is_bool()) return {};
      value = source.as_bool();
      break;
    case Type::int64: {
      const auto n = Integer(source);
      if (!n) return {};
      value = *n;
      break;
    }
    case Type::float64:
      if (!source.is_number()) return {};
      value = source.as_number();
      break;
    case Type::string:
      if (!source.is_string()) return {};
      value = source.as_string();
      break;
    case Type::stored_pose: {
      if (!Shape(source, {"frame_ref", "orientation", "position_m"})) return {};
      const auto &frame = *source.find_object_member("frame_ref");
      const auto &orientation = *source.find_object_member("orientation");
      Pose pose;
      if (Shape(frame, {"kind", "frame"}) && Text(frame, "kind") == "target_frame") {
        const auto &ref = *frame.find_object_member("frame");
        if (!Shape(ref, {"component_id", "frame_id"})) return {};
        pose.component = Text(ref, "component_id");
        pose.role = Text(ref, "frame_id");
        if (!Name(pose.component) || !Name(pose.role)) return {};
      } else if (!Shape(frame, {"kind"}) || Text(frame, "kind") != "cell_frame")
        return {};
      if (!ReadVector(*source.find_object_member("position_m"), pose.position_m)) return {};
      if (Shape(orientation, {"xyzw"})) {
        if (!ReadVector(*orientation.find_object_member("xyzw"), pose.xyzw)) return {};
      } else if (Shape(orientation, {"rpy_deg"})) {
        std::array<double, 3> angles{};
        if (!ReadVector(*orientation.find_object_member("rpy_deg"), angles)) return {};
        pose.xyzw = RpyToXyzw(angles);
      } else
        return {};
      value = pose;
      break;
    }
  }
  if (!CheckValue(f, value)) return {};
  return value;
}

// A resolved non-cell frame is supplied by the cell's frame owner.
inline content_identity::CanonicalValue EncodeValue(const Value &value,
                                                    const content_identity::CanonicalValue *resolved_frame = nullptr) {
  using namespace detail;
  return std::visit(
      [&](const auto &v) -> Json {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::int64_t>) {
          if (v > safe || v < -safe) return Json(std::to_string(v));
          return Json(static_cast<double>(v));
        } else if constexpr (std::is_same_v<T, double>) {
          return Json(v == 0 ? 0.0 : v);
        } else if constexpr (std::is_same_v<T, Pose>) {
          if (!resolved_frame && !v.frame_id.empty())
            throw content_identity::CanonicalValueError("unresolved data pose frame");
          Json frame = resolved_frame ? *resolved_frame : Json(Json::Object{{"kind", Json("cell_frame")}});
          if (!resolved_frame && !v.component.empty())
            frame = Json(Json::Object{
                {"kind", Json("target_frame")},
                {"frame", Json(Json::Object{{"component_id", Json(v.component)}, {"frame_id", Json(v.role)}})}});
          return Json(Json::Object{{"frame_ref", std::move(frame)},
                                   {"position_m", Vector(v.position_m)},
                                   {"orientation", Json(Json::Object{{"xyzw", Vector(v.xyzw)}})}});
        } else
          return Json(v);
      },
      value);
}

namespace detail {
inline bool ReadValues(const Json &object, const std::vector<Field> &fields, std::vector<DataValue> &values) {
  if (!object.is_object() || object.as_object().size() > fields.size()) return false;
  for (const auto &field : fields) {
    const auto *node = object.find_object_member(field.key);
    if (!node) continue;
    auto v = DecodeValue(field, *node);
    if (!v) return false;
    values.push_back({field.key, std::move(*v)});
  }
  return values.size() == object.as_object().size();
}
inline bool ReadResult(const Operation &op, const Json &row, Result &result) {
  if (!row.is_object()) return false;
  const auto outcome = Parse<Outcome>(schema::outcomes, Text(row, "outcome"));
  if (!outcome) return false;
  result.outcome = *outcome;
  if (*outcome == Outcome::completed) {
    if (!Shape(row, {"outcome", "outputs"}) ||
        !ReadValues(*row.find_object_member("outputs"), op.outputs, result.outputs))
      return false;
  } else {
    if (!Shape(row, {"outcome", "error"})) return false;
    const auto &error = *row.find_object_member("error");
    constexpr std::string_view keys[] = {"code", "reason", "details", "external_text"};
    constexpr std::string_view required[] = {"code", "reason"};
    if (!Shape(error, keys, required)) return false;
    auto &e = result.error;
    e.code = Text(error, "code");
    e.reason = Text(error, "reason");
    const auto decl = std::ranges::find(op.errors, e.code, &Error::code);
    if (decl == op.errors.end()) return false;
    if (const auto *v = error.find_object_member("external_text")) {
      if (!v->is_string()) return false;
      e.external_text = v->as_string();
    }
    if (const auto *v = error.find_object_member("details"); v && !ReadValues(*v, decl->details, e.details))
      return false;
  }
  return CheckResult(op, result, *outcome == Outcome::cancelled);
}
}  // namespace detail

inline std::optional<StandIn> DecodeStandIn(const Description &d, const content_identity::CanonicalValue &scripts) {
  if (!scripts.is_object() || scripts.as_object().size() != d.operations.size()) return {};
  std::vector<std::vector<Result>> compiled;
  for (const auto &op : d.operations) {
    const auto *rows = scripts.find_object_member(op.name);
    if (!rows || !rows->is_array() || rows->as_array().empty()) return {};
    auto &results = compiled.emplace_back();
    for (const auto &row : rows->as_array())
      if (!detail::ReadResult(op, row, results.emplace_back())) return {};
  }
  return StandIn(std::move(compiled));
}
}  // namespace manyforge::data
