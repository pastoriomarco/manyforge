#pragma once

// Pose arithmetic of the geometry nodes (manyforge_behavior/geometry.py and
// nodes/geometry.py): intrinsic-ZYX RPY degrees, Hamilton products, the
// offset of a stored pose, a distance and an axis-aligned bound. Pure; a
// refusal is its text (the node's typed failure names it).

#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/node_parameters_native.generated.hpp>

#include <array>
#include <optional>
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
/// The same of an authored pose (OD-493: typed; the reader admits exactly
/// one of `xyzw` and `rpy_deg`, so only non-finite numbers are left).
[[nodiscard]] std::variant<PoseParts, std::string> StoredPoseParts(const link::params::InlineVector<double, 3> &position,
                                                                   const link::params::PoseOrientation &orientation);
[[nodiscard]] std::variant<PoseParts, std::string> StoredPoseParts(const link::params::StoredPose &pose);

/// `offset_pose`: without `axes` the offset is along the pose's own axes
/// (p += R t, q = q ⊗ dq); with `axes` (the orientation, in the pose's
/// frame, of the axes the offset is measured along) p += A t and
/// q = (A dq A⁻¹) ⊗ q. The result keeps the frame and the orientation form.
[[nodiscard]] std::variant<CanonicalValue, std::string> OffsetPose(
    const CanonicalValue &pose, const CanonicalValue &offset, const Quaternion *axes);
/// The same of an authored pose and offset (OD-493: typed; an absent offset
/// is refused as a non-object one was): the moved pose keeps the frame and
/// the orientation form (no -0.0, as the Program value it becomes).
[[nodiscard]] std::variant<link::params::StoredPose, std::string> OffsetPose(
    const link::params::StoredPose &pose, const std::optional<link::params::PoseOffset> &offset,
    const Quaternion *axes);

/// Euclidean distance and the shortest angle between two stored poses.
struct PoseDistance {
  double translation_m{};
  double rotation_rad{};
};
[[nodiscard]] std::variant<PoseDistance, std::string> DistanceBetween(const CanonicalValue &a,
                                                                      const CanonicalValue &b);
/// The same of two parsed poses.
[[nodiscard]] std::variant<PoseDistance, std::string> DistanceBetween(const PoseParts &a, const PoseParts &b);

/// `position_within_bounds`.
[[nodiscard]] std::variant<bool, std::string> WithinBounds(const CanonicalValue *position,
                                                           const CanonicalValue *low,
                                                           const CanonicalValue *high,
                                                           bool inclusive);
/// The same of an authored position and bounds (an absent bound reads as an
/// absent value).
[[nodiscard]] std::variant<bool, std::string> WithinBounds(
    const link::params::InlineVector<double, 3> &position,
    const std::optional<link::params::InlineVector<double, 3>> &low,
    const std::optional<link::params::InlineVector<double, 3>> &high, bool inclusive);

}  // namespace manyforge::program_engine
