#pragma once

#include <manyforge_core/execution_snapshot_publisher.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/execution_status.hpp>

#include <cstdint>
#include <mutex>
#include <optional>

namespace manyforge::core {

/// Thread-safe working-phase machine of one participant execution.
///
/// Phases: Idle -> Planning <-> Validating -> Executing. An execution ends by
/// recording exactly one participant fact (settle); it then keeps its last
/// phase until retirement returns it to Idle. The machine never holds an
/// operation outcome: the addressed Kernel derives outcomes from the facts.
///
/// It also holds the participant's published execution snapshot, under the
/// same lock: an execution's end (its fact and error), its final progress,
/// where it ended and its final snapshot become visible in one step, and no
/// working snapshot replaces the final one until retirement (OD-444).
class ExecutionStateMachine {
 public:
  using PublishedIdentity = ExecutionSnapshotPublisher::PublishedIdentity;

  /// One read of the status and, when `snapshot_wanted(status)` holds,
  /// the published snapshot, under one lock.
  struct Observation {
    ExecutionStatus status;
    std::optional<ExecutionSnapshot> snapshot;
  };

  explicit ExecutionStateMachine(IClock& clock);

  /// Working-phase transition. Rejected for a non-working target state, an
  /// invalid edge, or once the current execution has settled.
  [[nodiscard]] Result<void> try_transition(ExecutionState phase);

  /// Record how the current execution ended, with its final progress, where
  /// it ended (D27) and its final snapshot, in one step. Accepted once per
  /// execution and only from a working phase; a later fact is rejected, the
  /// first kept, and nothing of the later one is published.
  [[nodiscard]] Result<PublishedIdentity> settle(
      ParticipantExecutionFact fact, ExecutionSnapshot final_snapshot = {},
      std::int64_t fallback_timestamp_ns = 0, std::optional<double> final_progress = std::nullopt,
      std::optional<ParticipantFinalStateDTO> final_state = std::nullopt);

  /// Publish a snapshot, and set the progress when given. Refused (nullopt)
  /// while the current execution has a fact: its final snapshot stays the
  /// last one until retirement.
  std::optional<PublishedIdentity> publish(ExecutionSnapshot snapshot,
                                           std::int64_t fallback_timestamp_ns,
                                           std::optional<double> progress = std::nullopt);

  /// The last published snapshot (a copy).
  ExecutionSnapshot latest_snapshot() const;

  /// The status, and the published snapshot unless the execution is
  /// executing without a fact (then readers read the live backend).
  Observation observe() const;

  /// Retire the current execution: Idle, no fact, no progress or error.
  void retire();

  ExecutionStatus status() const;
  bool settled() const;

  void set_progress(double progress);
  void set_execution_id(uint64_t execution_id);

 private:
  IClock& clock_;
  mutable std::mutex mutex_;
  ExecutionStatus status_;
  ExecutionSnapshotPublisher snapshots_;
};

}  // namespace manyforge::core
