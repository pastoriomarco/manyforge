#include "execution_host_perception.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/observed_set.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <tuple>
#include <utility>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

[[nodiscard]] core::ErrorDTO NoComponent() {
  return core::MakeError(core::error_codes::kProgramRuntimeOwnerUnavailable);
}

[[nodiscard]] core::ErrorDTO ObservationFailed(core::ErrorReason reason,
                                               std::uint8_t provider_reason = 0U) {
  link::ErrorDetailsObservationFailureT details;
  if (provider_reason != 0U) details.provider_reason = provider_reason;
  return core::MakeError("observation_failed", reason, std::move(details));
}

[[nodiscard]] core::ErrorDTO InvalidMember(std::string path) {
  return core::ProblemError(std::move(path), core::ProblemKind::invalid_value)
      .AsError<link::ErrorDetailsInvalidRequestT>(core::kErrorRequestInvalidCode);
}

[[nodiscard]] bool Finite(const auto &values) {
  return std::all_of(values.begin(), values.end(), [](const double value) { return std::isfinite(value); });
}

[[nodiscard]] double Distance(const std::array<double, 3> &a, const std::array<double, 3> &b) {
  const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
  return std::sqrt(x * x + y * y + z * z);
}

[[nodiscard]] link::ObserveOutcome OutcomeOf(const ObservationKind kind) noexcept {
  switch (kind) {
    case ObservationKind::kObserved: return link::ObserveOutcome::observed;
    case ObservationKind::kEmpty: return link::ObserveOutcome::empty;
    case ObservationKind::kNothingRecognised: return link::ObserveOutcome::nothing_recognised;
  }
  return link::ObserveOutcome::observed;
}

}  // namespace

// The part list

PerceptionPartList::PerceptionPartList(const std::size_t capacity) : capacity_(capacity) {
  parts_.reserve(capacity_);  // C3: never grows after configuration
}

Selection PerceptionPartList::Select() {
  const std::lock_guard lock(mutex_);
  if (!observed_in_run_ || !kind_) return core::ErrorReason::not_observed;
  for (auto &part : parts_) {
    if (part.claimed || part.failed) continue;
    part.claimed = true;
    return part;
  }
  if (*kind_ == ObservationKind::kEmpty) return core::ErrorReason::empty;
  if (*kind_ == ObservationKind::kNothingRecognised) return core::ErrorReason::nothing_recognised;
  return core::ErrorReason::all_parts_tried;
}

bool PerceptionPartList::Mark(const std::string_view object_id) {
  const std::lock_guard lock(mutex_);
  for (auto &part : parts_) {
    if (part.object_id != object_id) continue;
    part.failed = true;
    return true;
  }
  return false;
}

std::vector<std::array<double, 3>> PerceptionPartList::FailedPositions() const {
  std::vector<std::array<double, 3>> failed;
  failed.reserve(capacity_);  // before the lock: no allocation under it
  const std::lock_guard lock(mutex_);
  for (const auto &part : parts_)
    if (part.failed) failed.push_back(part.position_m);
  return failed;
}

std::optional<std::uint64_t> PerceptionPartList::LastObservation(
    const std::uint64_t prepared_generation) const {
  const std::lock_guard lock(mutex_);
  if (seeded_generation_ != prepared_generation) return std::nullopt;
  return last_observation_;
}

void PerceptionPartList::Seed(const std::uint64_t prepared_generation, const std::uint64_t highest) {
  const std::lock_guard lock(mutex_);
  seeded_generation_ = prepared_generation;
  last_observation_ = highest;
}

void PerceptionPartList::Replace(const std::uint64_t observation, std::vector<ObservedPart> parts,
                                 const ObservationKind kind) {
  // At most the capacity (the provider is asked for no more and the element
  // refuses more): the swap moves storage, never allocates under the lock.
  parts.reserve(capacity_);
  {
    const std::lock_guard lock(mutex_);
    parts_.swap(parts);
    kind_ = kind;
    observed_in_run_ = true;
    last_observation_ = observation;
  }
  // The old list is released here, outside the lock.
}

void PerceptionPartList::CloseRun(bool scene_reloaded) {
  std::vector<ObservedPart> discarded;  // destroyed after unlocking
  const std::lock_guard lock(mutex_);
  observed_in_run_ = false;
  if (scene_reloaded) {
    parts_.swap(discarded);
    kind_.reset();
    return;
  }
  for (auto &part : parts_) part.claimed = false;
}

PerceptionElement::PerceptionElement(std::shared_ptr<IPerceptionRequests> component_requests)
    : requests(std::move(component_requests)), parts(requests->Settings().max_instances) {}

