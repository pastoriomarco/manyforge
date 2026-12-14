// Copyright 2026 Marco Pastorio
// Licensed under the Apache License, Version 2.0.

#include <manyforge_roboplan/geometric_contact_input_provider.hpp>

#include <manyforge_core/collision/collision_rule_resolver.hpp>
#include <manyforge_core/execution_collision_support.hpp>
#include <manyforge_core/io_signal_descriptor.hpp>
#include <manyforge_core/time/received_sample_age.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace manyforge::roboplan_backend {
namespace {
core::ErrorDTO unavailable(const core::ErrorReason reason) {
  return core::MakeError("io_source_unavailable", reason);
}

bool starts_with(std::string_view value, std::string_view prefix) noexcept {
  return value.size() >= prefix.size() &&
         value.substr(0U, prefix.size()) == prefix;
}

core::CollisionPairId pair(core::CollisionBodyId left,
                           core::CollisionBodyId right) {
  if (right < left)
    std::swap(left, right);
  return {std::move(left), std::move(right)};
}

std::optional<std::vector<std::string>> query_joint_names(
    const GeometricContactInputBinding &binding) {
  std::vector<std::string> result;
  std::set<std::string, std::less<>> seen;
  for (const auto &publication : binding.observed_states) {
    if (!publication || publication->canonical_joint_names().empty())
      return std::nullopt;
    for (const auto &name : publication->canonical_joint_names())
      if (!seen.insert(name).second)
        return std::nullopt;
      else
        result.push_back(name);
  }
  return result.empty() ? std::nullopt
                        : std::optional<std::vector<std::string>>(
                              std::move(result));
}

// Two selections in place of the TCP contact bodies (OD-356).
bool selection_form(const GeometricContactInputBinding &binding) noexcept {
  return !binding.contact_a.empty() && !binding.contact_b.empty();
}

// The world's bodies of one collision body (role) of one component,
// `component/<component>/model/<model>/body/<role>/collision/<index>`;
// sorted, as the world's bodies are.
std::vector<core::CollisionBodyId>
role_body_ids(const core::CollisionWorldSnapshot &world,
              const core::ControllableComponentId &component_id,
              std::string_view role_id) {
  const auto prefix = "component/" + component_id.value() + "/model/";
  const auto role = "/body/" + std::string(role_id) + "/collision/";
  std::vector<core::CollisionBodyId> result;
  for (const auto &body : world.bodies) {
    if (body.owner_kind != core::CollisionOwnerKind::kComponentModelBody ||
        !starts_with(body.body_id, prefix))
      continue;
    const auto model_end = body.body_id.find('/', prefix.size());
    if (model_end != std::string::npos &&
        body.body_id.compare(model_end, role.size(), role) == 0)
      result.push_back(body.body_id);
  }
  return result;
}

// One side admitted as the collision-rule resolver takes it: a collision
// body is its bodies, an attached object of one collision body (OD-371) the
// objects those bodies carry. A role the world has no body of, or a kind the
// provider does not take: nullopt.
std::optional<std::vector<core::CollisionRuleSelection>>
world_selections(const core::CollisionWorldSnapshot &world,
                 const std::vector<core::CollisionRuleSelectionDTO> &side) {
  std::vector<core::CollisionRuleSelection> result;
  result.reserve(side.size());
  for (const auto &selection : side) {
    const bool admitted = std::visit(
        [&](const auto &value) {
          using Value = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<Value, core::CollisionRuleCollisionBodySelection>) {
            auto ids = role_body_ids(world, value.body.component_id,
                                     value.body.collision_body_id.value());
            if (ids.empty())
              return false;
            result.emplace_back(core::CollisionRuleResolvedBodiesSelection{std::move(ids)});
          } else if constexpr (std::is_same_v<Value,
                                              core::CollisionRuleAttachedObjectSelection>) {
            if (!value.collision_body_role_id) {
              result.emplace_back(value);
              return true;
            }
            auto ids = role_body_ids(world, value.component_id, *value.collision_body_role_id);
            if (ids.empty())
              return false;
            result.emplace_back(
                core::CollisionRuleResolvedAttachedObjectSelection{std::move(ids)});
          } else if constexpr (
              std::is_same_v<Value, core::CollisionRuleActiveTcpContactBodiesSelection> ||
              std::is_same_v<Value, core::CollisionRuleModelGroupSelection>) {
            return false;
          } else {
            result.emplace_back(value);
          }
          return true;
        },
        selection);
    if (!admitted)
      return std::nullopt;
  }
  return result;
}
} // namespace

