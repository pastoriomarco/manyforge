// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <manyforge_data_interfaces/description.generated.hpp>
#include <numbers>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::data {
enum class Type : std::uint8_t { boolean, int64, float64, string, stored_pose };
enum class Presence : std::uint8_t { required, omittable };
enum class Stop : std::uint8_t { atomic, cancellable };
enum class Outcome : std::uint8_t { completed, not_performed, effect_unknown, cancelled };
struct Pose {
  std::array<double, 3> position_m{};
  std::array<double, 4> xyzw{};
  std::string frame_id;
  // Authored frames are resolved to a ROS frame by the installed cell binding.
  std::string component{}, role{};
  bool operator==(const Pose &) const = default;
};
using Value = std::variant<bool, std::int64_t, double, std::string, Pose>;
// Fixed-axis roll, pitch and yaw in degrees, matching the engine's StoredPoseParts conversion.
inline std::array<double, 4> RpyToXyzw(const std::array<double, 3> &degrees) {
  constexpr auto half = std::numbers::pi / 360.0;
  const double r = degrees[0] * half, p = degrees[1] * half, y = degrees[2] * half;
  const double cr = std::cos(r), sr = std::sin(r), cp = std::cos(p), sp = std::sin(p);
  const double cy = std::cos(y), sy = std::sin(y);
  return {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy, cr * cp * sy - sr * sp * cy,
          cr * cp * cy + sr * sp * sy};
}
struct DataValue {
  std::string key;
  Value value;
  bool operator==(const DataValue &) const = default;
};
struct DataError {
  std::string code, reason;
  std::vector<DataValue> details;
  std::string external_text;
  bool operator==(const DataError &) const = default;
};
struct Result {
  Outcome outcome{};
  std::vector<DataValue> outputs;
  DataError error;
  bool operator==(const Result &) const = default;
};
struct Field {
  std::string key;
  Type type{};
  Presence presence{};
  std::vector<std::string> values;
  std::size_t max_length{};
  // Integer bounds must not round through binary64.
  std::optional<std::int64_t> min_int64, max_int64;
  std::optional<double> min_float64, max_float64;
};
struct Error {
  std::string code;
  std::vector<std::string> reasons;
  Outcome outcome{};
  std::string alarm;
  std::vector<Field> details;
};
struct Operation {
  std::string name;
  Stop stop{};
  std::vector<Field> inputs, outputs;
  std::vector<Error> errors;
};
struct Device {
  std::string vendor, model, adapter_version;
};
struct Description {
  std::string interface_version;
  Device device;
  std::vector<Operation> operations;
};

namespace detail {
template <class Enum, class Names>
inline std::optional<Enum> Parse(const Names &names, std::string_view text) {
  const auto pos = std::find(names.begin(), names.end(), text);
  if (pos == names.end()) return {};
  return static_cast<Enum>(pos - names.begin());
}
inline bool Name(std::string_view value) { return !value.empty() && value.size() <= schema::nameBytes; }
inline std::size_t Characters(std::string_view value) {
  return std::count_if(value.begin(), value.end(), [](unsigned char ch) { return (ch & 0xc0) != 0x80; });
}
template <class Range, class Key>
inline bool Unique(const Range &rows, Key key) {
  std::set<std::string_view> names;
  for (const auto &row : rows)
    if (!names.emplace(key(row)).second) return false;
  return true;
}
enum class FieldUse { input, output, error_detail };
inline bool Fields(const std::vector<Field> &fields, FieldUse use) {
  if (fields.size() > schema::maxFields || !Unique(fields, [](const Field &f) -> std::string_view { return f.key; }))
    return false;
  for (const auto &f : fields) {
    if (!Name(f.key) ||
        (use != FieldUse::error_detail && std::ranges::find(schema::reserved, f.key) != schema::reserved.end()))
      return false;
    // Only inputs are addressed through a nested Blackboard source path.
    if (use == FieldUse::input && (schema::inputFirst.find(f.key.front()) == std::string_view::npos ||
                                   f.key.find_first_not_of(schema::inputRest, 1) != std::string::npos))
      return false;
    if (f.type == Type::string) {
      if ((!f.max_length && f.values.empty()) || f.max_length > schema::maxCharacters ||
          !Unique(f.values, [](std::string_view v) { return v; }))
        return false;
      for (const auto &v : f.values)
        if (Characters(v) > (f.max_length ? f.max_length : schema::maxCharacters)) return false;
    } else if (f.max_length || !f.values.empty())
      return false;
    if ((f.min_int64 || f.max_int64) && f.type != Type::int64) return false;
    if ((f.min_float64 || f.max_float64) && f.type != Type::float64) return false;
    if (f.min_int64 && f.max_int64 && *f.min_int64 > *f.max_int64) return false;
    if (!std::isfinite(f.min_float64.value_or(0)) || !std::isfinite(f.max_float64.value_or(0)) ||
        (f.min_float64 && f.max_float64 && *f.min_float64 > *f.max_float64))
      return false;
  }
  return true;
}
template <class Number>
inline bool Inside(Number value, std::optional<Number> low, std::optional<Number> high) {
  return (!low || value >= *low) && (!high || value <= *high);
}
}  // namespace detail

