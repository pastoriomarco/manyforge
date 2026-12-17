// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <manyforge_data_interfaces/action/exchange_data.hpp>
#include <manyforge_data_interfaces/data.hpp>
#include <manyforge_data_interfaces/msg/device_description.hpp>

namespace manyforge::data {
namespace wire = ::manyforge_data_interfaces::msg;
using ExchangeData = ::manyforge_data_interfaces::action::ExchangeData;

// The type and outcome numbers are the wire contract. Reordering either
// vocabulary without updating the interface must fail at compile time.
static_assert(wire::DataValue::BOOL == static_cast<unsigned>(Type::boolean) &&
              wire::DataValue::INT64 == static_cast<unsigned>(Type::int64) &&
              wire::DataValue::FLOAT64 == static_cast<unsigned>(Type::float64) &&
              wire::DataValue::STRING == static_cast<unsigned>(Type::string) &&
              wire::DataValue::POSE == static_cast<unsigned>(Type::stored_pose));
static_assert(ExchangeData::Result::COMPLETED == static_cast<unsigned>(Outcome::completed) &&
              ExchangeData::Result::NOT_PERFORMED == static_cast<unsigned>(Outcome::not_performed) &&
              ExchangeData::Result::EFFECT_UNKNOWN == static_cast<unsigned>(Outcome::effect_unknown) &&
              ExchangeData::Result::CANCELLED == static_cast<unsigned>(Outcome::cancelled));

inline wire::DataValue ToRos(const DataValue &row) {
  wire::DataValue out;
  out.key = row.key;
  out.type = static_cast<std::uint8_t>(row.value.index());
  switch (out.type) {
    case wire::DataValue::BOOL:
      out.bool_value = std::get<bool>(row.value);
      break;
    case wire::DataValue::INT64:
      out.int64_value = std::get<std::int64_t>(row.value);
      break;
    case wire::DataValue::FLOAT64:
      out.float64_value = std::get<double>(row.value);
      break;
    case wire::DataValue::STRING:
      out.string_value = std::get<std::string>(row.value);
      break;
    case wire::DataValue::POSE: {
      const auto &pose = std::get<Pose>(row.value);
      out.pose_frame_id = pose.frame_id;
      auto &p = out.pose_value.position;
      p.x = pose.position_m[0];
      p.y = pose.position_m[1];
      p.z = pose.position_m[2];
      auto &q = out.pose_value.orientation;
      q.x = pose.xyzw[0];
      q.y = pose.xyzw[1];
      q.z = pose.xyzw[2];
      q.w = pose.xyzw[3];
      break;
    }
  }
  return out;
}

inline std::optional<DataValue> FromRos(const wire::DataValue &row) {
  switch (row.type) {
    case wire::DataValue::BOOL:
      return DataValue{row.key, row.bool_value};
    case wire::DataValue::INT64:
      return DataValue{row.key, row.int64_value};
    case wire::DataValue::FLOAT64:
      return DataValue{row.key, row.float64_value};
    case wire::DataValue::STRING:
      return DataValue{row.key, row.string_value};
    case wire::DataValue::POSE: {
      const auto &p = row.pose_value.position;
      const auto &q = row.pose_value.orientation;
      if (row.pose_frame_id.empty()) return {};
      return DataValue{row.key, Pose{{p.x, p.y, p.z}, {q.x, q.y, q.z, q.w}, row.pose_frame_id}};
    }
    default:
      return {};
  }
}

// Preserve decodable evidence even when another received value has a bad tag.
inline bool FromRos(const ExchangeData::Result &raw, Result &result) {
  result = {};
  bool valid = raw.outcome <= ExchangeData::Result::CANCELLED;
  result.outcome = static_cast<Outcome>(raw.outcome);
  result.error.code = raw.error.code;
  result.error.reason = raw.error.reason;
  result.error.external_text = raw.error.external_text;
  auto read = [&](const auto &rows, auto &out) {
    for (const auto &row : rows) {
      auto value = FromRos(row);
      if (value)
        out.push_back(std::move(*value));
      else
        valid = false;
    }
  };
  read(raw.outputs, result.outputs);
  read(raw.error.details, result.error.details);
  return valid;
}
inline std::optional<Result> FromRos(const ExchangeData::Result &raw) {
  Result result;
  if (!FromRos(raw, result)) return {};
  return result;
}
inline ExchangeData::Result ToRos(const Result &result) {
  ExchangeData::Result out;
  out.outcome = static_cast<std::uint8_t>(result.outcome);
  for (const auto &v : result.outputs) out.outputs.push_back(ToRos(v));
  out.error.code = result.error.code;
  out.error.reason = result.error.reason;
  out.error.external_text = result.error.external_text;
  for (const auto &v : result.error.details) out.error.details.push_back(ToRos(v));
  return out;
}

namespace detail {
inline bool FromRosFields(const std::vector<wire::Field> &source, std::vector<Field> &out) {
  if (source.size() > schema::maxFields) return false;
  for (const auto &row : source) {
    auto type = Parse<Type>(schema::types, row.type);
    auto presence =
        row.presence.empty() ? std::optional{Presence::required} : Parse<Presence>(schema::presences, row.presence);
    if (!type || !presence) return false;
    auto &f = out.emplace_back();
    f.key = row.key;
    f.type = *type;
    f.presence = *presence;
    f.values = row.values;
    f.max_length = row.max_length;
    if (f.type == Type::int64) {
      if (row.has_min) f.min_int64 = row.min_int64;
      if (row.has_max) f.max_int64 = row.max_int64;
    } else {
      if (row.has_min) f.min_float64 = row.min_float64;
      if (row.has_max) f.max_float64 = row.max_float64;
    }
  }
  return true;
}
inline void ToRosFields(const std::vector<Field> &source, std::vector<wire::Field> &out) {
  for (const auto &f : source) {
    auto &row = out.emplace_back();
    row.key = f.key;
    row.type = schema::types.at(static_cast<unsigned>(f.type));
    row.presence = schema::presences.at(static_cast<unsigned>(f.presence));
    row.values = f.values;
    row.max_length = f.max_length;
    row.has_min = f.min_int64 || f.min_float64;
    row.has_max = f.max_int64 || f.max_float64;
    row.min_int64 = f.min_int64.value_or(0);
    row.max_int64 = f.max_int64.value_or(0);
    row.min_float64 = f.min_float64.value_or(0);
    row.max_float64 = f.max_float64.value_or(0);
  }
}
}  // namespace detail

inline std::optional<Description> FromRos(const wire::DeviceDescription &source) {
  Description d;
  d.interface_version = source.interface_version;
  d.device = {source.device.vendor, source.device.model, source.device.adapter_version};
  if (source.operations.size() > schema::maxFields) return {};
  for (const auto &row : source.operations) {
    auto &op = d.operations.emplace_back();
    op.name = row.name;
    auto stop = detail::Parse<Stop>(schema::stops, row.stop);
    if (!stop || !detail::FromRosFields(row.inputs, op.inputs) || !detail::FromRosFields(row.outputs, op.outputs))
      return {};
    op.stop = *stop;
    for (const auto &declaration : row.errors) {
      auto &error = op.errors.emplace_back();
      auto outcome = detail::Parse<Outcome>(schema::outcomes, declaration.outcome);
      if (!outcome || !detail::FromRosFields(declaration.details, error.details)) return {};
      error.outcome = *outcome;
      error.code = declaration.code;
      error.reasons = declaration.reasons;
      error.alarm = declaration.alarm;
    }
  }
  if (!CheckDescription(d)) return {};
  return d;
}
inline wire::DeviceDescription ToRos(const Description &d) {
  wire::DeviceDescription out;
  out.interface_version = d.interface_version;
  out.device.vendor = d.device.vendor;
  out.device.model = d.device.model;
  out.device.adapter_version = d.device.adapter_version;
  for (const auto &op : d.operations) {
    auto &row = out.operations.emplace_back();
    row.name = op.name;
    row.stop = schema::stops.at(static_cast<unsigned>(op.stop));
    detail::ToRosFields(op.inputs, row.inputs);
    detail::ToRosFields(op.outputs, row.outputs);
    for (const auto &error : op.errors) {
      auto &declaration = row.errors.emplace_back();
      declaration.code = error.code;
      declaration.reasons = error.reasons;
      declaration.outcome = schema::outcomes.at(static_cast<unsigned>(error.outcome));
      declaration.alarm = error.alarm;
      detail::ToRosFields(error.details, declaration.details);
    }
  }
  return out;
}
}  // namespace manyforge::data
