#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <manyforge_core/detail/qualification_timing.hpp>
#include <manyforge_core/execution_collision_support.hpp>
#include <manyforge_core/types/reason_codes.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <sstream>

namespace manyforge::core {

namespace {

CollisionPairId canonical_collision_pair(CollisionPairId pair) {
  if (pair.body_b < pair.body_a) {
    std::swap(pair.body_a, pair.body_b);
  }
  return pair;
}

using EngineStatus = CollisionEngineStatusMember;
using Decision = CollisionDecisionMember;
using Classification = CollisionPairClassificationMember;

Decision collision_decision_member(CollisionDecisionResult decision) noexcept {
  switch (decision) {
    case CollisionDecisionResult::kPass:
      return Decision::pass;
    case CollisionDecisionResult::kFail:
      return Decision::fail;
    case CollisionDecisionResult::kWarn:
      return Decision::warn;
    case CollisionDecisionResult::kStopRequested:
      return Decision::stop_requested;
    case CollisionDecisionResult::kInconclusiveFail:
      return Decision::inconclusive_fail;
  }
  return Decision::inconclusive_fail;
}

/// The pair as its two body ids (the `first_pair`-style members).
std::vector<std::string> pair_member(const CollisionPairId& pair) {
  return {pair.body_a, pair.body_b};
}

/// The pair named "a <-> b" (collision_pair_name, the raw diagnostics' form)
/// as its two body ids.
std::vector<std::string> pair_member_of_name(std::string_view name) {
  constexpr std::string_view kSeparator = " <-> ";
  const auto at = name.find(kSeparator);
  if (at == std::string_view::npos) {
    return {std::string(name)};
  }
  return {std::string(name.substr(0, at)), std::string(name.substr(at + kSeparator.size()))};
}

/// The ManyForge tokens a contact or release rule writes into a record's
/// raw diagnostics (`contact_rule_violation`, `contact_release_violation`;
/// collision_validation_coordinator.cpp, ordered_contact_validation.cpp).
std::optional<ErrorReason> contact_violation_reason(std::string_view token) noexcept {
  static constexpr ErrorReason kTokens[] = {
      ErrorReason::missing_grasp_contact_clearance,
      ErrorReason::initial_sample_in_contact,
      ErrorReason::grasp_contact_before_terminal_window,
      ErrorReason::missing_signed_clearance,
      ErrorReason::contact_before_terminal_window,
      ErrorReason::contact_penetration_exceeded,
      ErrorReason::contact_compression_step_exceeded,
      ErrorReason::final_sample_not_separated,
      ErrorReason::initial_penetration_exceeds_policy,
      ErrorReason::missing_contact_release_clearance,
      ErrorReason::penetration_increased,
      ErrorReason::insufficient_release_progress,
      ErrorReason::new_active_contact_after_clear_start,
      ErrorReason::recontact_after_release,
      ErrorReason::recontact_penetration_exceeds_policy,
  };
  for (const auto reason : kTokens) {
    if (token == link::EnumNameErrorReason(reason)) {
      return reason;
    }
  }
  return std::nullopt;
}

std::optional<double> number_of(std::string_view text) noexcept {
  const std::string value(text);
  char* end = nullptr;
  const double parsed = std::strtod(value.c_str(), &end);
  if (end == value.c_str() || *end != '\0') {
    return std::nullopt;
  }
  return parsed;
}

bool collision_pair_classification_blocks_dispatch(CollisionPairClassification classification) {
  switch (classification) {
    case CollisionPairClassification::kBlockingCollision:
    case CollisionPairClassification::kSupportContactRecontactViolation:
    case CollisionPairClassification::kDiagnosticIncomplete:
      return true;
    case CollisionPairClassification::kAllowedStaticStatic:
    case CollisionPairClassification::kSupportContactStart:
    case CollisionPairClassification::kSupportContactContinued:
    case CollisionPairClassification::kSupportContactSeparated:
    case CollisionPairClassification::kAllowedTouchLink:
    case CollisionPairClassification::kAllowedContactRule:
      return false;
  }
  return true;
}

std::string collision_pair_name(const CollisionPairId& pair) {
  return pair.body_a + " <-> " + pair.body_b;
}

const CollisionValidationWaypointRecord* select_collision_failure_record(
    const CollisionValidationDecisionBundle& bundle) {
  if (bundle.decision.first_failing_waypoint) {
    for (const auto& record : bundle.waypoint_records) {
      if (record.waypoint_index == *bundle.decision.first_failing_waypoint) {
        return &record;
      }
    }
  }
  for (const auto& record : bundle.waypoint_records) {
    if (record.result.decision != CollisionDecisionResult::kPass ||
        record.result.engine_status != CollisionEngineStatus::kOk) {
      return &record;
    }
  }
  return nullptr;
}

/// Reason code of a refused sample of a pair under a contact rule with
/// an end window, from the coordinator's raw diagnostic.
std::string_view native_windowed_contact_violation_reason(std::string_view raw_reason) noexcept {
  if (raw_reason == reason_codes::kMissingSignedClearance) {
    return reason_codes::kMissingGraspContactClearance;
  }
  if (raw_reason == reason_codes::kInitialSampleInContact) {
    return reason_codes::kInitialSampleInContact;
  }
  if (raw_reason == reason_codes::kContactBeforeTerminalWindow) {
    return "grasp_contact_before_terminal_window";
  }
  return raw_reason;
}

}  // namespace

std::string comma_join_strings(const std::vector<std::string>& values) {
  std::ostringstream out;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      out << ",";
    }
    out << values[i];
  }
  return out.str();
}

std::string comma_join_doubles(const std::vector<double>& values) {
  std::ostringstream out;
  out << std::setprecision(17);
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      out << ",";
    }
    out << values[i];
  }
  return out.str();
}

std::string format_double(double value) {
  std::ostringstream out;
  out << std::setprecision(17) << value;
  return out.str();
}

const char* runtime_collision_unavailable_reason_name(
    RuntimeCollisionUnavailableReason reason) noexcept {
  switch (reason) {
    case RuntimeCollisionUnavailableReason::kCollisionResources:
      return "collision_resources";
    case RuntimeCollisionUnavailableReason::kCollisionSnapshot:
      return "collision_snapshot";
    case RuntimeCollisionUnavailableReason::kObservedStateUnavailable:
      return "observed_state_unavailable";
    case RuntimeCollisionUnavailableReason::kObservedStateStale:
      return "observed_state_stale";
    case RuntimeCollisionUnavailableReason::kObservedStateIncomplete:
      return "observed_state_incomplete";
    case RuntimeCollisionUnavailableReason::kObservedStateProjection:
      return "observed_state_projection";
    case RuntimeCollisionUnavailableReason::kCollisionQuery:
      return "collision_query";
    case RuntimeCollisionUnavailableReason::kOther:
      return "other";
  }
  return "other";
}