inline bool CheckDescription(const Description &d) {
  using detail::FieldUse;
  if (d.interface_version != schema::version || d.device.vendor.empty() || d.device.model.empty() ||
      d.device.adapter_version.empty() || d.operations.empty() || d.operations.size() > schema::maxFields ||
      !detail::Unique(d.operations, [](const Operation &op) -> std::string_view { return op.name; }))
    return false;
  for (const auto &op : d.operations) {
    if (!detail::Name(op.name) || !detail::Fields(op.inputs, FieldUse::input) ||
        !detail::Fields(op.outputs, FieldUse::output) ||
        op.errors.size() > schema::maxFields ||
        !detail::Unique(op.errors, [](const Error &e) -> std::string_view { return e.code; }))
      return false;
    for (const auto &error : op.errors) {
      if (!detail::Name(error.code) || error.outcome == Outcome::completed ||
          std::ranges::find(schema::alarms, error.alarm) == schema::alarms.end() || error.reasons.empty() ||
          !std::ranges::all_of(error.reasons, detail::Name) ||
          !detail::Unique(error.reasons, [](std::string_view v) { return v; }) ||
          !detail::Fields(error.details, FieldUse::error_detail))
        return false;
    }
  }
  return true;
}

inline bool CheckValue(const Field &f, const Value &value) {
  if (value.index() != static_cast<std::size_t>(f.type)) return false;
  switch (f.type) {
    case Type::boolean:
      return true;
    case Type::int64:
      return detail::Inside(std::get<std::int64_t>(value), f.min_int64, f.max_int64);
    case Type::float64: {
      const auto v = std::get<double>(value);
      return std::isfinite(v) && detail::Inside(v, f.min_float64, f.max_float64);
    }
    case Type::string: {
      const auto &text = std::get<std::string>(value);
      return (!f.max_length || detail::Characters(text) <= f.max_length) &&
             (f.values.empty() || std::ranges::find(f.values, text) != f.values.end());
    }
    case Type::stored_pose: {
      const auto &pose = std::get<Pose>(value);
      const auto finite = [](double v) { return std::isfinite(v); };
      double squared = 0;
      for (double v : pose.xyzw) squared += v * v;
      return pose.frame_id.size() <= schema::nameBytes && std::ranges::all_of(pose.position_m, finite) &&
             std::abs(squared - 1.0) <= 1e-6;
    }
  }
  return false;
}

inline bool CheckValues(std::span<const Field> fields, std::span<const DataValue> values) {
  if (values.size() > fields.size()) return false;
  // Apply and Mock emit declaration order. ROS peers may send another
  // order, so only those messages need an index at this edge.
  std::size_t found = 0;
  for (const auto &f : fields) {
    if (found < values.size() && values[found].key == f.key) {
      if (!CheckValue(f, values[found].value)) return false;
      ++found;
    } else if (f.presence != Presence::omittable) {
      if (found == values.size()) return false;
      break;
    }
  }
  if (found == values.size()) return true;
  std::vector<const DataValue *> by_name;
  by_name.reserve(values.size());
  for (const auto &row : values) by_name.push_back(&row);
  std::ranges::sort(by_name, {}, &DataValue::key);
  found = 0;
  for (const auto &f : fields) {
    const auto it = std::ranges::lower_bound(by_name, f.key, {}, &DataValue::key);
    if (it == by_name.end() || (*it)->key != f.key) {
      if (f.presence != Presence::omittable) return false;
    } else {
      if (!CheckValue(f, (*it)->value)) return false;
      ++found;
    }
  }
  // With unique declarations, a duplicate or undeclared key leaves an unmatched row.
  return found == values.size();
}
inline bool CheckInputs(const Operation &op, std::span<const DataValue> inputs) {
  return CheckValues(op.inputs, inputs);
}
inline bool CheckResult(const Operation &op, const Result &result, bool canceled_status) {
  if (canceled_status != (result.outcome == Outcome::cancelled) || (canceled_status && op.stop != Stop::cancellable))
    return false;
  if (result.outcome == Outcome::completed)
    return result.error == DataError{} && CheckValues(op.outputs, result.outputs);
  const auto &error = result.error;
  const auto decl = std::ranges::find(op.errors, error.code, &Error::code);
  return result.outputs.empty() && decl != op.errors.end() && decl->outcome == result.outcome &&
         std::ranges::find(decl->reasons, error.reason) != decl->reasons.end() &&
         CheckValues(decl->details, error.details);
}

