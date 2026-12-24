#pragma once

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <manyforge_collision/occupancy_map_query.hpp>
#include <pinocchio/multibody/geometry.hpp>
#include <pinocchio/multibody/model.hpp>

#include <manyforge_core/collision/i_collision_query_engine.hpp>
#include <manyforge_core/types/collision.hpp>
#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_core/types/error_code.hpp>

namespace manyforge::core {
struct LogicalSceneSnapshotDTO;
}

namespace manyforge::collision {

/// Compiler-owned identity for one logical component/model collision body.
///
/// The caller supplies only retained semantic coordinates and the exact
/// compiled frame selected by the retained symbol/role map. The collision
/// package resolves the physical geometry from its already-loaded immutable
/// model; callers cannot inject replacement robot geometry through this
/// boundary.
struct RetainedComponentCollisionBodyProjectionInput final {
  core::ControllableComponentId controllable_component_id;
  core::ModelInstanceId model_instance_id;
  core::ModelRevision model_revision;
  core::CollisionBodyRoleId collision_body_role_id;
  std::size_t collision_index = 0U;
  std::string compiled_frame_name;
};

/// One compiler-resolved component frame used to bind the flattened retained
/// model to the semantic cell collision-world frame.
struct RetainedComponentModelFrameProjectionInput final {
  core::ControllableComponentId controllable_component_id;
  core::ModelInstanceId model_instance_id;
  core::ModelRevision model_revision;
  core::FrameRoleId frame_role_id;
  std::string compiled_frame_name;
};

/// Immutable component-model half of a collision-world snapshot.
struct RetainedComponentCollisionProjection final {
  std::vector<core::CollisionComponentModelFrame> component_model_frames;
  std::vector<core::CollisionWorldBody> component_bodies;
};

/// Exact fixed-frame bridge used to publish one carried scene-resource body.
///
/// The public parent is a stable component/model collision-body identity. The
/// pose bridge converts a scene-owner-issued carrier-frame-relative pose into
/// that body's compiled frame without exposing a backend geometry name.
struct RetainedCarriedObjectParentProjection final {
  core::CollisionBodyId parent_body_id;
  std::string compiled_parent_frame_name;
  core::Pose3DTO parent_frame_from_carrier;
};

/// One link frame a joint moves, in the frame of the link it hangs from
/// (retained_moved_link_poses).
struct RetainedMovedLinkPose final {
  /// Compiled names of the parent link's frame and of the link's frame.
  std::string parent_frame_name;
  std::string frame_name;
  core::Pose3DTO parent_from_frame;
};

/// One exact scalar compiled-model coordinate supplied to immutable FK.
struct RetainedKinematicCoordinateValue final {
  std::string compiled_joint_name;
  double position_si{};
};

namespace detail {

/// Aggregate selected colliding geometry-pair distance evidence for one
/// logical pair. One non-finite component permanently makes the aggregate
/// incomplete; a finite sibling cannot restore a valid deepest-distance proof.
struct SelectedCollidingDistanceEvidence {
  bool complete = true;
  std::optional<double> deepest_finite_m;