Result<RuntimeCollisionStateProjection> build_runtime_collision_state_projection(
    const TrajectoryDTO& source_trajectory, const TrajectoryDTO& collision_trajectory,
    const CellModelStateSources* cell_sources) {
  if (collision_trajectory.joint_names.empty()) {
    return Result<RuntimeCollisionStateProjection>::Err(
        MakeError(kErrorValidationCollision,
                  ErrorReason::runtime_collision_projection_missing_query_joint_names));
  }
  if (collision_trajectory.waypoints.empty()) {
    return Result<RuntimeCollisionStateProjection>::Err(
        MakeError(kErrorValidationCollision,
                  ErrorReason::runtime_collision_projection_missing_template_waypoint));
  }
  const auto& template_positions = collision_trajectory.waypoints.front().positions_rad;
  if (template_positions.size() != collision_trajectory.joint_names.size()) {
    return Result<RuntimeCollisionStateProjection>::Err(
        MakeError(kErrorValidationCollision,
                  ErrorReason::runtime_collision_projection_template_shape_mismatch, [&] {
                    ValidationCollisionDetails details;
                    details.query_joint_count = collision_trajectory.joint_names.size();
                    details.template_position_count = template_positions.size();
                    return details;
                  }()));
  }

  RuntimeCollisionStateProjection projection;
  projection.query_joint_names = collision_trajectory.joint_names;
  projection.template_positions_rad = template_positions;

  projection.source_joint_names = source_trajectory.joint_names;
  if (projection.source_joint_names.empty()) {
    if (!source_trajectory.waypoints.empty() &&
        source_trajectory.waypoints.front().positions_rad.size() ==
            projection.query_joint_names.size()) {
      projection.source_joint_names = projection.query_joint_names;
    } else {
      return Result<RuntimeCollisionStateProjection>::Err(
          MakeError(kErrorValidationCollision,
                    ErrorReason::runtime_collision_projection_missing_source_joint_names));
    }
  }
  if (!source_trajectory.waypoints.empty() &&
      source_trajectory.waypoints.front().positions_rad.size() !=
          projection.source_joint_names.size()) {
    return Result<RuntimeCollisionStateProjection>::Err(MakeError(
        kErrorValidationCollision, ErrorReason::runtime_collision_projection_source_shape_mismatch,
        [&] {
          ValidationCollisionDetails details;
          details.source_joint_count = projection.source_joint_names.size();
          details.source_position_count = source_trajectory.waypoints.front().positions_rad.size();
          return details;
        }()));
  }

  projection.source_to_query_indices.reserve(projection.source_joint_names.size());
  for (const auto& source_joint : projection.source_joint_names) {
    const auto it = std::find(projection.query_joint_names.begin(),
                              projection.query_joint_names.end(), source_joint);
    if (it == projection.query_joint_names.end()) {
      return Result<RuntimeCollisionStateProjection>::Err(
          MakeError(kErrorValidationCollision,
                    ErrorReason::runtime_collision_projection_joint_not_in_query, [&] {
                      ValidationCollisionDetails details;
                      details.joint = source_joint;
                      return details;
                    }()));
    }
    projection.source_to_query_indices.push_back(
        static_cast<std::size_t>(std::distance(projection.query_joint_names.begin(), it)));
  }
  if (cell_sources != nullptr) {
    projection.live_sources = bind_cell_model_state(*cell_sources, projection.query_joint_names,
                                                    projection.source_joint_names);
  }
  return Result<RuntimeCollisionStateProjection>::Ok(std::move(projection));
}

bool runtime_collision_projection_continues(
    const RuntimeCollisionStateProjection& live,
    const RuntimeCollisionStateProjection& replacement) noexcept {
  if (live.source_joint_names != replacement.source_joint_names ||
      live.query_joint_names != replacement.query_joint_names ||
      live.source_to_query_indices != replacement.source_to_query_indices ||
      live.template_positions_rad.size() != replacement.template_positions_rad.size()) {
    return false;
  }
  for (std::size_t index = 0U; index < replacement.template_positions_rad.size(); ++index) {
    if (std::find(replacement.source_to_query_indices.begin(),
                  replacement.source_to_query_indices.end(),
                  index) == replacement.source_to_query_indices.end() &&
        !cell_model_state_binds(live.live_sources, index) &&
        live.template_positions_rad[index] != replacement.template_positions_rad[index]) {
      return false;
    }
  }
  return true;
}

void RuntimeCollisionStopCoverageTracker::update_max(std::atomic<std::uint64_t>& target,
                                                     std::uint64_t value) noexcept {
  auto current = target.load(std::memory_order_relaxed);
  while (current < value && !target.compare_exchange_weak(current, value, std::memory_order_relaxed,
                                                          std::memory_order_relaxed)) {
  }
}

void RuntimeCollisionStopCoverageTracker::start(std::uint64_t generation) noexcept {
  current_ticks_.store(0, std::memory_order_relaxed);
  current_queries_.store(0, std::memory_order_relaxed);
  current_unavailable_.store(0, std::memory_order_relaxed);
  for (auto& count : current_unavailable_by_reason_) {
    count.store(0, std::memory_order_relaxed);
  }
  current_max_unavailable_ns_.store(0, std::memory_order_relaxed);
  unavailable_since_ns_.store(-1, std::memory_order_relaxed);
  unavailable_reason_hash_.store(0, std::memory_order_relaxed);
  unavailable_last_event_ns_.store(-1, std::memory_order_relaxed);
  generation_.store(generation, std::memory_order_release);
  windows_started_.fetch_add(1, std::memory_order_relaxed);
}

void RuntimeCollisionStopCoverageTracker::record_tick(std::uint64_t generation) noexcept {
  if (generation == 0 || active_generation() != generation) {
    return;
  }
  current_ticks_.fetch_add(1, std::memory_order_relaxed);
  total_ticks_.fetch_add(1, std::memory_order_relaxed);
}

void RuntimeCollisionStopCoverageTracker::record_observed_source(
    ObservedRobotStateSourceKind source_kind, std::uint64_t source_age_ns) noexcept {
  freshest_source_age_ns_.store(source_age_ns, std::memory_order_relaxed);
  freshest_source_kind_.store(static_cast<int>(source_kind), std::memory_order_relaxed);
}