struct GeometricContactInputProvider::State final
    : public std::enable_shared_from_this<State> {
  struct RuntimeBinding final {
    RuntimeBinding(GeometricContactInputBinding selected,
                   std::vector<std::string> selected_joint_names)
        : value(std::move(selected)),
          joint_names(std::move(selected_joint_names)),
          positions(joint_names.size()) {}

    GeometricContactInputBinding value;
    std::vector<std::string> joint_names;
    std::vector<double> positions;
    std::vector<core::CollisionPairId> endpoint_pairs;
    std::vector<core::CollisionBodyId> endpoint_bodies;
    core::RuntimeCollisionQueryBundlePtr prepared_bundle;
    /// The last value published from a query; selects the release depth.
    bool tripped{};
    // Resume can overlap the previous generation's callback. Keep lifecycle
    // nonblocking: a newer overlapping acquisition becomes unavailable while
    // the older receipt remains fenced by IoSourceIngressSender's generation.
    std::atomic_flag query_active = ATOMIC_FLAG_INIT;
  };

  State(std::shared_ptr<core::IIoSignalIngress> ingress,
        std::shared_ptr<core::IClock> selected_clock,
        core::IScheduler &scheduler, GeometricContactInputBinding binding,
        std::vector<std::string> joint_names,
        std::optional<std::uint64_t> generation)
      : clock(*selected_clock), scheduler(scheduler),
        sender(std::move(ingress), std::move(selected_clock), binding.source_id,
               binding.incarnation, generation),
        runtime(std::make_shared<RuntimeBinding>(std::move(binding),
                                                 std::move(joint_names))),
        generation(generation.value_or(0U)), enabled(!generation) {}

  bool Prepare(RuntimeBinding &selected,
               const core::RuntimeCollisionQueryBundlePtr &bundle,
               std::vector<core::CollisionBodyId> endpoint_bodies) {
    selected.prepared_bundle.reset();
    selected.endpoint_pairs.clear();
    if (!bundle || !bundle->world || !bundle->lookup_order_valid)
      return false;
    const auto &capability = selected.value.collision_engine->capability();
    if (bundle->world->bodies.size() > capability.runtime_query_max_world_bodies)
      return false;
    if (selected.value.collision_engine->prepare_runtime_snapshot(*bundle->world) !=
        core::RuntimeCollisionQueryPrepareStatus::kReady)
      return false;
    if (selection_form(selected.value)) {
      // The pairs a collision rule with these selections would hold. An
      // attached-object selection with nothing carried holds no pair: the
      // input is then false.
      const auto a = world_selections(*bundle->world, selected.value.contact_a);
      const auto b = world_selections(*bundle->world, selected.value.contact_b);
      if (!a || !b)
        return false;
      auto pairs = core::resolve_collision_selection_pairs(*bundle->world, *a, *b);
      if (!pairs.ok() || pairs.value().size() > capability.runtime_query_max_collision_pairs)
        return false;
      selected.endpoint_pairs = std::move(pairs.value());
      selected.endpoint_bodies.clear();
      selected.prepared_bundle = bundle;
      return true;
    }

    std::sort(endpoint_bodies.begin(), endpoint_bodies.end());
    endpoint_bodies.erase(
        std::unique(endpoint_bodies.begin(), endpoint_bodies.end()),
        endpoint_bodies.end());
    if (endpoint_bodies.empty())
      return false;

    const auto target_prefix =
        std::string("scene/") +
        selected.value.target_scene_resource_id.value() + "/shape/";
    std::vector<core::CollisionBodyId> target_bodies;
    for (const auto &body : bundle->world->bodies)
      if (starts_with(body.body_id, target_prefix))
        target_bodies.push_back(body.body_id);
    if (target_bodies.empty())
      return false;
    for (const auto &body : endpoint_bodies)
      if (std::none_of(bundle->world->bodies.begin(), bundle->world->bodies.end(),
                       [&](const auto &candidate) {
                         return candidate.body_id == body;
                       }))
        return false;

    if (endpoint_bodies.size() >
        capability.runtime_query_max_collision_pairs / target_bodies.size())
      return false;
    selected.endpoint_pairs.reserve(endpoint_bodies.size() * target_bodies.size());
    for (const auto &endpoint_body : endpoint_bodies)
      for (const auto &target_body : target_bodies)
        selected.endpoint_pairs.push_back(pair(endpoint_body, target_body));
    std::sort(selected.endpoint_pairs.begin(), selected.endpoint_pairs.end());
    selected.endpoint_pairs.erase(
        std::unique(selected.endpoint_pairs.begin(), selected.endpoint_pairs.end()),
        selected.endpoint_pairs.end());
    selected.endpoint_bodies = std::move(endpoint_bodies);
    selected.prepared_bundle = bundle;
    return !selected.endpoint_pairs.empty();
  }

  /// Marks every signal unavailable with `reason`; `cause` (the typed error an
  /// observation read failed on) becomes the cause of each signal's error.
  void PublishUnavailable(const std::shared_ptr<RuntimeBinding> &selected,
                          core::IoSourceIngressAcquisitionReceipt receipt,
                          const core::ErrorReason reason,
                          const core::ErrorDTO *cause = nullptr) {
    std::vector<core::IoSignalUpdateDTO> updates;
    updates.reserve(selected->value.signals.size());
    for (const auto &signal : selected->value.signals) {
      auto error = unavailable(reason);
      if (cause != nullptr) core::SetCause(error, *cause);
      updates.push_back({signal.signal_id, core::IoSampleValidity::kUnavailable,
                         std::nullopt, std::move(error)});
    }
    sender.Receive(std::move(updates), std::move(receipt));
  }

  void Sample(
      std::uint64_t expected_generation,
      std::optional<core::TimePoint> scheduled_deadline = std::nullopt) {
    std::shared_ptr<RuntimeBinding> selected;
    core::IoSourceIncarnation incarnation(std::string{});
    {
      std::lock_guard lock(mutex);
      if (retired || !enabled || generation != expected_generation)
        return;
      selected = runtime;
      incarnation = selected->value.incarnation;
      scheduled.reset();
    }
    const auto receipt =
        sender.CaptureAcquisition(incarnation, expected_generation);
    const auto now = receipt.received_at_ns;
    const auto cadence_anchor = scheduled_deadline.value_or(now);
    if (selected->value.model_coordinate_unavailable) {
      PublishUnavailable(selected, receipt, core::ErrorReason::observed_state_missing_or_stale);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    if (selected->query_active.test_and_set(std::memory_order_acquire)) {
      PublishUnavailable(selected, receipt, core::ErrorReason::collision_query_busy);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    struct QueryLease final {
      std::atomic_flag &active;
      ~QueryLease() { active.clear(std::memory_order_release); }
    } query_lease{selected->query_active};
    const bool selections = selection_form(selected->value);
    const auto bodies = selections
                            ? core::Result<std::vector<core::CollisionBodyId>>::Ok(
                                  std::vector<core::CollisionBodyId>{})
                            : selected->value.read_contact_bodies();
    if (!bodies.ok() || (!selections && bodies.value().empty())) {
      // The read's own typed failure is this wrapper's cause.
      PublishUnavailable(selected, receipt,
                         core::ErrorReason::active_tcp_contact_bodies_unavailable,
                         bodies.ok() ? nullptr : &bodies.error());
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    auto endpoint_bodies = bodies.value();
    std::sort(endpoint_bodies.begin(), endpoint_bodies.end());
    endpoint_bodies.erase(std::unique(endpoint_bodies.begin(), endpoint_bodies.end()),
                          endpoint_bodies.end());
    std::size_t position_index = 0U;
    auto state_time = now;
    for (const auto &publication : selected->value.observed_states) {
      auto observed = publication->acquire(now);
      if (!observed || !observed.complete() ||
          observed.positions_rad().empty() ||
          observed.positions_rad().size() !=
              publication->canonical_joint_names().size() ||
          position_index > selected->positions.size() ||
          observed.positions_rad().size() >
              selected->positions.size() - position_index ||
          now < 0 || observed.received_timestamp_ns() < 0 ||
          (observed.freshness_budget_ns() > 0 &&
           !core::received_sample_current(observed.received_timestamp_ns(),
                                          now,
                                          observed.freshness_budget_ns()))) {
        PublishUnavailable(selected, receipt,
                            core::ErrorReason::observed_state_missing_or_stale);
        ScheduleNext(expected_generation, cadence_anchor, clock.now());
        return;
      }
      std::copy(observed.positions_rad().begin(),
                observed.positions_rad().end(),
                selected->positions.begin() +
                    static_cast<std::ptrdiff_t>(position_index));
      position_index += observed.positions_rad().size();
      state_time = std::min(state_time, observed.received_timestamp_ns());
    }
    if (position_index != selected->positions.size()) {
      PublishUnavailable(selected, receipt,
                          core::ErrorReason::observed_state_missing_or_stale);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }

    auto bundle =
        selected->value.collision_publisher
            ->published_runtime_collision_query_bundle();
    if (!bundle || !bundle->world) {
      PublishUnavailable(selected, receipt, core::ErrorReason::collision_geometry_missing_or_stale);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    if ((selected->prepared_bundle != bundle ||
         selected->endpoint_bodies != endpoint_bodies) &&
        !Prepare(*selected, bundle, std::move(endpoint_bodies))) {
      PublishUnavailable(selected, receipt, core::ErrorReason::collision_geometry_unresolved);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    if (selections && selected->endpoint_pairs.empty()) {
      selected->tripped = false;
      PublishValue(selected, receipt, false);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }

    for (const auto &body : selected->endpoint_bodies) {
      const auto is_static = selected->value.body_static_wrt_group(*bundle->world, body);
      if (!is_static || *is_static) {
        PublishUnavailable(
            selected, receipt,
            is_static ? core::ErrorReason::contact_bodies_static
                      : core::ErrorReason::collision_geometry_unresolved);
        ScheduleNext(expected_generation, cadence_anchor, clock.now());
        return;
      }
    }

    // A trip depth needs the penetration of the selected colliding pairs.
    const bool depth = selected->value.trip_depth_m.has_value();
    const auto result = selected->value.collision_engine->check_runtime(
        *bundle->world,
        {selected->positions, state_time,
         selected->value.query_timeout_ns,
         depth ? core::CollisionDistanceRequestMode::kSelectedCollidingPairs
               : core::CollisionDistanceRequestMode::kNone,
         depth ? std::span<const core::CollisionPairId>(selected->endpoint_pairs)
               : std::span<const core::CollisionPairId>{}});
    const auto pair_bound =
        selected->value.collision_engine->capability()
            .runtime_query_max_collision_pairs;
    if (result.status == core::RuntimeCollisionQueryStatus::kInconclusive ||
        result.failure_reason != core::RuntimeCollisionQueryFailureReason::kNone ||
        result.collision_pairs.size() > pair_bound ||
        std::any_of(result.collision_pairs.begin(), result.collision_pairs.end(),
                    [](const auto &entry) { return entry.pair == nullptr; })) {
      // A trip depth between two meshes has its own reasons (OD-363).
      PublishUnavailable(
          selected, receipt,
          result.failure_reason == core::RuntimeCollisionQueryFailureReason::kMeshNotClosed
              ? core::ErrorReason::mesh_not_closed
          : result.failure_reason ==
                  core::RuntimeCollisionQueryFailureReason::kMeshDepthVertexCapReached
              ? core::ErrorReason::mesh_depth_vertex_cap_reached
              : core::ErrorReason::collision_query_inconclusive);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    // Once tripped, the input stays true down to the release depth.
    const double threshold =
        depth ? (selected->tripped && selected->value.release_depth_m
                     ? *selected->value.release_depth_m
                     : *selected->value.trip_depth_m)
              : 0.0;
    bool contact = false;
    bool depth_missing = false;
    for (const auto &entry : result.collision_pairs) {
      if (!std::binary_search(selected->endpoint_pairs.begin(),
                              selected->endpoint_pairs.end(), *entry.pair))
        continue;
      if (!depth) {
        contact = true;
        break;
      }
      // Tripped while a pair penetrates deeper than the trip depth.
      if (!entry.signed_clearance_m || !std::isfinite(*entry.signed_clearance_m)) {
        depth_missing = true;
        break;
      }
      if (-*entry.signed_clearance_m > threshold) {
        contact = true;
        break;
      }
    }
    if (depth_missing) {
      PublishUnavailable(selected, receipt, core::ErrorReason::collision_query_inconclusive);
      ScheduleNext(expected_generation, cadence_anchor, clock.now());
      return;
    }
    selected->tripped = contact;
    PublishValue(selected, receipt, contact);
    ScheduleNext(expected_generation, cadence_anchor, clock.now());
  }

  void PublishValue(const std::shared_ptr<RuntimeBinding> &selected,
                    core::IoSourceIngressAcquisitionReceipt receipt, bool value) {
    std::vector<core::IoSignalUpdateDTO> updates;
    updates.reserve(selected->value.signals.size());
    for (const auto &signal : selected->value.signals)
      updates.push_back({signal.signal_id, core::IoSampleValidity::kValid,
                         value, std::nullopt});
    sender.Receive(std::move(updates), std::move(receipt));
  }

  void ScheduleNext(std::uint64_t expected_generation,
                    core::TimePoint cadence_anchor,
                    core::TimePoint completed_at) {
    std::lock_guard lock(mutex);
    if (retired || !enabled || generation != expected_generation ||
        scheduled || selected_period_invalid())
      return;
    const auto period = runtime->value.sample_period_ns;
    if (cadence_anchor > std::numeric_limits<core::TimePoint>::max() - period)
      return;
    auto deadline = cadence_anchor + period;
    if (completed_at >= deadline) {
      const auto elapsed = completed_at - cadence_anchor;
      const auto periods = elapsed / period + 1;
      if (periods >
          (std::numeric_limits<core::TimePoint>::max() - cadence_anchor) /
              period)
        return;
      deadline = cadence_anchor + periods * period;
    }
    std::weak_ptr<State> weak = shared_from_this();
    scheduled = scheduler.schedule(
        deadline,
        [weak, expected_generation, deadline] {
          if (auto self = weak.lock())
            self->Sample(expected_generation, deadline);
        },
        core::SchedulerPriority::Monitoring);
  }

  bool selected_period_invalid() const noexcept {
    return runtime->value.sample_period_ns <= 0;
  }

  // `sender` owns the same shared clock and is destroyed first, so callbacks
  // using this reference stay within its lifetime.
  core::IClock &clock;
  core::IScheduler &scheduler;
  core::IoSourceIngressSender sender;
  mutable std::mutex mutex;
  std::shared_ptr<RuntimeBinding> runtime;
  std::optional<core::ScheduleHandle> scheduled;
  std::optional<GeometricContactInputBaseline> resume_baseline;
  std::uint64_t resume_baseline_generation{};
  std::uint64_t generation{};
  bool enabled{};
  bool retired{};
};

core::Result<std::unique_ptr<GeometricContactInputProvider>>
GeometricContactInputProvider::Create(
    std::shared_ptr<core::IIoSignalIngress> ingress,
    std::shared_ptr<core::IClock> clock,
    core::IScheduler &scheduler, GeometricContactInputBinding binding,
    std::optional<std::uint64_t> prepared_driver_generation) {
  using Reply =
      core::Result<std::unique_ptr<GeometricContactInputProvider>>;
  if (!ingress || !clock || binding.source_id.value().empty() ||
      binding.incarnation.empty() || binding.signals.empty() ||
      !binding.body_static_wrt_group ||
      (!selection_form(binding) &&
       (!binding.read_contact_bodies ||
        binding.target_scene_resource_id.value().empty())) ||
      (binding.trip_depth_m &&
       (!std::isfinite(*binding.trip_depth_m) || *binding.trip_depth_m < 0.0)) ||
      (binding.release_depth_m &&
       (!binding.trip_depth_m || !(*binding.release_depth_m > 0.0) ||
        !(*binding.release_depth_m < *binding.trip_depth_m))) ||
      binding.observed_states.empty() || !binding.collision_publisher ||
      !binding.collision_engine || binding.sample_period_ns <= 0 ||
      binding.query_timeout_ns <= 0 ||
      binding.sample_period_ns >
          std::numeric_limits<core::Duration>::max() -
              binding.query_timeout_ns ||
      (prepared_driver_generation && *prepared_driver_generation == 0U))
    return Reply::Err(unavailable(core::ErrorReason::configuration_invalid));
  auto joint_names = query_joint_names(binding);
  if (!joint_names || binding.collision_engine->prepare_runtime_query(
                          *joint_names) !=
      core::RuntimeCollisionQueryPrepareStatus::kReady)
    return Reply::Err(unavailable(core::ErrorReason::collision_query_preparation_failed));
  std::set<core::IoSignalId> seen;
  for (const auto &signal : binding.signals)
    if (!seen.insert(signal.signal_id).second ||
        signal.source_id != binding.source_id ||
        signal.direction != core::IoSignalDirection::kInput ||
        signal.value_type != core::IoSignalValueType::kBoolean ||
        signal.update_mode != core::IoSignalUpdateMode::kSampled ||
        signal.transition_capability !=
            core::IoTransitionCapability::kSampledOnly ||
        signal.freshness.mode != core::IoFreshnessMode::kSampleAge ||
        !signal.freshness.maximum_age_ns ||
        *signal.freshness.maximum_age_ns <= 0 ||
        signal.liveness != core::IoSignalLivenessMode::kPeriodic ||
        !core::ComputeIoSignalDescriptorDigest(signal).ok())
      return Reply::Err(unavailable(core::ErrorReason::signal_contract_invalid));
  auto state = std::make_shared<State>(
      std::move(ingress), clock, scheduler, std::move(binding),
      std::move(*joint_names),
      prepared_driver_generation);
  return Reply::Ok(std::unique_ptr<GeometricContactInputProvider>(
      new GeometricContactInputProvider(std::move(state))));
}

GeometricContactInputProvider::GeometricContactInputProvider(
    std::shared_ptr<State> state)
    : state_(std::move(state)) {}
GeometricContactInputProvider::~GeometricContactInputProvider() { Shutdown(); }

bool GeometricContactInputProvider::Pause(std::uint64_t generation) {
  std::optional<core::ScheduleHandle> handle;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->retired || generation == 0U || generation < state_->generation)
      return false;
    if (generation == state_->generation)
      return !state_->enabled;
    state_->generation = generation;
    state_->enabled = false;
    state_->resume_baseline.reset();
    state_->resume_baseline_generation = 0U;
    handle = std::exchange(state_->scheduled, std::nullopt);
  }
  if (handle)
    state_->scheduler.cancel(*handle);
  return state_->sender.Pause(generation);
}

core::Result<GeometricContactInputBaseline>
GeometricContactInputProvider::Resume(std::uint64_t generation) {
  using Reply = core::Result<GeometricContactInputBaseline>;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->retired || generation == 0U || generation <= state_->generation)
      return generation == state_->generation && state_->enabled &&
                     state_->resume_baseline &&
                     state_->resume_baseline_generation == generation
                 ? Reply::Ok(*state_->resume_baseline)
                 : Reply::Err(unavailable(core::ErrorReason::resume_stale_or_disabled));
    state_->generation = generation;
    state_->enabled = true;
    state_->resume_baseline.reset();
    state_->resume_baseline_generation = 0U;
  }
  const auto before = state_->sender.status().last_enqueued_source_sequence;
  if (!state_->sender.Resume(generation)) {
    std::lock_guard lock(state_->mutex);
    state_->enabled = false;
    return Reply::Err(unavailable(core::ErrorReason::resume_ingress_rejected));
  }
  state_->Sample(generation);
  const auto after = state_->sender.status().last_enqueued_source_sequence;
  {
    std::lock_guard lock(state_->mutex);
    if (!state_->retired && state_->enabled &&
        state_->generation == generation && after > before) {
      state_->resume_baseline = GeometricContactInputBaseline{
          state_->runtime->value.incarnation, after};
      state_->resume_baseline_generation = generation;
      return Reply::Ok(*state_->resume_baseline);
    }
  }
  static_cast<void>(AbortResume(generation));
  return Reply::Err(unavailable(core::ErrorReason::initial_acquisition_not_enqueued));
}

bool GeometricContactInputProvider::AbortResume(std::uint64_t generation) {
  std::optional<core::ScheduleHandle> handle;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->retired || generation == 0U ||
        generation != state_->generation)
      return false;
    state_->enabled = false;
    state_->resume_baseline.reset();
    state_->resume_baseline_generation = 0U;
    handle = std::exchange(state_->scheduled, std::nullopt);
  }
  const bool aborted = state_->sender.AbortResume(generation);
  if (handle)
    state_->scheduler.cancel(*handle);
  return aborted;
}