  void observe(double signed_distance_m) noexcept {
    if (!std::isfinite(signed_distance_m)) {
      complete = false;
      return;
    }
    if (!deepest_finite_m || signed_distance_m < *deepest_finite_m) {
      deepest_finite_m = signed_distance_m;
    }
  }
};

}  // namespace detail

/// True when frame `link_name` of `model` moves with none of
/// `group_joint_names` (physical ancestry and mimic sources). A robot's own
/// bodies are those that move with its group: its links, its tools and the
/// objects attached to them. A robot considers only collision pairs with at
/// least one own body (OD-359); this engine and the planner scene use this one
/// test. An empty group or an absent frame counts as moving.
[[nodiscard]] bool link_is_static_wrt_group(
    const pinocchio::Model& model, const std::string& link_name,
    const std::vector<std::string>& group_joint_names);

/// ManyForge-owned scene-aware collision engine.
///
/// The engine consumes immutable CollisionWorldSnapshot values through the
/// backend-agnostic ICollisionQueryEngine port. It owns its Pinocchio model,
/// GeometryModel, GeometryData, and contact buffers; no query touches
/// RoboPlan planner-context APIs, RoboPlan scene locks, or adapter state.
///
/// Exact retained component geometry, multi-primitive logical bodies, and
/// authored scene triangle meshes are supported in the current production
/// profile, and so is the cell's occupancy map (OD-649). Component bodies map stable role identities onto the retained
/// Pinocchio geometry; they are never reconstructed as proxy shapes.
/// Undecomposed compound and convex-mesh geometry kinds still fail closed until
/// the snapshot contract carries a qualified decomposition.
///
/// The occupancy map (OD-649) is one world body whose geometry is bound per
/// query, never part of the prepared scene: a map update is no new world
/// revision, so it never rebuilds or rebinds the scene. Each query reads one
/// map (the runtime tick the newest, a validation pass its pinned revision)
/// and checks it, after the scene's own pairs, against the placements those
/// pairs already computed: one Coal octree query per own geometry (robot
/// links, carried objects) on persistent solvers, requests and results
/// (detail::OccupancyMapQueries), so in the steady state (the scene bound;
/// a scene change rebinds and allocates) a query allocates nothing for the
/// map. Where a pair needs depth or clearance, every occupied leaf near the
/// geometry is measured with the engine's ordinary geometry-against-box
/// depth (OccupancyMapQueries::depth). Meshes are surfaces, as in MoveIt;
/// see OccupancyMapQueries for the containment limitation and for a mesh's
/// depth within one voxel.
class ManyForgeCollisionEngine final : public core::ICollisionQueryEngine {
 public:
  /// The geometry each own body checks against the occupancy map (OD-649):
  /// its exact collision geometry (production), or (fallback F2) the convex
  /// hull of each mesh, one GJK per near voxel instead of one per near
  /// triangle. A hull is a solid superset of its mesh. Only map pairs use it;
  /// every other pair keeps the exact geometry. Fixed per loaded model.
  /// kConvexHull is experimental, for the benchmark only, never a production
  /// default: Coal's support function allocates for a convex shape of more
  /// than 32 vertices on a solver that has not yet held one that large, so
  /// its tick is not allocation-free; scene meshes' hulls are also built
  /// when a scene is prepared.
  enum class OccupancyMapPairGeometry : std::uint8_t {
    kExact,
    kConvexHull,
  };

  /// Direct mechanism counters for the most recent query executed by this
  /// mutable engine context. These distinguish complete collision enumeration
  /// from the narrower optional signed-distance work. They are intended for
  /// focused qualification and regression tests, not policy decisions.
  struct QueryMechanismCounters {
    core::CollisionDistanceRequestMode distance_request_mode =
        core::CollisionDistanceRequestMode::kNone;
    std::uint64_t collision_api_call_count = 0;
    /// Phase ordinals are zero when absent. A successful collision pass is 1;
    /// the first optional distance evaluation must therefore be 2.
    std::uint64_t collision_enumeration_completion_ordinal = 0;
    std::uint64_t active_collision_pair_count = 0;
    std::uint64_t colliding_geometry_pair_count = 0;
    std::uint64_t colliding_logical_pair_count = 0;
    std::uint64_t distance_api_call_count = 0;
    std::uint64_t first_distance_evaluation_ordinal = 0;
    std::uint64_t distance_evaluated_geometry_pair_count = 0;
    std::uint64_t distance_evaluated_logical_pair_count = 0;
    std::uint64_t fk_placement_invocation_count = 0;
  };

  /// Immutable robot-model assets shared by all collision contexts created by
  /// one kernel factory. The concrete type is intentionally opaque: callers
  /// may share ownership but cannot mutate model state. Its prepared mesh
  /// store shares that same identity and lifetime.
  struct SharedModel;

  /// Revision-preparation domain. Workers in one non-real-time pool share a
  /// cache; the immediate runtime monitor receives a separate cache so lower-
  /// priority preparation does not share mutable revision state with it.
  struct SharedSceneCache;

  using SharedModelPtr = std::shared_ptr<const SharedModel>;
  using SharedSceneCachePtr = std::shared_ptr<SharedSceneCache>;

  // Cold loading has an N*N geometry-index matrix before SRDF pruning. This
  // separate envelope is not the runtime logical-body or active-pair budget.
  static constexpr std::size_t kMaximumRetainedCollisionGeometries = 1024;

