#pragma once

#include "manyforge_headless/scene_runtime_state_owner.hpp"

#include <manyforge_core/ports/iscene_authority.hpp>
#include <manyforge_core/types/cell_graph.hpp>
#include <manyforge_core/types/deployment_applicability.hpp>
#include <manyforge_core/types/request_key.hpp>

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless {

/// Exact existing provider origin shared by projection and pose-source admission.
[[nodiscard]] std::string
SceneRuntimePoseProviderSourceEpoch(const PoseSourceObservation &observation);

/// Deadband of one scene pose-source binding. A same-origin observation
/// within both bounds of the object's current pose is `kUnchanged`. A zero
/// bound means exact equality on that axis, so the default is exact.
struct SceneRuntimePoseDeadband final {
  double translation_m{};
  double rotation_rad{};
};

[[nodiscard]] SceneRuntimePoseDistance
SceneRuntimePoseDistanceBetween(const manyforge::core::Pose3DTO &from,
                                const manyforge::core::Pose3DTO &to) noexcept;

/// A carried grip whose measured opening left its held range.
struct SceneRuntimeCarriedObjectLoss final {
  manyforge::core::SceneResourceId scene_resource_id;
  manyforge::core::CarriedObjectAttachmentId carried_object_attachment_id;
  manyforge::core::ControllableComponentId controllable_component_id;
  /// The gripper target holding it: the `carried_object_lost.<target>`
  /// system signal of `controllable_component_id`.
  manyforge::core::CommandTargetId command_target_id;
  manyforge::core::GraphRevision graph_revision;
  /// The loss `event_id` (the observation's scene request key, 32 hex) and the attachment's stored
  /// `on_grasp_lost.set_key`, carried into the host's loss row.
  std::string loss_event_id{};
  std::optional<std::string> set_key{};
  /// Whether the carrier Stop was already requested for this loss (set
  /// before the signal is sent): a failed signal then needs no second Stop.
  bool stop_requested{};
  /// The applied `on_grasp_lost` (`raise_alarm`, `stop_motion` forced by a
  /// failed signal), for the loss's settlement.
  bool raise_alarm{};
  bool detach{};
  bool signal_attempted{};
  std::optional<std::string> signal_error{};
  std::optional<std::string> stop_error{};
  std::optional<std::string> detach_result{};
};

/// The components a carried-object-lost Stop names: the holder and
/// every component it is mounted on (the cell kinematic index's
/// `ancestors_of`), in id order as the Stop component selector requires.
[[nodiscard]] std::vector<manyforge::core::ControllableComponentId>
SceneRuntimeCarrierStopComponents(
    const manyforge::core::CellGraphDTO &graph,
    const manyforge::core::ControllableComponentId &holder);

/// Sends the normal operational Stop of the carrier's motion with reason
/// `carried_object_lost` without waiting (OD-498 (i)): its acceptance is the
/// Kernel's Stop event and its History record. Returns the typed error when
/// the Stop could not be sent (it never reached the Kernel; OD-499 (53)
/// W2-1); a later refusal is settled by the caller.
using SceneRuntimeCarrierStopRequester =
    std::function<std::optional<manyforge::core::ErrorDTO>(
        const SceneRuntimeCarriedObjectLoss &)>;

/// The host's answer when the attachment's target has no
/// `carried_object_lost` system signal (not a gripper target of the committed
/// composition): the publication is not applicable, not a failure.
inline constexpr std::string_view kCarriedObjectLostSignalNotApplicable =
    "io_signal_unbound";

/// Sends the level `true` of the gripper's `carried_object_lost.<target>`
/// system signal into the execution host's signal ingress without waiting
/// (OD-499 (53) W2-2: after the carrier Stop); returns the typed error when
/// it could not be sent. The host's answer is the caller's typed fact of the
/// loss (published, not applicable, or failed).
using SceneRuntimeCarriedObjectLostSignalPublisher =
    std::function<std::optional<manyforge::core::ErrorDTO>(
        const SceneRuntimeCarriedObjectLoss &)>;

/// Mints one Manager class 1 request key (contract 1.4) from the Manager's
/// own counter; each scene request of this adapter takes a fresh key.
using SceneRuntimeRequestKeyMinter =
    std::function<manyforge::core::RequestKey()>;

/// Manager-local adapter from one admitted pose observation to the sole
/// logical-scene authority. The adapter owns no source cache or scene truth;
/// it only validates the closed observation payload, derives the provider
/// identity evidence, and submits one compare-and-commit pose transaction.
/// Observation order is enforced per source by the scene runtime upstream.
/// An observation from the same provider origin whose update pose is
/// unchanged within the binding deadband submits nothing.
class SceneRuntimePoseProjector final {
public:
  SceneRuntimePoseProjector(
      manyforge::core::ISceneAuthority &scene_authority,
      manyforge::core::CellId cell_id,
      SceneRuntimeRequestKeyMinter mint_request_key,
      SceneRuntimeCarrierStopRequester carrier_stop_requester = {},
      SceneRuntimeCarriedObjectLostSignalPublisher signal_publisher = {});

  /// `prior_application` is the caller's retained result for this exact
  /// observation, if any; an attached object's retained success is reported
  /// again instead of reapplying the old observation.
  [[nodiscard]] manyforge::core::Result<SceneRuntimePoseApplicationResult>
  Apply(std::span<const manyforge::core::CapabilityProviderBindingDTO>
            provider_bindings,
        const manyforge::core::RetainedBundleId &active_retained_bundle_id,
        const manyforge::core::GraphRevision &active_graph_revision,
        const PoseSourceObservation &observation,
        const std::optional<SceneRuntimePoseApplicationResult>
            &prior_application = std::nullopt,
        std::string_view apply_policy = {},
        SceneRuntimePoseDeadband deadband = {});

  /// Called on the Scene lane for the first departure of an attached grip.
  [[nodiscard]] manyforge::core::Result<SceneRuntimePoseApplicationResult>
  GripperOpeningLost(const manyforge::core::CarriedObjectAttachmentDTO &attachment,
                     const manyforge::core::ProjectionRevisionDTO &projection,
                     double opening, double minimum, double maximum,
                     bool overclosed = false);

  [[nodiscard]] std::optional<SceneRuntimeCarriedObjectLoss>
  TakeLastCarriedObjectLoss() {
    auto out = std::move(last_carried_object_loss_);
    last_carried_object_loss_.reset();
    return out;
  }

private:
  [[nodiscard]] manyforge::core::SceneCommitResultDTO
  Commit(manyforge::core::RequestKey request_key,
         const manyforge::core::ProjectionRevisionDTO &projection,
         manyforge::core::SceneOperationRequestDTO operation);
  manyforge::core::ISceneAuthority &scene_authority_;
  manyforge::core::CellId cell_id_;
  SceneRuntimeRequestKeyMinter mint_request_key_;
  SceneRuntimeCarrierStopRequester carrier_stop_requester_;
  SceneRuntimeCarriedObjectLostSignalPublisher signal_publisher_;
  std::optional<SceneRuntimeCarriedObjectLoss> last_carried_object_loss_;
};

} // namespace manyforge::headless
