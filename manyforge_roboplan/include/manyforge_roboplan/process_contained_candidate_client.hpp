#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <manyforge_core/cell_model_state.hpp>
#include <manyforge_core/time/iclock.hpp>
#include <manyforge_core/types/scene_edit.hpp>
#include <manyforge_roboplan/roboplan_planner_backend.hpp>
#include <manyforge_roboplan/roboplan_scene_factory.hpp>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {

/// One already-resolved geometry row for a worker-owned projection. Logical
/// frame/resource resolution occurs before this private adapter boundary.
struct RoboPlanWorkerGeometryDTO final {
  std::string native_geometry_name;
  std::string compiled_parent_frame;
  core::CollisionShapeDTO shape;
  core::Pose3DTO pose_in_parent;
  /// Present only for a model-local asset:// MeshShapeDTO. This is a
  /// Manager-private, verified, staged file; public scene callers never
  /// provide a filesystem path. A Program scene MeshShapeDTO instead carries
  /// its captured `content_digest` (`sha256:<hex>`) in the shape: the worker
  /// reads `raw-artifacts/sha256/<hex>.blob` below its scene content root
  /// descriptor, verifies the bytes against it, and never opens the URI.
  std::optional<std::filesystem::path> resolved_mesh_path;
};

/// The worker-scene place of the cell's occupancy map body (OD-649),
/// resolved like any other geometry. Its revisions arrive on the map channel,
/// so the scene identity holds only this stable place, never a map revision.
struct RoboPlanWorkerOccupancyMapDTO final {
  std::string native_geometry_name;
  std::string compiled_parent_frame;
  core::Pose3DTO pose_in_parent;
};

struct RoboPlanWorkerModelDTO final {
  std::string native_scene_name;
  std::filesystem::path urdf_path;
  std::filesystem::path srdf_path;
  std::vector<std::filesystem::path> package_paths;
  std::vector<RoboPlanJointLimitInput> joint_limits;
  std::vector<RoboPlanWorkerGeometryDTO> geometries;
  /// Native body-name pairs disabled only after collision-policy resolution.
  std::vector<std::pair<std::string, std::string>> allowed_collision_pairs;
  /// Present when the collision world has an occupancy map body. The pairs
  /// above naming it apply while the worker scene holds map geometry.
  std::optional<RoboPlanWorkerOccupancyMapDTO> occupancy_map{};
};

/// A process-contained client's default occupancy map bound
/// (ProcessContainedCandidateClientConfig::maximum_occupancy_map_bytes).
inline constexpr std::size_t kDefaultPlannerOccupancyMapBytes = std::size_t{64U} * 1024U * 1024U;

struct ProcessContainedCandidateClientConfig final {
  std::filesystem::path worker_executable;
  std::chrono::milliseconds startup_timeout{10'000};
  /// Added to a request's deadline for the transport, and the time a worker
  /// has to answer a cancel before it is killed.
  std::chrono::milliseconds request_transport_grace{250};
  std::chrono::milliseconds shutdown_timeout{500};
  std::size_t maximum_request_bytes{4U * 1024U * 1024U};
  std::size_t maximum_response_bytes{256U * 1024U * 1024U};
  /// Production mode: rebuild the worker-owned scene from each exact retained
  /// projection generation selected by the Kernel. Fixed-model tests leave
  /// this false.
  bool require_retained_projection{false};
  /// Directory descriptor of the activation root (Manager-opened, separate
  /// from the retained package root): the scene content root. Program scene
  /// meshes are read only from its raw-artifact store by their captured
  /// digest, inside the worker, which receives a duplicate as its reserved
  /// FD 9. Unset: Program scene meshes fail closed. Model-local asset://
  /// values continue to resolve only through the retained planning-model
  /// stage.
  std::optional<int> scene_content_root_fd;
  /// When set, this inherited directory descriptor is the retained package
  /// root of a managed child. The worker receives it as FD 6; it is never a
  /// scene-mesh root.
  std::optional<int> retained_package_root_fd;
  /// The cell's observed-state sources. Every plan and IK request carries the
  /// positions of the cell model's coordinates outside this planner's group
  /// as observed at that moment, read with `clock` (the clock the samples
  /// are stamped with). A request is refused with that component's stream
  /// condition when its state is stale or absent. Both unset: the worker
  /// keeps those coordinates as its scene has them.
  std::shared_ptr<const core::CellModelStateHandle> cell_model_state{};
  std::shared_ptr<const core::IClock> clock{};
  /// The largest serialized occupancy map this client hands to its worker
  /// (fixed at configuration; a larger offer is refused with
  /// `occupancy_map_planner_bound_exceeded`). At most 1 GiB.
  std::size_t maximum_occupancy_map_bytes{kDefaultPlannerOccupancyMapBytes};
};

/// Long-lived RoboPlan worker client.
///
/// The child is created with posix_spawn/exec, owns one exact scene, and
/// processes one request at a time. Each call's `stop` cancels that call only:
/// once the request has its number, a stop callback stores that number in the
/// cancel word shared with the worker and returns, without taking a planner
/// mutex. A stop requested before the request has its number runs the
/// callback at registration, so it is never lost and never reaches a later
/// request. The worker stops at its next check (each RRT and shortcut
/// iteration, each IK restart, and the phase boundaries) and answers
/// `planning_cancelled_by_interrupt`; it stays warm for the next request. A
/// cancel during worker start-up lets the initialization finish. The client
/// kills the worker (SIGKILL through its pidfd) only when its state is
/// unknown: no answer within `request_transport_grace` of the cancel, a missed
/// deadline with the request in flight, or a transport or protocol failure.
/// The next request then starts a new worker generation.
///
/// The occupancy map (OD-649) is not part of the worker's scene identity: a
/// new map never restarts the worker. Each generation has a map channel
/// beside its request stream. `offer_occupancy_map` validates and encodes the
/// offer once and publishes it as the newest offer in one atomic step (a
/// later offer always carries a larger number; an offer racing a model
/// replacement is dropped). It then sends it without the request lock and
/// without waiting. One map is in flight per generation: the next is sent,
/// newest only, after the worker acknowledges the previous one, at the next
/// offer or request. Delivery is driven by those events only, so an offer
/// behind an unacknowledged one can wait for any idle time until the next
/// event; there is no timer. The worker prepares a map on its own thread and
/// swaps it into its scene when it starts its next uncancelled Plan or IK, so
/// a request uses the newest map prepared by then and reports its revision.
/// A new generation is initialized with the newest offer before its first
/// request; a model replacement drops the offer (its frame belongs to the old
/// model) and the map's owner offers again for the new one. Offers carry the
/// owner's order (RoboPlanOccupancyMapOrder): an earlier one is dropped.
/// Every request names its map generation (worker_protocol::RequestMapDTO),
/// and the channel carries only offers of the generation the worker has
/// entered. When the newest offer is of a later one, the next request enters
/// it: it carries that offer's map with it (or none), and the worker removes
/// the earlier map's geometry and takes the carried map at that request's
/// boundary, before it reads its scene. A map of the earlier generation that
/// arrives later is dropped. No worker restarts and nothing waits for an
/// acknowledgement. A request cancelled at the worker still enters the
/// generation: the worker keeps the carried map pending and puts it (or a
/// newer map of that generation) in before its next uncancelled Plan or IK.
/// A map over the bound is refused:
/// the previous offer of its generation stays, and the first offer of a
/// later generation still advances it, with no map. A generation
/// whose map channel fails is retired: the request that finds it fails with
/// the transport failure, and the next starts a new generation.
class ProcessContainedRoboPlanCandidateClient final : public IRoboPlanCandidateClient {
 public:
  ProcessContainedRoboPlanCandidateClient(RoboPlanWorkerModelDTO model,
                                          RoboPlanCandidateBindingDTO binding,
                                          RoboPlanCandidateComputerConfig candidate_config,
                                          ProcessContainedCandidateClientConfig config);
  ~ProcessContainedRoboPlanCandidateClient() override;