  /// Parse URDF/SRDF and load immutable Pinocchio model assets once.
  ///
  /// `scene_content_root_fd` is the activation root directory descriptor.
  /// The model keeps its own duplicate for its lifetime. Scene triangle
  /// meshes are read only from its raw-artifact store by their content digest
  /// (geometry `source_hash`); without it they fail closed.
  static SharedModelPtr load_shared_model(
      const std::string& model_name,
      const std::filesystem::path& urdf_path,
      const std::filesystem::path& srdf_path,
      const std::vector<std::filesystem::path>& package_paths,
      std::string group_name,
      std::optional<int> scene_content_root_fd = std::nullopt,
      OccupancyMapPairGeometry occupancy_map_pair_geometry =
          OccupancyMapPairGeometry::kExact);

  /// The model `load_shared_model` returns for `group_name` over the same
  /// URDF/SRDF, without loading again: `loaded`'s kinematic and collision
  /// models are copied (collision shapes stay shared), its scene content root
  /// descriptor is duplicated, and the group's joints are resolved from the
  /// exact URDF/SRDF text it was loaded from. The occupancy-map pair
  /// geometry is `loaded`'s.
  static SharedModelPtr bind_shared_model_group(const SharedModelPtr& loaded,
                                                const std::string& urdf_xml,
                                                const std::string& srdf_xml,
                                                std::string group_name);

  /// Build the captured meshes before publishing a logical scene's collision
  /// world. Use the same group-bound model as the consuming query engine.
  [[nodiscard]] static core::Result<void> prepare_scene_meshes(
      SharedModelPtr shared_model, const core::LogicalSceneSnapshotDTO& scene);

  /// Create an independently-owned revision cache over a shared model.
  static SharedSceneCachePtr make_shared_scene_cache(
      SharedModelPtr shared_model);

  /// Project the exact retained native collision inventory into stable public
  /// component/model/role identities.
  ///
  /// `compiled_cell_frame_name` is the compiler-owned frame representing the
  /// semantic cell world. Every native geometry must resolve to exactly one
  /// supplied body row and every component/model owning collision geometry
  /// must have at least one supplied frame row. Missing, duplicate, ambiguous,
  /// or foreign mappings fail closed.
  [[nodiscard]] static core::Result<RetainedComponentCollisionProjection>
  project_retained_component_collision(
      SharedModelPtr shared_model,
      const std::string& compiled_cell_frame_name,
      std::span<const RetainedComponentCollisionBodyProjectionInput> bodies,
      std::span<const RetainedComponentModelFrameProjectionInput> frames);

  /// Resolve one portable carrier frame to a rigidly-related collision body
  /// selected by the addressed command target. An exact carrier-frame body
  /// wins over rigid sibling bodies; overlapping semantic aliases of the same
  /// compiled frame collapse deterministically. Distinct sibling frames and
  /// articulated relationships remain ambiguous and fail closed.
  [[nodiscard]] static core::Result<RetainedCarriedObjectParentProjection>
  resolve_retained_carried_object_parent(
      SharedModelPtr shared_model,
      const std::string& compiled_carrier_frame_name,
      std::span<const RetainedComponentCollisionBodyProjectionInput>
          target_bodies);

  /// Evaluate one compiler-resolved frame against a fresh neutral scratch
  /// configuration plus exact supplied scalar coordinates. No mutable planner
  /// or collision-engine state is read or changed.
  [[nodiscard]] static core::Result<core::Pose3DTO> resolve_retained_frame_pose(
      SharedModelPtr shared_model, const std::string& compiled_cell_frame_name,
      const std::string& compiled_target_frame_name,
      std::span<const RetainedKinematicCoordinateValue> coordinates);

  /// Every link frame the scalar joint `compiled_joint_name` moves (its
  /// child links, those of the joints that mimic it, and the links fixed
  /// below them), each in its parent link's frame, with the joint at
  /// `position_si` and the rest of the model at its neutral configuration.
  /// Empty for an unknown or non-scalar joint. Read-only.
  [[nodiscard]] static std::vector<RetainedMovedLinkPose> retained_moved_link_poses(
      const SharedModelPtr& shared_model, const std::string& compiled_joint_name,
      double position_si);

  /// Read exact scalar joint values from the immutable model's neutral
  /// configuration, preserving caller order.
  [[nodiscard]] static core::Result<std::vector<double>> retained_neutral_scalar_joint_positions(
      SharedModelPtr shared_model, std::span<const std::string> compiled_joint_names);