// ---------------------------------------------------------------------------

std::vector<ObservedPart> OrderedParts(std::vector<ObservedPart> parts,
                                       const PerceptionOrderPolicy policy,
                                       const std::vector<std::array<double, 3>> &failed,
                                       const double tolerance_m) {
  std::sort(parts.begin(), parts.end(), [policy](const ObservedPart &a, const ObservedPart &b) {
    const double key_a = policy == PerceptionOrderPolicy::kHighestFirst ? a.position_m[2] : a.score;
    const double key_b = policy == PerceptionOrderPolicy::kHighestFirst ? b.position_m[2] : b.score;
    if (key_a != key_b) return key_a > key_b;
    return a.object_id < b.object_id;
  });
  // Failed marks carry over one to one, nearest pair first, within the
  // tolerance (contract §5.11). Bounded: at most 128 x 128 pairs.
  struct Pair {
    double distance;
    std::size_t old_index;
    std::size_t new_index;
  };
  std::vector<Pair> pairs;
  pairs.reserve(failed.size() * parts.size());
  for (std::size_t old_index = 0U; old_index < failed.size(); ++old_index)
    for (std::size_t new_index = 0U; new_index < parts.size(); ++new_index) {
      const double distance = Distance(failed[old_index], parts[new_index].position_m);
      if (distance <= tolerance_m) pairs.push_back({distance, old_index, new_index});
    }
  std::sort(pairs.begin(), pairs.end(), [](const Pair &a, const Pair &b) {
    return std::tie(a.distance, a.old_index, a.new_index) <
           std::tie(b.distance, b.old_index, b.new_index);
  });
  std::vector<bool> old_used(failed.size(), false);
  for (const auto &pair : pairs) {
    if (old_used[pair.old_index] || parts[pair.new_index].failed) continue;
    old_used[pair.old_index] = true;
    parts[pair.new_index].failed = true;
  }
  return parts;
}

PerceptionScene &NoPerceptionScene() noexcept {
  class None final : public PerceptionScene {
   public:
    std::variant<std::uint64_t, core::ErrorDTO> HighestObservation(const std::string &) noexcept override {
      return NoComponent();
    }
    std::variant<ObservedSetCommitted, core::ErrorDTO> ReplaceObservedSet(
        const ObservedSetCommit &) noexcept override {
      return NoComponent();
    }
  };
  static None none;
  return none;
}

// ---------------------------------------------------------------------------