void RuntimeCollisionStopCoverageTracker::record_query(std::uint64_t generation,
                                                       std::int64_t now_ns) noexcept {
  if (generation == 0 || active_generation() != generation) {
    return;
  }
  current_queries_.fetch_add(1, std::memory_order_relaxed);
  total_queries_.fetch_add(1, std::memory_order_relaxed);
  const auto unavailable_since = unavailable_since_ns_.exchange(-1, std::memory_order_acq_rel);
  if (unavailable_since >= 0 && now_ns > unavailable_since) {
    const auto duration = static_cast<std::uint64_t>(now_ns - unavailable_since);
    update_max(current_max_unavailable_ns_, duration);
    update_max(longest_unavailable_ns_, duration);
  }
}

void RuntimeCollisionStopCoverageTracker::record_unavailable(
    std::uint64_t generation, RuntimeCollisionUnavailableReason reason,
    std::int64_t now_ns) noexcept {
  if (generation == 0 || active_generation() != generation) {
    return;
  }
  current_unavailable_.fetch_add(1, std::memory_order_relaxed);
  const auto reason_index = static_cast<std::size_t>(reason);
  if (reason_index < current_unavailable_by_reason_.size()) {
    current_unavailable_by_reason_[reason_index].fetch_add(1, std::memory_order_relaxed);
  }
  total_unavailable_.fetch_add(1, std::memory_order_relaxed);
  std::int64_t no_interval = -1;
  (void)unavailable_since_ns_.compare_exchange_strong(
      no_interval, now_ns, std::memory_order_acq_rel, std::memory_order_relaxed);
}

bool RuntimeCollisionStopCoverageTracker::should_emit_unavailable(std::uint64_t reason_hash,
                                                                  std::int64_t now_ns) noexcept {
  const auto previous_hash =
      unavailable_reason_hash_.exchange(reason_hash, std::memory_order_acq_rel);
  const auto previous_event_ns = unavailable_last_event_ns_.load(std::memory_order_acquire);
  constexpr std::int64_t kEventPeriodNs = 1'000'000'000;
  if (previous_hash == reason_hash && previous_event_ns >= 0 &&
      now_ns - previous_event_ns < kEventPeriodNs) {
    unavailable_events_suppressed_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  unavailable_last_event_ns_.store(now_ns, std::memory_order_release);
  return true;
}

std::optional<RuntimeCollisionStopCoverageSummary> RuntimeCollisionStopCoverageTracker::complete(
    std::uint64_t generation, std::int64_t now_ns) noexcept {
  if (generation == 0) {
    return std::nullopt;
  }
  std::uint64_t expected = generation;
  if (!generation_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
    return std::nullopt;
  }
  const auto unavailable_since = unavailable_since_ns_.exchange(-1, std::memory_order_acq_rel);
  if (unavailable_since >= 0 && now_ns > unavailable_since) {
    const auto duration = static_cast<std::uint64_t>(now_ns - unavailable_since);
    update_max(current_max_unavailable_ns_, duration);
    update_max(longest_unavailable_ns_, duration);
  }
  RuntimeCollisionStopCoverageSummary summary;
  summary.generation = generation;
  summary.ticks_attempted = current_ticks_.load(std::memory_order_acquire);
  summary.queries_executed = current_queries_.load(std::memory_order_acquire);
  summary.unavailable_ticks = current_unavailable_.load(std::memory_order_acquire);
  summary.longest_unavailable_ns = current_max_unavailable_ns_.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < summary.unavailable_by_reason.size(); ++i) {
    summary.unavailable_by_reason[i] =
        current_unavailable_by_reason_[i].load(std::memory_order_acquire);
  }
  last_generation_.store(generation, std::memory_order_relaxed);
  last_ticks_.store(summary.ticks_attempted, std::memory_order_relaxed);
  last_queries_.store(summary.queries_executed, std::memory_order_relaxed);
  last_unavailable_.store(summary.unavailable_ticks, std::memory_order_relaxed);
  last_max_unavailable_ns_.store(summary.longest_unavailable_ns, std::memory_order_relaxed);
  windows_completed_.fetch_add(1, std::memory_order_relaxed);
  if (summary.ticks_attempted == 0 || summary.queries_executed == 0) {
    zero_check_windows_.fetch_add(1, std::memory_order_relaxed);
  }
  return summary;
}

std::uint64_t RuntimeCollisionStopCoverageTracker::active_generation() const noexcept {
  return generation_.load(std::memory_order_acquire);
}

RuntimeCollisionStopCoverageMetrics RuntimeCollisionStopCoverageTracker::metrics() const noexcept {
  RuntimeCollisionStopCoverageMetrics result;
  result.windows_started = windows_started_.load(std::memory_order_relaxed);
  result.windows_completed = windows_completed_.load(std::memory_order_relaxed);
  result.ticks_attempted = total_ticks_.load(std::memory_order_relaxed);
  result.queries_executed = total_queries_.load(std::memory_order_relaxed);
  result.unavailable_ticks = total_unavailable_.load(std::memory_order_relaxed);
  result.longest_unavailable_ns = longest_unavailable_ns_.load(std::memory_order_relaxed);
  result.zero_check_windows = zero_check_windows_.load(std::memory_order_relaxed);
  result.last_window = {
      last_generation_.load(std::memory_order_relaxed),
      last_ticks_.load(std::memory_order_relaxed),
      last_queries_.load(std::memory_order_relaxed),
      last_unavailable_.load(std::memory_order_relaxed),
      last_max_unavailable_ns_.load(std::memory_order_relaxed),
  };
  result.freshest_source_age_ns = freshest_source_age_ns_.load(std::memory_order_relaxed);
  result.freshest_source_kind = freshest_source_kind_.load(std::memory_order_relaxed);
  result.unavailable_events_suppressed =
      unavailable_events_suppressed_.load(std::memory_order_relaxed);
  return result;
}

namespace {

RuntimeCollisionQueryBundlePtr resolve_runtime_policy(
    const RuntimeCollisionPolicyResolver& resolver, const RuntimeCollisionQueryBundlePtr& base) {
  if (!resolver || !base || !base->world) return base;
  try {
    return resolver(base);
  } catch (...) {
    auto error = MakeError(kErrorValidationCollision,
                           ErrorReason::published_runtime_collision_snapshot_exception);
    try {
      throw;
    } catch (const std::exception& exception) {
      SetCause(error, CauseOf(exception, kErrorValidationCollision, {},
                              ErrorReason::published_runtime_collision_snapshot_exception));
    } catch (...) {
    }
    auto failed = std::make_shared<RuntimeCollisionQueryBundle>();
    failed->source_publication = base;
    failed->resolution_error = std::make_shared<const ErrorDTO>(std::move(error));
    return failed;
  }
}

}  // namespace