core::Result<void> GeometricContactInputProvider::RebindIngress(
    std::shared_ptr<core::IIoSignalIngress> ingress,
    GeometricContactInputBinding binding, std::uint64_t generation) {
  if (!ingress || generation == 0U || binding.incarnation.empty() ||
      (!selection_form(binding) && !binding.read_contact_bodies) ||
      !binding.body_static_wrt_group || binding.observed_states.empty() ||
      !binding.collision_publisher || !binding.collision_engine)
    return core::Result<void>::Err(unavailable(core::ErrorReason::rebind_invalid));
  auto joint_names = query_joint_names(binding);
  if (!joint_names || binding.collision_engine->prepare_runtime_query(
                          *joint_names) !=
          core::RuntimeCollisionQueryPrepareStatus::kReady)
    return core::Result<void>::Err(unavailable(core::ErrorReason::rebind_invalid));
  std::optional<core::ScheduleHandle> handle;
  bool enabled = false;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->retired || generation <= state_->generation ||
        binding.source_id != state_->runtime->value.source_id ||
        binding.signals != state_->runtime->value.signals ||
        binding.target_scene_resource_id !=
            state_->runtime->value.target_scene_resource_id ||
        binding.contact_a != state_->runtime->value.contact_a ||
        binding.contact_b != state_->runtime->value.contact_b ||
        binding.trip_depth_m != state_->runtime->value.trip_depth_m ||
        binding.release_depth_m != state_->runtime->value.release_depth_m)
      return core::Result<void>::Err(unavailable(core::ErrorReason::rebind_stale_or_changed));
    handle = std::exchange(state_->scheduled, std::nullopt);
    enabled = state_->enabled;
  }
  if (handle)
    state_->scheduler.cancel(*handle);
  if (!state_->sender.RebindIngress(std::move(ingress), binding.incarnation,
                                    generation))
    return core::Result<void>::Err(unavailable(core::ErrorReason::rebind_ingress_failed));
  {
    std::lock_guard lock(state_->mutex);
    state_->runtime = std::make_shared<State::RuntimeBinding>(
        std::move(binding), std::move(*joint_names));
    state_->generation = generation;
    state_->resume_baseline.reset();
    state_->resume_baseline_generation = 0U;
  }
  if (enabled)
    state_->Sample(generation);
  return core::Result<void>::Ok();
}

void GeometricContactInputProvider::Shutdown() {
  std::optional<core::ScheduleHandle> handle;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->retired)
      return;
    state_->retired = true;
    state_->enabled = false;
    state_->resume_baseline.reset();
    state_->resume_baseline_generation = 0U;
    handle = std::exchange(state_->scheduled, std::nullopt);
  }
  if (handle)
    state_->scheduler.cancel(*handle);
  state_->sender.Shutdown();
}

} // namespace manyforge::roboplan_backend
