#include "manyforge_program_engine/pose_math.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace manyforge::program_engine {
namespace {

[[nodiscard]] CanonicalValue Numbers(const double *values, const std::size_t count) {
  CanonicalValue::Array array;
  for (std::size_t i = 0U; i < count; ++i)
    array.emplace_back(values[i] == 0.0 ? 0.0 : values[i]);  // never -0.0
  return CanonicalValue(std::move(array));
}

}  // namespace

template <std::size_t N>
std::variant<std::array<double, N>, std::string> FiniteVector(const CanonicalValue *value,
                                                              const std::string &field) {
  if (value == nullptr || !value->is_array() || value->as_array().size() != N)
    return field + " must contain exactly " + std::to_string(N) + " values";
  std::array<double, N> result{};
  for (std::size_t i = 0U; i < N; ++i) {
    const auto &item = value->as_array()[i];
    if (!item.is_number() || !std::isfinite(item.as_number()))
      return field + " must contain only finite numbers";
    result[i] = item.as_number();
  }
  return result;
}

template std::variant<std::array<double, 3>, std::string> FiniteVector<3>(const CanonicalValue *,
                                                                         const std::string &);
template std::variant<std::array<double, 4>, std::string> FiniteVector<4>(const CanonicalValue *,
                                                                         const std::string &);

std::variant<Quaternion, std::string> NormalizeQuaternion(const Quaternion &q) {
  double scale = 0.0;
  for (const double c : q) {
    if (!std::isfinite(c))
      return std::string("quaternion must contain only finite numbers");
    scale = std::max(scale, std::fabs(c));
  }
  if (scale == 0.0)
    return std::string("quaternion must be non-zero");
  Quaternion scaled{};
  double norm = 0.0;
  for (std::size_t i = 0U; i < 4U; ++i) {
    scaled[i] = q[i] / scale;
    norm += scaled[i] * scaled[i];
  }
  norm = std::sqrt(norm);
  for (double &c : scaled)
    c /= norm;
  return scaled;
}

std::variant<Quaternion, std::string> RpyDegToXyzw(const Vector3 &rpy_deg) {
  const double r = rpy_deg[0] * std::numbers::pi / 180.0;
  const double p = rpy_deg[1] * std::numbers::pi / 180.0;
  const double y = rpy_deg[2] * std::numbers::pi / 180.0;
  const double cr = std::cos(r / 2), sr = std::sin(r / 2);
  const double cp = std::cos(p / 2), sp = std::sin(p / 2);
  const double cy = std::cos(y / 2), sy = std::sin(y / 2);
  return NormalizeQuaternion({sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy,
                              cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy});
}

Vector3 XyzwToRpyDeg(const Quaternion &unit) {
  const auto [x, y, z, w] = unit;
  const double roll = std::atan2(2.0 * (w * x + y * z), 1.0 - 2.0 * (x * x + y * y));
  const double sinp = 2.0 * (w * y - z * x);
  const double pitch =
      std::fabs(sinp) >= 1.0 ? std::copysign(std::numbers::pi / 2.0, sinp) : std::asin(sinp);
  const double yaw = std::atan2(2.0 * (w * z + x * y), 1.0 - 2.0 * (y * y + z * z));
  constexpr double kDeg = 180.0 / std::numbers::pi;
  return {roll * kDeg, pitch * kDeg, yaw * kDeg};
}

Quaternion QuaternionMultiply(const Quaternion &a, const Quaternion &b) {
  const auto [ax, ay, az, aw] = a;
  const auto [bx, by, bz, bw] = b;
  const Quaternion product{aw * bx + ax * bw + ay * bz - az * by,
                           aw * by - ax * bz + ay * bw + az * bx,
                           aw * bz + ax * by - ay * bx + az * bw,
                           aw * bw - ax * bx - ay * by - az * bz};
  const auto normalized = NormalizeQuaternion(product);
  // A product of unit quaternions is a unit quaternion: never zero.
  return std::holds_alternative<Quaternion>(normalized) ? std::get<Quaternion>(normalized)
                                                         : product;
}

Quaternion QuaternionConjugate(const Quaternion &unit) {
  return {-unit[0], -unit[1], -unit[2], unit[3]};
}

