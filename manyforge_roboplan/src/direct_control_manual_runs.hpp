#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

/// Every motion and gripper target this composition (or one of its
/// participants) publishes for direct control, per (component, command
/// target): in a multi-robot cell each arm and each gripper is its own.
template <typename TargetT, typename CompositionT>
[[nodiscard]] std::vector<TargetT> DirectControlManualTargets(const CompositionT &composition) {
  std::vector<TargetT> targets;
  const auto add = [&](const auto &binding) {
    if (!binding.has_value()) return;
    const auto &value = binding->value();
    targets.push_back(TargetT{value.controllable_component_id, value.command_target_id});
  };
  const auto add_composition = [&](const auto &candidate) {
    add(candidate.direct_control_motion_binding);
    add(candidate.direct_control_gripper_binding);
  };
  add_composition(composition);
  for (const auto &participant : composition.participant_compositions)
    add_composition(*participant);
  return targets;
}

/// The latest manual result on every target DirectControlManualTargets
/// names. The kernel outlives an Apply, so a removed motion or gripper target
/// is not asked for: the targets projection has no row for it.
template <typename TargetT, typename CompositionT, typename KernelT>
[[nodiscard]] auto CurrentDirectControlManualOperations(
    const CompositionT &composition, const KernelT &kernel) {
  return kernel.get_latest_manual_operations(
      DirectControlManualTargets<TargetT>(composition));
}

/// Audit R5: the installed composition's direct-control targets, published
/// with it (under the composition lock, at its replacement) and read without
/// that lock, so the run-readiness read never waits for an Apply nor reads a
/// held composition as "no target". Empty without a physical cell.
/// Independent of the composition mutex, not lock-free: the atomic
/// shared_ptr may take an internal lock. A read overlapping a replacement
/// sees the predecessor's targets until the store.
template <typename TargetT>
class PublishedDirectControlTargets final {
 public:
  using Targets = std::vector<TargetT>;

  /// `composition`'s targets (none for nullptr) replace the published ones.
  template <typename CompositionT>
  void Publish(const CompositionT *composition) {
    targets_.store(std::make_shared<const Targets>(
                       composition != nullptr ? DirectControlManualTargets<TargetT>(*composition)
                                              : Targets{}),
                   std::memory_order_release);
  }

  [[nodiscard]] std::shared_ptr<const Targets> Read() const {
    return targets_.load(std::memory_order_acquire);
  }

 private:
  std::atomic<std::shared_ptr<const Targets>> targets_{std::make_shared<const Targets>()};
};

/// Whether a manual operation is resident on a published target (as the
/// `control_state` rows' `resident`), from the stable kernel alone.
template <typename TargetT, typename KernelT>
[[nodiscard]] bool ManualOperationResident(const PublishedDirectControlTargets<TargetT> &published,
                                           const KernelT &kernel) {
  const auto manual = kernel.get_latest_manual_operations(*published.Read());
  return std::any_of(manual.begin(), manual.end(), [](const auto &row) { return row.resident; });
}

}  // namespace manyforge::roboplan_backend::host_detail