ObservationAnswer ServeObserve(PerceptionElement *element, PerceptionScene &scene, std::optional<double> budget_s,
                               const std::function<void()> &accepted, const std::stop_token &cancel) noexcept {
  try {
    if (element == nullptr) return NoComponent();
    const auto &settings = element->requests->Settings();
    if (budget_s && (!std::isfinite(*budget_s) || *budget_s <= 0.0))
      return InvalidMember("best_effort_budget_s");
    const auto availability = element->requests->Availability();
    if (!availability.enabled || availability.camera_unavailable) {
      link::ErrorDetailsComponentActionT details;
      details.component_id = settings.component_id;
      if (!availability.enabled) return core::MakeError("component_not_enabled", std::move(details));
      return core::MakeError("perception_camera_unavailable", std::move(details));
    }
    PerceptionGoal goal;
    // OD-466 (2): best effort is the node's opt-in, with its budget.
    if (budget_s)
      goal.work_budget = std::chrono::nanoseconds(
          static_cast<std::int64_t>(std::llround(*budget_s * 1e9)));
    accepted();

    // OD-465 (7): the next number is the last accepted one plus one; the
    // start is the scene's highest, read once after each Prepare or Recover.
    const auto generation = element->requests->PreparedGeneration();
    auto last = element->parts.LastObservation(generation);
    if (!last) {
      auto highest = scene.HighestObservation(settings.component_id);
      if (auto *error = std::get_if<core::ErrorDTO>(&highest)) return std::move(*error);
      element->parts.Seed(generation, std::get<std::uint64_t>(highest));
      last = std::get<std::uint64_t>(highest);
    }
    if (cancel.stop_requested()) return ObservationEnd{link::ObserveOutcome::interrupted};
    goal.observation = *last + 1U;
    goal.model_id = settings.model_id;
    goal.model_revision = settings.model_revision;
    goal.max_instances = settings.max_instances;
    goal.max_posed = settings.max_posed_per_observation.value_or(0U);
    goal.reuse_policy = settings.reuse_policy;
    const auto answer = element->requests->Observe(goal, cancel);

    switch (answer.outcome) {
      case PerceptionOutcome::kNotAnswering:
        // OD-466 (2): the goal was cancelled and the component faults.
        return ObservationFailed(core::ErrorReason::provider_not_answering, answer.reason);
      case PerceptionOutcome::kProviderExited:
        return ObservationFailed(core::ErrorReason::provider_exited);
      case PerceptionOutcome::kPoseNotInCellFrame:
        return ObservationFailed(core::ErrorReason::pose_not_in_cell_frame);
      case PerceptionOutcome::kRejected:
        return ObservationFailed(core::ErrorReason::rejected, answer.reason);
      case PerceptionOutcome::kFailed:
        return ObservationFailed(core::ErrorReason::failed, answer.reason);
      case PerceptionOutcome::kCancelled:
        if (cancel.stop_requested()) return ObservationEnd{link::ObserveOutcome::interrupted};
        return ObservationFailed(core::ErrorReason::cancelled, answer.reason);
      case PerceptionOutcome::kPartial:
        // Without the opt-in a partial answer fails the observation.
        if (!goal.work_budget)
          return ObservationFailed(core::ErrorReason::failed);
        break;
      case PerceptionOutcome::kComplete:
      case PerceptionOutcome::kValidEmpty:
        break;
    }
    // A cancel before the commit is sent: nothing changes (E4).
    if (cancel.stop_requested()) return ObservationEnd{link::ObserveOutcome::interrupted};
    if (answer.posed.size() > settings.max_instances)
      return ObservationFailed(core::ErrorReason::failed);
    ObservedSetCommit commit;
    commit.component_id = settings.component_id;
    commit.observation = goal.observation;
    commit.objects.reserve(answer.posed.size());
    const core::ControllableComponentId component(settings.component_id);
    for (std::size_t row = 0U; row < answer.posed.size(); ++row) {
      const auto &instance = answer.posed[row];
      if (instance.class_id >= settings.class_names.size() || !Finite(instance.position_m) ||
          !Finite(instance.orientation_xyzw) || !std::isfinite(instance.score))
        return ObservationFailed(core::ErrorReason::failed);
      ObservedPart part;
      // Row `<i>`: the place among the posed instances (spec 210 §3.9.3).
      part.object_id = core::ObservedObjectId(component, goal.observation, row).value();
      part.position_m = instance.position_m;
      part.orientation_xyzw = instance.orientation_xyzw;
      part.class_name = settings.class_names[instance.class_id];
      part.mesh_index = settings.class_mesh[instance.class_id];
      part.score = instance.score;
      commit.objects.push_back(std::move(part));
    }
    // Sent: it completes; a cancel from here on changes nothing (atomic).
    auto committed = scene.ReplaceObservedSet(commit);
    if (auto *refused = std::get_if<core::ErrorDTO>(&committed)) {
      auto failure = ObservationFailed(core::ErrorReason::observed_set_commit_refused);
      core::SetCause(failure, std::move(*refused));
      return failure;
    }
    const auto kind = !commit.objects.empty()         ? ObservationKind::kObserved
                      : answer.detections_total == 0U ? ObservationKind::kEmpty
                                                      : ObservationKind::kNothingRecognised;
    const auto parts_observed = commit.objects.size();
    element->parts.Replace(
        goal.observation,
        OrderedParts(std::move(commit.objects), settings.order_policy,
                     element->parts.FailedPositions(), settings.failed_mark_match_tolerance_m),
        kind);
    return ObservationEnd{OutcomeOf(kind), parts_observed,
                          std::get<ObservedSetCommitted>(committed).scene_revision_id};
  } catch (const std::exception &exception) {
    auto error = core::MakeError(core::error_codes::kInternalError);
    core::SetCause(error, core::CauseOf(exception, error.code, engine_link::kExecutionHostReceiver.producer));
    return error;
  } catch (...) {
    return core::MakeError(core::error_codes::kInternalError, core::ErrorReason::unknown_non_std_exception);
  }
}

SelectionAnswer ServeSelectPart(PerceptionElement *element) noexcept {
  if (element == nullptr) return NoComponent();
  auto selection = element->parts.Select();
  if (const auto *reason = std::get_if<core::ErrorReason>(&selection))
    return core::MakeError("no_part_pickable", *reason);
  return std::get<ObservedPart>(std::move(selection));
}

MarkAnswer ServeMarkPart(PerceptionElement *element, const std::string_view key) noexcept {
  if (element == nullptr) return NoComponent();
  if (key.empty()) return InvalidMember("part_key");
  if (!element->parts.Mark(key)) {
    link::ErrorDetailsPartKeyT details;
    details.part_key = key;
    return core::MakeError("part_not_listed", std::move(details));
  }
  return std::monostate{};
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
