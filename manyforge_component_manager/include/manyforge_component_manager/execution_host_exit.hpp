#pragma once

#include <manyforge_core/types/typed_error.hpp>

#include <optional>

namespace manyforge::component_manager {

/// Managed host could not safely complete owner or scheduler teardown.
inline constexpr int kExecutionHostShutdownIncompleteExitStatus = 86;

/// Catalog reason for a managed child exit: the specific reason when its
/// teardown was incomplete, the generic one for ordinary exits, signals and
/// unknown statuses (a reason of `kernel_owner_unavailable`).
[[nodiscard]] inline constexpr manyforge::core::ErrorReason
execution_host_child_exit_reason(std::optional<int> exit_status) noexcept {
  return exit_status == kExecutionHostShutdownIncompleteExitStatus
             ? manyforge::core::ErrorReason::execution_host_shutdown_incomplete
             : manyforge::core::ErrorReason::execution_host_child_exited;
}

}  // namespace manyforge::component_manager