Vector3 RotateVector(const Quaternion &unit, const Vector3 &v) {
  const auto [x, y, z, w] = unit;
  const double tx = 2.0 * (y * v[2] - z * v[1]);
  const double ty = 2.0 * (z * v[0] - x * v[2]);
  const double tz = 2.0 * (x * v[1] - y * v[0]);
  return {v[0] + w * tx + (y * tz - z * ty), v[1] + w * ty + (z * tx - x * tz),
          v[2] + w * tz + (x * ty - y * tx)};
}

std::variant<PoseParts, std::string> StoredPoseParts(const CanonicalValue &pose) {
  if (!pose.is_object())
    return std::string("stored pose is not a mapping");
  auto position = FiniteVector<3>(pose.find_object_member("position_m"), "pose position_m");
  if (auto *error = std::get_if<std::string>(&position))
    return *error;
  const CanonicalValue *orientation = pose.find_object_member("orientation");
  if (orientation == nullptr || !orientation->is_object())
    return std::string("stored pose has no xyzw or rpy_deg orientation");
  std::variant<Quaternion, std::string> unit = std::string();
  if (const CanonicalValue *xyzw = orientation->find_object_member("xyzw")) {
    auto values = FiniteVector<4>(xyzw, "orientation xyzw");
    if (auto *error = std::get_if<std::string>(&values))
      return *error;
    unit = NormalizeQuaternion(std::get<Quaternion>(values));
  } else if (const CanonicalValue *rpy = orientation->find_object_member("rpy_deg")) {
    auto values = FiniteVector<3>(rpy, "rpy_deg");
    if (auto *error = std::get_if<std::string>(&values))
      return *error;
    unit = RpyDegToXyzw(std::get<Vector3>(values));
  } else {
    return std::string("stored pose has no xyzw or rpy_deg orientation");
  }
  if (auto *error = std::get_if<std::string>(&unit))
    return *error;
  return PoseParts{std::get<Vector3>(position), std::get<Quaternion>(unit)};
}

namespace {

/// FiniteVector's checks and texts, of an authored list.
template <std::size_t N, std::size_t Capacity>
[[nodiscard]] std::variant<std::array<double, N>, std::string> FiniteVector(
    const link::params::InlineVector<double, Capacity> &value, const std::string &field) {
  if (value.size() != N)
    return field + " must contain exactly " + std::to_string(N) + " values";
  std::array<double, N> result{};
  for (std::size_t i = 0U; i < N; ++i) {
    if (!std::isfinite(value[i]))
      return field + " must contain only finite numbers";
    result[i] = value[i];
  }
  return result;
}

}  // namespace

std::variant<PoseParts, std::string> StoredPoseParts(const link::params::InlineVector<double, 3> &position,
                                                   const link::params::PoseOrientation &orientation) {
  auto p = FiniteVector<3>(position, "pose position_m");
  if (auto *error = std::get_if<std::string>(&p))
    return *error;
  std::variant<Quaternion, std::string> unit = std::string();
  if (orientation.xyzw.has_value()) {
    auto values = FiniteVector<4>(*orientation.xyzw, "orientation xyzw");
    if (auto *error = std::get_if<std::string>(&values))
      return *error;
    unit = NormalizeQuaternion(std::get<Quaternion>(values));
  } else if (orientation.rpy_deg.has_value()) {
    auto values = FiniteVector<3>(*orientation.rpy_deg, "rpy_deg");
    if (auto *error = std::get_if<std::string>(&values))
      return *error;
    unit = RpyDegToXyzw(std::get<Vector3>(values));
  } else {
    return std::string("stored pose has no xyzw or rpy_deg orientation");
  }
  if (auto *error = std::get_if<std::string>(&unit))
    return *error;
  return PoseParts{std::get<Vector3>(p), std::get<Quaternion>(unit)};
}

std::variant<PoseParts, std::string> StoredPoseParts(const link::params::StoredPose &pose) {
  return StoredPoseParts(pose.position_m, pose.orientation);
}