  ProcessContainedRoboPlanCandidateClient(const ProcessContainedRoboPlanCandidateClient&) = delete;
  ProcessContainedRoboPlanCandidateClient& operator=(
      const ProcessContainedRoboPlanCandidateClient&) = delete;

  [[nodiscard]] const RoboPlanCandidateBindingDTO& binding() const noexcept override;
  [[nodiscard]] core::Result<core::TrajectoryDTO> compute(
      const RoboPlanCandidateRequestDTO& request, std::stop_token stop) override;
  [[nodiscard]] core::Result<core::TrajectoryDTO> compute_with_target(
      const RoboPlanCandidateRequestDTO& request, std::stop_token stop,
      std::optional<core::ControlledStateDTO>* target,
      std::optional<core::BlendSplitDTO>* blend_split = nullptr,
      std::optional<std::uint64_t>* occupancy_map_revision = nullptr) override;
  [[nodiscard]] core::Result<std::vector<double>> solve_ik(
      const core::Pose3DTO& goal, const core::ResolvedFrameDTO& base_frame,
      const core::ResolvedFrameDTO& tcp_frame, const core::ControlledStateDTO& seed_state,
      double timeout_s, std::stop_token stop,
      std::optional<std::uint64_t>* occupancy_map_revision = nullptr) override;
  [[nodiscard]] core::Result<std::vector<double>> solve_ik_diagnostic(
      const core::Pose3DTO& goal, const core::ResolvedFrameDTO& base_frame,
      const core::ResolvedFrameDTO& tcp_frame, const core::ControlledStateDTO& seed_state,
      double timeout_s, const std::optional<core::TolerancesDTO>& tolerances,
      std::stop_token stop) override;
  [[nodiscard]] bool requires_retained_projection() const noexcept override;
  [[nodiscard]] core::Result<void> select_retained_projection(
      const RoboPlanCandidateProjectionDTO& projection) override;
  [[nodiscard]] core::Result<void> replace_retained_model(
      const RoboPlanWorkerModelDTO& model, std::shared_ptr<const void>& retired) override;
  [[nodiscard]] core::Result<void> replace_retained_settings(
      const RoboPlanCandidateComputerConfig& settings) override;
  [[nodiscard]] core::Result<void> offer_occupancy_map(
      std::shared_ptr<const RoboPlanOccupancyMap> map,
      RoboPlanOccupancyMapOrder order) override;
  [[nodiscard]] core::Result<bool> restore_retired_occupancy_map(
      const std::shared_ptr<const RoboPlanOccupancyMap>& map,
      RoboPlanOccupancyMapOrder order,
      std::shared_ptr<const void>& displaced) override;

 private:
  friend struct ProcessContainedCandidateClientTestAccess;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace manyforge::roboplan_backend