void ICollisionWorldSnapshotPublisher::prune_runtime_collision_policies_locked() const {
  std::erase_if(policy_slots_, [](const auto& slot) { return slot.use_count() == 1; });
  std::erase_if(policy_anchors_, [](const auto& row) { return row.second.use_count() == 1; });
}

std::shared_ptr<RuntimeCollisionPolicySlot>
ICollisionWorldSnapshotPublisher::register_runtime_collision_policy(
    RuntimeCollisionQueryBundlePtr initial, RuntimeCollisionPolicyResolver resolver) const {
  auto slot = std::make_shared<RuntimeCollisionPolicySlot>();
  slot->resolver_ = std::move(resolver);
  {
    std::lock_guard lock(policy_mutex_);
    prune_runtime_collision_policies_locked();
    policy_slots_.push_back(slot);
    policy_registered_.store(true);
  }
  // Subscribe before sampling. A writer that already took its snapshot has
  // exposed its base; a writer that follows includes us. Never overwrite a
  // writer's completed exchange with a slow admission-time resolution.
  auto base = published_runtime_collision_query_bundle();
#ifdef MANYFORGE_QUALIFICATION_TIMING
  const auto slot_id = MF_TIMING_ID(slot.get());
  const auto world_id = MF_TIMING_ID(base ? base->world.get() : nullptr);
  const auto revision = base && base->projection_revision
                            ? base->projection_revision->scene_revision.revision_id : 0U;
#endif
  MF_TIMING(SlotResolveStart, slot_id, 0, world_id, revision);
  auto next = resolve_runtime_policy(slot->resolver_, base);
  std::lock_guard lock(policy_mutex_);
  if (initial && initial != base) policy_anchors_.try_emplace(initial.get(), initial);
  if (!slot->published_) {
    if (next && next != base) policy_anchors_.try_emplace(next.get(), next);
#ifdef MANYFORGE_QUALIFICATION_TIMING
    const auto bundle_id = MF_TIMING_ID(next.get());
#endif
    slot->current_.store(std::move(next), std::memory_order_release);
    MF_TIMING(SlotPublish, slot_id, bundle_id, world_id, revision);
  }
  return slot;
}

void ICollisionWorldSnapshotPublisher::publish_runtime_collision_policies(
    RuntimeCollisionQueryBundlePtr base, bool check_current) const {
  if (!policy_registered_.load()) return;
  std::vector<std::shared_ptr<RuntimeCollisionPolicySlot>> slots;
  {
    std::lock_guard lock(policy_mutex_);
    prune_runtime_collision_policies_locked();
    slots = policy_slots_;
  }
  // A prepared successor registers after its incumbent. Publish it first so
  // a handover mid-pass cannot step back to the incumbent's previous world.
  for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
    const auto& slot = *it;
#ifdef MANYFORGE_QUALIFICATION_TIMING
    const auto slot_id = MF_TIMING_ID(slot.get());
    const auto world_id = MF_TIMING_ID(base ? base->world.get() : nullptr);
    const auto revision = base && base->projection_revision
                              ? base->projection_revision->scene_revision.revision_id : 0U;
#endif
    MF_TIMING(SlotResolveStart, slot_id, 0, world_id, revision);
    auto next = resolve_runtime_policy(slot->resolver_, base);
    std::lock_guard lock(policy_mutex_);
    // A synchronous collision-world refresh can race the NRT builder.
    // Only the two retained publishers use this leaf atomic probe.
    if (check_current && published_runtime_collision_query_bundle() != base) return;
    // Base handles already have a retirement owner. A second owner waiting
    // for use_count()==1 would keep the two lists pinned to each other.
    if (next && next != base) policy_anchors_.try_emplace(next.get(), next);
#ifdef MANYFORGE_QUALIFICATION_TIMING
    const auto bundle_id = MF_TIMING_ID(next.get());
#endif
    slot->current_.store(std::move(next), std::memory_order_release);
    MF_TIMING(SlotPublish, slot_id, bundle_id, world_id, revision);
    slot->published_ = true;
  }
}

Result<RuntimeCollisionQueryBundlePtr> load_published_runtime_collision_query_bundle(
    const ICollisionWorldSnapshotPublisher& publisher) {
  RuntimeCollisionQueryBundlePtr bundle;
  try {
    bundle = publisher.published_runtime_collision_query_bundle();
  } catch (const std::exception& e) {
    auto error = MakeError(kErrorValidationCollision,
                           ErrorReason::published_runtime_collision_snapshot_exception);
    SetCause(error, CauseOf(e, kErrorValidationCollision, {},
                            ErrorReason::published_runtime_collision_snapshot_exception));
    return Result<RuntimeCollisionQueryBundlePtr>::Err(std::move(error));
  } catch (...) {
    return Result<RuntimeCollisionQueryBundlePtr>::Err(MakeError(
        kErrorValidationCollision, ErrorReason::published_runtime_collision_snapshot_exception));
  }
  return Result<RuntimeCollisionQueryBundlePtr>::Ok(std::move(bundle));
}

RuntimeCollisionQueryBundlePtr build_runtime_collision_query_bundle(
    CollisionWorldPolicySnapshotBundle bundle,
    std::optional<ProjectionRevisionDTO> projection_revision,
    RuntimeCollisionQueryBundlePtr source_publication) {
  auto runtime_bundle = std::make_shared<RuntimeCollisionQueryBundle>();
  runtime_bundle->source_publication = std::move(source_publication);
  runtime_bundle->projection_revision = std::move(projection_revision);
  runtime_bundle->distance_selection_order_valid = true;
  runtime_bundle->world = std::move(bundle.world);
  runtime_bundle->lookup_order_valid =
      runtime_bundle->world && runtime_collision_lookup_order_is_valid(*runtime_bundle->world);
  if (bundle.policy) {
    auto policy = std::make_shared<CollisionPolicySnapshot>(std::move(*bundle.policy));
    if (runtime_bundle->world) {
      runtime_bundle->selected_distance_pairs =
          build_selected_collision_distance_pairs(*policy);
      auto selection_valid = [](const std::vector<CollisionPairId>& pairs) {
        for (std::size_t i = 0; i < pairs.size(); ++i) {
          const auto& pair = pairs[i];
          if (pair.body_a.empty() || pair.body_b.empty() || !(pair.body_a < pair.body_b) ||
              (i > 0 && !(pairs[i - 1] < pair))) {
            return false;
          }
        }
        return true;
      };
      runtime_bundle->distance_selection_order_valid =
          selection_valid(runtime_bundle->selected_distance_pairs);
    }
    runtime_bundle->policy_index = build_collision_policy_index(*policy);
    runtime_bundle->policy = std::move(policy);
  }
  return runtime_bundle;
}

