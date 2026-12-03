#pragma once

#include <manyforge_core/types/execution_result.hpp>

#include <cstdint>

namespace manyforge::core {

/// Observer-facing execution snapshot storage and sequence assignment.
///
/// Not synchronized: its owner's lock guards it. The participant's state
/// machine owns it, so a snapshot and the execution's fact, progress and
/// final state change in one step under one lock (OD-444). ExecutionKernel
/// remains responsible for lifecycle policy, correlation stamping, and live
/// backend reads.
class ExecutionSnapshotPublisher {
 public:
  /// Compact identity of a published snapshot, for callers that need the
  /// assigned sequence without copying the full snapshot back out.
  struct PublishedIdentity {
    std::uint64_t sequence_number = 0;
    std::int64_t timestamp_ns = 0;
    std::uint64_t execution_id = 0;
    ExecutionState state{};
  };

  PublishedIdentity publish(ExecutionSnapshot snapshot,
                            std::int64_t fallback_timestamp_ns);

  const ExecutionSnapshot& latest() const noexcept { return published_snapshot_; }

 private:
  ExecutionSnapshot published_snapshot_;
  std::uint64_t next_sequence_number_ = 1;
};

}  // namespace manyforge::core
