#pragma once

#include <manyforge_roboplan/roboplan_planner_backend.hpp>

namespace manyforge::roboplan_backend {

/// Test-only access to a backend's projection lock (OD-649). Never waits.
/// Not installed, and not linked into any product code path.
struct RoboPlanPlannerBackendTestAccess final {
  /// Whether the projection lock is free now: one non-blocking try_lock on a
  /// separate thread (never on a thread that may hold it), unlocked at once
  /// when taken, then joined.
  [[nodiscard]] static bool projection_lock_free(const RoboPlanPlannerBackend &backend);
};

}  // namespace manyforge::roboplan_backend