  /// The retained model's collision geometry objects, read-only, and its
  /// frames' names: for a consumer that needs the exact shapes outside a
  /// query (the occupancy map's mask, OD-649). Valid while `shared_model`
  /// lives; never null for a loaded model. Read-only and lock-free: the
  /// model and its frames are written only while it is loaded, before it is
  /// shared.
  [[nodiscard]] static const pinocchio::GeometryModel& retained_collision_geometry(
      const SharedModelPtr& shared_model) noexcept;
  [[nodiscard]] static const std::string& retained_frame_name(
      const SharedModelPtr& shared_model, pinocchio::FrameIndex frame) noexcept;

  /// The scene triangle mesh `descriptor` names (source_hash, mesh_scale),
  /// from the model's prepared mesh cache only (prepare_scene_meshes
  /// prepared it before the world was published): no I/O. Null when it was
  /// not prepared or the descriptor is no valid scene mesh. Read-only;
  /// callable without the caller's locks: one lookup under the cache's own
  /// leaf mutex (mesh_cache_mutex, which preparation also takes to insert),
  /// never a load.
  [[nodiscard]] static std::shared_ptr<const coal::CollisionGeometry> prepared_scene_mesh(
      const SharedModelPtr& shared_model, const core::CollisionGeometryDescriptor& descriptor);

  /// Test whether one compiler-produced frame name exists in the immutable
  /// retained model without exposing the model implementation to adapters.
  [[nodiscard]] static bool retained_frame_exists(SharedModelPtr shared_model,
                                                  const std::string& compiled_frame_name) noexcept;

  /// Select component collision bodies that are rigid with respect to every
  /// compiler-declared commandable model coordinate in the cell.
  [[nodiscard]] static core::Result<std::vector<core::CollisionBodyId>>
  select_retained_static_component_bodies(
      SharedModelPtr shared_model,
      std::span<const RetainedComponentCollisionBodyProjectionInput> bodies,
      std::span<const std::string> dynamic_compiled_joint_names);

  /// Construct an independent collision query engine from a ManyForge-owned
  /// model descriptor: URDF/SRDF paths, package-resolution paths, and the
  /// planning group used for compact RobotStateDTO vectors.
  ManyForgeCollisionEngine(
      const std::string& model_name,
      const std::filesystem::path& urdf_path,
      const std::filesystem::path& srdf_path,
      const std::vector<std::filesystem::path>& package_paths,
      std::string group_name);

  /// Construct one mutable query context over shared immutable assets.
  ManyForgeCollisionEngine(SharedModelPtr shared_model,
                           SharedSceneCachePtr scene_cache);

  core::CollisionResult check(
      const core::CollisionWorldSnapshot& snapshot,
      const core::CollisionQuery& query,
      const core::CollisionPolicySnapshot& policy,
      const core::CollisionCancellationToken& cancel) override;

  core::RuntimeCollisionQueryPrepareStatus prepare_runtime_query(
      std::span<const std::string> canonical_joint_names) noexcept override;
  core::RuntimeCollisionQueryPrepareStatus prepare_runtime_snapshot(
      const core::CollisionWorldSnapshot& snapshot) noexcept override;
  core::RuntimeCollisionQueryResultView check_runtime(
      const core::CollisionWorldSnapshot& snapshot,
      const core::RuntimeCollisionQueryRequest& request) noexcept override;

  const core::CollisionEngineCapabilityDescriptor& capability()
      const override {
    return capability_;
  }

  /// Classification used by collision-pair pruning for this prepared world.
  /// Nullopt means the world is not the prepared world or the body is absent.
  [[nodiscard]] std::optional<bool> IsBodyStaticWrtGroup(
      const core::CollisionWorldSnapshot& snapshot,
      const core::CollisionBodyId& body) const;

  /// Engine identity for traceability + mismatch records. Stable for
  /// the lifetime of the engine.
  std::string engine_id() const override { return engine_id_; }
  std::string engine_version() const override { return engine_version_; }

  /// Test helpers for ownership and cache-reuse regressions.
  const void* internal_model_identity() const;
  const void* internal_scene_cache_identity() const;
  const void* internal_prepared_scene_identity() const;
  std::uint64_t internal_prepared_scene_build_count() const;
  QueryMechanismCounters internal_last_query_mechanism_counters() const;
  /// Cold-path admission proof for consumers that must never let unspecified
  /// articulated coordinates fall back to the neutral model configuration.
  [[nodiscard]] bool runtime_query_covers_full_configuration() const;

 private:
  struct PreparedScene;

  SharedModelPtr shared_model_;
  SharedSceneCachePtr scene_cache_;
  std::string engine_id_;
  std::string engine_version_;
  core::CollisionEngineCapabilityDescriptor capability_;

