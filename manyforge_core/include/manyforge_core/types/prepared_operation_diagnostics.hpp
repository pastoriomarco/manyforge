#pragma once

#include <manyforge_core/types/prepared_operation_participant.hpp>

#include <string>
#include <vector>

namespace manyforge::core {

/// The resolved goal exactly as planned: the motion is expressed in `base_frame`.
/// The operation journal writes that frame as its `{type, id}` reference, a
/// component frame or the cell frame (OD-597 D6); a goal in a passive model
/// frame is not journaled.
struct PreparedGoalBaseFrameDTO final {
  ResolvedFrameDTO base_frame;
  ResolvedMotionSpecDTO motion;

  friend bool operator==(const PreparedGoalBaseFrameDTO&,
                         const PreparedGoalBaseFrameDTO&) = default;
};

/// Bounded cold-path evidence for one exact prepared motion participant.
///
/// This deliberately retains only the measurements and speed facts needed
/// to explain the accepted trajectory.  The trajectory itself remains in the
/// immutable prepared participant and is not duplicated in the operation
/// journal.
struct PreparedMotionDiagnosticsDTO final {
  OperationParticipantId participant_id;
  ContentDigest prepared_contract_digest;
  MoveId move_id;
  std::vector<std::string> joint_names;
  TrajectoryValidationMetricsDTO trajectory_metrics;
  std::optional<double> requested_tcp_linear_speed_mps;
  double deployment_maximum_tcp_linear_speed_mps{};
  double admitted_tcp_linear_speed_mps{};
  /// Frame role held under the admitted speed: the active TCP's role (empty
  /// for a cell frame).
  std::vector<std::string> speed_check_frame_role_ids{};
  /// Resolved goal in its base frame, planner start state and the Kernel's
  /// zero-based planning attempt ordinal (OD-559 (4)); present whenever the
  /// Kernel built the row.
  std::optional<PreparedGoalBaseFrameDTO> goal_base_frame{};
  std::optional<ControlledStateDTO> planner_start_state{};
  std::optional<std::uint32_t> planning_attempt_index{};
  /// Why the first path was rejected and planned again; absent when it was
  /// not. `planning_attempt_index` counts the attempts.
  std::optional<ErrorDTO> replan_error{};

  friend bool operator==(const PreparedMotionDiagnosticsDTO&,
                         const PreparedMotionDiagnosticsDTO&) = default;
};

}  // namespace manyforge::core
