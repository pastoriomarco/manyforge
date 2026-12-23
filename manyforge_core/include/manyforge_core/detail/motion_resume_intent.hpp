#pragma once

#include <algorithm>
#include <cmath>
#include <manyforge_core/types/motion_spec.hpp>
#include <manyforge_core/types/trajectory_dto.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <optional>
#include <vector>

namespace manyforge::core::detail {

// Semantic continuation only: no old start state, scene lease or dispatch
// authority. The caller retains the exact owner/attempt/trajectory provenance.
struct MotionResumeIntent {
  ResolvedMotionSpecDTO motion;
  std::size_t next_cartesian_waypoint{};
};

// A resumed motion is always planned again from where the robot is. The progress
// on the original path only tells which points of a Cartesian path it already
// passed; without it every point is still ahead. It is never a reason to refuse.
inline MotionResumeIntent capture_motion_resume_intent(
    const ResolvedMotionSpecDTO& motion, const TrajectoryDTO& trajectory,
    std::optional<double> original_cursor_s) {
  const auto* path = std::get_if<CartesianPathDTO>(&motion);
  if (!path) return {motion, 0U};
  const auto& milestones = trajectory.cartesian_waypoint_times_s;
  if (path->waypoints.size() < 3U || !original_cursor_s || !std::isfinite(*original_cursor_s) ||
      milestones.size() != path->waypoints.size() ||
      !std::is_sorted(milestones.begin(), milestones.end()))
    return {motion, 1U};
  // Consume reached intermediate visits, but an interrupted node retains its
  // final target until normal execution reports success. Repositioning after
  // Stop therefore plans back to that target, not to consumed intermediate ones.
  const auto next = std::upper_bound(milestones.begin() + 1, milestones.end(), *original_cursor_s);
  return {motion,
          std::min(static_cast<std::size_t>(next - milestones.begin()), path->waypoints.size() - 1U)};
}

// A successor path's waypoint times on the path joined from its predecessor:
// from the rejoin on, the joined path is the successor shifted in time. The
// blend rounds off a waypoint that lies before the rejoin: it counts as passed
// at the rejoin. Empty for a single target, which needs no progress. The first
// entry is the joined path's start, as for every path.
inline std::vector<double> joined_waypoint_times(const TrajectoryDTO& successor,
                                                 const TrajectoryDTO& joined, double rejoin_s) {
  auto times = successor.cartesian_waypoint_times_s;
  const double end = joined.waypoints.back().time_from_start_s;
  const double shift = end - successor.waypoints.back().time_from_start_s;
  if (times.size() < 3U) return {};
  for (auto& time : times) time = std::clamp(time + shift, rejoin_s, end);
  times.front() = 0.0;
  times.back() = end;
  return times;
}

// The targets are poses of the TCP in the base frame: the new attempt's TCP goes
// to the same ones. `current_tcp` is that TCP's pose now.
inline ResolvedMotionSpecDTO resume_motion_from_current_tcp(const MotionResumeIntent& intent,
                                                            const Pose3DTO& current_tcp) {
  auto motion = intent.motion;
  if (auto* path = std::get_if<CartesianPathDTO>(&motion)) {
    if (intent.next_cartesian_waypoint == 0U ||
        intent.next_cartesian_waypoint >= path->waypoints.size())
      throw ProblemError("next_cartesian_waypoint", ProblemKind::out_of_range);
    path->waypoints.erase(path->waypoints.begin(),
                          path->waypoints.begin() + intent.next_cartesian_waypoint);
    path->waypoints.insert(path->waypoints.begin(), current_tcp);
    // The current TCP is the new start; later corners keep their radii.
    if (!path->blend_radii_m.empty()) {
      path->blend_radii_m.erase(path->blend_radii_m.begin(),
                                path->blend_radii_m.begin() + intent.next_cartesian_waypoint);
      path->blend_radii_m.insert(path->blend_radii_m.begin(), 0.0);
    }
  }
  return motion;
}

}  // namespace manyforge::core::detail