  std::shared_ptr<const PreparedScene> active_prepared_scene_;
  std::optional<pinocchio::GeometryData> active_collision_data_;
  /// Clearance margins currently written into the collision requests of
  /// active_collision_data_. Null: every pair at margin 0.
  std::shared_ptr<const core::CollisionClearanceMargins>
      applied_clearance_margins_;
  /// Reusable FK scratch for collision queries: constructed once per
  /// engine (the kinematic model never changes after construction);
  /// pinocchio writes per-query results into it. Accessed only under
  /// scene_mutex_ like every other check-path member — the engine is
  /// kSingleContextExclusive by contract.
  std::optional<pinocchio::Data> reusable_model_data_;

  std::vector<std::size_t> runtime_joint_q_indices_;
  Eigen::VectorXd runtime_q_neutral_;
  Eigen::VectorXd runtime_q_scratch_;
  bool runtime_query_prepared_ = false;
  bool runtime_query_is_full_configuration_ = false;
  std::vector<core::RuntimeCollisionPairObservation>
      runtime_collision_observations_;
  std::vector<core::RuntimeCollisionPairObservation>
      runtime_clearance_observations_;
  /// Why the last runtime query could not take its snapshot (its result's
  /// `failure_text`).
  std::string runtime_sync_error_;
  QueryMechanismCounters last_query_mechanism_counters_;
  /// The active scene's occupancy-map pairs' narrow-phase state, bound with
  /// the scene so a steady-state query never allocates for them.
  detail::OccupancyMapQueries occupancy_queries_;

  /// Internal mutex serializes concurrent check() calls on the same
  /// instance. Separate instances do not share this mutex.
  mutable std::mutex scene_mutex_;

  /// Write `margins` (null: 0) into the active collision requests by logical
  /// pair. No work when they are already applied.
  void apply_clearance_margins_locked(
      const std::shared_ptr<const core::CollisionClearanceMargins>& margins) noexcept;
  /// The map one query of `snapshot` checks: `pinned`, or the newest; an
  /// empty pin for a world without a map. Taken and released under the
  /// scene lock (OD-649), so an engine holds at most one revision at a time
  /// however many threads query it (the tick, immediate queries): one
  /// reader of the host's budget (OccupancyMapReaders). Counted so, no
  /// release, nor a read that loses a slot, can wake the map's owner (it
  /// sleeps for a slot only after more holders than the budget pinned every
  /// older slot): under the lock a release only counts down.
  [[nodiscard]] static core::OccupancyMapPin pin_occupancy_map(
      const core::CollisionWorldSnapshot& snapshot,
      const core::CarriedOccupancyMapPin& pinned) noexcept;
  /// What of `map` the active scene checks: its tree, or null when the
  /// scene has no occupancy-map pair.
  [[nodiscard]] const coal::OcTree* bound_occupancy_map_locked(
      const core::OccupancyMapPin& map) const noexcept;
  /// Collide every occupancy-map pair of the active scene with `map` (null:
  /// no pair collides) at the placements the last computeCollisions wrote.
  /// True when one collides. No allocation once the scene is bound.
  bool collide_occupancy_map_locked(const coal::OcTree* map);
  /// Signed distance of occupancy-map pair `index` to the occupied leaves of
  /// `map` within `reach_m`, at the same placements (the deepest leaf; a
  /// mesh's depth within one voxel is Coal's, see OccupancyMapQueries).
  detail::OccupancyMapDepth occupancy_map_pair_depth_locked(std::size_t index,
                                                           const coal::OcTree& map,
                                                           double reach_m);
  std::optional<std::string> sync_snapshot_locked(
      const core::CollisionWorldSnapshot& snapshot,
      bool allow_resource_io = true);
  core::CollisionResult check_locked(
      const core::CollisionQuery& query,
      const core::CollisionWorldSnapshot* snapshot,
      const core::OccupancyMapPin& occupancy_map,
      const core::CollisionCancellationToken* cancel,
      const Eigen::VectorXd& configuration);
  /// Map one query state onto this model by joint name. Equal counts never
  /// establish coordinate identity; a refusal sets a stable reason code.
  std::optional<Eigen::VectorXd> full_configuration_from_query(
      const core::CollisionQuery& query,
      std::string& error,
      std::string& reason) const;
};

}  // namespace manyforge::collision
