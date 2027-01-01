#include <manyforge_core/io_rule_stop_response.hpp>
#include <manyforge_core/detail/lookahead_retirement_timing.hpp>
#include <manyforge_core/detail/qualification_timing.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <string_view>
#include <map>
#include <set>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/cache/trajectory_cache_compatibility.hpp>
#include <manyforge_core/cache/trajectory_cache_intent.hpp>
#include <manyforge_core/collision/collision_policy_evaluator.hpp>
#include <manyforge_core/collision/collision_rule_resolver.hpp>
#include <manyforge_core/collision/collision_world_snapshot_builder.hpp>
#include <manyforge_core/detail/motion_resume_intent.hpp>
#include <manyforge_core/execution_admission_support.hpp>
#include <manyforge_core/execution_collision_support.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/execution_interrupt_support.hpp>
#include <manyforge_core/execution_kernel.hpp>
#include <manyforge_core/execution_stop_support.hpp>
#include <manyforge_core/geometry/pose_math.hpp>
#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/motion_target_resolution.hpp>
#include <manyforge_core/prepared_operation_participant_codec.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/types/spring_back_return_point.hpp>
#include <manyforge_core/trajectory/trajectory_sampler.hpp>
#include <manyforge_core/trajectory/trajectory_splice.hpp>
#include <manyforge_core/types/error_code_mapping.hpp>
#include <manyforge_core/types/reason_codes.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/time/stuck_drain_wait.hpp>
#include <manyforge_core/time/received_sample_age.hpp>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <pthread.h>

namespace manyforge::core {
namespace {

#ifdef MANYFORGE_QUALIFICATION_TIMING
// One process-local identity per preparation or withdrawal, even across
// repeated calls for the same operation. The synchronous planner and client
// share the calling thread. Only the replacement crosses a thread boundary.
std::atomic<std::uint64_t> next_planning_trace{1};
struct PlanningTrace {
  const std::uint64_t previous;
  explicit PlanningTrace(std::uint64_t id)
      : previous(std::exchange(detail::planning_trace_id, id)) {}
  ~PlanningTrace() { detail::planning_trace_id = previous; }
};

thread_local std::uint64_t withdrawing_trace{};
struct StopWithdrawal {
  const std::uint64_t trace = next_planning_trace.fetch_add(1, std::memory_order_relaxed);
  const ExecutionKernel* kernel;
  StopWithdrawal(const ExecutionKernel* owner, unsigned kind, std::uint64_t source)
      : kernel(owner) {
    MF_TIMING(StopT0, trace, MF_TIMING_ID(kernel), kind, source);
    withdrawing_trace = trace;
  }
  void finish(bool skipped = false) {
    MF_TIMING(StopT3, trace, MF_TIMING_ID(kernel), skipped, 0);
    withdrawing_trace = 0;
  }
  ~StopWithdrawal() {
    if (withdrawing_trace == trace) finish(true);
  }
};
#endif

thread_local const ExecutionKernel* current_execution_worker = nullptr;
thread_local const ExecutionKernel* current_engine_timer = nullptr;
struct EngineTimerScope {
  const ExecutionKernel* previous;
  explicit EngineTimerScope(const ExecutionKernel* owner)
      : previous(current_engine_timer) { current_engine_timer = owner; }
  ~EngineTimerScope() { current_engine_timer = previous; }
};
struct ExecutionWorkerScope {
  const ExecutionKernel* previous;
  explicit ExecutionWorkerScope(const ExecutionKernel* owner)
      : previous(current_execution_worker) { current_execution_worker = owner; }
  ~ExecutionWorkerScope() { current_execution_worker = previous; }
};
// Set only on this engine's motion worker (OD-175 D1): the take-over's
// "prove" step runs there and nowhere else. `current_execution_worker` is
// also set on the preparation thread, so it cannot tell the two apart. Read
// only by its own thread: no shared read and no lock.
thread_local const ExecutionKernel* current_motion_worker = nullptr;
struct MotionWorkerScope {
  const ExecutionKernel* previous;
  explicit MotionWorkerScope(const ExecutionKernel* owner)
      : previous(current_motion_worker) { current_motion_worker = owner; }
  ~MotionWorkerScope() { current_motion_worker = previous; }
};

[[nodiscard]] bool resolved_scale_target_matches(const ResolvedRuntimeScaleCommandDTO& command,
                                                 const ResolvedExecutionBindingDTO& binding);
[[nodiscard]] bool resolved_scale_command_well_formed(
    const ResolvedRuntimeScaleCommandDTO& command);
[[nodiscard]] ResolvedRuntimeScaleAcceptedDTO make_scale_acceptance(
    const ResolvedRuntimeScaleCommandDTO& command, std::uint64_t sequence,
    std::int64_t accepted_at_ns);

std::optional<std::int64_t> motion_replacement_elapsed_ns(std::int64_t now,
                                                          std::int64_t started) noexcept {
  if (now < started) return std::nullopt;
  const auto elapsed = static_cast<std::uint64_t>(now) - static_cast<std::uint64_t>(started);
  if (elapsed > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    return std::nullopt;
  return static_cast<std::int64_t>(elapsed);
}

void trace_moving_core_phase(const MovingReplacementInputDTO* replacement,
                             const char* phase, std::int64_t started,
                             std::int64_t finished, std::size_t points) {
  if (!replacement) return;
  const auto written = std::fprintf(stderr,
      "manyforge_moving_core_phase source_goal=%llu/%u/%u phase=%s started_ns=%lld finished_ns=%lld elapsed_ns=%lld points=%zu\n",
      static_cast<unsigned long long>(replacement->source_goal.operation_id.value()),
      replacement->source_goal.ordinal, replacement->source_goal.generation, phase,
      static_cast<long long>(started), static_cast<long long>(finished),
      static_cast<long long>(finished - started), points);
  static_cast<void>(written);
}

void resolve_motion_execution_timeout(ExecuteRequestDTO& request, const TrajectoryDTO& trajectory) {
  if (!request.trajectory_relative_timeout) return;
  const double duration =
      trajectory.waypoints.empty() ? 0.0 : trajectory.waypoints.back().time_from_start_s;
  const double budget =
      trajectory_execution_budget_s(duration, request.timeouts.execution_timeout_s);
  if (!std::isfinite(duration) || duration < 0.0 || !std::isfinite(budget) ||
      budget >= static_cast<double>(std::numeric_limits<std::int64_t>::max()) / 1e9) {
    throw ProblemError("timeouts.execution_timeout_s", ProblemKind::out_of_range);
  }
  request.timeouts.execution_timeout_s = budget;
}

ErrorDTO stale_control_command_error() {
  return MakeError(kErrorInvalidRequest, ErrorReason::stale_control_command);
}

// The error of a port call that threw: `code` with `reason`. A ManyForge
// error (TypedError, ProblemError) becomes its typed cause (C18); any other
// exception came from outside ManyForge and its text becomes external_text
// (OD-516 (3.1)).
[[nodiscard]] ErrorDTO caught_exception_error(const std::string_view code,
                                              const ErrorReason reason,
                                              const std::exception& error) {
  auto out = MakeError(code, reason);
  if (dynamic_cast<const TypedError*>(&error) != nullptr ||
      dynamic_cast<const ProblemError*>(&error) != nullptr) {
    SetCause(out, CauseOf(error, code, {}));
  } else {
    SetExternalText(out, error.what());
  }
  return out;
}

// The typed details of `error` as `Arm`, set empty first when the error has
// no members yet (its code's arm).
template <class Arm>
[[nodiscard]] Arm& arm_of(ErrorDTO& error) {
  if (auto* details = DetailsOf<Arm>(error)) return *details;
  error.details.Set(Arm{});
  return *DetailsOf<Arm>(error);
}

// The error of a port call that threw something other than a std::exception:
// `code` with `reason`, caused by `unknown_non_std_exception`.
[[nodiscard]] ErrorDTO caught_non_std_exception_error(const std::string_view code,
                                                      const ErrorReason reason) {
  auto out = MakeError(code, reason);
  SetCause(out, MakeError(error_codes::kUnknownNonStdException));
  return out;
}

// Per-attempt state: keeps terminal acknowledgement behind the complete
// normal-completion event/outcome batch without holding a lock across event
// subscriber callbacks.
class CompletionPublicationGuard {
 public:
  CompletionPublicationGuard(std::atomic<std::uint64_t>& owner, std::uint64_t execution_id)
      : owner_(owner), execution_id_(execution_id) {
    std::uint64_t expected = 0;
    if (!owner_.compare_exchange_strong(expected, execution_id_, std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
      throw TypedError(
          MakeError(kErrorInvariantViolation, ErrorReason::completion_publication_overlapping));
    }
  }

  CompletionPublicationGuard(const CompletionPublicationGuard&) = delete;
  CompletionPublicationGuard& operator=(const CompletionPublicationGuard&) = delete;

  ~CompletionPublicationGuard() {
    std::uint64_t expected = execution_id_;
    if (!owner_.compare_exchange_strong(expected, 0, std::memory_order_release,
                                        std::memory_order_relaxed)) {
      // Only a defect changes the owner; it is left as found, so a later
      // publication attempt is refused as overlapping by the worker's own path.
      (void)std::fprintf(
          stderr, "manyforge_fault code=%.*s execution_id=%llu observed=%llu\n",
          static_cast<int>(error_codes::kCompletionPublicationOwnerChanged.size()),
          error_codes::kCompletionPublicationOwnerChanged.data(),
          static_cast<unsigned long long>(execution_id_),
          static_cast<unsigned long long>(expected));
    }
  }

 private:
  std::atomic<std::uint64_t>& owner_;
  std::uint64_t execution_id_;
};

void update_atomic_max(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept {
  auto current = target.load(std::memory_order_relaxed);
  while (current < value && !target.compare_exchange_weak(current, value, std::memory_order_relaxed,
                                                          std::memory_order_relaxed)) {
  }
}

Result<ControlledStateDTO> controlled_state_for_binding(const ExecuteRequestDTO& request,
                                                        const RobotStateDTO& observed) {
  const auto reject_state = [](const ErrorReason reason) {
    return Result<ControlledStateDTO>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  if (observed.joint_names.empty() ||
      observed.joint_names.size() != observed.positions_rad.size() ||
      (!observed.velocities_rad_s.empty() &&
       observed.velocities_rad_s.size() != observed.joint_names.size())) {
    return reject_state(ErrorReason::observed_angular_state_shape_mismatch);
  }
  const auto& expected_names = request.binding.model_group_binding.compiled_joint_names;
  if (request.binding.resources.empty() ||
      request.binding.resources.size() != expected_names.size()) {
    return reject_state(ErrorReason::resolved_resource_projection_shape_mismatch);
  }

  std::unordered_map<std::string, std::size_t> observed_index;
  observed_index.reserve(observed.joint_names.size());
  for (std::size_t index = 0U; index < observed.joint_names.size(); ++index) {
    if (observed.joint_names[index].empty() ||
        !observed_index.emplace(observed.joint_names[index], index).second) {
      return reject_state(ErrorReason::observed_angular_state_identity_invalid);
    }
  }

  std::vector<CoordinatePositionDTO> positions;
  positions.reserve(expected_names.size());
  std::optional<std::vector<CoordinateVelocityDTO>> velocities;
  if (!observed.velocities_rad_s.empty()) {
    velocities.emplace();
    velocities->reserve(expected_names.size());
  }
  for (const auto& name : expected_names) {
    const auto found = observed_index.find(name);
    if (found == observed_index.end()) {
      return reject_state(ErrorReason::resolved_resource_missing_from_observed_state);
    }
    positions.emplace_back(AngularPositionDTO{observed.positions_rad[found->second]});
    if (velocities.has_value()) {
      velocities->emplace_back(AngularVelocityDTO{observed.velocities_rad_s[found->second]});
    }
  }

  ControlledStateDTO state{request.binding.controllable_component_id,
                           request.binding.command_target_id,
                           request.binding.control_domain_id,
                           request.binding.control_domain_revision,
                           request.binding.control_binding_id,
                           request.binding.control_binding_revision,
                           request.binding.controller_topology_id,
                           request.binding.topology_revision,
                           request.binding.control_route_id,
                           request.binding.active_control_configuration_id,
                           request.binding.active_control_configuration_generation,
                           request.binding.resources,
                           expected_names,
                           std::move(positions),
                           std::move(velocities)};
  if (auto validation = validate_controlled_state(state); !validation.ok()) {
    return Result<ControlledStateDTO>::Err(validation.error());
  }
  return Result<ControlledStateDTO>::Ok(std::move(state));
}

Result<ControlledStateDTO> controlled_state_for_publication(
    const ExecuteRequestDTO& request, const ObservedStatePublicationDTO& publication,
    const std::int64_t now_ns) {
  const auto reject_state = [](const ErrorReason reason) {
    return Result<ControlledStateDTO>::Err(MakeError(kErrorStartStateMismatch, reason));
  };
  if (auto validation = validate_observed_state_publication(publication, now_ns);
      !validation.ok()) {
    return Result<ControlledStateDTO>::Err(validation.error());
  }
  const auto& binding = request.binding;
  const auto& snapshot = publication.snapshot;
  if (publication.controllable_component_id != binding.controllable_component_id ||
      publication.command_target_id != binding.command_target_id ||
      publication.control_domain_id != binding.control_domain_id ||
      publication.control_domain_revision != binding.control_domain_revision ||
      publication.control_binding_id != binding.control_binding_id ||
      publication.control_binding_revision != binding.control_binding_revision ||
      publication.controller_topology_id != binding.controller_topology_id ||
      publication.topology_revision != binding.topology_revision ||
      publication.control_route_id != binding.control_route_id ||
      publication.active_control_configuration_id != binding.active_control_configuration_id ||
      publication.active_control_configuration_generation !=
          binding.active_control_configuration_generation ||
      publication.provider_instance_id != binding.provider_instance_id ||
      publication.provider_manifest_id != binding.provider_manifest_id ||
      publication.provider_manifest_revision != binding.provider_manifest_revision ||
      publication.runtime_epoch != binding.provider_runtime_epoch) {
    return reject_state(ErrorReason::addressed_observed_state_identity_mismatch);
  }
  if (snapshot.resources != binding.resources ||
      snapshot.joint_names != binding.model_group_binding.compiled_joint_names ||
      snapshot.positions.size() != snapshot.resources.size() ||
      (snapshot.velocities.has_value() &&
       snapshot.velocities->size() != snapshot.resources.size())) {
    return reject_state(ErrorReason::addressed_observed_state_projection_mismatch);
  }
  ControlledStateDTO state{binding.controllable_component_id,
                           binding.command_target_id,
                           binding.control_domain_id,
                           binding.control_domain_revision,
                           binding.control_binding_id,
                           binding.control_binding_revision,
                           binding.controller_topology_id,
                           binding.topology_revision,
                           binding.control_route_id,
                           binding.active_control_configuration_id,
                           binding.active_control_configuration_generation,
                           binding.resources,
                           snapshot.joint_names,
                           snapshot.positions,
                           snapshot.velocities};
  if (auto validation = validate_controlled_state(state); !validation.ok()) {
    return Result<ControlledStateDTO>::Err(validation.error());
  }
  return Result<ControlledStateDTO>::Ok(std::move(state));
}

/// Resolve the cell rules and the request's rules once against the
/// inventory's collision world and install the contact and release rules into
/// its policy. Returns the clearance margins of the same table.
[[nodiscard]] Result<std::shared_ptr<const CollisionClearanceMargins>> install_contact_rules(
    const std::vector<CollisionRule>& move_rules, const std::vector<CollisionRule>& cell_rules,
    CollisionWorldLeaseInventory& inventory,
    CollisionRuleResolution phase = CollisionRuleResolution::kAdmission) {
  using Margins = Result<std::shared_ptr<const CollisionClearanceMargins>>;
  if (!inventory.bundle.world || !inventory.bundle.policy.has_value()) {
    if (move_rules.empty()) {
      return Margins::Ok(nullptr);
    }
    return Margins::Err(MakeError(kErrorInvalidCollisionRule, ErrorReason::collision_rules_world_unavailable));
  }
  auto resolved = resolve_collision_rules(*inventory.bundle.world, *inventory.bundle.policy,
                                          cell_rules, move_rules, phase);
  if (!resolved.ok()) {
    return Margins::Err(resolved.error());
  }
  auto& table = resolved.value();
  if (table.contact_rules != inventory.bundle.policy->contact_rules) {
    CollisionPolicySnapshot effective = *inventory.bundle.policy;
    effective.contact_rules = std::move(table.contact_rules);
    if (tracked_contact_rule_count(effective) > RuntimeCollisionQuerySession::kMaxSupportContacts) {
      link::ErrorDetailsCollisionT details;
      details.tracked_pair_count = tracked_contact_rule_count(effective);
      details.capacity = RuntimeCollisionQuerySession::kMaxSupportContacts;
      return Margins::Err(MakeError(kErrorInvalidCollisionRule,
                                    ErrorReason::collision_rules_tracked_pair_capacity_exceeded,
                                    std::move(details)));
    }
    effective.require_full_diagnostics = true;
    try {
      effective.revision.content_hash =
          logical_scene_identity::ComputeCollisionPolicyContentDigest(effective).value();
    } catch (const std::exception& error) {
      // The content identity's typed problem (OD-516 (3.1)).
      return Margins::Err(CauseOf(error, kErrorInvariantViolation, {},
                                  ErrorReason::resolved_collision_rules_identity_failed));
    }
    inventory.bundle.policy = std::move(effective);
  }
  return Margins::Ok(std::move(table.clearance_margins));
}

/// The id of the request's contact or release rule when it has exactly one.
[[nodiscard]] std::string single_contact_rule_id(const ExecuteRequestDTO& request) {
  const CollisionRule* found = nullptr;
  for (const auto& rule : request.collision_rules) {
    if (std::holds_alternative<CollisionClearanceRule>(rule.value)) {
      continue;
    }
    if (found != nullptr) {
      return {};
    }
    found = &rule;
  }
  return found != nullptr ? found->rule_id : std::string{};
}

/// Whether two requests have the same contact and release rules.
[[nodiscard]] bool same_contact_rules(const ExecuteRequestDTO& left,
                                      const ExecuteRequestDTO& right) {
  const auto contact_rules = [](const ExecuteRequestDTO& request) {
    std::vector<CollisionRule> rules;
    for (const auto& rule : request.collision_rules) {
      if (!std::holds_alternative<CollisionClearanceRule>(rule.value)) {
        rules.push_back(rule);
      }
    }
    return rules;
  };
  return contact_rules(left) == contact_rules(right);
}

/// A joined path's hand-over knot in its collision curve: the first waypoint
/// at or after the cut (OD-658). The successor's contact windows start there,
/// in pre-send validation and in the runtime look-ahead alike.
[[nodiscard]] std::size_t hand_over_index(const TrajectoryDTO& curve, const double cut_s) {
  return static_cast<std::size_t>(
      std::lower_bound(curve.waypoints.begin(), curve.waypoints.end(), cut_s,
                       [](const TrajectoryWaypointDTO& point, const double time_s) {
                         return point.time_from_start_s < time_s;
                       }) -
      curve.waypoints.begin());
}

[[nodiscard]] bool has_contact_rules(const ExecuteRequestDTO& request) noexcept {
  return std::any_of(request.collision_rules.begin(), request.collision_rules.end(),
                     [](const CollisionRule& rule) {
                       return !std::holds_alternative<CollisionClearanceRule>(rule.value);
                     });
}

[[nodiscard]] const CollisionWorldBody* find_collision_body(
    const CollisionWorldSnapshot& world, const CollisionBodyId& body_id) noexcept {
  const auto found =
      std::lower_bound(world.bodies.begin(), world.bodies.end(), body_id,
                       [](const CollisionWorldBody& candidate, const CollisionBodyId& selected) {
                         return candidate.body_id < selected;
                       });
  return found != world.bodies.end() && found->body_id == body_id ? &*found : nullptr;
}

[[nodiscard]] bool carried_detached_scene_pair(const CollisionWorldSnapshot& world,
                                               const CollisionPairId& pair) noexcept {
  const auto* first = find_collision_body(world, pair.body_a);
  const auto* second = find_collision_body(world, pair.body_b);
  if (first == nullptr || second == nullptr ||
      first->owner_kind != CollisionOwnerKind::kSceneResource ||
      second->owner_kind != CollisionOwnerKind::kSceneResource) {
    return false;
  }
  return first->parent_body_id.has_value() != second->parent_body_id.has_value();
}

[[nodiscard]] std::vector<CollisionPairId> dynamic_carried_start_contact_pairs(
    const CollisionWorldSnapshot& world, const std::vector<CollisionPairId>& start_pairs,
    const CollisionPolicySnapshot& policy) {
  std::vector<CollisionPairId> discovered;
  for (const auto& pair : start_pairs) {
    // A pair under a contact or release rule keeps its rule.
    if (!carried_detached_scene_pair(world, pair) || policy.contact_rule_for(pair) != nullptr) {
      continue;
    }
    discovered.push_back(pair);
  }
  std::sort(discovered.begin(), discovered.end());
  discovered.erase(std::unique(discovered.begin(), discovered.end()), discovered.end());
  return discovered;
}

[[nodiscard]] std::vector<CollisionPairId> dynamic_carried_start_contact_pairs(
    const CollisionWorldSnapshot& world, const CollisionValidationDecisionBundle& validation,
    const CollisionPolicySnapshot& policy) {
  const auto first_waypoint = std::find_if(
      validation.waypoint_records.begin(), validation.waypoint_records.end(),
      [](const CollisionValidationWaypointRecord& record) { return record.waypoint_index == 0; });
  if (first_waypoint == validation.waypoint_records.end()) {
    return {};
  }
  // Only real contacts; a pair reported only through its clearance margin is
  // not a contact.
  const auto& result = first_waypoint->result;
  std::vector<CollisionPairId> contacts;
  for (const auto& pair : result.normalized_pairs) {
    if (std::none_of(result.clearance_violations.begin(), result.clearance_violations.end(),
                     [&](const CollisionPairClearance& violation) {
                       return violation.pair == pair;
                     })) {
      contacts.push_back(pair);
    }
  }
  return dynamic_carried_start_contact_pairs(world, contacts, policy);
}

// Discovered start contacts become release-rule pairs, which keep margin 0.
[[nodiscard]] std::shared_ptr<const CollisionClearanceMargins> without_clearance_pairs(
    const std::shared_ptr<const CollisionClearanceMargins>& margins,
    const std::vector<CollisionPairId>& removed) {
  if (!margins) {
    return nullptr;
  }
  auto kept = std::make_shared<CollisionClearanceMargins>(*margins);
  std::erase_if(kept->pairs, [&](const CollisionPairMargin& entry) {
    return std::binary_search(removed.begin(), removed.end(), entry.pair);
  });
  return kept->pairs.empty() ? nullptr : std::move(kept);
}

[[nodiscard]] Result<CollisionPolicySnapshot> with_dynamic_carried_start_contacts(
    const CollisionPolicySnapshot& base, const std::vector<CollisionPairId>& discovered) {
  if (discovered.empty()) {
    return Result<CollisionPolicySnapshot>::Ok(base);
  }
  CollisionPolicySnapshot overlay = base;
  const auto tracked_count = tracked_contact_rule_count(overlay);
  if (tracked_count + discovered.size() > RuntimeCollisionQuerySession::kMaxSupportContacts) {
    link::ErrorDetailsCollisionT details;
    details.configured_count = tracked_count;
    details.discovered_count = discovered.size();
    return Result<CollisionPolicySnapshot>::Err(
        MakeError(kErrorValidationCollision, ErrorReason::dynamic_start_contact_capacity_exceeded,
                  std::move(details)));
  }
  for (const auto& pair : discovered) {
    // The default release is strict: touching at the start may release
    // monotonically, penetration is refused, and recontact and final contact
    // are forbidden. A release rule on the move grants anything wider.
    overlay.contact_rules.push_back(CollisionPairContactRule{
        pair, std::string(kAutomaticStartReleaseRuleId), CollisionReleaseRule{}});
  }
  std::sort(overlay.contact_rules.begin(), overlay.contact_rules.end(),
            [](const CollisionPairContactRule& left, const CollisionPairContactRule& right) {
              return left.pair < right.pair;
            });
  overlay.require_full_diagnostics = true;
  try {
    overlay.revision.content_hash =
        logical_scene_identity::ComputeCollisionPolicyContentDigest(overlay).value();
  } catch (const std::exception& error) {
    // The content identity's typed problem (OD-516 (3.1)).
    return Result<CollisionPolicySnapshot>::Err(
        CauseOf(error, kErrorInvariantViolation, {},
                ErrorReason::dynamic_start_contact_rule_identity_failed));
  }
  return Result<CollisionPolicySnapshot>::Ok(std::move(overlay));
}

[[nodiscard]] RuntimeCollisionPolicyResolver runtime_collision_policy_resolver(
    std::shared_ptr<const std::vector<CollisionRule>> cell_rules,
    const std::vector<CollisionRule>& move_rules,
    const std::vector<CollisionPairId>& start_contacts) {
  // A row without selectors supplies planning clearance only. Excluding it
  // avoids expanding robot x environment on every pose update. Keep selected
  // clearance rows because they can override a cell contact rule.
  const auto selected = [](const std::vector<CollisionRule>& rules) {
    std::vector<CollisionRule> out;
    for (const auto& rule : rules) {
      if (rule.has_selections()) out.push_back(rule);
    }
    return out;
  };
  auto cell = cell_rules ? selected(*cell_rules) : std::vector<CollisionRule>{};
  auto move = selected(move_rules);
  if (cell.empty() && move.empty() && start_contacts.empty()) return {};
  return [cell = std::move(cell), move = std::move(move), start_contacts](
             RuntimeCollisionQueryBundlePtr base) -> RuntimeCollisionQueryBundlePtr {
    if (!base || !base->world || !base->policy) {
      return base;
    }
    const auto failure = [&base](ErrorDTO error) {
      auto failed = std::make_shared<RuntimeCollisionQueryBundle>();
      failed->source_publication = base;
      failed->resolution_error = std::make_shared<const ErrorDTO>(std::move(error));
      return failed;
    };
    CollisionWorldLeaseInventory inventory;
    inventory.bundle = CollisionWorldPolicySnapshotBundle{base->world, *base->policy};
    auto installed = install_contact_rules(move, cell, inventory,
                                           CollisionRuleResolution::kRuntimeRefresh);
    if (!installed.ok()) {
      return failure(std::move(installed.error()));
    }
    auto& effective = *inventory.bundle.policy;
    // Re-evaluate only admitted start pairs. Scene changes can remove their
    // eligibility or give them an authored contact or release rule.
    auto eligible = dynamic_carried_start_contact_pairs(*base->world, start_contacts, effective);
    std::erase_if(eligible, [&](const CollisionPairId& pair) {
      return effective.static_pair(pair) ||
             (base->policy_index && base->policy_index->touch_link_index.contains(pair));
    });
    if (!eligible.empty()) {
      auto overlay = with_dynamic_carried_start_contacts(effective, eligible);
      if (!overlay.ok()) {
        return failure(std::move(overlay.error()));
      }
      effective = std::move(overlay.value());
    }
    if (effective == *base->policy) {
      return base;
    }
    return build_runtime_collision_query_bundle(
        std::move(inventory.bundle), base->projection_revision, base);
  };
}

[[nodiscard]] ErrorDTO dynamic_carried_start_contact_query_error(const CollisionResult& result) {
  // Every one of the engine's own diagnostics (library text), each cut at
  // its text ceiling (OD-516 (3.5)); the list is whole (OD-547 (2): a
  // carrier's encoder keeps the first and sets the total).
  link::ErrorDetailsCollisionT details;
  details.engine_status = runtime_collision_engine_status_name(result.engine_status);
  details.engine_diagnostics.reserve(result.raw_diagnostics.size());
  for (const auto& [key, value] : result.raw_diagnostics) {
    auto entry = std::make_unique<link::ErrorDetailsCollisionEngineDiagnosticsItemT>();
    entry->key = std::string(link::CutToCeiling(key, 128U).text);
    entry->value = std::string(link::CutToCeiling(value, 256U).text);
    details.engine_diagnostics.push_back(std::move(entry));
  }
  return MakeError(kErrorValidationCollision, ErrorReason::dynamic_start_contact_query_inconclusive,
                   std::move(details));
}

using ThreadSafetyMember =
    decltype(link::ErrorDetailsValidationDeferralT::runtime_engine_thread_safety)::value_type;

ThreadSafetyMember collision_thread_safety_member(
    CollisionEngineThreadSafetyClass thread_safety) noexcept {
  switch (thread_safety) {
    case CollisionEngineThreadSafetyClass::kSingleContextExclusive:
      return ThreadSafetyMember::single_context_exclusive;
    case CollisionEngineThreadSafetyClass::kImmutableModelWorkerData:
      return ThreadSafetyMember::immutable_model_worker_data;
    case CollisionEngineThreadSafetyClass::kProcessIsolated:
      break;
  }
  return ThreadSafetyMember::process_isolated;
}

ErrorDTO validation_deferred_runtime_monitor_active_error(
    ExecutionState state, const CollisionPipelineResources& resources,
    const CollisionValidationAdmission& admission,
    const RuntimeCollisionProtectionSnapshot& protection) {
  link::ErrorDetailsValidationDeferralT details;
  details.kernel_state = to_string(state);
  details.resource_conflict_reason = admission.resource_conflict_reason;
  details.runtime_protection_generation = protection.generation;
  details.runtime_protection_execution_id = protection.execution_id;
  details.runtime_protection_state_at_acquire = to_string(protection.state_at_acquire);
  details.runtime_protection_reason = protection.reason;
  details.validation_engine_count = resources.validation_engines.size();
  if (resources.runtime_monitor_engine) {
    const auto& capability = resources.runtime_monitor_engine->capability();
    details.runtime_engine_id = capability.engine_id;
    details.runtime_engine_thread_safety = collision_thread_safety_member(capability.thread_safety);
  }
  return MakeError(kErrorValidationDeferred,
                   ErrorReason::validation_deferred_runtime_monitor_active, std::move(details));
}

ErrorDTO validation_admission_error(ExecutionState state,
                                    const CollisionPipelineResources& resources,
                                    const CollisionValidationAdmission& admission,
                                    const RuntimeCollisionProtectionSnapshot& protection) {
  switch (admission.status) {
    case CollisionValidationAdmissionStatus::kRuntimeMonitorLeaseActiveSharedResource:
      return validation_deferred_runtime_monitor_active_error(state, resources, admission,
                                                              protection);
    case CollisionValidationAdmissionStatus::kMissingSnapshotPublisher:
      return MakeError(kErrorInvariantViolation,
                       ErrorReason::missing_collision_world_snapshot_publisher);
    case CollisionValidationAdmissionStatus::kMissingRuntimeResource:
      return MakeError(kErrorInvariantViolation,
                       ErrorReason::missing_runtime_collision_query_engine);
    case CollisionValidationAdmissionStatus::kMissingValidationResource:
      return MakeError(kErrorInvariantViolation, ErrorReason::missing_collision_query_engines);
    case CollisionValidationAdmissionStatus::kRuntimeQueryCapabilityUnsupported:
      return MakeError(kErrorInvariantViolation,
                       ErrorReason::runtime_collision_query_capability_unsupported);
    case CollisionValidationAdmissionStatus::kRuntimeLookaheadResourceConflict:
      return MakeError(kErrorInvariantViolation,
                       ErrorReason::runtime_collision_lookahead_resource_conflict);
    case CollisionValidationAdmissionStatus::kAdmitted:
      break;
  }
  return MakeError(kErrorInvariantViolation,
                   ErrorReason::unknown_collision_validation_admission_failure);
}

bool runtime_lookahead_requires_authority(const RuntimeCollisionLookaheadResult& result) noexcept {
  return result.status == RuntimeCollisionLookaheadResultStatus::kCollision ||
         result.status == RuntimeCollisionLookaheadResultStatus::kInconclusive;
}

using AbortedSurface = decltype(link::ErrorDetailsExecutionAbortT::surface)::value_type;
using RuntimeMonitorFacts = link::ErrorDetailsExecutionAbortRuntimeMonitorT;
using ObservedStateFacts = link::ErrorDetailsExecutionAbortObservedStateT;

decltype(ObservedStateFacts::source_kind)::value_type observed_state_source_kind_member(
    ObservedRobotStateSourceKind kind) noexcept {
  using Kind = decltype(ObservedStateFacts::source_kind)::value_type;
  switch (kind) {
    case ObservedRobotStateSourceKind::kActionFeedback:
      return Kind::action_feedback;
    case ObservedRobotStateSourceKind::kControllerState:
      return Kind::controller_state;
    case ObservedRobotStateSourceKind::kJointState:
      return Kind::joint_state;
    case ObservedRobotStateSourceKind::kCommandedState:
      return Kind::commanded_state;
    case ObservedRobotStateSourceKind::kPredictedState:
      break;
  }
  return Kind::predicted_state;
}

decltype(link::ErrorDetailsExecutionAbortContactRuleT::distance_request_mode)::value_type
distance_request_mode_member(CollisionDistanceRequestMode mode) noexcept {
  using Mode =
      decltype(link::ErrorDetailsExecutionAbortContactRuleT::distance_request_mode)::value_type;
  switch (mode) {
    case CollisionDistanceRequestMode::kNone:
      return Mode::none;
    case CollisionDistanceRequestMode::kSelectedCollidingPairs:
      return Mode::selected_colliding_pairs;
    case CollisionDistanceRequestMode::kAllCollidingPairs:
      return Mode::all_colliding_pairs;
    case CollisionDistanceRequestMode::kAllActivePairs:
      break;
  }
  return Mode::all_active_pairs;
}
using LookaheadFacts = link::ErrorDetailsExecutionAbortLookaheadT;
using LookaheadTermination = decltype(LookaheadFacts::termination)::value_type;

LookaheadTermination lookahead_termination_member(
    RuntimeCollisionLookaheadTermination termination) noexcept {
  switch (termination) {
    case RuntimeCollisionLookaheadTermination::kTrajectoryEnd:
      return LookaheadTermination::trajectory_end;
    case RuntimeCollisionLookaheadTermination::kTimeHorizon:
      return LookaheadTermination::time_horizon;
    case RuntimeCollisionLookaheadTermination::kNoFutureSamples:
      return LookaheadTermination::no_future_samples;
    case RuntimeCollisionLookaheadTermination::kInvalidInput:
      break;
  }
  return LookaheadTermination::invalid_input;
}

// The typed error of a look-ahead collision or inconclusive result: its
// reason, the inputs the job read and the result's fixed-size facts (built
// before the Stop authority latches; no engine evidence).
ErrorDTO runtime_lookahead_error(const RuntimeCollisionLookaheadResult& result,
                                 AbortedSurface surface) {
  link::ErrorDetailsExecutionAbortT details;
  details.surface = surface;
  details.in_collision = result.status == RuntimeCollisionLookaheadResultStatus::kCollision;
  details.execution_generation = result.execution_generation;
  details.lookahead = result.details.lookahead
                          ? std::make_unique<LookaheadFacts>(*result.details.lookahead)
                          : std::make_unique<LookaheadFacts>();
  auto& lookahead = *details.lookahead;
  if (result.job_context_observed) {
    lookahead.requested_at_ns = result.requested_at_ns;
    lookahead.cycle_deadline_ns = result.cycle_deadline_ns;
    lookahead.start_jitter_ns = result.start_jitter_ns;
    lookahead.cycle_duration_ns = result.cycle_duration_ns;
    lookahead.cycle_deadline_exceeded = result.cycle_deadline_exceeded;
  }
  if (result.selection_computed) {
    lookahead.covered_until_time_ns = result.covered_until_time_ns;
    lookahead.checked_samples = result.checked_samples;
    lookahead.termination = lookahead_termination_member(result.termination);
  }
  if (result.first_failing_waypoint) lookahead.first_failure_waypoint = *result.first_failing_waypoint;
  if (result.first_failing_time_ns) lookahead.first_failure_time_ns = *result.first_failing_time_ns;
  if (result.occupancy_map_revision) lookahead.occupancy_map_revision = *result.occupancy_map_revision;
  if (result.projection_revision.has_value()) {
    details.retained_bundle_id = result.projection_revision->retained_bundle_id.value();
    details.graph_revision = result.projection_revision->graph_revision.value();
    details.scene_id = result.projection_revision->scene_revision.scene_id.value();
    details.scene_revision_id = result.projection_revision->scene_revision.revision_id;
    details.scene_content_hash = result.projection_revision->scene_revision.content_hash.value();
  }
  auto error = MakeError(kErrorExecutionAborted, std::move(details));
  if (result.reason) error.reason = *result.reason;
  return error;
}

// Preview-only evidence. It never changes validation's decision or policy.
// The indices belong to the final collision trajectory; positions are mapped
// back to the original candidate's exact direct-control binding by name.
std::optional<MotionPathPreview> build_motion_path_preview(
    const TrajectoryDTO& candidate, const TrajectoryDTO& collision_trajectory,
    const ResolvedExecutionBindingDTO& binding,
    const CollisionValidationDecisionBundle& bundle,
    const CollisionWorldSnapshot& world, const CollisionPolicySnapshot& policy,
    const std::shared_ptr<const CollisionClearanceMargins>& margins,
    ICollisionQueryEngine& engine, const CollisionCancellationToken& cancel,
    std::int64_t timeout_ns, bool diagnostic_preview) {
  constexpr std::size_t kSampleLimit = 32U;
  constexpr std::size_t kPairLimit = 64U;
  constexpr std::size_t kJointLimit = 256U;
  const auto count = candidate.waypoints.size();
  if (count == 0U || collision_trajectory.waypoints.size() != count ||
      binding.resources.empty() || binding.resources.size() > kJointLimit ||
      candidate.joint_names.size() != binding.resources.size() ||
      binding.model_group_binding.compiled_joint_names.size() != binding.resources.size()) return std::nullopt;
  MotionPathPreview result;
  std::vector<std::size_t> candidate_indices;
  std::set<std::string> unique_names;
  for (const auto& name : binding.model_group_binding.compiled_joint_names) {
    if (name.empty() || !unique_names.insert(name).second) return std::nullopt;
    const auto it = std::find(candidate.joint_names.begin(), candidate.joint_names.end(), name);
    if (it == candidate.joint_names.end()) return std::nullopt;
    result.joint_names.push_back(name);
    candidate_indices.push_back(static_cast<std::size_t>(it - candidate.joint_names.begin()));
  }
  std::set<std::size_t> selected{0U, count - 1U};
  if (bundle.decision.first_failing_waypoint && *bundle.decision.first_failing_waypoint >= 0 &&
      static_cast<std::size_t>(*bundle.decision.first_failing_waypoint) < count)
    selected.insert(static_cast<std::size_t>(*bundle.decision.first_failing_waypoint));
  if (count <= kSampleLimit) {
    for (std::size_t i = 0; i < count; ++i) selected.insert(i);
  } else {
    for (std::size_t i = 0; i < kSampleLimit && selected.size() < kSampleLimit; ++i)
      selected.insert(i * (count - 1U) / (kSampleLimit - 1U));
  }
  std::map<CollisionPairId, std::size_t> pair_indices;
  const bool diagnostic = diagnostic_preview || !bundle.decision.accepted;
  const auto policy_index = build_collision_policy_index(policy);
  for (const auto index : selected) {
    const auto& original = candidate.waypoints[index];
    const auto& expanded = collision_trajectory.waypoints[index];
    if (!std::isfinite(original.time_from_start_s) || original.time_from_start_s < 0.0 ||
        (!result.samples.empty() && original.time_from_start_s <= result.samples.back().time_from_start_s) ||
        original.positions_rad.size() != candidate.joint_names.size() ||
        expanded.positions_rad.size() != collision_trajectory.joint_names.size() ||
        original.time_from_start_s != expanded.time_from_start_s) return std::nullopt;
    MotionPreviewSample sample;
    bool incomplete_clearance = false;
    sample.time_from_start_s = original.time_from_start_s;
    for (const auto joint_index : candidate_indices) {
      const auto position = original.positions_rad[joint_index];
      if (!std::isfinite(position)) return std::nullopt;
      sample.positions_rad.push_back(position);
    }
    const auto record = std::find_if(bundle.waypoint_records.begin(), bundle.waypoint_records.end(),
        [index](const CollisionValidationWaypointRecord& item) {
          return item.waypoint_index == static_cast<std::int64_t>(index);
        });
    if (record != bundle.waypoint_records.end() &&
        record->result.engine_status == CollisionEngineStatus::kOk &&
        record->result.collision_world_revision &&
        record->result.collision_world_revision->revision_id == world.revision.revision_id &&
        record->result.collision_world_revision->content_hash == world.revision.content_hash &&
        record->result.policy_revision_used == std::to_string(policy.revision.revision_id) &&
        !cancel.is_cancel_requested()) {
      CollisionQuery query;
      query.query_id = "motion_preview_geometry_" + std::to_string(index);
      query.surface = CollisionSurface::kPreExecutionValidation;
      query.collision_world_revision = world.revision;
      query.policy_revision = std::to_string(policy.revision.revision_id);
      query.robot_state = RobotStateDTO{collision_trajectory.joint_names, expanded.positions_rad, {}};
      query.waypoint_index = static_cast<std::int64_t>(index);
      query.required_capabilities = {"body_pair_only"};
      if (timeout_ns > 0) query.timeout_budget_ns = timeout_ns;
      // Null clearance means the original zero-margin geometry.
      const auto physical = engine.check(world, query, policy, cancel);
      if (diagnostic && !bundle.scene_changed_during_validation && !bundle.churn_window_exceeded &&
          record->result.decision != CollisionDecisionResult::kInconclusiveFail) {
        for (const auto& violation : record->result.clearance_violations) {
          const auto& pair = violation.pair;
          const auto classified = std::find_if(record->result.normalized_pairs_classified.begin(),
              record->result.normalized_pairs_classified.end(), [&pair](const CollisionPairResult& item) {
                return item.pair == pair;
              });
          const double margin = margins ? margins->margin_for(pair) : 0.0;
          if (pair.body_a.empty() || pair.body_b.empty() || !(pair.body_a < pair.body_b) ||
              !std::isfinite(violation.signed_clearance_m) || !std::isfinite(margin) ||
              !(violation.signed_clearance_m > 0.0 && violation.signed_clearance_m < margin) ||
              classified == record->result.normalized_pairs_classified.end() ||
              classified->classification != CollisionPairClassification::kBlockingCollision) {
            incomplete_clearance = true;
            continue;
          }
          const auto [entry, added] = pair_indices.emplace(pair, result.pairs.size());
          if (added) {
            if (result.pairs.size() >= kPairLimit) return std::nullopt;
            result.pairs.push_back({pair.body_a, pair.body_b});
          }
          sample.clearance_violations.push_back({entry->second, violation.signed_clearance_m, margin});
        }
      }
      if ((physical.engine_status == CollisionEngineStatus::kOk ||
           (diagnostic && engine.capability().diagnostic_reports_all_collision_pairs &&
            physical.engine_status == CollisionEngineStatus::kDiagnosticIncomplete)) &&
          (physical.decision != CollisionDecisionResult::kInconclusiveFail || diagnostic) &&
          (!physical.in_collision || !physical.normalized_pairs.empty()) &&
          (!diagnostic || physical.in_collision == !physical.normalized_pairs.empty()) &&
          physical.collision_world_revision &&
          physical.collision_world_revision->revision_id == world.revision.revision_id &&
          physical.collision_world_revision->content_hash == world.revision.content_hash) {
        const bool after_failure = bundle.scene_changed_during_validation || bundle.churn_window_exceeded ||
            (bundle.decision.first_failing_waypoint &&
             static_cast<std::int64_t>(index) > *bundle.decision.first_failing_waypoint);
        sample.status = (after_failure && !diagnostic) || bundle.scene_changed_during_validation ||
                            bundle.churn_window_exceeded || incomplete_clearance ||
                            (diagnostic && !engine.capability().diagnostic_reports_all_collision_pairs) ||
                            physical.engine_status != CollisionEngineStatus::kOk ||
                            physical.decision == CollisionDecisionResult::kInconclusiveFail ||
                            record->result.decision == CollisionDecisionResult::kInconclusiveFail
                            ? MotionPreviewSampleStatus::kUnknown
                            : MotionPreviewSampleStatus::kChecked;
        std::set<CollisionPairId> sample_pairs;
        for (auto pair : physical.normalized_pairs) {
          if (pair.body_b < pair.body_a) std::swap(pair.body_a, pair.body_b);
          if (pair.body_a.empty() || pair.body_b.empty() || pair.body_a == pair.body_b)
            return std::nullopt;
          if (!sample_pairs.insert(pair).second) continue;
          const auto [entry, added] = pair_indices.emplace(pair, result.pairs.size());
          if (added) {
            if (result.pairs.size() >= kPairLimit) return std::nullopt;
            result.pairs.push_back({pair.body_a, pair.body_b});
          }
          MotionPreviewContactDisposition disposition = MotionPreviewContactDisposition::kUnknown;
          const auto classified = std::find_if(record->result.normalized_pairs_classified.begin(),
              record->result.normalized_pairs_classified.end(), [&pair](const CollisionPairResult& item) {
                return item.pair == pair;
              });
          const auto ruled = policy_index->contact_rule_index.find(pair);
          const bool has_rule = ruled != policy_index->contact_rule_index.end();
          const bool stateful = has_rule && contact_rule_is_tracked(ruled->second) &&
              !policy_index->touch_link_index.contains(pair) &&
              !policy.static_pair(pair);
          const bool grasp_pair = has_rule &&
              contact_rule_kind(ruled->second) == ContactRuleKind::kWindowedContact;
          if (!(diagnostic_preview && count == 1U && (stateful || grasp_pair)) &&
              (!after_failure || (diagnostic && !stateful &&
                                  !bundle.scene_changed_during_validation &&
                                  !bundle.churn_window_exceeded)) &&
              classified != record->result.normalized_pairs_classified.end()) {
            if ((classified->is_first_failure && record->result.decision == CollisionDecisionResult::kFail) ||
                (classified->classification == CollisionPairClassification::kBlockingCollision &&
                 (!grasp_pair || classified->is_first_failure)) ||
                classified->classification == CollisionPairClassification::kSupportContactRecontactViolation)
              disposition = MotionPreviewContactDisposition::kRefused;
            else if (classified->classification == CollisionPairClassification::kAllowedStaticStatic ||
                     classified->classification == CollisionPairClassification::kAllowedTouchLink ||
                     classified->classification == CollisionPairClassification::kAllowedContactRule ||
                     classified->classification == CollisionPairClassification::kSupportContactStart ||
                     classified->classification == CollisionPairClassification::kSupportContactContinued)
              disposition = MotionPreviewContactDisposition::kAllowed;
          }
          if (!diagnostic && disposition == MotionPreviewContactDisposition::kUnknown)
            sample.status = MotionPreviewSampleStatus::kUnknown;
          sample.contacts.push_back({entry->second, disposition});
        }
      }
    }
    result.samples.push_back(std::move(sample));
  }
  // Dictionary order is global canonical pair order, independent of the
  // first sampled waypoint where a pair appeared.
  std::vector<std::size_t> remap(result.pairs.size());
  std::vector<MotionPreviewPair> sorted_pairs;
  sorted_pairs.reserve(result.pairs.size());
  for (const auto& [pair, original_index] : pair_indices) {
    remap[original_index] = sorted_pairs.size();
    sorted_pairs.push_back({pair.body_a, pair.body_b});
  }
  result.pairs = std::move(sorted_pairs);
  for (auto& sample : result.samples) {
    for (auto& contact : sample.contacts) contact.pair_index = remap[contact.pair_index];
    std::sort(sample.contacts.begin(), sample.contacts.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.pair_index < rhs.pair_index; });
    for (auto& violation : sample.clearance_violations) violation.pair_index = remap[violation.pair_index];
    std::sort(sample.clearance_violations.begin(), sample.clearance_violations.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.pair_index < rhs.pair_index; });
  }
  return result;
}

}  // namespace

class ExecutionKernel::EventDeferralScope {
 public:
  explicit EventDeferralScope(ExecutionKernel& kernel)
      : kernel_(kernel), previous_(active_event_deferral_) {
    active_event_deferral_ = this;
  }

  EventDeferralScope(const EventDeferralScope&) = delete;
  EventDeferralScope& operator=(const EventDeferralScope&) = delete;

  ~EventDeferralScope() { flush(); }

  void flush() {
    if (flushed_) {
      return;
    }
    flushed_ = true;
    active_event_deferral_ = previous_;
    if (previous_ != nullptr) {
      previous_->append(std::move(events_));
      return;
    }
    for (auto& event : events_) {
      kernel_.dispatch_prepared_event(event);
    }
  }

  void defer(KernelEvent event) { events_.push_back(std::move(event)); }

 private:
  void append(std::vector<KernelEvent>&& events) {
    events_.reserve(events_.size() + events.size());
    for (auto& event : events) {
      events_.push_back(std::move(event));
    }
  }

  ExecutionKernel& kernel_;
  EventDeferralScope* previous_ = nullptr;
  std::vector<KernelEvent> events_;
  bool flushed_ = false;
};

thread_local ExecutionKernel::EventDeferralScope* ExecutionKernel::active_event_deferral_ = nullptr;

struct ExecutionKernel::PlanningSuccess final {
  PlanRequestDTO request;
  PlanResultDTO result;
};

struct ExecutionKernel::ValidatedMotionPlan final {
  PlanningSuccess planning;
  CollisionValidationSuccess validation;
};

enum class PreparedMotionDispatchGate : std::uint8_t {
  kOpen = 0,
  kFencedBeforeDispatch,
  kCommitted,
};

// Names for the typed details of a stale addressed Stop settlement.
[[nodiscard]] static const char* prepared_motion_dispatch_gate_name(
    const PreparedMotionDispatchGate gate) noexcept {
  switch (gate) {
    case PreparedMotionDispatchGate::kOpen: return "open";
    case PreparedMotionDispatchGate::kFencedBeforeDispatch: return "fenced_before_dispatch";
    case PreparedMotionDispatchGate::kCommitted: return "committed";
  }
  return "unknown";
}

[[nodiscard]] static const char* prepared_motion_state_name(
    const ResolvedPreparedMotionExecutionStateDTO state) noexcept {
  switch (state) {
    case ResolvedPreparedMotionExecutionStateDTO::kPreparing: return "preparing";
    case ResolvedPreparedMotionExecutionStateDTO::kPrepared: return "prepared";
    case ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested: return "dispatch_requested";
    case ResolvedPreparedMotionExecutionStateDTO::kDispatched: return "dispatched";
    case ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed: return "preparation_failed";
    case ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch:
      return "cancelled_pre_dispatch";
    case ResolvedPreparedMotionExecutionStateDTO::kColdPrepared: return "cold_prepared";
  }
  return "unknown";
}

struct ExecutionKernel::PreparedMotionSession final {
#ifdef MANYFORGE_QUALIFICATION_TIMING
  std::uint64_t planning_trace{};
#endif
  explicit PreparedMotionSession(ResolvedPreparedMotionExecutionRequestDTO supplied)
      : authority(std::move(supplied)) {}

  ResolvedPreparedMotionExecutionRequestDTO authority;
  mutable std::mutex mutex;
  // _any: the session worker's wait also wakes on its stop_token.
  std::condition_variable_any changed;
  std::uint64_t execution_id{};
  std::uint64_t backend_execution_generation{};
  std::shared_ptr<const PreparedOperationParticipantDTO> last_dispatched_participant;
  ResolvedPreparedMotionExecutionStateDTO state{
      ResolvedPreparedMotionExecutionStateDTO::kPreparing};
  std::shared_ptr<const PreparedOperationParticipantDTO> participant;
  std::optional<PrepareParticipantResultDTO> backend_prepare_result;
  std::optional<ErrorDTO> error;
  std::atomic<PreparedMotionDispatchGate> dispatch_gate{PreparedMotionDispatchGate::kOpen};
  /// Set once the outcome of the send after a committed gate is known: by
  /// the session worker when its send returned (sent, refused or failed), or
  /// by the replacement commit. Until then a Stop fence that finds the gate
  /// committed reports the outcome as pending, and the worker reports it to
  /// that Stop (`kParticipantDispatchOutcome`). Store and read seq_cst,
  /// paired with `addressed_stop_fence_execution_id_`.
  std::atomic<bool> send_outcome_known{false};
  bool dispatch_requested{};
  bool cancel_requested{};
  bool conclusive_collision_failure{};
  bool prepared_used{};
  std::shared_ptr<SpeculativeMotion> blend_product;
  /// OD-671: B's authored goal, kept at its rebind when its predecessor asks
  /// the goal to be resolved again just before the blend is sent.
  std::optional<ResolvedMotionSpecDTO> blend_goal_authored;
  std::optional<double> blend_cut_s;
  std::optional<double> blend_prefix_tcp_limit_mps;
  std::optional<double> blend_rejoin_s;

  // Only a replacement session uses these staged values. The existing worker
  // remains the sole physical observer/presenter throughout computation.
  std::int64_t preparation_started_ns{};
  std::int64_t preparation_deadline_ns{};
  bool preparation_completed{};
  bool worker_parked{};
  bool replacement_failure_notified{};
  std::stop_source replacement_cancellation;
  std::shared_ptr<CollisionCancellationToken> replacement_validation_cancellation;
  std::unique_ptr<ActiveMotionExecution> replacement_execution;
  std::unique_ptr<ExecutionCorrelationTracker> replacement_correlation;
  std::shared_ptr<const TrajectoryDTO> replacement_collision_trajectory;
  std::optional<RuntimeCollisionLookaheadSession::PreparedArm> replacement_lookahead_arm;
  std::shared_ptr<RuntimeCollisionPolicySlot> replacement_policy_slot;
  std::optional<RuntimeCollisionStateProjection> replacement_projection;
  std::optional<PreparedMotionReplacementObservationDTO> replacement_observation;
  /// The Stop event whose settled spring return activated this successor.
  std::optional<StopEventId> spring_activation_stop_event;

  // Plain work/result under this session's existing task and cancellation.
  // None of these fields are backend membership or physical effect proof.
  struct SpringColdProduct final {
    ResolvedPreparedMotionExecutionRequestDTO authority;
    std::uint64_t reserved_execution_id{};
    ResolvedPreparedMotionExecutionStateDTO state{
        ResolvedPreparedMotionExecutionStateDTO::kPreparing};
    std::shared_ptr<const PreparedOperationParticipantDTO> participant;
    std::unique_ptr<ActiveMotionExecution> execution;
    std::shared_ptr<const TrajectoryDTO> collision_trajectory;
    std::optional<ErrorDTO> error;
    bool cancelled{};
  };
  std::optional<SpringColdProduct> spring_cold_product;
  struct SpringPromotionReceipt final {
    std::uint64_t abandoned_id{};
    std::uint64_t promoted_id{};
    StopEventId stop_event_id{0U};
  };
  std::optional<SpringPromotionReceipt> spring_promotion_receipt;

  /// Caller holds mutex. The failed execution fact is checked by the caller.
  [[nodiscard]] bool never_dispatched_for(std::uint64_t expected_execution_id) const {
    return execution_id == expected_execution_id && !dispatch_requested &&
           !last_dispatched_participant &&
           (state == ResolvedPreparedMotionExecutionStateDTO::kPreparing ||
            state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed);
  }
};

ExecutionKernel::ExecutionKernel(std::shared_ptr<IPlannerBackend> planner, ExecutionKernelPorts ports,
                                 std::shared_ptr<IExecutionBackend> execution_backend,
                                 std::shared_ptr<IClock> clock, IScheduler& scheduler,
                                 std::shared_ptr<TrajectoryCache> cache, ExecutionKernelConfig config)
    : planner_owner_(std::move(planner)),
      ports_owner_(std::move(ports)),
      execution_backend_owner_(std::move(execution_backend)),
      cache_owner_(std::move(cache)),
      planner_(*planner_owner_),
      observed_state_(*ports_owner_.observed_state),
      kinematics_(*ports_owner_.kinematics),
      reference_resolver_(*ports_owner_.reference_resolver),
      trajectory_validator_(*ports_owner_.trajectory_validator),
      collision_projector_(*ports_owner_.collision_projector),
      collision_diagnostic_comparator_(ports_owner_.collision_diagnostic_comparator.get()),
      planning_scene_synchronizer_(ports_owner_.planning_scene_synchronizer.get()),
      execution_backend_(*execution_backend_owner_),
      clock_owner_(std::move(clock)),
      clock_(*clock_owner_),
      scheduler_(scheduler),
      cache_(*cache_owner_),
      config_(std::move(config)),
      sm_(clock_),
      runtime_collision_monitor_(
          clock_,
          ports_owner_.runtime_collision_check_scheduler
              ? *ports_owner_.runtime_collision_check_scheduler
              : scheduler_,
          RuntimeCollisionMonitor::Config{config_.collision_monitor_period_ns},
          [this]() { return collision_check_tick(); },
          [this]() {
            const auto status = sm_.status();
            return status.state == ExecutionState::kExecuting && !status.fact.has_value();
          },
          [this](const RuntimeCollisionMonitorLateEpisode& episode) {
            report_runtime_collision_late_episode(episode);
          }) {
  runtime_collision_monitor_.set_fail_closed_dump_hook(
      [this]() { (void)flight_recorder_.dump_now("runtime_monitor_drain_timeout"); });
  if (config_.collision_monitor_period_ns <= 0) {
    throw ProblemError("collision_monitor_period_ns", ProblemKind::out_of_range);
  }
  if (config_.validation_revision.empty()) {
    throw ProblemError("validation_revision", ProblemKind::empty);
  }
  if (config_.runtime_collision_lookahead_cycle_budget_ns <= 0 ||
      config_.runtime_collision_lookahead_horizon_ns <= 0 ||
      config_.runtime_collision_lookahead_max_samples < 2 ||
      config_.runtime_collision_lookahead_max_samples > 4096 ||
      config_.runtime_collision_lookahead_workers < 1 ||
      config_.runtime_collision_lookahead_workers > 64 ||
      config_.runtime_collision_lookahead_min_waypoints_for_parallel < 1) {
    throw ProblemError("runtime_collision_lookahead", ProblemKind::out_of_range);
  }
  if (config_.runtime_collision_immediate_query_budget_ns <= 0) {
    throw ProblemError("runtime_collision_immediate_query_budget_ns", ProblemKind::out_of_range);
  }
  if (config_.runtime_collision_immediate_query_budget_ns > config_.collision_monitor_period_ns) {
    throw ProblemError("runtime_collision_immediate_query_budget_ns", ProblemKind::out_of_range);
  }
  if (config_.runtime_collision_lookahead_query_budget_ns <= 0 ||
      config_.runtime_collision_lookahead_query_budget_ns >
          config_.runtime_collision_lookahead_cycle_budget_ns) {
    throw ProblemError("runtime_collision_lookahead_query_budget_ns", ProblemKind::out_of_range);
  }
  if (config_.validation_collision_query_timeout_ns <= 0) {
    throw ProblemError("validation_collision_query_timeout_ns", ProblemKind::out_of_range);
  }
  if (config_.validation_collision_wall_timeout_ns <= 0) {
    throw ProblemError("validation_collision_wall_timeout_ns", ProblemKind::out_of_range);
  }
  if (config_.enable_collision_diagnostic_compare && collision_diagnostic_comparator_ == nullptr) {
    throw ProblemError("collision_diagnostic_comparator", ProblemKind::missing);
  }
  if (config_.recovery_ready_dwell_ns < 0) {
    throw ProblemError("recovery_ready_dwell_ns", ProblemKind::out_of_range);
  }
  if (config_.recovery_ready_min_samples == 0) {
    throw ProblemError("recovery_ready_min_samples", ProblemKind::out_of_range);
  }
  if (!std::isfinite(config_.recovery_at_rest_velocity_threshold_rad_s) ||
      config_.recovery_at_rest_velocity_threshold_rad_s < 0.0) {
    throw ProblemError("recovery_at_rest_velocity_threshold_rad_s", ProblemKind::out_of_range);
  }
  if (config_.recovery_observation_poll_period_ns <= 0) {
    throw ProblemError("recovery_observation_poll_period_ns", ProblemKind::out_of_range);
  }
  if (config_.single_shot_ik_timeout_s <= 0.0 || !std::isfinite(config_.single_shot_ik_timeout_s)) {
    throw ProblemError("single_shot_ik_timeout_s", ProblemKind::out_of_range);
  }
  if (config_.planner_max_planning_time_s <= 0.0 ||
      !std::isfinite(config_.planner_max_planning_time_s)) {
    throw ProblemError("planner_max_planning_time_s", ProblemKind::out_of_range);
  }
  if (config_.authoritative_validation_collision_replan_attempts < 0) {
    config_.authoritative_validation_collision_replan_attempts = 0;
  }
  if (config_.validation_collision_workers < 1 || config_.validation_collision_workers > 64) {
    throw ProblemError("validation_collision_workers", ProblemKind::out_of_range);
  }
  set_collision_rules(config_.collision_rules);
  collision_check_fresh_plans_.store(config_.collision_check_fresh_plans,
                                     std::memory_order_release);
  if (config_.validation_collision_min_waypoints_for_parallel < 1) {
    config_.validation_collision_min_waypoints_for_parallel = 1;
  }
  ParallelCollisionValidationWorkerPool::Config validation_pool_config;
  validation_pool_config.worker_count = config_.validation_collision_workers;
  validation_pool_config.min_waypoints_for_parallel =
      config_.validation_collision_min_waypoints_for_parallel;
  validation_pool_config.validation_wall_timeout =
      std::chrono::nanoseconds(config_.validation_collision_wall_timeout_ns);
  validation_pool_config.clock = &clock_;
  validation_pool_config.scheduler = &scheduler_;
  collision_validation_worker_pool_ =
      std::make_unique<ParallelCollisionValidationWorkerPool>(std::move(validation_pool_config));
  // Seed a complete first-read DTO without emitting a lifecycle event before
  // subscribers can exist. Later authority changes use the normal revisioned
  // publication path.
  auto initial_assessment = build_recovery_assessment(capture_recovery_authority_locked(), 0);
  {
    std::lock_guard<std::mutex> lock(recovery_assessment_mutex_);
    recovery_assessment_ = std::move(initial_assessment);
  }
}

ExecutionKernel::SchedulerCallAdmission::SchedulerCallAdmission(ExecutionKernel& value, bool cancel)
    : owner(value) {
  owner.scheduler_calls_in_flight_.fetch_add(1, std::memory_order_seq_cst);
  const bool closed = cancel ? owner.scheduler_cancels_closed_.load(std::memory_order_seq_cst)
                             : owner.scheduler_detach_started_.load(std::memory_order_seq_cst);
  if (!closed) {
    admitted = true;
  } else {
    owner.scheduler_calls_in_flight_.fetch_sub(1, std::memory_order_seq_cst);
  }
}

ExecutionKernel::SchedulerCallAdmission::~SchedulerCallAdmission() {
  if (!admitted) return;
  owner.scheduler_calls_in_flight_.fetch_sub(1, std::memory_order_seq_cst);
}

std::optional<ScheduleHandle> ExecutionKernel::schedule_scoped_deadline_if_attached(
    TimePoint deadline, std::function<void()> callback, SchedulerPriority priority) {
  if (current_engine_timer == this || current_execution_worker == this ||
      runtime_collision_monitor_.in_callback()) {
    if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return std::nullopt;
    return scheduler_.schedule(deadline, std::move(callback), priority);
  }
  SchedulerCallAdmission borrow(*this);
  if (!borrow.admitted) return std::nullopt;
  return scheduler_.schedule(deadline, std::move(callback), priority);
}

bool ExecutionKernel::cancel_scoped_deadline_if_attached(ScheduleHandle handle) {
  if (handle == 0U) return true;
  SchedulerCallAdmission borrow(*this, true);
  if (!borrow.admitted) return false;
  scheduler_.cancel(handle);
  return true;
}

bool ExecutionKernel::cancel_recovery_deadline_if_attached(ScheduleHandle handle) {
  if (handle == 0U) return true;
  return cancel_scoped_deadline_if_attached(handle);
}

bool ExecutionKernel::start_collision_monitor_if_attached() {
  if (current_execution_worker == this || runtime_collision_monitor_.in_callback()) {
    runtime_collision_monitor_.start();
    return true;
  }
  SchedulerCallAdmission borrow(*this);
  if (!borrow.admitted) return false;
  runtime_collision_monitor_.start();
  return true;
}

bool ExecutionKernel::stop_collision_monitor_if_attached(RuntimeCollisionMonitor::StopWait wait) {
  if (current_execution_worker == this || runtime_collision_monitor_.in_callback()) {
    runtime_collision_monitor_.stop(wait);
    return true;
  }
  SchedulerCallAdmission borrow(*this);
  if (!borrow.admitted) return false;
  runtime_collision_monitor_.stop(wait);
  return true;
}

ExecutionKernel::~ExecutionKernel() {
  (void)detach(std::chrono::steady_clock::time_point::max());
}

Result<void> ExecutionKernel::detach(std::chrono::steady_clock::time_point deadline) {
  if (current_execution_worker == this || current_engine_timer == this ||
      runtime_collision_monitor_.in_callback() ||
      RuntimeCollisionLookaheadSession::in_any_worker_thread())
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  std::lock_guard detach_lock(scheduler_detach_mutex_);
  if (scheduler_detach_complete_) return Result<void>::Ok();
  std::jthread replacement_worker;
  std::jthread execution_worker;
  {
    std::unique_lock lifecycle_lock(lifecycle_mutex_);
    if (!scheduler_detach_started_.load(std::memory_order_seq_cst)) {
      scheduler_detach_started_.store(true, std::memory_order_seq_cst);
      // A Reset waiting for the backend's quiescence ends (OD-524 (1)).
      reset_wait_teardown_.request_stop();
      std::lock_guard protection_lock(runtime_collision_protection_mutex_);
      detach_pending_lookahead_ = runtime_collision_lookahead_session_.exchange(
          nullptr, std::memory_order_acq_rel);
    }
    lifecycle_lock.unlock();
    DiscardSpeculativeMotion();
    lifecycle_lock.lock();
    lifecycle_worker_retirement_cv_.wait(lifecycle_lock, [this] {
      return !speculative_worker_active_ && !worker_retirement_in_progress_locked() &&
             lookahead_retiring_ == 0;
    });
    replacement_worker = std::move(replacement_preparation_thread_);
    execution_worker = std::move(worker_thread_);
    replacement_worker_retiring_ = replacement_worker.joinable();
    execution_worker_retiring_ = execution_worker.joinable();
  }

  if (replacement_worker.joinable()) {
    replacement_worker.request_stop();
    replacement_worker.join();
    {
      std::lock_guard lifecycle_lock(lifecycle_mutex_);
      replacement_worker_retiring_ = false;
      lifecycle_worker_retirement_cv_.notify_all();
    }
  }
  // Retire the lower-priority lookahead workers while every kernel authority
  // they may call is still alive. Relying on member destruction order would
  // permit a final result callback into partially torn-down state.
  auto lookahead = std::move(detach_pending_lookahead_);
  if (lookahead) {
    lookahead->detach();
    lookahead.reset();
  }
  const auto drain_scheduler_or_wait = [this](const char* drain) {
    // These scheduler callbacks can capture `this`: continuing after a missed
    // drain risks UAF. A stuck drain waits for the operator instead, after
    // flushing the flight ring as post-mortem evidence of the last seconds.
    WaitForDrain(
        drain, std::chrono::seconds(1),
        [this](std::chrono::nanoseconds bound) { return scheduler_.drain_all_for(bound); },
        [this] { (void)flight_recorder_.dump_now("scheduler_drain_timeout"); });
  };

  // Join before member destruction so worker callbacks cannot notify the
  // condition variable after it has been destroyed. This is intentionally
  // explicit instead of relying on std::jthread member teardown order.
  if (execution_worker.joinable()) {
    execution_worker.request_stop();
    worker_signals_.abandon();
    execution_worker.join();
    {
      std::lock_guard lifecycle_lock(lifecycle_mutex_);
      execution_worker_retiring_ = false;
      lifecycle_worker_retirement_cv_.notify_all();
    }
  }

  scheduler_cancels_closed_.store(true, std::memory_order_seq_cst);
  while (scheduler_calls_in_flight_.load(std::memory_order_seq_cst) != 0) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_detach_timeout));
    std::this_thread::sleep_for(std::min(std::chrono::milliseconds(1),
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)));
  }
  // Scheduled collision callbacks capture `this`; cancel them before any
  // member teardown so destruction cannot race a monitor tick.
  const auto monitor_detached = runtime_collision_monitor_.detach();
  if (!monitor_detached.ok()) return monitor_detached;
  stop_collision_monitoring(RuntimeCollisionMonitorRelease::kResetOrTeardown, std::nullopt,
                            /*drain_callbacks=*/true);
  drain_scheduler_or_wait("execution_kernel.scheduler.collision_monitor_stop");

  // Freshness deadlines capture `this`. A pending deadline is not
  // covered by scheduler drain (drain only waits for already-dequeued work),
  // and the execute worker may have replaced the handle after the earlier
  // drain. Cancel after every kernel-owned worker is joined, then drain once
  // more so an already-dequeued callback cannot outlive the kernel.
  {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (recovery_freshness_deadline_handle_ != 0) {
      scheduler_.cancel(recovery_freshness_deadline_handle_);
      recovery_freshness_deadline_handle_ = 0;
      recovery_freshness_deadline_ns_ = 0;
    }
    if (recovery_observation_poll_handle_ != 0) {
      scheduler_.cancel(recovery_observation_poll_handle_);
      recovery_observation_poll_handle_ = 0;
    }
    std::lock_guard<std::mutex> refresh_lock(recovery_refresh_mutex_);
    if (recovery_refresh_handle_ != 0) {
      scheduler_.cancel(recovery_refresh_handle_);
      recovery_refresh_handle_ = 0;
      recovery_refresh_scheduled_ = false;
    }
  }
  drain_scheduler_or_wait("execution_kernel.scheduler.recovery_freshness_deadline_cancel");
  if (collision_validation_worker_pool_) collision_validation_worker_pool_->detach();

  scheduler_detach_complete_ = true;
  return Result<void>::Ok();
}

void ExecutionKernel::note_published_snapshot(
    const ExecutionStateMachine::PublishedIdentity& published) {
  flight_recorder_.note_published_snapshot(published.sequence_number, published.timestamp_ns,
                                           published.execution_id, published.state);
  std::lock_guard<std::mutex> mlock(metrics_mutex_);
  metrics_.snapshots_published++;
}

bool ExecutionKernel::settle_execution(const std::uint64_t exec_id, const std::string& move_id,
                                       ParticipantExecutionFact fact, const char* reason,
                                       std::optional<ExecutionSnapshot> final_snapshot,
                                       const std::optional<double> final_progress,
                                       const bool raise_error) {
  const auto phase = sm_.status().state;
  const auto kind = fact.kind;
  const auto effect = fact.effect;
  const auto error = fact.error;
  // Without a final snapshot the execution ends with its last published one.
  auto snapshot =
      final_snapshot.has_value() ? std::move(*final_snapshot) : sm_.latest_snapshot();
  snapshot.timestamp_ns = clock_.now();
  // D27: where this execution ended, from its final snapshot. Names come from
  // the motion's compiled group, the order the backend executes; a size
  // mismatch leaves it unknown.
  std::optional<ParticipantFinalStateDTO> final_state;
  if (const auto frames = executing_frames_.load(std::memory_order_acquire);
      frames != nullptr && frames->execution_id == exec_id &&
      frames->joint_names.size() == snapshot.joint_positions_rad.size() &&
      !snapshot.joint_positions_rad.empty()) {
    final_state = ParticipantFinalStateDTO{frames->joint_names, snapshot.joint_positions_rad,
                                           frames->tcp_frame, frames->base_frame,
                                           snapshot.timestamp_ns};
  }
  snapshot.execution_id = exec_id;
  snapshot.move_id = move_id;
  snapshot.state = phase;
  snapshot.error = error;
  if (kind == ParticipantExecutionFactKind::kComputedCompletion) {
    snapshot.progress = 1.0;
  }
  // OD-444: the end, its error, final progress, final state and final
  // snapshot become visible in one step, under the state machine's one lock.
  // The first fact wins; a later settler publishes nothing, and no working
  // snapshot replaces this one until retirement.
  stamp_active_request_correlation(snapshot);
  const auto settled = sm_.settle(fact, std::move(snapshot), std::int64_t{0}, final_progress,
                                  std::move(final_state));
  if (!settled.ok()) {
    return false;
  }
  if (kind != ParticipantExecutionFactKind::kComputedCompletion)
    discard_speculative_successor(exec_id);
  note_published_snapshot(settled.value());
  MANYFORGE_SETTLE_PUBLICATION_TEST_POINT();
  // An ended execution changes the recovery inputs. This function is
  // reached both with and without lifecycle_mutex_ held, and std::mutex
  // try_lock by the owning thread is UB; enqueue a coalesced refresh.
  recovery_assessment_dirty_.store(true, std::memory_order_release);
  schedule_recovery_assessment_refresh("participant_settled");
  if (raise_error && error.has_value()) {
    emit_event({KernelEventType::kErrorRaised, exec_id, clock_.now(), {}, {}, *error, {}});
  }
  {
    std::lock_guard<std::mutex> lock(metrics_mutex_);
    if (kind == ParticipantExecutionFactKind::kComputedCompletion) {
      metrics_.executions_completed++;
    } else if (kind == ParticipantExecutionFactKind::kLocalFailure && phase == ExecutionState::kExecuting) {
      metrics_.executions_failed++;
    }
  }
  KernelEvent event{KernelEventType::kParticipantSettled,
                    exec_id,
                    clock_.now(),
                    phase,
                    phase,
                    error,
                    {{"reason", reason},
                     {"participant_fact", to_string(kind)},
                     {"participant_effect", to_string(effect)}}};
  if (kind == ParticipantExecutionFactKind::kLocalFailure) {
    RecoveryAuthorityCapture failed;
    failed.execution_id = exec_id;
    failed.execution_state = ExecutionState::kFailed;
    failed.failed_execution_effect = effect;
    if (error.has_value()) failed.failed_validation_code = error->code;
    std::shared_ptr<PreparedMotionSession> session;
    {
      std::lock_guard lock(prepared_motion_session_mutex_);
      session = active_prepared_motion_session_;
    }
    if (session) {
      std::lock_guard lock(session->mutex);
      failed.failed_preparation_never_dispatched = session->never_dispatched_for(exec_id);
      failed.failed_validation_conclusive_collision =
          failed.failed_preparation_never_dispatched && session->conclusive_collision_failure;
    }
    failed.failed_validation_retryable = failed.failed_preparation_never_dispatched;
    event.retry_eligibility = planning_retry_eligibility(failed);
  }
  event.participant_fact = std::move(fact);
  emit_event(std::move(event));
  return true;
}

void ExecutionKernel::emit_event(KernelEvent event) {
  prepare_event(event);
  if (active_event_deferral_ != nullptr) {
    active_event_deferral_->defer(std::move(event));
    return;
  }
  dispatch_prepared_event(event);
}

void ExecutionKernel::emit_event_immediate(KernelEvent event) {
  prepare_event(event);
  dispatch_prepared_event(event);
}

void ExecutionKernel::prepare_event(KernelEvent& event) const {
  stamp_active_request_correlation(event.details);
}

void ExecutionKernel::dispatch_prepared_event(KernelEvent& event_to_emit) {
  // An extended observation deadline is no step of the execution's record.
  if (event_to_emit.type != KernelEventType::kRecoveryObservationExtended) {
    event_to_emit.sequence = event_sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
    flight_recorder_.record(event_to_emit);
  }
  const auto subscriber_exceptions = event_publisher_.dispatch(event_to_emit);
  if (subscriber_exceptions > 0) {
    std::lock_guard<std::mutex> lock(metrics_mutex_);
    metrics_.event_subscriber_exceptions += subscriber_exceptions;
  }
}

void ExecutionKernel::set_active_request_correlation(const ExecuteRequestDTO& request) {
  active_correlation_.set_from_request(request);
  active_correlation_.set_collision_rule_id(single_contact_rule_id(request));
}

void ExecutionKernel::clear_active_request_correlation() {
  active_correlation_.clear_all();
  active_correlation_.clear_collision_rule_id();
}

void ExecutionKernel::stamp_active_request_correlation(
    std::map<std::string, std::string>& details) const {
  active_correlation_.stamp_details(details);
  if (auto rule_id = active_correlation_.collision_rule_id(); !rule_id.empty()) {
    details.emplace("collision_rule_id", std::move(rule_id));
  }
}

void ExecutionKernel::stamp_active_request_correlation(ExecutionSnapshot& snapshot) const {
  active_correlation_.stamp_snapshot(snapshot);
  if (snapshot.collision_rule_id.empty()) {
    snapshot.collision_rule_id = active_correlation_.collision_rule_id();
  }
}

SubscriptionHandle ExecutionKernel::subscribe_events(EventCallback callback) {
  return event_publisher_.subscribe(std::move(callback));
}

void ExecutionKernel::unsubscribe_events(SubscriptionHandle handle) {
  event_publisher_.unsubscribe(handle);
}

ExecutionKernel::RetainedSceneSnapshotLease::RetainedSceneSnapshotLease(
    ICollisionWorldSnapshotPublisher& publisher, CollisionWorldLeaseInventory inventory)
    : publisher_(&publisher), inventory_(std::move(inventory)) {}

ExecutionKernel::RetainedSceneSnapshotLease::~RetainedSceneSnapshotLease() {
  release();
}

ExecutionKernel::RetainedSceneSnapshotLease::RetainedSceneSnapshotLease(
    RetainedSceneSnapshotLease&& other) noexcept
    : publisher_(std::exchange(other.publisher_, nullptr)),
      inventory_(std::move(other.inventory_)),
      cell_rules_(std::move(other.cell_rules_)) {}

ExecutionKernel::RetainedSceneSnapshotLease& ExecutionKernel::RetainedSceneSnapshotLease::operator=(
    RetainedSceneSnapshotLease&& other) noexcept {
  if (this != &other) {
    release();
    publisher_ = std::exchange(other.publisher_, nullptr);
    inventory_ = std::move(other.inventory_);
    cell_rules_ = std::move(other.cell_rules_);
  }
  return *this;
}

void ExecutionKernel::RetainedSceneSnapshotLease::release() noexcept {
  if (publisher_ == nullptr || inventory_.projection_binding.projection_lease_id.empty()) {
    publisher_ = nullptr;
    return;
  }
  try {
    publisher_->release_scene_snapshot_lease_inventory(
        inventory_.projection_binding.projection_lease_id);
  } catch (...) {
    // Cleanup is idempotent and must not mask the motion outcome. Publishers
    // expose release as a no-fail operation; a violating implementation is
    // diagnosed by its retention metrics/teardown checks.
  }
  publisher_ = nullptr;
}

ProjectionLeaseBindingDTO ExecutionKernel::RetainedSceneSnapshotLease::binding() const {
  return inventory_.projection_binding;
}

Result<std::optional<ProjectionRevisionDTO>> ExecutionKernel::synchronize_scene_before_planning(
    const std::span<const SceneResourceId> between_nodes_resources) {
  if (planning_scene_synchronizer_ == nullptr) {
    return Result<std::optional<ProjectionRevisionDTO>>::Ok(std::nullopt);
  }
  try {
    auto synchronized = planning_scene_synchronizer_->SynchronizeBeforePlanning(between_nodes_resources);
    if (!synchronized.ok()) {
      return Result<std::optional<ProjectionRevisionDTO>>::Err(synchronized.error());
    }
    if (!synchronized.value().valid()) {
      return Result<std::optional<ProjectionRevisionDTO>>::Err(
          MakeError(kErrorExecutionRejected, ErrorReason::planning_scene_synchronization_invalid));
    }
    return Result<std::optional<ProjectionRevisionDTO>>::Ok(std::move(synchronized.value()));
  } catch (const std::exception& error) {
    return Result<std::optional<ProjectionRevisionDTO>>::Err(
        caught_exception_error(kErrorExecutionRejected, ErrorReason::planning_scene_synchronization_exception, error));
  } catch (...) {
    return Result<std::optional<ProjectionRevisionDTO>>::Err(
        caught_non_std_exception_error(kErrorExecutionRejected, ErrorReason::planning_scene_synchronization_exception));
  }
}

Result<ExecutionKernel::RetainedSceneSnapshotLease>
ExecutionKernel::retain_current_scene_snapshot_lease_inventory(std::uint64_t exec_id,
                                                               const std::string& move_id) {
  ICollisionWorldSnapshotPublisher* publisher = collision_resources_.snapshot().snapshot_publisher;
  if (publisher == nullptr) {
    return Result<RetainedSceneSnapshotLease>::Err(
        MakeError(kErrorExecutionRejected, ErrorReason::scene_projection_authority_unavailable));
  }
  std::string projection_lease_id = "execution_" + std::to_string(exec_id);
  if (!move_id.empty()) {
    projection_lease_id += "_" + move_id;
  }
  const ProjectionLeaseId requested_lease_id{projection_lease_id};
  try {
    auto inventory = publisher->retain_scene_snapshot_lease_inventory(requested_lease_id);
    if (!inventory.has_value() || !inventory->projection_binding.valid() ||
        inventory->projection_binding.projection_lease_id != requested_lease_id ||
        !inventory->bundle.world || inventory->bundle.world->revision.revision_id == 0 ||
        inventory->bundle.world->revision.content_hash.empty()) {
      if (inventory.has_value() && !inventory->projection_binding.projection_lease_id.empty()) {
        publisher->release_scene_snapshot_lease_inventory(
            inventory->projection_binding.projection_lease_id);
      }
      return Result<RetainedSceneSnapshotLease>::Err(
          MakeError(kErrorExecutionRejected, ErrorReason::planner_projection_retention_failed));
    }
    return Result<RetainedSceneSnapshotLease>::Ok(
        RetainedSceneSnapshotLease{*publisher, std::move(*inventory)});
  } catch (const std::exception& error) {
    return Result<RetainedSceneSnapshotLease>::Err(
        caught_exception_error(kErrorExecutionRejected, ErrorReason::planner_projection_retention_exception, error));
  } catch (...) {
    return Result<RetainedSceneSnapshotLease>::Err(
        caught_non_std_exception_error(kErrorExecutionRejected, ErrorReason::planner_projection_retention_exception));
  }
}

std::shared_ptr<CollisionCancellationToken> ExecutionKernel::install_validation_cancel_token() {
  auto token = std::make_shared<CollisionCancellationToken>();
  {
    std::scoped_lock lock(validation_cancel_mutex_);
    active_validation_cancel_token_ = token;
  }
  return token;
}

void ExecutionKernel::clear_validation_cancel_token(
    const std::shared_ptr<CollisionCancellationToken>& token) {
  std::scoped_lock lock(validation_cancel_mutex_);
  auto active = active_validation_cancel_token_.lock();
  if (active && active == token) {
    active_validation_cancel_token_.reset();
  }
}

void ExecutionKernel::request_active_validation_cancel(std::string reason) {
  std::shared_ptr<CollisionCancellationToken> token;
  {
    std::scoped_lock lock(validation_cancel_mutex_);
    token = active_validation_cancel_token_.lock();
  }
  if (token) {
    token->request_cancel(std::move(reason));
  }
}

ExecutionKernel::PlanningStop::PlanningStop(ExecutionKernel& kernel, std::stop_token caller,
                                            const std::uint64_t execution_id)
    : kernel_(kernel), execution_id_(execution_id),
      forward_(std::move(caller), Forward{source_}) {
  if (execution_id_ == 0U) return;
  std::scoped_lock lock(kernel_.planning_stop_mutex_);
  kernel_.active_planning_stop_ = source_;
  kernel_.active_planning_execution_id_ = execution_id_;
}

ExecutionKernel::PlanningStop::~PlanningStop() {
  if (execution_id_ == 0U) return;
  std::scoped_lock lock(kernel_.planning_stop_mutex_);
  if (kernel_.active_planning_stop_ == source_) {
    kernel_.active_planning_stop_ = std::stop_source(std::nostopstate);
    kernel_.active_planning_execution_id_ = 0U;
  }
}

std::function<void()> ExecutionKernel::PlanningStop::deadline() {
  expired_ = std::make_shared<std::atomic<bool>>(false);
  return [owner = &kernel_, stop = source_, expired = expired_]() mutable {
    EngineTimerScope timer_scope(owner);
    expired->store(true, std::memory_order_release);
    stop.request_stop();
  };
}

void ExecutionKernel::request_active_planning_cancel(const std::uint64_t execution_id) {
  std::stop_source active(std::nostopstate);
  {
    std::scoped_lock lock(planning_stop_mutex_);
    if (active_planning_execution_id_ == execution_id) active = active_planning_stop_;
  }
  // Outside the lock: the planner's own stop callback runs here.
  active.request_stop();
}

void ExecutionKernel::publish_execution_snapshot(ExecutionSnapshot snapshot,
                                                 const std::optional<double> progress) {
  stamp_active_request_correlation(snapshot);
  const auto fallback_timestamp_ns = snapshot.timestamp_ns == 0 ? clock_.now() : std::int64_t{0};
  if (const auto published = sm_.publish(std::move(snapshot), fallback_timestamp_ns, progress))
    note_published_snapshot(*published);
}

bool ExecutionKernel::wait_for_completion(int64_t timeout_ns) {
  return worker_signals_.wait_for_completion(timeout_ns);
}

std::vector<SpringCompressionDTO> ExecutionKernel::spring_compressions() const {
  RuntimeSpringCompressionSnapshot snapshot;
  {
    std::lock_guard<std::mutex> lock(spring_compression_mutex_);
    snapshot = spring_compression_;
  }
  return spring_compression_rows(snapshot);
}

std::vector<SpringCompressionDTO> spring_compression_rows(
    const RuntimeSpringCompressionSnapshot& snapshot) {
  std::vector<SpringCompressionDTO> out;
  if (snapshot.count == 0 || !snapshot.binding_owner || !snapshot.binding_owner->world) {
    return out;
  }
  const auto& bodies = snapshot.binding_owner->world->bodies;
  const auto append = [&](const std::string& rule_id, const CollisionBodyId& body_id,
                          const double depth_m, const std::array<double, 3>& push_direction) {
    const auto body = std::find_if(bodies.begin(), bodies.end(), [&](const auto& candidate) {
      return candidate.body_id == body_id;
    });
    if (body == bodies.end()) {
      return;
    }
    SpringCompressionDTO row;
    row.rule_id = rule_id;
    row.depth_m = depth_m;
    row.push_direction = push_direction;
    const std::string_view id = body_id;
    // Body ids: component/<component>/model/..., scene/<resource>/shape/<n>.
    const auto segment = [&](std::string_view prefix) -> std::optional<std::string> {
      if (id.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
      }
      const auto rest = id.substr(prefix.size());
      return std::string(rest.substr(0, rest.find('/')));
    };
    if (auto component = segment("component/");
        component && body->owner_kind == CollisionOwnerKind::kComponentModelBody) {
      row.a_kind = SpringCompressionDTO::SideKind::kComponentLink;
      row.a_component_id = std::move(*component);
      row.a_link = body->frame_id;
    } else if (auto resource = segment("scene/")) {
      row.a_kind = SpringCompressionDTO::SideKind::kSceneObject;
      row.a_scene_resource_id = std::move(*resource);
    } else {
      return;
    }
    out.push_back(std::move(row));
  };
  const auto side_a = [](const CollisionPairContactRule& rule) -> const CollisionBodyId& {
    return rule.side_a_is_body_b ? rule.pair.body_b : rule.pair.body_a;
  };
  // A grouped spring (OD-371) is one spring: its deepest compressed pair
  // gives the depth and direction of every side-a body of the rule, touching
  // or not, so the slider and its carried objects shift together.
  std::vector<const RuntimeSpringCompressionEntry*> groups;
  out.reserve(snapshot.count);
  for (std::size_t index = 0; index < snapshot.count; ++index) {
    const auto& entry = snapshot.entries[index];
    if (!entry.rule->contact()->spring_group) {
      append(entry.rule->rule_id, side_a(*entry.rule), entry.depth_m, entry.push_direction_a);
      continue;
    }
    const auto group = std::find_if(groups.begin(), groups.end(), [&](const auto* deepest) {
      return deepest->rule->rule_id == entry.rule->rule_id;
    });
    if (group == groups.end()) {
      groups.push_back(&entry);
    } else if (entry.depth_m > (*group)->depth_m) {
      *group = &entry;
    }
  }
  for (const auto* deepest : groups) {
    std::vector<CollisionBodyId> side_a_bodies;
    for (const auto& [pair, rule] : snapshot.binding_owner->policy_index->contact_rule_index) {
      static_cast<void>(pair);
      if (rule.rule_id == deepest->rule->rule_id && rule.contact() != nullptr &&
          rule.contact()->spring_group) {
        side_a_bodies.push_back(side_a(rule));
      }
    }
    std::sort(side_a_bodies.begin(), side_a_bodies.end());
    side_a_bodies.erase(std::unique(side_a_bodies.begin(), side_a_bodies.end()),
                        side_a_bodies.end());
    for (const auto& body_id : side_a_bodies) {
      append(deepest->rule->rule_id, body_id, deepest->depth_m, deepest->push_direction_a);
    }
  }
  return out;
}

RuntimeCollisionProtectionSnapshot ExecutionKernel::runtime_collision_protection_snapshot() const {
  std::lock_guard<std::mutex> lock(runtime_collision_protection_mutex_);
  return runtime_collision_protection_;
}

bool ExecutionKernel::refresh_published_runtime_collision_snapshot(
    std::optional<ErrorDTO>* failure, RuntimeCollisionQueryBundlePtr* published_bundle) {
  const auto fail_refresh = [this, failure, published_bundle](
                                const ErrorReason reason, std::optional<ErrorDTO> cause) {
    if (published_bundle != nullptr) {
      published_bundle->reset();
    }
    const auto cleared_epoch =
        runtime_collision_snapshot_invalidation_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.runtime_collision_snapshot_refresh_failures++;
    }
    if (failure != nullptr) {
      link::ErrorDetailsCollisionT details;
      details.runtime_collision_snapshot_invalidation_epoch = cleared_epoch;
      *failure = MakeError(kErrorValidationCollision, reason, std::move(details));
      if (cause.has_value()) SetCause(**failure, *cause);
    }
    link::ErrorDetailsExecutionAbortT details;
    details.runtime_collision_snapshot_invalidation_epoch = cleared_epoch;
    auto error = MakeError(kErrorExecutionAborted, reason, std::move(details));
    if (cause.has_value()) SetCause(error, std::move(*cause));
    emit_event({KernelEventType::kErrorRaised,
                sm_.status().execution_id,
                clock_.now(),
                {},
                {},
                std::move(error),
                {{"surface", "runtime_collision_monitor"}}});
    return false;
  };

  const auto resources = collision_resources_.snapshot();
  if (!resources.snapshot_publisher) {
    return fail_refresh(ErrorReason::missing_collision_world_snapshot_publisher, std::nullopt);
  }
  auto bundle = load_published_runtime_collision_query_bundle(*resources.snapshot_publisher);
  if (!bundle.ok()) {
    return fail_refresh(ErrorReason::runtime_collision_snapshot_refresh_failed,
                        std::move(bundle.error()));
  }
  if (!bundle.value() || !bundle.value()->world) {
    return fail_refresh(ErrorReason::runtime_collision_snapshot_not_published, std::nullopt);
  }
  if (published_bundle != nullptr) {
    *published_bundle = std::move(bundle.value());
  }
  return true;
}

ExecutionKernel::CollisionMonitoringStart ExecutionKernel::start_collision_monitoring(
    std::string reason, const CollisionWorldLeaseInventory* admission_inventory,
    RuntimeCollisionPolicyResolver resolver) {
  // A previous generation can still be finishing its engine query after its
  // pending schedule was cancelled. Runtime query results are non-owning views
  // into generation-local engine scratch, so the next session must not prepare
  // or mutate that engine until the old callback has fully returned. This
  // monitor's own in-flight wait gives exactly that: only its tick
  // (collision_check_tick) uses the query session and that engine, and an
  // old-generation callback not yet counted fails the generation check
  // before it reaches the tick. Nothing else on the RuntimeSafety lane
  // touches them, and the monitor member outlives this call, so the
  // lane-wide drain (kept for detach and teardown) is not waited for here.
  if (!stop_collision_monitor_if_attached(RuntimeCollisionMonitor::StopWait::kOwnCallbacks))
    return {0U, MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready)};

  std::optional<ErrorDTO> refresh_failure;
  RuntimeCollisionQueryBundlePtr initial_bundle;
  bool snapshot_ready = false;
  if (admission_inventory != nullptr && admission_inventory->projection_binding.valid() &&
      admission_inventory->bundle.world && admission_inventory->bundle.policy.has_value()) {
    initial_bundle = build_runtime_collision_query_bundle(
        admission_inventory->bundle, admission_inventory->projection_binding.projection_revision);
    snapshot_ready = initial_bundle && initial_bundle->world && initial_bundle->policy &&
                     initial_bundle->policy_index && initial_bundle->lookup_order_valid &&
                     initial_bundle->distance_selection_order_valid;
    if (!snapshot_ready) {
      refresh_failure = MakeError(kErrorValidationCollision,
                                  ErrorReason::retained_runtime_collision_bundle_invalid);
    }
  } else if (admission_inventory != nullptr) {
    refresh_failure = MakeError(kErrorValidationCollision,
                                ErrorReason::retained_runtime_collision_inventory_invalid);
  } else {
    snapshot_ready =
        refresh_published_runtime_collision_snapshot(&refresh_failure, &initial_bundle);
  }
  std::shared_ptr<RuntimeCollisionQuerySession> query_session;
  std::optional<ErrorDTO> query_prepare_error;
  const auto resources = collision_resources_.snapshot();
  std::optional<RuntimeCollisionStateProjection> projection;
  {
    std::lock_guard<std::mutex> projection_lock(runtime_collision_state_projection_mutex_);
    projection = runtime_collision_state_projection_;
  }
  if (!snapshot_ready) {
    query_prepare_error = std::move(refresh_failure);
  } else if (!resources.snapshot_publisher) {
    query_prepare_error = MakeError(kErrorValidationCollision, ErrorReason::missing_collision_world_snapshot_publisher);
  } else if (!resources.runtime_monitor_engine) {
    query_prepare_error = MakeError(kErrorValidationCollision, ErrorReason::missing_runtime_collision_query_engine);
  } else if (!projection) {
    query_prepare_error = MakeError(kErrorValidationCollision, ErrorReason::runtime_collision_projection_unavailable);
  } else {
    query_session = std::make_shared<RuntimeCollisionQuerySession>(
        std::move(*projection), *resources.snapshot_publisher, resources.runtime_monitor_engine,
        static_cast<std::int64_t>(config_.runtime_collision_immediate_query_budget_ns));
    query_prepare_error = query_session->prepare(initial_bundle, std::move(resolver));
    if (query_prepare_error) {
      query_session.reset();
    }
  }
  runtime_collision_query_session_.store(std::move(query_session), std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(spring_compression_mutex_);
    spring_compression_ = {};
  }
  std::uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lock(runtime_collision_protection_mutex_);
    runtime_collision_protection_.active = true;
    runtime_collision_protection_.generation = ++runtime_collision_protection_next_generation_;
    runtime_collision_protection_.execution_id = sm_.status().execution_id;
    runtime_collision_protection_.state_at_acquire = sm_.status().state;
    runtime_collision_protection_.reason = std::move(reason);
    runtime_collision_protection_epoch_.fetch_add(1, std::memory_order_acq_rel);
    generation = runtime_collision_protection_.generation;
    // A failed preparation never arms the monitor: the caller stops this
    // generation fail-closed and does not dispatch.
    if (!query_prepare_error) {
      if (!start_collision_monitor_if_attached())
        query_prepare_error = MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready);
    }
  }
  return {generation, std::move(query_prepare_error)};
}

void ExecutionKernel::stop_collision_monitoring(RuntimeCollisionMonitorRelease /*release*/,
                                                std::optional<std::uint64_t> expected_generation,
                                                bool drain_callbacks) {
  bool release_current = false;
  std::uint64_t coverage_execution_id = 0;
  std::optional<KernelEvent> coverage_summary;
  {
    std::unique_lock<std::mutex> lock(runtime_collision_protection_mutex_);
    release_current = runtime_collision_protection_.active &&
                      (!expected_generation.has_value() ||
                       runtime_collision_protection_.generation == *expected_generation);
    if (release_current) {
      coverage_execution_id = runtime_collision_protection_.execution_id;
      runtime_collision_protection_.active = false;
      runtime_collision_protection_.reason.clear();
      runtime_collision_protection_epoch_.fetch_add(1, std::memory_order_acq_rel);
      if (const auto lookahead =
              runtime_collision_lookahead_session_.load(std::memory_order_acquire)) {
        lookahead->disarm();
      }
    }
    if (!release_current && expected_generation.has_value()) {
      return;
    }
    // A drain (Reset, teardown) waits for the monitor's callbacks, which
    // take this lock: it runs with the lock released (no lock across a
    // cross-thread wait). Its callers hold off a new session meanwhile.
    if (drain_callbacks) lock.unlock();
    (void)stop_collision_monitor_if_attached(
        drain_callbacks ? RuntimeCollisionMonitor::StopWait::kLaneAndOwnCallbacks
                        : RuntimeCollisionMonitor::StopWait::kOwnCallbacksBounded);
    if (drain_callbacks) lock.lock();
    runtime_collision_query_session_.store(nullptr, std::memory_order_release);
    // OD-371: a spring left pressed stays drawn pressed until this robot's
    // next move starts (which clears it when it arms its monitor).
    if (release_current) {
      clear_runtime_collision_state_projection_unlocked();
      const auto generation = runtime_collision_stop_coverage_.active_generation();
      const auto now_ns = clock_.now();
      if (auto summary = runtime_collision_stop_coverage_.complete(generation, now_ns)) {
        std::map<std::string, std::string> details{
            {"reason", std::string(event_codes::kRuntimeCollisionStopCoverageSummary.token)},
            {"monitor_generation", std::to_string(summary->generation)},
            {"ticks_attempted", std::to_string(summary->ticks_attempted)},
            {"collision_queries_executed", std::to_string(summary->queries_executed)},
            {"unavailable_ticks", std::to_string(summary->unavailable_ticks)},
            {"longest_unavailable_interval_ns", std::to_string(summary->longest_unavailable_ns)},
            {"coverage_complete", summary->ticks_attempted > 0 &&
                                          summary->ticks_attempted == summary->queries_executed &&
                                          summary->unavailable_ticks == 0
                                      ? "true"
                                      : "false"},
            {"effective_coverage_ratio",
             summary->ticks_attempted == 0
                 ? "0"
                 : std::to_string(static_cast<double>(summary->queries_executed) /
                                  static_cast<double>(summary->ticks_attempted))}};
        for (std::size_t i = 0; i < summary->unavailable_by_reason.size(); ++i) {
          if (summary->unavailable_by_reason[i] == 0) {
            continue;
          }
          const auto reason = static_cast<RuntimeCollisionUnavailableReason>(i);
          details[std::string("unavailable_reason_") +
                  runtime_collision_unavailable_reason_name(reason)] =
              std::to_string(summary->unavailable_by_reason[i]);
        }
        coverage_summary = KernelEvent{KernelEventType::kRuntimeCollisionCoverage,
                                       coverage_execution_id,
                                       now_ns,
                                       {},
                                       {},
                                       std::nullopt,
                                       std::move(details)};
      }
    }
  }
  if (coverage_summary.has_value()) {
    emit_event(std::move(*coverage_summary));
  }
}

void ExecutionKernel::arm_runtime_collision_lookahead(
    std::uint64_t execution_id, std::uint64_t execution_generation,
    std::shared_ptr<const TrajectoryDTO> collision_trajectory,
    const CollisionWorldLeaseInventory& admission_inventory) {
  // The other components' sources, as bound for this execution's checks. In
  // a cell that has such sources the look-ahead never runs without them: a
  // trajectory that is not on the bound coordinates is refused below.
  std::vector<BoundCellModelStateSource> live_sources;
  bool live_sources_unbound = false;
  if (collision_trajectory) {
    const auto cell_sources = cell_model_state_sources();
    std::lock_guard<std::mutex> projection_lock(runtime_collision_state_projection_mutex_);
    if (runtime_collision_state_projection_ &&
        runtime_collision_state_projection_->query_joint_names == collision_trajectory->joint_names)
      live_sources = runtime_collision_state_projection_->live_sources;
    else
      live_sources_unbound = cell_sources != nullptr && !cell_sources->empty();
  }
  bool invalid_authority = false;
  {
    std::lock_guard<std::mutex> lock(runtime_collision_protection_mutex_);
    // Select the session under the same authority lock as the arm decision.
    // Teardown retires the session under this lock, so copying it beforehand
    // could let a dispatch arm a session after retirement had begun.
    const auto lookahead = runtime_collision_lookahead_session_.load(std::memory_order_acquire);
    if (!lookahead) {
      return;
    }
    const auto status = sm_.status();
    if (!runtime_collision_protection_.active ||
        runtime_collision_protection_.execution_id != execution_id ||
        status.state != ExecutionState::kExecuting || status.fact.has_value()) {
      return;
    }
    invalid_authority = execution_generation == 0 || !collision_trajectory ||
                        collision_trajectory->waypoints.empty() ||
                        !admission_inventory.projection_binding.valid() || live_sources_unbound;
    if (!invalid_authority) {
      lookahead->arm(execution_id, execution_generation, std::move(collision_trajectory),
                     std::move(live_sources));
      return;
    }
  }

  RuntimeCollisionLookaheadResult failure;
  failure.execution_id = execution_id;
  failure.execution_generation = execution_generation;
  failure.status = RuntimeCollisionLookaheadResultStatus::kInconclusive;
  failure.reason = execution_generation == 0
                       ? ErrorReason::execution_progress_generation_unavailable
                       : (!collision_trajectory || collision_trajectory->waypoints.empty()
                              ? ErrorReason::runtime_lookahead_trajectory_unavailable
                              : live_sources_unbound
                                    ? ErrorReason::runtime_collision_projection_unavailable
                                    : ErrorReason::runtime_lookahead_projection_revision_unavailable);
  apply_runtime_collision_lookahead_result(std::move(failure));
}

void ExecutionKernel::apply_runtime_collision_lookahead_result(
    RuntimeCollisionLookaheadResult result,
    const RuntimeCollisionLookaheadSession* source_session) {
  if (apply_runtime_collision_lookahead_authority(result, source_session) ==
      RuntimeCollisionLookaheadAuthorityDisposition::kAccepted) {
    emit_runtime_collision_lookahead_evidence(std::move(result));
  }
}

RuntimeCollisionLookaheadAuthorityDisposition
ExecutionKernel::apply_runtime_collision_lookahead_authority(
    RuntimeCollisionLookaheadResult& result,
    const RuntimeCollisionLookaheadSession* source_session) {
  if (!runtime_lookahead_requires_authority(result)) {
    return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
  }

  // Keep the pre-authority error fixed-size. Exact sample lists and engine
  // diagnostics are observer evidence and may be large at the configured
  // sample cap; building them before latching the stop would delay authority.
  auto authority_error =
      runtime_lookahead_error(result, AbortedSurface::addressed_runtime_collision_authority);

  {
    EventDeferralScope event_scope(*this);
    std::unique_lock<std::mutex> lock(runtime_collision_protection_mutex_);
    if (result.arm_generation != 0) {
      const auto current_session =
          runtime_collision_lookahead_session_.load(std::memory_order_acquire);
      if (!current_session || current_session.get() != source_session ||
          !current_session->accept_result_for_current_arm(
              result.execution_id, result.execution_generation, result.arm_generation,
              result.permit_generation)) {
        return RuntimeCollisionLookaheadAuthorityDisposition::kStale;
      }
    }
    const auto status = sm_.status();
    if (!runtime_collision_protection_.active ||
        runtime_collision_protection_.execution_id != result.execution_id ||
        addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == result.execution_id ||
        status.state != ExecutionState::kExecuting || status.fact.has_value()) {
      return RuntimeCollisionLookaheadAuthorityDisposition::kStale;
    }
    if (result.arm_generation != 0 &&
        execution_backend_.claim_execution_progress_hazard(result.execution_generation) !=
            ExecutionProgressHazardClaimResult::kClaimed) {
      return RuntimeCollisionLookaheadAuthorityDisposition::kStale;
    }
    runtime_collision_protection_epoch_.fetch_add(1, std::memory_order_acq_rel);
    cache_.invalidate_all();
    // The collision is a participant fact. The addressed Kernel resolves and
    // accepts the containment Stop (or escalates an active one) from this
    // synchronous event; the participant keeps no local fault latch.
    KernelEvent handoff_event;
    handoff_event.type = KernelEventType::kCollisionDetected;
    handoff_event.execution_id = result.execution_id;
    handoff_event.timestamp_ns = clock_.now();
    handoff_event.error = std::move(authority_error);
    handoff_event.details = {{"addressed_stop_authority_handoff", "true"}};
    emit_event(std::move(handoff_event));
    lock.unlock();
    event_scope.flush();
  }

  // The synchronous handoff linearized the addressed Stop when the owner
  // accepted it; this result then belongs to the replaced trajectory and is
  // not repeated as telemetry evidence.
  if (addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == result.execution_id) {
    return RuntimeCollisionLookaheadAuthorityDisposition::kStale;
  }
  result.stop_authority_signalled = true;
  result.authority_rejected = false;
  result.authority_rejection_reason.reset();
  return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
}

void ExecutionKernel::emit_runtime_collision_lookahead_evidence(
    RuntimeCollisionLookaheadResult result) {
  if (!runtime_lookahead_requires_authority(result)) {
    return;
  }

  auto error = runtime_lookahead_error(result, AbortedSurface::observed_runtime_lookahead);
  const bool in_collision =
      result.status == RuntimeCollisionLookaheadResultStatus::kCollision;
  auto& facts = *DetailsOf<link::ErrorDetailsExecutionAbortT>(error);
  auto& lookahead = *facts.lookahead;
  lookahead.stop_authority_signalled = result.stop_authority_signalled;
  if (result.selection_computed) {
    lookahead.eligible_source_waypoints = result.eligible_source_waypoints;
    lookahead.sampling_reduced = result.sampling_reduced;
  }
  if (result.validation_completed) lookahead.workers_used = result.workers_used;
  if (result.job_context_observed) {
    lookahead.worker_active_duration_ns = result.worker_active_duration_ns;
  }
  // The engine's waypoint index counts the look-ahead's own samples.
  if (auto& record = result.details.collision_result; record && record->waypoint_index) {
    lookahead.local_sample_index = *record->waypoint_index;
    record->waypoint_index.reset();
  }
  facts.collision_result = std::move(result.details.collision_result);
  facts.contact_rule = std::move(result.details.contact_rule);
  facts.peer_component_id = std::move(result.details.peer_component_id);
  if (result.cause) SetCause(error, *result.cause);

  emit_contact_rule_violation_event(result.execution_id, error);

  KernelEvent event;
  event.type = in_collision ? KernelEventType::kCollisionDetected : KernelEventType::kErrorRaised;
  event.execution_id = result.execution_id;
  event.timestamp_ns = clock_.now();
  event.error = std::move(error);
  emit_event(std::move(event));
  if (in_collision) {
    std::lock_guard<std::mutex> collision_metrics_lock(metrics_mutex_);
    ++metrics_.collision_detections;
  }
  if (result.authority_rejected) {
    auto rejection = MakeError(kErrorInvalidRequest);
    if (result.authority_rejection_reason) rejection.reason = *result.authority_rejection_reason;
    emit_event({KernelEventType::kErrorRaised,
                result.execution_id,
                clock_.now(),
                {},
                {},
                std::move(rejection),
                {{"surface", "observed_runtime_lookahead"}}});
  }
}

void ExecutionKernel::emit_contact_rule_violation_event(
    std::uint64_t execution_id, const ErrorDTO& error,
    std::optional<ContactRuleResponse> response_override) {
  const auto violated = [](const auto* facts) {
    return facts != nullptr && facts->contact_rule && facts->contact_rule->contact_rule_violation;
  };
  const auto* validation = DetailsOf<ValidationCollisionDetails>(error);
  const auto* aborted = DetailsOf<ExecutionAbortedDetails>(error);
  if (!violated(validation) && !violated(aborted)) {
    return;
  }
  // The violation's error, whose `contact_rule` member is the event's fact.
  auto violation = error;
  if (response_override.has_value()) {
    if (auto* facts = DetailsOf<ValidationCollisionDetails>(violation); violated(facts)) {
      facts->contact_rule->response = *response_override;
    } else if (auto* facts = DetailsOf<ExecutionAbortedDetails>(violation); violated(facts)) {
      facts->contact_rule->response = *response_override;
    }
  }
  emit_event({KernelEventType::kContactRuleViolation,
              execution_id,
              clock_.now(),
              {},
              {},
              std::move(violation),
              {}});
}

void ExecutionKernel::revoke_runtime_collision_lookahead_clear_permits() noexcept {
  stop_revocation_generation_.fetch_add(1, std::memory_order_acq_rel);
  if (const auto lookahead = runtime_collision_lookahead_session_.load(std::memory_order_acquire)) {
    lookahead->revoke_clear_permits();
  }
}

void ExecutionKernel::set_runtime_collision_state_projection(
    RuntimeCollisionStateProjection projection) {
  std::lock_guard<std::mutex> protection_lock(runtime_collision_protection_mutex_);
  std::lock_guard<std::mutex> lock(runtime_collision_state_projection_mutex_);
  runtime_collision_state_projection_ = std::move(projection);
}

void ExecutionKernel::clear_runtime_collision_state_projection_unlocked() {
  std::lock_guard<std::mutex> lock(runtime_collision_state_projection_mutex_);
  runtime_collision_state_projection_.reset();
}

void ExecutionKernel::clear_runtime_collision_state_projection() {
  std::lock_guard<std::mutex> protection_lock(runtime_collision_protection_mutex_);
  clear_runtime_collision_state_projection_unlocked();
}

void ExecutionKernel::finish_execute_worker() {
  worker_signals_.mark_complete();
  // A refresh already scheduled may have captured before this completion.
  recovery_assessment_dirty_.store(true, std::memory_order_release);
  schedule_recovery_assessment_refresh("terminal_cleanup_completed");
}

Result<void> ExecutionKernel::retire_prepared_motion_membership(
    const PreparedMotionSession* preserve_pending) {
  // Called with lifecycle serialization after the execution worker has joined
  // and the owning cleanup has established settlement. Never a Stop callback.
  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
  }
  std::shared_ptr<PreparedMotionSession> pending;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    pending = pending_prepared_motion_session_;
  }
  if (pending && pending.get() != preserve_pending) {
    if (pending->backend_prepare_result &&
        pending->backend_prepare_result->state == PrepareParticipantResultStateDTO::kPrepared) {
      const auto retired_pending = execution_backend_.RetirePreparedExecution(pending->execution_id);
      if (!retired_pending.ok()) return retired_pending;
    }
    const auto released =
        execution_backend_.EndReplacementPreparationScaleHold(pending->execution_id);
    if (!released.ok()) return released;
    std::lock_guard lock(prepared_motion_session_mutex_);
    if (pending_prepared_motion_session_ == pending) pending_prepared_motion_session_.reset();
  }
  if (!session) return Result<void>::Ok();
  const auto retired = execution_backend_.RetirePreparedExecution(session->execution_id);
  if (!retired.ok()) return retired;
  const auto released =
      execution_backend_.EndReplacementPreparationScaleHold(session->execution_id);
  if (!released.ok()) return released;
  std::lock_guard lock(prepared_motion_session_mutex_);
  if (active_prepared_motion_session_ == session) active_prepared_motion_session_.reset();
  return Result<void>::Ok();
}

bool ExecutionKernel::retire_execute_worker(std::unique_lock<std::mutex>& lifecycle_lock,
                                            const bool containment_already_certified) {
  if (execution_worker_retiring_) return false;
  if (!worker_thread_.joinable()) {
    return true;
  }
  if (replacement_worker_retiring_) return false;
  certified_containment_retirement_.store(containment_already_certified, std::memory_order_release);
  if (worker_thread_.get_id() == std::this_thread::get_id()) {
    worker_thread_.request_stop();
    worker_signals_.notify();
    return false;
  }

  execution_worker_retiring_ = true;
  replacement_worker_retiring_ = replacement_preparation_thread_.joinable();
  std::stop_source replacement_cancellation{std::nostopstate};
  {
    std::lock_guard owner_lock(prepared_motion_session_mutex_);
    if (pending_prepared_motion_session_) {
      replacement_cancellation = pending_prepared_motion_session_->replacement_cancellation;
    }
  }
  auto replacement_worker = std::move(replacement_preparation_thread_);
  auto execution_worker = std::move(worker_thread_);
  lifecycle_lock.unlock();
  // request_stop runs the planner and validation callbacks synchronously.
  // Keep the exact task's stop state, with neither owner lock held.
  replacement_cancellation.request_stop();
  if (replacement_worker.joinable()) replacement_worker.request_stop();
  execution_worker.request_stop();
  worker_signals_.notify();
  if (replacement_worker.joinable()) replacement_worker.join();
  execution_worker.join();
  lifecycle_lock.lock();
  certified_containment_retirement_.store(false, std::memory_order_release);
  execution_worker_retiring_ = false;
  replacement_worker_retiring_ = false;
  lifecycle_worker_retirement_cv_.notify_all();
  return true;
}

bool ExecutionKernel::prepared_motion_cancel_requested(
    const std::shared_ptr<PreparedMotionSession>& prepared_session) {
  if (!prepared_session) return false;
  std::lock_guard lock(prepared_session->mutex);
  return prepared_session->cancel_requested;
}

bool ExecutionKernel::finalize_prepared_motion_cancellation_if_requested(
    const std::shared_ptr<PreparedMotionSession>& prepared_session,
    const ExecuteRequestDTO& request, const std::uint64_t exec_id,
    ActiveMotionExecution& motion_state, const char* reason) {
  if (!prepared_motion_cancel_requested(prepared_session)) return false;
  motion_state.record_terminal(std::nullopt);
  (void)settle_execution(exec_id, request.move_id,
                         ParticipantExecutionFact{
                             ParticipantExecutionFactKind::kCancelledBeforeDispatch,
                             ParticipantEffectKnowledge::kNoEffect, std::nullopt},
                         reason);
  return true;
}

void ExecutionKernel::settle_local_failure(const ExecuteRequestDTO& request,
                                           const std::uint64_t exec_id,
                                           ActiveMotionExecution& motion_state, ErrorDTO error,
                                           const ParticipantEffectKnowledge effect,
                                           const char* reason,
                                           std::optional<ExecutionSnapshot> final_snapshot,
                                           const std::optional<double> final_progress,
                                           const bool raise_error) {
  motion_state.record_terminal(error);
  (void)settle_execution(
      exec_id, request.move_id,
      ParticipantExecutionFact{ParticipantExecutionFactKind::kLocalFailure, effect, std::move(error)},
      reason, std::move(final_snapshot), final_progress, raise_error);
}

bool ExecutionKernel::send_refused_by_addressed_stop(const std::uint64_t exec_id,
                                                     const ErrorDTO& refusal) const {
  // The backend refuses the send (or its tool-context step) with this reason
  // only because a Stop stage of this participant came first; the stage
  // itself fenced the goal, so it never goes out. Only an addressed Stop of
  // this execution owns that outcome.
  return HasReason(refusal, ErrorReason::execution_port_stop_in_flight) &&
         addressed_stop_fence_execution_id_.load(std::memory_order_seq_cst) == exec_id;
}

void ExecutionKernel::end_send_refused_by_addressed_stop(const ExecuteRequestDTO& request,
                                                         const std::uint64_t exec_id,
                                                         ActiveMotionExecution& motion_state) {
  // The goal did not go out because the addressed Stop came first: end as a
  // Stop before dispatch does (session cancelled before dispatch, no-effect
  // fact), so the Stop's settlement is the only outcome. No local failure.
  const auto& session = motion_state.prepared_session;
  {
    std::lock_guard lock(session->mutex);
    session->cancel_requested = true;
    session->state = ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
  }
  session->changed.notify_all();
  // The worker services a replacement's progress at once (OD-524 (1)).
  execution_backend_.WakeWaiters();
  (void)finalize_prepared_motion_cancellation_if_requested(
      session, request, exec_id, motion_state, "prepared_motion_cancelled_before_dispatch");
}

void ExecutionKernel::report_dispatch_outcome(PreparedMotionSession& session,
                                              const std::uint64_t exec_id,
                                              const bool dispatched) noexcept {
  // Pairs with call (1): either the fence saw the outcome known (and its Stop
  // does not wait), or this load sees the fence and the waiting Stop gets
  // the report. Both seq_cst.
  session.send_outcome_known.store(true, std::memory_order_seq_cst);
  // A preparation of the next motion may wait for this outcome. The lock
  // orders the store with its check, so the wake-up cannot be missed.
  { std::lock_guard lock(session.mutex); }
  session.changed.notify_all();
  if (addressed_stop_fence_execution_id_.load(std::memory_order_seq_cst) != exec_id) return;
  try {
    KernelEvent event{KernelEventType::kParticipantDispatchOutcome,
                      exec_id,
                      clock_.now(),
                      {},
                      {},
                      std::nullopt,
                      {{"dispatched", dispatched ? "true" : "false"}}};
    if (!dispatched) {
      const auto status = sm_.status();
      if (status.execution_id == exec_id) event.participant_fact = status.fact;
    }
    emit_event(std::move(event));
  } catch (...) {
    // Called from a destructor on the worker's exception path; only the
    // event's own allocation can throw here.
  }
}

ExecutionKernel::ExecuteWorkerPlanPhaseResult ExecutionKernel::execute_worker_plan_phase(
    std::stop_token st, ExecuteRequestDTO& request,
    const CollisionWorldLeaseInventory& projection_inventory, std::uint64_t exec_id,
    std::optional<TrajectoryDTO> cached_trajectory, const std::uint32_t cached_planning_attempt_index,
    ActiveMotionExecution& motion_state,
    const std::shared_ptr<PreparedMotionSession>& prepared_session) {
  ExecuteWorkerPlanPhaseResult result;

  if (st.stop_requested()) {
    motion_state.record_terminal(std::nullopt);
    result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return result;
  }
  if (finalize_prepared_motion_cancellation_if_requested(
          prepared_session, request, exec_id, motion_state,
          "prepared_motion_cancelled_before_planning")) {
    result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return result;
  }

  if (prepared_session && prepared_session->authority.replacement &&
      prepared_session->authority.replacement->spring_return) {
    std::shared_ptr<const PreparedOperationParticipantDTO> participant;
    {
      std::lock_guard lock(prepared_session->mutex);
      participant = prepared_session->participant;
    }
    const auto& motion = std::get<PreparedMotionExecutionDTO>(participant->payload);
    result.trajectory = motion.trajectory;
    result.plan_request = motion.plan_request;
    result.planning_result = motion.planning_evidence.planning_result;
    return result;
  }
  const bool cache_hit = cached_trajectory.has_value();
  result.active_trajectory_from_cache = cache_hit;
  if (cache_hit) {
    // The attempt that planned the cached trajectory: its revalidation uses
    // that attempt's collision-check step.
    auto cached_request = make_plan_request(request, projection_inventory,
                                            cached_planning_attempt_index, nullptr);
    if (!cached_request.ok()) {
      if (finalize_prepared_motion_cancellation_if_requested(
              prepared_session, request, exec_id, motion_state,
              "prepared_motion_cancelled_during_cached_plan_validation")) {
        result.status = ExecuteWorkerPhaseStatus::kTerminal;
        return result;
      }
      const auto error = cached_request.error();
      settle_local_failure(request, exec_id, motion_state, error,
                           ParticipantEffectKnowledge::kNoEffect, "cached_plan_request_failed",
                           std::nullopt, std::nullopt, /*raise_error=*/true);
      result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return result;
    }
    result.plan_request = std::move(cached_request.value());
    result.planning_result =
        PlanResultDTO{std::make_optional(*cached_trajectory), std::nullopt,
                      projection_inventory.projection_binding.projection_revision};
    result.trajectory = std::move(*cached_trajectory);
    return result;
  }

  // Built before the deadline timer and checked after the cancel flags, so a
  // Reset or pre-dispatch cancel at any time reaches this call.
  PlanningStop planning(*this, {}, exec_id);
  if (planning_reset_requested_.load(std::memory_order_acquire) ||
      prepared_motion_cancel_requested(prepared_session))
    planning.request_stop();
  ScheduleHandle planning_timeout_handle = 0;
  const auto planning_start_ns = clock_.now();
  const int64_t planning_timeout_ns =
      (request.timeouts.planning_timeout_s > 0)
          ? static_cast<int64_t>(request.timeouts.planning_timeout_s * 1e9)
          : 0;
  if (planning_timeout_ns > 0) {
    const int64_t deadline = planning_start_ns + planning_timeout_ns;
    // Monitoring lane: the watchdog must fire even when the planner
    // and collision-monitor are blocked behind the scene lock. It only
    // records the expiry and cancels planning; this worker reports the fact.
    planning_timeout_handle =
        scheduler_.schedule(deadline, planning.deadline(), SchedulerPriority::Monitoring);
  }

  auto plan_result = prepared_session && prepared_session->authority.continuation
                         ? plan_motion_continuation(request, projection_inventory,
                                                    *prepared_session->authority.continuation,
                                                    planning.token())
                         : plan_trajectory_with_evidence(request, projection_inventory,
                                                         planning.token());
  const bool planning_timed_out =
      planning_timeout_ns > 0 && (planning.deadline_expired() ||
                                  (clock_.now() - planning_start_ns) >= planning_timeout_ns);

  if (planning_timeout_handle != 0) {
    scheduler_.cancel(planning_timeout_handle);
  }

  if (finalize_prepared_motion_cancellation_if_requested(
          prepared_session, request, exec_id, motion_state,
          "prepared_motion_cancelled_during_planning")) {
    result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return result;
  }

  if (planning_reset_requested_.load(std::memory_order_acquire) ||
      sm_.status().state == ExecutionState::kIdle) {
    // Certified-containment retirement owns this execution. The planner
    // cancel can complete before retirement returns the participant to Idle,
    // so the cancellation result is not a planning failure.
    motion_state.record_terminal(std::nullopt);
    result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return result;
  }

  if (planning_timed_out || !plan_result.ok()) {
    // A planning deadline that expires before dispatch is a planning failure
    // `planning_timeout`, whichever timer noticed it first (this Kernel's
    // deadline or the planner backend); it is never a Stop.
    const ErrorDTO planning_error =
        planning_timed_out ? MakeError(kErrorPlanningTimeout)
                           : plan_result.error();
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.plans_failed++;
    }
    settle_local_failure(request, exec_id, motion_state, planning_error,
                         ParticipantEffectKnowledge::kNoEffect, "planning_failed", std::nullopt,
                         std::nullopt, /*raise_error=*/true);
    result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return result;
  }

  result.plan_request = std::move(plan_result.value().request);
  result.planning_result = std::move(plan_result.value().result);
  result.trajectory = *result.planning_result->trajectory;

  emit_event({KernelEventType::kPlanCompleted, exec_id, clock_.now(), {}, {}, std::nullopt, {}});
  {
    std::lock_guard<std::mutex> lock(metrics_mutex_);
    metrics_.plans_succeeded++;
  }

  auto prev_state2 = sm_.status().state;
  auto r2 = sm_.try_transition(ExecutionState::kValidating);
  if (!r2.ok()) {
    settle_local_failure(request, exec_id, motion_state,
                         MakeError(kErrorInternalError),
                         ParticipantEffectKnowledge::kNoEffect, "validating_transition_rejected");
    result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return result;
  }
  emit_event({KernelEventType::kStateTransition,
              exec_id,
              clock_.now(),
              prev_state2,
              ExecutionState::kValidating,
              std::nullopt,
              {}});
  auto validating_snapshot = get_execution_snapshot();
  validating_snapshot.timestamp_ns = clock_.now();
  validating_snapshot.execution_id = exec_id;
  validating_snapshot.move_id = request.move_id;
  validating_snapshot.state = ExecutionState::kValidating;
  validating_snapshot.progress = 0.0;
  publish_execution_snapshot(std::move(validating_snapshot));
  return result;
}

ExecutionKernel::ExecuteWorkerValidationPhaseResult
ExecutionKernel::execute_worker_validate_replan_phase(
    std::stop_token st, const ExecuteRequestDTO& request, std::uint64_t exec_id,
    TrajectoryDTO& trajectory, std::optional<PlanRequestDTO>& plan_request,
    std::optional<PlanResultDTO>& planning_result, bool& active_trajectory_from_cache,
    CollisionWorldLeaseInventory& scene_snapshot_lease_inventory,
    ActiveMotionExecution& motion_state,
    const std::shared_ptr<PreparedMotionSession>& prepared_session) {
  ExecuteWorkerValidationPhaseResult phase_result;
  if (prepared_session && prepared_session->authority.replacement &&
      prepared_session->authority.replacement->spring_return) {
    std::shared_ptr<const PreparedOperationParticipantDTO> participant;
    {
      std::lock_guard lock(prepared_session->mutex);
      participant = prepared_session->participant;
      phase_result.collision_trajectory = prepared_session->replacement_collision_trajectory;
    }
    const auto& motion = std::get<PreparedMotionExecutionDTO>(participant->payload);
    phase_result.collision_world_revision = motion.validation_evidence.collision_world_revision;
    phase_result.validation_evidence = motion.validation_evidence;
    const TrajectoryDTO missing_curve;
    const auto cell_sources = cell_model_state_sources();
    auto projection = build_runtime_collision_state_projection(
        trajectory, phase_result.collision_trajectory ? *phase_result.collision_trajectory
                                                     : missing_curve,
        cell_sources.get());
    if (!projection.ok()) {
      settle_local_failure(request, exec_id, motion_state, projection.error(),
                           ParticipantEffectKnowledge::kNoEffect, "validation_failed",
                           std::nullopt, std::nullopt, /*raise_error=*/true);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
    set_runtime_collision_state_projection(std::move(projection.value()));
    return phase_result;
  }
  // A cached trajectory that fails validation against the latest scene is
  // always re-planned once.
  const int max_authoritative_validation_attempts =
      std::max(active_trajectory_from_cache ? 2 : 1,
               1 + config_.authoritative_validation_collision_replan_attempts);
  int authoritative_validation_attempt = 0;
  Result<CollisionValidationSuccess> val_result =
      Result<CollisionValidationSuccess>::Err(ErrorCode::kInternalError);
  bool conclusive_collision_failure = false;
  while (true) {
    emit_event({KernelEventType::kValidationStarted,
                exec_id,
                clock_.now(),
                {},
                {},
                std::nullopt,
                {{"attempt_index", std::to_string(authoritative_validation_attempt)},
                 {"max_attempts", std::to_string(max_authoritative_validation_attempts)}}});

    // A fresh plan without a contact or release rule is collision-checked
    // again only when the Deployment keeps `collision_check_fresh_plans` on.
    val_result = validate_trajectory(
        trajectory, request, scene_snapshot_lease_inventory, nullptr, {},
        &conclusive_collision_failure, {}, nullptr,
        !active_trajectory_from_cache &&
            !collision_check_fresh_plans_.load(std::memory_order_acquire));
    if (finalize_prepared_motion_cancellation_if_requested(
            prepared_session, request, exec_id, motion_state,
            "prepared_motion_cancelled_during_validation")) {
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
    if (val_result.ok()) {
      break;
    }
    const auto& validation_error = val_result.error();
    const bool failed_cached_trajectory = active_trajectory_from_cache;
    if (failed_cached_trajectory) {
      if (prepared_session) {
        std::lock_guard lock(prepared_session->mutex);
        prepared_session->prepared_used = false;
      }
      emit_event({KernelEventType::kCacheRevalidationFailed,
                  exec_id,
                  clock_.now(),
                  {},
                  {},
                  validation_error,
                  {{"move_id", request.move_id}, {"reason", "current_validation_failed"}}});
      std::lock_guard<std::mutex> metrics_lock(metrics_mutex_);
      metrics_.cache_revalidations_failed++;
    }
    const bool can_replan_authoritative_collision =
        (failed_cached_trajectory || authoritative_collision_replan_candidate(validation_error)) &&
        authoritative_validation_attempt + 1 < max_authoritative_validation_attempts &&
        sm_.status().state == ExecutionState::kValidating && !st.stop_requested();
    if (!can_replan_authoritative_collision) {
      break;
    }

    std::map<std::string, std::string> retry_details;
    retry_details["reason"] = failed_cached_trajectory ? "cache_revalidation_failed_replan"
                                                       : std::string(event_codes::kAuthoritativeValidationReplan.token);
    retry_details["attempt_index"] = std::to_string(authoritative_validation_attempt);
    retry_details["next_attempt_index"] = std::to_string(authoritative_validation_attempt + 1);
    retry_details["max_attempts"] = std::to_string(max_authoritative_validation_attempts);
    retry_details["move_id"] = request.move_id;
    emit_contact_rule_violation_event(exec_id, validation_error);
    emit_event({KernelEventType::kValidationFailed,
                exec_id,
                clock_.now(),
                {},
                {},
                validation_error,
                std::move(retry_details)});

    const auto cache_key = trajectory_cache_key(request);
    if (request.cache_mode != CacheMode::kDisable && cache_.contains(cache_key)) {
      cache_.invalidate(cache_key);
      emit_event({KernelEventType::kCacheInvalidated,
                  exec_id,
                  clock_.now(),
                  {},
                  {},
                  std::nullopt,
                  {{"move_id", request.move_id},
                   {"reason", failed_cached_trajectory ? "cache_revalidation_failed"
                                                       : std::string(event_codes::kAuthoritativeValidationReplan.token)}}});
      {
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        metrics_.cache_invalidations++;
      }
    }

    auto retry_transition_from = sm_.status().state;
    auto retry_transition = sm_.try_transition(ExecutionState::kPlanning);
    if (!retry_transition.ok()) {
      break;
    }
    emit_event({KernelEventType::kStateTransition,
                exec_id,
                clock_.now(),
                retry_transition_from,
                ExecutionState::kPlanning,
                std::nullopt,
                {{"reason", std::string(event_codes::kAuthoritativeValidationReplan.token)},
                 {"attempt_index", std::to_string(authoritative_validation_attempt + 1)}}});
    auto planning_retry_snapshot = get_execution_snapshot();
    planning_retry_snapshot.timestamp_ns = clock_.now();
    planning_retry_snapshot.execution_id = exec_id;
    planning_retry_snapshot.move_id = request.move_id;
    planning_retry_snapshot.state = ExecutionState::kPlanning;
    planning_retry_snapshot.progress = 0.0;
    publish_execution_snapshot(std::move(planning_retry_snapshot));

    ++authoritative_validation_attempt;
    emit_event({KernelEventType::kPlanStarted,
                exec_id,
                clock_.now(),
                {},
                {},
                std::nullopt,
                {{"reason", std::string(event_codes::kAuthoritativeValidationReplan.token)},
                 {"attempt_index", std::to_string(authoritative_validation_attempt)}}});
    PlanningStop replanning(*this, {}, exec_id);
    if (planning_reset_requested_.load(std::memory_order_acquire) ||
        prepared_motion_cancel_requested(prepared_session))
      replanning.request_stop();
    ScheduleHandle replan_timeout_handle = 0;
    const auto replan_start_ns = clock_.now();
    const int64_t replan_timeout_ns =
        (request.timeouts.planning_timeout_s > 0)
            ? static_cast<int64_t>(request.timeouts.planning_timeout_s * 1e9)
            : 0;
    if (replan_timeout_ns > 0) {
      const int64_t deadline = replan_start_ns + replan_timeout_ns;
      replan_timeout_handle =
          scheduler_.schedule(deadline, replanning.deadline(), SchedulerPriority::Monitoring);
    }
    auto replan_result =
        plan_trajectory_with_evidence(request, scene_snapshot_lease_inventory,
                                      replanning.token(),
                                      static_cast<std::uint32_t>(authoritative_validation_attempt));
    const bool replan_timed_out =
        replan_timeout_ns > 0 && (replanning.deadline_expired() ||
                                  (clock_.now() - replan_start_ns) >= replan_timeout_ns);
    if (replan_timeout_handle != 0) {
      scheduler_.cancel(replan_timeout_handle);
    }

    if (finalize_prepared_motion_cancellation_if_requested(
            prepared_session, request, exec_id, motion_state,
            "prepared_motion_cancelled_during_validation_replan")) {
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }

    const auto post_replan_status = sm_.status();
    if (post_replan_status.state == ExecutionState::kIdle || post_replan_status.fact.has_value()) {
      // Retired, or an exact cancellation already reported its fact.
      motion_state.record_terminal(std::nullopt);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
    if (replan_timed_out || !replan_result.ok()) {
      // An expired replan deadline is the same planning failure
      // `planning_timeout` as one the planner reports; never a Stop.
      const ErrorDTO replan_error =
          replan_timed_out ? MakeError(kErrorPlanningTimeout)
                           : replan_result.error();
      {
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        metrics_.plans_failed++;
      }
      settle_local_failure(request, exec_id, motion_state, replan_error,
                           ParticipantEffectKnowledge::kNoEffect,
                           "authoritative_validation_replan_failed", std::nullopt, std::nullopt,
                           /*raise_error=*/true);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }

    plan_request = std::move(replan_result.value().request);
    planning_result = std::move(replan_result.value().result);
    trajectory = *planning_result->trajectory;
    active_trajectory_from_cache = false;
    emit_event({KernelEventType::kPlanCompleted,
                exec_id,
                clock_.now(),
                {},
                {},
                std::nullopt,
                {{"reason", std::string(event_codes::kAuthoritativeValidationReplan.token)},
                 {"attempt_index", std::to_string(authoritative_validation_attempt)}}});
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.plans_succeeded++;
    }
    auto retry_validating_from = sm_.status().state;
    auto retry_validating_transition = sm_.try_transition(ExecutionState::kValidating);
    if (!retry_validating_transition.ok()) {
      settle_local_failure(
          request, exec_id, motion_state,
          MakeError(kErrorInternalError),
          ParticipantEffectKnowledge::kNoEffect, "authoritative_replan_validating_failed");
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
    emit_event({KernelEventType::kStateTransition,
                exec_id,
                clock_.now(),
                retry_validating_from,
                ExecutionState::kValidating,
                std::nullopt,
                {{"reason", std::string(event_codes::kAuthoritativeValidationReplan.token)},
                 {"attempt_index", std::to_string(authoritative_validation_attempt)}}});
    auto retry_validating_snapshot = get_execution_snapshot();
    retry_validating_snapshot.timestamp_ns = clock_.now();
    retry_validating_snapshot.execution_id = exec_id;
    retry_validating_snapshot.move_id = request.move_id;
    retry_validating_snapshot.state = ExecutionState::kValidating;
    retry_validating_snapshot.progress = 0.0;
    publish_execution_snapshot(std::move(retry_validating_snapshot));
  }
  if (val_result.ok()) {
    const auto cell_sources = cell_model_state_sources();
    auto projection_result = build_runtime_collision_state_projection(
        trajectory, val_result.value().collision_trajectory, cell_sources.get());
    if (!projection_result.ok()) {
      val_result = Result<CollisionValidationSuccess>::Err(projection_result.error());
    } else {
      set_runtime_collision_state_projection(std::move(projection_result.value()));
    }
  }

  if (!val_result.ok()) {
    if (prepared_session) {
      std::lock_guard lock(prepared_session->mutex);
      prepared_session->conclusive_collision_failure = conclusive_collision_failure;
    }
    emit_contact_rule_violation_event(exec_id, val_result.error());
    emit_event({KernelEventType::kValidationFailed,
                exec_id,
                clock_.now(),
                {},
                {},
                std::nullopt,
                {{"reason", "validation failed"}}});
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.validations_failed++;
    }
    settle_local_failure(request, exec_id, motion_state, val_result.error(),
                         ParticipantEffectKnowledge::kNoEffect, "validation_failed",
                         std::nullopt, std::nullopt, /*raise_error=*/true);
    const auto cache_key = trajectory_cache_key(request);
    if (request.cache_mode != CacheMode::kDisable && cache_.contains(cache_key)) {
      cache_.invalidate(cache_key);
      emit_event({KernelEventType::kCacheInvalidated,
                  exec_id,
                  clock_.now(),
                  {},
                  {},
                  std::nullopt,
                  {{"move_id", request.move_id}, {"reason", "validation_failed"}}});
      {
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        metrics_.cache_invalidations++;
      }
    }
    phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return phase_result;
  }

  const auto& validation_telemetry = val_result.value().telemetry;
  emit_event(
      {KernelEventType::kValidationPassed,
       exec_id,
       clock_.now(),
       {},
       {},
       std::nullopt,
       {{"collision_workers_requested", std::to_string(validation_telemetry.workers_requested)},
        {"collision_workers_effective", std::to_string(validation_telemetry.workers_effective)},
        {"collision_workers_used", std::to_string(validation_telemetry.workers_actually_used)},
        {"collision_parallel_fallback_reason", validation_telemetry.fallback_reason},
        {"collision_ordered_contact_summary_used",
         validation_telemetry.ordered_contact_summary_used ? "true" : "false"},
        {"collision_validation_wall_ns", std::to_string(validation_telemetry.total_wall_ns)},
        {"dynamically_discovered_start_contact_count",
         std::to_string(val_result.value().dynamically_discovered_start_contact_count)},
        {"collision_evidence", val_result.value().collision_checked_by_planning
                                   ? "planning"
                                   : "pre_dispatch_validation"}}});
  {
    std::lock_guard<std::mutex> lock(metrics_mutex_);
    metrics_.validations_passed++;
  }

  if (sm_.status().state == ExecutionState::kIdle) {
    // Retired while validating: retirement owns this execution.
    motion_state.record_terminal(std::nullopt);
    phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return phase_result;
  }

  phase_result.collision_world_revision = val_result.value().collision_world_revision;
  phase_result.validation_evidence = PreparedMotionValidationEvidenceDTO{
      config_.validation_revision, val_result.value().noncollision_result,
      val_result.value().collision_world_revision, val_result.value().collision_policy_revision,
      val_result.value().collision_decision};
  phase_result.collision_trajectory =
      std::make_shared<const TrajectoryDTO>(std::move(val_result.value().collision_trajectory));
  return phase_result;
}

void ExecutionKernel::store_validated_trajectory(const ExecuteRequestDTO& request,
                                                 const TrajectoryDTO& trajectory,
                                                 const std::uint32_t planning_attempt_index) {
  // Only the slot and the exact resolved intent select a stored trajectory;
  // every reuse is validated again against the latest scene.
  const auto key = trajectory_cache_key(request);
  if (request.cache_mode == CacheMode::kDisable || !key.valid()) return;
  cache_.store(key, trajectory, trajectory_cache_intent_identity(request),
               planning_attempt_index);
}

ExecutionKernel::ExecuteWorkerDispatchPhaseResult ExecutionKernel::execute_worker_dispatch_phase(
    const ExecuteRequestDTO& request, std::uint64_t exec_id, const TrajectoryDTO& trajectory,
    bool active_trajectory_from_cache,
    const RetainedSceneSnapshotLease& retained_scene,
    std::shared_ptr<const TrajectoryDTO> collision_trajectory,
    std::shared_ptr<const PreparedOperationParticipantDTO> prepared_participant,
    ActiveMotionExecution& motion_state, const std::uint32_t planning_attempt_index) {
  const auto& scene_snapshot_lease_inventory = retained_scene.inventory();
  ExecuteWorkerDispatchPhaseResult phase_result;

  // Dispatch runs on the latest scene. Freshness was judged at validation
  // time; scene changes since then are covered by the runtime monitor, whose
  // preparation below is the only dispatch precondition here.
  if (!active_trajectory_from_cache)
    store_validated_trajectory(request, trajectory, planning_attempt_index);

  // The apply-tool-context action (the robot's TCP and payload for this
  // motion, sent when they differ and settled) runs before the motion is sent
  // and before it counts as running: the participant stays Validating until
  // it succeeded. A refusal ends the motion before any goal is sent.
  if (auto applied = execution_backend_.ApplyToolContext(*prepared_participant); !applied.ok()) {
    if (send_refused_by_addressed_stop(exec_id, applied.error())) {
      end_send_refused_by_addressed_stop(request, exec_id, motion_state);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
    auto error = applied.error();
    settle_local_failure(request, exec_id, motion_state, std::move(error),
                         ParticipantEffectKnowledge::kNoEffect, "tool_context_not_applied",
                         std::nullopt, std::nullopt, /*raise_error=*/true);
    phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return phase_result;
  }

  auto prev_state3 = sm_.status().state;
  auto r3 = sm_.try_transition(ExecutionState::kExecuting);
  if (!r3.ok()) {
    settle_local_failure(request, exec_id, motion_state,
                         MakeError(kErrorInternalError),
                         ParticipantEffectKnowledge::kNoEffect, "executing_transition_rejected");
    phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return phase_result;
  }
  emit_event({KernelEventType::kStateTransition,
              exec_id,
              clock_.now(),
              prev_state3,
              ExecutionState::kExecuting,
              std::nullopt,
              {}});

  emit_event({KernelEventType::kExecuteStarted, exec_id, clock_.now(), {}, {}, std::nullopt, {}});
  auto snapshot = get_execution_snapshot();
  snapshot.timestamp_ns = clock_.now();
  snapshot.execution_id = exec_id;
  snapshot.move_id = request.move_id;
  snapshot.state = ExecutionState::kExecuting;
  publish_execution_snapshot(std::move(snapshot));

  phase_result.exec_start_ns = clock_.now();
  phase_result.exec_timeout_ns =
      (request.timeouts.execution_timeout_s > 0)
          ? static_cast<int64_t>(request.timeouts.execution_timeout_s * 1e9)
          : 0;
  auto monitoring = start_collision_monitoring(
      "execute_dispatch", &scene_snapshot_lease_inventory,
      runtime_collision_policy_resolver(retained_scene.cell_rules(), request.collision_rules,
                                        scene_snapshot_lease_inventory.discovered_start_contact_pairs));
  motion_state.runtime_collision_protection_generation = monitoring.generation;
  if (monitoring.prepare_error) {
    // Never dispatch without a prepared runtime monitor. This is a bug, not an
    // operating condition: a critical fault with no effect, recovered by Reset.
    stop_collision_monitoring(RuntimeCollisionMonitorRelease::kFailClosedTerminal,
                              monitoring.generation);
    auto prepare_error = MakeError(kErrorRuntimeCollisionMonitorPrepareFailed);
    SetCause(prepare_error, std::move(*monitoring.prepare_error));
    settle_local_failure(request, exec_id, motion_state, std::move(prepare_error),
                         ParticipantEffectKnowledge::kNoEffect, "execution_critical_fault",
                         std::nullopt, std::nullopt, /*raise_error=*/true);
    phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
    return phase_result;
  }
  phase_result.execution_handle =
      execution_backend_.Dispatch(*prepared_participant, request.binding.controller_goal_id);
  {
    if (const auto invalid = prepared_execution_handle_field_error(
            phase_result.execution_handle, *prepared_participant,
            request.binding.controller_goal_id)) {
      auto dispatch_error = MakeError(ErrorCode::kInvariantViolation, *invalid);
      stop_collision_monitoring(RuntimeCollisionMonitorRelease::kFailClosedTerminal,
                                motion_state.runtime_collision_protection_generation);
      settle_local_failure(request, exec_id, motion_state, dispatch_error,
                           ParticipantEffectKnowledge::kEffectUncertain,
                           "prepared_dispatch_membership_invalid", std::nullopt, std::nullopt,
                           /*raise_error=*/true);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
  }
  // A generation-less handle is also the backend's explicit rejected-dispatch
  // representation.  Inspect a terminal handle before arming lookahead so the
  // backend's exact rejection (stale state, admission drift, action rejection,
  // progress-authority failure, ...) remains the operation-visible cause.
  // Otherwise lookahead correctly rejects generation 0 but masks the earlier,
  // much more actionable error as `execution_progress_generation_unavailable`.
  if (phase_result.execution_handle.execution_generation == 0 &&
      phase_result.execution_handle.get_snapshot) {
    auto rejected_snapshot = phase_result.execution_handle.get_snapshot();
    const bool backend_rejected = rejected_snapshot.state == ExecutionState::kFailed ||
                                  rejected_snapshot.state == ExecutionState::kInterventionRequired;
    if (rejected_snapshot.state == ExecutionState::kFailed && rejected_snapshot.error.has_value() &&
        send_refused_by_addressed_stop(exec_id, *rejected_snapshot.error)) {
      stop_collision_monitoring(RuntimeCollisionMonitorRelease::kFailClosedTerminal,
                                motion_state.runtime_collision_protection_generation);
      end_send_refused_by_addressed_stop(request, exec_id, motion_state);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
    if (backend_rejected) {
      auto dispatch_error = rejected_snapshot.error.value_or(
          MakeError(kErrorExecutionRejected, ErrorReason::backend_dispatch_rejected_without_error));
      stop_collision_monitoring(RuntimeCollisionMonitorRelease::kFailClosedTerminal,
                                motion_state.runtime_collision_protection_generation);
      // A rejected dispatch has no effect unless the backend itself could not
      // establish settlement of what it may already have sent.
      settle_local_failure(request, exec_id, motion_state, dispatch_error,
                           rejected_snapshot.state == ExecutionState::kInterventionRequired
                               ? ParticipantEffectKnowledge::kEffectUncertain
                               : ParticipantEffectKnowledge::kNoEffect,
                           "backend_dispatch_rejected", std::move(rejected_snapshot),
                           std::nullopt, /*raise_error=*/true);
      phase_result.status = ExecuteWorkerPhaseStatus::kTerminal;
      return phase_result;
    }
  }
  arm_runtime_collision_lookahead(exec_id, phase_result.execution_handle.execution_generation,
                                  std::move(collision_trajectory), scene_snapshot_lease_inventory);
  return phase_result;
}

void ExecutionKernel::execute_worker_finalize_phase(const ExecuteRequestDTO& request,
                                                    std::uint64_t exec_id,
                                                    ExecutionHandle& execution_handle,
                                                    ActiveMotionExecution& motion_state) {
  stop_collision_monitoring(RuntimeCollisionMonitorRelease::kTerminalQuiesced,
                            motion_state.runtime_collision_protection_generation);

  const auto status = sm_.status();
  if (status.execution_id != exec_id || status.state == ExecutionState::kIdle ||
      status.fact.has_value()) {
    // Retired, or the addressed Stop settlement already recorded the fact.
    motion_state.record_terminal(status.fact.has_value() ? status.fact->error : std::nullopt);
    return;
  }
  MANYFORGE_FINALIZE_SETTLE_TEST_POINT();

  // The final snapshot and progress are published only with the settlement
  // that wins (OD-444); a Stop that settled first keeps its own.
  core::ExecutionSnapshot final_snapshot;
  if (execution_handle.get_snapshot) {
    final_snapshot = execution_handle.get_snapshot();
  } else {
    final_snapshot.state = ExecutionState::kCompleted;
    final_snapshot.progress = 1.0;
  }
  final_snapshot.execution_id = exec_id;
  final_snapshot.move_id = request.move_id;
  const double final_progress = final_snapshot.progress;

  if (addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == exec_id) {
    // The addressed owner's Stop ended this execution after its fence; the
    // owner holds the containment evidence and the outcome.
    motion_state.record_terminal(std::nullopt);
    (void)settle_execution(exec_id, request.move_id,
                           ParticipantExecutionFact{
                               ParticipantExecutionFactKind::kPreemptedByAddressedStop,
                               ParticipantEffectKnowledge::kEffectSettled, std::nullopt},
                           "addressed_stop_fenced_execution_ended", std::move(final_snapshot),
                           final_progress);
    return;
  }

  if (final_snapshot.state == ExecutionState::kFailed ||
      final_snapshot.state == ExecutionState::kInterventionRequired ||
      final_snapshot.state == ExecutionState::kStopped) {
    const bool uncertain = final_snapshot.state == ExecutionState::kInterventionRequired;
    auto error = final_snapshot.error.value_or(
        uncertain ? MakeError(kErrorStopFailed, ErrorReason::missing_error_on_intervention)
        : final_snapshot.state == ExecutionState::kStopped
            ? MakeError(kErrorExecutionAborted, ErrorReason::backend_stopped_without_addressed_stop)
            : MakeError(kErrorInternalError, ErrorReason::missing_error_on_failed));
    settle_local_failure(request, exec_id, motion_state, std::move(error),
                         uncertain ? ParticipantEffectKnowledge::kEffectUncertain
                                   : ParticipantEffectKnowledge::kEffectSettled,
                         "execution_backend_failed", std::move(final_snapshot), final_progress,
                         /*raise_error=*/true);
    return;
  }

  // Trajectory reached its computed end and the backend reported natural
  // completion: the participant's completion fact, with the final snapshot as
  // evidence. Its events are deferred until the publication guard is released
  // so an observer reacting to the fact cannot acknowledge ahead of it.
  EventDeferralScope completion_events(*this);
  {
    {
      std::lock_guard<std::mutex> lock(completion_publication_status_mutex_);
      completion_publication_previous_status_ = sm_.status();
      completion_publication_previous_status_.progress = final_progress;
    }
    CompletionPublicationGuard completion_publication{completion_publication_execution_id_,
                                                      exec_id};
    motion_state.record_terminal(std::nullopt);
    // The fact is masked from observers by the publication guard until its
    // evidence is published; kExecuteCompleted is dispatched inside the guard
    // and the deferred kParticipantSettled only after it.
    if (settle_execution(exec_id, request.move_id,
                         ParticipantExecutionFact{
                             ParticipantExecutionFactKind::kComputedCompletion,
                             ParticipantEffectKnowledge::kEffectSettled, std::nullopt},
                         "computed_completion", std::move(final_snapshot))) {
      emit_event_immediate(
          {KernelEventType::kExecuteCompleted, exec_id, clock_.now(), {}, {}, std::nullopt, {}});
    }
  }
  completion_events.flush();
}

Result<std::shared_ptr<const PreparedOperationParticipantDTO>>
ExecutionKernel::assemble_prepared_motion_participant(
    const ResolvedPreparedMotionExecutionRequestDTO& authority,
    const ExecuteRequestDTO& request, const TrajectoryDTO& trajectory,
    const PlanRequestDTO& plan_request, const PlanResultDTO& planning_result,
    const PreparedMotionValidationEvidenceDTO& validation_evidence,
    std::optional<double> blend_cut_s, std::optional<double> prefix_tcp_limit,
    std::optional<double> blend_rejoin_s) {
  const auto reject = [](const ErrorReason reason) {
    return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(
        MakeError(kErrorExecutionRejected, reason));
  };
  const auto& binding = authority.binding.value();
  if (!binding.control_path) {
    return reject(ErrorReason::prepared_motion_control_path_missing);
  }
  const auto& path = *binding.control_path;

  PlanRequestDTO canonical_plan_request = plan_request;
  canonical_plan_request.retained_collision_world.reset();
  canonical_plan_request.retained_collision_policy.reset();
  canonical_plan_request.retained_clearance_margins.reset();

  std::vector<PreparedMotionInterruptScopeDTO> prepared_scopes;
  prepared_scopes.reserve(request.motion_interrupt_scopes.size());
  if (authority.interrupt_scope_actions.size() != request.motion_interrupt_scopes.size())
    return reject(ErrorReason::prepared_motion_interrupt_action_missing);
  for (const auto& scope : request.motion_interrupt_scopes) {
    const auto action = std::find_if(
        authority.interrupt_scope_actions.begin(), authority.interrupt_scope_actions.end(),
        [&](const auto& value) { return value.scope_id.value() == scope.scope_id; });
    if (action == authority.interrupt_scope_actions.end() ||
        std::count_if(
            authority.interrupt_scope_actions.begin(), authority.interrupt_scope_actions.end(),
            [&](const auto& value) { return value.scope_id.value() == scope.scope_id; }) != 1)
      return reject(ErrorReason::prepared_motion_interrupt_action_missing);
    const bool desired =
        action->preemption_action == InterruptPreemptionAction::kCompleteMoveOnSignal;
    const bool fault = action->preemption_action == InterruptPreemptionAction::kPreemptTrajectory;
    if ((!desired && !fault) || (desired != scope.stop_profile.has_value()) ||
        (fault && action->success_through_stage_id))
      return reject(ErrorReason::prepared_motion_interrupt_stop_profile_invalid);
    auto stop_plan = [&]() -> Result<VerifiedParticipantStopPlan> {
      if (fault) return Result<VerifiedParticipantStopPlan>::Ok(authority.ordinary_stop_plan);
      PreparedParticipantStopPlanContextDTO stop_context{
          request.binding.operation_id,
          authority.operation_revision,
          request.binding.participant_id,
          request.binding.program_revision,
          request.binding.program_binding_id,
          request.binding.program_run_id,
          scope.stop_profile,
          ParticipantStopProfilePurposeDTO::kMotionInterruptScope,
          scope.scope_id,
          scope.node_category};
      return MakePreparedParticipantStopPlan(
          authority.stop_readiness.value().resolved_stop_base_plan, std::move(stop_context),
          binding.resources, authority.retained_default_stop_limits);
    }();
    if (!stop_plan.ok())
      return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(stop_plan.error());
    const auto entry =
        ResolvePreparedIoRuleStopEntry(*stop_plan.value(), action->stop_entry_stage_id);
    if (!entry.ok())
      return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(entry.error());
    const auto success_through = ResolvePreparedIoRuleSuccessThrough(
        *stop_plan.value(), entry.value(), action->success_through_stage_id);
    if (!success_through.ok())
      return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(
          success_through.error());
    prepared_scopes.push_back(PreparedMotionInterruptScopeDTO{
        MotionInterruptScopeId(scope.scope_id), InterruptPolicyId(scope.policy_id),
        scope.activation_mode, scope.arm_timeout_ns, scope.required, scope.stop_profile,
        scope.node_category, scope.metadata, std::move(stop_plan.value()),
        action->preemption_action, entry.value(), success_through.value()});
  }
  std::sort(prepared_scopes.begin(), prepared_scopes.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.scope_id < rhs.scope_id; });

  // The rules the motion was validated under are the rules the owner admitted.
  if (authority.execution_request.collision_rules != request.collision_rules) {
    return reject(ErrorReason::prepared_motion_collision_rules_mismatch);
  }

  PreparedMotionExecutionDTO payload{
      MoveId(request.move_id),
      std::move(canonical_plan_request),
      trajectory,
      plan_request.start_state,
      PreparedMotionPlanningEvidenceDTO{planning_result, plan_request.planning_attempt_index,
                                        plan_request.planner_capability_binding},
      validation_evidence,
      request.collision_rules,
      authority.requested_tcp_linear_speed_mps,
      authority.deployment_maximum_tcp_linear_speed_mps,
      std::move(prepared_scopes),
      request.timeouts.execution_timeout_s};
  payload.blend_cut_s = blend_cut_s;
  payload.blend_prefix_tcp_limit_mps = prefix_tcp_limit;
  payload.blend_rejoin_s = blend_rejoin_s;

  std::vector<ResourceId> resources;
  resources.reserve(binding.resources.size());
  for (const auto& resource : binding.resources) {
    resources.push_back(resource.resource_id);
  }
  std::sort(resources.begin(), resources.end());

  std::optional<PreparedCapabilityProviderRuntimeOccurrenceDTO> capability_provider;
  if (binding.capability_provider_path) {
    const auto& provider = *binding.capability_provider_path;
    capability_provider = PreparedCapabilityProviderRuntimeOccurrenceDTO{
        provider.capability_provider_binding_id, provider.capability_provider_binding_revision,
        PreparedProviderRuntimeOccurrenceDTO{
            provider.provider_instance_id, provider.provider_manifest_id,
            provider.provider_manifest_revision, provider.provider_runtime_unit_id,
            provider.provider_runtime_epoch}};
  }

  PreparedOperationParticipantDTO candidate{
      ContentDigest("pending"),
      request.binding.operation_id,
      authority.operation_revision,
      request.binding.participant_id,
      binding.program_revision,
      binding.program_binding_id,
      request.binding.program_run_id,
      binding.retained_bundle_id,
      binding.graph_revision,
      binding.controllable_component_id,
      authority.stop_readiness.value().component_lifecycle_generation,
      binding.component_type_id,
      binding.component_type_revision,
      binding.command_target_id,
      binding.capability_id,
      binding.capability_definition_revision,
      binding.model_bindings,
      binding.frame_bindings,
      path.control_domain_id,
      path.control_domain_revision,
      path.control_binding_id,
      path.control_binding_revision,
      path.control_interface_contract_id,
      path.control_interface_revision,
      path.controller_topology_id,
      path.topology_revision,
      path.control_route_id,
      path.activation_set_id,
      PreparedProviderRuntimeOccurrenceDTO{
          path.provider_instance_id, path.provider_manifest_id, path.provider_manifest_revision,
          path.provider_runtime_unit_id, path.provider_runtime_epoch},
      std::move(capability_provider),
      std::move(resources),
      PreparedParticipantFocusedPortDTO{path.provider_runtime_unit_id},
      {},
      {},
      path.active_control_configuration_id,
      path.active_control_configuration_generation,
      binding.runtime_unit_epochs,
      path.stop_evidence_policy_id,
      path.stop_evidence_policy_revision,
      authority.ordinary_stop_plan,
      std::move(payload),
      authority.fault_stop_plan};

  // The product carries the owner-issued sealed plans themselves (OD-497 (31)).
  auto made = MakePreparedOperationParticipant(std::move(candidate), authority.binding,
                                               authority.stop_readiness);
  if (!made.ok()) {
    return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(made.error());
  }

  std::shared_ptr<const PreparedOperationParticipantDTO> participant;
  try {
    participant = std::make_shared<const PreparedOperationParticipantDTO>(std::move(made.value()));
  } catch (...) {
    return reject(ErrorReason::prepared_motion_product_allocation_failed);
  }

  return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Ok(std::move(participant));
}

Result<std::shared_ptr<const PreparedOperationParticipantDTO>>
ExecutionKernel::make_and_prepare_motion_participant(
    const ExecuteRequestDTO& request, const TrajectoryDTO& trajectory,
    const ExecuteWorkerPlanPhaseResult& plan_phase,
    const ExecuteWorkerValidationPhaseResult& validation_phase,
    const std::shared_ptr<PreparedMotionSession>& prepared_session) {
  const auto reject = [](const ErrorReason reason) {
    return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(
        MakeError(kErrorExecutionRejected, reason));
  };
  if (!prepared_session || !plan_phase.plan_request || !plan_phase.planning_result ||
      !validation_phase.validation_evidence) {
    return reject(ErrorReason::prepared_motion_evidence_incomplete);
  }
  const bool trace_preparation = prepared_session->authority.replacement &&
                                 !prepared_session->authority.replacement->blend_token &&
                                 !prepared_session->authority.replacement->spring_return;
  const auto assembly_started = trace_preparation ? clock_.now() : 0;
  auto assembled = assemble_prepared_motion_participant(
      prepared_session->authority, request, trajectory, *plan_phase.plan_request,
      *plan_phase.planning_result, *validation_phase.validation_evidence,
      prepared_session->blend_cut_s, prepared_session->blend_prefix_tcp_limit_mps,
      prepared_session->blend_rejoin_s);
  const auto assembly_finished = trace_preparation ? clock_.now() : 0;
  if (!assembled.ok()) return assembled;
  auto participant = std::move(assembled.value());
  const bool cold_reuse = prepared_session->authority.replacement &&
                         prepared_session->authority.replacement->spring_return;
  if (cold_reuse && (!prepared_session->participant ||
      prepared_session->participant->prepared_contract_digest != participant->prepared_contract_digest))
    return reject(ErrorReason::spring_return_sealed_product_changed);

  const auto& effects = prepared_session->authority.motion_effects;
  std::optional<ExecutionTriggerSchedule> triggers;
  if (effects && effects->HasTriggers()) {
    auto path = measure_trigger_path(request, trajectory, plan_phase.plan_request->moving_replacement,
                                     *prepared_session);
    if (!path.ok())
      return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(path.error());
    triggers = effects->ResolveTriggers(std::move(path.value()));
  }

  const auto backend_started = trace_preparation ? clock_.now() : 0;
  Result<PrepareParticipantResultDTO> backend_result = [&]() {
    try {
      return Result<PrepareParticipantResultDTO>::Ok(
          prepared_session->authority.replacement && !cold_reuse
              ? execution_backend_.PrepareReplacement(
                    *participant, prepared_session->execution_id,
                    prepared_session->authority.replacement->source)
              : execution_backend_.Prepare(*participant, prepared_session->execution_id));
    } catch (const std::exception& error) {
      return MakePrepareParticipantResult(
          *participant, PrepareParticipantResultStateDTO::kRejected,
          caught_exception_error(kErrorExecutionRejected, ErrorReason::backend_prepare_exception,
                                 error));
    } catch (...) {
      return MakePrepareParticipantResult(
          *participant, PrepareParticipantResultStateDTO::kRejected,
          caught_non_std_exception_error(kErrorExecutionRejected,
                                         ErrorReason::backend_prepare_exception));
    }
  }();
  const auto backend_finished = trace_preparation ? clock_.now() : 0;
  if (trace_preparation)
    (void)std::fprintf(stderr,
        "manyforge_moving_core_phase source_goal=%llu/%u/%u phase=participant_prepare "
        "execution_id=%llu started_ns=%lld finished_ns=%lld assembly_wall_ns=%lld backend_wall_ns=%lld\n",
        static_cast<unsigned long long>(
            prepared_session->authority.replacement->source.goal.operation_id.value()),
        prepared_session->authority.replacement->source.goal.ordinal,
        prepared_session->authority.replacement->source.goal.generation,
        static_cast<unsigned long long>(prepared_session->execution_id),
        static_cast<long long>(assembly_started), static_cast<long long>(backend_finished),
        static_cast<long long>(assembly_finished - assembly_started),
        static_cast<long long>(backend_finished - backend_started));
  if (!backend_result.ok()) {
    return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(
        backend_result.error());
  }
  {
    std::lock_guard lock(prepared_session->mutex);
    prepared_session->backend_prepare_result = backend_result.value();
  }
  if (const auto invalid =
          prepare_participant_result_field_error(backend_result.value(), *participant)) {
    return reject(ErrorReason::backend_prepare_result_invalid);
  }
  if (backend_result.value().state != PrepareParticipantResultStateDTO::kPrepared) {
    return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Err(
        backend_result.value().error.value_or(MakeError(kErrorExecutionRejected, ErrorReason::backend_prepare_rejected)));
  }
  if (triggers) execution_backend_.SetMotionTriggers(prepared_session->execution_id, effects, *triggers);
  return Result<std::shared_ptr<const PreparedOperationParticipantDTO>>::Ok(std::move(participant));
}

void ExecutionKernel::async_execute_worker(
    std::stop_token st, ExecuteRequestDTO initial_request, uint64_t initial_exec_id,
    std::optional<TrajectoryDTO> cached_trajectory, const std::uint32_t cached_planning_attempt_index,
    RetainedSceneSnapshotLease initial_retained_scene,
    std::shared_ptr<PreparedMotionSession> initial_prepared_session) {
  // The existing physical worker owns one current context. Candidate planning
  // never replaces this context until the worker reaches a handover safe point.
  ActiveMotionExecution motion_state(std::move(initial_request));
  motion_state.execution_id = initial_exec_id;
  motion_state.retained_scene = std::move(initial_retained_scene);
  motion_state.prepared_session = std::move(initial_prepared_session);
  auto& request = motion_state.request;
  auto& exec_id = motion_state.execution_id;
  auto& retained_scene = motion_state.retained_scene;
  auto& prepared_session = motion_state.prepared_session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    active_motion_execution_ = &motion_state;
  }
  struct WorkerCompletionGuard {
    ExecutionKernel* self;
    ActiveMotionExecution& motion_state;
    RetainedSceneSnapshotLease& retained_scene;
    std::shared_ptr<PreparedMotionSession>& prepared_session;
    ~WorkerCompletionGuard() {
      // Defensive: an unexpected return path missed the explicit terminal
      // record. Fail with a diagnostic reason rather than dropping the cause.
      motion_state.record_terminal(MakeError(kErrorInternalError, ErrorReason::worker_exit_without_outcome));
      if (prepared_session) {
        bool notify = false;
        {
          std::lock_guard lock(prepared_session->mutex);
          if (prepared_session->state == ResolvedPreparedMotionExecutionStateDTO::kPreparing ||
              prepared_session->state == ResolvedPreparedMotionExecutionStateDTO::kPrepared ||
              prepared_session->state ==
                  ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested) {
            if (prepared_session->cancel_requested) {
              prepared_session->state =
                  ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
            } else {
              // Reuse the exact recorded failure when events preceded the
              // owner's Prepare handoff.
              prepared_session->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
              prepared_session->error =
                  motion_state.terminal_error.has_value()
                      ? motion_state.terminal_error
                      : std::optional<ErrorDTO>{MakeError(kErrorInternalError, ErrorReason::prepared_motion_worker_exited_before_dispatch)};
            }
            notify = true;
          }
        }
        if (notify) {
          prepared_session->changed.notify_all();
          // The worker services a replacement's progress at once (OD-524 (1)).
          self->execution_backend_.WakeWaiters();
          // OD-506 (84) F2: the preparation ended here; the owner's lane reads it.
          NotifyComponentChange();
        }
      }
      // Backend natural completion leaves an explicit terminal cursor valid
      // until the kernel has disarmed lookahead and completed terminal
      // processing. Retire the exact generation at this final worker-owned
      // handoff; stop/reset/failure paths make this idempotent.
      if (motion_state.execution_progress_generation != 0) {
        self->execution_backend_.retire_execution_progress_generation(
            motion_state.execution_progress_generation);
      }
      {
        std::lock_guard lock(self->prepared_motion_session_mutex_);
        if (self->active_motion_execution_ == &motion_state)
          self->active_motion_execution_ = nullptr;
      }
      // Completion is the quiescence boundary observed by reset, tests, and
      // callers. Release every worker-owned scene authority handle before
      // publishing it; otherwise a waiter can race retained-lease cleanup.
      retained_scene = RetainedSceneSnapshotLease{};
      self->finish_execute_worker();
    }
  };
  WorkerCompletionGuard completion_guard{this, motion_state, retained_scene, prepared_session};
  // Armed when this worker commits the dispatch gate; reports the outcome of
  // its send exactly once: "dispatched" right after the session is marked,
  // otherwise "not dispatched" on every other exit (a refused or failed
  // send, a return, an exception after the catch below recorded its fact).
  // Destroyed before `completion_guard`.
  struct DispatchOutcomeReport {
    ExecutionKernel* self;
    std::uint64_t exec_id{};
    std::shared_ptr<PreparedMotionSession> session;
    void report(const bool dispatched) noexcept {
      if (const auto reported = std::exchange(session, nullptr))
        self->report_dispatch_outcome(*reported, exec_id, dispatched);
    }
    ~DispatchOutcomeReport() { report(false); }
  } dispatch_outcome_report{this, 0U, nullptr};
  try {
    const auto projection_binding = retained_scene.binding();
    if (!projection_binding.valid()) {
      throw TypedError(MakeError(kErrorInvariantViolation,
                                 ErrorReason::retained_projection_binding_invalid));
    }
    auto plan_phase = execute_worker_plan_phase(
        st, request, retained_scene.inventory(), exec_id, std::move(cached_trajectory),
        cached_planning_attempt_index, motion_state, prepared_session);
    if (plan_phase.status == ExecuteWorkerPhaseStatus::kTerminal) {
      return;
    }
    TrajectoryDTO trajectory = std::move(plan_phase.trajectory);
    bool active_trajectory_from_cache = plan_phase.active_trajectory_from_cache;

    auto validation_phase = execute_worker_validate_replan_phase(
        st, request, exec_id, trajectory, plan_phase.plan_request, plan_phase.planning_result,
        active_trajectory_from_cache, retained_scene.mutable_inventory(), motion_state,
        prepared_session);
    if (validation_phase.status == ExecuteWorkerPhaseStatus::kTerminal) {
      return;
    }
    // Owner policy, resolved only after all planning/validation retiming. The
    // prepared product and the dispatch watchdog must carry the same budget.
    resolve_motion_execution_timeout(request, trajectory);
    std::shared_ptr<const PreparedOperationParticipantDTO> prepared_participant;
    auto prepared = make_and_prepare_motion_participant(request, trajectory, plan_phase,
                                                        validation_phase, prepared_session);
    bool cancelled = false;
    if (prepared.ok()) {
      std::lock_guard lock(prepared_session->mutex);
      cancelled = prepared_session->cancel_requested;
      if (!cancelled) {
        prepared_session->participant = prepared.value();
        prepared_session->state = ResolvedPreparedMotionExecutionStateDTO::kPrepared;
        prepared_participant = std::move(prepared.value());
      }
    } else {
      std::lock_guard lock(prepared_session->mutex);
      cancelled = prepared_session->cancel_requested;
      if (!cancelled) {
        prepared_session->error = prepared.error();
        prepared_session->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
      }
    }
    prepared_session->changed.notify_all();
    // The worker services a replacement's progress at once (OD-524 (1)).
    execution_backend_.WakeWaiters();
    // OD-506 (84) F2: the preparation ended (prepared, failed or cancelled);
    // the owner's reconcile lane reads it at once instead of on a later pass.
    // Lock-free, after the session lock.
    NotifyComponentChange();

    if (!prepared.ok() || cancelled) {
      if (cancelled) {
        (void)finalize_prepared_motion_cancellation_if_requested(
            prepared_session, request, exec_id, motion_state,
            "prepared_motion_cancelled_pre_dispatch");
      } else {
        const auto error = prepared.error();
        settle_local_failure(request, exec_id, motion_state, error,
                             ParticipantEffectKnowledge::kNoEffect,
                             "prepared_motion_prepare_failed", std::nullopt, std::nullopt,
                             /*raise_error=*/true);
      }
      return;
    }

    emit_event(
        {KernelEventType::kParticipantPrepared,
         exec_id,
         clock_.now(),
         {},
         {},
         std::nullopt,
         {{"prepared_contract_digest", prepared_participant->prepared_contract_digest.value()}}});

    {
      std::unique_lock lock(prepared_session->mutex);
      // Wakes on dispatch or cancel (both notify `changed`) or on the
      // worker's stop request; no periodic poll (E6).
      prepared_session->changed.wait(lock, st, [&] {
        return prepared_session->dispatch_requested || prepared_session->cancel_requested;
      });
      cancelled = prepared_session->cancel_requested || st.stop_requested();
      if (!cancelled) {
        auto expected = PreparedMotionDispatchGate::kOpen;
        if (!prepared_session->dispatch_gate.compare_exchange_strong(
                expected, PreparedMotionDispatchGate::kCommitted, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
          cancelled = expected == PreparedMotionDispatchGate::kFencedBeforeDispatch;
        }
      }
      if (cancelled) {
        prepared_session->cancel_requested = true;
        prepared_session->state = ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
      }
    }
    if (cancelled) {
      (void)finalize_prepared_motion_cancellation_if_requested(
          prepared_session, request, exec_id, motion_state,
          "prepared_motion_cancelled_before_dispatch");
      return;
    }
    // The gate is committed: from here every exit reports the send outcome.
    dispatch_outcome_report.exec_id = exec_id;
    dispatch_outcome_report.session = prepared_session;

    auto dispatch_phase = execute_worker_dispatch_phase(
        request, exec_id, trajectory, active_trajectory_from_cache, retained_scene,
        std::move(validation_phase.collision_trajectory), prepared_participant, motion_state,
        plan_phase.plan_request ? plan_phase.plan_request->planning_attempt_index : 0U);
    if (dispatch_phase.status == ExecuteWorkerPhaseStatus::kTerminal) {
      // Not sent; its fact is recorded (the Stop's no-effect one when the
      // addressed Stop came first).
      dispatch_outcome_report.report(false);
      return;
    }
    {
      std::lock_guard lock(prepared_session->mutex);
      prepared_session->backend_execution_generation =
          dispatch_phase.execution_handle.execution_generation;
      prepared_session->last_dispatched_participant = prepared_session->participant;
      prepared_session->state = ResolvedPreparedMotionExecutionStateDTO::kDispatched;
    }
    dispatch_outcome_report.report(true);
    motion_state.execution_handle = std::move(dispatch_phase.execution_handle);
    auto& execution_handle = motion_state.execution_handle;
    motion_state.execution_progress_generation = execution_handle.execution_generation;
    motion_state.exec_start_ns = dispatch_phase.exec_start_ns;
    motion_state.exec_timeout_ns = dispatch_phase.exec_timeout_ns;
    motion_state.latest_backend_snapshot = std::move(dispatch_phase.latest_backend_snapshot);
    auto& exec_start_ns = motion_state.exec_start_ns;
    auto& exec_timeout_ns = motion_state.exec_timeout_ns;
    auto& latest_backend_snapshot = motion_state.latest_backend_snapshot;

    motion_state.last_runtime_scale_sample_ns = exec_start_ns;
    auto& last_runtime_scale_sample_ns = motion_state.last_runtime_scale_sample_ns;
    auto& runtime_scaled_execution_ns = motion_state.runtime_scaled_execution_ns;
    // Optional user-set zero-speed hold timeout. Unset keeps
    // `main`: a hold at zero speed never ends the motion.
    motion_state.zero_speed_hold_timeout_ns =
        request.timeouts.zero_speed_hold_timeout_s.has_value()
            ? static_cast<int64_t>(*request.timeouts.zero_speed_hold_timeout_s * 1e9)
            : 0;
    auto& zero_speed_hold_timeout_ns = motion_state.zero_speed_hold_timeout_ns;
    // Start of the current continuous zero-speed hold, when holding.
    auto& zero_speed_holding = motion_state.zero_speed_holding;
    auto& zero_speed_hold_started_ns = motion_state.zero_speed_hold_started_ns;
    auto& zero_speed_hold_stop_requested = motion_state.zero_speed_hold_stop_requested;
    // OD-524 (1): the loop runs on events, no period. The handle's wait ends
    // at the controller's next report, the execution's end, the backend's
    // wake (a retirement's stop below, a replacement's progress) or the next
    // moment one of this loop's own limits falls due.
    std::stop_callback wake_on_stop(st, [this]() noexcept { execution_backend_.WakeWaiters(); });
    double last_scale = 1.0;
    // Set while the addressed owner's Stop owns the execution: no local limit
    // applies, only its end is awaited.
    bool observing_only = false;
    while (true) {
      // Read before the checks below and carried into the handle's wait: a
      // stop or wake after this read ends that wait (OD-524 (1)).
      const auto seen = execution_backend_.ReadWakeGeneration();
      if (st.stop_requested()) {
        // Retirement after certified containment (or Kernel teardown).
        stop_collision_monitoring(RuntimeCollisionMonitorRelease::kWorkerRetirement,
                                  motion_state.runtime_collision_protection_generation);
        if (certified_containment_retirement_.load(std::memory_order_acquire)) {
          // The addressed owner already proved containment. Let the
          // contained handle quiesce, bounded, so membership retirement
          // finds the mechanism idle; never issue another command.
          (void)drain_execution_handle_bounded(execution_handle);
        } else {
          // Kernel teardown with motion still dispatched.
          (void)execution_backend_.stop();
        }
        motion_state.record_terminal(std::nullopt);
        return;
      }
      if (service_motion_replacement(st, motion_state)) continue;
      bool completed = true;
      if (execution_handle.wait_for_completion) {
        // The earliest due limit: the scaled execution budget at the last
        // applied factor, the zero-speed hold and the OD-217 deadman.
        auto due = std::numeric_limits<std::int64_t>::max();
        if (!observing_only) {
          if (exec_timeout_ns > 0 && last_scale > 0.0) {
            const double remaining =
                std::max(0.0, static_cast<double>(exec_timeout_ns) - runtime_scaled_execution_ns);
            const double offset = std::ceil(remaining / last_scale);
            if (offset < static_cast<double>(due - last_runtime_scale_sample_ns))
              due = last_runtime_scale_sample_ns + static_cast<std::int64_t>(offset);
          }
          if (zero_speed_hold_timeout_ns > 0 && zero_speed_holding &&
              !zero_speed_hold_stop_requested)
            due = std::min(due, zero_speed_hold_started_ns + zero_speed_hold_timeout_ns);
          if (!motion_state.runtime_checks_stopped_stop_requested)
            due = std::min(due, runtime_collision_monitor_.verified_sample_time_ns() +
                                    2 * config_.collision_monitor_period_ns + 1);
        }
        try {
          completed = execution_handle.wait_for_completion(
              ExecutionWait{due == std::numeric_limits<std::int64_t>::max()
                                ? kWaitWithoutLimit
                                : std::max<std::int64_t>(0, due - clock_.now()),
                            seen, st});
        } catch (...) {
          // A controller fault ends the wait. Apply an acceptance that
          // already won before the ordinary fault path stops the lane.
          if (motion_state.pending_blend_response &&
              motion_state.pending_blend_response->FenceBlendAcceptance() ==
                  ExecutionDispatchToken::BlendDecision::kAccepted)
            (void)service_motion_replacement(st, motion_state);
          throw;
        }
      }

      // OD-662: a hand-over awaiting this execution's first progress report.
      report_awaited_replacement_source(exec_id, completed);
      // The response may have arrived in A's wait. Observe it before
      // publishing A's snapshot or applying any of A's local limits.
      if (completed && motion_state.pending_blend_response)
        (void)motion_state.pending_blend_response->FenceBlendAcceptance();
      if (motion_state.pending_blend_response &&
          motion_state.pending_blend_response->blend_decision() !=
              ExecutionDispatchToken::BlendDecision::kPending &&
          service_motion_replacement(st, motion_state))
        continue;
      if (motion_state.pending_blend_response &&
          motion_state.pending_blend_response->blend_decision() ==
              ExecutionDispatchToken::BlendDecision::kStopped)
        motion_state.pending_blend_response.reset();
      if (execution_handle.get_snapshot) {
        latest_backend_snapshot = execution_handle.get_snapshot();
        latest_backend_snapshot.execution_id = exec_id;
        latest_backend_snapshot.move_id = request.move_id;
        // A working snapshot never replaces an ended execution's final one
        // (refused once the fact is recorded, OD-444).
        publish_execution_snapshot(latest_backend_snapshot, latest_backend_snapshot.progress);
      }

      const auto now_ns = clock_.now();
      if (!completed) {
        // As `main`: the timeout clock is elapsed time x scale, so
        // a zero-scale hold never trips it. The applied factor is used when
        // the mechanism reports a valid one; otherwise the accepted slider
        // value (`main`'s own quantity, 1.0 when none was set). Timing
        // feedback is never itself a failure.
        const int64_t dt_ns = std::max<int64_t>(0, now_ns - last_runtime_scale_sample_ns);
        double scale = 1.0;
        {
          std::lock_guard scale_lock(resolved_runtime_scale_mutex_);
          if (accepted_resolved_runtime_scale_command_.has_value()) {
            scale = accepted_resolved_runtime_scale_command_->requested_scale;
          }
        }
        try {
          const auto mechanism = execution_backend_.runtime_velocity_scale_status();
          if (mechanism.supported && !mechanism.error && std::isfinite(mechanism.applied_scale) &&
              mechanism.applied_scale >= 0.0 && mechanism.applied_scale <= 1.0) {
            scale = mechanism.applied_scale;
          }
        } catch (...) {
          // Keep the accepted slider value.
        }
        scale = std::isfinite(scale) ? std::clamp(scale, 0.0, 1.0) : 1.0;
        last_scale = scale;
        runtime_scaled_execution_ns += static_cast<double>(dt_ns) * scale;
        if (scale > 0.0) {
          zero_speed_holding = false;
        } else if (!zero_speed_holding) {
          zero_speed_holding = true;
          zero_speed_hold_started_ns = last_runtime_scale_sample_ns;
        }
      } else {
        zero_speed_holding = false;
      }
      last_runtime_scale_sample_ns = now_ns;

      const auto loop_status = sm_.status();
      if (loop_status.state == ExecutionState::kIdle || loop_status.execution_id != exec_id) {
        // Retired underneath this worker.
        motion_state.record_terminal(std::nullopt);
        return;
      }
      if (loop_status.fact.has_value() ||
          addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == exec_id) {
        // The addressed owner's Stop owns this execution: neither a timing
        // fault nor the local timeout may issue a competing command. Keep
        // observing until the contained handle ends.
        observing_only = true;
        if (completed) {
          break;
        }
        continue;
      }

      if (!completed && zero_speed_hold_timeout_ns > 0 && !zero_speed_hold_stop_requested &&
          zero_speed_holding && now_ns - zero_speed_hold_started_ns >= zero_speed_hold_timeout_ns) {
        // The slider held the motion at zero for the user-set time: the
        // addressed owner ends it Stopped (no error), resumable like an
        // operator Stop, through its own Stop. This worker keeps observing
        // until that Stop fences and ends the execution.
        zero_speed_hold_stop_requested = true;
        emit_event({KernelEventType::kStopRequested,
                    exec_id,
                    clock_.now(),
                    {},
                    {},
                    std::nullopt,
                    {{"reason", "zero_speed_hold_timeout"},
                     {"zero_speed_hold_timeout_s",
                      std::to_string(static_cast<double>(zero_speed_hold_timeout_ns) / 1e9)},
                     {"held_s",
                      std::to_string(static_cast<double>(now_ns - zero_speed_hold_started_ns) /
                                     1e9)}}});
      }

      // OD-217 deadman: the newest robot sample a collision check verified
      // clear (or this monitoring run's start) is older than two check
      // periods. The robot is stopped, once, by the runtime monitor's fault
      // Stop, as for a collision or lost position feedback. One atomic load
      // per loop; the rest runs only when it fires.
      if (!completed && !motion_state.runtime_checks_stopped_stop_requested) {
        const auto verified_age_ns =
            now_ns - runtime_collision_monitor_.verified_sample_time_ns();
        const auto stale_after_ns = 2 * config_.collision_monitor_period_ns;
        if (verified_age_ns > stale_after_ns) {
          motion_state.runtime_checks_stopped_stop_requested = true;
          // The true cause: a clear check finished within two periods, so
          // the checks run and the position feedback is old (the existing
          // feedback-lost Stop); otherwise the checks did not run.
          const auto check_finished_age_ns =
              now_ns - runtime_collision_monitor_.check_finished_time_ns();
          const bool checks_ran = check_finished_age_ns <= stale_after_ns;
          auto fault = MakeError(kErrorExecutionAborted,
                                 checks_ran ? ErrorReason::stale_observed_robot_state
                                            : ErrorReason::runtime_monitor_checks_stopped);
          auto& monitor = *(arm_of<ExecutionAbortedDetails>(fault).runtime_monitor =
                                std::make_unique<RuntimeMonitorFacts>());
          monitor.verified_sample_age_ns = verified_age_ns;
          monitor.check_finished_age_ns = check_finished_age_ns;
          monitor.stale_after_ns = stale_after_ns;
          revoke_runtime_collision_lookahead_clear_permits();
          emit_runtime_monitor_fault(std::move(fault));
        }
      }

      if (!completed && exec_timeout_ns > 0 &&
          runtime_scaled_execution_ns >= static_cast<double>(exec_timeout_ns)) {
        // A's timeout and B's acceptance race at the same decision as Stop.
        // If B won, do not stop it against the expired budget of A.
        if (motion_state.pending_blend_response &&
            motion_state.pending_blend_response->FenceBlendAcceptance() ==
                ExecutionDispatchToken::BlendDecision::kAccepted &&
            service_motion_replacement(st, motion_state))
          continue;
        link::ErrorDetailsExecutionTimingT timeout_details;
        timeout_details.execution_budget_s = static_cast<double>(exec_timeout_ns) / 1e9;
        timeout_details.scaled_elapsed_s = runtime_scaled_execution_ns / 1e9;
        const auto execution_error =
            MakeError(kErrorExecutionTimeout, std::move(timeout_details));
        stop_collision_monitoring(RuntimeCollisionMonitorRelease::kFailClosedTerminal,
                                  motion_state.runtime_collision_protection_generation);
        // OD-470 (az), E12 (trust the controller): the execution ends when
        // the controller reports the end of the stopped goal, as every other
        // completion; no timer decides it (E1; OD-240: a slow or loaded
        // machine must not turn a stopped motion into an intervention, as the
        // 1 s drain did). The wait ends on that report or on the binding's
        // loss, which ends the execution (OD-214). Only an accepted stop
        // has an end to wait for: a cancel not dispatched or not confirmed
        // has none (the goal may keep reporting healthy), and an execution
        // already ended needs none.
        const auto stopped = execution_backend_.stop();
        if (stopped.accepted) execution_backend_.WaitUntilQuiescent(st);
        // One observation decides: a known controller result settles the
        // effect; an unknown end (InterventionRequired, as on a lost binding)
        // keeps it uncertain; no end observed (a refused stop, the worker's
        // stop) is the software stop's failure.
        if (execution_handle.get_snapshot) {
          latest_backend_snapshot = execution_handle.get_snapshot();
          latest_backend_snapshot.execution_id = exec_id;
          latest_backend_snapshot.move_id = request.move_id;
        }
        const auto ended = latest_backend_snapshot.state;
        const bool known_result = ended == ExecutionState::kStopped ||
                                  ended == ExecutionState::kCompleted ||
                                  ended == ExecutionState::kFailed;
        const bool stop_observed = known_result || ended == ExecutionState::kInterventionRequired;
        settle_local_failure(request, exec_id, motion_state,
                             stop_observed
                                 ? execution_error
                                 : operator_intervention_error(execution_error),
                             known_result ? ParticipantEffectKnowledge::kEffectSettled
                                          : ParticipantEffectKnowledge::kEffectUncertain,
                             "execution_timeout", latest_backend_snapshot, std::nullopt,
                             /*raise_error=*/true);
        return;
      }

      if (completed) {
        break;
      }
    }

    execute_worker_finalize_phase(request, exec_id, execution_handle, motion_state);
    return;

  } catch (const std::exception& e) {
    stop_collision_monitoring(RuntimeCollisionMonitorRelease::kFailClosedTerminal,
                              motion_state.runtime_collision_protection_generation);
    // A backend's reported critical fault keeps its own error; any
    // other exception is the worker's. Both take this path.
    const auto* critical = dynamic_cast<const ExecutionCriticalFault*>(&e);
    const ErrorDTO exception_error =
        critical != nullptr
            ? critical->error()
            : caught_exception_error(kErrorInternalError, ErrorReason::worker_exception, e);
    bool dispatched = false;
    if (prepared_session) {
      std::lock_guard lock(prepared_session->mutex);
      dispatched = prepared_session->dispatch_gate.load(std::memory_order_acquire) ==
                   PreparedMotionDispatchGate::kCommitted;
    }
    if (dispatched) {
      // An exception after dispatch leaves the command's settlement
      // unknown. Issue the lane's hard stop (the primitive Reset uses) and
      // end InterventionRequired, unless an addressed Stop already owns the
      // execution.
      const auto status = sm_.status();
      if (!status.fact.has_value() &&
          addressed_stop_fence_execution_id_.load(std::memory_order_acquire) != exec_id) {
        try {
          (void)execution_backend_.stop();
        } catch (...) {
          // The outcome stays InterventionRequired either way.
        }
      }
    }
    settle_local_failure(request, exec_id, motion_state, exception_error,
                         dispatched ? ParticipantEffectKnowledge::kEffectUncertain
                                    : ParticipantEffectKnowledge::kNoEffect,
                         critical != nullptr ? "execution_critical_fault" : "worker_exception");
  }
}

Result<RobotStateDTO> ExecutionKernel::current_preview_state(const std::int64_t now_ns) const {
  return observed_state_.current_state(now_ns);
}

Result<std::vector<Pose3DTO>> ExecutionKernel::resolve_preview_reference_poses(
    ExecuteRequestDTO request, std::vector<ReferenceDTO> references,
    const CollisionWorldLeaseInventory& projection_inventory, const RobotStateDTO& start_state) {
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
  const auto reject = [](const ErrorCode code, const ErrorReason reason) {
    return Result<std::vector<Pose3DTO>>::Err(MakeError(code, reason));
  };
  if (const auto status = sm_.status();
      status.state != ExecutionState::kIdle || status.fact.has_value()) {
    return reject(ErrorCode::kExecutionRejected, ErrorReason::motion_preview_reference_participant_not_idle);
  }
  if (references.empty() || references.size() > 2U ||
      std::any_of(references.begin(), references.end(), [](const auto& reference) {
        return !reference_identity_matches_type(reference) ||
               (reference.type == ReferenceDTO::Type::kPose) != reference.pose.has_value();
      })) {
    return reject(ErrorCode::kInvalidRequest, ErrorReason::motion_preview_reference_invalid);
  }
  if (!projection_inventory.projection_binding.valid() || !projection_inventory.logical_scene ||
      !projection_inventory.logical_scene->locally_valid() ||
      projection_inventory.logical_scene->revision !=
          projection_inventory.projection_binding.projection_revision.scene_revision ||
      projection_inventory.projection_binding.projection_revision.retained_bundle_id !=
          request.binding.retained_bundle_id ||
      projection_inventory.projection_binding.projection_revision.graph_revision !=
          request.binding.graph_revision) {
    return reject(ErrorCode::kExecutionRejected, ErrorReason::motion_preview_reference_projection_invalid);
  }

  auto selected_start = controlled_state_for_binding(request, start_state);
  if (!selected_start.ok()) {
    return Result<std::vector<Pose3DTO>>::Err(selected_start.error());
  }
  const auto capture_time_ns = clock_.now();
  auto observed_publication = observed_state_.addressed_publication(
      request.binding.control_binding_id, request.binding.control_binding_revision);
  if (!observed_publication.ok()) {
    return Result<std::vector<Pose3DTO>>::Err(observed_publication.error());
  }
  auto published_start =
      controlled_state_for_publication(request, observed_publication.value(), capture_time_ns);
  if (!published_start.ok()) {
    return Result<std::vector<Pose3DTO>>::Err(published_start.error());
  }
  if (published_start.value() != selected_start.value()) {
    return reject(ErrorCode::kStartStateMismatch, ErrorReason::motion_preview_reference_start_state_changed);
  }

  ProgramFrameResolutionCaptureDTO capture{request.binding,
                                           published_start.value(),
                                           observed_publication.value(),
                                           projection_inventory.projection_binding,
                                           projection_inventory.logical_scene,
                                           request.runtime_object_bindings,
                                           references,
                                           capture_time_ns};
  auto context = reference_resolver_.capture_program_frame_resolution_context(capture);
  if (!context.ok()) {
    return Result<std::vector<Pose3DTO>>::Err(context.error());
  }
  if (!context.value().valid() || context.value().binding != capture.binding ||
      context.value().start_state != capture.start_state ||
      context.value().observed_start_publication != capture.observed_start_publication ||
      context.value().projection_binding != capture.projection_binding ||
      context.value().logical_scene != capture.logical_scene ||
      context.value().runtime_object_bindings != capture.runtime_object_bindings ||
      context.value().captured_at_ns != capture.captured_at_ns) {
    return reject(ErrorCode::kExecutionRejected, ErrorReason::motion_preview_reference_context_invalid);
  }
  std::vector<Pose3DTO> resolved;
  resolved.reserve(references.size());
  for (const auto& reference : references) {
    auto pose = reference_resolver_.resolve_reference_pose(reference, context.value());
    if (!pose.ok()) {
      return Result<std::vector<Pose3DTO>>::Err(pose.error());
    }
    resolved.push_back(std::move(pose.value()));
  }
  return Result<std::vector<Pose3DTO>>::Ok(std::move(resolved));
}

std::shared_ptr<ExecutionKernel::PreparedMotionSession>
ExecutionKernel::failed_preparation_never_dispatched_locked() {
  // Caller holds lifecycle_mutex_. A Failed terminal whose exact prepared
  // session never requested or reached dispatch commanded nothing: the
  // dispatch barrier opens only for a Prepared product, and this execution
  // committed its failure before one existed. Such a failure has no physical
  // effect, so it is retryable like a pre-dispatch validation failure.
  const auto status = sm_.status();
  if (!status.fact.has_value() || status.fact->kind != ParticipantExecutionFactKind::kLocalFailure ||
      status.execution_id == 0U)
    return nullptr;
  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
  }
  if (!session) return nullptr;
  std::lock_guard lock(session->mutex);
  return session->never_dispatched_for(status.execution_id) ? session : nullptr;
}

bool ExecutionKernel::failed_preparation_settled_locked() {
  // Caller holds lifecycle_mutex_. Once the worker of a never-dispatched
  // failed preparation has finished, an effect-free preview may plan from the
  // same idle robot. This grants no execution, Reset or recovery authority.
  const auto session = failed_preparation_never_dispatched_locked();
  if (!session) return false;
  {
    std::lock_guard lock(session->mutex);
    if (session->state != ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed) {
      return false;
    }
  }
  return worker_signals_.wait_for_completion(1);
}

struct ExecutionKernel::LifecyclePreemption final {
  explicit LifecyclePreemption(ExecutionKernel& owner) : owner_(owner) {
    owner_.lifecycle_preemption_waiters_.fetch_add(1U, std::memory_order_seq_cst);
    std::lock_guard lock(owner_.preview_cancellation_mutex_);
    if (owner_.active_preview_cancellation_.has_value()) {
      owner_.active_preview_cancellation_->request_stop();
    }
  }
  LifecyclePreemption(const LifecyclePreemption&) = delete;
  LifecyclePreemption& operator=(const LifecyclePreemption&) = delete;
  ~LifecyclePreemption() {
    owner_.lifecycle_preemption_waiters_.fetch_sub(1U, std::memory_order_seq_cst);
  }

 private:
  ExecutionKernel& owner_;
};

Result<ExecutionKernel::ValidatedMotionPlan> ExecutionKernel::compute_validated_motion_plan(
    const ExecuteRequestDTO& request, CollisionWorldLeaseInventory& projection_inventory,
    const RobotStateDTO& start_state, const std::uint32_t planning_attempt_index,
    const std::int64_t planning_start_ns, const std::optional<std::int64_t> planning_timeout_ns,
    const std::stop_token stop_token, const std::stop_token planner_stop,
    std::shared_ptr<CollisionCancellationToken> validation_cancellation,
    const MovingReplacementInputDTO* replacement,
    const std::optional<std::int64_t> suffix_planning_deadline_ns,
    std::optional<MotionPathPreview>* path_preview) {
  if (path_preview != nullptr) path_preview->reset();
  const auto reject = [](const ErrorCode code, const ErrorReason reason) {
    return Result<ValidatedMotionPlan>::Err(MakeError(code, reason));
  };
  const auto phase_failure = [](ErrorDTO error) {
    return Result<ValidatedMotionPlan>::Err(std::move(error));
  };
  std::unique_ptr<PlanningSuccess> failed_planning;
  auto planned =
      plan_trajectory_with_evidence(request, projection_inventory, planner_stop,
                                    planning_attempt_index, &start_state, replacement,
                                    suffix_planning_deadline_ns,
                                    path_preview != nullptr && replacement == nullptr
                                        ? &failed_planning : nullptr);
  const auto planning_finished_ns = clock_.now();
  const auto planning_elapsed_ns = planning_finished_ns - planning_start_ns;
  trace_moving_core_phase(replacement, "candidate_return", planning_start_ns,
      planning_finished_ns, planned.ok() && planned.value().result.trajectory
          ? planned.value().result.trajectory->waypoints.size() : 0U);
  if (planning_timeout_ns && planning_elapsed_ns >= *planning_timeout_ns) {
    link::ErrorDetailsPlanningJobT timeout_details;
    timeout_details.planning_elapsed_ns = std::max<std::int64_t>(0, planning_elapsed_ns);
    timeout_details.planning_budget_ns = *planning_timeout_ns;
    auto error = MakeError(kErrorPlanningTimeout, ErrorReason::motion_preview_planning_timeout,
                           std::move(timeout_details));
    // The planner's own failure, when it ended with one (C18).
    if (!planned.ok()) SetCause(error, planned.error());
    return phase_failure(std::move(error));
  }
  if (stop_token.stop_requested()) {
    return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
  }
  if (!planned.ok()) {
    const auto original_error = planned.error();
    if (!failed_planning || !planning_timeout_ns) return phase_failure(original_error);
    const auto deadline = planning_start_ns + *planning_timeout_ns;
    const auto remaining = deadline - clock_.now();
    const auto& result = failed_planning->result;
    // A joint pose goal's IK failure previews its collision-disabled IK path;
    // a linear one is previewed as a Cartesian path below.
    const auto* pose = std::get_if<PoseGoalDTO>(&failed_planning->request.motion);
    if (pose != nullptr && pose->linear) pose = nullptr;
    if (path_preview != nullptr && replacement == nullptr && remaining > 0 && pose != nullptr &&
        original_error.code == kErrorIkFailed &&
        (HasReason(original_error, ErrorReason::native_ik_no_solution) ||
         HasReason(original_error, ErrorReason::native_ik_collision))) {
      const auto& source = failed_planning->request;
      IkRequestDTO ik{source.controllable_component_id, source.command_target_id,
                      source.model_bindings, source.resources, pose->goal,
                      source.base_frame, source.tcp_frame, source.start_state,
                      source.projection_binding, static_cast<double>(remaining) / 1e9,
                      source.retained_collision_world, source.retained_collision_policy,
                      PlannerCollisionMode::kDiagnosticDisabled, source.tolerances};
      auto solved = planner_.solve_ik(ik, planner_stop);
      if (stop_token.stop_requested())
        return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
      if (!solved.ok || clock_.now() >= deadline ||
          solved.resources != request.binding.resources ||
          solved.joint_names != request.binding.model_group_binding.compiled_joint_names ||
          solved.positions_rad.size() != solved.joint_names.size() ||
          !std::all_of(solved.positions_rad.begin(), solved.positions_rad.end(),
                       [](double value) { return std::isfinite(value); }))
        return phase_failure(original_error);

      // This one-state projection is only input to the collision observer. It
      // is never admitted as an executable or validated motion trajectory.
      TrajectoryDTO state;
      state.resources = solved.resources;
      state.joint_names = solved.joint_names;
      state.waypoints.push_back({0.0, solved.positions_rad, {}, {}});
      auto expanded = expand_for_collision_in_cell(state, start_state, projection_inventory.preview_tool_position);
      const auto& world_policy = projection_inventory.bundle;
      if (!expanded.ok() || !world_policy.world || !world_policy.policy || clock_.now() >= deadline)
        return phase_failure(original_error);
      const auto resources = collision_resources_.snapshot();
      const auto engine = std::find_if(resources.validation_engines.begin(), resources.validation_engines.end(),
                                       [](const auto& value) { return static_cast<bool>(value); });
      if (engine == resources.validation_engines.end()) return phase_failure(original_error);
      auto cancel = std::make_shared<CollisionCancellationToken>();
      std::stop_callback stop_collision(stop_token, [cancel]() { cancel->request_cancel("motion_preview_cancelled"); });
      const auto handle = schedule_scoped_deadline_if_attached(deadline,
          [cancel]() { cancel->request_cancel("motion_preview_deadline"); }, SchedulerPriority::Monitoring);
      if (!handle) return phase_failure(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
      struct PoseDeadlineGuard {
        ExecutionKernel& owner;
        ScheduleHandle handle;
        ~PoseDeadlineGuard() { owner.cancel_scoped_deadline_if_attached(handle); }
      } guard{*this, *handle};
      CollisionValidationPassConfig cfg;
      cfg.policy_snapshot_ref = std::make_shared<CollisionPolicySnapshot>(*world_policy.policy);
      cfg.policy_index = build_collision_policy_index(*cfg.policy_snapshot_ref);
      cfg.surface = CollisionSurface::kPreExecutionValidation;
      cfg.clearance_margins = world_policy.clearance_margins;
      cfg.per_state_timeout_ns = std::min<std::int64_t>(
          static_cast<std::int64_t>(config_.validation_collision_query_timeout_ns), deadline - clock_.now());
      const auto observed = collision_validation_worker_pool_->validate_trajectory(
          world_policy.world, resources.validation_engines, expanded.value(), cancel, cfg, deadline);
      if (!cancel->is_cancel_requested() && clock_.now() < deadline && !observed.cancelled) {
        *path_preview = build_motion_path_preview(
            state, expanded.value(), request.binding, observed, *world_policy.world,
            *world_policy.policy, world_policy.clearance_margins, **engine, *cancel,
            deadline - clock_.now(), true);
        if (*path_preview) (*path_preview)->diagnostic_kind = "collision_disabled_ik_pose";
      }
      if (stop_token.stop_requested()) {
        path_preview->reset();
        return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
      }
      if (clock_.now() >= deadline || cancel->is_cancel_requested()) path_preview->reset();
      // Preserve the already observed pose if the optional path cannot be
      // planned or checked within the original budget. The pose and path are
      // advisory only; neither can create a receipt or enter the plan cache.
      if (*path_preview && clock_.now() < deadline) {
        auto target = source.start_state;
        target.positions.clear();
        for (double position : solved.positions_rad)
          target.positions.emplace_back(AngularPositionDTO{position});
        target.velocities.reset();
        if (validate_controlled_state(target).ok() && angular_position_projection(target).ok()) {
          auto path_request = source;
          path_request.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
          path_request.diagnostic_qualified_target = target;
          const auto path_budget = deadline - clock_.now();
          if (path_budget <= 0) return phase_failure(original_error);
          path_request.planning_timeout_s = static_cast<double>(path_budget) / 1e9;
          auto path_result = planner_.plan(path_request, planner_stop);
          if (stop_token.stop_requested()) {
            path_preview->reset();
            return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
          }
          if (clock_.now() < deadline && path_result.trajectory &&
              path_result.projection_revision == projection_inventory.projection_binding.projection_revision &&
              path_result.trajectory->resources == request.binding.resources &&
              path_result.trajectory->joint_names == request.binding.model_group_binding.compiled_joint_names &&
              !path_result.trajectory->waypoints.empty() &&
              path_result.trajectory->waypoints.back().positions_rad == solved.positions_rad) {
            std::optional<MotionPathPreview> path;
            auto checked = validate_trajectory(
                *path_result.trajectory, request, projection_inventory, &start_state, stop_token,
                nullptr, {}, nullptr, false, &path, true, deadline);
            if (stop_token.stop_requested()) {
              path_preview->reset();
              return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
            }
            if (clock_.now() < deadline && path && path->samples.size() >= 2U &&
                (checked.ok() || checked.error().code == kErrorValidationCollision)) {
              path->diagnostic_kind = "collision_disabled_ik_path";
              *path_preview = std::move(path);
            }
          }
        }
      }
      return phase_failure(original_error);
    }
    const bool cartesian = cartesian_planned(failed_planning->request.motion);
    const bool cartesian_failure = cartesian &&
        (original_error.code == kErrorCartesianIncomplete || original_error.code == kErrorIkFailed ||
         original_error.code == kErrorValidationLimitsViolation ||
         original_error.code == kErrorPlanningFailed || original_error.code == kErrorPlanningTimeout);
    const bool qualified_failure =
        (original_error.code == kErrorPlanningFailed || original_error.code == kErrorPlanningTimeout) &&
        result.target_qualified && result.qualified_target.has_value();
    const bool eligible = path_preview != nullptr && replacement == nullptr && remaining > 0 &&
        (cartesian_failure || qualified_failure);
    if (!eligible) return phase_failure(original_error);
    auto fallback_request = failed_planning->request;
    if (!cartesian) {
      const auto& target = *result.qualified_target;
      auto identity = target;
      identity.positions = fallback_request.start_state.positions;
      identity.velocities = fallback_request.start_state.velocities;
      if (identity != fallback_request.start_state || !validate_controlled_state(target).ok() ||
          !angular_position_projection(target).ok())
        return phase_failure(original_error);
      fallback_request.diagnostic_qualified_target = target;
    }
    fallback_request.collision_mode = PlannerCollisionMode::kDiagnosticDisabled;
    const auto fallback_budget = deadline - clock_.now();
    if (fallback_budget <= 0) return phase_failure(original_error);
    fallback_request.planning_timeout_s = static_cast<double>(fallback_budget) / 1e9;
    auto fallback = planner_.plan(fallback_request, planner_stop);
    if (stop_token.stop_requested())
      return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
    if (clock_.now() >= deadline) return phase_failure(original_error);
    if (!fallback.trajectory) {
      if (!fallback.error) return phase_failure(original_error);
      auto error = *fallback.error;
      // A stall is a solver failure only at a singularity: the planner's
      // typed `stall_cause` (OD-518 C-2), never its text.
      const auto* cartesian_details = DetailsOf<link::ErrorDetailsCartesianPathT>(error);
      using StallCause = decltype(link::ErrorDetailsCartesianPathT::stall_cause)::value_type;
      const bool singular_stall = cartesian_details != nullptr &&
                                  cartesian_details->stall_cause == StallCause::singularity;
      const bool solver_failure =
          (error.code == kErrorCartesianIncomplete &&
           HasReason(error, ErrorReason::cartesian_ik_failure)) ||
          (error.code == kErrorValidationLimitsViolation &&
           HasReason(error, ErrorReason::cartesian_joint_limit_violation)) ||
          (error.code == kErrorCartesianIncomplete &&
           HasReason(error, ErrorReason::cartesian_tracking_stalled) && singular_stall);
      if (cartesian && solver_failure) {
        if (error.code == kErrorCartesianIncomplete) {
          auto& details = arm_of<link::ErrorDetailsCartesianPathT>(error);
          details.cartesian_collision_disabled_diagnostic =
              decltype(details.cartesian_collision_disabled_diagnostic)::value_type::failed;
        } else {
          auto& details = arm_of<link::ErrorDetailsTrajectoryLimitsT>(error);
          details.cartesian_collision_disabled_diagnostic =
              decltype(details.cartesian_collision_disabled_diagnostic)::value_type::failed;
        }
      }
      SetCause(error, original_error);
      return phase_failure(std::move(error));
    }
    if (fallback.projection_revision != projection_inventory.projection_binding.projection_revision ||
        fallback.trajectory->resources != request.binding.resources ||
        fallback.trajectory->joint_names != request.binding.model_group_binding.compiled_joint_names) {
      auto mismatch = MakeError(kErrorInvariantViolation,
                                ErrorReason::diagnostic_planner_projection_mismatch);
      SetCause(mismatch, original_error);
      return phase_failure(std::move(mismatch));
    }
    auto diagnostic_validation = validate_trajectory(
        *fallback.trajectory, request, projection_inventory, &start_state, stop_token,
        nullptr, {}, nullptr, false, path_preview, true, deadline);
    if (stop_token.stop_requested()) {
      path_preview->reset();
      return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
    }
    if (clock_.now() >= deadline) {
      path_preview->reset();
      return phase_failure(original_error);
    }
    if (*path_preview) (*path_preview)->diagnostic_kind = "collision_disabled_path";
    if (!diagnostic_validation.ok() && diagnostic_validation.error().code != kErrorValidationCollision) {
      path_preview->reset();
      auto error = diagnostic_validation.error();
      SetCause(error, original_error);
      return phase_failure(std::move(error));
    }
    return phase_failure(original_error);
  }

  auto validated = validate_trajectory(
      *planned.value().result.trajectory, request, projection_inventory, &start_state, stop_token,
      nullptr, std::move(validation_cancellation), replacement, false, path_preview);
  if (stop_token.stop_requested()) {
    if (path_preview != nullptr) path_preview->reset();
    return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
  }
  if (!validated.ok()) return phase_failure(validated.error());
  return Result<ValidatedMotionPlan>::Ok(
      ValidatedMotionPlan{std::move(planned.value()), std::move(validated.value())});
}

struct ExecutionKernel::JoinedPath final {
  std::uint64_t generation;
  double cut_s;
  double rejoin_s;
  double prefix_tcp_limit;
  ControlledStateDTO predecessor_end;
  std::shared_ptr<const CollisionClearanceMargins> clearance;
  TrajectoryDTO trajectory;
  CollisionValidationSuccess validation;
};

struct ExecutionKernel::SpeculativeMotion final {
#ifdef MANYFORGE_QUALIFICATION_TIMING
  const std::uint64_t planning_trace = next_planning_trace.fetch_add(1, std::memory_order_relaxed);
#endif
  std::uint64_t id{};
  std::optional<std::uint64_t> predecessor;
  std::optional<ProgramRunNumber> run;
  std::stop_source cancellation;
  std::optional<PreviewedTrajectory> ready;
  std::unique_ptr<JoinedPath> joined;
  bool recheck_goal{};  // OD-671: the predecessor's blend_recheck_goal
  PreparedJoinResult join_miss{};
  std::shared_ptr<ExecutionDispatchToken> armed;
};

Result<ExecutionTriggerPath> ExecutionKernel::measure_trigger_path(
    const ExecuteRequestDTO& request, const TrajectoryDTO& trajectory,
    const std::optional<MovingReplacementInputDTO>& moving,
    const PreparedMotionSession& session) const {
  // A motion blended into has its own path in its standalone plan. The joined
  // trajectory ends with it, shifted in time, from the rejoin on.
  const bool joined = session.blend_product != nullptr && session.blend_rejoin_s.has_value();
  const auto& own = joined ? session.blend_product->ready->trajectory : trajectory;
  const double end = own.waypoints.back().time_from_start_s;
  const double shift = joined ? trajectory.waypoints.back().time_from_start_s - end : 0.0;
  ExecutionTriggerPath path;
  if (joined) path.joined_from_s = session.blend_rejoin_s;
  // A take-over starts where it leaves the motion it replaces.
  const double start =
      moving && !joined ? moving->divergence_cursor_s - moving->source_cursor_s : 0.0;
  if (const auto valid = validate_trajectory_for_sampling(own); !valid.ok())
    return Result<ExecutionTriggerPath>::Err(valid.error());
  // Chords this short follow the TCP's curve within its rounding.
  constexpr double kStepS = 0.02;
  const auto steps = static_cast<std::size_t>(std::ceil(std::max(0.0, end - start) / kStepS));
  path.path_s.reserve(steps + 1U);
  path.distance_m.reserve(steps + 1U);
  TrajectorySampleResult sample;
  std::optional<Pose3DTO> previous;
  double distance = 0.0;
  for (std::size_t step = 0U; step <= steps; ++step) {
    // A long path may require thousands of FK calls. Stop sampling as
    // soon as preparation is cancelled, before starting another call.
    if (session.authority.replacement) {
      if (session.replacement_cancellation.stop_requested())
        return Result<ExecutionTriggerPath>::Err(
            MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_cancelled));
    } else {
      std::lock_guard lock(session.mutex);
      if (session.cancel_requested)
        return Result<ExecutionTriggerPath>::Err(
            MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::prepared_motion_cancelled_pre_dispatch));
    }
    const double time_s = step == steps ? end : start + static_cast<double>(step) * kStepS;
    if (const auto sampled = sample_trajectory_prevalidated(own, time_s, sample); !sampled.ok())
      return Result<ExecutionTriggerPath>::Err(sampled.error());
    auto pose = kinematics_.forward_kinematics(
        FkRequestDTO{RobotStateDTO{own.joint_names, sample.positions_rad, sample.velocities_rad_s},
                     compiled_frame_name(request.binding.tcp_frame),
                     compiled_frame_name(request.binding.base_frame)});
    if (!pose.ok()) return Result<ExecutionTriggerPath>::Err(pose.error());
    const auto& at = pose.value().position_m;
    if (previous) {
      const auto& from = previous->position_m;
      distance += std::hypot(at.x_m - from.x_m, at.y_m - from.y_m, at.z_m - from.z_m);
    }
    previous = pose.value();
    path.path_s.push_back(time_s + shift);
    path.distance_m.push_back(distance);
  }
  return Result<ExecutionTriggerPath>::Ok(std::move(path));
}

PreparedJoinResult ExecutionKernel::JoinedPathStatus(std::uint64_t id) const noexcept {
  std::uint64_t generation;
  double cut;
  {
    std::lock_guard lock(speculative_mutex_);
    if (!speculative_ || speculative_->id != id ||
        speculative_->predecessor == addressed_stop_fence_execution_id_.load())
      return {};
    if (!speculative_->joined) return speculative_->join_miss;
    if (speculative_->armed && speculative_->armed->blend_decision() ==
                                   ExecutionDispatchToken::BlendDecision::kRejected)
      return {};  // Controller refusal is carried by the exact goal observation.
    generation = speculative_->joined->generation;
    cut = speculative_->joined->cut_s;
  }
  const auto* progress = execution_backend_.execution_progress_publication();
  if (!progress) return {PreparedJoin::kMissedDeadline};
  const auto cursor = progress->acquire();
  // A cursor of an older generation: A has not reported yet (its
  // predecessor's generation still shows, or was retired at the hand-over).
  if (cursor.execution_generation < generation) return {PreparedJoin::kSourceUnreported};
  return {cursor.valid && !cursor.terminal && cursor.execution_generation == generation &&
         cursor.trajectory_time_ns >= 0 && static_cast<double>(cursor.trajectory_time_ns) / 1e9 < cut
             ? PreparedJoin::kReady : PreparedJoin::kMissedDeadline};
}

static JoinFailure join_failure(const ErrorDTO& error, JoinFailure fallback) {
  if (const auto* details = DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
      details && details->join_failure) {
    return *details->join_failure;
  }
  if (error.code == kErrorValidationLimitsViolation) return JoinFailure::limit;
  if (error.code == kErrorValidationCollision || error.code == kErrorSceneChangedDuringValidation ||
      error.code == kErrorInvalidCollisionRule) return JoinFailure::collision_authority;
  if (error.code == kErrorStartStateMismatch ||
      HasReason(error, ErrorReason::native_moving_source_invalid))
    return JoinFailure::continuity;
  return fallback;
}

// The refusal a joined path's miss carries: the planner's own blend refusal
// as it is (it names its finding), any other (final validation's) as the
// cause of one naming its check class, with a TCP speed refusal's numbers.
static ErrorDTO join_refusal(const ErrorDTO& error, JoinFailure failure) {
  if (const auto* details = DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
      details && details->join_failure) {
    return error;
  }
  link::ErrorDetailsPlanningFailureT details;
  details.join_failure = failure;
  if (const auto* limits = DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(error);
      limits && HasReason(error, ErrorReason::tcp_linear_speed_limit_exceeded) &&
      limits->measured && limits->limit) {
    details.join_check = link::ErrorDetailsPlanningFailureJoinCheck::tcp_linear_speed;
    details.join_measured = *limits->measured;
    details.join_allowed = *limits->limit;
  }
  auto out = MakeError(kErrorPlanningFailed, ErrorReason::native_moving_connector_unqualified,
                       std::move(details));
  SetCause(out, error);
  return out;
}

std::unique_ptr<ExecutionKernel::JoinedPath> ExecutionKernel::prepare_joined_path(
    const PreparedMotionExecutionDTO& active, std::uint64_t generation,
    const ExecuteRequestDTO& request, const ValidatedMotionPlan& successor,
    const CollisionWorldLeaseInventory& inventory, double zone_m, std::stop_token stop,
    const std::shared_ptr<CollisionCancellationToken>& validation, PreparedJoinResult& miss) {
  miss = {PreparedJoin::kUnavailable, JoinFailure::continuity};
  const auto& a = active.trajectory;
  const auto& b = *successor.planning.result.trajectory;
  const auto& prior = active.plan_request;
  const auto& next = successor.planning.request;
  // The successor's collision and contact rules govern the joined path from
  // the hand-over on (OD-658): it is validated and monitored with them, its
  // end windows measured from the cut. The predecessor's rules held up to it.
  if (a.waypoints.size() < 2U || b.waypoints.size() < 2U ||
      a.resources != b.resources || a.joint_names != b.joint_names)
    return {};
  if (prior.base_frame != next.base_frame || prior.tcp_frame != next.tcp_frame) {
    miss.failure = JoinFailure::frames;
    return {};
  }
  // OD-670: A may have been planned against an older Scene than B. The
  // joined path is planned and validated in B's Scene; A's executing prefix
  // and the joined path are monitored against the latest one.
  const auto* progress = execution_backend_.execution_progress_publication();
  if (!progress || !generation) {
    miss = {PreparedJoin::kMissedDeadline};
    return {};
  }
  auto candidate = next;
  candidate.blend = BlendInputDTO{a, b, zone_m, prior.speed_profile,
                                  prior.per_resource_dynamics_limits, 0.0,
                                  active.blend_rejoin_s.value_or(0.0)};
  const auto& first = a.waypoints.front();
  const RobotStateDTO start{a.joint_names, first.positions_rad, first.velocities_rad_s};
  // The worker answers with its one cut (A's zone entry or the start of A's
  // deceleration) and refuses any cut at or before minimum_cut_s, so a retry
  // after a missed or rejected cut ends the search. The bound only caps a
  // malformed reply.
  constexpr auto attempts = std::bit_width(BlendInputDTO::kMaximumSamples);
  miss.failure = JoinFailure::connector;
  for (int n = 0; n < attempts && !stop.stop_requested(); ++n) {
    const auto cursor = progress->acquire();
    // A source that has not published its first report (adopted at a blend:
    // its predecessor's generation was retired at the hand-over; or a fresh
    // Start: its predecessor's terminal marker still shows) is at no cut yet.
    // Any older generation's cursor says nothing about A. Arm and send
    // recheck the cut on A's own cursor, the arm awaiting its first report
    // (OD-662).
    const bool unreported = cursor.execution_generation < generation;
    if (!unreported &&
        (!cursor.valid || cursor.terminal || cursor.execution_generation != generation ||
         cursor.trajectory_time_ns < 0)) {
      miss = {PreparedJoin::kMissedDeadline};
      return {};
    }
    auto& lower = candidate.blend->minimum_cut_s;
    MF_TIMING(StopPlanEnter, detail::planning_trace_id, MF_TIMING_ID(this),
              candidate.operation_id.value(), candidate.planning_attempt_index);
    auto result = planner_.plan(candidate, stop);
    MF_TIMING(StopPlanLeave, detail::planning_trace_id, MF_TIMING_ID(this),
              candidate.operation_id.value(), candidate.planning_attempt_index);
    if (stop.stop_requested() || result.error || !result.trajectory || !result.blend_split) {
      // Exhausting the remaining cuts cannot erase the validator's finding
      // on the last attempted path.
      if (result.error && n == 0) {
        miss.failure = join_failure(*result.error, JoinFailure::connector);
        miss.error = join_refusal(*result.error, *miss.failure);
      }
      return {};
    }
    if (result.projection_revision != next.projection_binding.projection_revision) {
      miss = {PreparedJoin::kUnavailable, JoinFailure::collision_authority};
      return {};
    }
    miss = {PreparedJoin::kUnavailable, JoinFailure::continuity};
    const double cut = result.blend_split->cut_s;
    // The planner's rejoin onto B's own knots: a later blend starts after it.
    const double rejoin_s = result.blend_split->rejoin_s;
    auto& path = *result.trajectory;
    if (!(cut > lower && cut < a.waypoints.back().time_from_start_s) ||
        path.resources != a.resources || path.joint_names != a.joint_names ||
        path.waypoints.empty() || !result.blend_split->valid())
      return {};
    lower = cut;
    if (!unreported && static_cast<double>(cursor.trajectory_time_ns) / 1e9 >= cut) {
      miss = {PreparedJoin::kMissedDeadline};
      continue;
    }
    // The full validated curve must retain every original A knot and its
    // sampled P/V/A at the cut. The splice preserves the original time axis.
    std::size_t i = 0;
    for (const auto& point : a.waypoints) {
      if (point.time_from_start_s >= cut) break;
      if (i >= path.waypoints.size()) return {};
      const auto& retained = path.waypoints[i++];
      if (retained.time_from_start_s != point.time_from_start_s ||
          retained.positions_rad != point.positions_rad ||
          retained.velocities_rad_s != point.velocities_rad_s ||
          retained.accelerations_rad_s2 != point.accelerations_rad_s2)
        return {};
    }
    if (i + 1U >= path.waypoints.size()) return {};
    // One limit share per knot from the cut to the rejoin.
    const auto rejoin = i + result.blend_split->b_share.size() - 1U;
    if (rejoin >= path.waypoints.size() || path.waypoints[rejoin].time_from_start_s != rejoin_s)
      return {};
    const auto seam = sample_trajectory(a, cut);
    const auto& knot = path.waypoints[i];
    if (!seam.ok() || knot.time_from_start_s != cut ||
        knot.positions_rad != seam.value().positions_rad ||
        knot.velocities_rad_s != seam.value().velocities_rad_s ||
        knot.accelerations_rad_s2 != seam.value().accelerations_rad_s2 ||
        !cached_trajectory_matches_request_goal(kinematics_, path, request).compatible)
      return {};
    path.cartesian_waypoint_times_s = detail::joined_waypoint_times(b, path, rejoin_s);
    auto projection = inventory;
    bool collision = false;
    auto validated = validate_trajectory(
        path, request, projection, &start, stop, &collision,
        validation, nullptr, false, nullptr, false, std::nullopt,
        RetainedTrajectoryPrefixValidationOptionsDTO{
            cut, prior.speed_profile.max_tcp_linear_speed_mps.value_or(0.0),
            compiled_frame_name(prior.tcp_frame), compiled_frame_name(prior.base_frame),
            frame_role_id(prior.tcp_frame), std::move(result.blend_split->b_share)});
    if (stop.stop_requested() || validation->is_cancel_requested()) return {};
    if (!validated.ok()) {
      if (collision) {
        miss = {PreparedJoin::kCollision, std::nullopt, validated.error()};
      } else {
        const auto failure = join_failure(validated.error(), JoinFailure::continuity);
        miss = {PreparedJoin::kUnavailable, failure, join_refusal(validated.error(), failure)};
      }
      continue;
    }
    if (validated.value().collision_policy_revision != successor.validation.collision_policy_revision) {
      miss.failure = JoinFailure::collision_authority;
      return {};
    }
    const auto& evidence = validated.value().noncollision_result;
    if (!evidence.moving_replacement || !evidence.trajectory_metrics ||
        !evidence.moving_replacement->unchanged_prefix.peak_tcp_linear_speed_mps ||
        !evidence.moving_replacement->changed_future.peak_tcp_linear_speed_mps) {
      miss.failure = JoinFailure::limit;
      return {};
    }
    const auto& end = a.waypoints.back();
    auto endpoint = controlled_state_for_binding(
        request, RobotStateDTO{a.joint_names, end.positions_rad, end.velocities_rad_s});
    if (!endpoint.ok()) return {};
    return std::make_unique<JoinedPath>(
        JoinedPath{generation, cut, rejoin_s,
                   prior.speed_profile.max_tcp_linear_speed_mps.value_or(0.0),
                   std::move(endpoint.value()), inventory.bundle.clearance_margins,
                   std::move(path), std::move(validated.value())});
  }
  return {};
}

void ExecutionKernel::DiscardSpeculativeMotion(std::optional<std::uint64_t> id) noexcept {
  std::shared_ptr<SpeculativeMotion> slot;
  {
    std::lock_guard lock(speculative_mutex_);
    if (!speculative_ || (id && *id != speculative_->id)) return;
    if (speculative_->armed) (void)speculative_->armed->Fence();
    slot = std::move(speculative_);
  }
  slot->cancellation.request_stop();
}

void ExecutionKernel::discard_speculative_successor(std::uint64_t execution_id) noexcept {
  std::shared_ptr<SpeculativeMotion> slot;
  {
    std::lock_guard lock(speculative_mutex_);
    if (!speculative_ || speculative_->predecessor != execution_id) return;
    if (speculative_->armed) (void)speculative_->armed->Fence();
    slot = std::move(speculative_);
  }
  MF_TIMING(StopFence, slot->planning_trace, MF_TIMING_ID(this), slot->id, execution_id);
  slot->cancellation.request_stop();
}

// Caller holds lifecycle_mutex_. Never wait for successful completion of a
// running preparation. Cancel it and drain its planner callbacks before the
// next user of this planner starts. The planner answers a cancel within one
// RRT, shortcut or IK iteration (TOPP-RA, Cartesian planning and a scene
// rebuild finish first) and stays warm (OD-603), so a Stop's planning starts
// after that answer, never after a worker restart.
std::shared_ptr<ExecutionKernel::SpeculativeMotion> ExecutionKernel::take_speculative_motion(
    std::unique_lock<std::mutex>& lifecycle, std::optional<std::uint64_t> id) {
  std::shared_ptr<SpeculativeMotion> slot;
  bool compatible = false;
  {
    std::lock_guard lock(speculative_mutex_);
    slot = std::move(speculative_);
    if (slot && slot->armed) (void)slot->armed->Fence();
    compatible = slot && slot->id == id && slot->ready &&
                 (!slot->predecessor || slot->predecessor == last_completed_execution_id_);
  }
#ifdef MANYFORGE_QUALIFICATION_TIMING
  if (withdrawing_trace)
    MF_TIMING(StopWithdraw, withdrawing_trace, slot ? slot->planning_trace : 0,
              speculative_worker_active_, compatible);
#endif
  if (speculative_worker_active_) {
    ++speculative_retirement_waiters_;
    lifecycle.unlock();
    if (slot && !compatible) slot->cancellation.request_stop();
    lifecycle.lock();
    lifecycle_worker_retirement_cv_.wait(lifecycle, [this] { return !speculative_worker_active_; });
    --speculative_retirement_waiters_;
  }
  return compatible ? slot : nullptr;
}

static Result<ProgramFrameResolutionContextDTO> capture_motion_references(
    const ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& inventory,
    IObservedRobotStateProvider& observed, IReferencePoseResolver& resolver,
    std::int64_t capture_time_ns) {
  auto observed_publication = observed.addressed_publication(
      request.binding.control_binding_id, request.binding.control_binding_revision);
  if (!observed_publication.ok()) {
    return Result<ProgramFrameResolutionContextDTO>::Err(observed_publication.error());
  }
  auto controlled_start =
      controlled_state_for_publication(request, observed_publication.value(), capture_time_ns);
  if (!controlled_start.ok()) {
    return Result<ProgramFrameResolutionContextDTO>::Err(controlled_start.error());
  }
  std::vector<ReferenceDTO> requested_references;
  if (request.target_reference.has_value()) {
    requested_references.push_back(*request.target_reference);
  }
  if (request.offset_reference.has_value()) {
    requested_references.push_back(*request.offset_reference);
  }
  if (request.goal_frame_reference.has_value()) {
    requested_references.push_back(*request.goal_frame_reference);
  }
  ProgramFrameResolutionCaptureDTO capture{request.binding,
                                           controlled_start.value(),
                                           observed_publication.value(),
                                           inventory.projection_binding,
                                           inventory.logical_scene,
                                           request.runtime_object_bindings,
                                           std::move(requested_references),
                                           capture_time_ns};
  auto captured = resolver.capture_program_frame_resolution_context(capture);
  if (!captured.ok()) {
    return Result<ProgramFrameResolutionContextDTO>::Err(captured.error());
  }
  const auto* resolution_context = &captured.value();
  if (resolution_context->speculative_start || !resolution_context->valid() || resolution_context->binding != capture.binding ||
      resolution_context->start_state != capture.start_state ||
      resolution_context->observed_start_publication != capture.observed_start_publication ||
      resolution_context->projection_binding != capture.projection_binding ||
      resolution_context->logical_scene != capture.logical_scene ||
      resolution_context->runtime_object_bindings != capture.runtime_object_bindings ||
      resolution_context->captured_at_ns != capture.captured_at_ns) {
    return Result<ProgramFrameResolutionContextDTO>::Err(
        MakeError(kErrorExecutionRejected, ErrorReason::program_frame_resolution_context_invalid));
  }
  return captured;
}

static Result<void> resolve_speculative_target(
    ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& inventory,
    IObservedRobotStateProvider& observed, IReferencePoseResolver& resolver,
    IClock& clock, const ControlledStateDTO* predecessor_end) {
  std::optional<ProgramFrameResolutionContextDTO> resolution;
  if (request.target_mode == MotionTargetModeDTO::kRelative || request.goal_frame_reference) {
    auto captured = capture_motion_references(request, inventory, observed, resolver, clock.now());
    if (!captured.ok()) return Result<void>::Err(captured.error());
    resolution.emplace(std::move(captured.value()));
    if (predecessor_end) resolution->speculative_start = *predecessor_end;
  }
  auto resolved = resolve_motion_target(request, resolution ? &*resolution : nullptr, resolver);
  if (!resolved.ok()) return Result<void>::Err(resolved.error());
  request.motion = std::move(resolved.value());
  return Result<void>::Ok();
}

// OD-671: a goal whose resolution uses a frame (target, offset, goal frame).
static bool has_frame_reference(const ExecuteRequestDTO& request) noexcept {
  return request.target_reference || request.offset_reference || request.goal_frame_reference;
}

// OD-671: the same goal within 1e-4 m and 1e-3 rad (joint goals 1e-4 rad).
static bool same_pose(const Pose3DTO& a, const Pose3DTO& b) noexcept {
  const double dx = a.position_m.x_m - b.position_m.x_m;
  const double dy = a.position_m.y_m - b.position_m.y_m;
  const double dz = a.position_m.z_m - b.position_m.z_m;
  const auto& p = a.orientation;
  const auto& q = b.orientation;
  const double dot = std::min(1.0, std::abs(p.x * q.x + p.y * q.y + p.z * q.z + p.w * q.w));
  return std::sqrt(dx * dx + dy * dy + dz * dz) <= 1e-4 && 2.0 * std::acos(dot) <= 1e-3;
}

static bool same_goal(const ResolvedMotionSpecDTO& a, const ResolvedMotionSpecDTO& b) {
  if (a.index() != b.index()) return false;
  if (const auto* joints = std::get_if<ResolvedJointGoalDTO>(&a)) {
    const auto& other = std::get<ResolvedJointGoalDTO>(b);
    if (joints->joint_names != other.joint_names) return false;
    for (std::size_t i = 0; i < joints->positions_rad.size(); ++i)
      if (!(std::abs(joints->positions_rad[i] - other.positions_rad[i]) <= 1e-4)) return false;
    return true;
  }
  if (const auto* pose = std::get_if<PoseGoalDTO>(&a))
    return same_pose(pose->goal, std::get<PoseGoalDTO>(b).goal);
  if (const auto* path = std::get_if<CartesianPathDTO>(&a)) {
    const auto& other = std::get<CartesianPathDTO>(b).waypoints;
    return path->waypoints.size() == other.size() &&
           std::equal(path->waypoints.begin(), path->waypoints.end(), other.begin(), same_pose);
  }
  return a == b;
}

Result<void> ExecutionKernel::PrepareSpeculativeMotion(
    std::uint64_t id, ExecuteRequestDTO request, std::optional<std::uint64_t> predecessor,
    std::optional<SceneRevision> scene, std::stop_token stop, double blend_zone_m,
    bool blend_recheck_goal) try {
  const auto cancelled = [] {
    return Result<void>::Err(MakeError(kErrorExecutionAborted, ErrorReason::motion_preview_cancelled));
  };
  const auto busy = [] {
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::participant_engine_busy));
  };
  // Names the motion this one was to follow, and why it cannot follow it.
  const auto refused = [&predecessor](const ErrorReason reason) {
    link::ErrorDetailsKernelRefusalT details;
    if (predecessor) details.execution_id = std::to_string(*predecessor);
    return Result<void>::Err(MakeError(kErrorExecutionRejected, reason, std::move(details)));
  };
  if (stop.stop_requested()) return cancelled();
  if (!id) return refused(ErrorReason::prepared_motion_authority_mismatch);

  std::unique_lock lifecycle(lifecycle_mutex_);
  if (scheduler_detach_started_.load())
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  if (worker_retirement_in_progress_locked()) return busy();
  if (speculative_worker_active_ || speculative_retirement_waiters_) return busy();
  const auto status = sm_.status();
  std::shared_ptr<PreparedMotionSession> active;
  if (predecessor) {
    {
      std::lock_guard owner_lock(prepared_motion_session_mutex_);
      if (pending_prepared_motion_session_) return busy();
      active = active_prepared_motion_session_;
    }
    if (addressed_stop_fence_execution_id_.load() == *predecessor)
      return refused(ErrorReason::preparation_source_stopping);
    if (!active || status.execution_id != *predecessor || status.fact ||
        status.state != ExecutionState::kExecuting)
      return refused(ErrorReason::preparation_source_ended);
  } else if (status.state != ExecutionState::kIdle || status.fact) {
    return busy();
  }
  auto slot = std::make_shared<SpeculativeMotion>();
  slot->id = id;
  slot->run = request.binding.program_run_id;
  slot->predecessor = predecessor;
  slot->recheck_goal = blend_recheck_goal;
#ifdef MANYFORGE_QUALIFICATION_TIMING
  PlanningTrace planning_trace(slot->planning_trace);
  MF_TIMING(StopSpec, slot->planning_trace, MF_TIMING_ID(this), id, predecessor.value_or(0));
#endif
  {
    std::lock_guard lock(speculative_mutex_);
    if (speculative_) return busy();
    speculative_ = slot;
  }
  speculative_worker_active_ = true;
  lifecycle.unlock();
  struct Registration {
    ExecutionKernel& owner;
    const std::shared_ptr<SpeculativeMotion>& slot;
    ~Registration() {
      {
        std::lock_guard lock(owner.speculative_mutex_);
        if (owner.speculative_ == slot && !slot->ready) owner.speculative_.reset();
      }
      std::lock_guard lock(owner.lifecycle_mutex_);
      owner.speculative_worker_active_ = false;
      owner.lifecycle_worker_retirement_cv_.notify_all();
    }
  } registration{*this, slot};
  std::stop_callback external(stop, [slot] { slot->cancellation.request_stop(); });
  const auto token = slot->cancellation.get_token();
  std::shared_ptr<const PreparedOperationParticipantDTO> source;
  std::uint64_t source_generation{};
  if (active) {
    // A motion counts as executing shortly before its goal is sent, so this
    // request can come first. Wait for the outcome of the send, which the
    // session worker reports on every path (`report_dispatch_outcome`). No
    // kernel lock is held here; a Stop, a discard or the next user of the
    // planner ends the wait through `token`.
    std::unique_lock session_lock(active->mutex);
    (void)active->changed.wait(session_lock, token, [&active] {
      return active->dispatch_gate.load(std::memory_order_acquire) !=
                 PreparedMotionDispatchGate::kCommitted ||
             active->send_outcome_known.load(std::memory_order_acquire);
    });
    const auto now = sm_.status();
    source = active->last_dispatched_participant;
    source_generation = active->backend_execution_generation;
    if (addressed_stop_fence_execution_id_.load() == *predecessor)
      return refused(ErrorReason::preparation_source_stopping);
    // Before the token: a failed source also cancels this preparation
    // (`discard_speculative_successor`), after its fact is recorded.
    if (now.fact && now.fact->kind != ParticipantExecutionFactKind::kComputedCompletion)
      return refused(source ? ErrorReason::preparation_source_ended
                            : ErrorReason::preparation_source_not_sent);
    if (token.stop_requested()) return cancelled();
    if (!source || active->state != ResolvedPreparedMotionExecutionStateDTO::kDispatched)
      return refused(ErrorReason::preparation_source_not_sent);
    if (active->execution_id != *predecessor ||
        source->program_run_id != request.binding.program_run_id ||
        source->resources != request.binding.resources ||
        source->controllable_component_id != request.binding.controllable_component_id)
      return refused(ErrorReason::prepared_motion_authority_mismatch);
  } else if (token.stop_requested()) {
    return cancelled();
  }
  if (auto error = collision_validation_admission_error()) return Result<void>::Err(std::move(*error));
  auto retained = retain_current_scene_snapshot_lease_inventory(
      0U, "prepare_" + std::string(request.binding.controllable_component_id.value()) +
              "_" + std::to_string(id));
  if (!retained.ok()) return Result<void>::Err(retained.error());
  auto& inventory = retained.value().mutable_inventory();
  const auto revision = inventory.projection_binding.projection_revision;
  if (scene && revision.scene_revision != *scene)
    return Result<void>::Err(MakeError(ErrorCode::kSceneChangedDuringValidation,
                                       ErrorReason::planning_scene_synchronization_raced));
  if (revision.retained_bundle_id != request.binding.retained_bundle_id ||
      revision.graph_revision != request.binding.graph_revision)
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::planner_projection_binding_invalid));
  RobotStateDTO start;
  if (source) {
    const auto* motion = std::get_if<PreparedMotionExecutionDTO>(&source->payload);
    if (!motion || motion->trajectory.waypoints.empty())
      return refused(ErrorReason::prepared_motion_authority_mismatch);
    const auto& end = motion->trajectory.waypoints.back();
    start = RobotStateDTO{motion->trajectory.joint_names, end.positions_rad, end.velocities_rad_s};
  } else {
    auto current = observed_state_.current_state(clock_.now());
    if (!current.ok()) return Result<void>::Err(current.error());
    start = std::move(current.value());
  }
  auto controlled = controlled_state_for_binding(request, start);
  if (!controlled.ok()) return Result<void>::Err(controlled.error());
  auto rules = install_contact_rules(request.collision_rules, *cell_collision_rules(), inventory);
  if (!rules.ok()) return Result<void>::Err(rules.error());
  auto resolved = resolve_speculative_target(request, inventory, observed_state_,
                                             reference_resolver_, clock_, source ? &controlled.value() : nullptr);
  if (!resolved.ok()) return resolved;
  auto contacts = discover_dynamic_carried_start_contacts(inventory, start, 0U);
  if (!contacts.ok()) return Result<void>::Err(contacts.error());
  request.dynamically_discovered_start_contact_count = contacts.value();
  install_collision_clearance(std::move(rules.value()), inventory, start, 0U);
  auto validation = std::make_shared<CollisionCancellationToken>();
  std::stop_callback cancel(token, [validation] {
    validation->request_cancel("motion_preview_cancelled");
  });
  PlanningStop planning(*this, token);
  if (token.stop_requested()) return cancelled();
  // No speculative deadline. The ordinary Start owns its independent budget.
  auto computed = compute_validated_motion_plan(
      request, inventory, start, 0U, clock_.now(),
      std::nullopt, token, planning.token(), validation);
  if (!computed.ok()) return Result<void>::Err(computed.error());
  PreparedJoinResult join_miss{};
  std::unique_ptr<JoinedPath> joined;
  if (source && std::isfinite(blend_zone_m) && blend_zone_m > 0.0 && !token.stop_requested()) {
    try {
      joined = prepare_joined_path(std::get<PreparedMotionExecutionDTO>(source->payload),
                                   source_generation, request, computed.value(), inventory,
                                   blend_zone_m, planning.token(), validation, join_miss);
    } catch (const std::exception&) {
      // The optional connector failed. Standalone B already passed validation.
    }
  }
  PreviewedTrajectory product{trajectory_cache_intent_identity(request), revision,
                             std::move(*computed.value().planning.result.trajectory), 0U};
  {
    std::lock_guard lock(speculative_mutex_);
    if (speculative_ != slot || token.stop_requested()) return cancelled();
    slot->ready.emplace(std::move(product));
    slot->join_miss = join_miss;
    slot->joined = std::move(joined);
  }
  return Result<void>::Ok();
} catch (const std::exception& error) {
  return Result<void>::Err(
      caught_exception_error(kErrorPlanningFailed, ErrorReason::motion_preview_exception, error));
} catch (...) {
  return Result<void>::Err(
      caught_non_std_exception_error(kErrorPlanningFailed, ErrorReason::motion_preview_exception));
}

Result<MotionPreviewResultDTO> ExecutionKernel::preview_motion(
    ExecuteRequestDTO request, CollisionWorldLeaseInventory projection_inventory,
    RobotStateDTO start_state, const std::uint32_t planning_attempt_index,
    const std::stop_token caller_stop_token,
    std::optional<MotionPathPreview>* path_preview) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<MotionPreviewResultDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  if (path_preview != nullptr) path_preview->reset();
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
  take_speculative_motion(lifecycle_lock);
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<MotionPreviewResultDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  // Exclusive planner access stays with lifecycle_mutex_; a waiting Stop,
  // Reset or recovery cancels this advisory preview instead of waiting for
  // its planning to finish or time out. Register before reading the waiter
  // count so either side observes the other.
  std::stop_source preview_cancellation;
  {
    std::lock_guard lock(preview_cancellation_mutex_);
    active_preview_cancellation_ = preview_cancellation;
  }
  struct ActivePreviewRegistration final {
    ExecutionKernel& owner;
    ~ActivePreviewRegistration() {
      std::lock_guard lock(owner.preview_cancellation_mutex_);
      owner.active_preview_cancellation_.reset();
    }
  } active_preview_registration{*this};
  std::stop_callback caller_cancellation(
      caller_stop_token, [&preview_cancellation]() { preview_cancellation.request_stop(); });
  if (lifecycle_preemption_waiters_.load(std::memory_order_seq_cst) != 0U) {
    preview_cancellation.request_stop();
  }
  const auto stop_token = preview_cancellation.get_token();
  const auto reject = [](const ErrorCode code, const ErrorReason reason) {
    return Result<MotionPreviewResultDTO>::Err(MakeError(code, reason));
  };
  if (const auto status = sm_.status();
      (status.state != ExecutionState::kIdle || status.fact.has_value()) &&
      !failed_preparation_settled_locked()) {
    return reject(ErrorCode::kExecutionRejected, ErrorReason::motion_preview_participant_not_idle);
  }
  if (auto admission_error = collision_validation_admission_error(); admission_error.has_value()) {
    return Result<MotionPreviewResultDTO>::Err(std::move(*admission_error));
  }
  if (!std::isfinite(request.timeouts.planning_timeout_s) ||
      request.timeouts.planning_timeout_s <= 0.0) {
    return reject(ErrorCode::kInvalidRequest, ErrorReason::motion_preview_planning_timeout_invalid);
  }
  if (request.target_mode != MotionTargetModeDTO::kAbsolute ||
      request.target_reference.has_value() || request.offset_reference.has_value() ||
      request.goal_frame_reference.has_value()) {
    return reject(ErrorCode::kInvalidRequest, ErrorReason::motion_preview_target_not_resolved);
  }
  if (!projection_inventory.projection_binding.valid() || !projection_inventory.logical_scene ||
      !projection_inventory.logical_scene->locally_valid() || !projection_inventory.bundle.world ||
      !projection_inventory.bundle.policy.has_value() ||
      projection_inventory.logical_scene->revision !=
          projection_inventory.projection_binding.projection_revision.scene_revision ||
      projection_inventory.projection_binding.projection_revision.retained_bundle_id !=
          request.binding.retained_bundle_id ||
      projection_inventory.projection_binding.projection_revision.graph_revision !=
          request.binding.graph_revision) {
    return reject(ErrorCode::kExecutionRejected, ErrorReason::motion_preview_projection_invalid);
  }
  if (auto controlled = controlled_state_for_binding(request, start_state); !controlled.ok()) {
    return Result<MotionPreviewResultDTO>::Err(controlled.error());
  }
  if (stop_token.stop_requested()) {
    return reject(ErrorCode::kExecutionAborted, ErrorReason::motion_preview_cancelled);
  }

  auto rule_margins =
      install_contact_rules(request.collision_rules, *cell_collision_rules(), projection_inventory);
  if (!rule_margins.ok()) {
    return Result<MotionPreviewResultDTO>::Err(rule_margins.error());
  }
  auto dynamic_contacts =
      discover_dynamic_carried_start_contacts(projection_inventory, start_state, 0U);
  if (!dynamic_contacts.ok()) {
    return Result<MotionPreviewResultDTO>::Err(dynamic_contacts.error());
  }
  request.dynamically_discovered_start_contact_count = dynamic_contacts.value();
  install_collision_clearance(std::move(rule_margins.value()), projection_inventory, start_state,
                              0U);

  PlanningStop planning(*this, stop_token);
  const auto planning_start_ns = clock_.now();
  const auto planning_timeout_ns =
      static_cast<std::int64_t>(request.timeouts.planning_timeout_s * 1.0e9);
  const auto planning_timeout_handle = schedule_scoped_deadline_if_attached(
      planning_start_ns + planning_timeout_ns, [this, stop = planning.source()]() mutable {
        EngineTimerScope timer_scope(this);
        stop.request_stop();
      },
      SchedulerPriority::Monitoring);
  if (!planning_timeout_handle)
    return Result<MotionPreviewResultDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  struct ScheduleCancelGuard final {
    ExecutionKernel& owner;
    ScheduleHandle handle;
    ~ScheduleCancelGuard() { owner.cancel_scoped_deadline_if_attached(handle); }
  } timeout_guard{*this, *planning_timeout_handle};

  try {
    std::optional<MotionPathPreview> candidate_path;
    auto computed = compute_validated_motion_plan(
        request, projection_inventory, start_state, planning_attempt_index,
        planning_start_ns, planning_timeout_ns, stop_token, planning.token(), {}, nullptr,
        std::nullopt,
        path_preview != nullptr ? &candidate_path : nullptr);
    if (!computed.ok()) {
      if (path_preview != nullptr) *path_preview = std::move(candidate_path);
      return Result<MotionPreviewResultDTO>::Err(computed.error());
    }
    auto trajectory = std::move(*computed.value().planning.result.trajectory);
    auto validated = std::move(computed.value().validation);

    RobotStateDTO final_state = start_state;
    if (!trajectory.waypoints.empty()) {
      const auto& final_waypoint = trajectory.waypoints.back();
      final_state = RobotStateDTO{trajectory.joint_names, final_waypoint.positions_rad,
                                  final_waypoint.velocities_rad_s};
    }
    auto final_controlled_state = controlled_state_for_binding(request, final_state);
    if (!final_controlled_state.ok()) {
      return Result<MotionPreviewResultDTO>::Err(final_controlled_state.error());
    }
    auto final_tcp_pose = kinematics_.forward_kinematics(
        FkRequestDTO{final_state, compiled_frame_name(request.binding.tcp_frame),
                     compiled_frame_name(request.binding.base_frame)});
    if (!final_tcp_pose.ok()) {
      return Result<MotionPreviewResultDTO>::Err(final_tcp_pose.error());
    }
    if (path_preview != nullptr) *path_preview = std::move(candidate_path);
    // W12 (OD-470 (az)): the robot's one previewed-trajectory slot; a newer
    // preview replaces it. Under lifecycle_mutex_, as the submit that reads it.
    previewed_trajectory_ = PreviewedTrajectory{
        trajectory_cache_intent_identity(request),
        projection_inventory.projection_binding.projection_revision, trajectory,
        planning_attempt_index};
    return Result<MotionPreviewResultDTO>::Ok(MotionPreviewResultDTO{
        std::move(trajectory), std::move(start_state), std::move(final_state),
        std::move(final_controlled_state.value()), std::move(final_tcp_pose.value()),
        projection_inventory.projection_binding, validated.collision_world_revision,
        validated.dynamically_discovered_start_contact_count});
  } catch (const std::exception& error) {
    if (path_preview != nullptr) path_preview->reset();
    return Result<MotionPreviewResultDTO>::Err(
        caught_exception_error(kErrorPlanningFailed, ErrorReason::motion_preview_exception, error));
  } catch (...) {
    if (path_preview != nullptr) path_preview->reset();
    return Result<MotionPreviewResultDTO>::Err(
        caught_non_std_exception_error(kErrorPlanningFailed, ErrorReason::motion_preview_exception));
  }
}

Result<std::uint64_t> ExecutionKernel::PrepareMotion(
    ResolvedPreparedMotionExecutionRequestDTO request) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const auto& binding = request.binding.value();
  const auto& resolved = request.execution_request.binding;
  if (request.operation_revision.value() == 0U || !resolved.operation_id.nonzero() ||
      !resolved.participant_id.nonzero() || !resolved.controller_goal_id.nonzero() ||
      resolved.program_revision != binding.program_revision ||
      resolved.program_binding_id != binding.program_binding_id ||
      resolved.retained_bundle_id != binding.retained_bundle_id ||
      resolved.graph_revision != binding.graph_revision ||
      resolved.controllable_component_id != binding.controllable_component_id ||
      resolved.command_target_id != binding.command_target_id ||
      resolved.capability_id != binding.capability_id) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::prepared_motion_authority_mismatch));
  }
  // OD-235: the plans are taken as handed over. The addressed Kernel built
  // them from these referents in the same admission; a caller that hands over
  // a retained preparation verifies its plans before it calls (take-over).
  if (request.ordinary_stop_plan->operation_id != resolved.operation_id ||
      request.ordinary_stop_plan->operation_revision != request.operation_revision ||
      request.ordinary_stop_plan->participant_id != resolved.participant_id ||
      request.ordinary_stop_plan->program_run_id != resolved.program_run_id) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::ordinary_stop_plan_identity_mismatch));
  }
  if (request.fault_stop_plan &&
      ((*request.fault_stop_plan)->operation_id != resolved.operation_id ||
       (*request.fault_stop_plan)->operation_revision != request.operation_revision ||
       (*request.fault_stop_plan)->participant_id != resolved.participant_id ||
       (*request.fault_stop_plan)->program_run_id != resolved.program_run_id ||
       (*request.fault_stop_plan)->participant_stop_profile_purpose !=
           ParticipantStopProfilePurposeDTO::kFault ||
       (*request.fault_stop_plan)->motion_interrupt_scope_id.has_value())) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::fault_stop_plan_identity_mismatch));
  }

  if (request.replacement && request.replacement->spring_return &&
      request.replacement->spring_return->abandoned_preparation_id != 0U)
    return prepare_spring_motion_attachment(std::move(request));

  std::shared_ptr<PreparedMotionSession> session;
  try {
    session = std::make_shared<PreparedMotionSession>(std::move(request));
  } catch (...) {
    return Result<std::uint64_t>::Err(
        MakeError(kErrorInternalError, ErrorReason::prepared_motion_session_allocation_failed));
  }
  if (session->authority.replacement) return prepare_motion_replacement(std::move(session));
  // OD-420 (A): the before-planning scene latch is the preparation's first
  // step, with no lock held (the Manager round trip never runs under
  // `lifecycle_mutex_` or another lock); planning uses its revision. A latch
  // refusal (`scene_runtime_pose_observation_missing`, ...) is this Prepare's
  // failure, so after `accepted` it is the motion's result.
  const auto& execution = session->authority.execution_request;
  // The runner latched only the normalized direct target/offset references
  // of a Program motion. The Manager now applies that same scoped policy on
  // the queued Prepare line, before the existing before-planning latch.
  std::vector<SceneResourceId> resources;
  if (execution.action_span && execution.action_span->action_source == ActionSource::kProgramNode) {
    for (const auto* reference : {&execution.target_reference, &execution.offset_reference})
      if (*reference && (*reference)->type == ReferenceDTO::Type::kSceneResource)
        if (const auto* id = std::get_if<SceneResourceId>(&(*reference)->id); id && !id->empty())
          resources.push_back(*id);
    std::sort(resources.begin(), resources.end());
    resources.erase(std::unique(resources.begin(), resources.end()), resources.end());
  }
  auto latched_scene = synchronize_scene_before_planning(resources);
  if (!latched_scene.ok()) return Result<std::uint64_t>::Err(latched_scene.error());
  // Keep the owner stable while evaluating the request reference. Function
  // argument evaluation order must not allow moving `session` before the
  // request argument is formed.
  return execute_impl(session->authority.execution_request, session,
                      std::move(latched_scene.value()));
}

Result<void> ExecutionKernel::qualify_spring_motion_replacement(
    ResolvedPreparedMotionExecutionRequestDTO& candidate, const PreparedMotionSession& source) {
  const auto refuse = [](const ErrorReason reason) {
    return Result<void>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  auto& context = *candidate.replacement;
  if (!context.spring_return || !context.spring_return->stage || !context.spring_return->point ||
      !source.last_dispatched_participant || source.backend_execution_generation == 0U ||
      source.state != ResolvedPreparedMotionExecutionStateDTO::kDispatched)
    return refuse(ErrorReason::spring_return_source_unavailable);
  const auto& stage = *context.spring_return->stage;
  const auto& point = *context.spring_return->point;
  const auto& binding = source.authority.execution_request.binding;
  const auto* motion =
      std::get_if<PreparedMotionExecutionDTO>(&source.last_dispatched_participant->payload);
  const auto status = sm_.status();
  if (!motion || stage.stage_index != 0U ||
      stage.operation_id != binding.operation_id ||
      stage.participant_id != binding.participant_id ||
      stage.controller_goal_id != binding.controller_goal_id ||
      stage.control_binding_id != binding.control_binding_id ||
      stage.control_binding_revision != binding.control_binding_revision ||
      !source.last_dispatched_participant->controller().ordinary_stop_plan.matches(
          stage.participant_stop_plan) ||
      point.source_goal !=
          binding.controller_goal_id ||
      point.binding_epoch != point.trip.binding_epoch ||
      status.execution_id != source.execution_id ||
      addressed_stop_fence_execution_id_.load(std::memory_order_acquire) != source.execution_id ||
      (!status.fact && status.state != ExecutionState::kExecuting &&
       status.state != ExecutionState::kStopping))
    return refuse(ErrorReason::spring_return_source_identity_mismatch);
  if (status.fact &&
      (status.fact->kind != ParticipantExecutionFactKind::kPreemptedByAddressedStop ||
       status.fact->effect != ParticipantEffectKnowledge::kEffectSettled))
    return refuse(ErrorReason::spring_return_source_effects_unqualified);
  const auto& initial = point.initial;
  const auto& rest = initial.spring_back_return_point;
  const auto joints = motion->trajectory.joint_names.size();
  if (initial.joint_names != motion->trajectory.joint_names || joints == 0U ||
      rest.positions_rad.size() != joints || rest.velocities_rad_s.size() != joints ||
      rest.accelerations_rad_s2.size() != joints || rest.time_from_start_s != 0.0 ||
      !std::isfinite(initial.command_path_time_s) || !point.canonical_return_path_time_s ||
      !std::isfinite(*point.canonical_return_path_time_s) ||
      *point.canonical_return_path_time_s < 0.0 || motion->trajectory.waypoints.empty() ||
      *point.canonical_return_path_time_s > motion->trajectory.waypoints.back().time_from_start_s ||
      !std::isfinite(initial.runtime_velocity_scale_at_trip) ||
      initial.runtime_velocity_scale_at_trip <= 0.0 ||
      initial.runtime_velocity_scale_at_trip > 1.0 || !std::isfinite(initial.path_time_rate) ||
      initial.path_time_rate <= 0.0 ||
      !std::all_of(rest.positions_rad.begin(), rest.positions_rad.end(),
                   [](double q) { return std::isfinite(q); }) ||
      !std::all_of(rest.velocities_rad_s.begin(), rest.velocities_rad_s.end(),
                   [](double v) { return v == 0.0; }) ||
      !std::all_of(rest.accelerations_rad_s2.begin(), rest.accelerations_rad_s2.end(),
                   [](double a) { return a == 0.0; }))
    return refuse(ErrorReason::spring_return_point_invalid);
  context.source = PreparedMotionReplacementSourceDTO{
      source.execution_id,
      source.backend_execution_generation,
      point.source_goal,
      point.binding_epoch,
      source.last_dispatched_participant->prepared_contract_digest,
      point.trip,
      {},
      0};
  return Result<void>::Ok();
}

Result<void> ExecutionKernel::compute_spring_motion_replacement(
    const std::stop_token stop_token, const std::shared_ptr<PreparedMotionSession>& session) {
  const auto refuse = [](const ErrorReason reason) {
    return Result<void>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  // Attachment is installed before this one shared task starts and is retained
  // until the task is joined; physical session fields stay untouched.
  auto* attached = session->spring_cold_product ? &*session->spring_cold_product : nullptr;
  const auto& authority = attached ? attached->authority : session->authority;
  const auto execution_id = attached ? attached->reserved_execution_id : session->execution_id;
  const auto& context = *authority.replacement;
  if (!context.spring_return || !context.spring_return->point || !context.spring_return->stage)
    return refuse(ErrorReason::spring_return_context_missing);
  const auto& initial = context.spring_return->point->initial;
  auto staged = std::make_unique<ActiveMotionExecution>(authority.execution_request);
  staged->execution_id = execution_id;
  auto& request = staged->request;
  if (request.target_mode != MotionTargetModeDTO::kAbsolute || request.target_reference ||
      request.offset_reference || request.goal_frame_reference)
    return refuse(ErrorReason::spring_return_target_not_resolved);
  auto resolved = resolve_motion_target(request, nullptr, reference_resolver_);
  if (!resolved.ok()) return Result<void>::Err(resolved.error());
  request.motion = std::move(resolved.value());
  RobotStateDTO rest{initial.joint_names, initial.spring_back_return_point.positions_rad,
                     initial.spring_back_return_point.velocities_rad_s};
  auto start = controlled_state_for_binding(request, rest);
  if (!start.ok()) return Result<void>::Err(start.error());
  auto retained = retain_current_scene_snapshot_lease_inventory(execution_id, request.move_id);
  if (!retained.ok()) return Result<void>::Err(retained.error());
  staged->retained_scene = std::move(retained.value());
  staged->retained_scene.capture_cell_rules(cell_collision_rules());
  auto& inventory = staged->retained_scene.mutable_inventory();
  if (inventory.projection_binding.projection_revision.retained_bundle_id !=
          request.binding.retained_bundle_id ||
      inventory.projection_binding.projection_revision.graph_revision !=
          request.binding.graph_revision)
    return refuse(ErrorReason::spring_return_projection_mismatch);
  if (auto admission = collision_validation_admission_error()) return Result<void>::Err(*admission);
  // Contact and release rules only: this path keeps clearance 0.
  auto rules = install_contact_rules(request.collision_rules, *staged->retained_scene.cell_rules(), inventory);
  if (!rules.ok()) return Result<void>::Err(rules.error());
  if (clock_.now() >= session->preparation_deadline_ns || stop_token.stop_requested())
    return refuse(ErrorReason::spring_return_preparation_budget_expired);
  std::stop_callback cancellation(stop_token, [session] {
    session->replacement_validation_cancellation->request_cancel("spring_return_cancelled");
  });
  PlanningStop planning(*this, stop_token);
  const auto deadline = schedule_scoped_deadline_if_attached(
      session->preparation_deadline_ns,
      [this, session, cancellation = session->replacement_validation_cancellation,
       stop = planning.source()]() mutable {
        EngineTimerScope timer_scope(this);
        std::lock_guard lock(session->mutex);
        if (session->replacement_validation_cancellation != cancellation ||
            session->preparation_completed)
          return;
        cancellation->request_cancel("spring_return_budget_expired");
        stop.request_stop();
      },
      SchedulerPriority::Monitoring);
  if (!deadline) return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  struct DeadlineGuard {
    ExecutionKernel& owner;
    ScheduleHandle handle;
    ~DeadlineGuard() { owner.cancel_scoped_deadline_if_attached(handle); }
  } guard{*this, *deadline};
  const auto remaining_ns = session->preparation_deadline_ns - clock_.now();
  if (remaining_ns <= 0 || stop_token.stop_requested())
    return refuse(ErrorReason::spring_return_preparation_budget_expired);
  // Bound the actual candidate's PlanRequest without rewriting the authored
  // execution request. The successor's existing full-B start and outer
  // watchdog remain the cancellation/containment authority.
  auto candidate_request = request;
  candidate_request.timeouts.planning_timeout_s =
      std::min(request.timeouts.planning_timeout_s, static_cast<double>(remaining_ns) / 1.0e9);
  auto computed = compute_validated_motion_plan(
      candidate_request, inventory, rest, 0U, session->preparation_started_ns,
      context.preparation_budget_ns, stop_token, planning.token(),
      session->replacement_validation_cancellation);
  if (!computed.ok()) return Result<void>::Err(computed.error());
  if (clock_.now() >= session->preparation_deadline_ns || stop_token.stop_requested())
    return refuse(ErrorReason::spring_return_preparation_budget_expired);
  auto& trajectory = *computed.value().planning.result.trajectory;
  resolve_motion_execution_timeout(request, trajectory);
  const auto& validation = computed.value().validation;
  PreparedMotionValidationEvidenceDTO evidence{
      config_.validation_revision, validation.noncollision_result,
      validation.collision_world_revision, validation.collision_policy_revision,
      validation.collision_decision};
  auto product = assemble_prepared_motion_participant(authority, request, trajectory,
                                                      computed.value().planning.request,
                                                      computed.value().planning.result, evidence);
  if (!product.ok()) return Result<void>::Err(product.error());
  auto collision_curve = std::make_shared<const TrajectoryDTO>(
      std::move(computed.value().validation.collision_trajectory));
  std::lock_guard lock(session->mutex);
  if (session->cancel_requested || (attached && attached->cancelled) || stop_token.stop_requested())
    return refuse(ErrorReason::spring_return_cancelled);
  if (clock_.now() >= session->preparation_deadline_ns)
    return refuse(ErrorReason::spring_return_preparation_budget_expired);
  if (attached) {
    attached->participant = std::move(product.value());
    attached->execution = std::move(staged);
    attached->collision_trajectory = std::move(collision_curve);
    attached->state = ResolvedPreparedMotionExecutionStateDTO::kColdPrepared;
  } else {
    session->participant = std::move(product.value());
    session->replacement_execution = std::move(staged);
    session->replacement_collision_trajectory = std::move(collision_curve);
    session->state = ResolvedPreparedMotionExecutionStateDTO::kColdPrepared;
  }
  return Result<void>::Ok();
}

Result<bool> ExecutionKernel::PrepareColdMotionAfterStop(const std::uint64_t candidate_id,
                                                         const ParticipantStopOutcomeDTO& incumbent) {
#ifdef MANYFORGE_QUALIFICATION_TIMING
  StopWithdrawal withdrawal(this, 3, candidate_id);
#endif
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<bool>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  std::unique_lock lifecycle_lock(lifecycle_mutex_);
  take_speculative_motion(lifecycle_lock);
#ifdef MANYFORGE_QUALIFICATION_TIMING
  withdrawal.finish();
#endif
  if (worker_retirement_in_progress_locked())
    return Result<bool>::Ok(false);
  // An event may be delivered on the preparation thread itself. Existing
  // reconciliation retries the read; never join that same thread here.
  if (replacement_preparation_thread_.joinable() &&
      replacement_preparation_thread_.get_id() == std::this_thread::get_id())
    return Result<bool>::Ok(false);
  std::shared_ptr<PreparedMotionSession> candidate;
  std::shared_ptr<PreparedMotionSession> source;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    candidate = pending_prepared_motion_session_;
    source = active_prepared_motion_session_;
  }
  if (!candidate && source && source->execution_id == candidate_id) {
    std::lock_guard lock(source->mutex);
    // Exact repeat: the successor was already activated by this event.
    if (source->spring_activation_stop_event == incumbent.stop_event_id)
      return Result<bool>::Ok(true);
  }
  const auto refuse = [](const ErrorReason reason) {
    return Result<bool>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  if (!candidate || !source || candidate->execution_id != candidate_id)
    return refuse(ErrorReason::spring_return_candidate_stale);
  std::optional<ExecuteRequestDTO> request;
  {
    std::lock_guard lock(candidate->mutex);
    if (!candidate->authority.replacement || !candidate->authority.replacement->spring_return ||
        !candidate->authority.replacement->spring_return->stage ||
        !candidate->authority.replacement->spring_return->point || candidate->cancel_requested)
      return refuse(ErrorReason::spring_return_context_missing);
    if (candidate->state != ResolvedPreparedMotionExecutionStateDTO::kColdPrepared ||
        !candidate->preparation_completed)
      return Result<bool>::Ok(false);
    if (!candidate->participant || !candidate->replacement_execution ||
        candidate->backend_prepare_result)
      return refuse(ErrorReason::spring_return_cold_product_unavailable);
    const auto& stage = *candidate->authority.replacement->spring_return->stage;
    const auto& captured = candidate->authority.replacement->source;
    const auto status = sm_.status();
    const auto* local =
        addressed_participant_stop_settlement_ ? &*addressed_participant_stop_settlement_ : nullptr;
    // The incumbent's attempt started by the spring stage's own event ended
    // contained at its first (spring) stage, not escalated.
    if (incumbent.stop_event_id != stage.stop_event_id ||
        incumbent.phase != StopPhase::kStopped || incumbent.escalated ||
        incumbent.mode != StopMode::kSpringReturn ||
        incumbent.containing_stage != stage.stage_index || !local ||
        local->execution_id != captured.execution_id ||
        local->stop_event_id != incumbent.stop_event_id ||
        status.execution_id != captured.execution_id ||
        recovery_execution_state_locked(status) != ExecutionState::kStopped || !status.fact ||
        status.fact->kind != ParticipantExecutionFactKind::kPreemptedByAddressedStop ||
        status.fact->effect != ParticipantEffectKnowledge::kEffectSettled)
      return refuse(ErrorReason::spring_return_stop_not_settled);
    // The containing stage the owner settled with is this exact spring stage,
    // dispatched and succeeded in the spring-back hold mode.
    const auto& contained = addressed_stop_containment_;
    const bool returned =
        contained.has_value() && contained->request == stage &&
        contained->outcome == ParticipantStopStageOutcomeDTO::kSucceeded &&
        contained->attempt_disposition == StopStageAttemptDispositionDTO::kDispatched &&
        !contained->error &&
        contained->actual_provider_contract_mode == MotionControlledStopMode::kSpringBackHold;
    if (!returned) return refuse(ErrorReason::spring_return_not_the_completed_stage);
    std::lock_guard source_lock(source->mutex);
    if (source->execution_id != captured.execution_id ||
        source->backend_execution_generation != captured.execution_generation ||
        !source->last_dispatched_participant ||
        source->last_dispatched_participant->prepared_contract_digest !=
            captured.prepared_contract_digest)
      return refuse(ErrorReason::spring_return_source_stale);
    request = candidate->replacement_execution->request;
    candidate->spring_activation_stop_event = incumbent.stop_event_id;
  }
  // execute_impl retains ordinary admission and dispatch gates; its spring-only
  // reuse branch preserves this exact sealed product, projection and identity.
  lifecycle_lock.unlock();
  // OD-420 (A): the latch with no lock held, before execute_impl.
  auto latched_scene = synchronize_scene_before_planning();
  const auto activated =
      latched_scene.ok()
          ? execute_impl(*request, candidate, std::move(latched_scene.value()))
          : Result<std::uint64_t>::Err(latched_scene.error());
  if (!activated.ok()) {
    std::lock_guard lock(candidate->mutex);
    candidate->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
    candidate->error = activated.error();
    return Result<bool>::Err(activated.error());
  }
  return activated.value() == candidate_id ? Result<bool>::Ok(true)
                                           : refuse(ErrorReason::spring_return_candidate_identity_changed);
}
Result<std::uint64_t> ExecutionKernel::prepare_motion_replacement(
    std::shared_ptr<PreparedMotionSession> session) {
#ifdef MANYFORGE_QUALIFICATION_TIMING
  StopWithdrawal withdrawal(this, 1, session->authority.replacement->source.execution_id);
#endif
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const auto reject = [](const ErrorReason reason) {
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  std::unique_lock lifecycle_lock(lifecycle_mutex_);
  const auto& context = *session->authority.replacement;
  if (!context.blend_token) take_speculative_motion(lifecycle_lock);
#ifdef MANYFORGE_QUALIFICATION_TIMING
  withdrawal.finish(static_cast<bool>(context.blend_token));
  session->planning_trace = withdrawal.trace;
#endif
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  if (worker_retirement_in_progress_locked())
    return reject(ErrorReason::worker_retirement_in_progress);
  if ((context.blend_token ? (context.spring_return || context.planning_budget_ns ||
                              context.preparation_budget_ns != 0 || !session->authority.prepared_request_id)
                           : context.preparation_budget_ns <= 0) || session->authority.continuation ||
      (context.planning_budget_ns &&
       (*context.planning_budget_ns <= 0 ||
        *context.planning_budget_ns >= context.preparation_budget_ns)))
    return reject(ErrorReason::motion_replacement_context_invalid);
  const auto& timeouts = session->authority.execution_request.timeouts;
  const double maximum_timeout_s =
      static_cast<double>(std::numeric_limits<std::int64_t>::max()) / 1e9;
  if (!std::isfinite(timeouts.execution_timeout_s) || timeouts.execution_timeout_s <= 0.0 ||
      timeouts.execution_timeout_s >= maximum_timeout_s ||
      (timeouts.zero_speed_hold_timeout_s &&
       (!std::isfinite(*timeouts.zero_speed_hold_timeout_s) ||
        *timeouts.zero_speed_hold_timeout_s <= 0.0 ||
        *timeouts.zero_speed_hold_timeout_s >= maximum_timeout_s)))
    return reject(ErrorReason::motion_replacement_timeout_invalid);
  std::shared_ptr<PreparedMotionSession> source;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    source = active_prepared_motion_session_;
    if (pending_prepared_motion_session_) return reject(ErrorReason::motion_replacement_already_pending);
  }
  if (!source) return reject(ErrorReason::motion_replacement_source_missing);
  {
    std::lock_guard lock(source->mutex);
    const auto status = sm_.status();
    const auto& incoming = session->authority.execution_request;
    const auto& incumbent = source->authority.execution_request;
    if (context.spring_return) {
      const auto qualified = qualify_spring_motion_replacement(session->authority, *source);
      if (!qualified.ok()) return Result<std::uint64_t>::Err(qualified.error());
    }
    if (!context.spring_return &&
        (source->execution_id != context.source.execution_id ||
         source->backend_execution_generation != context.source.execution_generation ||
         source->state != ResolvedPreparedMotionExecutionStateDTO::kDispatched ||
         !source->last_dispatched_participant ||
         source->last_dispatched_participant->prepared_contract_digest !=
             context.source.prepared_contract_digest ||
         incumbent.binding.controller_goal_id != context.source.goal ||
         status.execution_id != source->execution_id || status.fact ||
         status.state != ExecutionState::kExecuting ||
         addressed_stop_fence_execution_id_.load(std::memory_order_acquire) ==
             source->execution_id))
      return reject(ErrorReason::motion_replacement_source_stale);
    if (!incoming.action_span || !incumbent.action_span ||
        incoming.action_span->action_source != ActionSource::kProgramNode ||
        incumbent.action_span->action_source != ActionSource::kProgramNode ||
        !incoming.binding.program_run_id ||
        incoming.binding.program_run_id != incumbent.binding.program_run_id ||
        incoming.binding.control_binding_id != incumbent.binding.control_binding_id ||
        incoming.binding.control_binding_revision != incumbent.binding.control_binding_revision ||
        incoming.binding.resources != incumbent.binding.resources)
      return reject(ErrorReason::motion_replacement_scope_mismatch);
  }
  if (replacement_preparation_thread_.joinable()) {
    if (replacement_preparation_thread_.get_id() == std::this_thread::get_id())
      return reject(ErrorReason::motion_replacement_computation_retiring);
    replacement_worker_retiring_ = true;
    auto replacement_worker = std::move(replacement_preparation_thread_);
    lifecycle_lock.unlock();
    MANYFORGE_REPLACEMENT_JOIN_TEST_POINT();
    replacement_worker.join();
    lifecycle_lock.lock();
    replacement_worker_retiring_ = false;
    lifecycle_worker_retirement_cv_.notify_all();
    if (scheduler_detach_started_.load(std::memory_order_seq_cst))
      return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
    // Joining is never an admission fence; recheck the incumbent after it.
    if (context.spring_return) {
      std::lock_guard lock(source->mutex);
      const auto qualified = qualify_spring_motion_replacement(session->authority, *source);
      if (!qualified.ok()) return Result<std::uint64_t>::Err(qualified.error());
    }
    const auto status = sm_.status();
    if (!context.spring_return && (status.execution_id != context.source.execution_id ||
                                   status.fact || status.state != ExecutionState::kExecuting))
      return reject(ErrorReason::motion_replacement_source_stale);
  }
  const auto id = next_execution_id_.load(std::memory_order_relaxed);
  if (id == std::numeric_limits<std::uint64_t>::max()) return reject(ErrorReason::execution_id_exhausted);
  if (context.blend_token) {
    if (!SupportsScheduledReplacement() ||
        JoinedPathStatus(*session->authority.prepared_request_id).status != PreparedJoin::kReady)
      return reject(ErrorReason::motion_replacement_source_stale);
    std::lock_guard lock(speculative_mutex_);
    if (!speculative_ || speculative_->id != session->authority.prepared_request_id ||
        speculative_->predecessor != context.source.execution_id ||
        speculative_->run != session->authority.execution_request.binding.program_run_id ||
        !speculative_->ready || !speculative_->joined ||
        speculative_->joined->generation != context.source.execution_generation ||
        context.blend_token->state() != ExecutionDispatchToken::State::kReserved)
      return reject(ErrorReason::motion_replacement_source_stale);
    speculative_->armed = context.blend_token;
    session->blend_product = speculative_;
    session->blend_cut_s = speculative_->joined->cut_s;
    session->blend_prefix_tcp_limit_mps = speculative_->joined->prefix_tcp_limit;
    session->blend_rejoin_s = speculative_->joined->rejoin_s;
    session->prepared_used = true;
  }
  session->execution_id = id;
  session->preparation_started_ns = clock_.now();
  if (session->preparation_started_ns >
      std::numeric_limits<std::int64_t>::max() - context.preparation_budget_ns)
    return reject(ErrorReason::motion_replacement_budget_unrepresentable);
  session->preparation_deadline_ns =
      session->preparation_started_ns + context.preparation_budget_ns;
  session->replacement_validation_cancellation = std::make_shared<CollisionCancellationToken>();
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    if (active_prepared_motion_session_ != source || pending_prepared_motion_session_)
      return reject(ErrorReason::motion_replacement_source_stale);
    next_execution_id_.store(id + 1U, std::memory_order_relaxed);
    pending_prepared_motion_session_ = session;
  }
  const auto launched = launch_motion_replacement_preparation(session);
  if (!launched.ok()) {
    std::lock_guard lock(prepared_motion_session_mutex_);
    if (pending_prepared_motion_session_ == session) pending_prepared_motion_session_.reset();
    return Result<std::uint64_t>::Err(launched.error());
  }
  return Result<std::uint64_t>::Ok(id);
}

Result<std::uint64_t> ExecutionKernel::prepare_spring_motion_attachment(
    ResolvedPreparedMotionExecutionRequestDTO request) {
#ifdef MANYFORGE_QUALIFICATION_TIMING
  StopWithdrawal withdrawal(this, 2, request.replacement->source.execution_id);
#endif
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const auto reject = [](const ErrorReason reason) {
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  std::unique_lock lifecycle_lock(lifecycle_mutex_);
  take_speculative_motion(lifecycle_lock);
#ifdef MANYFORGE_QUALIFICATION_TIMING
  withdrawal.finish();
#endif
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  if (worker_retirement_in_progress_locked())
    return reject(ErrorReason::worker_retirement_in_progress);
  const auto abandoned_id = request.replacement->spring_return->abandoned_preparation_id;
  const auto budget = request.replacement->preparation_budget_ns;
  if (budget <= 0 || request.continuation) return reject(ErrorReason::motion_replacement_context_invalid);
  const auto& timeouts = request.execution_request.timeouts;
  const double maximum_timeout_s =
      static_cast<double>(std::numeric_limits<std::int64_t>::max()) / 1e9;
  if (!std::isfinite(timeouts.execution_timeout_s) || timeouts.execution_timeout_s <= 0.0 ||
      timeouts.execution_timeout_s >= maximum_timeout_s ||
      (timeouts.zero_speed_hold_timeout_s &&
       (!std::isfinite(*timeouts.zero_speed_hold_timeout_s) ||
        *timeouts.zero_speed_hold_timeout_s <= 0.0 ||
        *timeouts.zero_speed_hold_timeout_s >= maximum_timeout_s)))
    return reject(ErrorReason::motion_replacement_timeout_invalid);
  std::shared_ptr<PreparedMotionSession> source;
  std::shared_ptr<PreparedMotionSession> pending;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    source = active_prepared_motion_session_;
    pending = pending_prepared_motion_session_;
  }
  if (!source || !pending) return reject(ErrorReason::spring_return_candidate_stale);
  const auto qualify = [&]() -> Result<void> {
    std::scoped_lock lock(source->mutex, pending->mutex);
    if (pending->execution_id != abandoned_id || !pending->authority.replacement ||
        pending->spring_cold_product || pending->cancel_requested ||
        !pending->preparation_completed || !pending->backend_prepare_result ||
        pending->backend_prepare_result->state != PrepareParticipantResultStateDTO::kPrepared ||
        pending->dispatch_gate.load(std::memory_order_acquire) !=
            PreparedMotionDispatchGate::kCommitted)
      return Result<void>::Err(ErrorCode::kExecutionRejected);
    const auto& old = pending->authority.execution_request;
    const auto& next = request.execution_request;
    const auto& incumbent = source->authority.execution_request;
    auto same_binding = next.binding;
    same_binding.controller_goal_id.generation = old.binding.controller_goal_id.generation;
    if (!next.action_span || !old.action_span || !incumbent.action_span ||
        next.action_span->action_source != ActionSource::kProgramNode ||
        old.action_span->action_source != ActionSource::kProgramNode ||
        incumbent.action_span->action_source != ActionSource::kProgramNode ||
        next.action_span != old.action_span || same_binding != old.binding ||
        request.operation_revision != pending->authority.operation_revision ||
        next.binding.operation_id != old.binding.operation_id ||
        next.binding.participant_id != old.binding.participant_id ||
        !next.binding.program_run_id ||
        next.binding.program_run_id != old.binding.program_run_id ||
        next.binding.program_run_id != incumbent.binding.program_run_id ||
        next.binding.controller_goal_id.participant() !=
            old.binding.controller_goal_id.participant() ||
        old.binding.controller_goal_id.generation == std::numeric_limits<std::uint32_t>::max() ||
        next.binding.controller_goal_id.generation != old.binding.controller_goal_id.generation + 1U ||
        next.binding.control_binding_id != old.binding.control_binding_id ||
        next.binding.control_binding_revision != old.binding.control_binding_revision ||
        next.binding.resources != old.binding.resources ||
        next.binding.control_binding_id != incumbent.binding.control_binding_id ||
        next.binding.control_binding_revision != incumbent.binding.control_binding_revision ||
        next.binding.resources != incumbent.binding.resources)
      return Result<void>::Err(ErrorCode::kInvalidRequest);
    return qualify_spring_motion_replacement(request, *source);
  };
  if (const auto qualified = qualify(); !qualified.ok())
    return Result<std::uint64_t>::Err(qualified.error());
  if (replacement_preparation_thread_.joinable()) {
    if (replacement_preparation_thread_.get_id() == std::this_thread::get_id())
      return reject(ErrorReason::motion_replacement_computation_retiring);
    replacement_worker_retiring_ = true;
    auto replacement_worker = std::move(replacement_preparation_thread_);
    lifecycle_lock.unlock();
    MANYFORGE_REPLACEMENT_JOIN_TEST_POINT();
    replacement_worker.join();
    lifecycle_lock.lock();
    replacement_worker_retiring_ = false;
    lifecycle_worker_retirement_cv_.notify_all();
    if (scheduler_detach_started_.load(std::memory_order_seq_cst))
      return Result<std::uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
    if (const auto qualified = qualify(); !qualified.ok())
      return Result<std::uint64_t>::Err(qualified.error());
  }
  const auto id = next_execution_id_.load(std::memory_order_relaxed);
  const auto started = clock_.now();
  if (id == std::numeric_limits<std::uint64_t>::max()) return reject(ErrorReason::execution_id_exhausted);
  if (started > std::numeric_limits<std::int64_t>::max() - budget)
    return reject(ErrorReason::motion_replacement_budget_unrepresentable);
  auto validation_cancellation = std::make_shared<CollisionCancellationToken>();
  PreparedMotionSession::SpringColdProduct cold{
      std::move(request), id,   ResolvedPreparedMotionExecutionStateDTO::kPreparing, {}, {}, {},
      std::nullopt,       false};
  {
    std::lock_guard owner_lock(prepared_motion_session_mutex_);
    if (active_prepared_motion_session_ != source || pending_prepared_motion_session_ != pending)
      return reject(ErrorReason::spring_return_candidate_stale);
    std::lock_guard lock(pending->mutex);
    pending->spring_cold_product.emplace(std::move(cold));
    pending->preparation_started_ns = started;
    pending->preparation_deadline_ns = started + budget;
    pending->preparation_completed = false;
    pending->replacement_cancellation = std::stop_source{};
    pending->replacement_validation_cancellation = std::move(validation_cancellation);
    next_execution_id_.store(id + 1U, std::memory_order_relaxed);
  }
#ifdef MANYFORGE_QUALIFICATION_TIMING
  pending->planning_trace = withdrawal.trace;
#endif
  const auto launched = launch_motion_replacement_preparation(pending);
  if (!launched.ok()) {
    std::lock_guard lock(pending->mutex);
    pending->spring_cold_product->state =
        ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
    pending->spring_cold_product->error = launched.error();
    pending->preparation_completed = true;
    return Result<std::uint64_t>::Err(launched.error());
  }
  return Result<std::uint64_t>::Ok(abandoned_id);
}

Result<void> ExecutionKernel::launch_motion_replacement_preparation(
    const std::shared_ptr<PreparedMotionSession>& session) {
  try {
    replacement_preparation_thread_ = std::jthread([this, session](std::stop_token token) {
#ifdef MANYFORGE_QUALIFICATION_TIMING
      PlanningTrace planning_trace(session->planning_trace);
#endif
      static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_replace_prep"));
      ExecutionWorkerScope worker_scope(this);
      std::stop_callback cancellation(token,
                                      [&]() { session->replacement_cancellation.request_stop(); });
      compute_motion_replacement(session->replacement_cancellation.get_token(), session);
    });
    return Result<void>::Ok();
  } catch (...) {
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_computation_start_failed));
  }
}

void ExecutionKernel::compute_motion_replacement(const std::stop_token stop_token,
                                                 std::shared_ptr<PreparedMotionSession> session) {
  const auto failed = [](const ErrorReason reason) {
    return MakeError(kErrorExecutionRejected, reason);
  };
  std::optional<std::int64_t> backend_prepared_at;
  auto stage = [&](std::unique_ptr<ActiveMotionExecution> prepared,
                   ValidatedMotionPlan& computed, const MovingReplacementInputDTO* moving) -> Result<void> {
    auto& request = prepared->request;
    resolve_motion_execution_timeout(request, *computed.planning.result.trajectory);
    ExecuteWorkerPlanPhaseResult planning;
    planning.plan_request = std::move(computed.planning.request);
    planning.planning_result = std::move(computed.planning.result);
    auto& trajectory = *planning.planning_result->trajectory;
    auto& validation = computed.validation;
    ExecuteWorkerValidationPhaseResult validated;
    validated.validation_evidence = PreparedMotionValidationEvidenceDTO{
        config_.validation_revision, validation.noncollision_result,
        validation.collision_world_revision, validation.collision_policy_revision,
        validation.collision_decision};
    auto product =
        make_and_prepare_motion_participant(request, trajectory, planning, validated, session);
    if (moving) {
      backend_prepared_at = clock_.now();
      trace_moving_core_phase(moving, "backend_prepared", session->preparation_started_ns,
                              *backend_prepared_at, trajectory.waypoints.size());
    }
    if (!product.ok()) return Result<void>::Err(product.error());
    const auto cell_sources = cell_model_state_sources();
    auto projection = build_runtime_collision_state_projection(
        trajectory, validation.collision_trajectory, cell_sources.get());
    if (!projection.ok()) return Result<void>::Err(projection.error());
    const auto resources = collision_resources_.snapshot();
    if (!resources.snapshot_publisher)
      return Result<void>::Err(MakeError(kErrorValidationCollision,
                                         ErrorReason::missing_collision_world_snapshot_publisher));
    const auto& lease = prepared->retained_scene;
    const auto& inventory = lease.inventory();
    auto initial_policy_bundle = build_runtime_collision_query_bundle(
        inventory.bundle, inventory.projection_binding.projection_revision);
    auto policy_slot = resources.snapshot_publisher->register_runtime_collision_policy(
        std::move(initial_policy_bundle),
        runtime_collision_policy_resolver(lease.cell_rules(), request.collision_rules,
                                          inventory.discovered_start_contact_pairs));
    auto correlation = std::make_unique<ExecutionCorrelationTracker>();
    correlation->set_from_request(request);
    auto collision_curve =
        std::make_shared<const TrajectoryDTO>(std::move(validation.collision_trajectory));
    // A joined path's end windows start at its hand-over knot (OD-658), the
    // same cut its pre-send validation started from.
    std::size_t window_origin = 0U;
    if (session->blend_cut_s) {
      window_origin = hand_over_index(*collision_curve, *session->blend_cut_s);
      if (window_origin + 1U >= collision_curve->waypoints.size())
        return Result<void>::Err(failed(ErrorReason::motion_replacement_monitor_context_changed));
    }
    auto arm = RuntimeCollisionLookaheadSession::prepare_arm(
        session->execution_id, 0U, collision_curve, projection.value().live_sources, window_origin);
    std::lock_guard lock(session->mutex);
    if (session->cancel_requested || stop_token.stop_requested())
      return Result<void>::Err(failed(ErrorReason::motion_replacement_cancelled));
    session->participant = std::move(product.value());
    session->replacement_execution = std::move(prepared);
    session->replacement_correlation = std::move(correlation);
    session->replacement_collision_trajectory = std::move(collision_curve);
    session->replacement_projection = std::move(projection.value());
    session->replacement_lookahead_arm = std::move(arm);
    session->replacement_policy_slot = std::move(policy_slot);
    session->state = ResolvedPreparedMotionExecutionStateDTO::kPrepared;
    return Result<void>::Ok();
  };
  auto compute = [&]() -> Result<void> {
    if (session->spring_cold_product) return compute_spring_motion_replacement(stop_token, session);
    const auto& context = *session->authority.replacement;
    if (context.spring_return) return compute_spring_motion_replacement(stop_token, session);
    const auto& captured = context.source;
    if (context.blend_token) {
      // OD-603: rebind the already validated path to B's real authority.
      // Never enter the takeover planner, hold the scale, or start a timer.
      const auto& slot = *session->blend_product;
      const auto& joined = *slot.joined;
      auto prepared = std::make_unique<ActiveMotionExecution>(session->authority.execution_request);
      prepared->execution_id = session->execution_id;
      auto& request = prepared->request;
      if (stop_token.stop_requested() ||
          context.blend_token->state() != ExecutionDispatchToken::State::kReserved ||
          JoinedPathStatus(slot.id).status != PreparedJoin::kReady)
        return Result<void>::Err(failed(ErrorReason::motion_replacement_source_stale));
      if (auto admission = collision_validation_admission_error())
        return Result<void>::Err(std::move(*admission));
      auto retained = retain_current_scene_snapshot_lease_inventory(session->execution_id, request.move_id);
      if (!retained.ok()) return Result<void>::Err(retained.error());
      prepared->retained_scene = std::move(retained.value());
      prepared->retained_scene.capture_cell_rules(cell_collision_rules());
      // OD-670: B is bound to the current Scene. A newer Scene than the one
      // the join was validated against does not refuse the blend; the
      // runtime monitor checks B against the latest published Scene.
      auto& inventory = prepared->retained_scene.mutable_inventory();
      const auto& first = joined.trajectory.waypoints.front();
      RobotStateDTO start{joined.trajectory.joint_names, first.positions_rad, first.velocities_rad_s};
      auto margins = install_contact_rules(request.collision_rules, *prepared->retained_scene.cell_rules(), inventory);
      if (!margins.ok()) return Result<void>::Err(margins.error());
      // OD-671: keep the authored goal to resolve it again at the send.
      if (slot.recheck_goal && has_frame_reference(request)) session->blend_goal_authored = request.motion;
      // The joined curve starts at A's origin. B's authored reference and
      // offset still resolve at the endpoint of the original unsplit A.
      auto resolved = resolve_speculative_target(request, inventory, observed_state_,
                                                 reference_resolver_, clock_, &joined.predecessor_end);
      if (!resolved.ok()) return resolved;
      if (stop_token.stop_requested() ||
          context.blend_token->state() != ExecutionDispatchToken::State::kReserved ||
          trajectory_cache_intent_identity(request) != slot.ready->intent_identity ||
          !cached_trajectory_matches_request_goal(kinematics_, joined.trajectory, request).compatible)
        return Result<void>::Err(failed(ErrorReason::prepared_execution_stale));
      // A Scene change can move the policy revision too (OD-670): B's runtime
      // policy is resolved from its rules against each published Scene.
      if (!inventory.bundle.policy)
        return Result<void>::Err(failed(ErrorReason::motion_replacement_monitor_context_changed));
      // Start-in-margin release depends on the start pose. Carry exactly
      // the table validated for the join and compare it with A before send.
      inventory.bundle.clearance_margins = joined.clearance;
      auto plan = make_plan_request(request, inventory, 0U, &start);
      if (!plan.ok()) return Result<void>::Err(plan.error());
      ValidatedMotionPlan computed{
          PlanningSuccess{std::move(plan.value()),
                          PlanResultDTO{joined.trajectory, {},
                                        inventory.projection_binding.projection_revision}},
          joined.validation};
      return stage(std::move(prepared), computed, nullptr);
    }
    // H already includes acquisition and confirmation of the incumbent scale.
    // Keep the same hold through preparation failure for the existing Stop owner.
    const auto held = execution_backend_.BeginReplacementPreparationScaleHold(
        captured, session->execution_id, session->preparation_deadline_ns, stop_token);
    if (!held.ok()) return held;
    std::shared_ptr<const PreparedOperationParticipantDTO> source_product;
    {
      std::lock_guard owner_lock(prepared_motion_session_mutex_);
      if (!active_prepared_motion_session_ ||
          active_prepared_motion_session_->execution_id != captured.execution_id ||
          pending_prepared_motion_session_ != session)
        return Result<void>::Err(failed(ErrorReason::motion_replacement_source_stale));
      std::lock_guard source_lock(active_prepared_motion_session_->mutex);
      source_product = active_prepared_motion_session_->last_dispatched_participant;
    }
    const auto* source = source_product
                             ? std::get_if<PreparedMotionExecutionDTO>(&source_product->payload)
                             : nullptr;
    if (!source || source_product->prepared_contract_digest != captured.prepared_contract_digest ||
        captured.binding_epoch != captured.controller_sample.binding_epoch ||
        !captured.controller_sample.applied_factor ||
        !std::isfinite(*captured.controller_sample.applied_factor) ||
        *captured.controller_sample.applied_factor <= 0.0 ||
        *captured.controller_sample.applied_factor > 1.0 || !captured.progress.valid ||
        captured.progress.terminal ||
        captured.progress.execution_generation != captured.execution_generation ||
        captured.progress.trajectory_time_ns < 0 ||
        captured.progress.received_timestamp_ns !=
            captured.controller_sample.local_receipt_stamp_ns ||
        captured.progress.source_timestamp_ns != captured.controller_sample.source_stamp_ns ||
        !std::isfinite(captured.controller_sample.cursor_s) ||
        captured.controller_sample.cursor_s < 0.0)
      return Result<void>::Err(failed(ErrorReason::motion_replacement_source_sample_invalid));
    // Actual cursor and remaining lead are rechecked at send and adoption;
    // the backend owns the confirmed scale hold through the connector.
    // The controller commands one unscaled period P ahead of its cursor. With
    // P added, a takeover tick T at most budget + P after this sample's stamp
    // S finds every earlier source command at or before D (nominal clock).
    const double cursor = static_cast<double>(captured.progress.trajectory_time_ns) / 1e9;
    const double divergence = cursor + static_cast<double>(context.preparation_budget_ns) / 1e9 *
                                           *captured.controller_sample.applied_factor +
                              static_cast<double>(captured.controller_period_ns) / 1e9;
    if (!std::isfinite(divergence) || divergence <= cursor ||
        source->trajectory.waypoints.empty() ||
        divergence >= source->trajectory.waypoints.back().time_from_start_s)
      return Result<void>::Err(failed(ErrorReason::motion_replacement_future_lead_unavailable));
    // A blended source's waypoint times only serve its own Resume.
    auto prefix = slice_future_trajectory(source->trajectory, cursor,
                                          !source->blend_cut_s.has_value());
    auto cut = sample_trajectory(source->trajectory, divergence);
    auto start = sample_trajectory(source->trajectory, cursor);
    if (!prefix.ok()) return Result<void>::Err(prefix.error());
    if (!cut.ok()) return Result<void>::Err(cut.error());
    if (!start.ok()) return Result<void>::Err(start.error());
    auto& points = prefix.value().waypoints;
    const double lead = divergence - cursor;
    points.erase(std::lower_bound(
                     points.begin(), points.end(), lead,
                     [](const auto& point, double time) { return point.time_from_start_s < time; }),
                 points.end());
    points.push_back(TrajectoryWaypointDTO{lead, cut.value().positions_rad,
                                           cut.value().velocities_rad_s,
                                           cut.value().accelerations_rad_s2});
    // Carry the incumbent's existing evidence only across the same accepted
    // span-equivalence contract as the shared splice. The final cut is newly
    // sampled; all earlier translated intervals were checked by the slice.
    if (source->trajectory.runtime_scale_bounds) {
      const auto cut_knot = std::lower_bound(
          source->trajectory.waypoints.begin(), source->trajectory.waypoints.end(), divergence,
          [](const auto& point, double time) { return point.time_from_start_s < time; });
      if (cut_knot == source->trajectory.waypoints.begin() || points.size() < 2U)
        return Result<void>::Err(failed(ErrorReason::trajectory_splice_time_precision_lost));
      const double old_span = divergence - std::max(cursor, std::prev(cut_knot)->time_from_start_s);
      const double new_span = lead - points[points.size() - 2U].time_from_start_s;
      if (!(old_span > 0.0) || !(new_span > 0.0) ||
          std::abs(old_span - new_span) >
              std::min(1e-9, std::sqrt(std::numeric_limits<double>::epsilon()) * old_span))
        return Result<void>::Err(failed(ErrorReason::trajectory_splice_time_precision_lost));
      prefix.value().runtime_scale_bounds = source->trajectory.runtime_scale_bounds;
    }
    // Source milestones are not successor-authored obligations. A Cartesian
    // source requiring a skipped milestone was already refused by the shared
    // slice; never fabricate a new fidelity certificate for this prefix.
    prefix.value().cartesian_waypoint_times_s.clear();
    auto prepared = std::make_unique<ActiveMotionExecution>(session->authority.execution_request);
    prepared->execution_id = session->execution_id;
    auto& request = prepared->request;
    if (request.target_mode != MotionTargetModeDTO::kAbsolute || request.target_reference ||
        request.offset_reference || request.goal_frame_reference)
      return Result<void>::Err(failed(ErrorReason::motion_replacement_target_not_resolved));
    auto resolved = resolve_motion_target(request, nullptr, reference_resolver_);
    if (!resolved.ok()) return Result<void>::Err(resolved.error());
    request.motion = std::move(resolved.value());
    RobotStateDTO start_state{source->trajectory.joint_names, start.value().positions_rad,
                              start.value().velocities_rad_s};
    RobotStateDTO suffix_seed{source->trajectory.joint_names, cut.value().positions_rad,
                              std::vector<double>(source->trajectory.joint_names.size(), 0.0)};
    auto suffix_state = controlled_state_for_binding(request, suffix_seed);
    if (!suffix_state.ok()) return Result<void>::Err(suffix_state.error());
    const auto elapsed =
        motion_replacement_elapsed_ns(clock_.now(), session->preparation_started_ns);
    if (!elapsed || *elapsed >= context.preparation_budget_ns || stop_token.stop_requested())
      return Result<void>::Err(failed(ErrorReason::motion_replacement_preparation_budget_expired));
    MovingReplacementInputDTO moving{
        captured.goal,
        captured.binding_epoch,
        cursor,
        std::move(prefix.value()),
        divergence,
        std::move(suffix_state.value()),
        source->plan_request.base_frame,
        source->plan_request.tcp_frame,
        source->plan_request.speed_profile,
        source->plan_request.per_resource_dynamics_limits,
        static_cast<double>(context.preparation_budget_ns - *elapsed) / 1e9,
        std::nullopt};
    auto retained =
        retain_current_scene_snapshot_lease_inventory(session->execution_id, request.move_id);
    if (!retained.ok()) return Result<void>::Err(retained.error());
    prepared->retained_scene = std::move(retained.value());
    prepared->retained_scene.capture_cell_rules(cell_collision_rules());
    auto& inventory = prepared->retained_scene.mutable_inventory();
    if (inventory.projection_binding.projection_revision.retained_bundle_id !=
            request.binding.retained_bundle_id ||
        inventory.projection_binding.projection_revision.graph_revision !=
            request.binding.graph_revision)
      return Result<void>::Err(failed(ErrorReason::motion_replacement_projection_mismatch));
    if (auto admission = collision_validation_admission_error(); admission)
      return Result<void>::Err(std::move(*admission));
    // Contact and release rules only: this path keeps clearance 0.
    auto rules = install_contact_rules(request.collision_rules, *prepared->retained_scene.cell_rules(), inventory);
    if (!rules.ok()) return Result<void>::Err(rules.error());
    std::stop_callback cancellation(stop_token, [session]() {
      session->replacement_validation_cancellation->request_cancel("motion_replacement_cancelled");
    });
    PlanningStop planning(*this, stop_token);
    const auto start_ns = session->preparation_started_ns;
    if (start_ns > std::numeric_limits<std::int64_t>::max() - context.preparation_budget_ns)
      return Result<void>::Err(failed(ErrorReason::motion_replacement_budget_unrepresentable));
    const auto deadline = schedule_scoped_deadline_if_attached(
        session->preparation_deadline_ns,
        [this, session, cancellation = session->replacement_validation_cancellation,
         stop = planning.source()]() mutable {
          EngineTimerScope timer_scope(this);
          std::lock_guard lock(session->mutex);
          if (session->replacement_validation_cancellation != cancellation ||
              session->preparation_completed)
            return;
          cancellation->request_cancel("motion_replacement_budget_expired");
          stop.request_stop();
        },
        SchedulerPriority::Monitoring);
    if (!deadline) return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
    struct DeadlineGuard {
      ExecutionKernel& owner;
      ScheduleHandle handle;
      ~DeadlineGuard() { owner.cancel_scoped_deadline_if_attached(handle); }
    } deadline_guard{*this, *deadline};
    auto computed = compute_validated_motion_plan(
        request, inventory, start_state, 0U, start_ns, context.preparation_budget_ns, stop_token,
        planning.token(), session->replacement_validation_cancellation, &moving,
        context.planning_budget_ns
            ? std::optional<std::int64_t>(start_ns + *context.planning_budget_ns)
            : std::nullopt);
    if (!computed.ok()) return Result<void>::Err(computed.error());
    const auto completion_elapsed = motion_replacement_elapsed_ns(clock_.now(), start_ns);
    if (!completion_elapsed || *completion_elapsed >= context.preparation_budget_ns ||
        stop_token.stop_requested())
      return Result<void>::Err(failed(ErrorReason::motion_replacement_preparation_budget_expired));
    return stage(std::move(prepared), computed.value(), &moving);
  };
  auto outcome = [&]() -> Result<void> {
    try {
      return compute();
    } catch (const std::exception& error) {
      return Result<void>::Err(caught_exception_error(
          kErrorPlanningFailed, ErrorReason::replacement_preparation_exception, error));
    } catch (...) {
      return Result<void>::Err(failed(ErrorReason::motion_replacement_preparation_exception));
    }
  }();
  {
    std::lock_guard lock(session->mutex);
    session->preparation_completed = true;
    if (!outcome.ok()) {
      if (session->spring_cold_product) {
        auto& cold = *session->spring_cold_product;
        cold.state = cold.cancelled || stop_token.stop_requested()
                         ? ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch
                         : ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
        cold.error = outcome.error();
      } else {
        session->state = session->cancel_requested
                             ? ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch
                             : ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
        session->error = outcome.error();
      }
    }
  }
  // OD-652: a blend's preparation for the send failed: its typed reason.
  if (!outcome.ok() && session->authority.replacement->blend_token)
    (void)session->authority.replacement->blend_token->Fence(outcome.error());
  if (!outcome.ok() && !session->spring_cold_product && session->backend_prepare_result &&
      session->backend_prepare_result->state == PrepareParticipantResultStateDTO::kPrepared) {
    // Keep the original preparation error. A later explicit cancellation or
    // owner cleanup observes any retirement refusal and retains membership.
    (void)execution_backend_.RetirePreparedExecution(session->execution_id);
  }
  if (backend_prepared_at)
    (void)std::fprintf(stderr,
        "manyforge_moving_core_phase source_goal=%llu/%u/%u phase=preparation_finalized "
        "execution_id=%llu started_ns=%lld finished_ns=%lld\n",
        static_cast<unsigned long long>(
            session->authority.replacement->source.goal.operation_id.value()),
        session->authority.replacement->source.goal.ordinal,
        session->authority.replacement->source.goal.generation,
        static_cast<unsigned long long>(session->execution_id),
        static_cast<long long>(*backend_prepared_at), static_cast<long long>(clock_.now()));
  session->changed.notify_all();
  // The worker services a replacement's progress at once (OD-524 (1)).
  execution_backend_.WakeWaiters();
  NotifyComponentChange();  // OD-506 (84) F2: the replacement preparation ended
  KernelEvent event;
  event.type = KernelEventType::kParticipantPrepared;
  event.execution_id = session->execution_id;
  event.timestamp_ns = clock_.now();
  if (!outcome.ok()) event.error = outcome.error();
  event.details = {{"phase", "replacement_preparation"}};
  ExecutionCorrelationTracker correlation;
  correlation.set_from_request(session->authority.execution_request);
  correlation.stamp_details(event.details);
  emit_event(std::move(event));
}

Result<void> ExecutionKernel::check_motion_replacement_scene(
    const PreparedMotionSession& session) const {
  const auto* motion = session.participant
                           ? std::get_if<PreparedMotionExecutionDTO>(&session.participant->payload)
                           : nullptr;
  if (!motion || !session.replacement_execution)
    return Result<void>::Err(ErrorCode::kInvalidRequest);
  // A newer scene is accepted; the runtime monitor checks the latest world.
  return Result<void>::Ok();
}

bool ExecutionKernel::blend_goal_moved(PreparedMotionSession& session) {
  // Exactly as B's rebind resolved it: the latest retained Scene, the
  // current robot states, the speculative start at A's end. Allocates
  // (lease, frame resolution); runs only for a Program that asks it.
  auto& request = session.replacement_execution->request;
  const auto retained = retain_current_scene_snapshot_lease_inventory(session.execution_id, "goal_recheck");
  if (!retained.ok()) return true;
  auto armed = std::exchange(request.motion, *session.blend_goal_authored);
  const auto resolved = resolve_speculative_target(request, retained.value().inventory(), observed_state_,
                                                   reference_resolver_, clock_,
                                                   &session.blend_product->joined->predecessor_end);
  std::swap(request.motion, armed);  // B keeps the goal it was armed with
  return !resolved.ok() || !same_goal(request.motion, armed);
}

bool ExecutionKernel::service_motion_replacement(const std::stop_token stop_token,
                                                 ActiveMotionExecution& current) {
  std::shared_ptr<PreparedMotionSession> pending;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    pending = pending_prepared_motion_session_;
  }
  if (!pending) return false;
  const auto& source = pending->authority.replacement->source;
  const auto& blend = pending->authority.replacement->blend_token;
  // OD-652: the first send-time check B failed, by its typed reason; none
  // while every check holds.
  std::optional<ErrorReason> blend_refusal;
  if (blend && pending->dispatch_gate.load(std::memory_order_acquire) ==
                   PreparedMotionDispatchGate::kOpen) {
    {
      std::lock_guard lock(pending->mutex);
      if (pending->state != ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested ||
          pending->cancel_requested || !pending->replacement_execution ||
          !pending->replacement_projection || !pending->replacement_lookahead_arm ||
          !pending->replacement_correlation || !pending->blend_cut_s)
        return false;
    }
    // The executing worker alone adopts these staged values. No controller
    // wait: a report wakes the ordinary observation loop for the next check.
    if (blend->state() != ExecutionDispatchToken::State::kReserved)
      blend_refusal = ErrorReason::motion_replacement_source_stale;
    if (!blend_refusal && !execution_backend_.BlendDue(source, *pending->blend_cut_s)) return false;
    auto& next = *pending->replacement_execution;
    // Each check runs only while every earlier one held (no projection or
    // scale work after the first failure). The successor's rules and
    // clearance take over at the hand-over (OD-658): no equality with A's.
    // A newer Scene does not refuse (OD-670): B's policy slot follows it.
    if (!blend_refusal && !runtime_collision_query_session_.load(std::memory_order_acquire))
      blend_refusal = ErrorReason::motion_replacement_runtime_protection_stale;
    if (!blend_refusal) {
      std::lock_guard projection_lock(runtime_collision_state_projection_mutex_);
      if (!runtime_collision_state_projection_ ||
          !runtime_collision_projection_continues(*runtime_collision_state_projection_,
                                                  *pending->replacement_projection))
        blend_refusal = ErrorReason::motion_replacement_runtime_protection_stale;
    }
    // OD-671: the predecessor asked B's goal to be resolved again now. No
    // lock is held; this runs on the executing worker, once, at the blend point.
    if (!blend_refusal && pending->blend_goal_authored && blend_goal_moved(*pending))
      blend_refusal = ErrorReason::motion_replacement_goal_moved;
    if (!blend_refusal && next.request.initial_runtime_scale) {
      std::lock_guard scale_lock(resolved_runtime_scale_mutex_);
      if (!accepted_resolved_runtime_scale_command_ ||
          !resolved_scale_target_matches(*accepted_resolved_runtime_scale_command_, current.request.binding) ||
          !resolved_scale_command_well_formed(*next.request.initial_runtime_scale) ||
          !resolved_scale_target_matches(*next.request.initial_runtime_scale, next.request.binding) ||
          runtime_scale_acceptance_sequence_ == std::numeric_limits<std::uint64_t>::max())
        blend_refusal = ErrorReason::motion_replacement_scale_authority_stale;
    }
    next.exec_timeout_ns = static_cast<std::int64_t>(next.request.timeouts.execution_timeout_s * 1e9);
    next.zero_speed_hold_timeout_ns = next.request.timeouts.zero_speed_hold_timeout_s
        ? static_cast<std::int64_t>(*next.request.timeouts.zero_speed_hold_timeout_s * 1e9) : 0;
  }
  bool notify_owner = false;
  bool should_observe = false;
  bool blend_accepted = false;
  const auto notify = [&]() {
    KernelEvent event;
    event.type = KernelEventType::kParticipantPrepared;
    event.execution_id = pending->execution_id;
    event.timestamp_ns = clock_.now();
    event.details = {{"phase", blend && !blend_accepted ? "blend_response"
                                                       : "replacement_commit_safe_point"}};
    ExecutionCorrelationTracker correlation;
    correlation.set_from_request(pending->authority.execution_request);
    correlation.stamp_details(event.details);
    emit_event(std::move(event));
  };
  // Captured before the Stop-fence check below: any Stop-side revocation after
  // it cancels a send this call commits.
  const auto stop_revocation = stop_revocation_generation_.load(std::memory_order_acquire);
  // Set when this call commits the dispatch gate: the protection epoch read
  // with the hazard check under the protection lock.
  std::optional<std::uint64_t> protection_epoch;
  // The send's inputs, captured with the commit (the send runs unlocked).
  std::shared_ptr<const PreparedOperationParticipantDTO> dispatch_participant;
  ControllerGoalId dispatch_goal;
  std::int64_t dispatch_deadline_ns{};
  // OD-652: the session error's reason when this call reports its failure
  // (a blend fences B's token with it; no copy of the error itself).
  std::optional<ErrorReason> refusal;
  const auto finish_locked = [&] {
    should_observe = pending->dispatch_gate.load(std::memory_order_acquire) ==
                         PreparedMotionDispatchGate::kCommitted &&
                     pending->state == ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested;
    if (notify_owner) {
      notify_owner = !pending->replacement_failure_notified;
      pending->replacement_failure_notified = true;
      if (pending->error && pending->error->reason.has_value()) refusal = *pending->error->reason;
    }
  };
  {
    std::lock_guard lock(pending->mutex);
    if (pending->cancel_requested || stop_token.stop_requested() ||
        source.execution_id != current.execution_id ||
        addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == current.execution_id)
      return false;
    if (pending->state == ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested &&
        pending->dispatch_gate.load(std::memory_order_acquire) ==
            PreparedMotionDispatchGate::kOpen) {
      const auto elapsed =
          motion_replacement_elapsed_ns(clock_.now(), pending->preparation_started_ns);
      const auto scene = check_motion_replacement_scene(*pending);
      if (!scene.ok() || blend_refusal || (!blend && (!elapsed ||
          *elapsed >= pending->authority.replacement->preparation_budget_ns))) {
        pending->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
        pending->error = blend_refusal
                             ? MakeError(kErrorExecutionRejected, *blend_refusal)
                             : !scene.ok()
                             ? scene.error()
                             : MakeError(kErrorPlanningTimeout);
        pending->replacement_observation = PreparedMotionReplacementObservationDTO{
            PreparedMotionReplacementPhaseDTO::kNoEffect, {}, {}, {}, pending->error};
        notify_owner = true;
      } else {
        std::lock_guard protection_lock(runtime_collision_protection_mutex_);
        const auto* progress = execution_backend_.execution_progress_publication();
        const auto hazard = progress
                                ? progress->hazard_authority_claimed(source.execution_generation)
                                : std::nullopt;
        if (!runtime_collision_protection_.active ||
            runtime_collision_protection_.execution_id != source.execution_id || !hazard ||
            *hazard) {
          pending->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
          pending->error = MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_hazard_authority);
          pending->replacement_observation = PreparedMotionReplacementObservationDTO{
              PreparedMotionReplacementPhaseDTO::kNoEffect, {}, {}, {}, pending->error};
          notify_owner = true;
        } else {
          auto expected = PreparedMotionDispatchGate::kOpen;
          if (!pending->dispatch_gate.compare_exchange_strong(
                  expected, PreparedMotionDispatchGate::kCommitted, std::memory_order_acq_rel))
            return false;
          protection_epoch = runtime_collision_protection_epoch_.load(std::memory_order_acquire);
          const auto& binding = pending->authority.execution_request.binding;
          dispatch_participant = pending->participant;
          dispatch_goal = binding.controller_goal_id;
          dispatch_deadline_ns = pending->preparation_deadline_ns;
          // Readers of this session see the send as possibly sent while it is
          // in flight, as after it.
          pending->replacement_observation = PreparedMotionReplacementObservationDTO{
              PreparedMotionReplacementPhaseDTO::kPossiblySent, {}, {}, {}, {}};
        }
      }
    }
    if (!protection_epoch) finish_locked();
  }
  if (protection_epoch) {
    // OD-68: no lock is held across the backend's release hold and send. The
    // hazard/protection check and the gate commit above moved off the exact
    // send instant; this lock-free re-check, run by the backend immediately
    // before the send, cancels it when hazard authority was claimed, the
    // protection changed, or a Stop revoked after that check. A Stop or claim
    // after the re-check finds the successor possibly sent and stops it with
    // the source (the participant's Stop fence).
    const auto recheck = [this, stop_revocation,
                          epoch = *protection_epoch]() -> std::optional<ErrorDTO> {
      if (stop_revocation_generation_.load(std::memory_order_acquire) != stop_revocation)
        return MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_stop_revoked);
      if (runtime_collision_protection_epoch_.load(std::memory_order_acquire) != epoch)
        return MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_hazard_authority);
      return std::nullopt;
    };
    auto receipt = blend
        ? execution_backend_.DispatchBlend(source, pending->execution_id, *dispatch_participant,
                                           dispatch_goal, *pending->blend_cut_s, blend, recheck)
        : execution_backend_.DispatchReplacement(source, pending->execution_id, *dispatch_participant,
                                                 dispatch_goal, dispatch_deadline_ns, recheck);
    std::lock_guard lock(pending->mutex);
    const auto& binding = pending->authority.execution_request.binding;
    // Record the outcome only while this commit is still the session's.
    if (pending->dispatch_gate.load(std::memory_order_acquire) ==
        PreparedMotionDispatchGate::kCommitted) {
      if (blend ? blend->state() != ExecutionDispatchToken::State::kAdmitted
                : receipt.command.dispatch == ExecutionPortDispatch::kNotDispatched) {
        pending->replacement_observation = PreparedMotionReplacementObservationDTO{
            PreparedMotionReplacementPhaseDTO::kNoEffect, {}, {}, {}, receipt.command.error};
        pending->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
        pending->error = receipt.command.error.value_or(
            MakeError(kErrorExecutionRejected));
        notify_owner = true;
      } else {
        pending->replacement_observation = PreparedMotionReplacementObservationDTO{
            PreparedMotionReplacementPhaseDTO::kPossiblySent, {}, {}, {}, receipt.command.error};
        if (blend) current.pending_blend_response = blend;
        if (receipt.submitted_at_ns &&
            *receipt.submitted_at_ns >= pending->preparation_started_ns &&
            (blend || *receipt.submitted_at_ns < pending->preparation_deadline_ns) &&
            *receipt.submitted_at_ns <= clock_.now()) {
          pending->replacement_execution->exec_start_ns = *receipt.submitted_at_ns;
          pending->replacement_execution->last_runtime_scale_sample_ns = *receipt.submitted_at_ns;
        } else {
          pending->error = MakeError(kErrorInvariantViolation);
        }
        if (receipt.handle) {
          if (const auto invalid = prepared_execution_handle_field_error(
                  *receipt.handle, *pending->participant, binding.controller_goal_id)) {
            pending->error = MakeError(kErrorInvariantViolation, *invalid);
          } else {
            pending->replacement_execution->execution_handle = std::move(*receipt.handle);
            pending->backend_execution_generation =
                pending->replacement_execution->execution_handle.execution_generation;
            pending->last_dispatched_participant = pending->participant;
            pending->replacement_lookahead_arm->execution_generation =
                pending->backend_execution_generation;
            if (blend)
              pending->replacement_execution->execution_progress_generation =
                  pending->backend_execution_generation;
          }
        } else {
          pending->error = receipt.command.error.value_or(
              MakeError(kErrorExecutionRejected));
        }
        notify_owner = pending->error.has_value();
      }
    }
    finish_locked();
  }
  if (!should_observe) {
    // OD-652: the refusal's typed reason travels with the fence to the host.
    if (blend && notify_owner) (void)(refusal ? blend->Fence(*refusal) : blend->Fence());
    if (notify_owner) notify();
    return false;
  }
  // OD-603: sending verifies speed and armed inputs. A owns the worker
  // through the response window. Only acceptance makes B current.
  auto observed = execution_backend_.ObserveReplacement(source, pending->execution_id);
  {
    std::lock_guard lock(pending->mutex);
    if (observed.ok())
      pending->replacement_observation = std::move(observed.value());
    else {
      pending->error = observed.error();
      pending->replacement_observation = PreparedMotionReplacementObservationDTO{
          PreparedMotionReplacementPhaseDTO::kEffectUncertain, {}, {}, {}, observed.error()};
    }
    const auto& observation = *pending->replacement_observation;
    if (observation.phase == PreparedMotionReplacementPhaseDTO::kReadyToCommit &&
        (!blend || blend->blend_decision() == ExecutionDispatchToken::BlendDecision::kAccepted) &&
        pending->replacement_execution && pending->backend_execution_generation != 0U &&
        !pending->error) {
      // The ordinary worker cannot finalize its predecessor while this event
      // is dispatched. Parent callbacks are synchronous and must never wait
      // for this safe point while retaining addressed state.
      pending->worker_parked = true;
      blend_accepted = static_cast<bool>(blend);
      notify_owner = true;
    } else if (observation.phase == PreparedMotionReplacementPhaseDTO::kEffectUncertain ||
               observation.phase == PreparedMotionReplacementPhaseDTO::kNoEffect) {
      if (blend && observation.phase == PreparedMotionReplacementPhaseDTO::kNoEffect) {
        current.pending_blend_response.reset();
        pending->state = ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed;
        pending->error = observation.error;
      }
      notify_owner = !pending->replacement_failure_notified;
      pending->replacement_failure_notified = true;
    }
  }
  if (blend_accepted) {
    // Keep exact B available on rejection. Only an accepted join frees
    // the slot before the synchronous owner can prepare C.
    std::lock_guard lock(speculative_mutex_);
    if (speculative_ == pending->blend_product) speculative_.reset();
  }
  if (notify_owner) notify();
  std::unique_ptr<ActiveMotionExecution> retired;
  std::shared_ptr<RuntimeCollisionPolicySlot> retired_policy_slot;
  bool adopted = false;
  {
    std::lock_guard lock(pending->mutex);
    pending->worker_parked = false;
    adopted = pending->state == ResolvedPreparedMotionExecutionStateDTO::kDispatched;
    if (adopted) {
      retired = std::move(pending->replacement_execution);
      retired_policy_slot = std::move(pending->replacement_policy_slot);
    }
  }
  if (retired && retired->execution_progress_generation != 0U)
    execution_backend_.retire_execution_progress_generation(retired->execution_progress_generation);
  if (adopted) {
    pending->blend_product.reset();
    emit_event({KernelEventType::kExecuteStarted,
                current.execution_id,
                clock_.now(),
                {},
                {},
                std::nullopt,
                {{"reason", "motion_replacement_committed"}}});
  }
  return adopted;
}

Result<bool> ExecutionKernel::ProvePreparedMotionReplacement(
    const std::uint64_t candidate_id, const PreparedMotionReplacementSourceDTO& source) {
  // OD-175 D1, "prove": every check that can fail, with no Kernel lock. The
  // session-pointer lock is taken alone for a copy of the three pointers; the
  // rest is today's engine order minus that lock. No submission lock: a speed
  // acceptance orders itself against "apply" by the scale lock.
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<bool>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const auto reject = [](const ErrorReason reason) {
    return Result<bool>::Err(MakeError(kErrorExecutionRejected, reason));
  };
  // No other writer changes these three pointers while the worker is between
  // "prove" and "apply": the worker is parked inside this call and "apply"
  // runs on it (OD-175 §3.1).
  std::shared_ptr<PreparedMotionSession> pending;
  std::shared_ptr<PreparedMotionSession> incumbent;
  ActiveMotionExecution* current{};
  {
    std::lock_guard owner_lock(prepared_motion_session_mutex_);
    pending = pending_prepared_motion_session_;
    incumbent = active_prepared_motion_session_;
    current = active_motion_execution_;
  }
  if (!pending || !incumbent || !current || pending->execution_id != candidate_id ||
      incumbent->execution_id != source.execution_id ||
      current->execution_id != source.execution_id)
    return reject(ErrorReason::motion_replacement_source_stale);
  std::scoped_lock session_lock(pending->mutex, incumbent->mutex);
  // Only this engine's motion worker, parked at its safe point.
  if (current_motion_worker != this || !pending->worker_parked) return Result<bool>::Ok(false);
  const auto& retained = pending->authority.replacement->source;
  if (source.execution_id != retained.execution_id ||
      source.execution_generation != retained.execution_generation ||
      source.goal != retained.goal || source.binding_epoch != retained.binding_epoch ||
      source.prepared_contract_digest != retained.prepared_contract_digest ||
      pending->cancel_requested || !pending->replacement_execution ||
      !pending->replacement_correlation || !pending->replacement_projection ||
      !pending->replacement_lookahead_arm || !pending->replacement_policy_slot ||
      pending->error || !pending->replacement_observation ||
      pending->replacement_observation->phase !=
          PreparedMotionReplacementPhaseDTO::kReadyToCommit ||
      addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == source.execution_id)
    return reject(ErrorReason::motion_replacement_adoption_proof_incomplete);
  auto& next = *pending->replacement_execution;
  const auto* motion = std::get_if<PreparedMotionExecutionDTO>(&pending->participant->payload);
  if (!motion || !motion->plan_request.moving_replacement)
    return reject(ErrorReason::motion_replacement_prepared_context_missing);
  const auto scene = check_motion_replacement_scene(*pending);
  if (!scene.ok()) return Result<bool>::Err(scene.error());
  std::lock_guard protection_lock(runtime_collision_protection_mutex_);
  const auto status = sm_.status();
  if (status.execution_id != source.execution_id || status.fact ||
      status.state != ExecutionState::kExecuting || !runtime_collision_protection_.active ||
      runtime_collision_protection_.execution_id != source.execution_id ||
      !runtime_collision_query_session_.load(std::memory_order_acquire))
    return reject(ErrorReason::motion_replacement_runtime_protection_stale);
  {
    std::lock_guard projection_lock(runtime_collision_state_projection_mutex_);
    if (!runtime_collision_state_projection_ ||
        !runtime_collision_projection_continues(*runtime_collision_state_projection_,
                                                *pending->replacement_projection) ||
        // A blend's successor brings its own rules (OD-658).
        (!pending->blend_cut_s && !same_contact_rules(current->request, next.request)))
      return reject(ErrorReason::motion_replacement_monitor_context_changed);
  }
  // The source's hazard authority is no longer read here: the Kernel's
  // "decide" step closes it (OD-175 D2, `CloseMotionReplacementHazard`).
  // The preparation budget ended at actual Replace submission. Recognition
  // and adoption retain the backend's existing effect-aware deadlines.
  // Prepare timeout values before backend adoption / owner decision.
  next.exec_timeout_ns = static_cast<std::int64_t>(next.request.timeouts.execution_timeout_s * 1e9);
  next.zero_speed_hold_timeout_ns =
      next.request.timeouts.zero_speed_hold_timeout_s
          ? static_cast<std::int64_t>(*next.request.timeouts.zero_speed_hold_timeout_s * 1e9)
          : 0;
  next.execution_progress_generation = pending->backend_execution_generation;
  std::lock_guard scale_lock(resolved_runtime_scale_mutex_);
  if (next.request.initial_runtime_scale) {
    if (!accepted_resolved_runtime_scale_command_ ||
        !resolved_scale_target_matches(*accepted_resolved_runtime_scale_command_,
                                       current->request.binding) ||
        !resolved_scale_command_well_formed(*next.request.initial_runtime_scale) ||
        !resolved_scale_target_matches(*next.request.initial_runtime_scale, next.request.binding))
      return reject(ErrorReason::motion_replacement_scale_authority_stale);
    if (runtime_scale_acceptance_sequence_ == std::numeric_limits<std::uint64_t>::max())
      return reject(ErrorReason::runtime_scale_acceptance_sequence_exhausted);
  }
  // The participant's proof reads (its own lock, the adapter's facts).
  const auto proven = execution_backend_.ProveReplacement(source, candidate_id);
  if (!proven.ok()) return Result<bool>::Err(proven.error());
  return Result<bool>::Ok(true);
}

bool ExecutionKernel::CloseMotionReplacementHazard(
    const PreparedMotionReplacementSourceDTO& source) noexcept {
  // OD-175 D2: called by the Kernel's "decide" step under its state lock.
  // One compare-and-swap in the progress publication; no engine or
  // participant lock.
  return execution_backend_.close_execution_progress_hazard(source.execution_generation);
}

void ExecutionKernel::ApplyPreparedMotionReplacement(const std::uint64_t candidate_id) {
  // OD-175 D1, "apply": the swaps of a hand-over "prove" proved and the
  // Kernel then decided, on the same parked worker, with no Kernel lock and
  // no refusal. (1) The session-pointer lock alone, for the pointer writes.
  std::shared_ptr<PreparedMotionSession> pending;
  std::shared_ptr<PreparedMotionSession> incumbent;
  ActiveMotionExecution* current{};
  {
    std::lock_guard owner_lock(prepared_motion_session_mutex_);
    pending = pending_prepared_motion_session_;
    incumbent = active_prepared_motion_session_;
    current = active_motion_execution_;
    // Adopted: its send outcome is known before it becomes the active session
    // a Stop fence reads (no worker reports it).
    pending->send_outcome_known.store(true, std::memory_order_seq_cst);
    active_prepared_motion_session_ = pending;
    pending_prepared_motion_session_.reset();
  }
  // (2) Today's pairs: both session locks, protection, scale (with the
  // execution id), participant, lookahead.
  std::scoped_lock session_lock(pending->mutex, incumbent->mutex);
  auto& next = *pending->replacement_execution;
  std::lock_guard protection_lock(runtime_collision_protection_mutex_);
  std::unique_lock scale_lock(resolved_runtime_scale_mutex_);
  // Derived here, under the scale lock that orders it with a speed
  // acceptance: one accepted before this section is carried to the
  // successor; one after it no longer matches the binding (OD-175 row 24).
  std::optional<ResolvedRuntimeScaleCommandDTO> successor_scale;
  std::optional<ResolvedRuntimeScaleAcceptedDTO> successor_acceptance;
  if (next.request.initial_runtime_scale) {
    successor_scale = *next.request.initial_runtime_scale;
    successor_scale->expected_runtime_scale_generation = RuntimeScaleGeneration(0U);
    successor_scale->requested_runtime_scale_generation = RuntimeScaleGeneration(0U);
    successor_scale->requested_scale = accepted_resolved_runtime_scale_command_->requested_scale;
    successor_acceptance = make_scale_acceptance(
        *successor_scale, runtime_scale_acceptance_sequence_ + 1U, clock_.now());
  }
  if (pending->authority.replacement->blend_token)
    execution_backend_.ApplyBlend(candidate_id);
  else
    execution_backend_.ApplyReplacement(candidate_id);
  static_assert(std::is_nothrow_swappable_v<ActiveMotionExecution>);
  std::swap(*current, next);
  current->prepared_session = pending;
  sm_.set_execution_id(candidate_id);
  if (successor_scale) {
    static_assert(std::is_nothrow_swappable_v<decltype(successor_scale)>);
    static_assert(std::is_nothrow_swappable_v<decltype(successor_acceptance)>);
    accepted_resolved_runtime_scale_command_.swap(successor_scale);
    accepted_resolved_runtime_scale_result_.swap(successor_acceptance);
    runtime_scale_acceptance_sequence_ = accepted_resolved_runtime_scale_result_->acceptance_sequence;
    current->request.initial_runtime_scale->requested_scale =
        accepted_resolved_runtime_scale_command_->requested_scale;
  }
  active_correlation_.swap_prepared(*pending->replacement_correlation);
  scale_lock.unlock();
  // Keep the immediate session and its history, but switch to the successor's
  // resolved publication. The old slot is returned for off-tick retirement.
  // OD-175 D1 fences Stop and Reset from Prove through Apply, preserving the proven session.
  runtime_collision_query_session_.load(std::memory_order_acquire)
      ->swap_policy_slot(pending->replacement_policy_slot);
  runtime_collision_protection_.execution_id = candidate_id;
  runtime_collision_protection_.generation = ++runtime_collision_protection_next_generation_;
  runtime_collision_protection_epoch_.fetch_add(1, std::memory_order_acq_rel);
  current->runtime_collision_protection_generation = runtime_collision_protection_.generation;
  if (auto lookahead = runtime_collision_lookahead_session_.load(std::memory_order_acquire))
    lookahead->publish_prepared_arm(std::move(*pending->replacement_lookahead_arm));
  pending->replacement_lookahead_arm.reset();
  pending->state = ResolvedPreparedMotionExecutionStateDTO::kDispatched;
  pending->replacement_observation->phase = PreparedMotionReplacementPhaseDTO::kCommitted;
}

Result<ExecutionKernel::ReplacementSourceIdentity> ExecutionKernel::replacement_source_identity(
    const std::uint64_t execution_id) const {
  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
  }
  if (!session) return Result<ReplacementSourceIdentity>::Err(ErrorCode::kMissingReference);
  // Capture the immutable dispatch identity together. The backend checks
  // that exact generation, goal and digest under its own participant lock.
  ReplacementSourceIdentity identity;
  {
    std::lock_guard lock(session->mutex);
    if (session->execution_id != execution_id ||
        session->state != ResolvedPreparedMotionExecutionStateDTO::kDispatched ||
        !session->last_dispatched_participant || session->backend_execution_generation == 0U)
      return Result<ReplacementSourceIdentity>::Err(
          MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_stale));
    identity.digest = session->last_dispatched_participant->prepared_contract_digest;
    identity.goal = session->authority.execution_request.binding.controller_goal_id;
    identity.generation = session->backend_execution_generation;
  }
  const auto status = sm_.status();
  if (status.execution_id != execution_id || status.state != ExecutionState::kExecuting ||
      status.fact ||
      addressed_stop_fence_execution_id_.load(std::memory_order_acquire) == execution_id) {
    return Result<ReplacementSourceIdentity>::Err(
        MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_stale));
  }
  return Result<ReplacementSourceIdentity>::Ok(std::move(identity));
}

bool ExecutionKernel::replacement_source_awaits_report(const std::uint64_t execution_id) const {
  const auto identity = replacement_source_identity(execution_id);
  return identity.ok() &&
         execution_backend_.ReplacementSourceAwaitsReport(
             execution_id, identity.value().generation, identity.value().goal,
             identity.value().digest);
}

bool ExecutionKernel::AwaitMotionReplacementSource(const std::uint64_t execution_id) {
  // Stored before the check (seq_cst): a publication the check misses is
  // followed by the worker's read of this value (OD-662).
  replacement_source_awaited_execution_id_.store(execution_id, std::memory_order_seq_cst);
  if (replacement_source_awaits_report(execution_id)) return true;
  auto expected = execution_id;
  (void)replacement_source_awaited_execution_id_.compare_exchange_strong(
      expected, 0U, std::memory_order_seq_cst);
  return false;
}

void ExecutionKernel::report_awaited_replacement_source(const std::uint64_t execution_id,
                                                         const bool ended) {
  if (replacement_source_awaited_execution_id_.load(std::memory_order_seq_cst) != execution_id)
    return;
  if (replacement_source_awaits_report(execution_id)) return;
  auto expected = execution_id;
  if (!replacement_source_awaited_execution_id_.compare_exchange_strong(
          expected, 0U, std::memory_order_seq_cst))
    return;
  emit_event({ended ? KernelEventType::kReplacementSourceEnded : KernelEventType::kReplacementSourceReported,
              execution_id, clock_.now(), {}, {},
              std::nullopt, {}});
}

Result<PreparedMotionReplacementSourceDTO> ExecutionKernel::CaptureMotionReplacementSource(
    const std::uint64_t execution_id) const {
  const auto identity = replacement_source_identity(execution_id);
  if (!identity.ok()) return Result<PreparedMotionReplacementSourceDTO>::Err(identity.error());
  const auto generation = identity.value().generation;
  const auto& goal = identity.value().goal;
  const auto& digest = identity.value().digest;
  auto captured = execution_backend_.CaptureReplacementSource(execution_id, generation, goal, digest);
  if (!captured.ok()) return captured;
  const auto& source = captured.value();
  if (source.execution_id != execution_id ||
      source.execution_generation != generation || source.goal != goal ||
      source.prepared_contract_digest != digest ||
      source.binding_epoch != source.controller_sample.binding_epoch || !source.progress.valid ||
      source.progress.terminal ||
      source.progress.execution_generation != source.execution_generation ||
      source.progress.trajectory_time_ns < 0 ||
      source.progress.source_timestamp_ns != source.controller_sample.source_stamp_ns ||
      source.progress.received_timestamp_ns != source.controller_sample.local_receipt_stamp_ns)
    return Result<PreparedMotionReplacementSourceDTO>::Err(
        MakeError(kErrorExecutionRejected, ErrorReason::motion_replacement_source_sample_mismatch));
  return captured;
}

Result<ResolvedPreparedMotionExecutionSnapshotDTO> ExecutionKernel::ObservePreparedMotion(
    const std::uint64_t execution_id) const {
  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
    if (!session || session->execution_id != execution_id)
      session = pending_prepared_motion_session_;
  }
  if (!session) {
    return Result<ResolvedPreparedMotionExecutionSnapshotDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::prepared_motion_session_missing));
  }
  std::unique_lock lock(session->mutex);
  if (session->execution_id != execution_id) {
    return Result<ResolvedPreparedMotionExecutionSnapshotDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::prepared_motion_execution_id_mismatch));
  }
  if ((session->backend_execution_generation != 0U) !=
      static_cast<bool>(session->last_dispatched_participant))
    return Result<ResolvedPreparedMotionExecutionSnapshotDTO>::Err(
        MakeError(kErrorInvariantViolation, ErrorReason::prepared_motion_dispatch_source_invalid));
  // A committed send that the addressed Stop's stage refused ended cancelled
  // before dispatch (`end_send_refused_by_addressed_stop`): resolved.
  if (session->dispatch_gate.load(std::memory_order_acquire) ==
          PreparedMotionDispatchGate::kCommitted &&
      session->state != ResolvedPreparedMotionExecutionStateDTO::kDispatched &&
      !(session->state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch &&
        session->send_outcome_known.load(std::memory_order_acquire)) &&
      !session->authority.replacement)
    return Result<ResolvedPreparedMotionExecutionSnapshotDTO>::Err(
        MakeError(kErrorInvariantViolation, ErrorReason::prepared_motion_dispatch_outcome_unresolved));
  std::optional<ResolvedPreparedMotionSpringColdResultDTO> cold;
  if (session->spring_cold_product) {
    const auto& product = *session->spring_cold_product;
    cold = ResolvedPreparedMotionSpringColdResultDTO{
        product.reserved_execution_id,
        product.cancelled ? ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch
                          : product.state,
        product.participant, product.error};
  }
  const auto generation = session->backend_execution_generation;
  ResolvedPreparedMotionExecutionSnapshotDTO snapshot{
      session->execution_id, session->state, session->participant,
      session->backend_prepare_result, session->error, std::nullopt,
      session->last_dispatched_participant, session->replacement_observation, std::move(cold)};
  snapshot.prepared_used = session->prepared_used;
  lock.unlock();
  // The participant retains a cursor only for the exact generation. A
  // concurrent retirement cannot supply a successor's cursor to this snapshot.
  if (snapshot.last_dispatched_participant) {
    snapshot.stopped_trajectory_time_s = execution_backend_.stopped_trajectory_time_s(generation);
    if (const auto cursor = snapshot.stopped_trajectory_time_s) {
      const auto* motion = std::get_if<PreparedMotionExecutionDTO>(
          &snapshot.last_dispatched_participant->payload);
      // A position off the dispatched path says nothing: progress unknown.
      if (!std::isfinite(*cursor) || *cursor < 0.0 || !motion || motion->trajectory.waypoints.empty() ||
          *cursor > motion->trajectory.waypoints.back().time_from_start_s)
        snapshot.stopped_trajectory_time_s.reset();
    }
  }
  return Result<ResolvedPreparedMotionExecutionSnapshotDTO>::Ok(std::move(snapshot));
}

Result<void> ExecutionKernel::DispatchPreparedMotion(
    const std::uint64_t execution_id, const ContentDigest& prepared_contract_digest) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
    if (!session || session->execution_id != execution_id)
      session = pending_prepared_motion_session_;
  }
  if (!session) {
    return Result<void>::Err(MakeError(kErrorMissingReference, ErrorReason::prepared_motion_session_missing));
  }
  {
    std::lock_guard lock(session->mutex);
    if (session->execution_id != execution_id) {
      return Result<void>::Err(MakeError(kErrorMissingReference, ErrorReason::prepared_motion_execution_id_mismatch));
    }
    if (session->state != ResolvedPreparedMotionExecutionStateDTO::kPrepared ||
        !session->participant ||
        session->participant->prepared_contract_digest != prepared_contract_digest) {
      return Result<void>::Err(
          MakeError(kErrorInvalidRequest, ErrorReason::prepared_motion_dispatch_mismatch));
    }
    session->dispatch_requested = true;
    session->state = ResolvedPreparedMotionExecutionStateDTO::kDispatchRequested;
  }
  session->changed.notify_all();
  // The worker services a replacement's progress at once (OD-524 (1)).
  execution_backend_.WakeWaiters();
  return Result<void>::Ok();
}

Result<void> ExecutionKernel::CancelPreparedMotion(const std::uint64_t execution_id) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
    if (!session || session->execution_id != execution_id)
      session = pending_prepared_motion_session_;
  }
  if (!session) {
    return Result<void>::Err(MakeError(kErrorMissingReference, ErrorReason::prepared_motion_session_missing));
  }
  if (session->authority.replacement) {
    bool sent_refusal = false;
    {
      std::lock_guard lock(session->mutex);
      if (session->execution_id != execution_id)
        return Result<void>::Err(ErrorCode::kMissingReference);
      if (session->authority.replacement->blend_token)
        (void)session->authority.replacement->blend_token->Fence();
      const bool no_effect =
          session->replacement_observation &&
          session->replacement_observation->phase == PreparedMotionReplacementPhaseDTO::kNoEffect;
      if (session->spring_cold_product) session->spring_cold_product->cancelled = true;
      if (session->state == ResolvedPreparedMotionExecutionStateDTO::kDispatched ||
          (session->dispatch_gate.load(std::memory_order_acquire) ==
               PreparedMotionDispatchGate::kCommitted &&
           !no_effect))
        sent_refusal = true;
      if (!sent_refusal) {
        session->cancel_requested = true;
        session->state = ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
        auto open = PreparedMotionDispatchGate::kOpen;
        (void)session->dispatch_gate.compare_exchange_strong(
            open, PreparedMotionDispatchGate::kFencedBeforeDispatch, std::memory_order_acq_rel);
      }
    }
    session->replacement_cancellation.request_stop();
    session->changed.notify_all();
    // The worker services a replacement's progress at once (OD-524 (1)).
    execution_backend_.WakeWaiters();
    if (sent_refusal)
      return Result<void>::Err(
          MakeError(kErrorExecutionRejected));
    return Result<void>::Ok();
  }
  {
    std::lock_guard lock(session->mutex);
    if (session->execution_id != execution_id) {
      return Result<void>::Err(MakeError(kErrorMissingReference, ErrorReason::prepared_motion_execution_id_mismatch));
    }
    if (session->state == ResolvedPreparedMotionExecutionStateDTO::kDispatched ||
        session->dispatch_gate.load(std::memory_order_acquire) ==
            PreparedMotionDispatchGate::kCommitted) {
      return Result<void>::Err(
          MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::prepared_motion_already_dispatched));
    }
    if (session->state == ResolvedPreparedMotionExecutionStateDTO::kPreparationFailed ||
        session->state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch) {
      return Result<void>::Ok();
    }
    session->cancel_requested = true;
    session->state = ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
  }
  session->changed.notify_all();
  // The worker services a replacement's progress at once (OD-524 (1)).
  execution_backend_.WakeWaiters();
  request_active_planning_cancel(execution_id);
  request_active_validation_cancel("prepared_motion_cancelled_pre_dispatch");
  return Result<void>::Ok();
}

Result<bool> ExecutionKernel::RetireCancelledPreparedMotion(const std::uint64_t candidate_id) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<bool>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  return retire_prepared_motion_membership_for_recovery(candidate_id, 0U);
}

Result<bool> ExecutionKernel::RetireRebuiltUnknownPreparedMotion(
    const std::uint64_t source_id, const std::uint64_t candidate_id) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<bool>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  if (source_id == 0U) return Result<bool>::Err(ErrorCode::kInvalidRequest);
  return retire_prepared_motion_membership_for_recovery(candidate_id, source_id);
}

Result<bool> ExecutionKernel::retire_prepared_motion_membership_for_recovery(
    const std::uint64_t candidate_id, const std::uint64_t rebuilt_source_id) {
  std::unique_lock lifecycle_lock(lifecycle_mutex_);
  if (worker_retirement_in_progress_locked())
    return Result<bool>::Ok(false);
  std::shared_ptr<PreparedMotionSession> pending;
  std::shared_ptr<PreparedMotionSession> source;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    pending = pending_prepared_motion_session_;
    source = active_prepared_motion_session_;
  }
  // Replay acknowledges only this already completed old membership retirement;
  // it cannot cancel, dispatch or retire the promoted identity.
  for (const auto& resident : {pending, source}) {
    if (rebuilt_source_id != 0U) break;
    if (!resident) continue;
    std::lock_guard lock(resident->mutex);
    if (resident->spring_promotion_receipt &&
        resident->spring_promotion_receipt->abandoned_id == candidate_id &&
        resident->spring_promotion_receipt->promoted_id == resident->execution_id)
      return Result<bool>::Ok(true);
  }
  if (!pending || pending->execution_id != candidate_id)
    return Result<bool>::Err(ErrorCode::kMissingReference);
  bool rebuilt_unknown = false;
  if (rebuilt_source_id != 0U) {
    const auto rebuilt_capture = capture_recovery_authority_locked();
    rebuilt_unknown =
        rebuilt_capture.execution_id == rebuilt_source_id &&
        rebuilt_capture.execution_state == ExecutionState::kInterventionRequired &&
        rebuilt_capture.terminal_effect == ParticipantEffectKnowledge::kEffectUncertain &&
        rebuilt_capture.owner_rebuild_rest_qualified && rebuilt_capture.terminal_cleanup_complete &&
        !rebuilt_capture.stronger_authority_active && source &&
        source->execution_id == rebuilt_source_id && pending->authority.replacement &&
        pending->authority.replacement->source.execution_id == rebuilt_source_id &&
        execution_backend_.owner_rebuild_unknown_candidate(rebuilt_source_id, candidate_id);
  }
  if (rebuilt_source_id != 0U && !rebuilt_unknown)
    return Result<bool>::Err(ErrorCode::kExecutionRejected);
  std::optional<StopEventId> settled_stop_event;
  {
    std::lock_guard lock(pending->mutex);
    const bool no_effect =
        pending->dispatch_gate.load(std::memory_order_acquire) ==
            PreparedMotionDispatchGate::kFencedBeforeDispatch ||
        (pending->replacement_observation &&
         pending->replacement_observation->phase == PreparedMotionReplacementPhaseDTO::kNoEffect);
    bool source_stop_settled = false;
    if ((!no_effect || pending->spring_cold_product) && source && pending->authority.replacement &&
        addressed_participant_stop_settlement_ && addressed_motion_stop_recovery_evidence_) {
      std::lock_guard source_lock(source->mutex);
      const auto& captured = pending->authority.replacement->source;
      const auto& settlement = *addressed_participant_stop_settlement_;
      const auto& evidence = *addressed_motion_stop_recovery_evidence_;
      const auto status = sm_.status();
      source_stop_settled =
          source->execution_id == captured.execution_id &&
          source->backend_execution_generation == captured.execution_generation &&
          source->participant &&
          source->participant->prepared_contract_digest == captured.prepared_contract_digest &&
          settlement.execution_id == captured.execution_id &&
          settlement.controller_goal_id == captured.goal &&
          evidence.execution_id == captured.execution_id && evidence.backend_stop_confirmed &&
          evidence.stop_event_id == settlement.stop_event_id &&
          status.execution_id == captured.execution_id &&
          recovery_execution_state_locked(status) == ExecutionState::kStopped && status.fact &&
          status.fact->effect == ParticipantEffectKnowledge::kEffectSettled &&
          pending->backend_prepare_result &&
          pending->backend_prepare_result->state == PrepareParticipantResultStateDTO::kPrepared;
      if (source_stop_settled) settled_stop_event = settlement.stop_event_id;
    }
    // A timeout can win the controller-answer race without an addressed
    // Stop event. Only A's exact settled timeout, after the physical worker
    // quiesces, permits the same backend retirement proof as a settled Stop.
    if (!source_stop_settled && !rebuilt_unknown && !no_effect && source &&
        pending->authority.replacement && pending->authority.replacement->blend_token) {
      const auto& context = *pending->authority.replacement;
      if (context.blend_token->state() == ExecutionDispatchToken::State::kAdmitted &&
          context.blend_token->blend_decision() == ExecutionDispatchToken::BlendDecision::kStopped) {
        const auto status = sm_.status();
        std::lock_guard source_lock(source->mutex);
        if (source->execution_id != context.source.execution_id ||
            source->backend_execution_generation != context.source.execution_generation ||
            status.execution_id != context.source.execution_id)
          return Result<bool>::Err(ErrorCode::kExecutionRejected);
        if (!status.fact || status.fact->effect != ParticipantEffectKnowledge::kEffectSettled ||
            !status.fact->error || status.fact->error->code != kErrorExecutionTimeout)
          return Result<bool>::Ok(false);
        source_stop_settled = true;
      }
    }
    if ((!pending->cancel_requested || !no_effect) && !source_stop_settled && !rebuilt_unknown)
      return Result<bool>::Err(ErrorCode::kExecutionRejected);
    if (rebuilt_unknown && pending->spring_cold_product) return Result<bool>::Ok(false);
    if (pending->spring_cold_product && !pending->spring_cold_product->cancelled &&
        !pending->cancel_requested) {
      const auto& spring = *pending->spring_cold_product->authority.replacement->spring_return;
      if (!settled_stop_event || !spring.stage ||
          *settled_stop_event != spring.stage->stop_event_id)
        return Result<bool>::Err(ErrorCode::kExecutionRejected);
    }
    if (!pending->preparation_completed) return Result<bool>::Ok(false);
    if (source_stop_settled && ((!worker_signals_.complete() && (worker_thread_.joinable() || execution_worker_retiring_)) ||
                                completion_publication_execution_id_.load(
                                    std::memory_order_acquire) == source->execution_id))
      return Result<bool>::Ok(false);
  }
  if (replacement_preparation_thread_.joinable()) {
    if (replacement_preparation_thread_.get_id() == std::this_thread::get_id())
      return Result<bool>::Ok(false);
    replacement_worker_retiring_ = true;
    auto replacement_worker = std::move(replacement_preparation_thread_);
    lifecycle_lock.unlock();
    MANYFORGE_REPLACEMENT_JOIN_TEST_POINT();
    replacement_worker.join();
    lifecycle_lock.lock();
    replacement_worker_retiring_ = false;
    lifecycle_worker_retirement_cv_.notify_all();
  }
  if (pending->backend_prepare_result &&
      pending->backend_prepare_result->state == PrepareParticipantResultStateDTO::kPrepared) {
    if (rebuilt_unknown &&
        !execution_backend_.owner_rebuild_unknown_candidate(rebuilt_source_id, candidate_id))
      return Result<bool>::Err(ErrorCode::kExecutionRejected);
    // This also proves a sent candidate ended under the same scoped Stop;
    // source settlement alone never certifies the candidate's effect.
    const auto retired = execution_backend_.RetirePreparedExecution(candidate_id);
    if (!retired.ok()) return Result<bool>::Err(retired.error());
  }
  // Preparation may have acquired the hold before any backend product existed.
  // The worker has joined, so it cannot acquire a new hold after this release.
  if (!pending->authority.replacement->blend_token) {
    const auto released = execution_backend_.EndReplacementPreparationScaleHold(candidate_id);
    if (!released.ok()) return Result<bool>::Err(released.error());
  }
  std::lock_guard lock(prepared_motion_session_mutex_);
  if (pending_prepared_motion_session_ != pending)
    return Result<bool>::Err(ErrorCode::kStaleGeneration);
  std::lock_guard session_lock(pending->mutex);
  if (pending->spring_cold_product && !pending->spring_cold_product->cancelled &&
      !pending->cancel_requested && settled_stop_event &&
      pending->spring_cold_product->state ==
          ResolvedPreparedMotionExecutionStateDTO::kColdPrepared &&
      pending->spring_cold_product->participant && pending->spring_cold_product->execution &&
      !pending->spring_cold_product->error) {
    auto cold = std::move(*pending->spring_cold_product);
    pending->spring_cold_product.reset();
    pending->spring_promotion_receipt.emplace(PreparedMotionSession::SpringPromotionReceipt{
        candidate_id, cold.reserved_execution_id, *settled_stop_event});
    pending->authority = std::move(cold.authority);
    pending->execution_id = cold.reserved_execution_id;
    pending->participant = std::move(cold.participant);
    pending->replacement_execution = std::move(cold.execution);
    pending->replacement_collision_trajectory = std::move(cold.collision_trajectory);
    pending->state = ResolvedPreparedMotionExecutionStateDTO::kColdPrepared;
    pending->backend_prepare_result.reset();
    pending->backend_execution_generation = 0U;
    pending->last_dispatched_participant.reset();
    pending->replacement_observation.reset();
    pending->replacement_correlation.reset();
    pending->replacement_lookahead_arm.reset();
    pending->replacement_projection.reset();
    pending->error.reset();
    pending->dispatch_requested = false;
    pending->worker_parked = false;
    pending->replacement_failure_notified = false;
    pending->dispatch_gate.store(PreparedMotionDispatchGate::kOpen, std::memory_order_release);
    return Result<bool>::Ok(true);
  }
  // Cancelled/failed data has no promotion authority. Its old physical debt
  // was nevertheless retired above by the same exact backend proof.
  pending_prepared_motion_session_.reset();
  return Result<bool>::Ok(true);
}

Result<std::uint64_t> ExecutionKernel::PrepareCapabilityCommand(
    ResolvedPreparedCapabilityCommandExecutionRequestDTO) {
  // Addressed commands have their own focused participant. Sharing this motion
  // lifecycle would make an arm Stop/Reset affect an unrelated gripper.
  return Result<std::uint64_t>::Err(ErrorCode::kUnsupportedCapability);
}
Result<ResolvedPreparedCapabilityCommandSnapshotDTO>
ExecutionKernel::ObservePreparedCapabilityCommand(std::uint64_t) const {
  return Result<ResolvedPreparedCapabilityCommandSnapshotDTO>::Err(
      ErrorCode::kUnsupportedCapability);
}
Result<GripperCommandResultDTO> ExecutionKernel::DispatchPreparedCapabilityCommand(
    std::uint64_t, const ContentDigest&, const ControllerGoalId&) {
  return Result<GripperCommandResultDTO>::Err(ErrorCode::kUnsupportedCapability);
}
Result<void> ExecutionKernel::CancelPreparedCapabilityCommand(std::uint64_t) {
  return Result<void>::Err(ErrorCode::kUnsupportedCapability);
}

Result<uint64_t> ExecutionKernel::execute_impl(
    const ExecuteRequestDTO& request, std::shared_ptr<PreparedMotionSession> prepared_session,
    std::optional<ProjectionRevisionDTO> latched_scene) {
  EventDeferralScope event_scope(*this);
  MANYFORGE_PRE_EXECUTE_TEST_POINT();
  // OD-619: the pre-planning sync (a lane's pending re-arm rebind, which may
  // wait for its robot) runs before `lifecycle_mutex_`, so a Stop never
  // waits behind it; its refusal is reported at admission, as before.
  auto sync_result = execution_backend_.sync_observed_state_before_planning();
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
  auto speculative = take_speculative_motion(
      lifecycle_lock,
      prepared_session && !prepared_session->authority.replacement &&
              !prepared_session->authority.continuation
          ? prepared_session->authority.prepared_request_id : std::nullopt);
  last_completed_execution_id_.reset();
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const bool cold_reuse = prepared_session && prepared_session->authority.replacement &&
                         prepared_session->authority.replacement->spring_return;
  std::shared_ptr<const PreparedOperationParticipantDTO> cold_product;
  if (cold_reuse) {
    std::lock_guard owner_lock(prepared_motion_session_mutex_);
    std::lock_guard session_lock(prepared_session->mutex);
    if (pending_prepared_motion_session_ != prepared_session ||
        prepared_session->state != ResolvedPreparedMotionExecutionStateDTO::kColdPrepared ||
        !prepared_session->spring_activation_stop_event || prepared_session->cancel_requested ||
        !prepared_session->participant || !prepared_session->replacement_execution)
      return Result<uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::spring_return_activation_stale));
    cold_product = prepared_session->participant;
  }
  clear_runtime_collision_state_projection();
  if (worker_retirement_in_progress_locked()) {
    return Result<uint64_t>::Err(
        MakeError(kErrorExecutionRejected, ErrorReason::worker_retirement_in_progress));
  }

  const auto admission_status = sm_.status();
  if (admission_status.state != ExecutionState::kIdle && !admission_status.fact.has_value()) {
    return Result<uint64_t>::Err(ErrorCode::kExecutionRejected);
  }
  if (!retire_execute_worker(lifecycle_lock, cold_reuse)) {
    return Result<uint64_t>::Err(
        MakeError(kErrorExecutionRejected, ErrorReason::worker_retirement_self_thread));
  }
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  planning_reset_requested_.store(false, std::memory_order_release);

  if (const auto& fact = admission_status.fact; fact.has_value()) {
    // A computed completion is retired only by its acknowledgement. An
    // execution whose effect settlement is unknown requires an explicit
    // recovery action, never an implicit retirement by the next admission:
    // that would erase the operator intervention boundary with no audit event.
    if (fact->kind == ParticipantExecutionFactKind::kComputedCompletion) {
      return Result<uint64_t>::Err(ErrorCode::kExecutionRejected);
    }
    if (fact->effect == ParticipantEffectKnowledge::kEffectUncertain) {
      link::ErrorDetailsInvalidRequestT details;
      details.participant_fact = to_string(fact->kind);
      return Result<uint64_t>::Err(
          MakeError(kErrorInvalidRequest, ErrorReason::intervention_required, std::move(details)));
    }
    // Motion-free retirement of the previous ended execution.
    if (const auto retired = retire_prepared_motion_membership(
            cold_reuse ? prepared_session.get() : nullptr); !retired.ok()) {
      return Result<uint64_t>::Err(retired.error());
    }
    sm_.retire();
    clear_active_request_correlation();
    auto snapshot = execution_backend_.get_execution_snapshot();
    snapshot.timestamp_ns = clock_.now();
    snapshot.execution_id = 0;
    snapshot.move_id.clear();
    snapshot.state = ExecutionState::kIdle;
    snapshot.progress = 0.0;
    snapshot.error.reset();
    publish_execution_snapshot(std::move(snapshot));
    emit_event({KernelEventType::kStateTransition,
                admission_status.execution_id,
                clock_.now(),
                admission_status.state,
                ExecutionState::kIdle,
                std::nullopt,
                {{"reason", "ended_execution_retired_by_admission"}}});
  } else if (const auto retired = retire_prepared_motion_membership(
                 cold_reuse ? prepared_session.get() : nullptr); !retired.ok()) {
    return Result<uint64_t>::Err(retired.error());
  }

  if (!std::isfinite(request.timeouts.planning_timeout_s) ||
      request.timeouts.planning_timeout_s <= 0.0) {
    return Result<uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::invalid_planning_timeout));
  }
  if (!std::isfinite(request.timeouts.execution_timeout_s) ||
      request.timeouts.execution_timeout_s <= 0.0) {
    return Result<uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::invalid_execution_timeout));
  }
  if (request.timeouts.zero_speed_hold_timeout_s.has_value() &&
      (!std::isfinite(*request.timeouts.zero_speed_hold_timeout_s) ||
       *request.timeouts.zero_speed_hold_timeout_s <= 0.0)) {
    return Result<uint64_t>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::invalid_zero_speed_hold_timeout));
  }

  const uint64_t exec_id = cold_reuse ? prepared_session->execution_id
                                    : next_execution_id_.load(std::memory_order_relaxed);
  if (exec_id == std::numeric_limits<std::uint64_t>::max()) {
    return Result<uint64_t>::Err(MakeError(kErrorExecutionRejected, ErrorReason::execution_id_exhausted));
  }
  // The previous prepared membership has retired. Its addressed Stop receipt
  // remains in the owner's history, but cannot own this new execution.
  addressed_motion_stop_recovery_evidence_.reset();
  addressed_participant_stop_settlement_.reset();
  addressed_stop_containment_.reset();
  addressed_stop_fence_execution_id_.store(0U, std::memory_order_release);
  if (!cold_reuse) next_execution_id_.store(exec_id + 1U, std::memory_order_relaxed);
  auto prev_state = sm_.status().state;
  sm_.set_execution_id(exec_id);
  // D27: the motion's joint names and TCP frames, for where it ends.
  executing_frames_.store(std::make_shared<const ExecutingFrames>(ExecutingFrames{
                              exec_id, request.binding.model_group_binding.compiled_joint_names,
                              compiled_frame_name(request.binding.tcp_frame),
                              compiled_frame_name(request.binding.base_frame)}),
                          std::memory_order_release);
  set_active_request_correlation(request);
  if (request.initial_runtime_scale.has_value()) {
    auto scale_acceptance = set_runtime_scale(*request.initial_runtime_scale);
    if (!scale_acceptance.ok()) {
      clear_active_request_correlation();
      sm_.set_execution_id(0);
      return Result<uint64_t>::Err(scale_acceptance.error());
    }
  }
  auto transition = sm_.try_transition(ExecutionState::kPlanning);
  if (!transition.ok()) {
    clear_active_request_correlation();
    sm_.set_execution_id(0);
    return Result<uint64_t>::Err(ErrorCode::kInternalError);
  }

  worker_signals_.mark_started();
  stop_collision_monitoring(RuntimeCollisionMonitorRelease::kResetOrTeardown);

  emit_event({KernelEventType::kStateTransition,
              exec_id,
              clock_.now(),
              prev_state,
              ExecutionState::kPlanning,
              std::nullopt,
              {}});

  ExecutionSnapshot admission_snapshot;
  admission_snapshot.timestamp_ns = clock_.now();
  admission_snapshot.execution_id = exec_id;
  admission_snapshot.move_id = request.move_id;
  admission_snapshot.state = ExecutionState::kPlanning;
  admission_snapshot.progress = 0.0;
  publish_execution_snapshot(std::move(admission_snapshot));

  const auto finish_admission_without_worker = [&]() { finish_execute_worker(); };

  const auto reject_admission = [&](ErrorDTO error) -> Result<uint64_t> {
    const auto rejected_from_state = sm_.status().state;
    sm_.retire();
    clear_active_request_correlation();
    sm_.set_execution_id(0);
    auto snapshot = execution_backend_.get_execution_snapshot();
    snapshot.timestamp_ns = clock_.now();
    snapshot.execution_id = 0;
    snapshot.move_id.clear();
    snapshot.state = ExecutionState::kIdle;
    snapshot.progress = 0.0;
    snapshot.error.reset();
    publish_execution_snapshot(std::move(snapshot));
    if (rejected_from_state != ExecutionState::kIdle) {
      emit_event({KernelEventType::kStateTransition,
                  exec_id,
                  clock_.now(),
                  rejected_from_state,
                  ExecutionState::kIdle,
                  std::nullopt,
                  {{"reason", "execute_admission_rejected"}}});
    }
    finish_admission_without_worker();
    return Result<uint64_t>::Err(std::move(error));
  };

  if (!sync_result.ok()) {
    return reject_admission(sync_result.error());
  }

  // OD-420 (A): latched by the caller before any lock was taken.
  const auto& synchronized_scene = latched_scene;

  auto retained_scene_result = [&]() -> Result<RetainedSceneSnapshotLease> {
    if (!cold_reuse) return retain_current_scene_snapshot_lease_inventory(exec_id, request.move_id);
    // The staged spring successor runs on the latest scene; the runtime
    // monitor covers scene changes since staging.
    std::lock_guard lock(prepared_session->mutex);
    return Result<RetainedSceneSnapshotLease>::Ok(
        std::move(prepared_session->replacement_execution->retained_scene));
  }();
  if (!retained_scene_result.ok()) {
    return reject_admission(std::move(retained_scene_result.error()));
  }
  auto retained_scene = std::move(retained_scene_result.value());
  const auto projection_binding = retained_scene.binding();
  if (!projection_binding.valid()) {
    return reject_admission(MakeError(kErrorExecutionRejected, ErrorReason::planner_projection_binding_invalid));
  }
  if (synchronized_scene.has_value() &&
      !ProjectionIsSameOrForwardInLineage(projection_binding.projection_revision,
                                           *synchronized_scene)) {
    return reject_admission(
        MakeError(kErrorExecutionRejected, ErrorReason::planning_scene_synchronization_raced));
  }
  ExecuteRequestDTO resolved_request(request);
  std::shared_ptr<const CollisionClearanceMargins> rule_margins;
  if (!cold_reuse) {
    retained_scene.capture_cell_rules(cell_collision_rules());
    auto installed = install_contact_rules(resolved_request.collision_rules, *retained_scene.cell_rules(),
                                           retained_scene.mutable_inventory());
    if (!installed.ok()) {
      return reject_admission(installed.error());
    }
    rule_margins = std::move(installed.value());
  }
  set_active_request_correlation(resolved_request);

  std::optional<RobotStateDTO> synced_state;
  auto observed_start = observed_state_.current_state(clock_.now());
  if (observed_start.ok()) {
    synced_state = std::move(observed_start.value());
  }

  std::optional<ProgramFrameResolutionContextDTO> resolution_context;
  const auto continuation = prepared_session ? prepared_session->authority.continuation : nullptr;
  if (!continuation && (request.target_mode == MotionTargetModeDTO::kRelative ||
                        request.goal_frame_reference.has_value())) {
    if (!synced_state.has_value()) {
      return reject_admission(
          MakeError(kErrorStartStateMismatch, request.target_mode == MotionTargetModeDTO::kRelative
                                                  ? ErrorReason::relative_start_state_unavailable
                                                  : ErrorReason::goal_frame_start_state_unavailable));
    }
    auto captured = capture_motion_references(
        request, retained_scene.inventory(), observed_state_, reference_resolver_, clock_.now());
    if (!captured.ok()) return reject_admission(captured.error());
    resolution_context.emplace(std::move(captured.value()));
  }
  auto resolved_motion =
      continuation ? Result<ResolvedMotionSpecDTO>::Ok(continuation->motion)
                   : resolve_motion_target(
                         request, resolution_context.has_value() ? &*resolution_context : nullptr,
                         reference_resolver_);
  if (!resolved_motion.ok()) {
    const auto cache_key = trajectory_cache_key(request);
    if (request.cache_mode != CacheMode::kDisable && cache_.contains(cache_key)) {
      cache_.invalidate(cache_key);
      emit_event({KernelEventType::kCacheInvalidated,
                  0,
                  clock_.now(),
                  {},
                  {},
                  std::nullopt,
                  {{"move_id", request.move_id}, {"reason", "goal_unverifiable"}}});
      std::lock_guard<std::mutex> metrics_lock(metrics_mutex_);
      metrics_.cache_invalidations++;
    }
    return reject_admission(resolved_motion.error());
  }
  resolved_request.motion = std::move(resolved_motion.value());
  if (continuation) resolved_request.cache_mode = CacheMode::kDisable;

  if (!synced_state.has_value()) {
    return reject_admission(MakeError(kErrorStartStateMismatch, ErrorReason::planning_start_state_unavailable));
  }
  if (!cold_reuse) {
    auto dynamic_start_contacts = discover_dynamic_carried_start_contacts(
        retained_scene.mutable_inventory(), *synced_state, exec_id);
    if (!dynamic_start_contacts.ok()) return reject_admission(dynamic_start_contacts.error());
    resolved_request.dynamically_discovered_start_contact_count = dynamic_start_contacts.value();
    install_collision_clearance(std::move(rule_margins), retained_scene.mutable_inventory(),
                                *synced_state, exec_id);
  }

  PreparedExecutionStart prepared;
  if (cold_reuse) {
    const auto& motion = std::get<PreparedMotionExecutionDTO>(cold_product->payload);
    const auto start = cached_trajectory_matches_current_start(
        motion.trajectory, *synced_state, request.tolerances.joint_position_tol_rad);
    const auto goal = cached_trajectory_matches_request_goal(kinematics_, motion.trajectory, resolved_request);
    if (!start.compatible || !goal.compatible)
      return reject_admission(MakeError(kErrorStartStateMismatch, ErrorReason::spring_return_start_or_target_changed));
    prepared.trajectory = motion.trajectory;
  }
  // OD-603: retain all ordinary Start checks and authoritative validation.
  // A stale candidate falls through to the ordinary preview/cache/plan path.
  if (speculative && speculative->run == resolved_request.binding.program_run_id) {
    auto& candidate = *speculative->ready;
    if (candidate.scene_revision == retained_scene.binding().projection_revision &&
        candidate.intent_identity == trajectory_cache_intent_identity(resolved_request) &&
        cached_trajectory_matches_current_start(candidate.trajectory, *synced_state,
                                               request.tolerances.joint_position_tol_rad).compatible &&
        cached_trajectory_matches_request_goal(kinematics_, candidate.trajectory,
                                               resolved_request).compatible) {
      prepared.cache_hit = true;
      prepared.trajectory = std::move(candidate.trajectory);
      prepared.cache_planning_attempt_index = candidate.planning_attempt_index;
      std::lock_guard lock(prepared_session->mutex);
      prepared_session->prepared_used = true;
    }
  }
  // W12 (OD-470 (az)): a submit of the robot's previewed intent from an
  // unchanged robot state (the preview's start, within the joint tolerance the
  // trajectory cache uses) in an unchanged scene executes the previewed
  // trajectory instead of planning again; like any stored trajectory it is
  // validated again before dispatch. The slot serves one submit.
  if (auto previewed = std::exchange(previewed_trajectory_, std::nullopt);
      previewed && !cold_reuse && !prepared.cache_hit &&
      previewed->scene_revision == retained_scene.binding().projection_revision &&
      previewed->intent_identity == trajectory_cache_intent_identity(resolved_request) &&
      cached_trajectory_matches_current_start(previewed->trajectory, *synced_state,
                                              request.tolerances.joint_position_tol_rad)
          .compatible) {
    prepared.cache_hit = true;
    prepared.trajectory = std::move(previewed->trajectory);
    prepared.cache_planning_attempt_index = previewed->planning_attempt_index;
  }
  const auto cache_key = trajectory_cache_key(resolved_request);
  if (!prepared.cache_hit && !cold_reuse && resolved_request.cache_mode != CacheMode::kDisable) {
    // A stored trajectory for this slot and intent is only a candidate: the
    // ordinary validation gate checks it against the latest scene, and a
    // failure re-plans.
    auto cache_lookup =
        cache_.lookup(cache_key, trajectory_cache_intent_identity(resolved_request));
    if (cache_lookup.disposition == TrajectoryCacheLookupDisposition::kFound) {
      auto& cached = *cache_lookup.trajectory;
      const auto goal_match =
          cached_trajectory_matches_request_goal(kinematics_, cached, resolved_request);
      const auto start_match =
          synced_state.has_value()
              ? cached_trajectory_matches_current_start(cached, *synced_state,
                                                        request.tolerances.joint_position_tol_rad)
              : incompatible_cache("start_state_changed");
      if (goal_match.compatible && start_match.compatible) {
        prepared.cache_hit = true;
        prepared.trajectory = std::move(cached);
        prepared.cache_planning_attempt_index = cache_lookup.planning_attempt_index;
      } else {
        cache_.invalidate(cache_key);
        prepared.cache_invalidated = true;
        prepared.cache_invalidation_reason =
            !start_match.compatible ? start_match.reason : goal_match.reason;
      }
    } else if (cache_lookup.disposition == TrajectoryCacheLookupDisposition::kIntentMismatch) {
      prepared.cache_invalidated = true;
      prepared.cache_invalidation_reason = "planner_intent_changed";
    } else {
      prepared.cache_miss = true;
    }
  }

  const auto initial_state = (cold_reuse || prepared.cache_hit)
                                 ? ExecutionState::kValidating
                                 : ExecutionState::kPlanning;
  if (initial_state != ExecutionState::kPlanning) {
    auto cache_hit_transition = sm_.try_transition(initial_state);
    if (!cache_hit_transition.ok()) {
      clear_active_request_correlation();
      sm_.set_execution_id(0);
      finish_admission_without_worker();
      return Result<uint64_t>::Err(ErrorCode::kInternalError);
    }
    emit_event({KernelEventType::kStateTransition,
                exec_id,
                clock_.now(),
                ExecutionState::kPlanning,
                initial_state,
                std::nullopt,
                {}});
  }

  if (prepared.cache_invalidated) {
    emit_event({KernelEventType::kCacheInvalidated,
                exec_id,
                clock_.now(),
                {},
                {},
                std::nullopt,
                {{"move_id", request.move_id}, {"reason", prepared.cache_invalidation_reason}}});
    std::lock_guard<std::mutex> metrics_lock(metrics_mutex_);
    metrics_.cache_invalidations++;
  }

  if (prepared.cache_hit) {
    emit_event({KernelEventType::kCacheHit, exec_id, clock_.now(), {}, {}, std::nullopt, {}});
    std::lock_guard<std::mutex> metrics_lock(metrics_mutex_);
    metrics_.cache_hits++;
  } else {
    if (prepared.cache_miss) {
      emit_event({KernelEventType::kCacheMiss,
                  exec_id,
                  clock_.now(),
                  {},
                  {},
                  std::nullopt,
                  {{"move_id", request.move_id}}});
      std::lock_guard<std::mutex> metrics_lock(metrics_mutex_);
      metrics_.cache_misses++;
    }
    emit_event({KernelEventType::kPlanStarted, exec_id, clock_.now(), {}, {}, std::nullopt, {}});
  }

  ExecutionSnapshot snapshot;
  snapshot.timestamp_ns = clock_.now();
  snapshot.execution_id = exec_id;
  snapshot.move_id = request.move_id;
  snapshot.state = initial_state;
  snapshot.progress = 0.0;
  auto snapshot_state = observed_state_.current_state(clock_.now());
  if (snapshot_state.ok()) {
    snapshot.joint_positions_rad = std::move(snapshot_state.value().positions_rad);
  }
  publish_execution_snapshot(std::move(snapshot));

  if (prepared_session) {
    {
      std::lock_guard session_lock(prepared_session->mutex);
      prepared_session->execution_id = exec_id;
    }
    std::lock_guard active_lock(prepared_motion_session_mutex_);
    active_prepared_motion_session_ = prepared_session;
    if (cold_reuse && pending_prepared_motion_session_ == prepared_session)
      pending_prepared_motion_session_.reset();
  }

  auto worker_start_gate = std::make_shared<WorkerStartGate>();
  const auto worker_generation = ++execute_worker_generation_;
  worker_thread_ = std::jthread(
      [this, request_copy = std::move(resolved_request), exec_id,
       cached_trajectory = (cold_reuse || prepared.cache_hit)
                               ? std::make_optional(std::move(prepared.trajectory))
                               : std::nullopt,
       cached_planning_attempt_index = prepared.cache_planning_attempt_index,
       retained_scene = std::move(retained_scene),
       prepared_session = std::move(prepared_session),
       worker_start_gate](std::stop_token st) mutable {
        static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_exec_worker"));
        ExecutionWorkerScope worker_scope(this);
        MotionWorkerScope motion_worker_scope(this);
        if (!worker_start_gate->wait(st)) {
          return;
        }
        async_execute_worker(st, std::move(request_copy), exec_id, std::move(cached_trajectory),
                             cached_planning_attempt_index, std::move(retained_scene),
                             std::move(prepared_session));
      });

  lifecycle_lock.unlock();
  event_scope.flush();
  {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    const auto status = sm_.status();
    const bool should_start_worker =
        status.execution_id == exec_id && !status.fact.has_value() &&
        (status.state == ExecutionState::kPlanning || status.state == ExecutionState::kValidating);
    if (!should_start_worker) {
      const bool same_worker = worker_generation == execute_worker_generation_;
      if (same_worker && worker_thread_.joinable()) {
        worker_thread_.request_stop();
      }
      if (same_worker) {
        worker_signals_.mark_complete();
      }
    }
    worker_start_gate->release();
  }
  return Result<uint64_t>::Ok(exec_id);
}

AddressedParticipantStopFenceResult ExecutionKernel::fence_addressed_participant_stop(
    const std::uint64_t execution_id) noexcept {
  // Call (1), under the addressed owner's state lock: the linearising part
  // only (stop state model §3.1 E2). Every send path claims a dispatch gate
  // by compare-and-swap from open before it sends (the session worker in
  // `async_execute_worker`, the replacement sender in
  // `service_motion_replacement`, which also refuses while the fence id names
  // its source), so once a gate is fenced here nothing can be dispatched
  // through it. Everything else is call (2), after the owner's unlock.
  AddressedParticipantStopFenceResult result;
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return result;
  if (execution_id == 0U) return result;
  // seq_cst: pairs with the worker's report of its send outcome
  // (`report_dispatch_outcome`), read below as `send_outcome_known`.
  addressed_stop_fence_execution_id_.store(execution_id, std::memory_order_seq_cst);

  std::shared_ptr<PreparedMotionSession> session;
  std::shared_ptr<PreparedMotionSession> pending;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
    pending = pending_prepared_motion_session_;
  }
  if (pending && pending->authority.replacement &&
      pending->authority.replacement->source.execution_id == execution_id) {
    if (const auto& token = pending->authority.replacement->blend_token) {
      (void)token->Fence();
      (void)token->FenceBlendAcceptance();
    }
    auto open = PreparedMotionDispatchGate::kOpen;
    if (pending->dispatch_gate.compare_exchange_strong(
            open, PreparedMotionDispatchGate::kFencedBeforeDispatch, std::memory_order_acq_rel)) {
      result.closed_gates |=
          static_cast<std::uint8_t>(AddressedParticipantStopFenceGate::kPendingReplacement);
    }
  }
  if (!session || session->execution_id != execution_id) {
    result.disposition = AddressedParticipantStopFenceDisposition::kUnknown;
    return result;
  }

  auto expected = PreparedMotionDispatchGate::kOpen;
  if (session->dispatch_gate.compare_exchange_strong(
          expected, PreparedMotionDispatchGate::kFencedBeforeDispatch, std::memory_order_acq_rel,
          std::memory_order_acquire)) {
    result.closed_gates |=
        static_cast<std::uint8_t>(AddressedParticipantStopFenceGate::kActiveSession);
    result.disposition = AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch;
    return result;
  }
  result.disposition = expected == PreparedMotionDispatchGate::kFencedBeforeDispatch
                           ? AddressedParticipantStopFenceDisposition::kEffectPreventedBeforeDispatch
                           : AddressedParticipantStopFenceDisposition::kDispatchCommitted;
  // Committed, and the worker's send has not returned yet: whether the goal
  // went out is known only when it reports (to this Stop: the fence id is
  // stored above).
  result.send_outcome_pending =
      result.disposition == AddressedParticipantStopFenceDisposition::kDispatchCommitted &&
      !session->send_outcome_known.load(std::memory_order_seq_cst);
  return result;
}

void ExecutionKernel::complete_addressed_participant_stop_fence(
    const std::uint64_t execution_id, const std::uint8_t closed_gates) noexcept {
  // Call (2), after the addressed owner's unlock and before it publishes the
  // participant's Stop lane: the rest of the former fence. It holds no
  // session pointer across the unlock; it re-reads them and acts only on
  // sessions that still belong to `execution_id`. Only wake-ups and cancels of
  // work that call (1) already made undispatchable happen here.
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  if (execution_id == 0U) return;
  discard_speculative_successor(execution_id);
  revoke_runtime_collision_lookahead_clear_permits();
  if (closed_gates == 0U) return;

  std::shared_ptr<PreparedMotionSession> session;
  std::shared_ptr<PreparedMotionSession> pending;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
    pending = pending_prepared_motion_session_;
  }
  if ((closed_gates &
       static_cast<std::uint8_t>(AddressedParticipantStopFenceGate::kPendingReplacement)) != 0U &&
      pending && pending->authority.replacement &&
      pending->authority.replacement->source.execution_id == execution_id) {
    {
      std::lock_guard pending_lock(pending->mutex);
      pending->cancel_requested = true;
      pending->state = ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
    }
    pending->replacement_cancellation.request_stop();
    pending->changed.notify_all();
    // The worker services a replacement's progress at once (OD-524 (1)).
    execution_backend_.WakeWaiters();
  }
  if ((closed_gates &
       static_cast<std::uint8_t>(AddressedParticipantStopFenceGate::kActiveSession)) == 0U ||
      !session || session->execution_id != execution_id) {
    return;
  }
  {
    std::lock_guard session_lock(session->mutex);
    session->cancel_requested = true;
    session->state = ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch;
  }
  session->changed.notify_all();
  // The worker services a replacement's progress at once (OD-524 (1)).
  execution_backend_.WakeWaiters();
  try {
    request_active_planning_cancel(execution_id);
    request_active_validation_cancel("addressed_stop_fenced_before_dispatch");
  } catch (...) {
    // The dispatch fence is already committed by call (1). Cancellation
    // wakeups are best-effort here and must not turn a noexcept Stop fence
    // into process termination.
  }
}

Result<AddressedParticipantStopSettlementDTO> ExecutionKernel::settle_addressed_participant_stop(
    const AddressedParticipantStopSettlementRequestDTO& request) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<AddressedParticipantStopSettlementDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const auto& containment = request.containment;
  const auto stop_event_id = request.stop_event_id;
  const auto dispatched_containment_complete =
      !request.effect_prevented_before_dispatch &&
      containment.outcome == ParticipantStopStageOutcomeDTO::kSucceeded &&
      !containment.error.has_value() &&
      containment.attempt_disposition != StopStageAttemptDispositionDTO::kNotDispatched &&
      std::all_of(
          containment.evidence_items.begin(), containment.evidence_items.end(),
          [](const auto& item) { return item.state == StopEvidenceItemStateDTO::kSatisfied; });
  const auto no_effect_cancellation_complete =
      request.effect_prevented_before_dispatch &&
      containment.outcome == ParticipantStopStageOutcomeDTO::kSucceeded &&
      !containment.error.has_value() &&
      containment.attempt_disposition == StopStageAttemptDispositionDTO::kNotDispatched &&
      !containment.actual_provider_contract_mode.has_value() &&
      !containment.recoverable_substitution_reason.has_value() &&
      !containment.controller_acknowledgement_sequence.has_value() &&
      !containment.source_epoch.has_value() && !containment.source_sequence.has_value() &&
      containment.evidence_items.empty();
  if (request.execution_id == 0U || !stop_event_id.nonzero() ||
      (!dispatched_containment_complete && !no_effect_cancellation_complete) ||
      containment.request.stop_event_id != stop_event_id) {
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::addressed_participant_stop_settlement_handoff_invalid));
  }

  if (request.payload_kind == OperationParticipantPayloadKind::kCapabilityCommand) {
    return Result<AddressedParticipantStopSettlementDTO>::Err(ErrorCode::kUnsupportedCapability);
  }

  std::shared_ptr<PreparedMotionSession> session;
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    session = active_prepared_motion_session_;
  }
  if (!session) {
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::addressed_motion_stop_session_missing));
  }

  EventDeferralScope event_scope(*this);
  std::unique_lock lifecycle_lock(lifecycle_mutex_);
  {
    std::lock_guard session_lock(session->mutex);
    const auto& binding = session->authority.execution_request.binding;
    const bool expected_session_state =
        request.effect_prevented_before_dispatch
            ? session->state == ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch
            : session->state == ResolvedPreparedMotionExecutionStateDTO::kDispatched;
    if (session->execution_id != request.execution_id || !expected_session_state ||
        containment.request.operation_id != binding.operation_id ||
        containment.request.participant_id != binding.participant_id ||
        containment.request.controller_goal_id != binding.controller_goal_id) {
      // Typed details name each field that did not match.
      link::ErrorDetailsStateMismatchT details;
      details.current_execution_id = session->execution_id;
      const auto mismatch = [&](const char* field) { details.mismatched_fields.emplace_back(field); };
      if (session->execution_id != request.execution_id) mismatch("execution_id");
      if (!expected_session_state) {
        mismatch("session_state");
        details.session_state = prepared_motion_state_name(session->state);
        details.expected_session_state = prepared_motion_state_name(
            request.effect_prevented_before_dispatch
                ? ResolvedPreparedMotionExecutionStateDTO::kCancelledPreDispatch
                : ResolvedPreparedMotionExecutionStateDTO::kDispatched);
        details.dispatch_gate = prepared_motion_dispatch_gate_name(
            session->dispatch_gate.load(std::memory_order_acquire));
      }
      if (containment.request.operation_id != binding.operation_id) mismatch("operation_id");
      if (containment.request.participant_id != binding.participant_id) mismatch("participant_id");
      if (containment.request.controller_goal_id != binding.controller_goal_id)
        mismatch("controller_goal_id");
      return Result<AddressedParticipantStopSettlementDTO>::Err(
          MakeError(kErrorMissingReference, ErrorReason::addressed_motion_stop_execution_mismatch,
                    std::move(details)));
    }
    if (!request.effect_prevented_before_dispatch) {
      const auto valid_containment = ValidateParticipantStopStageResult(
          containment, session->authority.stop_readiness, session->authority.binding,
          binding.resources);
      if (!valid_containment.ok()) {
        return Result<AddressedParticipantStopSettlementDTO>::Err(valid_containment.error());
      }
    }
  }

  const auto before = sm_.status();
  if (before.execution_id != request.execution_id) {
    link::ErrorDetailsStateMismatchT details;
    details.current_execution_id = before.execution_id;
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError(kErrorMissingReference, ErrorReason::addressed_motion_stop_execution_mismatch,
                  std::move(details)));
  }
  if (addressed_participant_stop_settlement_.has_value()) {
    if (addressed_participant_stop_settlement_->execution_id == request.execution_id &&
        addressed_participant_stop_settlement_->stop_event_id == stop_event_id) {
      return Result<AddressedParticipantStopSettlementDTO>::Ok(
          *addressed_participant_stop_settlement_);
    }
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::addressed_motion_stop_identity_conflict));
  }
  // The participant only records the addressed owner's containment for its
  // ended execution; the owner commits the operation outcome. A pre-dispatch
  // cancellation must already carry its cancelled-before-dispatch fact. A
  // dispatched execution may still be ending, may have ended by the fenced
  // Stop, or may have completed just before the Stop was accepted; a local
  // failure fact keeps its own cause rather than becoming an ordinary Stop.
  const auto& fact = before.fact;
  const bool contained_failure = fact && is_settled_execution_failure(*fact);
  if (request.effect_prevented_before_dispatch) {
    if (!fact.has_value() || fact->kind != ParticipantExecutionFactKind::kCancelledBeforeDispatch) {
      link::ErrorDetailsInvalidRequestT details;
      if (fact.has_value()) details.participant_fact = to_string(fact->kind);
      return Result<AddressedParticipantStopSettlementDTO>::Err(
          MakeError(kErrorInvalidRequest,
                    ErrorReason::addressed_participant_stop_settlement_not_ready,
                    std::move(details)));
    }
  } else if (before.state != ExecutionState::kExecuting ||
             (fact.has_value() &&
              fact->kind != ParticipantExecutionFactKind::kComputedCompletion &&
              fact->kind != ParticipantExecutionFactKind::kPreemptedByAddressedStop &&
              !contained_failure)) {
    link::ErrorDetailsInvalidRequestT details;
    details.state = to_string(before.state);
    if (fact.has_value()) {
      details.participant_fact = to_string(fact->kind);
      details.participant_effect = to_string(fact->effect);
    }
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::addressed_motion_stop_state_invalid,
                  std::move(details)));
  }

  control_command_epoch_.fetch_add(1, std::memory_order_acq_rel);
  revoke_runtime_collision_lookahead_clear_permits();
  // For a pre-dispatch cancellation, true means the participant backend
  // confirmed effect containment by preserving the dispatch fence; the
  // request's kNotDispatched disposition retains the distinction from a
  // physical Stop command in immutable aggregate history.
  addressed_motion_stop_recovery_evidence_ = AddressedMotionStopRecoveryEvidenceDTO{
      request.execution_id, stop_event_id, true};
  if (!fact.has_value()) {
    stop_collision_monitoring(RuntimeCollisionMonitorRelease::kTerminalQuiesced);
    (void)settle_execution(request.execution_id, active_correlation_.move_id(),
                           ParticipantExecutionFact{
                               ParticipantExecutionFactKind::kPreemptedByAddressedStop,
                               ParticipantEffectKnowledge::kEffectSettled, std::nullopt},
                           "addressed_stop_participant_settlement",
                           execution_backend_.get_execution_snapshot());
  }
  auto assessment = refresh_recovery_assessment_locked(
      request.effect_prevented_before_dispatch ? "addressed_cancelled_before_dispatch_settlement"
                                               : "addressed_stopped_participant_settlement");
  const bool recovery_matches = contained_failure
                                    ? failed_not_retry_admissible(assessment)
                                    : assessment.execution_state == ExecutionState::kStopped &&
                                          assessment.recovery_class == RecoveryClass::kOrdinaryOperatorStop &&
                                          ((assessment.status == RecoveryAssessmentStatus::kRetryReady &&
                                            assessment.retry_admissible) ||
                                           stopped_awaiting_terminal_cleanup(assessment));
  if (assessment.execution_id != request.execution_id || !recovery_matches ||
      !assessment.backend_stop_confirmed ||
      assessment.stop_event_id != stop_event_id.value()) {
    addressed_motion_stop_recovery_evidence_.reset();
    (void)refresh_recovery_assessment_locked("addressed_stopped_settlement_rejected");
    return Result<AddressedParticipantStopSettlementDTO>::Err(
        MakeError(kErrorInvariantViolation, ErrorReason::addressed_motion_stop_recovery_settlement_invalid));
  }
  addressed_stop_containment_ = containment;
  addressed_participant_stop_settlement_ = AddressedParticipantStopSettlementDTO{
      request.execution_id,
      stop_event_id,
      containment.request.operation_id,
      containment.request.participant_id,
      containment.request.controller_goal_id,
      std::move(assessment), contained_failure ? fact : std::nullopt};
  return Result<AddressedParticipantStopSettlementDTO>::Ok(*addressed_participant_stop_settlement_);
}

bool ExecutionKernel::control_command_epoch_matches(
    std::optional<std::uint64_t> expected_epoch) const {
  return !expected_epoch.has_value() ||
         *expected_epoch == control_command_epoch_.load(std::memory_order_acquire);
}

ResetResultDTO ExecutionKernel::reset_after_certified_containment(
    const std::uint64_t execution_id, std::optional<std::uint64_t> expected_epoch) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return ResetResultDTO{false, MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready)};
  EventDeferralScope event_scope(*this);
  const LifecyclePreemption preemption(*this);
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
  if (!control_command_epoch_matches(expected_epoch)) {
    return ResetResultDTO{false, stale_control_command_error()};
  }
  const auto before = sm_.status();
  if (execution_id == 0U || before.execution_id != execution_id ||
      before.state == ExecutionState::kIdle) {
    link::ErrorDetailsInvalidRequestT details;
    details.current_execution_id = before.execution_id;
    return ResetResultDTO{
        false, MakeError(kErrorInvalidRequest, ErrorReason::certified_containment_execution_mismatch,
                         std::move(details))};
  }
  if (worker_retirement_in_progress_locked()) {
    return ResetResultDTO{
        false, MakeError(kErrorInvalidRequest, ErrorReason::worker_retirement_in_progress)};
  }

  // The addressed owner has already certified containment. This path only
  // retires local execution machinery and the prepared membership; it never
  // resets the backend, commands motion, issues another Stop or waits for
  // another Stop policy decision. Robot positions are preserved.
  revoke_runtime_collision_lookahead_clear_permits();
  planning_reset_requested_.store(true, std::memory_order_release);
  request_active_planning_cancel(execution_id);
  request_active_validation_cancel("certified_containment_reset");
  // The drain waits for monitor callbacks: Reset is visibly retiring and
  // holds no lifecycle lock meanwhile (other calls answer
  // `worker_retirement_in_progress`).
  execution_worker_retiring_ = true;
  lifecycle_lock.unlock();
  stop_collision_monitoring(RuntimeCollisionMonitorRelease::kResetOrTeardown, std::nullopt,
                            /*drain_callbacks=*/true);
  lifecycle_lock.lock();
  execution_worker_retiring_ = false;
  lifecycle_worker_retirement_cv_.notify_all();
  if (!control_command_epoch_matches(expected_epoch)) {
    return ResetResultDTO{false, stale_control_command_error()};
  }
  if (!retire_execute_worker(lifecycle_lock, /*containment_already_certified=*/true)) {
    return ResetResultDTO{
        false, MakeError(kErrorInvalidRequest, ErrorReason::worker_retirement_self_thread)};
  }
  if (!control_command_epoch_matches(expected_epoch)) {
    return ResetResultDTO{false, stale_control_command_error()};
  }
  // Cleanup has joined the worker. Take its final execution facts while
  // the prepared session still proves whether dispatch ever happened.
  auto capture = capture_execution_authority_locked();
  auto retired = retire_prepared_motion_membership();
  if (!retired.ok() &&
      HasReason(retired.error(), ErrorReason::prepared_execution_not_quiescent)) {
    // Reset issues the lane's hard stop and completes once the backend is
    // quiescent (OD-524 (1)): the wait wakes on the controller's reports, a
    // Stop stage's end or the binding's loss, never on a period, and holds
    // no lock; meanwhile other lifecycle calls answer
    // `worker_retirement_in_progress`.
    execution_worker_retiring_ = true;
    lifecycle_lock.unlock();
    try {
      // An accepted cancel, or an execution already ended (its Stop stages
      // may still be in flight), ends the wait. A cancel not dispatched or
      // not confirmed has no end to wait for: retirement below reports the
      // still running execution. Teardown ends the wait.
      const auto stopped = execution_backend_.stop();
      if (stopped.accepted || stopped.not_in_flight())
        execution_backend_.WaitUntilQuiescent(reset_wait_teardown_.get_token());
    } catch (...) {
      // Retirement below reports whether the backend became quiescent.
    }
    lifecycle_lock.lock();
    execution_worker_retiring_ = false;
    lifecycle_worker_retirement_cv_.notify_all();
    if (!control_command_epoch_matches(expected_epoch)) {
      return ResetResultDTO{false, stale_control_command_error()};
    }
    // The failed retirement retained the session across the unlocked drain.
    capture = capture_execution_authority_locked();
    retired = retire_prepared_motion_membership();
  }
  if (!retired.ok()) {
    return ResetResultDTO{false, retired.error()};
  }
  // The execution worker and its completion publication have finished.
  // Take the final decision before Idle clears the execution and Stop
  // evidence. Only the addressed owner receives it, with the Reset result.
  // Lifecycle ordering excludes every writer of recovery_assessment_.
  capture.captured_at_ns = clock_.now();
  capture.observed_state = recovery_readiness_tracker_.last_sample();
  capture.observed_state_qualified =
      recovery_readiness_tracker_.evaluate(recovery_readiness_policy(), capture.captured_at_ns);
  auto retirement_recovery = build_recovery_assessment(capture, recovery_assessment_.assessment_revision);
  if (!recovery_assessment_semantically_differs(recovery_assessment_, retirement_recovery))
    retirement_recovery.assessment_revision = recovery_assessment_.assessment_revision;
  sm_.retire();
  sm_.set_execution_id(0U);
  clear_active_request_correlation();
  auto snapshot = execution_backend_.get_execution_snapshot();
  snapshot.timestamp_ns = clock_.now();
  snapshot.execution_id = 0U;
  snapshot.move_id.clear();
  snapshot.state = ExecutionState::kIdle;
  snapshot.progress = 0.0;
  snapshot.error.reset();
  publish_execution_snapshot(std::move(snapshot));
  emit_event({KernelEventType::kStateTransition,
              execution_id,
              clock_.now(),
              before.state,
              ExecutionState::kIdle,
              std::nullopt,
              {{"reason", "reset_after_certified_containment"}}});
  if (recovery_freshness_deadline_handle_ != 0 &&
      cancel_scoped_deadline_if_attached(recovery_freshness_deadline_handle_)) {
    recovery_freshness_deadline_handle_ = 0;
    recovery_freshness_deadline_ns_ = 0;
  }
  addressed_motion_stop_recovery_evidence_.reset();
  addressed_participant_stop_settlement_.reset();
  addressed_stop_containment_.reset();
  addressed_stop_fence_execution_id_.store(0U, std::memory_order_release);
  recovery_readiness_tracker_.reset();
  planning_reset_requested_.store(false, std::memory_order_release);
  (void)refresh_recovery_assessment_locked("certified_containment_reset_accepted");
  return ResetResultDTO{
      true, std::nullopt,
      std::make_shared<const KernelRecoveryAssessmentDTO>(std::move(retirement_recovery))};
}

AcknowledgeCompletedResultDTO ExecutionKernel::acknowledge_completed(
    uint64_t execution_id, std::optional<std::uint64_t> expected_epoch) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return AcknowledgeCompletedResultDTO{false, MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready)};
  EventDeferralScope event_scope(*this);
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);

  if (!control_command_epoch_matches(expected_epoch)) {
    return AcknowledgeCompletedResultDTO{false, stale_control_command_error()};
  }
  const auto status = sm_.status();
  if (!status.fact.has_value() ||
      status.fact->kind != ParticipantExecutionFactKind::kComputedCompletion) {
    link::ErrorDetailsInvalidRequestT details;
    details.state = to_string(status.state);
    if (status.fact.has_value()) details.participant_fact = to_string(status.fact->kind);
    return AcknowledgeCompletedResultDTO{
        false, MakeError(kErrorInvalidRequest, ErrorReason::wrong_state, std::move(details))};
  }
  if (status.execution_id != execution_id) {
    link::ErrorDetailsInvalidRequestT details;
    details.current_execution_id = status.execution_id;
    return AcknowledgeCompletedResultDTO{
        false,
        MakeError(kErrorInvalidRequest, ErrorReason::mismatched_execution_id, std::move(details))};
  }
  if (completion_publication_execution_id_.load(std::memory_order_acquire) == execution_id) {
    link::ErrorDetailsKernelRefusalT details;
    details.retryable = decltype(details.retryable)::value_type::v_true;
    details.execution_id = execution_id;
    return AcknowledgeCompletedResultDTO{
        false, MakeError(kErrorExecutionRejected, ErrorReason::terminal_publication_in_progress,
                         std::move(details))};
  }

  if (!retire_execute_worker(lifecycle_lock)) {
    link::ErrorDetailsKernelRefusalT details;
    details.retryable = decltype(details.retryable)::value_type::v_true;
    return AcknowledgeCompletedResultDTO{
        false, MakeError(kErrorExecutionRejected, ErrorReason::terminal_publication_in_progress,
                         std::move(details))};
  }
  if (!control_command_epoch_matches(expected_epoch)) {
    return AcknowledgeCompletedResultDTO{false, stale_control_command_error()};
  }
  if (const auto retired = retire_prepared_motion_membership(); !retired.ok()) {
    return AcknowledgeCompletedResultDTO{false, retired.error()};
  }
  last_completed_execution_id_ = execution_id;
  sm_.retire();
  ExecutionSnapshot last_completed_snapshot = sm_.latest_snapshot();
  sm_.set_execution_id(0);
  active_correlation_.clear_move_id();

  ExecutionSnapshot snapshot;
  snapshot.timestamp_ns = clock_.now();
  snapshot.execution_id = 0;
  snapshot.state = ExecutionState::kIdle;
  snapshot.progress = 0.0;
  snapshot.joint_positions_rad = std::move(last_completed_snapshot.joint_positions_rad);
  publish_execution_snapshot(std::move(snapshot));

  emit_event({KernelEventType::kCompletedAcknowledged,
              execution_id,
              clock_.now(),
              {},
              {},
              std::nullopt,
              {{"acknowledged_execution_id", std::to_string(execution_id)}}});
  emit_event({KernelEventType::kStateTransition,
              execution_id,
              clock_.now(),
              status.state,
              ExecutionState::kIdle,
              std::nullopt,
              {{"reason", "computed_completion_acknowledged"}}});
  {
    // Cleared AFTER the acknowledgement events: they are the closing
    // bracket of this execution's story and must still carry its
    // request-correlation stamp.
    active_correlation_.clear_program_run_and_action_span();
  }
  active_correlation_.clear_collision_rule_id();

  return AcknowledgeCompletedResultDTO{true, std::nullopt};
}

Result<void> ExecutionKernel::apply_acknowledge_and_continue_locked(const std::string& principal_id,
                                                                    const std::string& reason) {
  const auto status = sm_.status();
  const auto recovery_state = recovery_execution_state_locked(status);
  if (principal_id.empty()) {
    link::ErrorDetailsInvalidRequestT details;
    details.state = to_string(recovery_state);
    return Result<void>::Err(MakeError(kErrorInvalidRequest, ErrorReason::recovery_principal_missing,
                                       std::move(details)));
  }
  if (recovery_state != ExecutionState::kInterventionRequired) {
    link::ErrorDetailsInvalidRequestT details;
    details.state = to_string(recovery_state);
    return Result<void>::Err(MakeError(kErrorInvalidRequest, ErrorReason::recovery_state_invalid,
                                       std::move(details)));
  }

  // apply_recovery_action_impl is the sole caller. Its coherent assessment
  // transaction has already classified the intervention and checked the
  // qualified observed-state source. Do not re-read the backend here: that
  // would create a second authority and could block while lifecycle_mutex_ is
  // held. This helper owns mutation only.
  auto snapshot = sm_.latest_snapshot();
  sm_.retire();

  const auto prev_state = recovery_state;
  const auto prev_execution_id = status.execution_id;
  sm_.set_execution_id(0);
  active_correlation_.clear_move_id();

  snapshot.timestamp_ns = clock_.now();
  snapshot.execution_id = 0;
  snapshot.move_id.clear();
  snapshot.state = ExecutionState::kIdle;
  snapshot.progress = 0.0;
  snapshot.error.reset();
  publish_execution_snapshot(std::move(snapshot));

  emit_event({KernelEventType::kInterventionAcknowledged,
              prev_execution_id,
              clock_.now(),
              {},
              {},
              std::nullopt,
              {{"principal_id", principal_id},
               {"reason", reason},
               {"prev_state", to_string(prev_state)},
               {"recovery_mode", "acknowledge_and_continue"},
               {"backend_reset_performed", "false"}}});
  emit_event({KernelEventType::kStateTransition,
              prev_execution_id,
              clock_.now(),
              prev_state,
              ExecutionState::kIdle,
              std::nullopt,
              {{"reason", "intervention_acknowledged_for_retry"}}});

  {
    // Cleared AFTER the acknowledgement/recovery boundary events: they are
    // part of this run's incident story and must carry request correlation.
    active_correlation_.clear_program_run_and_action_span();
  }
  active_correlation_.clear_collision_rule_id();
  return Result<void>::Ok();
}

namespace {

bool is_retryable_failed_validation_error(const ErrorDTO& error) {
  if (error.code == kErrorSceneChangedDuringValidation || error.code == kErrorValidationCollision ||
      error.code == kErrorContactRuleViolation) {
    return true;
  }
  return HasReason(error, ErrorReason::validation_failed);
}

}  // namespace

Result<void> ExecutionKernel::apply_retry_after_scene_repair_locked(const std::string& principal_id,
                                                                    const std::string& reason) {
  const auto status = sm_.status();
  const auto recovery_state = recovery_execution_state_locked(status);
  if (principal_id.empty()) {
    link::ErrorDetailsInvalidRequestT details;
    details.state = to_string(recovery_state);
    return Result<void>::Err(MakeError(kErrorInvalidRequest, ErrorReason::recovery_principal_missing,
                                       std::move(details)));
  }
  if (recovery_state != ExecutionState::kFailed) {
    link::ErrorDetailsInvalidRequestT details;
    details.state = to_string(recovery_state);
    return Result<void>::Err(MakeError(kErrorInvalidRequest, ErrorReason::recovery_state_invalid,
                                       std::move(details)));
  }

  // The assessment transaction already classified the published failure as a
  // retryable validation boundary or a never-dispatched prepared failure.
  // Consume that immutable publication rather than issuing a backend RPC
  // under lifecycle_mutex_.
  const auto failed_snapshot = sm_.latest_snapshot();
  if (!failed_snapshot.error.has_value()) {
    return Result<void>::Err(MakeError(kErrorInvalidRequest, ErrorReason::failed_validation_error_missing));
  }
  if (!is_retryable_failed_validation_error(*failed_snapshot.error) &&
      !failed_preparation_never_dispatched_locked()) {
    auto error = MakeError(kErrorInvalidRequest, ErrorReason::failed_validation_not_retryable);
    SetCause(error, *failed_snapshot.error);
    return Result<void>::Err(std::move(error));
  }

  auto backend_snapshot = failed_snapshot;
  sm_.retire();

  const auto prev_execution_id = status.execution_id;
  sm_.set_execution_id(0);
  active_correlation_.clear_move_id();

  backend_snapshot.timestamp_ns = clock_.now();
  backend_snapshot.execution_id = 0;
  backend_snapshot.move_id.clear();
  backend_snapshot.state = ExecutionState::kIdle;
  backend_snapshot.progress = 0.0;
  backend_snapshot.error.reset();
  publish_execution_snapshot(std::move(backend_snapshot));

  emit_event({KernelEventType::kFailedValidationAcknowledged,
              prev_execution_id,
              clock_.now(),
              {},
              {},
              std::nullopt,
              {{"principal_id", principal_id},
               {"reason", reason},
               {"prev_state", to_string(recovery_state)},
               {"error_code", failed_snapshot.error->code}}});
  emit_event({KernelEventType::kStateTransition,
              prev_execution_id,
              clock_.now(),
              ExecutionState::kFailed,
              ExecutionState::kIdle,
              std::nullopt,
              {{"reason", "failed_validation_retry_acknowledged"}}});

  { active_correlation_.clear_program_run_and_action_span(); }
  active_correlation_.clear_collision_rule_id();
  return Result<void>::Ok();
}

KernelRecoveryAssessmentDTO ExecutionKernel::get_recovery_assessment() const {
  std::lock_guard<std::mutex> lock(recovery_assessment_mutex_);
  return recovery_assessment_;
}

void ExecutionKernel::NotifyOwnerRebuilt() noexcept {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  schedule_recovery_assessment_refresh("owner_rebuilt");
}

RecoveryReadinessPolicy ExecutionKernel::recovery_readiness_policy() const {
  RecoveryReadinessPolicy policy;
  policy.require_measured_observation = config_.recovery_require_measured_observation;
  policy.ready_dwell_ns = config_.recovery_ready_dwell_ns;
  policy.ready_min_samples = config_.recovery_ready_min_samples;
  return policy;
}

RecoveryAuthorityCapture ExecutionKernel::capture_execution_authority_locked() {
  RecoveryAuthorityCapture capture;
  capture.control_command_epoch = control_command_epoch_.load(std::memory_order_acquire);
  const auto status = sm_.status();
  capture.execution_id = status.execution_id;
  capture.execution_state = recovery_execution_state_locked(status);
  if (status.fact) capture.terminal_effect = status.fact->effect;
  capture.terminal_cleanup_complete =
      (!(worker_thread_.joinable() || execution_worker_retiring_) || worker_signals_.complete()) &&
      completion_publication_execution_id_.load(std::memory_order_acquire) != status.execution_id;
  capture.stronger_authority_active =
      worker_retirement_in_progress_locked();
  capture.addressed_motion_stop_evidence = addressed_motion_stop_recovery_evidence_;
  const auto& fact_error =
      status.fact.has_value() ? status.fact->error : std::optional<ErrorDTO>{};
  if (capture.execution_state == ExecutionState::kFailed) {
    const auto never_dispatched = failed_preparation_never_dispatched_locked();
    capture.failed_preparation_never_dispatched = never_dispatched != nullptr;
    if (status.fact.has_value()) {
      capture.failed_execution_effect = status.fact->effect;
    }
    if (never_dispatched) {
      std::lock_guard session_lock(never_dispatched->mutex);
      capture.failed_validation_conclusive_collision =
          never_dispatched->conclusive_collision_failure;
    }
    capture.failed_validation_retryable =
        (fact_error.has_value() && is_retryable_failed_validation_error(*fact_error)) ||
        capture.failed_preparation_never_dispatched;
    if (fact_error.has_value()) {
      capture.failed_validation_code = fact_error->code;
      if (fact_error->reason.has_value()) {
        capture.failed_validation_reason = link::EnumNameErrorReason(*fact_error->reason);
      }
    }
  }
  return capture;
}

RecoveryAuthorityCapture ExecutionKernel::capture_recovery_authority_locked() {
  // Caller holds lifecycle_mutex_: every fact below is read once, in the
  // documented lock order, and cannot be replaced by a concurrent lifecycle
  // command while captured.
  auto capture = capture_execution_authority_locked();
  const auto observed_sample = capture_observed_state_evidence(
      execution_backend_.observed_robot_state_publication(), clock_.now(),
      config_.recovery_at_rest_velocity_threshold_rad_s);
  const auto rebuild = execution_backend_.owner_rebuild_observation();
  capture.owner_rebuild_pending = rebuild && rebuild->first == capture.execution_id &&
      ((capture.execution_id == 0U && capture.execution_state == ExecutionState::kIdle) ||
       (capture.execution_id != 0U &&
        capture.execution_state == ExecutionState::kInterventionRequired &&
        capture.terminal_effect == ParticipantEffectKnowledge::kEffectUncertain));
  const auto active_rebuild = capture.owner_rebuild_pending ? rebuild : std::nullopt;
  if (active_rebuild != recovery_rebuild_marker_) {
    recovery_readiness_tracker_.reset();
    recovery_rebuild_marker_ = active_rebuild;
    recovery_rebuild_rest_qualified_ = false;
  }
  if (observed_sample.has_value()) {
    capture.observed_state = *observed_sample;
    if (!capture.owner_rebuild_pending || observed_sample->sequence >= rebuild->second) {
      capture.observed_state_qualified = recovery_readiness_tracker_.update(
          *observed_sample, config_.recovery_observed_joint_order_token, recovery_readiness_policy(),
          clock_.now());
    } else {
      recovery_readiness_tracker_.reset();
    }
  } else {
    recovery_readiness_tracker_.reset();
  }
  if (capture.owner_rebuild_pending && capture.observed_state_qualified &&
      !recovery_rebuild_rest_qualified_) {
    recovery_rebuild_rest_qualified_ = true;
    execution_backend_.record_owner_rebuild_rest(capture.execution_id);
  }
  capture.owner_rebuild_rest_qualified =
      capture.owner_rebuild_pending && recovery_rebuild_rest_qualified_;
  capture.captured_at_ns = clock_.now();
  return capture;
}

ExecutionState ExecutionKernel::recovery_execution_state_locked(
    const ExecutionStatus& status) const {
  // Recovery classification still lives here until it moves to the addressed
  // Kernel; it reads the participant facts, never an operation outcome the
  // participant committed.
  if (!status.fact.has_value()) {
    return status.state;
  }
  if (addressed_motion_stop_recovery_evidence_.has_value() &&
      addressed_motion_stop_recovery_evidence_->execution_id == status.execution_id &&
      status.fact->kind != ParticipantExecutionFactKind::kLocalFailure) {
    return ExecutionState::kStopped;
  }
  switch (status.fact->kind) {
    case ParticipantExecutionFactKind::kComputedCompletion:
      return ExecutionState::kCompleted;
    case ParticipantExecutionFactKind::kCancelledBeforeDispatch:
    case ParticipantExecutionFactKind::kPreemptedByAddressedStop:
    case ParticipantExecutionFactKind::kPreemptedByReplacement:
      return ExecutionState::kStopped;
    case ParticipantExecutionFactKind::kLocalFailure:
      return status.fact->effect == ParticipantEffectKnowledge::kEffectUncertain
                 ? ExecutionState::kInterventionRequired
                 : ExecutionState::kFailed;
  }
  return ExecutionState::kInterventionRequired;
}

KernelRecoveryAssessmentDTO ExecutionKernel::refresh_recovery_assessment_locked(
    const char* trigger) {
  recovery_assessment_dirty_.store(false, std::memory_order_release);
  return publish_recovery_assessment_locked(capture_recovery_authority_locked(), trigger);
}

KernelRecoveryAssessmentDTO ExecutionKernel::publish_recovery_assessment_locked(
    RecoveryAuthorityCapture capture, const char* trigger) {
  KernelRecoveryAssessmentDTO previous;
  {
    std::lock_guard<std::mutex> lock(recovery_assessment_mutex_);
    previous = recovery_assessment_;
  }
  auto publication = prepare_recovery_assessment_publication(
      previous, capture,
      trigger != nullptr ? std::string_view(trigger) : std::string_view{});
  auto& next = publication.candidate;
  if (!publication.changed) {
    // Equally admissible facts do not churn the published revision, but a
    // newer equivalent observation
    // extends its own freshness deadline. Publish that deadline and keep the
    // expiry schedule current without changing the operator-visible
    // assessment revision; readers must not see an elapsed deadline while
    // the observation is still fresh.
    bool extended = false;
    if (next.observed_state_valid_until_ns != previous.observed_state_valid_until_ns) {
      std::lock_guard<std::mutex> lock(recovery_assessment_mutex_);
      if (recovery_assessment_.assessment_revision == previous.assessment_revision) {
        recovery_assessment_.observed_state_valid_until_ns = next.observed_state_valid_until_ns;
        previous.observed_state_valid_until_ns = next.observed_state_valid_until_ns;
        extended = true;
      }
    }
    schedule_recovery_freshness_deadline_locked(next);
    schedule_recovery_observation_poll_locked(next);
    if (extended) {
      KernelEvent event;
      event.type = KernelEventType::kRecoveryObservationExtended;
      event.execution_id = next.execution_id;
      event.timestamp_ns = clock_.now();
      emit_event(std::move(event));
    }
    return previous;
  }
  {
    std::lock_guard<std::mutex> lock(recovery_assessment_mutex_);
    recovery_assessment_ = next;
  }
  schedule_recovery_freshness_deadline_locked(next);
  schedule_recovery_observation_poll_locked(next);
  KernelEvent event;
  event.type = KernelEventType::kRecoveryAssessmentChanged;
  event.execution_id = next.execution_id;
  event.timestamp_ns = clock_.now();
  event.details = std::move(publication.event_details);
  emit_event(std::move(event));
  return next;
}

void ExecutionKernel::schedule_recovery_assessment_refresh(const char* trigger) noexcept {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  std::lock_guard<std::mutex> refresh_lock(recovery_refresh_mutex_);
  if (recovery_refresh_scheduled_) {
    return;
  }
  recovery_refresh_scheduled_ = true;
  try {
    const auto deadline = clock_.now();
    const auto handle = schedule_scoped_deadline_if_attached(
        deadline,
        [this, trigger]() {
          EngineTimerScope timer_scope(this);
          {
            EventDeferralScope event_scope(*this);
            std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
            (void)refresh_recovery_assessment_locked(trigger);
          }
          {
            std::lock_guard<std::mutex> lock(recovery_refresh_mutex_);
            recovery_refresh_handle_ = 0;
            recovery_refresh_scheduled_ = false;
          }
          // A terminal commit can mark dirty while this callback is between
          // capture and clearing the scheduled flag. Recheck after clearing;
          // a concurrent later mark either schedules itself or is seen here.
          if (recovery_assessment_dirty_.load(std::memory_order_acquire)) {
            schedule_recovery_assessment_refresh("coalesced_recovery_authority_change");
          }
        },
        SchedulerPriority::Monitoring);
    if (!handle) {
      recovery_refresh_scheduled_ = false;
      return;
    }
    recovery_refresh_handle_ = *handle;
  } catch (...) {
    recovery_refresh_scheduled_ = false;
    recovery_refresh_handle_ = 0;
    // The final action path rebuilds under lifecycle authority and remains
    // fail-closed. A telemetry refresh allocation failure must not escape a
    // terminal commit after the physical stop has already succeeded.
  }
}

namespace {

/// Retry classes whose published observation deadline the Kernel keeps
/// current (polling newer samples) and enforces (republishing at expiry).
/// A retry-admissible failed validation, including a never-dispatched
/// preparation failure, and an ordinary operator Stop follow the same
/// freshness rule as the other Stop-backed retry classes: a published
/// deadline is never left to elapse silently.
[[nodiscard]] bool recovery_observation_tracked(const KernelRecoveryAssessmentDTO& assessment) {
  return assessment.recovery_class == RecoveryClass::kRuntimeCollision ||
         assessment.reason_code == kOwnerRebuildObservationPending ||
         assessment.reason_code == kOwnerRebuildObservedAtRest ||
         assessment.recovery_class == RecoveryClass::kOrdinaryOperatorStop ||
         (assessment.recovery_class == RecoveryClass::kFailedValidation &&
          assessment.retry_admissible);
}

}  // namespace

void ExecutionKernel::schedule_recovery_freshness_deadline_locked(
    const KernelRecoveryAssessmentDTO& assessment) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  const bool observation_dependent = recovery_observation_tracked(assessment);
  const bool actionable = assessment.status == RecoveryAssessmentStatus::kRetryReady ||
                          assessment.status == RecoveryAssessmentStatus::kActionRequired;
  if (recovery_freshness_deadline_handle_ != 0) {
    if (observation_dependent && actionable && assessment.observed_state_valid_until_ns > 0 &&
        recovery_freshness_deadline_ns_ == assessment.observed_state_valid_until_ns) {
      return;
    }
    if (!cancel_recovery_deadline_if_attached(recovery_freshness_deadline_handle_)) return;
    recovery_freshness_deadline_handle_ = 0;
    recovery_freshness_deadline_ns_ = 0;
  }
  if (!observation_dependent || !actionable || !assessment.observed_state_available ||
      !assessment.observed_state_fresh || !config_.recovery_require_measured_observation) {
    return;
  }
  const std::int64_t deadline_ns = assessment.observed_state_valid_until_ns;
  if (deadline_ns <= 0) {
    return;
  }
  // Kernel-owned expiry: publishes the non-ready revision even when no new
  // sample or observer read arrives. Monitoring role; the callback briefly
  // takes lifecycle_mutex_ (documented allowance, bounded).
  const auto freshness_handle = schedule_scoped_deadline_if_attached(
      deadline_ns,
      [this]() {
        EngineTimerScope timer_scope(this);
        EventDeferralScope event_scope(*this);
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
        (void)refresh_recovery_assessment_locked("observed_state_freshness_deadline");
      },
      SchedulerPriority::Monitoring);
  if (!freshness_handle) return;
  recovery_freshness_deadline_handle_ = *freshness_handle;
  recovery_freshness_deadline_ns_ = deadline_ns;
}

void ExecutionKernel::schedule_recovery_observation_poll_locked(
    const KernelRecoveryAssessmentDTO& assessment) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  const bool observation_dependent = recovery_observation_tracked(assessment);
  if (!observation_dependent) {
    if (recovery_observation_poll_handle_ != 0) {
      if (!cancel_recovery_deadline_if_attached(recovery_observation_poll_handle_)) return;
      recovery_observation_poll_handle_ = 0;
    }
    return;
  }
  if (recovery_observation_poll_handle_ != 0) {
    return;
  }
  const auto poll_deadline = clock_.now() + config_.recovery_observation_poll_period_ns;
  const auto poll_handle = schedule_scoped_deadline_if_attached(
      poll_deadline,
      [this]() {
        EngineTimerScope timer_scope(this);
        EventDeferralScope event_scope(*this);
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
        recovery_observation_poll_handle_ = 0;
        (void)refresh_recovery_assessment_locked("observed_state_publication_poll");
      },
      SchedulerPriority::Monitoring);
  if (poll_handle) recovery_observation_poll_handle_ = *poll_handle;
}

KernelRecoveryActionResultDTO ExecutionKernel::apply_recovery_action(
    const KernelRecoveryActionRequestDTO& request) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return {request.request_key, request.action, false, get_recovery_assessment(),
            MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready)};
  return apply_recovery_action_impl(request);
}

void ExecutionKernel::emit_recovery_rejected(const RequestKey& request_key,
                                             const std::string& principal_id,
                                             const KernelRecoveryAssessmentDTO& assessment,
                                             const ErrorDTO& error) {
  KernelEvent event;
  event.type = KernelEventType::kRecoveryActionRejected;
  event.execution_id = assessment.execution_id;
  event.timestamp_ns = clock_.now();
  event.error = error;
  event.details = {{"request_key", RequestKeyText(request_key)}, {"principal_id", principal_id}};
  emit_event(std::move(event));
}

void ExecutionKernel::emit_recovery_accepted(const RequestKey& request_key, const char* action,
                                             const std::string& principal_id,
                                             const KernelRecoveryAssessmentDTO& assessment,
                                             const ExecutionState from_state) {
  KernelEvent event;
  event.type = KernelEventType::kRecoveryActionAccepted;
  event.execution_id = assessment.execution_id;
  event.timestamp_ns = clock_.now();
  event.from_state = from_state;
  event.to_state = ExecutionState::kIdle;
  event.details = {
      {"request_key", RequestKeyText(request_key)},
      {"action", action},
      {"principal_id", principal_id},
      {"assessment_revision", std::to_string(assessment.assessment_revision)},
      {"stop_event_id", std::to_string(assessment.stop_event_id)},
      {"backend_reset_performed", "false"},
      {"reason_code", std::string(event_codes::kRecoveryActionAccepted.token)},
  };
  emit_event(std::move(event));
}

void ExecutionKernel::retire_execution_locked(const RecoveryAuthorityCapture& capture,
                                              const char* reason) {
  // Motion-free local retirement ONLY: no backend reset or motion command.
  sm_.retire();
  addressed_motion_stop_recovery_evidence_.reset();
  addressed_participant_stop_settlement_.reset();
  addressed_stop_containment_.reset();
  addressed_stop_fence_execution_id_.store(0U, std::memory_order_release);
  sm_.set_execution_id(0);
  active_correlation_.clear_move_id();
  auto snapshot = sm_.latest_snapshot();
  snapshot.timestamp_ns = clock_.now();
  snapshot.execution_id = 0;
  snapshot.move_id.clear();
  snapshot.state = ExecutionState::kIdle;
  snapshot.progress = 0.0;
  snapshot.error.reset();
  publish_execution_snapshot(std::move(snapshot));
  emit_event({KernelEventType::kStateTransition,
              capture.execution_id,
              clock_.now(),
              capture.execution_state,
              ExecutionState::kIdle,
              std::nullopt,
              {{"reason", reason}}});
  active_correlation_.clear_program_run_and_action_span();
}

KernelCloseResultDTO ExecutionKernel::close_execution(const KernelCloseRequestDTO& request) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return {request.request_key, false, get_recovery_assessment(),
            MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready)};
  EventDeferralScope event_scope(*this);
  const LifecyclePreemption preemption(*this);
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
  auto capture = capture_recovery_authority_locked();
  auto assessment = publish_recovery_assessment_locked(capture, "close_operation_admission");
  const auto reject = [&](const std::string_view reason) {
    lifecycle_lock.unlock();
    auto error = close_rejection_error(request, assessment, reason);
    emit_recovery_rejected(request.request_key, request.principal_id, assessment, error);
    return KernelCloseResultDTO{request.request_key, false, assessment, std::move(error)};
  };
  if (const auto decision = evaluate_close_admission(request, assessment); !decision.admitted)
    return reject(decision.rejection_reason);
  if (!retire_execute_worker(lifecycle_lock, /*containment_already_certified=*/true))
    return reject(reason_codes::kTerminalPublicationInProgress);
  // The join released the lifecycle lock: decide again if the facts changed.
  // The revision alone can be newer, when a refresh published the join itself.
  const auto admitted = std::move(assessment);
  capture = capture_recovery_authority_locked();
  assessment = publish_recovery_assessment_locked(capture, "close_operation_recheck");
  if (recovery_assessment_semantically_differs(admitted, assessment)) {
    if (const auto decision = evaluate_close_admission(request, assessment); !decision.admitted)
      return reject(decision.rejection_reason);
  }
  if (!retire_prepared_motion_membership().ok()) return reject("operation_close_cleanup_failed");
  retire_execution_locked(capture, "operation_closed");
  auto resulting =
      refresh_recovery_assessment_locked(event_codes::kRecoveryActionAccepted.token.data());
  lifecycle_lock.unlock();
  emit_recovery_accepted(request.request_key, "close_operation", request.principal_id, assessment,
                         capture.execution_state);
  return KernelCloseResultDTO{request.request_key, true, std::move(resulting), std::nullopt};
}

KernelRecoveryActionResultDTO ExecutionKernel::apply_recovery_action_impl(
    KernelRecoveryActionRequestDTO request) {
  EventDeferralScope event_scope(*this);
  const LifecyclePreemption preemption(*this);
  std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
  RecoveryAuthorityCapture capture = capture_recovery_authority_locked();
  auto assessment = publish_recovery_assessment_locked(capture, "recovery_action_admission");
  const auto reject_with_assessment =
      [&](const KernelRecoveryAssessmentDTO& rejected_assessment,
          std::string_view reason) -> KernelRecoveryActionResultDTO {
    // The authority decision is complete and no mutation follows a rejection.
    // Release lifecycle authority before allocating the structured error/event
    // payload; EventDeferralScope still preserves post-lock dispatch ordering.
    if (lifecycle_lock.owns_lock()) {
      lifecycle_lock.unlock();
    }
    auto error = recovery_action_rejection_error(request, rejected_assessment, reason);
    emit_recovery_rejected(request.request_key, request.principal_id, rejected_assessment, error);
    return KernelRecoveryActionResultDTO{request.request_key, request.action, false,
                                         rejected_assessment, std::move(error)};
  };
  const auto reject = [&](std::string_view reason) {
    return reject_with_assessment(assessment, reason);
  };

  const auto decision = evaluate_recovery_admission(request, capture, assessment);
  if (!decision.admitted) {
    return reject(decision.rejection_reason);
  }

  std::optional<ExecutionState> accepted_from_state;

  switch (request.action) {
    case RecoveryAction::kRetryMotionFromCurrentState:
      // The participant keeps no local fault latch any more; this action is
      // never offered by its assessment.
      return reject(reason_codes::kRecoveryActionNotAllowed);
    case RecoveryAction::kReplanFromStoppedState:
      retire_execution_locked(capture, "stopped_replan_acknowledged");
      accepted_from_state = capture.execution_state;
      break;
    case RecoveryAction::kAcknowledgeAndContinue: {
      auto result = apply_acknowledge_and_continue_locked(request.principal_id, request.reason);
      if (!result.ok()) {
        return reject(result.error().reason.has_value()
                          ? std::string_view(link::EnumNameErrorReason(*result.error().reason))
                          : std::string_view("intervention_ack_rejected"));
      }
      accepted_from_state = ExecutionState::kInterventionRequired;
      break;
    }
    case RecoveryAction::kRetryAfterSceneRepair: {
      auto result = apply_retry_after_scene_repair_locked(request.principal_id, request.reason);
      if (!result.ok()) {
        return reject(result.error().reason.has_value()
                          ? std::string_view(link::EnumNameErrorReason(*result.error().reason))
                          : std::string_view("failed_validation_ack_rejected"));
      }
      accepted_from_state = ExecutionState::kFailed;
      break;
    }
    case RecoveryAction::kResetCycle:
      return reject(reason_codes::kRecoveryActionNotAllowed);
  }
  auto final_assessment = refresh_recovery_assessment_locked(event_codes::kRecoveryActionAccepted.token.data());
  lifecycle_lock.unlock();
  emit_recovery_accepted(request.request_key, recovery_action_name(request.action),
                         request.principal_id, assessment,
                         accepted_from_state.value_or(assessment.execution_state));
  return KernelRecoveryActionResultDTO{request.request_key, request.action, true, final_assessment,
                                       std::nullopt};
}

ExecutionStatus ExecutionKernel::get_status() const {
  return masked_completion_status(sm_.status());
}

ExecutionStatus ExecutionKernel::masked_completion_status(ExecutionStatus status) const {
  if (status.fact.has_value() &&
      status.fact->kind == ParticipantExecutionFactKind::kComputedCompletion &&
      completion_publication_execution_id_.load(std::memory_order_acquire) == status.execution_id) {
    std::lock_guard<std::mutex> lock(completion_publication_status_mutex_);
    if (completion_publication_previous_status_.execution_id == status.execution_id) {
      status = completion_publication_previous_status_;
    }
  }
  status.active_move_id = active_correlation_.move_id();
  return status;
}

ExecutionSnapshot ExecutionKernel::get_execution_snapshot() const {
  // One read of the status and the published snapshot (OD-444): an ended
  // execution's fact and its final snapshot are seen together.
  auto observation = sm_.observe();
  const auto kernel_status = masked_completion_status(std::move(observation.status));
  const auto kernel_state = kernel_status.state;
  // Read the live backend while idle so continuously observed physical state
  // is available before the first plan, and while executing where serving
  // the published cache would hide moving state. An ended execution serves
  // its published final snapshot. The participant remains the phase
  // authority: state and execution identity are stamped from its phase
  // machine, never trusted from the backend's view.
  if ((kernel_state == ExecutionState::kExecuting && !kernel_status.fact.has_value()) ||
      kernel_state == ExecutionState::kIdle) {
    auto backend_snapshot = execution_backend_.get_execution_snapshot();
    // An idle backend may not have observed its first physical sample yet.
    // Preserve the kernel's published fallback until it has useful positions.
    if (kernel_state != ExecutionState::kIdle || !backend_snapshot.joint_positions_rad.empty()) {
      backend_snapshot.state = kernel_state;
      backend_snapshot.execution_id = kernel_status.execution_id;
      backend_snapshot.move_id = active_correlation_.move_id();
      if (backend_snapshot.timestamp_ns == 0) {
        backend_snapshot.timestamp_ns = clock_.now();
      }
      if (backend_snapshot.timestamp_ns > 0) {
        const auto now_ns = clock_.now();
        if (now_ns >= backend_snapshot.timestamp_ns) {
          const auto lag_ns = static_cast<uint64_t>(now_ns - backend_snapshot.timestamp_ns);
          std::lock_guard<std::mutex> lock(metrics_mutex_);
          metrics_.observer_lag_max_ns = std::max(metrics_.observer_lag_max_ns, lag_ns);
        }
      }
      stamp_active_request_correlation(backend_snapshot);
      return backend_snapshot;
    }
  }

  // The masked completion (fact not yet shown) reads the backend above.
  ExecutionSnapshot snapshot =
      observation.snapshot.has_value() ? std::move(*observation.snapshot) : sm_.latest_snapshot();
  if (kernel_status.fact.has_value() || kernel_state == ExecutionState::kIdle) {
    snapshot.state = kernel_state;
    snapshot.execution_id = kernel_status.execution_id;
    snapshot.move_id = active_correlation_.move_id();
  }
  if (snapshot.timestamp_ns > 0) {
    const auto now_ns = clock_.now();
    if (now_ns >= snapshot.timestamp_ns) {
      const auto lag_ns = static_cast<uint64_t>(now_ns - snapshot.timestamp_ns);
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.observer_lag_max_ns = std::max(metrics_.observer_lag_max_ns, lag_ns);
    }
  }
  stamp_active_request_correlation(snapshot);
  return snapshot;
}

RuntimeCollisionMonitorTimingMetrics ExecutionKernel::runtime_collision_check_timing()
    const noexcept {
  return runtime_collision_monitor_.timing_metrics();
}

Duration ExecutionKernel::runtime_collision_check_period_ns() const noexcept {
  return config_.collision_monitor_period_ns;
}

MetricsSnapshot ExecutionKernel::get_metrics() const {
  MetricsSnapshot snapshot;
  {
    std::lock_guard<std::mutex> lock(metrics_mutex_);
    snapshot = metrics_;
  }
  snapshot.events_emitted = event_sequence_.load(std::memory_order_relaxed);
  snapshot.flight_recorder_records = flight_recorder_.recorded_total();
  snapshot.validation_collision_workers_requested =
      static_cast<std::uint64_t>(config_.validation_collision_workers);
  snapshot.validation_collision_workers_effective =
      validation_collision_workers_effective_.load(std::memory_order_relaxed);
  const auto validation_pool_status = collision_validation_worker_pool_->status();
  snapshot.validation_collision_jobs_queued = validation_pool_status.queued_jobs;
  snapshot.validation_collision_workers_active = validation_pool_status.active_workers;
  snapshot.validation_collision_jobs_completed = validation_pool_status.completed_jobs_total;
  snapshot.validation_collision_jobs_cancelled = validation_pool_status.cancelled_jobs_total;
  snapshot.validation_collision_jobs_dropped = validation_pool_status.dropped_jobs_total;
  snapshot.validation_collision_jobs_abandoned = validation_pool_status.abandoned_jobs_total;
  snapshot.runtime_collision_ticks_started =
      runtime_collision_ticks_started_.load(std::memory_order_relaxed);
  snapshot.runtime_collision_ticks_completed =
      runtime_collision_ticks_completed_.load(std::memory_order_relaxed);
  snapshot.runtime_collision_ticks_faulted =
      runtime_collision_ticks_faulted_.load(std::memory_order_relaxed);
  if (const auto* observed = execution_backend_.observed_robot_state_publication();
      observed != nullptr) {
    snapshot.observed_state_reader_retry_exhausted_total =
        observed->metrics().reader_retry_exhausted_total;
  }
  snapshot.runtime_collision_tick_max_ns =
      runtime_collision_tick_max_ns_.load(std::memory_order_relaxed);
  const auto runtime_timing = runtime_collision_monitor_.timing_metrics();
  snapshot.runtime_collision_tick_start_jitter_max_ns =
      runtime_timing.scheduled_to_start_jitter_max_ns;
  snapshot.runtime_collision_tick_late_periods = runtime_timing.late_periods;
  snapshot.runtime_collision_tick_missed_periods = runtime_timing.missed_periods;
  snapshot.runtime_collision_tick_max_consecutive_late_periods =
      runtime_timing.max_consecutive_late_periods;
  snapshot.runtime_collision_tick_late_episodes = runtime_timing.late_episodes;
  const auto coverage = runtime_collision_stop_coverage_.metrics();
  snapshot.runtime_collision_stop_windows_started = coverage.windows_started;
  snapshot.runtime_collision_stop_windows_completed = coverage.windows_completed;
  snapshot.runtime_collision_stop_ticks_attempted = coverage.ticks_attempted;
  snapshot.runtime_collision_stop_queries_executed = coverage.queries_executed;
  snapshot.runtime_collision_stop_unavailable_ticks = coverage.unavailable_ticks;
  snapshot.runtime_collision_stop_longest_unavailable_ns = coverage.longest_unavailable_ns;
  snapshot.runtime_collision_stop_zero_check_windows = coverage.zero_check_windows;
  snapshot.runtime_collision_last_stop_ticks_attempted = coverage.last_window.ticks_attempted;
  snapshot.runtime_collision_last_stop_queries_executed = coverage.last_window.queries_executed;
  snapshot.runtime_collision_last_stop_unavailable_ticks = coverage.last_window.unavailable_ticks;
  snapshot.runtime_collision_last_stop_longest_unavailable_ns =
      coverage.last_window.longest_unavailable_ns;
  snapshot.runtime_collision_freshest_observed_source_age_ns = coverage.freshest_source_age_ns;
  const int source_kind = coverage.freshest_source_kind;
  if (source_kind >= static_cast<int>(ObservedRobotStateSourceKind::kActionFeedback) &&
      source_kind <= static_cast<int>(ObservedRobotStateSourceKind::kPredictedState)) {
    snapshot.runtime_collision_freshest_observed_source_id = observed_robot_state_source_kind_name(
        static_cast<ObservedRobotStateSourceKind>(source_kind));
  }
  snapshot.runtime_collision_unavailable_events_suppressed = coverage.unavailable_events_suppressed;
  snapshot.validation_deferred_runtime_monitor_active =
      validation_deferred_runtime_monitor_active_.load(std::memory_order_relaxed);
  snapshot.runtime_collision_monitor_period_ns =
      static_cast<std::uint64_t>(config_.collision_monitor_period_ns);
  snapshot.runtime_collision_immediate_query_budget_ns =
      static_cast<std::uint64_t>(config_.runtime_collision_immediate_query_budget_ns);
  snapshot.runtime_collision_lookahead_cycle_budget_ns =
      static_cast<std::uint64_t>(config_.runtime_collision_lookahead_cycle_budget_ns);
  snapshot.runtime_collision_lookahead_query_budget_ns =
      static_cast<std::uint64_t>(config_.runtime_collision_lookahead_query_budget_ns);
  snapshot.runtime_collision_lookahead_horizon_ns =
      static_cast<std::uint64_t>(config_.runtime_collision_lookahead_horizon_ns);
  snapshot.runtime_collision_lookahead_max_samples =
      config_.runtime_collision_lookahead_max_samples;
  snapshot.runtime_collision_lookahead_workers_requested =
      static_cast<std::uint64_t>(config_.runtime_collision_lookahead_workers);
  if (const auto lookahead = runtime_collision_lookahead_session_.load(std::memory_order_acquire)) {
    const auto lookahead_status = lookahead->status();
    snapshot.runtime_collision_lookahead_workers_effective =
        static_cast<std::uint64_t>(lookahead_status.effective_workers);
    snapshot.runtime_collision_lookahead_armed = lookahead_status.armed;
    snapshot.runtime_collision_lookahead_job_active = lookahead_status.job_active;
    snapshot.runtime_collision_lookahead_permit_pending = lookahead_status.permit_pending;
    snapshot.runtime_collision_lookahead_execution_id = lookahead_status.execution_id;
    snapshot.runtime_collision_lookahead_execution_generation =
        lookahead_status.execution_generation;
    snapshot.runtime_collision_lookahead_cursor_valid = lookahead_status.cursor_valid;
    snapshot.runtime_collision_lookahead_cursor_source_kind = lookahead_status.cursor_source_kind;
    snapshot.runtime_collision_lookahead_cursor_authority_profile =
        lookahead_status.cursor_authority_profile;
    snapshot.runtime_collision_lookahead_cursor_age_ns =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, lookahead_status.cursor_age_ns));
    snapshot.runtime_collision_lookahead_jobs_started = lookahead_status.jobs_started_total;
    snapshot.runtime_collision_lookahead_jobs_clear = lookahead_status.jobs_clear_total;
    snapshot.runtime_collision_lookahead_jobs_collision = lookahead_status.jobs_collision_total;
    snapshot.runtime_collision_lookahead_jobs_inconclusive =
        lookahead_status.jobs_inconclusive_total;
    snapshot.runtime_collision_lookahead_jobs_query_timeout =
        lookahead_status.jobs_query_timeout_total;
    snapshot.runtime_collision_lookahead_jobs_cycle_timeout =
        lookahead_status.jobs_cycle_timeout_total;
    snapshot.runtime_collision_lookahead_jobs_superseded = lookahead_status.jobs_superseded_total;
    snapshot.runtime_collision_lookahead_reruns_coalesced = lookahead_status.reruns_coalesced_total;
    snapshot.runtime_collision_lookahead_clear_permits_invalidated =
        lookahead_status.clear_permits_invalidated_total;
    snapshot.runtime_collision_lookahead_clear_permit_try_lock_misses =
        lookahead_status.clear_permit_try_lock_misses_total;
    snapshot.runtime_collision_lookahead_stale_results =
        lookahead_status.stale_generation_results_total;
    snapshot.runtime_collision_lookahead_last_cycle_duration_ns = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, lookahead_status.last_cycle_duration_ns));
    snapshot.runtime_collision_lookahead_max_cycle_duration_ns = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, lookahead_status.max_cycle_duration_ns));
    snapshot.runtime_collision_lookahead_last_worker_active_duration_ns =
        static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, lookahead_status.last_worker_active_duration_ns));
    snapshot.runtime_collision_lookahead_max_worker_active_duration_ns = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, lookahead_status.max_worker_active_duration_ns));
    snapshot.runtime_collision_lookahead_max_start_jitter_ns =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, lookahead_status.max_start_jitter_ns));
    snapshot.runtime_collision_lookahead_last_inter_job_gap_ns = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, lookahead_status.last_inter_job_gap_ns));
    snapshot.runtime_collision_lookahead_active_time_total_ns = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, lookahead_status.active_time_total_ns));
    snapshot.runtime_collision_lookahead_duty_window_ns =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, lookahead_status.duty_window_ns));
    snapshot.runtime_collision_lookahead_duty_cycle_ppm = lookahead_status.duty_cycle_ppm;
    snapshot.runtime_collision_lookahead_last_cursor_time_ns =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, lookahead_status.last_cursor_time_ns));
    snapshot.runtime_collision_lookahead_last_covered_until_time_ns = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, lookahead_status.last_covered_until_time_ns));
    snapshot.runtime_collision_lookahead_last_checked_samples =
        lookahead_status.last_checked_samples;
    snapshot.runtime_collision_lookahead_last_eligible_source_waypoints =
        lookahead_status.last_eligible_source_waypoints;
    snapshot.runtime_collision_lookahead_last_sampling_reduced =
        lookahead_status.last_sampling_reduced;
    snapshot.runtime_collision_lookahead_last_sample_times_ns =
        lookahead_status.last_sample_times_ns;
    snapshot.runtime_collision_lookahead_last_workers_used =
        static_cast<std::uint64_t>(std::max(0, lookahead_status.last_workers_used));
    snapshot.runtime_collision_lookahead_last_termination =
        runtime_collision_lookahead_termination_name(lookahead_status.last_termination);
  }
  return snapshot;
}

void ExecutionKernel::emit_runtime_monitor_fault(ErrorDTO error) {
  // Contact versus monitor unavailability (`in_collision`): the addressed
  // Kernel escalates an active Stop only on contact.
  auto& facts = arm_of<ExecutionAbortedDetails>(error);
  facts.surface = AbortedSurface::observed_runtime_monitor;
  // One `surface` fact, as before: the contact rule's own surface too.
  if (facts.contact_rule)
    facts.contact_rule->surface =
        decltype(facts.contact_rule->surface)::value_type::observed_runtime_monitor;
  if (!facts.in_collision) facts.in_collision = false;
  emit_contact_rule_violation_event(sm_.status().execution_id, error,
                                    ContactRuleResponse::preempt_trajectory);

  KernelEvent collision_event;
  collision_event.type = KernelEventType::kCollisionDetected;
  collision_event.execution_id = sm_.status().execution_id;
  collision_event.timestamp_ns = clock_.now();
  collision_event.error = std::move(error);
  emit_event(std::move(collision_event));
  {
    std::lock_guard<std::mutex> collision_metrics_lock(metrics_mutex_);
    metrics_.collision_detections++;
  }
  cache_.invalidate_all();
  // The collision is reported as a fact only. The addressed Kernel selects
  // containment, or escalates an active Stop; the participant keeps no
  // local fault latch and issues no command.
}

void ExecutionKernel::report_runtime_collision_late_episode(
    const RuntimeCollisionMonitorLateEpisode& episode) {
  // Runs on the robot's check thread, or where monitoring is stopped: only
  // copies and one schedule call; the Monitoring lane reports. Values only, so
  // the report never touches this engine.
  if (config_.late_collision_checks) {
    const auto scheduled = schedule_scoped_deadline_if_attached(
        clock_.now(),
        [report = config_.late_collision_checks, label = config_.log_label,
         period_ns = config_.collision_monitor_period_ns,
         episode]() { report(label, period_ns, episode); },
        SchedulerPriority::Monitoring);
    // While this engine is taken down it schedules nothing more.
    if (!scheduled)
      config_.late_collision_checks(config_.log_label, config_.collision_monitor_period_ns,
                                    episode);
    return;
  }
  if (!episode.run_started) return;  // one line per monitoring run
  (void)schedule_scoped_deadline_if_attached(
      clock_.now(),
      [label = config_.log_label, period_ns = config_.collision_monitor_period_ns, episode]() {
        const auto code = error_codes::kRuntimeCollisionChecksLate;
        (void)std::fprintf(
            stderr,
            "manyforge_fault code=%.*s robot=%s period_ns=%lld late_by_ns=%llu "
            "missed_periods=%llu check_ns=%llu late_periods_total=%llu "
            "missed_periods_total=%llu longest_check_ns=%llu episodes_total=%llu\n",
            static_cast<int>(code.size()), code.data(), label.c_str(),
            static_cast<long long>(period_ns),
            static_cast<unsigned long long>(episode.late_by_ns),
            static_cast<unsigned long long>(episode.missed_periods),
            static_cast<unsigned long long>(episode.check_duration_ns),
            static_cast<unsigned long long>(episode.totals.late_periods),
            static_cast<unsigned long long>(episode.totals.missed_periods),
            static_cast<unsigned long long>(episode.totals.callback_duration_max_ns),
            static_cast<unsigned long long>(episode.totals.late_episodes));
      },
      SchedulerPriority::Monitoring);
}

Result<void> ExecutionKernel::collision_check_tick() {
  if (const auto status = sm_.status();
      status.state != ExecutionState::kExecuting || status.fact.has_value()) {
    return Result<void>::Ok();
  }

  const auto tick_start_ns = clock_.now();
  runtime_collision_ticks_started_.fetch_add(1, std::memory_order_relaxed);
  const auto record_tick_metric = [this, tick_start_ns](bool faulted) {
    const auto now_ns = clock_.now();
    std::uint64_t duration_ns = 0;
    if (now_ns > tick_start_ns) {
      duration_ns = static_cast<std::uint64_t>(now_ns - tick_start_ns);
    }
    if (faulted) {
      runtime_collision_ticks_faulted_.fetch_add(1, std::memory_order_relaxed);
    } else {
      runtime_collision_ticks_completed_.fetch_add(1, std::memory_order_relaxed);
    }
    update_atomic_max(runtime_collision_tick_max_ns_, duration_ns);
    return now_ns;
  };

  auto publish_runtime_monitor_fault = [this, &record_tick_metric](ErrorDTO fault) -> Result<void> {
    // A future check is authorized only by the most recent clear immediate
    // tick. Withdraw that authority before any fault/stop evidence is
    // emitted; permit generations make queued and in-flight work stale.
    revoke_runtime_collision_lookahead_clear_permits();
    record_tick_metric(true);
    emit_runtime_monitor_fault(std::move(fault));
    return Result<void>::Ok();
  };
  const auto monitor_fault = [](ErrorReason reason) {
    return MakeError(kErrorExecutionAborted, reason, ExecutionAbortedDetails{});
  };
  const auto monitor_facts = [](ErrorDTO& fault) -> RuntimeMonitorFacts& {
    auto& facts = *DetailsOf<ExecutionAbortedDetails>(fault);
    if (!facts.runtime_monitor) facts.runtime_monitor = std::make_unique<RuntimeMonitorFacts>();
    return *facts.runtime_monitor;
  };

  const auto query_session = runtime_collision_query_session_.load(std::memory_order_acquire);
  if (!query_session) {
    // Dispatch requires a prepared session, so an armed tick without one is
    // an invariant violation. It still fails closed through the monitor fault.
    auto fault = monitor_fault(ErrorReason::runtime_collision_query_session_unavailable);
    SetCause(fault, MakeError(kErrorInvariantViolation));
    return publish_runtime_monitor_fault(std::move(fault));
  }

  RuntimeCollisionQueryBundlePtr published_bundle;
  try {
    published_bundle = query_session->acquire_bundle();
  } catch (const std::exception& e) {
    auto fault = caught_exception_error(
        kErrorExecutionAborted, ErrorReason::published_runtime_collision_snapshot_exception, e);
    fault.details.Set(ExecutionAbortedDetails{});
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.runtime_collision_snapshot_refresh_failures++;
    }
    return publish_runtime_monitor_fault(std::move(fault));
  } catch (...) {
    auto fault = caught_non_std_exception_error(
        kErrorExecutionAborted, ErrorReason::published_runtime_collision_snapshot_exception);
    fault.details.Set(ExecutionAbortedDetails{});
    {
      std::lock_guard<std::mutex> lock(metrics_mutex_);
      metrics_.runtime_collision_snapshot_refresh_failures++;
    }
    return publish_runtime_monitor_fault(std::move(fault));
  }
  if (published_bundle && published_bundle->resolution_error) {
    auto fault = monitor_fault(ErrorReason::runtime_collision_snapshot_refresh_failed);
    SetCause(fault, *published_bundle->resolution_error);
    return publish_runtime_monitor_fault(std::move(fault));
  }
  if (!published_bundle || !published_bundle->world || !published_bundle->policy ||
      !published_bundle->policy_index) {
    return publish_runtime_monitor_fault(
        monitor_fault(ErrorReason::runtime_collision_snapshot_not_published));
  }
  const auto& world_snapshot = published_bundle->world;
  const auto& policy_snapshot = published_bundle->policy;
  const auto& runtime_capability = query_session->engine_capability();
  if (world_snapshot->bodies.size() > runtime_capability.runtime_query_max_world_bodies) {
    auto fault = monitor_fault(ErrorReason::runtime_collision_bundle_capacity_exceeded);
    auto& monitor = monitor_facts(fault);
    monitor.body_count = world_snapshot->bodies.size();
    monitor.body_bound = runtime_capability.runtime_query_max_world_bodies;
    return publish_runtime_monitor_fault(std::move(fault));
  }
  if (!published_bundle->lookup_order_valid) {
    return publish_runtime_monitor_fault(
        monitor_fault(ErrorReason::runtime_collision_bundle_lookup_order_invalid));
  }

  using UnavailableReason = decltype(RuntimeMonitorFacts::observed_state_unavailable_reason)::value_type;
  const auto* observed_publication = execution_backend_.observed_robot_state_publication();
  if (observed_publication == nullptr) {
    auto fault = monitor_fault(ErrorReason::observed_state_unavailable);
    monitor_facts(fault).observed_state_unavailable_reason =
        UnavailableReason::backend_observed_state_publication_unconfigured;
    return publish_runtime_monitor_fault(std::move(fault));
  }
  const auto observed_now_ns = clock_.now();
  auto observed_view = observed_publication->acquire(observed_now_ns);
  if (!observed_view) {
    auto fault = monitor_fault(ErrorReason::observed_state_unavailable);
    monitor_facts(fault).observed_state_unavailable_reason =
        UnavailableReason::no_observed_state_sample_published;
    return publish_runtime_monitor_fault(std::move(fault));
  }
  const auto publication_budget_ns = observed_view.freshness_budget_ns();
  const auto observed_age_ns = static_cast<std::uint64_t>(
      received_sample_age_ns(observed_view.received_timestamp_ns(), observed_now_ns));
  runtime_collision_stop_coverage_.record_observed_source(observed_view.source_kind(),
                                                          observed_age_ns);
  const auto effective_budget_ns =
      config_.runtime_observed_state_max_age_ns == 0 ? 0
      : publication_budget_ns > 0
          ? std::min<std::int64_t>(publication_budget_ns, config_.runtime_observed_state_max_age_ns)
          : config_.runtime_observed_state_max_age_ns;
  const bool observed_timestamp_invalid =
      effective_budget_ns > 0 &&
      (observed_now_ns < 0 || observed_view.received_timestamp_ns() < 0);
  const bool observed_timestamp_stale =
      effective_budget_ns > 0 && !observed_timestamp_invalid &&
      !received_sample_current(observed_view.received_timestamp_ns(), observed_now_ns,
                               effective_budget_ns);
  const auto append_observed_state = [&](ErrorDTO& fault) {
    auto& observed = *(DetailsOf<ExecutionAbortedDetails>(fault)->observed_state =
                           std::make_unique<ObservedStateFacts>());
    observed.source_id = std::string(observed_view.source_id());
    observed.source_kind = observed_state_source_kind_member(observed_view.source_kind());
    observed.authority_profile = std::string(observed_view.authority_profile_id());
    observed.sequence = observed_view.sequence();
    observed.source_timestamp_ns = observed_view.source_timestamp_ns();
    observed.received_timestamp_ns = observed_view.received_timestamp_ns();
    observed.age_ns = observed_age_ns;
    observed.freshness_budget_ns = effective_budget_ns;
  };
  if (observed_timestamp_invalid || observed_timestamp_stale) {
    auto fault = monitor_fault(ErrorReason::stale_observed_robot_state);
    monitor_facts(fault).observed_timestamp_invalid = observed_timestamp_invalid;
    append_observed_state(fault);
    return publish_runtime_monitor_fault(std::move(fault));
  }
  if (!observed_view.complete() || observed_view.positions_rad().empty()) {
    auto fault = monitor_fault(ErrorReason::observed_state_incomplete);
    append_observed_state(fault);
    return publish_runtime_monitor_fault(std::move(fault));
  }

#ifdef MANYFORGE_QUALIFICATION_TIMING
  const auto checked_revision = published_bundle->projection_revision
      ? published_bundle->projection_revision->scene_revision.revision_id : 0U;
  const auto checked_slot = detail::acquired_slot;
#endif
  MF_TIMING(CheckStart, checked_slot, MF_TIMING_ID(world_snapshot.get()),
            checked_revision, MF_TIMING_ID(query_session.get()));
  const auto outcome = query_session->tick(published_bundle, observed_view.positions_rad(),
                                           observed_view.source_timestamp_ns(), observed_now_ns);
  MF_TIMING(CheckEnd, checked_slot, MF_TIMING_ID(world_snapshot.get()),
            checked_revision, MF_TIMING_ID(query_session.get()));
  if (outcome.status == RuntimeCollisionTickStatus::kClear) {
    // OD-217: the deadman's stamp is the time of the data this check
    // verified (the sample's receipt on this clock), never the time the
    // check finished, so a late check cannot cover a later period.
    runtime_collision_monitor_.note_verified_sample(observed_view.received_timestamp_ns());
    if (const auto lookahead =
            runtime_collision_lookahead_session_.load(std::memory_order_acquire)) {
      // The immediate current-state query is always first. Only its clear
      // outcome may open one lower-priority, capacity-one future check.
      // Start the lower-priority cycle only after the reserved immediate
      // query has cleared. Its cycle budget must not charge time owned by
      // the higher-priority monitor.
      lookahead->request(clock_.now(), std::move(published_bundle),
                         query_session->contact_release_state_snapshot());
    }
    // OD-358: the live view's spring compressions. A reader holding the
    // leaf lock makes this check skip one publication; it never waits.
    if (std::unique_lock<std::mutex> lock(spring_compression_mutex_, std::try_to_lock);
        lock.owns_lock()) {
      spring_compression_ = query_session->spring_compression_snapshot();
    }
    // OD-217: the second stamp, this check's finish time. It only chooses
    // the deadman's reason; staleness is judged on the stamp above alone.
    runtime_collision_monitor_.note_check_finished(record_tick_metric(false));
    return Result<void>::Ok();
  }

  auto fault = MakeError(kErrorExecutionAborted, ExecutionAbortedDetails{});
  if (const auto reason = runtime_collision_tick_error_reason(outcome.reason)) {
    fault.reason = *reason;
  }
  append_observed_state(fault);
  auto& facts = *DetailsOf<ExecutionAbortedDetails>(fault);
  auto& monitor = monitor_facts(fault);
  monitor.collision_world_revision_id = world_snapshot->revision.revision_id;
  monitor.collision_world_content_hash = world_snapshot->revision.content_hash;
  monitor.policy_revision_id = policy_snapshot->revision.revision_id;
  monitor.policy_content_hash = policy_snapshot->revision.content_hash;
  monitor.engine_id = query_session->engine_capability().engine_id;
  monitor.engine_version = query_session->engine_capability().engine_version;
  monitor.query_duration_ns = outcome.query_duration_ns;
  if (outcome.other_component != nullptr) {
    facts.peer_component_id = outcome.other_component->value();
  }
  if (const auto failure = runtime_collision_query_failure_error_reason(outcome.engine_failure_reason)) {
    facts.runtime_query_failure_reason = *failure;
  }
  facts.runtime_query_engine_status = collision_engine_status_member(outcome.engine_status);
  facts.in_collision = outcome.status == RuntimeCollisionTickStatus::kCollision;
  const auto record = [&]() -> link::ErrorDetailsExecutionAbortCollisionResultT& {
    if (!facts.collision_result) {
      facts.collision_result = std::make_unique<link::ErrorDetailsExecutionAbortCollisionResultT>();
    }
    return *facts.collision_result;
  };
  const auto contact_rule = [&]() -> link::ErrorDetailsExecutionAbortContactRuleT& {
    if (!facts.contact_rule) {
      facts.contact_rule = std::make_unique<link::ErrorDetailsExecutionAbortContactRuleT>();
    }
    return *facts.contact_rule;
  };
  if (outcome.pair != nullptr) {
    auto& result = record();
    result.first_pair = {outcome.pair->body_a, outcome.pair->body_b};
    result.first_failure_pair = result.first_pair;
    result.first_failure_classification =
        outcome.pair_classification == CollisionPairClassification::kBlockingCollision
            ? CollisionPairClassificationMember::blocking_collision
            : CollisionPairClassificationMember::diagnostic_incomplete;
  }
  const auto raw = [&](std::string_view key, std::string_view value) {
    auto item = std::make_unique<link::ErrorDetailsExecutionAbortCollisionResultRawDiagnosticsItemT>();
    item->key = std::string(key);
    item->value = std::string(value);
    record().raw_diagnostics.push_back(std::move(item));
  };
  // The same diagnostic a path check gives for a snapshot its engine refused.
  if (!outcome.engine_failure_text.empty())
    raw("snapshot_sync_error",
        link::CutToCeiling(outcome.engine_failure_text, 256U).text);
  const auto* rule = outcome.contact_rule;
  const auto* rule_contact = rule != nullptr ? rule->contact() : nullptr;
  const auto* rule_release = rule != nullptr ? rule->release() : nullptr;
  if (outcome.contact_rule_violation != RuntimeContactRuleViolation::kNone) {
    // The query's own violation record, as the validation engine reports it.
    if (rule != nullptr) raw("contact_rule_id", rule->rule_id);
    raw("contact_rule_violation",
        outcome.contact_rule_violation == RuntimeContactRuleViolation::kMissingClearance
            ? reason_codes::kMissingGraspContactClearance
            : reason_codes::kContactPenetrationExceeded);
  }
  if (outcome.signed_clearance_m) monitor.signed_clearance_m = *outcome.signed_clearance_m;
  if (outcome.initial_penetration_m) {
    monitor.contact_release_initial_penetration_m = *outcome.initial_penetration_m;
  }
  if (outcome.previous_penetration_m) {
    monitor.contact_release_previous_penetration_m = *outcome.previous_penetration_m;
  }
  // A whole-move contact rule with a depth limit.
  const bool whole_move_limit = rule_contact != nullptr && rule_contact->whole_move() &&
                                rule_contact->max_penetration_m.has_value();
  if (outcome.current_penetration_m) {
    if (whole_move_limit) {
      auto& violation = contact_rule();
      violation.current_penetration_m = *outcome.current_penetration_m;
      violation.max_penetration_m = *rule_contact->max_penetration_m;
      if (outcome.reason == RuntimeCollisionTickReason::kContactPenetrationExceeded &&
          std::isfinite(*outcome.current_penetration_m)) {
        violation.within_penetration_bound = false;
      }
    } else {
      monitor.contact_release_current_penetration_m = *outcome.current_penetration_m;
    }
  }
  const auto contact_violation_reason = [&]() -> std::optional<ErrorReason> {
    switch (outcome.reason) {
      case RuntimeCollisionTickReason::kContactReleaseMissingClearance:
        return ErrorReason::missing_contact_release_clearance;
      case RuntimeCollisionTickReason::kContactReleaseNewContact:
        return ErrorReason::new_active_contact_after_clear_start;
      case RuntimeCollisionTickReason::kContactReleaseInitialPenetrationExceeded:
        return ErrorReason::initial_penetration_exceeds_policy;
      case RuntimeCollisionTickReason::kContactReleaseRecontact:
        return ErrorReason::recontact_after_release;
      case RuntimeCollisionTickReason::kContactReleaseRecontactPenetrationExceeded:
        return ErrorReason::recontact_penetration_exceeds_policy;
      case RuntimeCollisionTickReason::kContactReleasePenetrationIncreased:
        return ErrorReason::penetration_increased;
      case RuntimeCollisionTickReason::kContactPenetrationExceeded:
        return ErrorReason::contact_penetration_exceeded;
      case RuntimeCollisionTickReason::kContactCompressionStepExceeded:
        return ErrorReason::contact_compression_step_exceeded;
      default:
        return std::nullopt;
    }
  }();
  using PolicyMode = decltype(link::ErrorDetailsExecutionAbortContactRuleT::policy_mode)::value_type;
  const auto stamp_rule_violation = [&](const CollisionPairId& pair) {
    auto& violation = contact_rule();
    violation.collision_rule_id = rule->rule_id;
    violation.policy_mode = rule_release != nullptr ? PolicyMode::release : PolicyMode::contact;
    violation.contact_body_a = pair.body_a;
    violation.contact_body_b = pair.body_b;
    violation.contact_present = outcome.contact_present;
    violation.distance_request_mode = distance_request_mode_member(outcome.distance_request_mode);
    violation.evaluated_distance_pair_count = outcome.evaluated_distance_pair_count;
    violation.response = ContactRuleResponse::preempt_trajectory;
    violation.classification =
        outcome.pair_classification == CollisionPairClassification::kDiagnosticIncomplete
            ? CollisionPairClassificationMember::diagnostic_incomplete
            : CollisionPairClassificationMember::blocking_collision;
  };
  // A tracked pair: a release rule or a whole-move contact rule with a limit.
  if (contact_violation_reason && outcome.pair != nullptr && rule != nullptr &&
      (rule_release != nullptr || whole_move_limit)) {
    stamp_rule_violation(*outcome.pair);
    auto& violation = contact_rule();
    violation.contact_rule_violation = *contact_violation_reason;
    violation.initial_contact_pair_count = outcome.initial_contact_pair_count;
    violation.current_contact_pair_count = outcome.current_contact_pair_count;
    if (rule_release != nullptr) {
      using EvidenceMode =
          decltype(link::ErrorDetailsExecutionAbortContactRuleT::release_evidence_mode)::value_type;
      violation.release_evidence_mode =
          rule_release->release_evidence_mode == ContactReleaseEvidenceMode::kBinaryContact
              ? EvidenceMode::binary_contact
              : EvidenceMode::signed_penetration;
    }
    if (outcome.contact_present && outcome.current_penetration_m &&
        (whole_move_limit ||
         rule_release->release_evidence_mode == ContactReleaseEvidenceMode::kSignedPenetration)) {
      violation.penetration_depth_m = *outcome.current_penetration_m;
    }
    if (whole_move_limit) {
      violation.max_penetration_m = *rule_contact->max_penetration_m;
    }
    if (outcome.reason == RuntimeCollisionTickReason::kContactReleaseInitialPenetrationExceeded &&
        rule_release != nullptr && rule_release->enforce_max_start_penetration) {
      violation.max_penetration_m = rule_release->max_start_penetration_m;
    }
  }
  // A pair under a contact rule with an end window: the monitor checks
  // its depth only.
  if (outcome.contact_rule_violation != RuntimeContactRuleViolation::kNone &&
      outcome.pair != nullptr && rule_contact != nullptr) {
    auto pair = *outcome.pair;
    if (pair.body_b < pair.body_a) {
      std::swap(pair.body_a, pair.body_b);
    }
    const bool missing_clearance =
        outcome.contact_rule_violation == RuntimeContactRuleViolation::kMissingClearance;
    stamp_rule_violation(pair);
    auto& violation = contact_rule();
    violation.contact_rule_violation = missing_clearance
                                           ? ErrorReason::missing_grasp_contact_clearance
                                           : ErrorReason::contact_penetration_exceeded;
    if (rule_contact->max_penetration_m) {
      violation.max_penetration_m = *rule_contact->max_penetration_m;
    }
    if (!missing_clearance && outcome.signed_clearance_m.has_value() &&
        std::isfinite(*outcome.signed_clearance_m) && *outcome.signed_clearance_m <= 0.0) {
      violation.penetration_depth_m = std::max(0.0, -*outcome.signed_clearance_m);
    }
  }
  return publish_runtime_monitor_fault(std::move(fault));
}

Result<std::size_t> ExecutionKernel::discover_dynamic_carried_start_contacts(
    CollisionWorldLeaseInventory& projection_inventory, const RobotStateDTO& observed_start,
    const std::uint64_t execution_id) {
  const auto& world = projection_inventory.bundle.world;
  const auto& policy = projection_inventory.bundle.policy;
  if (!world || !policy.has_value()) {
    return Result<std::size_t>::Err(MakeError(
        kErrorInvariantViolation, !world ? ErrorReason::collision_world_snapshot_unavailable
                                         : ErrorReason::missing_collision_policy_snapshot));
  }

  bool has_carried_scene_body = false;
  bool has_detached_scene_body = false;
  for (const auto& body : world->bodies) {
    if (body.owner_kind != CollisionOwnerKind::kSceneResource) {
      continue;
    }
    has_carried_scene_body = has_carried_scene_body || body.parent_body_id.has_value();
    has_detached_scene_body = has_detached_scene_body || !body.parent_body_id.has_value();
  }
  if (!has_carried_scene_body || !has_detached_scene_body) {
    return Result<std::size_t>::Ok(0U);
  }

  const auto collision_resources = collision_resources_.snapshot();
  const auto runtime_protection = runtime_collision_protection_snapshot();
  const auto admission =
      CollisionResourceManager::validate_admission(collision_resources, runtime_protection.active);
  if (!admission.admitted()) {
    return Result<std::size_t>::Err(validation_admission_error(
        sm_.status().state, collision_resources, admission, runtime_protection));
  }
  const auto engine = std::find_if(collision_resources.validation_engines.begin(),
                                   collision_resources.validation_engines.end(),
                                   [](const auto& candidate) { return candidate != nullptr; });
  if (engine == collision_resources.validation_engines.end()) {
    return Result<std::size_t>::Err(
        MakeError(kErrorInvariantViolation, ErrorReason::missing_collision_query_engines));
  }

  CollisionQuery query;
  query.query_id = "dynamic-carried-start-contact/" + std::to_string(execution_id);
  query.surface = CollisionSurface::kPreExecutionValidation;
  query.collision_world_revision = world->revision;
  query.policy_revision = policy->revision.content_hash;
  query.robot_state = observed_start;
  query.waypoint_index = 0;
  query.state_time_ns = 0;
  query.sampling_mode = CollisionSamplingMode::kWaypointOnly;
  query.timeout_budget_ns =
      static_cast<std::int64_t>(config_.validation_collision_query_timeout_ns);
  query.distance_request_mode = CollisionDistanceRequestMode::kNone;
  CollisionCancellationToken cancellation;
  auto result = (*engine)->check(*world, query, *policy, cancellation);
  if (result.engine_status != CollisionEngineStatus::kOk ||
      !result.collision_world_revision.has_value() ||
      result.collision_world_revision->revision_id != world->revision.revision_id ||
      result.collision_world_revision->content_hash != world->revision.content_hash) {
    return Result<std::size_t>::Err(dynamic_carried_start_contact_query_error(result));
  }
  auto discovered =
      dynamic_carried_start_contact_pairs(*world, result.normalized_pairs, *policy);
  if (discovered.empty()) {
    return Result<std::size_t>::Ok(0U);
  }
  auto overlay = with_dynamic_carried_start_contacts(*policy, discovered);
  if (!overlay.ok()) {
    return Result<std::size_t>::Err(overlay.error());
  }
  projection_inventory.bundle.policy = std::move(overlay.value());
  const auto count = discovered.size();
  projection_inventory.discovered_start_contact_pairs = std::move(discovered);
  return Result<std::size_t>::Ok(count);
}

void ExecutionKernel::install_collision_clearance(
    std::shared_ptr<const CollisionClearanceMargins> margins,
    CollisionWorldLeaseInventory& projection_inventory, const RobotStateDTO& observed_start,
    const std::uint64_t execution_id) {
  auto& bundle = projection_inventory.bundle;
  bundle.clearance_margins.reset();
  if (!bundle.world || !bundle.policy.has_value() || !margins) {
    return;
  }
  // A start contact discovered after the table was resolved is a release
  // pair now: it keeps margin 0.
  if (std::any_of(margins->pairs.begin(), margins->pairs.end(),
                  [&](const CollisionPairMargin& entry) {
                    return bundle.policy->contact_rule_for(entry.pair) != nullptr;
                  })) {
    auto kept = std::make_shared<CollisionClearanceMargins>(*margins);
    std::erase_if(kept->pairs, [&](const CollisionPairMargin& entry) {
      return bundle.policy->contact_rule_for(entry.pair) != nullptr;
    });
    if (kept->pairs.empty()) {
      return;
    }
    margins = std::move(kept);
  }

  // Start-in-margin release: a pair already within its margin at the start
  // keeps a margin just below its start clearance, so the move may move away
  // from that obstacle but not closer. An unavailable or inconclusive start
  // query leaves the margins unchanged.
  const auto collision_resources = collision_resources_.snapshot();
  const auto engine = std::find_if(collision_resources.validation_engines.begin(),
                                   collision_resources.validation_engines.end(),
                                   [](const auto& candidate) { return candidate != nullptr; });
  if (engine != collision_resources.validation_engines.end() &&
      CollisionResourceManager::validate_admission(collision_resources,
                                                   runtime_collision_protection_snapshot().active)
          .admitted()) {
    CollisionQuery query;
    query.query_id = "collision-clearance-start/" + std::to_string(execution_id);
    query.surface = CollisionSurface::kPreExecutionValidation;
    query.collision_world_revision = bundle.world->revision;
    query.policy_revision = bundle.policy->revision.content_hash;
    query.robot_state = observed_start;
    query.waypoint_index = 0;
    query.state_time_ns = 0;
    query.sampling_mode = CollisionSamplingMode::kWaypointOnly;
    query.timeout_budget_ns =
        static_cast<std::int64_t>(config_.validation_collision_query_timeout_ns);
    query.clearance_margins = margins;
    CollisionCancellationToken cancellation;
    const auto start = (*engine)->check(*bundle.world, query, *bundle.policy, cancellation);
    if (start.engine_status == CollisionEngineStatus::kOk && !start.clearance_violations.empty()) {
      auto released = std::make_shared<CollisionClearanceMargins>(*margins);
      for (const auto& violation : start.clearance_violations) {
        const auto entry = std::lower_bound(
            released->pairs.begin(), released->pairs.end(), violation.pair,
            [](const CollisionPairMargin& candidate, const CollisionPairId& pair) {
              return candidate.pair < pair;
            });
        if (entry != released->pairs.end() && entry->pair == violation.pair) {
          entry->margin_m = std::min(
              entry->margin_m, violation.signed_clearance_m - kClearanceStartReleaseToleranceM);
        }
      }
      std::erase_if(released->pairs,
                    [](const CollisionPairMargin& entry) { return !(entry.margin_m > 0.0); });
      margins = released->pairs.empty() ? nullptr : std::move(released);
    }
  }
  bundle.clearance_margins = std::move(margins);
}

Result<PlanRequestDTO> ExecutionKernel::make_plan_request(
    const ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& projection_inventory,
    std::uint32_t planning_attempt_index, const RobotStateDTO* start_state_override,
    const MovingReplacementInputDTO* replacement) {
  const auto& projection_binding = projection_inventory.projection_binding;
  if (!projection_binding.valid()) {
    return Result<PlanRequestDTO>::Err(
        MakeError(kErrorInvalidRequest, ErrorReason::planner_projection_binding_invalid));
  }
  RobotStateDTO current_state;
  if (start_state_override != nullptr) {
    current_state = *start_state_override;
  } else {
    auto current_state_result = observed_state_.current_state(clock_.now());
    if (!current_state_result.ok()) {
      return Result<PlanRequestDTO>::Err(current_state_result.error());
    }
    current_state = std::move(current_state_result.value());
  }
  auto controlled_state = controlled_state_for_binding(request, current_state);
  if (!controlled_state.ok()) {
    return Result<PlanRequestDTO>::Err(controlled_state.error());
  }

  const auto& binding = request.binding;
  PlanRequestDTO plan_request{
      binding.operation_id,
      binding.participant_id,
      binding.program_revision,
      binding.program_binding_id,
      binding.program_run_id,
      MoveId(request.move_id),
      binding.controllable_component_id,
      binding.component_type_id,
      binding.component_type_revision,
      binding.command_target_id,
      binding.capability_id,
      binding.capability_definition_revision,
      binding.planner_capability_binding,
      binding.model_bindings,
      binding.model_group_binding,
      binding.control_domain_id,
      binding.control_domain_revision,
      binding.control_binding_id,
      binding.control_binding_revision,
      binding.control_interface_contract_id,
      binding.control_interface_revision,
      binding.controller_topology_id,
      binding.topology_revision,
      binding.control_route_id,
      binding.activation_set_id,
      binding.active_control_configuration_id,
      binding.active_control_configuration_generation,
      binding.provider_instance_id,
      binding.provider_manifest_id,
      binding.provider_manifest_revision,
      binding.provider_runtime_epoch,
      binding.runtime_unit_bindings,
      binding.resources,
      request.action_span,
      binding.base_frame,
      binding.tcp_frame,
      std::move(controlled_state.value()),
      request.motion,
      request.tolerances,
      request.speed_profile,
      request.planner,
      request.per_resource_dynamics_limits,
      request.timeouts.planning_timeout_s,
      planning_attempt_index,
      projection_binding,
      binding.component_attachment_revisions,
      binding.carried_object_attachment_revisions,
      projection_inventory.bundle.world,
      projection_inventory.bundle.policy.has_value()
          ? std::make_shared<const CollisionPolicySnapshot>(*projection_inventory.bundle.policy)
          : nullptr,
      replacement ? std::optional<MovingReplacementInputDTO>{*replacement} : std::nullopt};
  plan_request.retained_clearance_margins = projection_inventory.bundle.clearance_margins;
  plan_request.preview_tool_position = projection_inventory.preview_tool_position;
  return Result<PlanRequestDTO>::Ok(std::move(plan_request));
}

Result<ExecutionKernel::PlanningSuccess> ExecutionKernel::plan_trajectory_with_evidence(
    const ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& projection_inventory,
    const std::stop_token planner_stop, std::uint32_t planning_attempt_index,
    const RobotStateDTO* start_state_override,
    const MovingReplacementInputDTO* replacement,
    const std::optional<std::int64_t> suffix_planning_deadline_ns,
    std::unique_ptr<PlanningSuccess>* failed_evidence) {
  auto plan_request = make_plan_request(request, projection_inventory, planning_attempt_index,
                                        start_state_override, replacement);
  if (!plan_request.ok()) {
    return Result<PlanningSuccess>::Err(plan_request.error());
  }

  if (suffix_planning_deadline_ns) {
    const auto remaining = *suffix_planning_deadline_ns - clock_.now();
    if (remaining <= 0 || !plan_request.value().moving_replacement)
      return Result<PlanningSuccess>::Err(
          MakeError(kErrorPlanningTimeout, ErrorReason::motion_replacement_planning_budget_expired));
    plan_request.value().moving_replacement->remaining_planning_budget_s =
        static_cast<double>(remaining) / 1e9;
  }
  MF_TIMING(StopPlanEnter, detail::planning_trace_id, MF_TIMING_ID(this),
            plan_request.value().operation_id.value(), planning_attempt_index);
  auto result = planner_.plan(plan_request.value(), planner_stop);
  MF_TIMING(StopPlanLeave, detail::planning_trace_id, MF_TIMING_ID(this),
            plan_request.value().operation_id.value(), planning_attempt_index);

  if (result.trajectory.has_value()) {
    const auto& projection_binding = projection_inventory.projection_binding;
    const auto& binding = request.binding;
    if (result.projection_revision != projection_binding.projection_revision) {
      return Result<PlanningSuccess>::Err(MakeError(
          kErrorInvariantViolation, ErrorReason::planner_result_projection_revision_mismatch));
    }
    if (result.trajectory->resources != binding.resources ||
        result.trajectory->joint_names != binding.model_group_binding.compiled_joint_names) {
      return Result<PlanningSuccess>::Err(
          MakeError(kErrorInvariantViolation, ErrorReason::planner_result_resource_projection_mismatch));
    }
    return Result<PlanningSuccess>::Ok(
        PlanningSuccess{std::move(plan_request.value()), std::move(result)});
  }

  if (result.error.has_value()) {
    auto error = *result.error;
    if (failed_evidence != nullptr)
      *failed_evidence = std::make_unique<PlanningSuccess>(
          PlanningSuccess{std::move(plan_request.value()), std::move(result)});
    return Result<PlanningSuccess>::Err(std::move(error));
  }

  return Result<PlanningSuccess>::Err(ErrorCode::kPlanningFailed);
}

Result<ExecutionKernel::PlanningSuccess> ExecutionKernel::plan_motion_continuation(
    ExecuteRequestDTO& request, const CollisionWorldLeaseInventory& projection_inventory,
    const detail::MotionResumeIntent& continuation, const std::stop_token planner_stop) {
  auto sync_result = execution_backend_.sync_observed_state_before_planning();
  if (!sync_result.ok()) {
    return Result<PlanningSuccess>::Err(sync_result.error());
  }

  try {
    auto fresh_start = observed_state_.current_state(clock_.now());
    if (!fresh_start.ok()) return Result<PlanningSuccess>::Err(fresh_start.error());
    request.motion = continuation.motion;
    if (std::holds_alternative<CartesianPathDTO>(continuation.motion)) {
      auto tcp = kinematics_.forward_kinematics(
          FkRequestDTO{fresh_start.value(), compiled_frame_name(request.binding.tcp_frame),
                       compiled_frame_name(request.binding.base_frame)});
      if (!tcp.ok()) return Result<PlanningSuccess>::Err(tcp.error());
      request.motion = detail::resume_motion_from_current_tcp(continuation, tcp.value());
    }
    auto planned =
        plan_trajectory_with_evidence(request, projection_inventory, planner_stop, 0U,
                                      &fresh_start.value());
    return planned;
  } catch (const std::exception& e) {
    return Result<PlanningSuccess>::Err(caught_exception_error(
        kErrorPlanningFailed, ErrorReason::resume_current_state_unavailable, e));
  } catch (...) {
    return Result<PlanningSuccess>::Err(caught_non_std_exception_error(
        kErrorPlanningFailed, ErrorReason::resume_current_state_unavailable));
  }
}

std::shared_ptr<const CellModelStateSources> ExecutionKernel::cell_model_state_sources() const {
  return ports_owner_.cell_model_state ? ports_owner_.cell_model_state->Get() : nullptr;
}

Result<TrajectoryDTO> ExecutionKernel::expand_for_collision_in_cell(
    const TrajectoryDTO& trajectory, const RobotStateDTO& start_state,
    const std::optional<PreviewToolPosition>& tool,
    std::shared_ptr<const CellModelStateSources>* checked_sources) {
  auto expanded = collision_projector_.expand_for_collision(trajectory, start_state);
  if (!expanded.ok()) {
    return expanded;
  }
  auto sources = cell_model_state_sources();
  if (tool && (!sources || sources->empty()))
    return Result<TrajectoryDTO>::Err(MakeError("kinematic_coordinate_missing"));
  if (!sources || sources->empty()) {
    return expanded;
  }
  const auto bound =
      bind_cell_model_state(*sources, expanded.value().joint_names, trajectory.joint_names);
  if (const auto unavailable = overlay_cell_model_state(bound, clock_.now(), expanded.value())) {
    return Result<TrajectoryDTO>::Err(
        peer_state_unavailable_error<ValidationCollisionDetails>(unavailable, kErrorValidationCollision));
  }
  if (tool) {
    const auto index = preview_tool_index(bound, *tool);
    if (!index) return Result<TrajectoryDTO>::Err(MakeError("kinematic_coordinate_missing"));
    for (auto& waypoint : expanded.value().waypoints) {
      if (*index >= waypoint.positions_rad.size())
        return Result<TrajectoryDTO>::Err(MakeError("kinematic_coordinate_missing"));
      waypoint.positions_rad[*index] = tool->position_si;
    }
  }
  if (checked_sources) *checked_sources = std::move(sources);
  return expanded;
}

Result<ExecutionKernel::CollisionValidationSuccess> ExecutionKernel::validate_trajectory(
    const TrajectoryDTO& trajectory, const ExecuteRequestDTO& request,
    CollisionWorldLeaseInventory& scene_snapshot_lease_inventory,
    const RobotStateDTO* start_state_override, const std::stop_token external_stop_token,
    bool* conclusive_collision_failure,
    std::shared_ptr<CollisionCancellationToken> validation_cancellation,
    const MovingReplacementInputDTO* replacement, const bool collision_checked_by_planning,
    std::optional<MotionPathPreview>* path_preview, const bool diagnostic_preview,
    const std::optional<std::int64_t> diagnostic_deadline_ns,
    std::optional<RetainedTrajectoryPrefixValidationOptionsDTO> blend_prefix) {
  if (path_preview != nullptr) path_preview->reset();
  if (conclusive_collision_failure != nullptr) {
    *conclusive_collision_failure = false;
  }
  // Start-state gate
  RobotStateDTO current_state;
  if (start_state_override != nullptr) {
    current_state = *start_state_override;
  } else {
    auto current_state_result = observed_state_.current_state(clock_.now());
    if (!current_state_result.ok()) {
      return Result<CollisionValidationSuccess>::Err(current_state_result.error());
    }
    current_state = std::move(current_state_result.value());
  }
  if (!trajectory.waypoints.empty()) {
    const auto start_match = cached_trajectory_matches_current_start(
        trajectory, current_state, request.tolerances.joint_position_tol_rad);
    if (!start_match.compatible) {
      // A trajectory with waypoints mismatches only by its start state.
      return Result<CollisionValidationSuccess>::Err(
          MakeError(kErrorStartStateMismatch, ErrorReason::start_state_changed));
    }
  }

  std::shared_ptr<const CollisionPolicySnapshot> snapshot;
  std::shared_ptr<const CollisionPolicyIndex> snapshot_index;
  PoseSourceRetryConfig retry;
  std::int64_t per_state_timeout_ns = 0;
  {
    std::scoped_lock lock(coordinator_mutex_);
    snapshot = coordinator_policy_snapshot_;
    snapshot_index = coordinator_policy_index_;
    retry = coordinator_retry_config_;
    per_state_timeout_ns = coordinator_per_state_timeout_ns_;
  }
  const auto collision_resources = collision_resources_.snapshot();
  std::vector<std::shared_ptr<ICollisionQueryEngine>> validation_engines =
      collision_resources.validation_engines;
  const auto runtime_protection = runtime_collision_protection_snapshot();
  const auto validation_admission =
      CollisionResourceManager::validate_admission(collision_resources, runtime_protection.active);
  if (!validation_admission.admitted()) {
    if (validation_admission.status ==
        CollisionValidationAdmissionStatus::kRuntimeMonitorLeaseActiveSharedResource) {
      validation_deferred_runtime_monitor_active_.fetch_add(1, std::memory_order_relaxed);
    }
    return Result<CollisionValidationSuccess>::Err(validation_admission_error(
        sm_.status().state, collision_resources, validation_admission, runtime_protection));
  }

  const bool registers_active_cancellation = !validation_cancellation;
  auto cancel = validation_cancellation ? std::move(validation_cancellation)
                                        : install_validation_cancel_token();
  std::optional<ScheduleHandle> deadline_handle{0U};
  if (diagnostic_deadline_ns) {
    deadline_handle = schedule_scoped_deadline_if_attached(
        *diagnostic_deadline_ns, [cancel]() { cancel->request_cancel("motion_preview_deadline"); },
        SchedulerPriority::Monitoring);
    if (!deadline_handle) {
      if (registers_active_cancellation) clear_validation_cancel_token(cancel);
      return Result<CollisionValidationSuccess>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
    }
  }
  struct DiagnosticDeadlineGuard {
    ExecutionKernel& owner;
    ScheduleHandle handle;
    ~DiagnosticDeadlineGuard() { owner.cancel_scoped_deadline_if_attached(handle); }
  } deadline_guard{*this, *deadline_handle};
  std::stop_callback external_cancel(
      external_stop_token, [cancel]() { cancel->request_cancel("motion_preview_cancelled"); });
  if (external_stop_token.stop_requested()) {
    cancel->request_cancel("motion_preview_cancelled");
  }
  struct ValidationCancelTokenGuard {
    ExecutionKernel* kernel = nullptr;
    std::shared_ptr<CollisionCancellationToken> token;
    ~ValidationCancelTokenGuard() {
      if (kernel) {
        kernel->clear_validation_cancel_token(token);
      }
    }
  } cancel_guard{registers_active_cancellation ? this : nullptr, cancel};

  // Full non-collision trajectory validation (including the TCP speed
  // limit). The manyforge_collision pipeline is the only
  // collision authority, so the backend validator must not run its legacy
  // collision sweep first and reject contacts the active policy would allow.
  ValidationOptionsDTO opts;
  opts.tcp_frame = compiled_frame_name(request.binding.tcp_frame);
  opts.base_frame = compiled_frame_name(request.binding.base_frame);
  opts.max_tcp_linear_speed_mps = request.speed_profile.max_tcp_linear_speed_mps.value_or(0.0);
  opts.run_collision_checks = false;
  opts.tcp_frame_role_id = frame_role_id(request.binding.tcp_frame);
  opts.retained_prefix = blend_prefix;
  if (replacement) {
    opts.retained_prefix = RetainedTrajectoryPrefixValidationOptionsDTO{
        replacement->divergence_cursor_s - replacement->source_cursor_s,
        replacement->source_speed_profile.max_tcp_linear_speed_mps.value_or(0.0),
        compiled_frame_name(replacement->source_tcp_frame),
        compiled_frame_name(replacement->source_base_frame),
        frame_role_id(replacement->source_tcp_frame)};
  }
  const auto noncollision_started = replacement ? clock_.now() : 0;
  auto val_result = trajectory_validator_.validate_non_collision(trajectory, opts, *cancel);
  if (replacement) trace_moving_core_phase(replacement, "noncollision_return", noncollision_started,
                                          clock_.now(), trajectory.waypoints.size());
  if (!val_result.valid) {
    if (val_result.error.has_value()) {
      return Result<CollisionValidationSuccess>::Err(std::move(*val_result.error));
    }
    return Result<CollisionValidationSuccess>::Err(ErrorCode::kValidationCollision);
  }

  // A trajectory planned in this request was collision-checked by planning
  // against this same scene and policy; time-scaling keeps its path. With the
  // Deployment's `collision_check_fresh_plans` off it is not checked again
  // here: its evidence is the planning-time world and policy, and
  // changes since planning are caught by the runtime collision checks during
  // motion. Only the collision curve for those checks is built. The planner
  // switches the pairs under a contact or release rule off, so a move with
  // such pairs is validated as before.
  const auto& planned_policy = scene_snapshot_lease_inventory.bundle.policy;
  const bool contact_rules_active =
      has_contact_rules(request) ||
      (planned_policy ? !planned_policy->contact_rules.empty()
                      : snapshot && !snapshot->contact_rules.empty());
  if (collision_checked_by_planning && !contact_rules_active) {
    auto collision_curve = expand_for_collision_in_cell(
        trajectory, current_state, scene_snapshot_lease_inventory.preview_tool_position);
    if (!collision_curve.ok()) {
      return Result<CollisionValidationSuccess>::Err(std::move(collision_curve.error()));
    }
    const auto& planned_scene = scene_snapshot_lease_inventory.bundle;
    if (!planned_scene.world) {
      return Result<CollisionValidationSuccess>::Err(
          MakeError(kErrorInvariantViolation, ErrorReason::collision_world_snapshot_unavailable));
    }
    if (!planned_scene.policy && !snapshot) {
      return Result<CollisionValidationSuccess>::Err(
          MakeError(kErrorInvariantViolation, ErrorReason::missing_collision_policy_snapshot));
    }
    CollisionDecision decision;
    decision.collision_world_revision = planned_scene.world->revision;
    ParallelValidationTelemetry telemetry;
    telemetry.workers_actually_used = 0;
    return Result<CollisionValidationSuccess>::Ok(CollisionValidationSuccess{
        planned_scene.world->revision,
        planned_scene.policy ? planned_scene.policy->revision : snapshot->revision,
        std::move(val_result), std::move(decision), std::move(collision_curve.value()), telemetry,
        request.dynamically_discovered_start_contact_count, true});
  }

  // Check the trajectory's own waypoints, projected to the collision model.
  // The clearance covers the executed spline's deviation between them. The
  // projected trajectory is also armed for lookahead and state projection.
  const auto admitted_margins = scene_snapshot_lease_inventory.bundle.clearance_margins;
  // A spring rule (OD-356) compares consecutive samples: the move is checked,
  // and armed for the look-ahead, at samples at most 1 mm of tool travel apart.
  const TrajectoryDTO* checked_trajectory = &trajectory;
  TrajectoryDTO spring_samples;
  const bool spring_rules_active =
      std::any_of(request.collision_rules.begin(), request.collision_rules.end(),
                  [](const CollisionRule& rule) {
                    const auto* contact = std::get_if<CollisionContactRule>(&rule.value);
                    return contact != nullptr && contact->max_compression_step_m.has_value();
                  }) ||
      (planned_policy ? collision_policy_has_spring_rule(*planned_policy)
                      : snapshot && collision_policy_has_spring_rule(*snapshot));
  if (spring_rules_active) {
    constexpr std::size_t kMaximumSpringSamples = 100'000U;
    auto dense = densify_for_spring_contact(
        trajectory,
        [&](const RobotStateDTO& state) -> Result<Vector3DTO> {
          auto pose = kinematics_.forward_kinematics(
              FkRequestDTO{state, compiled_frame_name(request.binding.tcp_frame),
                           compiled_frame_name(request.binding.base_frame)});
          if (!pose.ok()) return Result<Vector3DTO>::Err(pose.error());
          return Result<Vector3DTO>::Ok(pose.value().position_m);
        },
        kSpringSampleTravelM, kMaximumSpringSamples);
    if (!dense.ok()) {
      return Result<CollisionValidationSuccess>::Err(std::move(dense.error()));
    }
    spring_samples = std::move(dense.value());
    checked_trajectory = &spring_samples;
  }
  std::shared_ptr<const CellModelStateSources> checked_sources;
  auto collision_trajectory_result =
      expand_for_collision_in_cell(*checked_trajectory, current_state,
                                   scene_snapshot_lease_inventory.preview_tool_position, &checked_sources);
  if (!collision_trajectory_result.ok()) {
    return Result<CollisionValidationSuccess>::Err(std::move(collision_trajectory_result.error()));
  }
  auto collision_trajectory = std::move(collision_trajectory_result.value());
  // A joined path (OD-658): its rules, the successor's, govern it from the
  // hand-over on, so it is checked from the cut knot to its end and a
  // contact rule's end window runs over that part. Up to the cut the path is
  // the predecessor's, already checked with the predecessor's rules.
  // The whole curve is still the one armed for the runtime checks.
  TrajectoryDTO joined_part;
  if (blend_prefix) {
    const auto origin = hand_over_index(collision_trajectory, blend_prefix->end_time_s);
    if (origin + 1U >= collision_trajectory.waypoints.size())
      return Result<CollisionValidationSuccess>::Err(
          MakeError(kErrorValidationLimitsViolation, ErrorReason::execution_host_scale_preparation_invalid));
    joined_part.joint_names = collision_trajectory.joint_names;
    joined_part.resources = collision_trajectory.resources;
    joined_part.waypoints.assign(
        collision_trajectory.waypoints.begin() + static_cast<std::ptrdiff_t>(origin),
        collision_trajectory.waypoints.end());
  }
  const TrajectoryDTO& validation_trajectory = blend_prefix ? joined_part : collision_trajectory;

  int available_validation_engines = 0;
  for (const auto& engine : validation_engines) {
    if (engine) {
      ++available_validation_engines;
    }
  }
  if (available_validation_engines == 0) {
    return Result<CollisionValidationSuccess>::Err(
        MakeError(kErrorInvariantViolation, ErrorReason::missing_collision_query_engines));
  }

  struct AuthoritativeValidationAttempt {
    CollisionWorldSnapshotPtr world;
    std::shared_ptr<const CollisionPolicySnapshot> policy;
    CollisionValidationDecisionBundle bundle;
    ParallelValidationTelemetry telemetry;
  };

  auto run_authoritative_validation_once = [&]() -> Result<AuthoritativeValidationAttempt> {
    CollisionWorldPolicySnapshotBundle world_policy_bundle;
    world_policy_bundle = scene_snapshot_lease_inventory.bundle;
    CollisionWorldSnapshotPtr world_snapshot = world_policy_bundle.world;
    if (!world_snapshot) {
      return Result<AuthoritativeValidationAttempt>::Err(
          MakeError(kErrorInvariantViolation, ErrorReason::collision_world_snapshot_unavailable));
    }

    auto active_policy = snapshot;
    auto active_policy_index = snapshot_index;
    if (world_policy_bundle.policy) {
      active_policy =
          std::make_shared<CollisionPolicySnapshot>(std::move(*world_policy_bundle.policy));
      active_policy_index = build_collision_policy_index(*active_policy);
    }
    if (!active_policy) {
      return Result<AuthoritativeValidationAttempt>::Err(
          MakeError(kErrorInvariantViolation, ErrorReason::missing_collision_policy_snapshot));
    }
    if (!active_policy_index) {
      active_policy_index = build_collision_policy_index(*active_policy);
    }

    CollisionValidationPassConfig cfg;
    cfg.policy_snapshot_ref = active_policy;
    cfg.policy_index = active_policy_index;
    cfg.pose_source_retry = retry;
    cfg.per_state_timeout_ns =
        per_state_timeout_ns > 0
            ? per_state_timeout_ns
            : static_cast<std::int64_t>(config_.validation_collision_query_timeout_ns);
    if (diagnostic_deadline_ns)
      cfg.per_state_timeout_ns = std::min(cfg.per_state_timeout_ns,
                                         std::max<std::int64_t>(1, *diagnostic_deadline_ns - clock_.now()));
    cfg.surface = CollisionSurface::kPreExecutionValidation;
    cfg.clearance_margins = world_policy_bundle.clearance_margins;

    AuthoritativeValidationAttempt attempt;
    attempt.world = world_snapshot;
    attempt.policy = active_policy;
    attempt.bundle = collision_validation_worker_pool_->validate_trajectory(
        world_snapshot, validation_engines, validation_trajectory, cancel, cfg,
        diagnostic_deadline_ns);
    attempt.telemetry = collision_validation_worker_pool_->last_telemetry();
    return Result<AuthoritativeValidationAttempt>::Ok(std::move(attempt));
  };

  const auto collision_started = replacement ? clock_.now() : 0;
  auto attempt_result = run_authoritative_validation_once();
  if (!attempt_result.ok()) {
    return Result<CollisionValidationSuccess>::Err(attempt_result.error());
  }

  auto attempt = std::move(attempt_result.value());
  std::size_t dynamically_discovered_start_contact_count =
      request.dynamically_discovered_start_contact_count;
  if (!attempt.bundle.decision.accepted && !attempt.bundle.cancelled && attempt.world &&
      attempt.policy) {
    const auto discovered =
        dynamic_carried_start_contact_pairs(*attempt.world, attempt.bundle, *attempt.policy);
    if (!discovered.empty()) {
      auto overlay = with_dynamic_carried_start_contacts(*attempt.policy, discovered);
      if (!overlay.ok()) {
        return Result<CollisionValidationSuccess>::Err(overlay.error());
      }
      scene_snapshot_lease_inventory.bundle.policy = std::move(overlay.value());
      scene_snapshot_lease_inventory.bundle.clearance_margins = without_clearance_pairs(
          scene_snapshot_lease_inventory.bundle.clearance_margins, discovered);
      auto& start_pairs = scene_snapshot_lease_inventory.discovered_start_contact_pairs;
      start_pairs.insert(start_pairs.end(), discovered.begin(), discovered.end());
      dynamically_discovered_start_contact_count += discovered.size();
      attempt_result = run_authoritative_validation_once();
      if (!attempt_result.ok()) {
        return Result<CollisionValidationSuccess>::Err(attempt_result.error());
      }
      attempt = std::move(attempt_result.value());
    }
  }
  if (replacement) trace_moving_core_phase(replacement, "collision_return", collision_started,
                                          clock_.now(), validation_trajectory.waypoints.size());
  if (path_preview != nullptr && !attempt.bundle.cancelled && attempt.world && attempt.policy) {
    const auto engine = std::find_if(validation_engines.begin(), validation_engines.end(),
                                     [](const auto& item) { return static_cast<bool>(item); });
    if (engine != validation_engines.end()) {
      try {
        const auto query_timeout = per_state_timeout_ns > 0 ? per_state_timeout_ns :
            static_cast<std::int64_t>(config_.validation_collision_query_timeout_ns);
        *path_preview = build_motion_path_preview(
            *checked_trajectory, collision_trajectory, request.binding, attempt.bundle, *attempt.world,
            *attempt.policy, scene_snapshot_lease_inventory.bundle.clearance_margins,
            **engine, *cancel,
            diagnostic_deadline_ns ? std::min(query_timeout,
                std::max<std::int64_t>(1, *diagnostic_deadline_ns - clock_.now())) : query_timeout,
            diagnostic_preview);
      } catch (...) {
        // Advisory evidence cannot alter the authoritative validation result.
        path_preview->reset();
      }
    }
  }
  auto bundle = std::move(attempt.bundle);
  auto telemetry = attempt.telemetry;

  if (bundle.decision.accepted) {
    return Result<CollisionValidationSuccess>::Ok(CollisionValidationSuccess{
        bundle.borrowed_world_revision, attempt.policy->revision, std::move(val_result),
        std::move(bundle.decision), std::move(collision_trajectory), telemetry,
        dynamically_discovered_start_contact_count});
  }
  ValidationCollisionDetails details;
  if (bundle.decision.first_failing_waypoint) {
    details.first_failing_waypoint = *bundle.decision.first_failing_waypoint;
    if (*bundle.decision.first_failing_waypoint >= 0 &&
        static_cast<std::size_t>(*bundle.decision.first_failing_waypoint) <
            validation_trajectory.waypoints.size()) {
      const auto first_failure_index =
          static_cast<std::size_t>(*bundle.decision.first_failing_waypoint);
      const auto& waypoint = validation_trajectory.waypoints[first_failure_index];
      details.first_failure_joint_names = validation_trajectory.joint_names;
      details.first_failure_positions_rad = waypoint.positions_rad;
      details.first_failure_time_from_start_s = waypoint.time_from_start_s;
    }
  }
  if (bundle.decision.first_failing_time_ns) {
    details.first_failing_time_ns = *bundle.decision.first_failing_time_ns;
  }
  details.collision_world_revision_id = bundle.borrowed_world_revision.revision_id;
  details.collision_world_content_hash = bundle.borrowed_world_revision.content_hash;
  details.workers_used = telemetry.workers_actually_used;
  details.workers_requested = telemetry.workers_requested;
  details.workers_effective = telemetry.workers_effective;
  details.ordered_contact_summary_used = telemetry.ordered_contact_summary_used;
  details.dynamically_discovered_start_contact_count = dynamically_discovered_start_contact_count;
  if (!telemetry.fallback_reason.empty()) {
    details.parallel_fallback_reason = telemetry.fallback_reason;
  }
  append_collision_failure_diagnostics(details, bundle, admitted_margins.get());
  const bool contact_rule_violation = append_contact_rule_violation(
      details, bundle, *attempt.policy, ContactRuleResponse::block_dispatch);
  if (contact_rule_violation) {
    details.contact_rule->surface = CollisionSurfaceMember::pre_dispatch_validation;
  }
  const char* rejection_error_code =
      contact_rule_violation ? kErrorContactRuleViolation : kErrorValidationCollision;
  if (bundle.cancelled) {
    if (bundle.cancelled_at_waypoint_index) {
      details.cancelled_at_waypoint_index = *bundle.cancelled_at_waypoint_index;
    }
    if (bundle.cancellation_reason) {
      details.cancellation_reason = *bundle.cancellation_reason;
    }
    auto error = MakeError(kErrorValidationCollision,
                           bundle.cancellation_reason &&
                                   *bundle.cancellation_reason == "collision_validation_wall_timeout"
                               ? ErrorReason::collision_validation_wall_timeout
                               : ErrorReason::collision_validation_cancelled,
                           std::move(details));
    if (bundle.cause) SetCause(error, *bundle.cause);
    return Result<CollisionValidationSuccess>::Err(std::move(error));
  }
  if (bundle.decision.action == CollisionDecisionAction::kInconclusive) {
    auto error = MakeError(rejection_error_code, ErrorReason::collision_validation_inconclusive,
                           std::move(details));
    if (bundle.cause) SetCause(error, *bundle.cause);
    return Result<CollisionValidationSuccess>::Err(std::move(error));
  }
  // The checked sample may include peers, or belong to a densified or
  // trimmed path. Keep the original sample, plus its commanded group order.
  if (!diagnostic_preview && bundle.decision.action == CollisionDecisionAction::kReject &&
      details.collision_result && details.first_failing_waypoint &&
      details.collision_result->waypoint_index == details.first_failing_waypoint &&
      details.first_failure_joint_names.size() == details.first_failure_positions_rad.size()) {
    std::unordered_map<std::string_view, std::size_t> indices;
    for (std::size_t i = 0; i < details.first_failure_joint_names.size(); ++i)
      indices.emplace(details.first_failure_joint_names[i], i);
    const auto& group = request.binding.model_group_binding.compiled_joint_names;
    if (indices.size() == details.first_failure_joint_names.size() && !group.empty() &&
        std::all_of(group.begin(), group.end(), [&](const auto& name) { return indices.contains(name); })) {
      details.component_id = request.binding.controllable_component_id.value();
      for (const auto& name : group)
        details.collision_result->rejected_joint_indices.push_back(indices.at(name));
      if (checked_sources)
        details.collision_result->rejected_gripper_joint_indices = rejected_gripper_indices(
            *checked_sources, request.binding.controllable_component_id, details.first_failure_joint_names);
    }
  }
  auto error = MakeError(rejection_error_code, std::move(details));
  if (bundle.cause) SetCause(error, *bundle.cause);
  if (config_.enable_collision_diagnostic_compare && collision_diagnostic_comparator_ != nullptr) {
    append_collision_compare_diagnostics(error, bundle, *checked_trajectory,
                                         *collision_diagnostic_comparator_);
  }
  if (conclusive_collision_failure != nullptr && !contact_rule_violation &&
      bundle.decision.action == CollisionDecisionAction::kReject &&
      bundle.decision.first_failing_waypoint.has_value()) {
    const auto failed_waypoint = std::find_if(
        bundle.waypoint_records.begin(), bundle.waypoint_records.end(), [&](const auto& record) {
          return record.waypoint_index == *bundle.decision.first_failing_waypoint;
        });
    if (failed_waypoint != bundle.waypoint_records.end()) {
      const auto& result = failed_waypoint->result;
      *conclusive_collision_failure =
          result.engine_status == CollisionEngineStatus::kOk && result.in_collision &&
          result.decision == CollisionDecisionResult::kFail &&
          std::any_of(result.normalized_pairs_classified.begin(),
                      result.normalized_pairs_classified.end(), [](const auto& pair) {
                        return pair.classification ==
                               CollisionPairClassification::kBlockingCollision;
                      });
    }
  }
  return Result<CollisionValidationSuccess>::Err(std::move(error));
}

void ExecutionKernel::set_collision_rules(std::vector<CollisionRule> rules) {
  if (const auto violation = collision_rules_shape_violation(rules); !violation.empty()) {
    throw ProblemError("collision_rules",
                       violation == "collision_rules_bound_exceeded" ? ProblemKind::too_large
                       : violation == "collision_rule_id_invalid"    ? ProblemKind::invalid_identifier
                       : violation == "collision_rule_id_duplicate"  ? ProblemKind::duplicate
                                                                     : ProblemKind::invalid_value);
  }
  if (rules.empty() || rules.front().has_selections()) {
    throw ProblemError("collision_rules[0]", ProblemKind::not_allowed);
  }
  const auto selects_one_scene_object = [](const std::vector<CollisionRuleSelection>& side) {
    return std::any_of(side.begin(), side.end(), [](const CollisionRuleSelection& selection) {
      return std::holds_alternative<CollisionRuleSceneObjectSelection>(selection);
    });
  };
  if (std::any_of(rules.begin(), rules.end(), [&](const CollisionRule& rule) {
        return selects_one_scene_object(rule.a) || selects_one_scene_object(rule.b);
      })) {
    throw ProblemError("collision_rules", ProblemKind::not_allowed);
  }
  auto installed = std::make_shared<const std::vector<CollisionRule>>(std::move(rules));
  std::lock_guard<std::mutex> lock(collision_rules_mutex_);
  collision_rules_ = std::move(installed);
}

std::shared_ptr<const std::vector<CollisionRule>> ExecutionKernel::cell_collision_rules() const {
  std::lock_guard<std::mutex> lock(collision_rules_mutex_);
  return collision_rules_;
}

void ExecutionKernel::set_collision_check_fresh_plans(const bool enabled) noexcept {
  collision_check_fresh_plans_.store(enabled, std::memory_order_release);
}

void ExecutionKernel::set_collision_validation_policy_snapshot(
    std::optional<CollisionPolicySnapshot> snapshot) {
  std::scoped_lock lock(coordinator_mutex_);
  if (snapshot) {
    auto shared_snapshot = std::make_shared<CollisionPolicySnapshot>(std::move(*snapshot));
    coordinator_policy_index_ = build_collision_policy_index(*shared_snapshot);
    coordinator_policy_snapshot_ = std::move(shared_snapshot);
    return;
  }
  coordinator_policy_snapshot_.reset();
  coordinator_policy_index_.reset();
}

std::optional<ErrorDTO> ExecutionKernel::collision_resource_replacement_refusal_locked() {
  const auto reject = [](ErrorReason reason) {
    return std::optional<ErrorDTO>{MakeError(ErrorCode::kInvalidStateTransition, reason)};
  };
  if (sm_.status().state != ExecutionState::kIdle) {
    return reject(ErrorReason::collision_resource_kernel_not_idle);
  }
  if (runtime_collision_protection_snapshot().active ||
      runtime_collision_query_session_.load(std::memory_order_acquire) != nullptr) {
    return reject(ErrorReason::collision_resource_runtime_monitor_active);
  }
  if (worker_retirement_in_progress_locked() ||
      planning_reset_requested_.load(std::memory_order_acquire)) {
    return reject(ErrorReason::collision_resource_kernel_transition_active);
  }
  {
    std::lock_guard lock(validation_cancel_mutex_);
    if (!active_validation_cancel_token_.expired()) {
      return reject(ErrorReason::collision_resource_validation_active);
    }
  }
  {
    std::lock_guard lock(prepared_motion_session_mutex_);
    if (active_prepared_motion_session_ != nullptr) {
      return reject(ErrorReason::collision_resource_prepared_operation_active);
    }
  }
  if (const auto lookahead =
          runtime_collision_lookahead_session_.load(std::memory_order_acquire);
      lookahead && !lookahead->quiescent_for_resource_replacement()) {
    return reject(ErrorReason::collision_resource_lookahead_active);
  }
  return std::nullopt;
}

std::optional<ErrorDTO> ExecutionKernel::collision_resource_replacement_refusal() {
  std::lock_guard lifecycle_lock(lifecycle_mutex_);
  return collision_resource_replacement_refusal_locked();
}

void ExecutionKernel::set_collision_resources(
    std::shared_ptr<ICollisionWorldSnapshotPublisher> publisher,
    std::shared_ptr<ICollisionQueryEngine> runtime_monitor_engine,
    std::vector<std::shared_ptr<ICollisionQueryEngine>> validation_engines,
    std::vector<std::shared_ptr<ICollisionQueryEngine>> runtime_lookahead_engines) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  // This API is intentionally limited to the first private-Kernel install.
  // A retained Kernel is replaced only by the exact Apply-fenced API below.
  std::unique_lock lifecycle_lock(lifecycle_mutex_);
  if (scheduler_detach_started_.load(std::memory_order_seq_cst)) return;
  if (const auto refusal = collision_resource_replacement_refusal_locked()) {
    throw TypedError(*refusal);
  }
  std::unique_lock resource_set_lock(collision_resource_set_mutex_);
  if (collision_resource_set_generation_ != 0U) {
    throw TypedError(MakeError(ErrorCode::kInvalidStateTransition,
                               ErrorReason::collision_resources_already_installed));
  }
  if (runtime_collision_lookahead_session_.load(std::memory_order_acquire) != nullptr) {
    throw TypedError(MakeError(ErrorCode::kInvalidStateTransition,
                               ErrorReason::collision_resource_lookahead_session_present));
  }

  const auto capacity =
      CollisionResourceManager::inspect_validation_worker_capacity(validation_engines);
  if (config_.validation_collision_workers_declared &&
      (capacity.mismatch_reason ||
       capacity.effective_contexts !=
           static_cast<std::size_t>(config_.validation_collision_workers))) {
    // expected: the declared count; actual: the closed reason the engines
    // are not independent contexts, else the count they back (OD-549 (2)).
    auto problem = ProblemError::Problem("validation_collision_workers", ProblemKind::mismatch);
    link::ExpectedLimitT requested;
    requested.limit = static_cast<std::uint64_t>(config_.validation_collision_workers);
    problem.expected.Set(std::move(requested));
    auto refusal = ProblemError(std::move(problem));
    throw capacity.mismatch_reason
        ? refusal.WithActual(*capacity.mismatch_reason)
        : refusal.WithActual(static_cast<double>(capacity.effective_contexts));
  }
  const auto lookahead_capacity =
      CollisionResourceManager::inspect_validation_worker_capacity(runtime_lookahead_engines);
  if ((!runtime_lookahead_engines.empty() &&
       (lookahead_capacity.mismatch_reason ||
        lookahead_capacity.effective_contexts !=
            static_cast<std::size_t>(config_.runtime_collision_lookahead_workers))) ||
      (config_.runtime_collision_lookahead_workers_declared && runtime_lookahead_engines.empty())) {
    auto problem =
        ProblemError::Problem("runtime_collision_lookahead_workers", ProblemKind::mismatch);
    link::ExpectedLimitT requested;
    requested.limit = static_cast<std::uint64_t>(config_.runtime_collision_lookahead_workers);
    problem.expected.Set(std::move(requested));
    auto refusal = ProblemError(std::move(problem));
    throw lookahead_capacity.mismatch_reason
        ? refusal.WithActual(*lookahead_capacity.mismatch_reason)
        : runtime_lookahead_engines.empty()
            ? refusal.WithActual("missing_contexts")
            : refusal.WithActual(static_cast<double>(lookahead_capacity.effective_contexts));
  }

  CollisionPipelineResources candidate;
  candidate.snapshot_publisher = publisher.get();
  candidate.snapshot_publisher_owner = publisher;
  candidate.runtime_monitor_engine = runtime_monitor_engine;
  candidate.validation_engines = validation_engines;
  candidate.runtime_lookahead_engines = runtime_lookahead_engines;
  if (const auto conflict =
          CollisionResourceManager::runtime_lookahead_resource_conflict(candidate)) {
    throw ProblemError("runtime_lookahead_engines", ProblemKind::not_allowed).WithActual(*conflict);
  }

  std::shared_ptr<RuntimeCollisionLookaheadSession> next_lookahead;
  if (!runtime_lookahead_engines.empty()) {
    const auto* progress = execution_backend_.execution_progress_publication();
    if (progress == nullptr) {
      throw ProblemError("execution_backend.execution_progress_publication", ProblemKind::missing);
    }
    RuntimeCollisionLookaheadSession::Config lookahead_config;
    lookahead_config.cycle_budget_ns = config_.runtime_collision_lookahead_cycle_budget_ns;
    lookahead_config.horizon_ns = config_.runtime_collision_lookahead_horizon_ns;
    lookahead_config.max_samples = config_.runtime_collision_lookahead_max_samples;
    lookahead_config.workers = config_.runtime_collision_lookahead_workers;
    lookahead_config.min_waypoints_for_parallel =
        config_.runtime_collision_lookahead_min_waypoints_for_parallel;
    lookahead_config.query_budget_ns = config_.runtime_collision_lookahead_query_budget_ns;
    next_lookahead = std::make_shared<RuntimeCollisionLookaheadSession>(
        lookahead_config, clock_, scheduler_, *publisher, *progress, runtime_lookahead_engines,
        [this](const RuntimeCollisionLookaheadSession* source_session,
               RuntimeCollisionLookaheadResult result) {
          (void)source_session;
          emit_runtime_collision_lookahead_evidence(std::move(result));
        },
        [this](const RuntimeCollisionLookaheadSession* source_session,
               RuntimeCollisionLookaheadResult& result) {
          return apply_runtime_collision_lookahead_authority(result, source_session);
        });
  }

  collision_resources_.configure(std::move(candidate));
  validation_collision_workers_effective_.store(capacity.effective_contexts,
                                                std::memory_order_relaxed);
  // The empty-session check above holds under these same locks.
  runtime_collision_lookahead_session_.store(std::move(next_lookahead), std::memory_order_release);
  ++collision_resource_set_generation_;
  resource_set_lock.unlock();
  lifecycle_lock.unlock();
  (void)refresh_published_runtime_collision_snapshot(nullptr);
}

Result<CollisionPipelineResourceReadbackDTO>
ExecutionKernel::collision_resource_set_readback() const {
  std::lock_guard resource_set_lock(collision_resource_set_mutex_);
  const auto installed = collision_resources_.snapshot();
  if (collision_resource_set_generation_ == 0U) {
    return Result<CollisionPipelineResourceReadbackDTO>::Err(
        MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::collision_resource_set_not_installed));
  }
  CollisionPipelineResourceOwners owners;
  owners.snapshot_publisher = installed.snapshot_publisher_owner;
  owners.runtime_monitor_engine = installed.runtime_monitor_engine;
  owners.validation_engines = installed.validation_engines;
  owners.runtime_lookahead_engines = installed.runtime_lookahead_engines;
  std::shared_ptr<const CollisionPolicySnapshot> policy_snapshot;
  std::shared_ptr<const CollisionPolicyIndex> policy_index;
  {
    std::lock_guard policy_lock(coordinator_mutex_);
    policy_snapshot = coordinator_policy_snapshot_;
    policy_index = coordinator_policy_index_;
  }
  return Result<CollisionPipelineResourceReadbackDTO>::Ok(
      CollisionPipelineResourceReadbackDTO{collision_resource_set_generation_,
                                           std::move(owners),
                                           std::move(policy_snapshot),
                                           std::move(policy_index)});
}

Result<CollisionPipelineResourceReadbackDTO>
ExecutionKernel::replace_collision_resources_under_apply_fence(
    const ConfigurationFenceId& apply_fence_id,
    const ConfigurationFenceScopeDTO& apply_fence_scope,
    const IResourceOperationAdmissionGate& admission_gate,
    CollisionPipelineResourceOwners candidate) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<CollisionPipelineResourceReadbackDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  const auto refuse = [](ErrorCode code, ErrorReason reason) {
    return Result<CollisionPipelineResourceReadbackDTO>::Err(MakeError(code, reason));
  };
  const auto refuse_error = [](ErrorDTO error) {
    return Result<CollisionPipelineResourceReadbackDTO>::Err(std::move(error));
  };
  using CandidateRole = decltype(link::ErrorDetailsInvalidRequestT::candidate_role)::value_type;
  const auto refuse_engine_missing = [](CandidateRole role) {
    link::ErrorDetailsInvalidRequestT details;
    details.candidate_role = role;
    return Result<CollisionPipelineResourceReadbackDTO>::Err(
        MakeError(ErrorCode::kInvalidRequest,
                  ErrorReason::collision_resource_candidate_engine_missing, std::move(details)));
  };
  if (apply_fence_id.empty() || !apply_fence_scope.valid()) {
    return refuse(ErrorCode::kInvalidRequest, ErrorReason::configuration_fence_identity_invalid);
  }
  std::shared_ptr<std::recursive_mutex> admission_mutex;
  try {
    admission_mutex = admission_gate.shared_admission_mutex();
  } catch (...) {
    return refuse(ErrorCode::kInvalidRequest, ErrorReason::configuration_fence_mutex_unavailable);
  }
  if (!admission_mutex) {
    return refuse(ErrorCode::kInvalidRequest, ErrorReason::configuration_fence_mutex_unavailable);
  }
  std::unique_lock admission_lock(*admission_mutex, std::defer_lock);
  std::unique_lock lifecycle_lock(lifecycle_mutex_, std::defer_lock);
  for (;;) {
    admission_lock.lock();
    try {
      if (!admission_gate.exact_fence_is_held(apply_fence_id, apply_fence_scope)) {
        return refuse(ErrorCode::kInvalidStateTransition, ErrorReason::configuration_fence_not_held);
      }
    } catch (...) {
      return refuse(ErrorCode::kInvalidStateTransition, ErrorReason::configuration_fence_verification_failed);
    }

    lifecycle_lock.lock();
    if (scheduler_detach_started_.load(std::memory_order_seq_cst))
      return refuse(ErrorCode::kExecutionRejected, ErrorReason::scheduler_not_ready);
    if (const auto refusal = collision_resource_replacement_refusal_locked()) {
      return Result<CollisionPipelineResourceReadbackDTO>::Err(*refusal);
    }
    // Preflight is read-only. Only a fenced Apply can withdraw speculation.
    // Recheck the exact fence and idle state after dropping both locks.
    if (!speculative_worker_active_) break;
    admission_lock.unlock();
    take_speculative_motion(lifecycle_lock);
    lifecycle_lock.unlock();
  }
  take_speculative_motion(lifecycle_lock);  // discard a completed preparation
  std::unique_lock resource_set_lock(collision_resource_set_mutex_);
  if (collision_resource_set_generation_ == std::numeric_limits<std::uint64_t>::max()) {
    return refuse(ErrorCode::kInvariantViolation, ErrorReason::collision_resource_generation_exhausted);
  }
  if (!candidate.snapshot_publisher) {
    return refuse(ErrorCode::kInvalidRequest, ErrorReason::collision_resource_publisher_missing);
  }
  if (!candidate.runtime_monitor_engine) {
    return refuse_engine_missing(CandidateRole::runtime_monitor);
  }
  if (candidate.validation_engines.empty()) {
    return refuse_engine_missing(CandidateRole::validation);
  }
  const auto contains_null_engine = [](const auto& engines) {
    return std::any_of(engines.begin(), engines.end(),
                       [](const auto& engine) { return !engine; });
  };
  if (contains_null_engine(candidate.validation_engines)) {
    return refuse_engine_missing(CandidateRole::validation);
  }
  if (contains_null_engine(candidate.runtime_lookahead_engines)) {
    return refuse_engine_missing(CandidateRole::runtime_lookahead);
  }

  CollisionPipelineResources prepared_resources;
  prepared_resources.snapshot_publisher = candidate.snapshot_publisher.get();
  prepared_resources.snapshot_publisher_owner = candidate.snapshot_publisher;
  prepared_resources.runtime_monitor_engine = candidate.runtime_monitor_engine;
  prepared_resources.validation_engines = candidate.validation_engines;
  prepared_resources.runtime_lookahead_engines = candidate.runtime_lookahead_engines;
  CollisionValidationAdmission admission;
  CollisionValidationWorkerCapacity validation_capacity;
  CollisionValidationWorkerCapacity lookahead_capacity;
  try {
    admission = CollisionResourceManager::validate_admission(prepared_resources, true);
    validation_capacity = CollisionResourceManager::inspect_validation_worker_capacity(
        candidate.validation_engines);
    lookahead_capacity = CollisionResourceManager::inspect_validation_worker_capacity(
        candidate.runtime_lookahead_engines);
  } catch (const std::exception& error) {
    return refuse_error(caught_exception_error(
        kErrorInvalidRequest, ErrorReason::collision_resource_candidate_inspection_failed, error));
  } catch (...) {
    return refuse_error(caught_non_std_exception_error(
        kErrorInvalidRequest, ErrorReason::collision_resource_candidate_inspection_failed));
  }
  if (!admission.admitted()) {
    link::ErrorDetailsInvalidRequestT details;
    details.candidate_reason = admission.resource_conflict_reason;
    return refuse_error(MakeError(ErrorCode::kInvalidRequest,
                                  ErrorReason::collision_resource_candidate_invalid,
                                  std::move(details)));
  }

  if (config_.validation_collision_workers_declared &&
      (validation_capacity.mismatch_reason ||
       validation_capacity.effective_contexts !=
           static_cast<std::size_t>(config_.validation_collision_workers))) {
    link::ErrorDetailsInvalidRequestT details;
    details.requested_workers = config_.validation_collision_workers;
    details.effective_workers = validation_capacity.effective_contexts;
    details.capacity_reason = validation_capacity.mismatch_reason.value_or("count_mismatch");
    return refuse_error(MakeError(ErrorCode::kInvalidRequest,
                                  ErrorReason::collision_resource_validation_capacity_mismatch,
                                  std::move(details)));
  }
  if ((!candidate.runtime_lookahead_engines.empty() &&
       (lookahead_capacity.mismatch_reason ||
        lookahead_capacity.effective_contexts !=
            static_cast<std::size_t>(config_.runtime_collision_lookahead_workers))) ||
      (config_.runtime_collision_lookahead_workers_declared &&
       candidate.runtime_lookahead_engines.empty())) {
    link::ErrorDetailsInvalidRequestT details;
    details.requested_workers = config_.runtime_collision_lookahead_workers;
    details.effective_workers = lookahead_capacity.effective_contexts;
    details.capacity_reason = lookahead_capacity.mismatch_reason.value_or(
        candidate.runtime_lookahead_engines.empty() ? "missing_contexts" : "count_mismatch");
    return refuse_error(MakeError(ErrorCode::kInvalidRequest,
                                  ErrorReason::collision_resource_lookahead_capacity_mismatch,
                                  std::move(details)));
  }

  auto published_bundle =
      load_published_runtime_collision_query_bundle(*candidate.snapshot_publisher);
  if (!published_bundle.ok()) {
    auto error = MakeError(published_bundle.error().code,
                           ErrorReason::collision_resource_candidate_snapshot_unavailable);
    SetCause(error, published_bundle.error());
    return refuse_error(std::move(error));
  }
  const auto& bundle = published_bundle.value();
  if (!bundle || !bundle->world || !bundle->policy || !bundle->policy_index ||
      !bundle->lookup_order_valid || !bundle->distance_selection_order_valid) {
    return refuse(ErrorCode::kInvalidRequest, ErrorReason::collision_resource_candidate_snapshot_invalid);
  }

  // Prepare the complete readback before mutating Kernel state. The policy and
  // index are taken from the exact same immutable bundle as the candidate
  // world, rather than re-sampled from a second publisher surface later.
  const auto next_generation = collision_resource_set_generation_ + 1U;
  CollisionPipelineResourceReadbackDTO readback{
      next_generation, candidate, bundle->policy, bundle->policy_index};

  std::shared_ptr<RuntimeCollisionLookaheadSession> next_lookahead;
  if (!candidate.runtime_lookahead_engines.empty()) {
    const auto* progress = execution_backend_.execution_progress_publication();
    if (progress == nullptr) {
      return refuse(ErrorCode::kInvalidRequest, ErrorReason::collision_resource_progress_authority_missing);
    }
    RuntimeCollisionLookaheadSession::Config lookahead_config;
    lookahead_config.cycle_budget_ns = config_.runtime_collision_lookahead_cycle_budget_ns;
    lookahead_config.horizon_ns = config_.runtime_collision_lookahead_horizon_ns;
    lookahead_config.max_samples = config_.runtime_collision_lookahead_max_samples;
    lookahead_config.workers = config_.runtime_collision_lookahead_workers;
    lookahead_config.min_waypoints_for_parallel =
        config_.runtime_collision_lookahead_min_waypoints_for_parallel;
    lookahead_config.query_budget_ns = config_.runtime_collision_lookahead_query_budget_ns;
    try {
      next_lookahead = std::make_shared<RuntimeCollisionLookaheadSession>(
          lookahead_config, clock_, scheduler_, *candidate.snapshot_publisher, *progress,
          candidate.runtime_lookahead_engines,
          [this](const RuntimeCollisionLookaheadSession* source_session,
                 RuntimeCollisionLookaheadResult result) {
            (void)source_session;
            emit_runtime_collision_lookahead_evidence(std::move(result));
          },
          [this](const RuntimeCollisionLookaheadSession* source_session,
                 RuntimeCollisionLookaheadResult& result) {
            return apply_runtime_collision_lookahead_authority(result, source_session);
          });
    } catch (const std::exception& error) {
      return refuse_error(caught_exception_error(
          kErrorInvalidRequest, ErrorReason::collision_resource_lookahead_prepare_failed, error));
    } catch (...) {
      return refuse_error(caught_non_std_exception_error(
          kErrorInvalidRequest, ErrorReason::collision_resource_lookahead_prepare_failed));
    }
  }

  const auto previous_resources = collision_resources_.snapshot();
  std::shared_ptr<RuntimeCollisionLookaheadSession> previous_lookahead;
  {
    std::lock_guard policy_lock(coordinator_mutex_);
    collision_resources_.configure(std::move(prepared_resources));
    coordinator_policy_snapshot_ = bundle->policy;
    coordinator_policy_index_ = bundle->policy_index;
    previous_lookahead = runtime_collision_lookahead_session_.exchange(
        std::move(next_lookahead), std::memory_order_acq_rel);
    if (previous_lookahead) ++lookahead_retiring_;
    validation_collision_workers_effective_.store(validation_capacity.effective_contexts,
                                                  std::memory_order_relaxed);
    ++collision_resource_set_generation_;
  }
  resource_set_lock.unlock();
  lifecycle_lock.unlock();
  admission_lock.unlock();

  // The old worker borrows its publisher by reference. Keep the prior resource
  // snapshot alive until disarm and worker join finish, after all Kernel locks
  // have been released so a stale callback can exit without a lock cycle.
  if (previous_lookahead) {
    MANYFORGE_LOOKAHEAD_RETIREMENT_TEST_POINT();
    previous_lookahead->detach();
    previous_lookahead.reset();
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    --lookahead_retiring_;
    lifecycle_worker_retirement_cv_.notify_all();
  }
  (void)previous_resources;
  return Result<CollisionPipelineResourceReadbackDTO>::Ok(std::move(readback));
}

std::optional<ErrorDTO> ExecutionKernel::collision_validation_admission_error() const {
  const auto resources = collision_resources_.snapshot();
  const auto protection = runtime_collision_protection_snapshot();
  const auto admission = CollisionResourceManager::validate_admission(resources, protection.active);
  if (admission.admitted()) {
    return std::nullopt;
  }
  return validation_admission_error(sm_.status().state, resources, admission, protection);
}

namespace {

[[nodiscard]] bool resolved_scale_target_matches(const ResolvedRuntimeScaleCommandDTO& command,
                                                 const ResolvedExecutionBindingDTO& binding) {
  if (!binding.runtime_scale_qualification.has_value()) {
    return false;
  }
  const auto& qualification = *binding.runtime_scale_qualification;
  return command.operation_id == binding.operation_id &&
         command.participant_id == binding.participant_id &&
         command.controllable_component_id == binding.controllable_component_id &&
         command.command_target_id == binding.command_target_id &&
         command.capability_id == binding.capability_id &&
         command.control_domain_id == binding.control_domain_id &&
         command.control_domain_revision == binding.control_domain_revision &&
         command.control_binding_id == binding.control_binding_id &&
         command.control_binding_revision == binding.control_binding_revision &&
         command.controller_goal_id == binding.controller_goal_id &&
         command.controller_topology_id == binding.controller_topology_id &&
         command.topology_revision == binding.topology_revision &&
         command.control_route_id == binding.control_route_id &&
         command.control_route_id == qualification.control_route_id &&
         command.scaling_domain_id == qualification.scaling_domain_id &&
         command.resources == binding.resources &&
         command.active_control_configuration_id == binding.active_control_configuration_id &&
         command.active_control_configuration_generation ==
             binding.active_control_configuration_generation;
}

[[nodiscard]] bool resolved_scale_command_well_formed(
    const ResolvedRuntimeScaleCommandDTO& command) {
  return command.operation_id.nonzero() && command.operation_revision.nonzero() &&
         command.participant_id.nonzero() && !command.controllable_component_id.empty() &&
         !command.command_target_id.empty() && !command.capability_id.empty() &&
         !command.control_domain_id.empty() && !command.control_domain_revision.empty() &&
         !command.control_binding_id.empty() && !command.control_binding_revision.empty() &&
         command.controller_goal_id.nonzero() &&
         !command.controller_topology_id.empty() && !command.topology_revision.empty() &&
         !command.control_route_id.empty() && !command.scaling_domain_id.empty() &&
         !command.resources.empty() && !command.active_control_configuration_id.empty() &&
         command.active_control_configuration_generation.nonzero() &&
         std::isfinite(command.requested_scale) && command.requested_scale >= 0.0 &&
         command.requested_scale <= 1.0;
}

[[nodiscard]] ResolvedRuntimeScaleAcceptedDTO make_scale_acceptance(
    const ResolvedRuntimeScaleCommandDTO& command, std::uint64_t sequence,
    std::int64_t accepted_at_ns) {
  return ResolvedRuntimeScaleAcceptedDTO{command.operation_id,
                                         command.operation_revision,
                                         command.participant_id,
                                         command.controllable_component_id,
                                         command.command_target_id,
                                         command.capability_id,
                                         command.control_domain_id,
                                         command.control_domain_revision,
                                         command.control_binding_id,
                                         command.control_binding_revision,
                                         command.controller_goal_id,
                                         command.controller_topology_id,
                                         command.topology_revision,
                                         command.control_route_id,
                                         command.scaling_domain_id,
                                         command.resources,
                                         command.active_control_configuration_id,
                                         command.active_control_configuration_generation,
                                         command.requested_runtime_scale_generation,
                                         command.requested_scale,
                                         sequence,
                                         accepted_at_ns};
}

}  // namespace

Result<ResolvedRuntimeScaleAcceptedDTO> ExecutionKernel::set_runtime_scale(
    const ResolvedRuntimeScaleCommandDTO& command) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst))
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::scheduler_not_ready));
  // Orders acceptances among themselves: checks and bookkeeping only.
  // Released before the backend call and the synchronous event, which use
  // the values captured here. Replacement adoption does not take it: the
  // two order themselves by the scale lock (OD-175 D1).
  std::unique_lock submission_lock(resolved_runtime_scale_submission_mutex_);
  if (!resolved_scale_command_well_formed(command)) {
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
        MakeError(ErrorCode::kInvalidRequest, ErrorReason::resolved_runtime_scale_command_invalid));
  }
  const auto binding = active_correlation_.resolved_binding();
  if (!binding.has_value() || !resolved_scale_target_matches(command, *binding)) {
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
        MakeError(ErrorCode::kExecutionRejected, ErrorReason::resolved_runtime_scale_binding_mismatch));
  }
  if (const auto status = sm_.status(); status.fact.has_value()) {
    link::ErrorDetailsStateMismatchT details;
    details.state = to_string(status.state);
    details.participant_fact = to_string(status.fact->kind);
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
        MakeError(ErrorCode::kInvalidStateTransition, ErrorReason::runtime_scale_state_invalid,
                  std::move(details)));
  }
  const auto mechanism = execution_backend_.runtime_velocity_scale_status();
  if (!mechanism.supported) {
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
        MakeError(ErrorCode::kUnsupportedCapability, ErrorReason::runtime_scale_mechanism_unsupported));
  }
  if (mechanism.error.has_value()) {
    return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(*mechanism.error);
  }

  ResolvedRuntimeScaleAcceptedDTO accepted = make_scale_acceptance(command, 0U, 0);
  std::uint64_t accepted_execution_id{};
  {
    std::lock_guard scale_lock(resolved_runtime_scale_mutex_);
    // The binding again, in the section that a replacement adoption's swap
    // of the binding and of the accepted command also holds (OD-175 D1): an
    // acceptance after that swap gets today's binding mismatch, never the
    // successor's "initial generation" refusal.
    if (const auto current = active_correlation_.resolved_binding();
        !current.has_value() || !resolved_scale_target_matches(command, *current)) {
      return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
          MakeError(ErrorCode::kExecutionRejected, ErrorReason::resolved_runtime_scale_binding_mismatch));
    }
    // The event names the execution this acceptance applied to, read in the
    // same section (adoption sets the id inside it).
    accepted_execution_id = sm_.status().execution_id;
    if (accepted_resolved_runtime_scale_command_.has_value() &&
        accepted_resolved_runtime_scale_command_->operation_id == command.operation_id) {
      if (*accepted_resolved_runtime_scale_command_ == command &&
          accepted_resolved_runtime_scale_result_.has_value()) {
        return Result<ResolvedRuntimeScaleAcceptedDTO>::Ok(
            *accepted_resolved_runtime_scale_result_);
      }
      // OD-72: latest value wins. A value the owner accepted earlier that
      // arrives after a later one is superseded: acknowledged, never applied
      // and never an error.
      const auto& previous = *accepted_resolved_runtime_scale_command_;
      if (command.requested_runtime_scale_generation <= previous.requested_runtime_scale_generation ||
          command.operation_revision < previous.operation_revision) {
        return Result<ResolvedRuntimeScaleAcceptedDTO>::Ok(make_scale_acceptance(
            command,
            accepted_resolved_runtime_scale_result_
                ? accepted_resolved_runtime_scale_result_->acceptance_sequence
                : runtime_scale_acceptance_sequence_,
            clock_.now()));
      }
    } else if (command.expected_runtime_scale_generation.value() != 0U ||
               command.requested_runtime_scale_generation.value() != 0U) {
      return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
          MakeError(ErrorCode::kExecutionRejected, ErrorReason::resolved_runtime_scale_initial_generation_invalid));
    }
    if (runtime_scale_acceptance_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
      return Result<ResolvedRuntimeScaleAcceptedDTO>::Err(
          MakeError(ErrorCode::kInternalError, ErrorReason::runtime_scale_acceptance_sequence_exhausted));
    }
    accepted = make_scale_acceptance(command, ++runtime_scale_acceptance_sequence_, clock_.now());
    accepted_resolved_runtime_scale_command_ = command;
    accepted_resolved_runtime_scale_result_ = accepted;
  }
  submission_lock.unlock();

  execution_backend_.apply_runtime_velocity_scale(command.requested_scale, command.value_sequence);
  emit_event({KernelEventType::kRuntimeVelocityScaleChanged,
              accepted_execution_id,
              clock_.now(),
              {},
              {},
              std::nullopt,
              {{"new_scale", format_double(command.requested_scale)},
               {"runtime_scale_generation",
                std::to_string(command.requested_runtime_scale_generation.value())}}});
  return Result<ResolvedRuntimeScaleAcceptedDTO>::Ok(std::move(accepted));
}

void ExecutionKernel::store_runtime_scale_setting(const double scale,
                                                  const std::uint64_t sequence) {
  if (scheduler_detach_started_.load(std::memory_order_seq_cst) || !std::isfinite(scale) ||
      scale < 0.0 || scale > 1.0)
    return;
  // OD-72: no operation or generation is involved; the participant's leaf
  // lock orders it with every other value by `sequence`.
  execution_backend_.apply_runtime_velocity_scale(scale, sequence);
}

RuntimeScaleMechanismAvailability ExecutionKernel::runtime_scale_availability() const noexcept {
  return execution_backend_.runtime_velocity_scale_availability();
}

Result<ResolvedRuntimeScaleStatusDTO> ExecutionKernel::runtime_scale_status(
    const OperationNumber& operation_id, const ControlBindingId& control_binding_id) const {
  if (!operation_id.nonzero() || control_binding_id.empty()) {
    return Result<ResolvedRuntimeScaleStatusDTO>::Err(
        MakeError(ErrorCode::kInvalidRequest, ErrorReason::runtime_scale_status_query_invalid));
  }
  std::optional<ResolvedExecutionBindingDTO> binding;
  std::optional<ResolvedRuntimeScaleCommandDTO> command;
  {
    std::lock_guard scale_lock(resolved_runtime_scale_mutex_);
    binding = active_correlation_.resolved_binding();
    if (!binding.has_value() || binding->operation_id != operation_id ||
        binding->control_binding_id != control_binding_id) {
      return Result<ResolvedRuntimeScaleStatusDTO>::Err(
          MakeError(ErrorCode::kMissingReference, ErrorReason::runtime_scale_status_binding_not_active));
    }
    if (!accepted_resolved_runtime_scale_command_.has_value() ||
        accepted_resolved_runtime_scale_command_->operation_id != operation_id ||
        accepted_resolved_runtime_scale_command_->control_binding_id != control_binding_id) {
      return Result<ResolvedRuntimeScaleStatusDTO>::Err(
          MakeError(ErrorCode::kMissingReference, ErrorReason::runtime_scale_status_not_initialized));
    }
    command = *accepted_resolved_runtime_scale_command_;
  }

  auto mechanism = execution_backend_.runtime_velocity_scale_status();
  RuntimeScaleApplicationState application_state = RuntimeScaleApplicationState::kPending;
  if (!mechanism.supported) {
    application_state = RuntimeScaleApplicationState::kRejected;
    if (!mechanism.error.has_value()) {
      mechanism.error = MakeError(ErrorCode::kUnsupportedCapability, ErrorReason::runtime_scale_mechanism_unsupported);
    }
  } else if (mechanism.error.has_value()) {
    application_state = RuntimeScaleApplicationState::kFailed;
  } else if (mechanism.active && mechanism.acknowledgement_sequence != 0U &&
             std::abs(mechanism.commanded_scale - command->requested_scale) <= 1e-12 &&
             std::abs(mechanism.applied_scale - command->requested_scale) <= 1e-9) {
    application_state = RuntimeScaleApplicationState::kApplied;
  }

  return Result<ResolvedRuntimeScaleStatusDTO>::Ok(
      ResolvedRuntimeScaleStatusDTO{command->operation_id,
                                    command->operation_revision,
                                    command->participant_id,
                                    command->controllable_component_id,
                                    command->command_target_id,
                                    command->capability_id,
                                    command->control_domain_id,
                                    command->control_domain_revision,
                                    command->control_binding_id,
                                    command->control_binding_revision,
                                    command->controller_goal_id,
                                    command->controller_topology_id,
                                    command->topology_revision,
                                    command->control_route_id,
                                    command->scaling_domain_id,
                                    command->resources,
                                    command->active_control_configuration_id,
                                    command->active_control_configuration_generation,
                                    command->requested_runtime_scale_generation,
                                    mechanism.commanded_scale,
                                    mechanism.applied_scale,
                                    mechanism.virtual_trajectory_time_s,
                                    binding->provider_runtime_epoch,
                                    mechanism.acknowledgement_sequence,
                                    mechanism.acknowledgement_timestamp_ns,
                                    application_state,
                                    mechanism.error});
}

}  // namespace manyforge::core