bool runtime_collision_lookup_order_is_valid(const CollisionWorldSnapshot& world) noexcept {
  return std::adjacent_find(world.bodies.begin(), world.bodies.end(),
                            [](const auto& lhs, const auto& rhs) {
                              return lhs.body_id >= rhs.body_id;
                            }) == world.bodies.end();
}

CollisionEngineStatusMember collision_engine_status_member(CollisionEngineStatus status) noexcept {
  switch (status) {
    case CollisionEngineStatus::kOk:
      return EngineStatus::ok;
    case CollisionEngineStatus::kTimeout:
      return EngineStatus::timeout;
    case CollisionEngineStatus::kUnsupportedGeometry:
      return EngineStatus::unsupported_geometry;
    case CollisionEngineStatus::kDiagnosticIncomplete:
      return EngineStatus::diagnostic_incomplete;
    case CollisionEngineStatus::kCancelled:
      return EngineStatus::cancelled;
    case CollisionEngineStatus::kEngineError:
      return EngineStatus::engine_error;
  }
  return EngineStatus::engine_error;
}

CollisionPairClassificationMember collision_pair_classification_member(
    CollisionPairClassification classification) noexcept {
  switch (classification) {
    case CollisionPairClassification::kBlockingCollision:
      return Classification::blocking_collision;
    case CollisionPairClassification::kAllowedStaticStatic:
      return Classification::allowed_static_static;
    case CollisionPairClassification::kSupportContactStart:
      return Classification::support_contact_start;
    case CollisionPairClassification::kSupportContactContinued:
      return Classification::support_contact_continued;
    case CollisionPairClassification::kSupportContactSeparated:
      return Classification::support_contact_separated;
    case CollisionPairClassification::kSupportContactRecontactViolation:
      return Classification::support_contact_recontact_violation;
    case CollisionPairClassification::kAllowedTouchLink:
      return Classification::allowed_touch_link;
    case CollisionPairClassification::kAllowedContactRule:
      return Classification::allowed_contact_rule;
    case CollisionPairClassification::kDiagnosticIncomplete:
      return Classification::diagnostic_incomplete;
  }
  return Classification::diagnostic_incomplete;
}

