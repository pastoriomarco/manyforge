#pragma once

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/projection_common.hpp>

#include <span>

namespace manyforge::core {

/// Optional non-real-time join to the sole externally owned scene authority.
///
/// A production adapter uses this boundary to latch qualified observation
/// policies immediately before a fresh planning snapshot is retained. The
/// returned revision is the minimum post-latch projection. The consumer retains
/// one snapshot at or beyond it in the same Scene lineage and binds all planning
/// inputs to that exact snapshot. Implementations must be bounded, replay-safe, and
/// fail closed when owner identity, freshness, or projection convergence is
/// uncertain.
class IPlanningSceneSynchronizer {
 public:
  virtual ~IPlanningSceneSynchronizer() = default;

  [[nodiscard]] virtual Result<ProjectionRevisionDTO>
  SynchronizeBeforePlanning(std::span<const SceneResourceId> between_nodes_resources = {}) = 0;
};

}  // namespace manyforge::core
