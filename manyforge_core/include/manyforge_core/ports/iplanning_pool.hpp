#pragma once

#include <functional>

#include <manyforge_core/types/strong_id.hpp>

namespace manyforge::core {

/// The element a planning item belongs to: one robot target. Items of one
/// element run one at a time, in post order; items of different elements
/// run in parallel (model §2.2, contract §5.1).
struct PlanningPoolElement final {
  ControllableComponentId controllable_component_id;
  CommandTargetId command_target_id;
};

/// The execution host's planning pool (OD-418 (1), S1.7): the Kernel answers
/// a motion Start once it is admitted and hands the motion's planning
/// admission and planning here.
class IPlanningPool {
 public:
  virtual ~IPlanningPool() = default;

  /// Queues `work` for `element`. Memory only; never runs `work` on the
  /// caller's thread and never blocks. False when the pool is closed (the
  /// host is shutting down): `work` is then dropped unrun.
  [[nodiscard]] virtual bool Post(const PlanningPoolElement& element,
                                  std::function<void()> work) noexcept = 0;
};

}  // namespace manyforge::core