namespace {

/// Every raw diagnostic of the engine goes into the error (the generated
/// encoder keeps the first and sets `raw_diagnostics_total`, OD-547 (2); the
/// whole list is in the error's History record); a value is cut at its
/// schema capacity.
constexpr std::size_t kRawDiagnosticValueBytes = 256;

template <class CollisionResultMember>
void fill_collision_failure_diagnostics(std::unique_ptr<CollisionResultMember>& member,
                                        const CollisionValidationDecisionBundle& bundle,
                                        const CollisionClearanceMargins* clearance_margins) {
  const auto* selected = select_collision_failure_record(bundle);
  if (selected == nullptr) {
    return;
  }

  const auto& result = selected->result;
  auto out = std::make_unique<CollisionResultMember>();
  out->waypoint_index = selected->waypoint_index;
  if (result.query_id) {
    out->query_id = *result.query_id;
  }
  out->engine_id = result.engine_id;
  out->engine_version = result.engine_version;
  out->engine_status = collision_engine_status_member(result.engine_status);
  out->decision = collision_decision_member(result.decision);
  out->in_collision = result.in_collision;
  out->normalized_pair_count = result.normalized_pairs.size();
  if (!result.normalized_pairs.empty()) {
    out->first_pair = pair_member(result.normalized_pairs.front());
  }
  out->classified_pair_count = result.normalized_pairs_classified.size();
  const CollisionPairResult* first_failure_pair = nullptr;
  for (const auto& classified : result.normalized_pairs_classified) {
    if (classified.is_first_failure) {
      first_failure_pair = &classified;
      break;
    }
  }
  if (first_failure_pair == nullptr) {
    for (const auto& classified : result.normalized_pairs_classified) {
      if (collision_pair_classification_blocks_dispatch(classified.classification)) {
        first_failure_pair = &classified;
        break;
      }
    }
  }
  if (first_failure_pair != nullptr) {
    out->first_failure_pair = pair_member(first_failure_pair->pair);
    out->first_failure_classification =
        collision_pair_classification_member(first_failure_pair->classification);
    // A depth must be measured for this very pair at the selected sample.
    // The runtime abort diagnostic has a separate contract.
    if constexpr (requires { out->penetration_depth_m; }) {
      const auto pair = canonical_collision_pair(first_failure_pair->pair);
      if (std::any_of(result.normalized_pairs.begin(), result.normalized_pairs.end(),
                      [&](const auto& p) { return canonical_collision_pair(p) == pair; })) {
        for (const auto& item : result.pair_clearances) {
          if (canonical_collision_pair(item.pair) == pair && std::isfinite(item.signed_clearance_m) &&
              item.signed_clearance_m <= 0.0) {
            out->penetration_depth_m = -item.signed_clearance_m;
            break;
          }
        }
        if (!out->penetration_depth_m && result.min_clearance_pair && result.min_clearance_m &&
            canonical_collision_pair(*result.min_clearance_pair) == pair &&
            std::isfinite(*result.min_clearance_m) && *result.min_clearance_m <= 0.0)
          out->penetration_depth_m = -*result.min_clearance_m;
      }
    }
    // A pair that collides only through its clearance margin keeps the
    // validation_collision code; `signed_clearance_m` tells it apart.
    const auto clearance = std::find_if(
        result.clearance_violations.begin(), result.clearance_violations.end(),
        [&](const CollisionPairClearance& violation) {
          return violation.pair == first_failure_pair->pair;
        });
    if (clearance != result.clearance_violations.end()) {
      out->signed_clearance_m = clearance->signed_clearance_m;
      // The clearance rule that holds the pair, and its value.
      if (clearance_margins != nullptr) {
        const auto pair = canonical_collision_pair(first_failure_pair->pair);
        if (const auto* margin = clearance_margins->find(pair)) {
          out->clearance_rule_id = std::string(clearance_margins->rule_id_for(pair));
          out->clearance_m = margin->margin_m;
        }
      }
    }
  }
  if (const auto violation = result.raw_diagnostics.find("contact_release_violation");
      violation != result.raw_diagnostics.end()) {
    out->contact_release_violation = contact_violation_reason(violation->second);
  }
  if (const auto pair = result.raw_diagnostics.find("contact_release_pair");
      pair != result.raw_diagnostics.end()) {
    out->contact_release_pair = pair_member_of_name(pair->second);
  }
  using RawItem = typename decltype(out->raw_diagnostics)::value_type::element_type;
  for (const auto& [key, value] : result.raw_diagnostics) {
    auto item = std::make_unique<RawItem>();
    item->key = key;
    item->value = std::string(link::CutToCeiling(value, kRawDiagnosticValueBytes).text);
    out->raw_diagnostics.push_back(std::move(item));
  }
  member = std::move(out);
}

template <class ContactRuleMember>
bool fill_contact_rule_violation(std::unique_ptr<ContactRuleMember>& member,
                                 const CollisionValidationDecisionBundle& bundle,
                                 const CollisionPolicySnapshot& policy,
                                 const ContactRuleResponse response,
                                 std::optional<std::size_t> initial_contact_pair_count) {
  using PolicyMode = typename decltype(ContactRuleMember::policy_mode)::value_type;
  using ReleaseMode = typename decltype(ContactRuleMember::release_evidence_mode)::value_type;
  using DistanceMode = typename decltype(ContactRuleMember::distance_request_mode)::value_type;
  const auto distance_mode = [](CollisionDistanceRequestMode mode) {
    switch (mode) {
      case CollisionDistanceRequestMode::kNone:
        return DistanceMode::none;
      case CollisionDistanceRequestMode::kSelectedCollidingPairs:
        return DistanceMode::selected_colliding_pairs;
      case CollisionDistanceRequestMode::kAllCollidingPairs:
        return DistanceMode::all_colliding_pairs;
      case CollisionDistanceRequestMode::kAllActivePairs:
        return DistanceMode::all_active_pairs;
    }
    return DistanceMode::none;
  };

  const auto* selected = select_collision_failure_record(bundle);
  if (selected == nullptr) {
    return false;
  }
  const auto violation = selected->result.raw_diagnostics.find("contact_release_violation");
  if (violation == selected->result.raw_diagnostics.end()) {
    // A pair under a contact rule with an end window.
    const auto rule_violation = selected->result.raw_diagnostics.find("contact_rule_violation");
    const auto rule_pair = selected->result.raw_diagnostics.find("contact_rule_pair");
    if (rule_violation == selected->result.raw_diagnostics.end() ||
        rule_pair == selected->result.raw_diagnostics.end()) {
      return false;
    }

    const CollisionPairContactRule* matched_rule = nullptr;
    std::optional<CollisionPairId> matched_pair;
    for (const auto& observed : selected->result.normalized_pairs) {
      const auto canonical = canonical_collision_pair(observed);
      if (collision_pair_name(canonical) != rule_pair->second) {
        continue;
      }
      const auto* rule = policy.contact_rule_for(canonical);
      if (rule != nullptr && contact_rule_kind(*rule) == ContactRuleKind::kWindowedContact) {
        matched_rule = rule;
        matched_pair = canonical;
      }
      break;
    }
    if (matched_rule == nullptr) {
      return false;
    }
    const auto& contact = *matched_rule->contact();

    auto out = std::make_unique<ContactRuleMember>();
    out->classification = selected->result.decision == CollisionDecisionResult::kInconclusiveFail
                              ? Classification::diagnostic_incomplete
                              : Classification::blocking_collision;
    for (const auto& classified : selected->result.normalized_pairs_classified) {
      if (canonical_collision_pair(classified.pair) == *matched_pair) {
        out->classification = collision_pair_classification_member(classified.classification);
        break;
      }
    }
    out->contact_rule_violation =
        contact_violation_reason(native_windowed_contact_violation_reason(rule_violation->second));
    out->collision_rule_id = matched_rule->rule_id;
    out->policy_mode = PolicyMode::contact;
    out->contact_body_a = matched_pair->body_a;
    out->contact_body_b = matched_pair->body_b;
    out->contact_present = true;
    out->end_from_fraction = contact.end_from_fraction;
    out->distance_request_mode = distance_mode(selected->result.distance_request_mode);
    out->evaluated_distance_pair_count = selected->result.evaluated_distance_pair_count;
    out->response = response;
    if (contact.max_penetration_m) {
      out->max_penetration_m = *contact.max_penetration_m;
    }
    if (rule_violation->second == reason_codes::kContactPenetrationExceeded) {
      out->within_penetration_bound = false;
    }
    if (contact.max_compression_step_m) {
      out->max_compression_step_m = *contact.max_compression_step_m;
    }

    const auto raw = [&](const char* key) -> std::optional<std::string_view> {
      const auto it = selected->result.raw_diagnostics.find(key);
      if (it == selected->result.raw_diagnostics.end()) {
        return std::nullopt;
      }
      return std::string_view(it->second);
    };
    if (const auto fraction = raw("contact_rule_sample_fraction")) {
      if (const auto value = number_of(*fraction)) out->sample_fraction = *value;
    }
    if (const auto inside = raw("contact_rule_inside_window")) {
      out->inside_window = *inside == "true";
    }
    if (const auto previous = raw("contact_rule_previous_penetration_m")) {
      if (const auto value = number_of(*previous)) out->previous_penetration_m = *value;
    }

    std::optional<double> signed_clearance;
    for (const auto& clearance : selected->result.pair_clearances) {
      if (canonical_collision_pair(clearance.pair) == *matched_pair &&
          std::isfinite(clearance.signed_clearance_m) && clearance.signed_clearance_m <= 0.0) {
        signed_clearance = clearance.signed_clearance_m;
        break;
      }
    }
    if (!signed_clearance.has_value() && selected->result.min_clearance_pair.has_value() &&
        canonical_collision_pair(*selected->result.min_clearance_pair) == *matched_pair &&
        selected->result.min_clearance_m.has_value() &&
        std::isfinite(*selected->result.min_clearance_m) &&
        *selected->result.min_clearance_m <= 0.0) {
      signed_clearance = *selected->result.min_clearance_m;
    }
    if (signed_clearance.has_value()) {
      out->penetration_depth_m = -*signed_clearance;
      out->current_penetration_m = -*signed_clearance;
    }
    member = std::move(out);
    return true;
  }

  // A tracked pair: a release rule, or a whole-move contact rule with a
  // depth limit.
  const CollisionPairContactRule* matched = nullptr;
  const auto diagnostic_pair = selected->result.raw_diagnostics.find("contact_release_pair");
  if (diagnostic_pair != selected->result.raw_diagnostics.end()) {
    for (const auto& entry : policy.contact_rules) {
      if (contact_rule_is_tracked(entry) &&
          collision_pair_name(canonical_collision_pair(entry.pair)) == diagnostic_pair->second) {
        matched = &entry;
        break;
      }
    }
  }
  if (matched == nullptr) {
    return false;
  }
  const auto* release = matched->release();

  const auto pair = canonical_collision_pair(matched->pair);
  const auto pair_is_present = [&](const CollisionValidationWaypointRecord& record) {
    return std::any_of(record.result.normalized_pairs.begin(), record.result.normalized_pairs.end(),
                       [&](const CollisionPairId& observed) {
                         return canonical_collision_pair(observed) == pair;
                       });
  };
  const auto contact_pair_count = [&](const CollisionValidationWaypointRecord& record) {
    std::size_t count = 0;
    for (const auto& observed : record.result.normalized_pairs) {
      const auto* rule = policy.contact_rule_for(canonical_collision_pair(observed));
      if (rule != nullptr && contact_rule_is_tracked(*rule)) {
        ++count;
      }
    }
    return count;
  };

  if (!initial_contact_pair_count.has_value()) {
    initial_contact_pair_count = bundle.waypoint_records.empty()
                                     ? std::size_t{0}
                                     : contact_pair_count(bundle.waypoint_records.front());
  }
  const bool contact_present = pair_is_present(*selected);

  auto out = std::make_unique<ContactRuleMember>();
  out->classification = selected->result.decision == CollisionDecisionResult::kInconclusiveFail
                            ? Classification::diagnostic_incomplete
                            : Classification::blocking_collision;
  for (const auto& classified : selected->result.normalized_pairs_classified) {
    if (canonical_collision_pair(classified.pair) == pair) {
      out->classification = collision_pair_classification_member(classified.classification);
      break;
    }
  }
  out->contact_rule_violation = contact_violation_reason(violation->second);
  out->collision_rule_id = matched->rule_id;
  out->policy_mode = release == nullptr ? PolicyMode::contact : PolicyMode::release;
  out->contact_body_a = pair.body_a;
  out->contact_body_b = pair.body_b;
  out->contact_present = contact_present;
  out->initial_contact_pair_count = *initial_contact_pair_count;
  out->current_contact_pair_count = contact_pair_count(*selected);
  out->distance_request_mode = distance_mode(selected->result.distance_request_mode);
  out->evaluated_distance_pair_count = selected->result.evaluated_distance_pair_count;
  out->response = response;

  if (release != nullptr) {
    out->release_evidence_mode =
        release->release_evidence_mode == ContactReleaseEvidenceMode::kBinaryContact
            ? ReleaseMode::binary_contact
            : ReleaseMode::signed_penetration;
    if (violation->second == "initial_penetration_exceeds_policy" &&
        release->release_evidence_mode == ContactReleaseEvidenceMode::kSignedPenetration &&
        release->enforce_max_start_penetration) {
      out->max_penetration_m = release->max_start_penetration_m;
    }
  } else {
    out->max_penetration_m = *matched->contact()->max_penetration_m;
    if (violation->second == reason_codes::kContactPenetrationExceeded) {
      out->within_penetration_bound = false;
    }
    if (const auto& step = matched->contact()->max_compression_step_m) {
      out->max_compression_step_m = *step;
    }
  }

  // Metric evidence is emitted only for the violating pair when it is
  // actually present and the engine supplied a finite signed clearance.
  // Binary contact and absent-pair violations deliberately carry no synthetic
  // penetration value.
  if (contact_present && contact_rule_needs_signed_distance(*matched)) {
    for (const auto& clearance : selected->result.pair_clearances) {
      if (canonical_collision_pair(clearance.pair) == pair &&
          std::isfinite(clearance.signed_clearance_m) && clearance.signed_clearance_m <= 0.0) {
        out->penetration_depth_m = -clearance.signed_clearance_m;
        break;
      }
    }
  }
  member = std::move(out);
  return true;
}

}  // namespace