namespace {

/// `offset_pose`'s arithmetic on a parsed pose: the moved position and the
/// rotated orientation (unit xyzw).
[[nodiscard]] std::variant<PoseParts, std::string> Offset(const PoseParts &pose, const Vector3 &translation,
                                                          const Vector3 &rpy_deg, const Quaternion *axes) {
  const auto &[position, current] = pose;
  auto delta = RpyDegToXyzw(rpy_deg);
  if (auto *error = std::get_if<std::string>(&delta))
    return *error;
  Vector3 moved{};
  Quaternion rotated{};
  if (axes == nullptr) {
    moved = RotateVector(current, translation);
    rotated = QuaternionMultiply(current, std::get<Quaternion>(delta));
  } else {
    auto unit = NormalizeQuaternion(*axes);
    if (auto *error = std::get_if<std::string>(&unit))
      return *error;
    const Quaternion &a = std::get<Quaternion>(unit);
    moved = RotateVector(a, translation);
    rotated = QuaternionMultiply(
        QuaternionMultiply(QuaternionMultiply(a, std::get<Quaternion>(delta)), QuaternionConjugate(a)), current);
  }
  PoseParts result{{}, rotated};
  for (std::size_t i = 0U; i < 3U; ++i) {
    result.position[i] = position[i] + moved[i];
    if (!std::isfinite(result.position[i]))
      return std::string("offset pose exceeds finite numeric range");
  }
  return result;
}

/// `position_within_bounds` on checked vectors.
[[nodiscard]] std::variant<bool, std::string> Inside(const Vector3 &value, const Vector3 &lower, const Vector3 &upper,
                                                     const bool inclusive) {
  for (std::size_t i = 0U; i < 3U; ++i)
    if (lower[i] > upper[i])
      return std::string("min_position_m exceeds max_position_m");
  for (std::size_t i = 0U; i < 3U; ++i) {
    const bool inside = inclusive ? (lower[i] <= value[i] && value[i] <= upper[i])
                                  : (lower[i] < value[i] && value[i] < upper[i]);
    if (!inside)
      return false;
  }
  return true;
}

/// An absent authored list reads as FiniteVector's absent value.
template <std::size_t N>
[[nodiscard]] std::variant<std::array<double, N>, std::string> FiniteVector(
    const std::optional<link::params::InlineVector<double, N>> &value, const std::string &field) {
  if (!value.has_value())
    return field + " must contain exactly " + std::to_string(N) + " values";
  return FiniteVector<N>(*value, field);
}

/// A number as a stored pose writes it: never -0.0.
[[nodiscard]] double Written(const double value) { return value == 0.0 ? 0.0 : value; }

}  // namespace

std::variant<CanonicalValue, std::string> OffsetPose(const CanonicalValue &pose,
                                                     const CanonicalValue &offset,
                                                     const Quaternion *axes) {
  auto parts = StoredPoseParts(pose);
  if (auto *error = std::get_if<std::string>(&parts))
    return *error;
  if (!offset.is_object())
    return std::string("offset must be an object");
  auto translation =
      FiniteVector<3>(offset.find_object_member("position_m"), "offset position_m");
  if (auto *error = std::get_if<std::string>(&translation))
    return *error;
  auto rpy = FiniteVector<3>(offset.find_object_member("rpy_deg"), "rpy_deg");
  if (auto *error = std::get_if<std::string>(&rpy))
    return *error;
  auto offset_parts =
      Offset(std::get<PoseParts>(parts), std::get<Vector3>(translation), std::get<Vector3>(rpy), axes);
  if (auto *error = std::get_if<std::string>(&offset_parts))
    return *error;
  const auto &[result, rotated] = std::get<PoseParts>(offset_parts);
  const CanonicalValue *orientation = pose.find_object_member("orientation");
  const bool xyzw = orientation->find_object_member("xyzw") != nullptr;
  CanonicalValue rotation;
  if (xyzw) {
    rotation = Numbers(rotated.data(), 4U);
  } else {
    const Vector3 rpy_out = XyzwToRpyDeg(rotated);
    rotation = Numbers(rpy_out.data(), 3U);
  }
  const CanonicalValue *frame = pose.find_object_member("frame_ref");
  return CanonicalValue(CanonicalValue::Object{
      {"frame_ref", frame != nullptr ? *frame : CanonicalValue()},
      {"position_m", Numbers(result.data(), 3U)},
      {"orientation",
       CanonicalValue(CanonicalValue::Object{{xyzw ? "xyzw" : "rpy_deg", std::move(rotation)}})}});
}

