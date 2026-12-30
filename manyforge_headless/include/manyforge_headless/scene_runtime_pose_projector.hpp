#pragma once

#include "manyforge_headless/scene_runtime_state_owner.hpp"

#include <manyforge_core/ports/iscene_authority.hpp>
#include <manyforge_core/types/cell_graph.hpp>
#include <manyforge_core/types/deployment_applicability.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_deployment/model_source.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::link { struct ErrorDetailsScenePoseT; }

namespace manyforge::headless {

/// Exact existing provider origin shared by projection and pose-source admission.
[[nodiscard]] std::string
SceneRuntimePoseProviderSourceEpoch(const PoseSourceObservation &observation);

/// Fixed retained-model pose of the carrier frame in `reference_link`, a
/// source-local link of the carrier frame's model instance, plus that carrier
/// frame's source link name for the runtime pose row.
struct SceneRuntimeReferenceLinkResolution final {
  manyforge::core::Pose3DTO carrier_in_reference;
  std::string carrier_link_name;

  friend bool operator==(const SceneRuntimeReferenceLinkResolution &,
                         const SceneRuntimeReferenceLinkResolution &) = default;
};

/// Errors are typed refusals: unknown links and any non-fixed joint on the
/// path never resolve.
using SceneRuntimeReferenceLinkResolver =
    std::function<manyforge::core::Result<SceneRuntimeReferenceLinkResolution>(
        const manyforge::core::RetainedBundleId &retained_bundle_id,
        const manyforge::core::ComponentSceneFrameRefDTO &carrier_frame,
        const std::string &reference_link)>;

/// Pose of `target_link` in `reference_link` when only fixed joints join them.
[[nodiscard]] manyforge::core::Result<manyforge::core::Pose3DTO>
SceneRuntimeFixedLinkTransform(const manyforge::deployment::UrdfDocumentIr &urdf,
                               std::string_view reference_link,
                               std::string_view target_link);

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

/// A carried object whose measured offset left its grasp-lost bound.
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
/// bit-identical to the object's current pose in the update frame (cell, or
/// the carrier under `continuous_relative_to_attached`) submits nothing.
/// Committed evidence carries no observation sequence, time or freshness.
/// Under `continuous_relative_to_attached` an attached object's update is the
/// observed reference-relative pose composed onto the carrier frame through
/// `reference_resolver`; no robot pose is involved.
/// Under `continuous` and `continuous_relative_to_attached`, an attached
/// object whose attachment carries a grasp-lost check is lost when the
/// measured carried offset leaves the bound around the first measured offset
/// of that attachment (its baseline). Per the attachment's `on_grasp_lost`:
/// the gripper's `carried_object_lost.<target>` signal is published `true`
/// (always); `stop_motion` requests the carrier's motion Stop; `detach`
/// detaches the object at the observed cell pose. The update is not applied
/// and the result is the typed error `carried_object_lost` (its reason the
/// same token; `raise_alarm` is the Headless alarm's selector, settled by the
/// caller). The frozen schema gives that code no details arm, so the fact is
/// its code and reason only. The baseline is forgotten only after a
/// successful detach, so a refused detach is detected and retried on the next
/// sample; without `detach` the attachment is marked lost and fires
/// once.
class SceneRuntimePoseProjector final {
public:
  SceneRuntimePoseProjector(
      manyforge::core::ISceneAuthority &scene_authority,
      manyforge::core::CellId cell_id,
      SceneRuntimeRequestKeyMinter mint_request_key,
      SceneRuntimeReferenceLinkResolver reference_resolver = {},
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
  /// No observed object pose exists, so never detach or change pose tracking.
  [[nodiscard]] manyforge::core::Result<SceneRuntimePoseApplicationResult>
  GripperOpeningLost(const manyforge::core::CarriedObjectAttachmentDTO &attachment,
                     const manyforge::core::ProjectionRevisionDTO &projection,
                     std::uint64_t command, double opening, double minimum, double maximum);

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
  [[nodiscard]] manyforge::core::Result<SceneRuntimePoseApplicationResult>
  CarriedObjectLost(const manyforge::core::CarriedObjectAttachmentDTO &attachment,
                    const SceneRuntimePoseDistance &distance,
                    const manyforge::core::ProjectionRevisionDTO &projection,
                    manyforge::core::RequestKey request_key,
                    const manyforge::core::Pose3DTO &observed_in_cell,
                    std::optional<SceneRuntimePoseMeasurement> pose_measurement);

  [[nodiscard]] manyforge::core::Result<SceneRuntimePoseApplicationResult>
  RespondToLoss(const manyforge::core::CarriedObjectAttachmentDTO &attachment,
                const manyforge::core::ProjectionRevisionDTO &projection,
                manyforge::core::RequestKey request_key,
                const manyforge::core::Pose3DTO *observed_in_cell,
                manyforge::link::ErrorDetailsScenePoseT details,
                std::uint64_t opening_command = 0);

  struct GraspMeasurement final {
    manyforge::core::Pose3DTO baseline_offset;
    SceneRuntimePoseDistance drift;
    bool lost{};
  };

  /// Read and update the existing first-measured baseline. The first sample
  /// establishes a zero-drift baseline and is never lost.
  [[nodiscard]] std::optional<GraspMeasurement>
  MeasureGrasp(const manyforge::core::CarriedObjectAttachmentDTO &attachment,
               const manyforge::core::Pose3DTO &measured_in_carrier);
  void ForgetGraspBaseline(const std::string &scene_resource_id);

  struct GraspBaseline final {
    manyforge::core::CarriedObjectAttachmentId carried_object_attachment_id;
    // Finger feedback can arrive before the first paired pose.
    std::optional<manyforge::core::Pose3DTO> measured_in_carrier;
    std::uint64_t lost_command{};
    /// Lost but kept attached (`detach` false): never fires again.
    bool lost{};
  };
  void MarkGraspLost(const std::string &scene_resource_id);

  manyforge::core::ISceneAuthority &scene_authority_;
  manyforge::core::CellId cell_id_;
  SceneRuntimeRequestKeyMinter mint_request_key_;
  SceneRuntimeReferenceLinkResolver reference_resolver_;
  SceneRuntimeCarrierStopRequester carrier_stop_requester_;
  SceneRuntimeCarriedObjectLostSignalPublisher signal_publisher_;
  /// In memory only: scene resource id -> first measured carried offset of
  /// its current attachment. Dropped when seen unattached or detached after a
  /// loss; a restart re-baselines on the next sample.
  std::mutex grasp_baselines_mutex_;
  std::map<std::string, GraspBaseline> grasp_baselines_;
  std::optional<SceneRuntimeCarriedObjectLoss> last_carried_object_loss_;
};

} // namespace manyforge::headless
