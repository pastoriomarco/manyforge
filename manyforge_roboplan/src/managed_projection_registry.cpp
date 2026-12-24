#include "managed_projection_registry.hpp"

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
#include <fstream>
#endif
#include <future>
#include <iostream>
#include <limits>
#include <manyforge_collision/manyforge_collision_engine.hpp>
#include <manyforge_roboplan/occupancy_mask_authority.hpp>
#include <manyforge_roboplan/retained_collision_world_publisher.hpp>
#include <manyforge_roboplan/retained_planning_model_stage.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <pthread.h>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

namespace component_manager = manyforge::component_manager;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

void Require(const bool condition, std::string path,
             const core::ProblemKind kind) {
  if (!condition) {
    throw core::ProblemError(std::move(path), kind);
  }
}

using ManagedProjectionKey = std::pair<core::CapabilityProviderBindingId,
                                       core::CapabilityProviderBindingRevision>;

#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
void AppendNativeProjectionTestTrace(const std::string &line) {
  const char *const root =
      std::getenv("MANYFORGE_NATIVE_PROJECTION_TEST_CONTROL_DIR");
  if (root == nullptr || *root == '\0') {
    return;
  }
  static std::mutex trace_mutex;
  std::lock_guard lock(trace_mutex);
  std::ofstream stream(std::filesystem::path(root) / "trace.log",
                       std::ios::binary | std::ios::app);
  Require(static_cast<bool>(stream),
          "test_trace.open", core::ProblemKind::invalid_value);
  stream << line << '\n';
  Require(static_cast<bool>(stream),
          "test_trace.write", core::ProblemKind::invalid_value);
}
#endif

class FilesystemManagedProjectionAssetSource final
    : public IManagedProjectionAssetSource {
public:
  explicit FilesystemManagedProjectionAssetSource(
      ManagedProjectionRegistryConfig config)
      : config_(std::move(config)) {}

  [[nodiscard]] ManagedProjectionCandidateInputs
  VerifyCandidate(const ManagedProjectionCandidate &candidate) const override {
    auto selected_root = config_.package_root;
    deployment::FilesystemVerifiedRetainedBundleSource selected_source(
        selected_root);
    auto bundle = selected_source.get_verified(candidate.retained_bundle_id);
    if (bundle == nullptr && !config_.program_artifact_root.empty() &&
        config_.program_artifact_root != selected_root) {
      selected_root = config_.program_artifact_root;
      deployment::FilesystemVerifiedRetainedBundleSource fallback_source(
          selected_root);
      bundle = fallback_source.get_verified(candidate.retained_bundle_id);
    }
    Require(bundle != nullptr &&
                bundle->value().cell_graph.graph_revision ==
                    candidate.graph_revision &&
                bundle->value().compiled_products.planning_collision_model ==
                    candidate.planning_collision_model,
            "native_projection.bundle", core::ProblemKind::mismatch);
    const auto &products = bundle->value().compiled_products;
    Require(products.symbol_role_maps.size() == 1U,
            "native_projection.symbol_role_maps", core::ProblemKind::cardinality);
    const deployment::FilesystemVerifiedRetainedModelMapSource map_source(
        selected_root);
    auto model_map = map_source.get_verified(deployment::RetainedModelMapQuery{
        bundle->retained_bundle_id(),
        products.symbol_role_maps.front().product_id});
    Require(model_map.has_value(),
            "native_projection.model_map", core::ProblemKind::missing);
    const deployment::FilesystemVerifiedRetainedPlanningModelSource
        planning_source(selected_root);
    auto planning_model =
        planning_source.get_verified(deployment::RetainedPlanningModelQuery{
            bundle->retained_bundle_id(),
            candidate.planning_collision_model.product_id});
    Require(planning_model.has_value(),
            "native_projection.planning_model", core::ProblemKind::missing);
    const auto started = std::chrono::steady_clock::now();
    auto stage = RetainedPlanningModelStage::create_verified(
        *planning_model, config_.execution_run_root);
    // Scene meshes are read only from the scene content root by digest; the
    // retained package root is never a scene-mesh search path.
    auto collision_model =
        collision::ManyForgeCollisionEngine::load_shared_model(
            "manyforge_managed_native_projection", stage.loader_urdf_path(),
            stage.srdf_path(), stage.package_paths(), std::string{},
            config_.scene_content_root_fd);
    core::LogLine(
        core::LogSeverity::kInfo,
        core::LogText("native projection collision model loaded: "
                      "retained_bundle=",
                      candidate.retained_bundle_id.value(), " load_ms=",
                      std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count(),
                      " (shared by every planning group)"));
    return ManagedProjectionCandidateInputs{
        std::move(bundle),
        std::move(*model_map),
        std::move(*planning_model),
        std::move(collision_model),
        std::string(stage.loader_urdf_bytes()),
        std::string(stage.srdf_bytes())};
  }

  [[nodiscard]] RetainedCollisionWorldProjector
  ConstructGroupProjector(const ManagedProjectionCandidateInputs &inputs,
                          const std::string &group) const override {
    return RetainedCollisionWorldProjector::create_verified(
        collision::ManyForgeCollisionEngine::bind_shared_model_group(
            inputs.collision_model, inputs.loader_urdf_bytes,
            inputs.srdf_bytes, group),
        *inputs.bundle, inputs.model_map, inputs.planning_model);
  }

private:
  ManagedProjectionRegistryConfig config_;
};

} // namespace

std::unique_ptr<const IManagedProjectionAssetSource>
MakeFilesystemManagedProjectionAssetSource(
    const ManagedProjectionRegistryConfig &config) {
  return std::make_unique<FilesystemManagedProjectionAssetSource>(config);
}

/// Registry of the exact native projections owned by this runtime child.
///
/// Lock order (AP-R1): the registry mutex_ is never held across a projection
/// call, a future wait, or retained-artifact/model construction. A Rebuild
/// worker owns the projection's own mutex for the whole collision-world
/// construction, so every request path resolves the exact projection handle and
/// the pending-job identity under mutex_, releases it, and only then calls into
/// the projection. Worker threads acquire no registry lock at all, so joining a
/// settled worker under mutex_ cannot deadlock, and one provider's pending job
/// can never delay another provider's submission or an ordinary health/status
/// read. Drain() takes the worker handles under mutex_ and joins them without
/// it.
class ManagedProjectionRegistry::Impl final {
public:
  Impl(ManagedProjectionRegistryConfig config,
       std::unique_ptr<const IManagedProjectionAssetSource> assets,
       RetainedPlannerSceneProjection::Clock monotonic_now_ns,
       std::function<void()> snapshot_changed)
      : config_(std::move(config)), assets_(std::move(assets)),
        clock_(std::move(monotonic_now_ns)),
        snapshot_changed_(std::move(snapshot_changed)) {
    Require(assets_ != nullptr && clock_ != nullptr,
            "registry.assets", core::ProblemKind::missing);
  }