std::variant<link::params::StoredPose, std::string> OffsetPose(const link::params::StoredPose &pose,
                                                               const std::optional<link::params::PoseOffset> &offset,
                                                               const Quaternion *axes) {
  auto parts = StoredPoseParts(pose);
  if (auto *error = std::get_if<std::string>(&parts))
    return *error;
  if (!offset.has_value())
    return std::string("offset must be an object");
  auto translation = FiniteVector<3>(offset->position_m, "offset position_m");
  if (auto *error = std::get_if<std::string>(&translation))
    return *error;
  auto rpy = FiniteVector<3>(offset->rpy_deg, "rpy_deg");
  if (auto *error = std::get_if<std::string>(&rpy))
    return *error;
  auto offset_parts =
      Offset(std::get<PoseParts>(parts), std::get<Vector3>(translation), std::get<Vector3>(rpy), axes);
  if (auto *error = std::get_if<std::string>(&offset_parts))
    return *error;
  const auto &[result, rotated] = std::get<PoseParts>(offset_parts);
  link::params::StoredPose moved;
  moved.frame_ref = pose.frame_ref;
  moved.position_m = {Written(result[0]), Written(result[1]), Written(result[2])};
  if (pose.orientation.xyzw.has_value()) {
    moved.orientation.xyzw =
        link::params::InlineVector<double, 4>{Written(rotated[0]), Written(rotated[1]), Written(rotated[2]),
                                              Written(rotated[3])};
  } else {
    const Vector3 rpy_out = XyzwToRpyDeg(rotated);
    moved.orientation.rpy_deg =
        link::params::InlineVector<double, 3>{Written(rpy_out[0]), Written(rpy_out[1]), Written(rpy_out[2])};
  }
  return moved;
}

std::variant<PoseDistance, std::string> DistanceBetween(const CanonicalValue &a,
                                                        const CanonicalValue &b) {
  auto first = StoredPoseParts(a);
  if (auto *error = std::get_if<std::string>(&first))
    return *error;
  auto second = StoredPoseParts(b);
  if (auto *error = std::get_if<std::string>(&second))
    return *error;
  return DistanceBetween(std::get<PoseParts>(first), std::get<PoseParts>(second));
}

std::variant<PoseDistance, std::string> DistanceBetween(const PoseParts &p, const PoseParts &q) {
  const double distance = std::hypot(p.position[0] - q.position[0],
                                     p.position[1] - q.position[1],
                                     p.position[2] - q.position[2]);
  if (!std::isfinite(distance))
    return std::string("translation distance exceeds finite numeric range");
  double dot = 0.0;
  for (std::size_t i = 0U; i < 4U; ++i)
    dot += p.orientation[i] * q.orientation[i];
  return PoseDistance{distance, 2.0 * std::acos(std::clamp(std::fabs(dot), -1.0, 1.0))};
}

std::variant<bool, std::string> WithinBounds(const CanonicalValue *position,
                                             const CanonicalValue *low,
                                             const CanonicalValue *high, const bool inclusive) {
  auto v = FiniteVector<3>(position, "position_m");
  if (auto *error = std::get_if<std::string>(&v))
    return *error;
  auto l = FiniteVector<3>(low, "min_position_m");
  if (auto *error = std::get_if<std::string>(&l))
    return *error;
  auto h = FiniteVector<3>(high, "max_position_m");
  if (auto *error = std::get_if<std::string>(&h))
    return *error;
  return Inside(std::get<Vector3>(v), std::get<Vector3>(l), std::get<Vector3>(h), inclusive);
}

std::variant<bool, std::string> WithinBounds(const link::params::InlineVector<double, 3> &position,
                                             const std::optional<link::params::InlineVector<double, 3>> &low,
                                             const std::optional<link::params::InlineVector<double, 3>> &high,
                                             const bool inclusive) {
  auto v = FiniteVector<3>(position, "position_m");
  if (auto *error = std::get_if<std::string>(&v))
    return *error;
  auto l = FiniteVector<3>(low, "min_position_m");
  if (auto *error = std::get_if<std::string>(&l))
    return *error;
  auto h = FiniteVector<3>(high, "max_position_m");
  if (auto *error = std::get_if<std::string>(&h))
    return *error;
  return Inside(std::get<Vector3>(v), std::get<Vector3>(l), std::get<Vector3>(h), inclusive);
}

}  // namespace manyforge::program_engine
