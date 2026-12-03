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

std::variant<CanonicalValue, std::string> OffsetPose(const CanonicalValue &pose,
                                                     const CanonicalValue &offset,
                                                     const Quaternion *axes) {
  auto parts = StoredPoseParts(pose);
  if (auto *error = std::get_if<std::string>(&parts))
    return *error;
  const auto &[position, current] = std::get<PoseParts>(parts);
  if (!offset.is_object())
    return std::string("offset must be an object");
  auto translation =
      FiniteVector<3>(offset.find_object_member("position_m"), "offset position_m");
  if (auto *error = std::get_if<std::string>(&translation))
    return *error;
  auto rpy = FiniteVector<3>(offset.find_object_member("rpy_deg"), "rpy_deg");
  if (auto *error = std::get_if<std::string>(&rpy))
    return *error;
  auto delta = RpyDegToXyzw(std::get<Vector3>(rpy));
  if (auto *error = std::get_if<std::string>(&delta))
    return *error;
  Vector3 moved{};
  Quaternion rotated{};
  if (axes == nullptr) {
    moved = RotateVector(current, std::get<Vector3>(translation));
    rotated = QuaternionMultiply(current, std::get<Quaternion>(delta));
  } else {
    auto unit = NormalizeQuaternion(*axes);
    if (auto *error = std::get_if<std::string>(&unit))
      return *error;
    const Quaternion &a = std::get<Quaternion>(unit);
    moved = RotateVector(a, std::get<Vector3>(translation));
    rotated = QuaternionMultiply(
        QuaternionMultiply(QuaternionMultiply(a, std::get<Quaternion>(delta)),
                           QuaternionConjugate(a)),
        current);
  }
  Vector3 result{};
  for (std::size_t i = 0U; i < 3U; ++i) {
    result[i] = position[i] + moved[i];
    if (!std::isfinite(result[i]))
      return std::string("offset pose exceeds finite numeric range");
  }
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

std::variant<PoseDistance, std::string> DistanceBetween(const CanonicalValue &a,
                                                        const CanonicalValue &b) {
  auto first = StoredPoseParts(a);
  if (auto *error = std::get_if<std::string>(&first))
    return *error;
  auto second = StoredPoseParts(b);
  if (auto *error = std::get_if<std::string>(&second))
    return *error;
  const auto &p = std::get<PoseParts>(first);
  const auto &q = std::get<PoseParts>(second);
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
  const auto &value = std::get<Vector3>(v);
  const auto &lower = std::get<Vector3>(l);
  const auto &upper = std::get<Vector3>(h);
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

}  // namespace manyforge::program_engine