  [[nodiscard]] component_manager::detail::NativeProjectionRpcResponse Dispatch(
      const component_manager::detail::NativeProjectionRpcRequest &request) {
    // No registry lock is taken here. Each branch below performs its own short
    // locked resolution and then runs the projection effect unlocked.
    return std::visit(
        [&](const auto &value)
            -> component_manager::detail::NativeProjectionRpcResponse {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, component_manager::detail::
                                              NativeProjectionPrepareRequest>) {
            Prepare(value);
            return component_manager::detail::NativeProjectionPrepareResult{
                value};
          } else if constexpr (std::is_same_v<
                                   T, component_manager::detail::
                                          NativeProjectionHealthQuery>) {
            return ProjectionHealth(value.execution_host_binding,
                                    value.selected_projection_revision);
          } else if constexpr (std::is_same_v<
                                   T, component_manager::detail::
                                          NativeProjectionTransactionRequest>) {
            return ApplyTransaction(value);
          } else if constexpr (std::is_same_v<
                                   T, core::NativeProjectionRebuildDTO>) {
            return BeginRebuild(value);
          } else if constexpr (std::is_same_v<
                                   T,
                                   core::NativeProjectionBootstrapRebuildDTO>) {
            return BootstrapRebuild(value);
          } else if constexpr (
              std::is_same_v<T,
                             core::NativeProjectionBootstrapStatusQueryDTO>) {
            return BootstrapStatus(value);
          } else if constexpr (std::is_same_v<
                                   T, component_manager::detail::
                                          NativeProjectionRetainRequest>) {
            auto owner = LeaseOwner(value.execution_host_binding,
                                    value.projection_lease_id);
            if (owner == nullptr) {
              owner = RevisionHandle(value.execution_host_binding,
                                     value.projection_revision);
            }
            auto retained =
                IdleHandle(value.execution_host_binding, "retain", owner)
                    ->RetainProjectionBinding(value.projection_revision,
                                             value.projection_lease_id);
            if (!retained.ok()) {
              return component_manager::detail::NativeProjectionRpcFailure{
                  retained.error()};
            }
            return component_manager::detail::NativeProjectionRetainResult{
                std::move(retained.value())};
          } else if constexpr (std::is_same_v<
                                   T, component_manager::detail::
                                          NativeProjectionReleaseRequest>) {
            auto owner = LeaseOwner(value.execution_host_binding,
                                    value.projection_lease_id);
            if (owner != nullptr) {
              IdleHandle(value.execution_host_binding, "release", owner)
                  ->ReleaseProjection(value.projection_lease_id);
            } else {
              // Release is idempotent. An absent lease must not be redirected
              // to a progressing candidate, nor acknowledge a foreign binding.
              Require(Find(value.execution_host_binding) != nullptr,
                      "release.execution_host_binding", core::ProblemKind::unknown_reference);
            }
            owner.reset();
            ReclaimRetiredProjections();
            return component_manager::detail::NativeProjectionReleaseResult{
                value.projection_lease_id};
          } else if constexpr (std::is_same_v<
                                   T, component_manager::detail::
                                          NativeProjectionSceneFrameRequest>) {
            auto resolved =
                IdleHandle(value.execution_host_binding, "frame_resolution",
                           LeaseOwner(value.execution_host_binding,
                                      value.query.projection_binding
                                          .projection_lease_id))
                    ->ResolveSceneFrame(value.query);
            if (!resolved.ok()) {
              return component_manager::detail::NativeProjectionRpcFailure{
                  resolved.error()};
            }
            return std::move(resolved.value());
          } else if constexpr (std::is_same_v<
                                   T, component_manager::detail::
                                          NativeProjectionCommitPreflightRequest>) {
            return CommitPreflight(value);
          } else {
            static_assert(
                std::is_same_v<T, component_manager::detail::
                                      NativeProjectionEffectivePolicyRequest>);
            auto projected =
                IdleHandle(value.execution_host_binding, "policy_projection",
                           PolicyHandle(value.execution_host_binding,
                                        value.logical_scene))
                    ->ProjectEffectiveCollisionPolicy(
                        value.logical_scene,
                        value.effective_policy_revision_id);
            if (!projected.ok()) {
              return component_manager::detail::NativeProjectionRpcFailure{
                  projected.error()};
            }
            return std::move(projected.value());
          }
        },
        request);
  }

  /// Called only after exact runtime installation receipts have been verified,
  /// including an empty installation. Preparing an added provider does not
  /// make it part of the predecessor's installed set, nor make it disposable.
  void ConfirmInstalledProjectionSet(const deployment::RetainedBundle &bundle) {
    std::set<ManagedProjectionKey> active_keys;
    for (const auto &provider : bundle.value().capability_provider_bindings) {
      if (core::RequiresNativeSceneProjection(
              provider.capability_id,
              provider.capability_definition_revision) &&
          std::any_of(provider.endpoint_bindings.begin(),
                      provider.endpoint_bindings.end(), [&](const auto &row) {
                        const auto *unit =
                            std::get_if<core::RuntimeUnitId>(&row.source_id);
                        return row.source_kind ==
                                   core::CapabilityEndpointSourceKind::kRuntimeUnit &&
                               unit != nullptr &&
                               unit->value() == config_.runtime_unit_id;
                      })) {
        active_keys.insert({provider.capability_provider_binding_id,
                            provider.capability_provider_binding_revision});
      }
    }
    const auto product = std::pair{bundle.retained_bundle_id(),
                                  bundle.value().cell_graph.graph_revision};
    // Installed projections own their models; preparation inputs end here.
    candidate_inputs_.Release();
    std::lock_guard lock(mutex_);
    installed_product_ = product;
    installed_provider_keys_ = std::move(active_keys);
    if (installed_provider_keys_.empty()) {
      // A no-projection installation has no Prepare requests to name it.
      prepared_product_ = product;
    }
  }

  /// Two slots per provider, not a historical model cache. A predecessor stays
  /// addressable until both its composition references and exact leases have
  /// gone. Projection reads and destruction never run under the registry lock.
  void ReclaimRetiredProjections() {
    std::vector<std::pair<ManagedProjectionKey, RegisteredProjection>> retired;
    std::vector<std::pair<ManagedProjectionKey, RegisteredProjection>> removed;
    {
      std::lock_guard lock(mutex_);
      for (const auto &entry : retired_projections_) {
        retired.push_back(entry);
      }
      if (installed_product_.has_value() &&
          prepared_product_ == installed_product_) {
        for (const auto &entry : projections_) {
          if (!installed_provider_keys_.contains(entry.first)) {
            removed.push_back(entry);
          }
        }
      }
    }
    const auto reclaim = [&](auto &slots, auto &snapshot) {
      for (auto &[key, entry] : snapshot) {
        if (WorkPendingFor(key, entry.projection) ||
            entry.projection->scene_snapshot_lease_retention_stats()
                    .retained_count != 0U) {
          continue;
        }
        std::optional<PendingRebuild> terminal;
        std::lock_guard lock(mutex_);
        const auto found = slots.find(key);
        const auto job = pending_rebuilds_.find(key);
        const bool job_owns_slot = job != pending_rebuilds_.end() &&
                                   job->second.projection == entry.projection;
        if (found != slots.end() &&
            found->second.projection == entry.projection &&
            entry.projection.use_count() == (job_owns_slot ? 3 : 2) &&
            !WorkPendingForLocked(key, entry.projection)) {
          if (job_owns_slot) {
            terminal = TakeSettledRebuildLocked(key);
          }
          // The local snapshot keeps destruction outside mutex_.
          slots.erase(found);
        }
      }
    };
    reclaim(retired_projections_, retired);
    // Provider removals/revisions are retired too; they must not accumulate
    // as an unlimited cache across repeated Deployment replacements.
    reclaim(projections_, removed);
  }

  void Drain(const std::function<void()> &joining_for_test) {
    // Request ingress is stopped before this is called, so no Rebuild is
    // accepted meanwhile and this is the sole shutdown owner. Keep the registry
    // and every active composition dependency alive until all accepted
    // projection work has finished. The exact worker handles are taken under
    // mutex_ (the retained result records stay for exact replay) and joined
    // without it: a worker whose result is already set may still be unwinding.
    std::vector<std::thread> workers;
    {
      std::lock_guard lock(mutex_);
      workers.reserve(pending_rebuilds_.size());
      for (auto &[_, pending] : pending_rebuilds_) {
        if (pending.worker.thread.joinable()) {
          workers.push_back(std::move(pending.worker.thread));
        }
      }
    }
    if (joining_for_test) {
      joining_for_test();
    }
    for (auto &worker : workers) {
      worker.join();
    }
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection>
  FindActiveProjection(
      const core::ProjectionRevisionDTO &expected,
      const core::ProjectionExecutionHostBindingDTO &binding) const {
    const auto projection = FindRevision(binding, expected);
    if (projection == nullptr || WorkPendingFor(Key(binding), projection)) {
      return nullptr;
    }
    const auto inventory = projection->current_scene_snapshot_lease_inventory();
    return inventory.has_value() &&
                   inventory->projection_binding.projection_revision == expected
               ? projection
               : nullptr;
  }

  [[nodiscard]] std::optional<core::ProjectionRevisionDTO>
  FindCurrentProjectionRevision(
      const core::ProjectionRevisionDTO &expected,
      const core::ProjectionExecutionHostBindingDTO &binding) const {
    const auto handle = FindRevision(binding, expected);
    if (handle == nullptr || WorkPendingFor(Key(binding), handle)) {
      return std::nullopt;
    }
    const auto inventory = handle->current_scene_snapshot_lease_inventory();
    if (!inventory.has_value()) {
      return std::nullopt;
    }
    const auto &projection = inventory->projection_binding.projection_revision;
    if (!projection.valid() ||
        projection.retained_bundle_id != expected.retained_bundle_id ||
        projection.graph_revision != expected.graph_revision ||
        projection.scene_revision.scene_id !=
            expected.scene_revision.scene_id ||
        !handle->ProjectionHealth().healthy_for_target(projection)) {
      return std::nullopt;
    }
    return projection;
  }

  /// The projections a committed Load installs into (one per command-capable
  /// provider of this runtime unit), each healthy for `expected`; `set`
  /// names the step in a refusal. Nothing is changed.
  [[nodiscard]] std::vector<std::pair<core::ProjectionExecutionHostBindingDTO,
                                      std::shared_ptr<RetainedPlannerSceneProjection>>>
  RequiredProjections(const deployment::RetainedBundle &bundle,
                      const core::ProjectionRevisionDTO &expected, const std::string_view set) {
    // Required handles are resolved under mutex_; the stale-row validation and
    // the resolver installation itself run afterwards, so a provider whose
    // worker holds the projection mutex cannot block this composition step.
    std::set<ManagedProjectionKey> required_keys;
    std::vector<std::pair<core::ProjectionExecutionHostBindingDTO,
                          std::shared_ptr<RetainedPlannerSceneProjection>>>
        required;
    {
      std::lock_guard lock(mutex_);
      for (const auto &provider :
           bundle.value().capability_provider_bindings) {
        if (!core::RequiresNativeSceneProjection(
                provider.capability_id,
                provider.capability_definition_revision)) {
          continue;
        }
        std::set<core::RuntimeUnitId> runtime_sources;
        for (const auto &endpoint : provider.endpoint_bindings) {
          if (endpoint.source_kind !=
              core::CapabilityEndpointSourceKind::kRuntimeUnit) {
            continue;
          }
          const auto *runtime_unit =
              std::get_if<core::RuntimeUnitId>(&endpoint.source_id);
          Require(runtime_unit != nullptr && !runtime_unit->empty(),
                  "native_projection.runtime_endpoint", core::ProblemKind::invalid_value);
          runtime_sources.insert(*runtime_unit);
        }
        Require(runtime_sources.size() == 1U,
                "native_projection.runtime_unit", core::ProblemKind::cardinality);
        if (runtime_sources.begin()->value() != config_.runtime_unit_id) {
          continue;
        }

        const ManagedProjectionKey key{
            provider.capability_provider_binding_id,
            provider.capability_provider_binding_revision};
        Require(required_keys.insert(key).second,
                "native_projection.provider_binding", core::ProblemKind::duplicate);
        const core::ProjectionExecutionHostBindingDTO expected_binding{
            provider.capability_provider_binding_id,
            provider.capability_provider_binding_revision,
            core::RuntimeUnitId(config_.runtime_unit_id),
            core::RuntimeEpoch(config_.runtime_epoch)};
        const auto projection = FindRevisionLocked(expected_binding, expected);
        Require(projection != nullptr,
                std::string(set) + ".projection", core::ProblemKind::unknown_reference);
        Require(!WorkPendingForLocked(key, projection),
                std::string(set) + ".work", core::ProblemKind::not_allowed);
        required.emplace_back(expected_binding, projection);
      }
    }
    Require(!required.empty(),
            std::string(set) + ".projection", core::ProblemKind::empty);

    for (const auto &[binding, projection] : required) {
      const auto health = projection->ProjectionHealth();
      Require(health.execution_host_binding == binding &&
                  health.healthy_for_identity(expected),
              std::string(set) + ".health", core::ProblemKind::stale);
    }
    return required;
  }

  void InstallActiveFrameResolverSet(
      const deployment::RetainedBundle &bundle,
      const core::ProjectionRevisionDTO &expected,
      std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver) {
    Require(expected.valid() && frame_resolver != nullptr &&
                frame_resolver->matches_structural_revision(
                    expected.retained_bundle_id, expected.graph_revision) &&
                bundle.retained_bundle_id() == expected.retained_bundle_id &&
                bundle.value().cell_graph.graph_revision ==
                    expected.graph_revision,
            "frame_resolver_set", core::ProblemKind::mismatch);
    const auto required = RequiredProjections(bundle, expected, "frame_resolver_set");
    for (const auto &[_, projection] : required) {
      auto installed =
          projection->InstallActiveFrameResolver(expected, frame_resolver);
      if (!installed.ok()) {
        throw core::TypedError(installed.error());
      }
    }
  }

  ManagedProjectionRegistry::OccupancyMapInstall InstallOccupancyMapSet(
      const deployment::RetainedBundle &bundle, const core::ProjectionRevisionDTO &expected,
      ProjectionOccupancyMapBinding binding) {
    Require(expected.valid() && bundle.retained_bundle_id() == expected.retained_bundle_id &&
                bundle.value().cell_graph.graph_revision == expected.graph_revision,
            "occupancy_map_set", core::ProblemKind::mismatch);
    // Every projection is resolved and checked before any changes: a refusal
    // leaves every live projection as it was.
    auto required = RequiredProjections(bundle, expected, "occupancy_map_set");
    ManagedProjectionRegistry::OccupancyMapInstall result;
    result.installed.reserve(required.size());
    result.replaced.reserve(required.size());
    for (auto &row : required) result.installed.push_back(std::move(row.second));
    // The first required projection is the cell's designated mask builder;
    // the others carry the map's body only. Designated before any install
    // stages work: a builder pass that runs between the installs (woken by
    // a scene change) and finds the staged mask is already the designated
    // one, so its submission is never ignored and lost.
    if (binding.mask_authority)
      result.displaced_wake =
          binding.mask_authority->Designate(result.installed.front()->collision_build_wake());
    for (std::size_t index = 0U; index != result.installed.size(); ++index) {
      ProjectionOccupancyMapBinding each{binding.map, nullptr, nullptr};
      if (index == 0U) {
        each.mask_authority = binding.mask_authority;
        each.mask_builder = binding.mask_builder;
      }
      result.replaced.push_back(result.installed[index]->InstallOccupancyMap(std::move(each)));
    }
    return result;
  }

private:
  struct JobProgress final {
    JobProgress(std::string operation_value,
                core::ProjectionExecutionHostBindingDTO binding_value,
                std::string initial_milestone,
                RetainedPlannerSceneProjection::Clock clock_value,
                std::string *initial_line)
        : operation(std::move(operation_value)),
          binding(std::move(binding_value)), clock(std::move(clock_value)),
          started_at_ns(clock()), last_progress_at_ns(started_at_ns) {
      Advance(std::move(initial_milestone), initial_line);
    }

    // With `deferred_line`, the line is returned there for the caller to
    // print after its own lock instead of being printed here. The line is
    // built under this progress lock and printed after it is released.
    void Advance(std::string next_milestone,
                 std::string *deferred_line = nullptr) {
      std::string line;
#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
      std::string trace;
#endif
      {
        std::lock_guard lock(mutex);
        const auto now = clock();
        const auto since_start = (now - started_at_ns) / 1'000'000;
        const auto since_last = (now - last_progress_at_ns) / 1'000'000;
        milestone = std::move(next_milestone);
        ++sequence;
        last_progress_at_ns = now;
        line = core::LogText("native projection job progress: operation=",
                             operation, " provider=",
                             binding.provider_binding_id.value(),
                             " milestone=", milestone, " sequence=", sequence,
                             " elapsed_ms=", since_start,
                             " since_last_progress_ms=", since_last);
#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
        trace = "progress " + operation + " " +
                binding.provider_binding_id.value() + " " +
                std::to_string(sequence) + " " + milestone;
#endif
      }
      if (deferred_line != nullptr)
        *deferred_line = std::move(line);
      else
        core::LogLine(core::LogSeverity::kInfo, line);
#if defined(MANYFORGE_ENABLE_NATIVE_PROJECTION_CONSTRUCTION_TEST_BOUNDARY)
      AppendNativeProjectionTestTrace(trace);
#endif
    }

    std::string operation;
    core::ProjectionExecutionHostBindingDTO binding;
    RetainedPlannerSceneProjection::Clock clock;
    std::int64_t started_at_ns;
    std::int64_t last_progress_at_ns;
    std::uint64_t sequence{};
    std::string milestone;
    std::mutex mutex;
  };

  struct JoinedWorker final {
    std::thread thread;

    JoinedWorker() = default;
    explicit JoinedWorker(std::thread value) : thread(std::move(value)) {}
    JoinedWorker(JoinedWorker &&) noexcept = default;
    JoinedWorker &operator=(JoinedWorker &&) noexcept = default;
    JoinedWorker(const JoinedWorker &) = delete;
    JoinedWorker &operator=(const JoinedWorker &) = delete;
    ~JoinedWorker() { join(); }

    void join() {
      if (thread.joinable()) {
        thread.join();
      }
    }
  };

  struct PendingRebuild final {
    core::NativeProjectionRebuildDTO request;
    core::ProjectionHealthDTO accepted_health;
    std::shared_future<core::ProjectionCommitResultDTO> result;
    std::shared_ptr<JobProgress> progress;
    std::shared_ptr<RetainedPlannerSceneProjection> projection;
    std::vector<core::ProjectionLeaseId> retained_lease_ids;
    JoinedWorker worker;
  };

  struct PreparedIdentity final {
    core::RetainedBundleId retained_bundle_id;
    core::GraphRevision graph_revision;
    core::RetainedProductDTO planning_collision_model;
  };

  struct RegisteredProjection final {
    /// One immutable retained model under its exact provider/runtime binding.
    /// Candidate staging may keep its predecessor under the same binding;
    /// revision and lease selectors, never the provider key alone, choose the
    /// owner for revision-bearing requests.
    core::ProjectionExecutionHostBindingDTO binding;
    std::shared_ptr<RetainedPlannerSceneProjection> projection;
    PreparedIdentity identity;
  };

  template <typename Value>
  [[nodiscard]] static bool Settled(
      const std::shared_future<Value> &future) {
    // A zero-timeout poll is a state read, not a wait: it never parks the
    // request strand on projection work.
    return future.valid() && future.wait_for(std::chrono::seconds::zero()) ==
                                 std::future_status::ready;
  }

  template <typename Value>
  [[nodiscard]] static std::optional<Value> ReadSettled(
      const std::shared_future<Value> &future) {
    try {
      return future.get();
    } catch (...) {
      // A worker that terminated abnormally still has exactly one outcome to
      // report; the caller turns the absence into the typed uncertain result.
      return std::nullopt;
    }
  }

  [[nodiscard]] bool WorkPendingLocked(const ManagedProjectionKey &key) const {
    const auto rebuild = pending_rebuilds_.find(key);
    return rebuild != pending_rebuilds_.end() &&
           !Settled(rebuild->second.result);
  }

  [[nodiscard]] bool WorkPending(const ManagedProjectionKey &key) const {
    std::lock_guard lock(mutex_);
    return WorkPendingLocked(key);
  }

  [[nodiscard]] bool WorkPendingForLocked(
      const ManagedProjectionKey &key,
      const std::shared_ptr<RetainedPlannerSceneProjection> &projection) const {
    const auto found = pending_rebuilds_.find(key);
    return found != pending_rebuilds_.end() &&
           found->second.projection == projection &&
           !Settled(found->second.result);
  }

  [[nodiscard]] bool WorkPendingFor(
      const ManagedProjectionKey &key,
      const std::shared_ptr<RetainedPlannerSceneProjection> &projection) const {
    std::lock_guard lock(mutex_);
    return WorkPendingForLocked(key, projection);
  }

  /// Health captured for the job currently owned by this provider, if any.
  /// Pending work must be observed as pending predecessor health rather than
  /// by acquiring the mutex of the projection its worker is holding.
  [[nodiscard]] std::optional<core::ProjectionHealthDTO>
  CapturedJobHealthLocked(
      const ManagedProjectionKey &key,
      const std::shared_ptr<RetainedPlannerSceneProjection> &projection =
          nullptr) const {
    const auto rebuild = pending_rebuilds_.find(key);
    if (rebuild != pending_rebuilds_.end() &&
        !Settled(rebuild->second.result) &&
        (projection == nullptr || rebuild->second.projection == projection)) {
      return rebuild->second.accepted_health;
    }
    return std::nullopt;
  }

  /// One stable terminal result per retained job. An abnormal worker
  /// termination becomes the existing typed uncertain contract, carrying the
  /// operation and provider identity needed to reconcile a lost response.
  [[nodiscard]] static core::ProjectionCommitResultDTO RebuildOutcome(
      const PendingRebuild &job) {
    if (const auto settled = ReadSettled(job.result); settled.has_value()) {
      return *settled;
    }
    return UncertainRebuild(
        job.request, job.accepted_health,
        core::MakeError("native_projection_rebuild_aborted"));
  }
  [[nodiscard]] static core::ErrorDTO WorkerFailure(
      const std::string_view operation,
      const core::ProjectionExecutionHostBindingDTO &binding,
      const core::ErrorReason reason,
      std::optional<core::ErrorDTO> cause = std::nullopt) {
    link::ErrorDetailsApplyT details;
    details.operation = std::string(operation);
    details.provider_binding_id = binding.provider_binding_id.value();
    auto error = core::MakeError("projection_state_uncertain", reason,
                                 std::move(details));
    if (cause.has_value()) core::SetCause(error, std::move(*cause));
    return error;
  }

  /// Forces only the state needed to say "candidate readiness is not proven".
  /// Observed revisions are left untouched: an exception alone does not prove
  /// that an effect rolled back.
  [[nodiscard]] static core::ProjectionHealthDTO UncertainHealth(
      core::ProjectionHealthDTO health, const core::ErrorDTO &failure) {
    if (health.state != core::ProjectionHealthState::kDesynchronized) {
      health.state = core::ProjectionHealthState::kUnavailable;
    }
    health.error = failure;
    return health;
  }

  [[nodiscard]] static core::ProjectionCommitResultDTO UncertainRebuild(
      const core::NativeProjectionRebuildDTO &request,
      core::ProjectionHealthDTO health, const core::ErrorDTO &failure) {
    auto uncertain = UncertainHealth(std::move(health), failure);
    return core::ProjectionCommitResultDTO{
        std::nullopt,
        request.target_projection_revision,
        core::ProjectionCommitResultStateDTO::kFailedProjectionUncertain,
        std::nullopt,
        uncertain.native_projection_generation,
        false,
        std::move(uncertain),
        failure};
  }

  /// Takes one settled Rebuild worker result without waiting.
  [[nodiscard]] std::optional<PendingRebuild> TakeSettledRebuildLocked(
      const ManagedProjectionKey &key) {
    const auto rebuild = pending_rebuilds_.find(key);
    if (rebuild == pending_rebuilds_.end() ||
        !Settled(rebuild->second.result)) {
      return std::nullopt;
    }
    auto taken = std::make_optional(std::move(rebuild->second));
    pending_rebuilds_.erase(rebuild);
    return taken;
  }

  [[nodiscard]] std::vector<
      std::pair<ManagedProjectionKey, RegisteredProjection>>
  Registered() const {
    std::lock_guard lock(mutex_);
    std::vector<std::pair<ManagedProjectionKey, RegisteredProjection>>
        registered;
    registered.reserve(projections_.size());
    for (const auto &[key, entry] : projections_) {
      registered.emplace_back(key, entry);
    }
    return registered;
  }

  [[nodiscard]] static ManagedProjectionKey
  Key(const core::ProjectionExecutionHostBindingDTO &binding) {
    return {binding.provider_binding_id, binding.provider_binding_revision};
  }

  void RequireLocalBinding(
      const core::ProjectionExecutionHostBindingDTO &binding) const {
    Require(binding.valid() &&
                binding.runtime_unit_id.value() == config_.runtime_unit_id &&
                binding.runtime_epoch.value() == config_.runtime_epoch,
            "native_projection.request.execution_host_binding", core::ProblemKind::mismatch);
  }

  /// Resolves the exact projection for one complete local binding. The whole
  /// binding, runtime unit and epoch included, is validated here, before any
  /// caller reaches a pending-map fast path, and the projection's own mutex is
  /// never acquired while the registry mutex is held.
  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection>
  Find(const core::ProjectionExecutionHostBindingDTO &binding) const {
    RequireLocalBinding(binding);
    std::lock_guard lock(mutex_);
    const auto found = projections_.find(Key(binding));
    if (found == projections_.end() || found->second.projection == nullptr ||
        found->second.binding != binding) {
      return nullptr;
    }
    return found->second.projection;
  }

  [[nodiscard]] std::vector<RegisteredProjection> OwnedProjections(
      const core::ProjectionExecutionHostBindingDTO &binding) const {
    RequireLocalBinding(binding);
    std::lock_guard lock(mutex_);
    std::vector<RegisteredProjection> result;
    for (const auto *slots : {&projections_, &retired_projections_}) {
      const auto found = slots->find(Key(binding));
      if (found != slots->end() && found->second.binding == binding) {
        result.push_back(found->second);
      }
    }
    return result;
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection> FindRevision(
      const core::ProjectionExecutionHostBindingDTO &binding,
      const core::ProjectionRevisionDTO &revision) const {
    RequireLocalBinding(binding);
    std::lock_guard lock(mutex_);
    return FindRevisionLocked(binding, revision);
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection>
  FindRevisionLocked(const core::ProjectionExecutionHostBindingDTO &binding,
                     const core::ProjectionRevisionDTO &revision) const {
    for (const auto *slots : {&projections_, &retired_projections_}) {
      const auto found = slots->find(Key(binding));
      if (found != slots->end() && found->second.binding == binding &&
          found->second.identity.retained_bundle_id ==
              revision.retained_bundle_id &&
          found->second.identity.graph_revision == revision.graph_revision) {
        return found->second.projection;
      }
    }
    return nullptr;
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection> RevisionHandle(
      const core::ProjectionExecutionHostBindingDTO &binding,
      const core::ProjectionRevisionDTO &revision) const {
    auto projection = FindRevision(binding, revision);
    Require(projection != nullptr,
            "native_projection.request.retained_model", core::ProblemKind::unknown_reference);
    return projection;
  }

  /// Release has no revision selector. Resolve its actual retained lease owner,
  /// without a second lease database or interpreting an ID as the latest model.
  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection> LeaseOwner(
      const core::ProjectionExecutionHostBindingDTO &binding,
      const core::ProjectionLeaseId &lease_id) const {
    std::shared_ptr<RetainedPlannerSceneProjection> owner;
    for (const auto &entry : OwnedProjections(binding)) {
      std::optional<std::vector<core::ProjectionLeaseId>> pending_leases;
      {
        std::lock_guard lock(mutex_);
        const auto job = pending_rebuilds_.find(Key(binding));
        if (job != pending_rebuilds_.end() &&
            job->second.projection == entry.projection &&
            !Settled(job->second.result)) {
          pending_leases = job->second.retained_lease_ids;
        }
      }
      const auto ids = pending_leases.has_value()
                           ? std::move(*pending_leases)
                           : entry.projection->scene_snapshot_lease_retention_stats()
                                 .retained_ids_oldest_first;
      if (std::find(ids.begin(), ids.end(), lease_id) != ids.end()) {
        Require(owner == nullptr,
                "native_projection.lease.owner", core::ProblemKind::ambiguous_reference);
        owner = entry.projection;
      }
    }
    return owner;
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection> PolicyHandle(
      const core::ProjectionExecutionHostBindingDTO &binding,
      const core::LogicalSceneSnapshotDTO &scene) const {
    std::shared_ptr<RetainedPlannerSceneProjection> owner;
    for (const auto &entry : OwnedProjections(binding)) {
      if (WorkPendingFor(Key(binding), entry.projection)) {
        continue;
      }
      const auto snapshot = entry.projection->logical_snapshot();
      if (snapshot != nullptr && *snapshot == scene) {
        Require(owner == nullptr,
                "native_projection.scene.owner", core::ProblemKind::ambiguous_reference);
        owner = entry.projection;
      }
    }
    // Preserve the projection's existing typed refusal for an unknown Scene.
    return owner != nullptr ? owner : Handle(binding);
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection>
  Handle(const core::ProjectionExecutionHostBindingDTO &binding) const {
    auto projection = Find(binding);
    Require(projection != nullptr,
            "native_projection.request.binding", core::ProblemKind::unknown_reference);
    return projection;
  }

  [[nodiscard]] std::shared_ptr<RetainedPlannerSceneProjection> IdleHandle(
      const core::ProjectionExecutionHostBindingDTO &binding,
      const std::string_view operation,
      std::shared_ptr<RetainedPlannerSceneProjection> projection = nullptr) const {
    // Resolve the complete binding first. Only then may a pending job reject a
    // direct operation; a foreign epoch must never learn or steer local work.
    if (projection == nullptr) {
      projection = Handle(binding);
    }
    std::lock_guard lock(mutex_);
    Require(!WorkPendingForLocked(Key(binding), projection),
            "native_projection." + std::string(operation),
            core::ProblemKind::not_allowed);
    return projection;
  }

  [[nodiscard]] static core::ErrorDTO PendingOperationError(
      const std::string_view operation,
      const core::ProjectionExecutionHostBindingDTO &binding,
      const core::ErrorReason reason) {
    link::ErrorDetailsApplyT details;
    details.operation = std::string(operation);
    details.provider_binding_id = binding.provider_binding_id.value();
    return core::MakeError("projection_state_uncertain", reason,
                           std::move(details));
  }

  static void
  NotifySnapshotChanged(const std::function<void()> &notify) noexcept {
    if (notify) {
      try {
        notify();
      } catch (...) {
        // Notification cannot change a completed projection result.
      }
    }
  }

  [[nodiscard]] core::ProjectionCommitResultDTO ApplyTransaction(
      const component_manager::detail::NativeProjectionTransactionRequest
          &request) {
    Require(request.valid(), "native_projection.transaction", core::ProblemKind::invalid_value);
    auto projection = RevisionHandle(
        request.execution_host_binding,
        request.transaction.prior_projection_revision);
    std::optional<core::ProjectionHealthDTO> pending;
    {
      std::lock_guard lock(mutex_);
      pending = CapturedJobHealthLocked(Key(request.execution_host_binding),
                                       projection);
    }
    if (!pending.has_value()) {
      const auto before = projection->logical_snapshot();
      auto result = projection->ApplyTransaction(request.transaction);
      if (result.result == core::ProjectionCommitResultStateDTO::kCommitted &&
          before != projection->logical_snapshot()) {
        NotifySnapshotChanged(snapshot_changed_);
      }
      return result;
    }
    const auto failure = PendingOperationError(
        "transaction", request.execution_host_binding,
        core::ErrorReason::native_projection_transaction_progressing);
    auto uncertain = UncertainHealth(*pending, failure);
    core::ProjectionCommitResultDTO result{
        request.transaction.transaction_sequence,
        request.transaction.proposed_projection_revision,
        core::ProjectionCommitResultStateDTO::kFailedProjectionUncertain,
        std::nullopt,
        uncertain.native_projection_generation,
        false,
        std::move(uncertain),
        failure,
    };
    Require(result.presence_valid(),
            "native_projection.transaction.result", core::ProblemKind::invalid_value);
    return result;
  }

  [[nodiscard]] core::NativeProjectionBootstrapRebuildResultDTO
  BootstrapRebuild(const core::NativeProjectionBootstrapRebuildDTO &request) {
    Require(request.valid(), "native_projection.bootstrap_rebuild", core::ProblemKind::invalid_value);
    auto projection = RevisionHandle(request.execution_host_binding,
                                     request.canonical_empty_target);
    std::optional<core::ProjectionHealthDTO> pending;
    {
      std::lock_guard lock(mutex_);
      pending = CapturedJobHealthLocked(Key(request.execution_host_binding),
                                       projection);
    }
    if (!pending.has_value()) {
      const auto before = projection->logical_snapshot();
      auto result = projection->RebuildBootstrapProjection(request);
      if (result.state ==
              core::NativeProjectionBootstrapRebuildState::kRebuilt &&
          before != projection->logical_snapshot()) {
        NotifySnapshotChanged(snapshot_changed_);
      }
      return result;
    }
    const auto failure = PendingOperationError(
        "bootstrap_rebuild", request.execution_host_binding,
        core::ErrorReason::native_projection_bootstrap_rebuild_progressing);
    core::NativeProjectionBootstrapRebuildResultDTO result{
        request.bootstrap_id,
        request.bootstrap_generation,
        request.execution_host_binding,
        request.canonical_empty_target,
        request.planning_collision_model,
        request.initialized_logical_scene,
        core::NativeProjectionBootstrapRebuildState::
            kFailedProjectionUncertain,
        std::nullopt,
        pending->native_projection_generation,
        pending->projection_content_digest,
        *pending,
        failure,
    };
    Require(result.presence_valid(),
            "native_projection.bootstrap_rebuild.result", core::ProblemKind::invalid_value);
    return result;
  }

  [[nodiscard]] core::NativeProjectionBootstrapStatusDTO BootstrapStatus(
      const core::NativeProjectionBootstrapStatusQueryDTO &query) {
    Require(query.valid(), "native_projection.bootstrap_status", core::ProblemKind::invalid_value);
    auto projection = RevisionHandle(query.execution_host_binding,
                                     query.canonical_empty_target);
    std::optional<core::ProjectionHealthDTO> pending;
    {
      std::lock_guard lock(mutex_);
      pending = CapturedJobHealthLocked(Key(query.execution_host_binding),
                                       projection);
    }
    if (!pending.has_value()) {
      return projection->BootstrapProjectionStatus(query);
    }
    const auto failure = PendingOperationError(
        "bootstrap_status", query.execution_host_binding,
        core::ErrorReason::native_projection_bootstrap_status_progressing);
    core::NativeProjectionBootstrapStatusDTO result{
        query.bootstrap_id,
        query.bootstrap_generation,
        query.execution_host_binding,
        query.canonical_empty_target,
        core::NativeProjectionBootstrapStatusState::
            kFailedProjectionUncertain,
        std::nullopt,
        pending->native_projection_generation,
        pending->projection_content_digest,
        *pending,
        failure,
    };
    Require(result.presence_valid(),
            "native_projection.bootstrap_status.result", core::ProblemKind::invalid_value);
    return result;
  }

  /// Accepts one exact recovery Rebuild for one provider.
  [[nodiscard]] core::ProjectionCommitResultDTO
  BeginRebuild(const core::NativeProjectionRebuildDTO &request) {
    Require(request.valid(), "native_projection.rebuild.request", core::ProblemKind::invalid_value);
    const auto &binding = request.expected_execution_host_binding;
    auto projection = RevisionHandle(binding, request.target_projection_revision);
    const auto key = Key(binding);
    std::optional<PendingRebuild> superseded_rebuild;
    {
      std::lock_guard lock(mutex_);
      // Exact replay observes its already-retained Rebuild.
      if (const auto pending = pending_rebuilds_.find(key);
          pending != pending_rebuilds_.end() &&
          pending->second.request == request) {
        if (!Settled(pending->second.result)) {
          return AcceptedRebuild(request, pending->second.accepted_health);
        }
        return RebuildOutcome(pending->second);
      }
      if (const auto pending = pending_rebuilds_.find(key);
          pending != pending_rebuilds_.end()) {
        if (!Settled(pending->second.result)) {
          throw core::ProblemError("native_projection.rebuild", core::ProblemKind::not_allowed);
        }
        // A recovery for a different target supersedes the retained record so
        // the retry can run; the projection still refuses an unnecessary or
        // mismatched rebuild with its own typed result.
        superseded_rebuild = TakeSettledRebuildLocked(key);
      }
    }

    auto accepted_health = projection->ProjectionHealth();
    if (accepted_health.state == core::ProjectionHealthState::kHealthy) {
      // An exact healthy target is an idempotent terminal replay; a different
      // healthy target is a proven recovery conflict. Neither needs a worker.
      const auto before = projection->logical_snapshot();
      auto result = projection->RebuildProjection(request);
      if (result.result == core::ProjectionCommitResultStateDTO::kCommitted &&
          before != projection->logical_snapshot()) {
        NotifySnapshotChanged(snapshot_changed_);
      }
      return result;
    }
    accepted_health.state = core::ProjectionHealthState::kRebuilding;
    accepted_health.active_projection_revision = std::nullopt;
    accepted_health.error = std::nullopt;
    if (accepted_health.source_sequence !=
        std::numeric_limits<std::uint64_t>::max()) {
      ++accepted_health.source_sequence;
    }
    const auto accepted = AcceptedRebuild(request, accepted_health);
    auto retained_lease_ids = projection->scene_snapshot_lease_retention_stats()
                                  .retained_ids_oldest_first;
    // The job's first progress line, printed after mutex_ is released (also
    // when starting the worker fails after the line was made).
    std::string input_ready_line;
    try {
      std::lock_guard lock(mutex_);
      StartRebuildLocked(key, request, accepted.resulting_health, projection,
                         std::move(retained_lease_ids), input_ready_line);
    } catch (...) {
      if (!input_ready_line.empty())
        core::LogLine(core::LogSeverity::kInfo, input_ready_line);
      throw;
    }
    if (!input_ready_line.empty())
      core::LogLine(core::LogSeverity::kInfo, input_ready_line);
    return accepted;
  }

  /// Registers one Rebuild job and starts its single worker. Callers hold
  /// mutex_ and print `input_ready_line` after releasing it.
  void StartRebuildLocked(
      const ManagedProjectionKey &key,
      const core::NativeProjectionRebuildDTO &request,
      const core::ProjectionHealthDTO &accepted_health,
      const std::shared_ptr<RetainedPlannerSceneProjection> &projection,
      std::vector<core::ProjectionLeaseId> retained_lease_ids,
      std::string &input_ready_line) {
    auto job = std::make_shared<
        std::promise<core::ProjectionCommitResultDTO>>();
    auto result = job->get_future().share();
    const auto binding = request.expected_execution_host_binding;
    auto progress =
        std::make_shared<JobProgress>("rebuild", binding, "input_ready",
                                      clock_, &input_ready_line);
    const auto [inserted, unique] = pending_rebuilds_.emplace(
        key, PendingRebuild{request, accepted_health, result, progress, projection,
                            std::move(retained_lease_ids),
                            JoinedWorker{}});
    Require(unique, "native_projection.rebuild.registration", core::ProblemKind::duplicate);
    try {
      inserted->second.worker = JoinedWorker{std::thread(
          [job, projection, request, binding,
           snapshot_changed = snapshot_changed_, progress = std::move(progress)]() {
            static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_proj_rebuild"));
            try {
              progress->Advance("collision_world_construction");
              const auto before = projection->logical_snapshot();
              auto outcome = projection->RebuildProjection(request);
              if (outcome.result ==
                      core::ProjectionCommitResultStateDTO::kCommitted &&
                  before != projection->logical_snapshot()) {
                NotifySnapshotChanged(snapshot_changed);
              }
              progress->Advance(
                  outcome.result ==
                          core::ProjectionCommitResultStateDTO::kCommitted
                      ? "prepared_publication"
                      : "terminal_result");
              job->set_value(std::move(outcome));
            } catch (const std::exception &error) {
              progress->Advance("worker_failed");
              job->set_value(UncertainRebuild(
                  request, ObservedHealth(projection, binding),
                  WorkerFailure(
                      "rebuild", binding,
                      core::ErrorReason::native_projection_rebuild_worker_failed,
                      core::CauseOf(
                          error, "projection_state_uncertain", "kernel",
                          core::ErrorReason::
                              native_projection_rebuild_worker_failed))));
            } catch (...) {
              progress->Advance("worker_failed");
              job->set_value(UncertainRebuild(
                  request, ObservedHealth(projection, binding),
                  WorkerFailure(
                      "rebuild", binding,
                      core::ErrorReason::native_projection_rebuild_worker_failed)));
            }
          })};
    } catch (...) {
      pending_rebuilds_.erase(key);
      throw;
    }
  }

  [[nodiscard]] static core::ProjectionHealthDTO ObservedHealth(
      const std::shared_ptr<RetainedPlannerSceneProjection> &projection,
      const core::ProjectionExecutionHostBindingDTO &binding) {
    try {
      return projection->ProjectionHealth();
    } catch (...) {
      return core::ProjectionHealthDTO{binding, 1U,
                                       core::ProjectionHealthState::
                                           kUnavailable,
                                       std::nullopt, std::nullopt, std::nullopt,
                                       std::nullopt};
    }
  }

  [[nodiscard]] static core::ProjectionCommitResultDTO AcceptedRebuild(
      const core::NativeProjectionRebuildDTO &request,
      const core::ProjectionHealthDTO &health) {
    core::ProjectionCommitResultDTO accepted{
        std::nullopt,
        request.target_projection_revision,
        core::ProjectionCommitResultStateDTO::kAccepted,
        std::nullopt,
        health.native_projection_generation,
        false,
        health,
        std::nullopt,
    };
    Require(accepted.presence_valid(),
            "native_projection.rebuild.result", core::ProblemKind::invalid_value);
    return accepted;
  }

  /// Observes current health when no selector is supplied, or the exact
  /// retained model when selected. A missing selected model never falls back
  /// to the current binding slot.
  ///
  /// While a job runs, the answer is the predecessor health captured at
  /// acceptance plus the truthful statement that the job is unsettled; the
  /// captured row never proves candidate readiness. A retained job whose
  /// terminal result reported an uncertain effect keeps reporting that result
  /// instead of reverting to the predecessor row after one read.
  [[nodiscard]] core::ProjectionHealthDTO ProjectionHealth(
      const core::ProjectionExecutionHostBindingDTO &binding,
      const std::optional<core::ProjectionRevisionDTO> &selected_revision) {
    auto projection = selected_revision.has_value()
                          ? RevisionHandle(binding, *selected_revision)
                          : Find(binding);
    const auto key = Key(binding);
    std::optional<core::ProjectionHealthDTO> captured;
    std::optional<core::ProjectionHealthDTO> terminal;
    {
      std::lock_guard lock(mutex_);
      Require(projection != nullptr,
              "native_projection.request.binding", core::ProblemKind::unknown_reference);
      if (const auto pending = CapturedJobHealthLocked(key, projection);
          pending.has_value()) {
        captured = pending;
      }
      if (!captured.has_value() && !terminal.has_value()) {
        if (const auto rebuild = pending_rebuilds_.find(key);
            rebuild != pending_rebuilds_.end() &&
            rebuild->second.projection == projection) {
          const auto outcome = RebuildOutcome(rebuild->second);
          if (outcome.result == core::ProjectionCommitResultStateDTO::
                                    kFailedProjectionUncertain) {
            terminal = outcome.resulting_health;
          }
        }
      }
    }
    if (captured.has_value()) {
      return *captured;
    }
    if (terminal.has_value()) {
      return *terminal;
    }
    return projection->ProjectionHealth();
  }

  /// The health exactly as a selected health query, plus the transaction
  /// candidate's effective policy when that health is at its predecessor.
  [[nodiscard]] component_manager::detail::NativeProjectionCommitPreflightResult
  CommitPreflight(
      const component_manager::detail::NativeProjectionCommitPreflightRequest
          &request) {
    Require(request.valid(), "native_projection.commit_preflight", core::ProblemKind::invalid_value);
    component_manager::detail::NativeProjectionCommitPreflightResult result{
        ProjectionHealth(request.execution_host_binding,
                         request.selected_projection_revision)};
    if (!request.transaction.has_value() ||
        !result.health.healthy_for_target(
            request.transaction->prior_projection_revision)) {
      return result;
    }
    auto policy =
        IdleHandle(request.execution_host_binding, "policy_projection",
                   RevisionHandle(request.execution_host_binding,
                                  request.selected_projection_revision))
            ->CommitCandidatePolicy(*request.transaction);
    if (policy.has_value()) {
      if (policy->ok()) {
        result.effective_policy = std::move(policy->value());
      } else {
        result.effective_policy = policy->error();
      }
    }
    return result;
  }

  [[nodiscard]] const core::CapabilityProviderBindingDTO &
  RequireProviderBinding(
      const deployment::RetainedBundle &bundle,
      const core::ProjectionExecutionHostBindingDTO &runtime_binding) const {
    const auto &bindings = bundle.value().capability_provider_bindings;
    const auto found = std::find_if(
        bindings.begin(), bindings.end(), [&](const auto &candidate) {
          return candidate.capability_provider_binding_id ==
                     runtime_binding.provider_binding_id &&
                 candidate.capability_provider_binding_revision ==
                     runtime_binding.provider_binding_revision;
        });
    Require(
        found != bindings.end() &&
            core::RequiresNativeSceneProjection(
                found->capability_id, found->capability_definition_revision),
        "native_projection.prepared_provider", core::ProblemKind::missing);
    std::set<core::RuntimeUnitId> runtime_sources;
    for (const auto &endpoint : found->endpoint_bindings) {
      if (endpoint.source_kind !=
          core::CapabilityEndpointSourceKind::kRuntimeUnit) {
        continue;
      }
      const auto *runtime_unit =
          std::get_if<core::RuntimeUnitId>(&endpoint.source_id);
      Require(runtime_unit != nullptr && !runtime_unit->empty(),
              "native_projection.prepared_provider.runtime_endpoint", core::ProblemKind::mismatch);
      runtime_sources.insert(*runtime_unit);
    }
    Require(runtime_sources.size() == 1U &&
                runtime_sources.begin()->value() == config_.runtime_unit_id,
            "native_projection.prepared_provider.runtime_unit", core::ProblemKind::mismatch);
    return *found;
  }

  [[nodiscard]] static std::string
  SelectProjectionGroup(const core::CapabilityProviderBindingDTO &provider,
                        const deployment::VerifiedRetainedModelMap &model_map) {
    std::vector<std::string> groups;
    if (const auto *target =
            std::get_if<core::TargetBindingCapabilityProviderTargetDTO>(
                &provider.target)) {
      const auto *resolved = model_map.find_target(
          target->controllable_component_id, target->command_target_id);
      Require(resolved != nullptr,
              "native_projection.provider_target", core::ProblemKind::missing);
      for (const auto &group : resolved->model_groups) {
        groups.push_back(group.compiled_group_name);
      }
    } else {
      for (const auto &target : model_map.targets()) {
        for (const auto &group : target.model_groups) {
          groups.push_back(group.compiled_group_name);
        }
      }
    }
    groups.erase(std::remove(groups.begin(), groups.end(), std::string{}),
                 groups.end());
    std::sort(groups.begin(), groups.end());
    groups.erase(std::unique(groups.begin(), groups.end()), groups.end());
    Require(!groups.empty(),
            "native_projection.planning_groups", core::ProblemKind::empty);
    return groups.front();
  }

  [[nodiscard]] RetainedCollisionWorldProjector BuildProjectionAssets(
      const component_manager::detail::NativeProjectionPrepareRequest
          &request) {
    // Shared preparation runs once per candidate and group; the provider's own
    // binding checks run on every request, cache hit or not.
    return candidate_inputs_.Acquire(
        ManagedProjectionCandidate{request.candidate_retained_bundle_id,
                                   request.candidate_graph_revision,
                                   request.planning_collision_model},
        [&] {
          return assets_->VerifyCandidate(ManagedProjectionCandidate{
              request.candidate_retained_bundle_id,
              request.candidate_graph_revision,
              request.planning_collision_model});
        },
        [&](const ManagedProjectionCandidateInputs &inputs) {
          return SelectProjectionGroup(
              RequireProviderBinding(*inputs.bundle,
                                     request.execution_host_binding),
              inputs.model_map);
        },
        [&](const ManagedProjectionCandidateInputs &inputs,
            const std::string &group) {
          return assets_->ConstructGroupProjector(inputs, group);
        });
  }

  /// Prepares one exact candidate model for a provider.
  ///
  /// Artifact verification and shared-model construction are the expensive
  /// part of preparation and deliberately run without the registry mutex.
  /// The predecessor keeps its immutable model and leases; replacing a model
  /// is candidate staging, not recovery of an already healthy projection.
  void Prepare(const component_manager::detail::NativeProjectionPrepareRequest
                   &request) {
    Require(request.valid(), "native_projection.preparation", core::ProblemKind::invalid_value);
    RequireLocalBinding(request.execution_host_binding);
    const auto key = Key(request.execution_host_binding);
    ReclaimRetiredProjections();
    std::shared_ptr<RetainedPlannerSceneProjection> predecessor;
    std::uint64_t incarnation{};
    {
      std::lock_guard lock(mutex_);
      if (IsPreparedLocked(key, request)) {
        // Exact model preparation replay is not a new projection effect and
        // does not acknowledge a progressing rebuild as ready.
        prepared_product_ = std::pair{request.candidate_retained_bundle_id,
                                     request.candidate_graph_revision};
        return;
      }
      Require(!WorkPendingLocked(key),
              "native_projection.preparation.work", core::ProblemKind::not_allowed);
      Require(!retired_projections_.contains(key),
              "native_projection.preparation.predecessor", core::ProblemKind::stale);
      if (const auto prior = projections_.find(key); prior != projections_.end()) {
        predecessor = prior->second.projection;
      }
      Require(projection_incarnation_ !=
                  std::numeric_limits<std::uint64_t>::max(),
              "native_projection.preparation.incarnation", core::ProblemKind::out_of_range);
      incarnation = ++projection_incarnation_;
    }
    auto created = RetainedPlannerSceneProjection::CreateUninitialized(
        BuildProjectionAssets(request), request.planning_collision_model,
        request.execution_host_binding,
        RetainedPlannerSceneProjectionConfig{
            "managed-native-projection-" +
                request.execution_host_binding.provider_binding_id.value() +
                ".epoch." + config_.runtime_epoch + ".model." +
                std::to_string(incarnation),
            256U,
            // No map at creation: a committed Load installs the cell's map
            // (InstallOccupancyMap).
            std::nullopt},
        clock_);
    if (!created.ok()) {
      throw core::TypedError(created.error());
    }
    // Construction failure leaves the predecessor untouched. Recheck the
    // slot before installing the private candidate; a stale preparer cannot
    // overwrite a newer preparation or an accepted rebuild.
    std::optional<PendingRebuild> superseded;
    {
      std::lock_guard lock(mutex_);
      if (IsPreparedLocked(key, request)) {
        prepared_product_ = std::pair{request.candidate_retained_bundle_id,
                                     request.candidate_graph_revision};
        return;
      }
      const auto prior = projections_.find(key);
      Require(!WorkPendingLocked(key) &&
                  !retired_projections_.contains(key) &&
                  ((prior == projections_.end() && predecessor == nullptr) ||
                   (prior != projections_.end() &&
                    prior->second.projection == predecessor)),
              "native_projection.candidate_preparation", core::ProblemKind::stale);
      // Stable terminal results belong to their exact projection incarnation.
      // Do not let a later model inherit a prior rebuild's replay record.
      superseded = TakeSettledRebuildLocked(key);
      if (prior != projections_.end()) {
        retired_projections_.emplace(key, prior->second);
      }
      projections_.insert_or_assign(
          key, RegisteredProjection{
                   request.execution_host_binding, std::move(created.value()),
                   PreparedIdentity{request.candidate_retained_bundle_id,
                                    request.candidate_graph_revision,
                                    request.planning_collision_model}});
      prepared_product_ = std::pair{request.candidate_retained_bundle_id,
                                   request.candidate_graph_revision};
    }
  }

  [[nodiscard]] bool IsPreparedLocked(
      const ManagedProjectionKey &key,
      const component_manager::detail::NativeProjectionPrepareRequest
          &request) const {
    const auto prior = projections_.find(key);
    return prior != projections_.end() &&
           prior->second.identity.retained_bundle_id ==
               request.candidate_retained_bundle_id &&
           prior->second.identity.graph_revision ==
               request.candidate_graph_revision &&
           prior->second.identity.planning_collision_model ==
               request.planning_collision_model;
  }

  const ManagedProjectionRegistryConfig config_;
  const std::unique_ptr<const IManagedProjectionAssetSource> assets_;
  const RetainedPlannerSceneProjection::Clock clock_;
  const std::function<void()> snapshot_changed_;
  std::map<ManagedProjectionKey, RegisteredProjection> projections_;
  std::map<ManagedProjectionKey, RegisteredProjection> retired_projections_;
  std::uint64_t projection_incarnation_{};
  std::optional<std::pair<core::RetainedBundleId, core::GraphRevision>>
      prepared_product_;
  std::optional<std::pair<core::RetainedBundleId, core::GraphRevision>>
      installed_product_;
  std::set<ManagedProjectionKey> installed_provider_keys_;
  // Retained one exact job per provider. A settled record is kept only as the
  // single stable terminal observation for that operation and is released when
  // a later submission or a confirmed discard/retirement supersedes it; it is
  // never a second history database.
  std::map<ManagedProjectionKey, PendingRebuild> pending_rebuilds_;
  mutable std::mutex mutex_;
  // Independent of `mutex_`: candidate verification and model construction
  // never block registry reads. Never held together with `mutex_`.
  ManagedCandidateProjectionCache<ManagedProjectionCandidateInputs,
                                  RetainedCollisionWorldProjector>
      candidate_inputs_;
};


ManagedProjectionRegistry::ManagedProjectionRegistry(
    ManagedProjectionRegistryConfig config,
    std::unique_ptr<const IManagedProjectionAssetSource> assets,
    RetainedPlannerSceneProjection::Clock monotonic_now_ns,
    std::function<void()> snapshot_changed)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(assets),
                                   std::move(monotonic_now_ns),
                                   std::move(snapshot_changed))) {}

ManagedProjectionRegistry::~ManagedProjectionRegistry() = default;

component_manager::detail::NativeProjectionRpcResponse
ManagedProjectionRegistry::Dispatch(
    const component_manager::detail::NativeProjectionRpcRequest &request) {
  return impl_->Dispatch(request);
}

void ManagedProjectionRegistry::ConfirmInstalledProjectionSet(
    const deployment::RetainedBundle &bundle) {
  impl_->ConfirmInstalledProjectionSet(bundle);
}

void ManagedProjectionRegistry::ReclaimRetiredProjections() {
  impl_->ReclaimRetiredProjections();
}

void ManagedProjectionRegistry::Drain() {
  impl_->Drain(drain_joining_for_test_);
}

std::shared_ptr<RetainedPlannerSceneProjection>
ManagedProjectionRegistry::FindActiveProjection(
    const core::ProjectionRevisionDTO &expected,
    const core::ProjectionExecutionHostBindingDTO &binding) const {
  return impl_->FindActiveProjection(expected, binding);
}

std::optional<core::ProjectionRevisionDTO>
ManagedProjectionRegistry::FindCurrentProjectionRevision(
    const core::ProjectionRevisionDTO &expected,
    const core::ProjectionExecutionHostBindingDTO &binding) const {
  return impl_->FindCurrentProjectionRevision(expected, binding);
}

ManagedProjectionRegistry::OccupancyMapInstall ManagedProjectionRegistry::InstallOccupancyMapSet(
    const deployment::RetainedBundle &bundle, const core::ProjectionRevisionDTO &expected,
    ProjectionOccupancyMapBinding binding) {
  return impl_->InstallOccupancyMapSet(bundle, expected, std::move(binding));
}

void ManagedProjectionRegistry::InstallActiveFrameResolverSet(
    const deployment::RetainedBundle &bundle,
    const core::ProjectionRevisionDTO &expected,
    std::shared_ptr<const RetainedSceneFrameResolver> frame_resolver) {
  impl_->InstallActiveFrameResolverSet(bundle, expected,
                                       std::move(frame_resolver));
}

} // namespace manyforge::roboplan_backend