void append_collision_failure_diagnostics(ValidationCollisionDetails& details,
                                          const CollisionValidationDecisionBundle& bundle,
                                          const CollisionClearanceMargins* clearance_margins) {
  fill_collision_failure_diagnostics(details.collision_result, bundle, clearance_margins);
}

void append_collision_failure_diagnostics(ExecutionAbortedDetails& details,
                                          const CollisionValidationDecisionBundle& bundle,
                                          const CollisionClearanceMargins* clearance_margins) {
  fill_collision_failure_diagnostics(details.collision_result, bundle, clearance_margins);
}

bool append_contact_rule_violation(ValidationCollisionDetails& details,
                                   const CollisionValidationDecisionBundle& bundle,
                                   const CollisionPolicySnapshot& policy,
                                   const ContactRuleResponse response,
                                   std::optional<std::size_t> initial_contact_pair_count) {
  return fill_contact_rule_violation(details.contact_rule, bundle, policy, response,
                                     initial_contact_pair_count);
}

bool append_contact_rule_violation(ExecutionAbortedDetails& details,
                                   const CollisionValidationDecisionBundle& bundle,
                                   const CollisionPolicySnapshot& policy,
                                   const ContactRuleResponse response,
                                   std::optional<std::size_t> initial_contact_pair_count) {
  return fill_contact_rule_violation(details.contact_rule, bundle, policy, response,
                                     initial_contact_pair_count);
}