namespace detail {
template <class T>
inline bool Narrower(const std::optional<T> &low, const std::optional<T> &high, const std::optional<T> &next_low,
                     const std::optional<T> &next_high) {
  return (!low || (next_low && *next_low >= *low)) && (!high || (next_high && *next_high <= *high));
}
inline bool CoversFields(const std::vector<Field> &imported, const std::vector<Field> &published, FieldUse use) {
  if (imported.size() != published.size()) return false;
  // The host may omit an optional input. The peer must supply every required output or detail.
  const auto compatible_change = use == FieldUse::input ? Presence::omittable : Presence::required;
  for (const auto &old : imported) {
    const auto f = std::ranges::find(published, old.key, &Field::key);
    if (f == published.end() || f->type != old.type ||
        (f->presence != old.presence && f->presence != compatible_change))
      return false;
    // The peer accepts imported inputs and supplies values within the imported result contract.
    const auto &wider = use == FieldUse::input ? *f : old;
    const auto &narrower = use == FieldUse::input ? old : *f;
    if (!Narrower(wider.min_int64, wider.max_int64, narrower.min_int64, narrower.max_int64) ||
        !Narrower(wider.min_float64, wider.max_float64, narrower.min_float64, narrower.max_float64))
      return false;
    if (f->type == Type::string) {
      if (narrower.values.empty()) {
        if (!wider.values.empty() || narrower.max_length > wider.max_length) return false;
      } else {
        for (const auto &v : narrower.values)
          if (!CheckValue(wider, v)) return false;
      }
    }
  }
  return true;
}
}  // namespace detail

inline bool Covers(const Description &imported, const Description &published, std::span<const std::string> used) {
  using detail::FieldUse;
  if (imported.interface_version != published.interface_version) return false;
  for (const auto &name : used) {
    const auto old = std::ranges::find(imported.operations, name, &Operation::name);
    const auto op = std::ranges::find(published.operations, name, &Operation::name);
    if (old == imported.operations.end() || op == published.operations.end() || old->stop != op->stop ||
        !detail::CoversFields(old->inputs, op->inputs, FieldUse::input) ||
        !detail::CoversFields(old->outputs, op->outputs, FieldUse::output))
      return false;
    for (const auto &error : op->errors) {
      const auto allowed = std::ranges::find(old->errors, error.code, &Error::code);
      if (allowed == old->errors.end() || allowed->outcome != error.outcome ||
          !detail::CoversFields(allowed->details, error.details, FieldUse::error_detail))
        return false;
      for (const auto &reason : error.reasons)
        if (std::ranges::find(allowed->reasons, reason) == allowed->reasons.end()) return false;
    }
  }
  return true;
}

class StandIn {
 public:
  explicit StandIn(std::vector<std::vector<Result>> scripts) : scripts_(std::move(scripts)), cursor_(scripts_.size()) {}
  // Single owner, one open exchange. A refused goal never advances a script.
  const Result &Next(std::size_t operation) {
    const auto &script = scripts_.at(operation);
    auto &cursor = cursor_.at(operation);
    const auto &result = script.at(cursor);
    cursor = (cursor + 1) % script.size();
    return result;
  }

 private:
  std::vector<std::vector<Result>> scripts_;
  std::vector<std::size_t> cursor_;
};
}  // namespace manyforge::data
