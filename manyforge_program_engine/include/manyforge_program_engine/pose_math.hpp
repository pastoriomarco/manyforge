#pragma once

// Pose arithmetic of the geometry nodes (manyforge_behavior/geometry.py and
// nodes/geometry.py): intrinsic-ZYX RPY degrees, Hamilton products, the
// offset of a stored pose, a distance and an axis-aligned bound. Pure; a
// refusal is its text (the node's typed failure names it).

#include "manyforge_program_engine/types.hpp"

#include <array>
#include <string>
#include <variant>

namespace manyforge::program_engine {

using Vector3 = std::array<double, 3>;
using Quaternion = std::array<double, 4>;  // x, y, z, w

/// A finite array of `N` numbers.
template <std::size_t N>
[[nodiscard]] std::variant<std::array<double, N>, std::string> FiniteVector(
    const CanonicalValue *value, const std::string &field);

[[nodiscard]] std::variant<Quaternion, std::string> NormalizeQuaternion(const Quaternion &q);
[[nodiscard]] std::variant<Quaternion, std::string> RpyDegToXyzw(const Vector3 &rpy_deg);
[[nodiscard]] Vector3 XyzwToRpyDeg(const Quaternion &unit);
/// The normalized product a ⊗ b of two unit quaternions.
[[nodiscard]] Quaternion QuaternionMultiply(const Quaternion &a, const Quaternion &b);
[[nodiscard]] Quaternion QuaternionConjugate(const Quaternion &unit);
[[nodiscard]] Vector3 RotateVector(const Quaternion &unit, const Vector3 &vector);

/// A stored pose's position and unit xyzw orientation (`xyzw` or `rpy_deg`).
struct PoseParts {
  Vector3 position{};
  Quaternion orientation{};
};
[[nodiscard]] std::variant<PoseParts, std::string> StoredPoseParts(const CanonicalValue &pose);

/// `offset_pose`: without `axes` the offset is along the pose's own axes
/// (p += R t, q = q ⊗ dq); with `axes` (the orientation, in the pose's
/// frame, of the axes the offset is measured along) p += A t and
/// q = (A dq A⁻¹) ⊗ q. The result keeps the frame and the orientation form.
[[nodiscard]] std::variant<CanonicalValue, std::string> OffsetPose(
    const CanonicalValue &pose, const CanonicalValue &offset, const Quaternion *axes);

/// Euclidean distance and the shortest angle between two stored poses.
struct PoseDistance {
  double translation_m{};
  double rotation_rad{};
};
[[nodiscard]] std::variant<PoseDistance, std::string> DistanceBetween(const CanonicalValue &a,
                                                                      const CanonicalValue &b);

/// `position_within_bounds`.
[[nodiscard]] std::variant<bool, std::string> WithinBounds(const CanonicalValue *position,
                                                           const CanonicalValue *low,
                                                           const CanonicalValue *high,
                                                           bool inclusive);

}  // namespace manyforge::program_engine