void append_collision_compare_diagnostics(ErrorDTO& error,
                                          const CollisionValidationDecisionBundle& bundle,
                                          const TrajectoryDTO& trajectory,
                                          const ICollisionDiagnosticComparator& comparator) {
  auto* details = DetailsOf<ValidationCollisionDetails>(error);
  const auto* selected = select_collision_failure_record(bundle);
  if (details == nullptr || selected == nullptr || selected->waypoint_index < 0) {
    return;
  }
  const auto waypoint_index = static_cast<std::size_t>(selected->waypoint_index);
  if (waypoint_index >= trajectory.waypoints.size()) {
    return;
  }

  const auto& waypoint = trajectory.waypoints[waypoint_index];
  CollisionQuery query;
  query.query_id = "diagnostic_compare_" + (selected->result.query_id
                                                ? *selected->result.query_id
                                                : std::to_string(selected->waypoint_index));
  query.surface = CollisionSurface::kDiagnosticCompare;
  query.collision_world_revision = bundle.borrowed_world_revision;
  query.policy_revision = selected->result.policy_revision_used;
  query.robot_state.joint_names = trajectory.joint_names;
  query.robot_state.positions_rad = waypoint.positions_rad;
  query.robot_state.velocities_rad_s = waypoint.velocities_rad_s;
  query.waypoint_index = selected->waypoint_index;
  query.state_time_ns = selected->time_from_start_ns;
  query.sampling_mode = CollisionSamplingMode::kWaypointOnly;

  try {
    const auto compared = comparator.compare(query);
    auto out = std::make_unique<link::ErrorDetailsCollisionCollisionCompareT>();
    out->engine_id = compared.engine_id;
    out->engine_status = collision_engine_status_member(compared.engine_status);
    out->decision = collision_decision_member(compared.decision);
    out->in_collision = compared.in_collision;
    out->normalized_pair_count = compared.normalized_pairs.size();
    out->in_collision_match = compared.in_collision == selected->result.in_collision;
    out->decision_match = compared.decision == selected->result.decision;
    out->normalized_pairs_match = compared.normalized_pairs == selected->result.normalized_pairs;
    if (compared.collision_world_revision.has_value()) {
      out->world_revision_id = compared.collision_world_revision->revision_id;
      out->world_content_hash = compared.collision_world_revision->content_hash;
    }
    if (!compared.normalized_pairs.empty()) {
      out->first_pair = pair_member(compared.normalized_pairs.front());
    }
    const CollisionPairResult* compared_failure = nullptr;
    for (const auto& classified : compared.normalized_pairs_classified) {
      if (classified.is_first_failure) {
        compared_failure = &classified;
        break;
      }
    }
    if (compared_failure == nullptr) {
      for (const auto& classified : compared.normalized_pairs_classified) {
        if (collision_pair_classification_blocks_dispatch(classified.classification)) {
          compared_failure = &classified;
          break;
        }
      }
    }
    if (compared_failure != nullptr) {
      out->first_failure_pair = pair_member(compared_failure->pair);
      out->first_failure_classification =
          collision_pair_classification_member(compared_failure->classification);
    }
    details->collision_compare = std::move(out);
  } catch (const std::exception& e) {
    SetCause(error, CauseOf(e, kErrorValidationCollision, {},
                            ErrorReason::collision_diagnostic_compare_failed));
  } catch (...) {
    SetCause(error, MakeError(kErrorValidationCollision,
                              ErrorReason::collision_diagnostic_compare_failed));
  }
}

bool collision_policy_has_spring_rule(const CollisionPolicySnapshot& policy) noexcept {
  return std::any_of(policy.contact_rules.begin(), policy.contact_rules.end(),
                     [](const CollisionPairContactRule& rule) {
                       return rule.contact() != nullptr &&
                              rule.contact()->max_compression_step_m.has_value();
                     });
}

Result<TrajectoryDTO> densify_for_spring_contact(
    const TrajectoryDTO& trajectory,
    const std::function<Result<Vector3DTO>(const RobotStateDTO&)>& tcp_position,
    const double max_travel_m, const std::size_t max_samples) {
  if (trajectory.waypoints.size() < 2U || !(max_travel_m > 0.0)) {
    return Result<TrajectoryDTO>::Ok(trajectory);
  }
  RobotStateDTO state;
  state.joint_names = trajectory.joint_names;
  std::vector<Vector3DTO> positions;
  positions.reserve(trajectory.waypoints.size());
  for (const auto& waypoint : trajectory.waypoints) {
    state.positions_rad = waypoint.positions_rad;
    auto position = tcp_position(state);
    if (!position.ok()) {
      auto error =
          MakeError(kErrorValidationCollision, ErrorReason::spring_sample_densification_failed);
      SetCause(error, position.error());
      return Result<TrajectoryDTO>::Err(std::move(error));
    }
    positions.push_back(position.value());
  }
  // The same sub-step count for every segment keeps the fractions.
  std::size_t steps = 1U;
  for (std::size_t index = 1; index < positions.size(); ++index) {
    const auto& a = positions[index - 1U];
    const auto& b = positions[index];
    const double travel = std::sqrt((b.x_m - a.x_m) * (b.x_m - a.x_m) +
                                    (b.y_m - a.y_m) * (b.y_m - a.y_m) +
                                    (b.z_m - a.z_m) * (b.z_m - a.z_m));
    const double needed = std::ceil(travel / max_travel_m - 1e-9);
    if (!std::isfinite(needed) ||
        needed * static_cast<double>(trajectory.waypoints.size() - 1U) >
            static_cast<double>(max_samples)) {
      ValidationCollisionDetails details;
      details.max_samples = max_samples;
      return Result<TrajectoryDTO>::Err(MakeError(kErrorValidationCollision,
                                                  ErrorReason::spring_sample_budget_exceeded,
                                                  std::move(details)));
    }
    steps = std::max(steps, static_cast<std::size_t>(needed));
  }
  if (steps == 1U) {
    return Result<TrajectoryDTO>::Ok(trajectory);
  }
  const auto lerp = [](const std::vector<double>& from, const std::vector<double>& to,
                       const double alpha) {
    if (from.size() != to.size()) {
      return std::vector<double>{};
    }
    std::vector<double> result(from.size());
    for (std::size_t joint = 0; joint < from.size(); ++joint) {
      result[joint] = from[joint] + alpha * (to[joint] - from[joint]);
    }
    return result;
  };
  TrajectoryDTO dense = trajectory;
  dense.waypoints.clear();
  dense.waypoints.reserve((trajectory.waypoints.size() - 1U) * steps + 1U);
  dense.waypoints.push_back(trajectory.waypoints.front());
  for (std::size_t index = 1; index < trajectory.waypoints.size(); ++index) {
    const auto& from = trajectory.waypoints[index - 1U];
    const auto& to = trajectory.waypoints[index];
    for (std::size_t step = 1; step < steps; ++step) {
      const double alpha = static_cast<double>(step) / static_cast<double>(steps);
      TrajectoryWaypointDTO sample;
      sample.time_from_start_s =
          from.time_from_start_s + alpha * (to.time_from_start_s - from.time_from_start_s);
      sample.positions_rad = lerp(from.positions_rad, to.positions_rad, alpha);
      sample.velocities_rad_s = lerp(from.velocities_rad_s, to.velocities_rad_s, alpha);
      sample.accelerations_rad_s2 =
          lerp(from.accelerations_rad_s2, to.accelerations_rad_s2, alpha);
      dense.waypoints.push_back(std::move(sample));
    }
    dense.waypoints.push_back(to);
  }
  return Result<TrajectoryDTO>::Ok(std::move(dense));
}

}  // namespace manyforge::core
