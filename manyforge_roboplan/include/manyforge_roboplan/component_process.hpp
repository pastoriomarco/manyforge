#pragma once

#include <functional>

#include <manyforge_core/types/error_code.hpp>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::roboplan_backend {

/// Component process: the host's process launcher for a
/// component that runs its own process (e.g. a sensor bridge), under the
/// host's process supervisor like every other component process. ROS-free.

/// `ros2 launch <package> <launch_file> <arguments...>` (`name:=value`).
struct ComponentProcessCommand final {
  std::string package;
  std::string launch_file;
  std::vector<std::string> arguments;
};

/// One running component process. Its owner stops it with `stop()` on the
/// thread that replaces or ends it; dropping a copy (e.g. a State() reader's)
/// then only releases it. Destroying one that was never stopped stops it.
class IComponentProcess {
 public:
  virtual ~IComponentProcess() = default;
  /// Stops the process gracefully, with the supervisor's existing grace.
  /// Idempotent: returns at once when it was already stopped.
  [[nodiscard]] virtual core::Result<void> stop() = 0;
  /// The exit reason once the process has exited; empty while it runs.
  [[nodiscard]] virtual std::optional<std::string> exited() = 0;
  /// For State() faults only. A process that cannot distinguish an ordered
  /// stop from a spontaneous exit reports every exit. Use exited() for liveness.
  [[nodiscard]] virtual std::optional<std::string> unexpected_exit() { return exited(); }
  /// The last lines of its retained output for a fault's `output_tail`
  /// (bounded, memory only); empty when none.
  [[nodiscard]] virtual core::ExternalText output_tail() const = 0;
  /// A typed code its starter reported with the exit, for the exit fault's
  /// `vendor_code` (e.g. `starter_container_remove_failed`: the exited
  /// container could not be removed); none by default.
  [[nodiscard]] virtual std::optional<std::string> exit_vendor_code() const { return std::nullopt; }
  /// Notify once at exit, or immediately if observed already. The caller owns
  /// the callback, which must be non-blocking and must only wake the consumer.
  virtual void watch_exit(std::weak_ptr<const std::function<void()>> on_exit) = 0;
};

/// OD-610 (2): the host retires removed or replaced components before
/// releasing their adapters, serialized with actions and outside owner locks.
/// A failed stop remains latched until the operator explicitly recovers.
class IComponentProcessOwner {
 public:
  virtual ~IComponentProcessOwner() = default;
  [[nodiscard]] virtual core::Result<void> RetireProcess() = 0;
};

/// Starts the process; throws `std::runtime_error` when it can't start.
using ComponentProcessLauncher =
    std::function<std::unique_ptr<IComponentProcess>(const ComponentProcessCommand &)>;

}  // namespace manyforge::roboplan_backend
