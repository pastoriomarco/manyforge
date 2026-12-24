#pragma once

#include <functional>
#include <limits>
#include <manyforge_core/generation_wake.hpp>
#include <manyforge_core/types/action_span.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::core {

/// Observer-safe snapshot of backend-owned execution state.
struct ExecutionSnapshot {
  int64_t timestamp_ns = 0;
  uint64_t sequence_number = 0;
  uint64_t execution_id = 0;
  std::string move_id;
  ExecutionState state = ExecutionState::kIdle;
  double progress = 0.0;
  std::vector<double> joint_positions_rad;
  /// Measured joint velocities (rad/s) when the backend has controller
  /// feedback available. Empty means unknown/not-available; consumers MUST
  /// treat empty as "no measured settle evidence" rather than at-rest.
  std::vector<double> joint_velocities_rad_s;
  std::string state_source;
  int64_t source_timestamp_ns = 0;
  int64_t source_age_ns = 0;
  std::optional<ErrorDTO> error;
  std::optional<ActionSpanDTO> action_span;
  /// The id of the move's contact or release rule when it has exactly one.
  std::string collision_rule_id;
};

/// Execution handle for tracking trajectory execution
/// Provides phase-event feedback; exact delivery mechanism is implementation-defined.
/// `ExecutionHandle::wait_for_completion`'s timeout for a wait with no time
/// limit: it ends at the execution's end, a report or the backend's wake.
inline constexpr int64_t kWaitWithoutLimit = std::numeric_limits<int64_t>::max();

/// One `ExecutionHandle::wait_for_completion` call: at most `timeout_ns`
/// (`kWaitWithoutLimit`: no limit). A caller that checks its own conditions
/// before waiting passes `seen`, the `IExecutionBackend::ReadWakeGeneration`
/// it read before those checks, and its `stop`: a wake or stop after that
/// read ends the wait. Without `seen` the handle reads the generation itself.
struct ExecutionWait {
  // NOLINTNEXTLINE(google-explicit-constructor): a plain timeout is a wait.
  ExecutionWait(const int64_t timeout) noexcept : timeout_ns(timeout) {}
  ExecutionWait(const int64_t timeout, const WakeGeneration seen_generation,
                std::stop_token stop_token) noexcept
      : timeout_ns(timeout), seen(seen_generation), stop(std::move(stop_token)) {}
  int64_t timeout_ns;
  std::optional<WakeGeneration> seen;
  std::stop_token stop;
};

struct ExecutionHandle {
  ExecutionHandle() = default;
  ExecutionHandle(std::function<bool(const ExecutionWait&)> wait,
                  std::function<ExecutionSnapshot()> snapshot,
                  std::uint64_t generation = 0,
                  std::optional<ControllerGoalId> goal_id = std::nullopt,
                  std::optional<ContentDigest> contract_digest = std::nullopt)
      : wait_for_completion(std::move(wait)),
        get_snapshot(std::move(snapshot)),
        execution_generation(generation),
        controller_goal_id(std::move(goal_id)),
        prepared_contract_digest(std::move(contract_digest)) {}

  /// Returns whether the execution ended; waits as `ExecutionWait` says and
  /// returns earlier at the controller's next report,
  /// `IExecutionBackend::WakeWaiters` or the wait's stop.
  std::function<bool(const ExecutionWait&)> wait_for_completion;
  std::function<ExecutionSnapshot()> get_snapshot;
  /// Backend generation opened by this exact dispatch. Zero means the backend
  /// cannot support generation-fenced runtime lookahead and admission must
  /// fail closed when lookahead is enabled.
  std::uint64_t execution_generation = 0;
  /// Exact Kernel goal/prepared membership for the direct dispatch path.
  /// All three fields are jointly present there and jointly absent on the
  /// historical trajectory-only path while that path is being removed.
  std::optional<ControllerGoalId> controller_goal_id;
  std::optional<ContentDigest> prepared_contract_digest;
};

/// Stop result
struct StopResultDTO {
  bool accepted = false;
  // Present when the stop command failed or completed through a degraded
  // fallback path that the operator/audit trail must see.
  std::optional<ErrorDTO> error;

  /// True when Stop was refused solely because no execution was left to stop
  /// (it had already ended or been replaced, OD-545). Any other refusal leaves
  /// the execution's end unknown.
  [[nodiscard]] bool not_in_flight() const noexcept {
    return error.has_value() && error->code == kErrorExecutionNotInFlight;
  }
};

struct KernelRecoveryAssessmentDTO;

/// Reset result
struct ResetResultDTO {
  bool accepted = false;
  std::optional<ErrorDTO> error;
  /// The ended execution after cleanup, before the participant returns to Idle.
  std::shared_ptr<const KernelRecoveryAssessmentDTO> retirement_recovery{};
};

/// Successful terminal acknowledgement result.
///
/// This is intentionally narrower than Reset: it is valid only for the exact
/// Completed execution_id observed by the runtime, and must not clear Failed or
/// Stopped terminal states.
struct AcknowledgeCompletedResultDTO {
  bool accepted = false;
  std::optional<ErrorDTO> error;
};

}  // namespace manyforge::core
