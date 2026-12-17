#pragma once

#include "host_io_output_channels.hpp"
#include "ros_host_composition.hpp"
#include <manyforge_roboplan/component_adapter_registry.hpp>
#include <map>
#include <span>

namespace manyforge::roboplan_backend::host_detail {

struct CompositionIoOwnerRecoverySnapshot;
struct CompositionIoOwnerRecoveryStage;
[[nodiscard]] std::shared_ptr<CompositionIoOwnerRecoverySnapshot>
CaptureCompositionIoOwnerRecovery(
    std::span<const Composition *const> roots,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> failed);
// Read-only: resolve outside host composition locks, then revalidate the
// captured owner, publication and inventory under the host Apply authority.
void ResolveCompositionIoOwnerRecoveryServed(
    CompositionIoOwnerRecoverySnapshot &snapshot);
[[nodiscard]] core::Result<void> CloseCompositionIoOwnerRecovery(
    CompositionIoOwnerRecoverySnapshot &snapshot);
[[nodiscard]] const std::vector<core::ControllableComponentId> &
CompositionIoOwnerRecoveryServed(const CompositionIoOwnerRecoverySnapshot &snapshot);
[[nodiscard]] core::Result<std::shared_ptr<CompositionIoOwnerRecoveryStage>>
StageCompositionIoOwnerRecovery(
    std::shared_ptr<CompositionIoOwnerRecoverySnapshot> snapshot,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> replacement);
[[nodiscard]] core::Result<void>
CommitCompositionIoOwnerRecovery(CompositionIoOwnerRecoveryStage &stage);
void ActivateCompositionIoOwnerRecovery(CompositionIoOwnerRecoveryStage &stage) noexcept;

// Call-local pins captured before an in-place publication-view refresh. The
// exact held parent remains the authority; these values are not a registry.
struct CompositionIoResourcePredecessor final {
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  core::ActiveBundlePublicationGeneration publication_generation;
  std::vector<std::shared_ptr<const IoProviderDriverGroup>> driver_groups;
  std::vector<std::shared_ptr<HostIoOutputChannelEntry>> channels;
  std::shared_ptr<HostIoSignalRuntime> runtime;
};
[[nodiscard]] std::vector<CompositionIoResourcePredecessor>
CaptureCompositionIoResourcePredecessors(
    std::span<const Composition *const> roots);

// Caller holds the existing exact Apply/composition effect pin. Existing roots
// are the actual lifetime-pinned current/retired/prepared owners, never wire
// projections. New resources are paused; retained source/alias replacement is
// an actual Apply effect, including the approved once-publication model reset.
// `adapter_registry`: the installed adapter families; a model-form I/O
// device's Mock outputs send at the period its real device's family declares
// (OD-494 (9)). `signal_recorder`: the host's recorder; the I/O runtime
// records each I/O signal's observed changes into it (OD-550 (4)).
// `anomaly_reporting`: where the I/O write models this installs post their
// merged anomaly records and announce changed counters (OD-579).
[[nodiscard]] core::Result<void> PrepareCompositionIoProviderResources(
    Composition &candidate, RetainedCellRuntime &cell,
    rclcpp::Node::SharedPtr generic_node,
    std::span<const CompositionIoResourcePredecessor> actual_existing,
    std::shared_ptr<ros2_control_execution::Ros2TransportResources> owner = {},
    const ComponentAdapterRegistry *adapter_registry = nullptr,
    std::shared_ptr<ros2_control_execution::SignalRecorder> signal_recorder = {},
    const IoAnomalyReporting &anomaly_reporting = {});

} // namespace manyforge::roboplan_backend::host_detail
