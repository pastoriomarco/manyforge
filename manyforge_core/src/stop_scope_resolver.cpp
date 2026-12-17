#include <algorithm>
#include <manyforge_core/stop_scope_resolver.hpp>
#include <type_traits>
#include <variant>

namespace manyforge::core {
namespace {

constexpr std::uint64_t kMaximumIJsonInteger = 9'007'199'254'740'991ULL;

template <typename Counter>
[[nodiscard]] bool safe_counter(const Counter& value) noexcept {
  return value.value() <= kMaximumIJsonInteger;
}

[[nodiscard]] bool selector_expectations_safe(const StopSelectorView& selector) noexcept {
  return std::visit(
      [](const auto& targets) {
        using Targets = std::decay_t<decltype(targets)>;
        if constexpr (std::is_same_v<Targets, std::span<const StopOperationTargetDTO>>) {
          return std::ranges::all_of(targets, [](const auto& target) {
            return safe_counter(target.expected_operation_revision);
          });
        } else if constexpr (std::is_same_v<Targets, StopComponentTargets>) {
          return std::ranges::all_of(targets.rows(), [](const auto& target) {
            return safe_counter(target.expected_component_lifecycle_generation);
          });
        } else {
          return std::ranges::all_of(targets.rows(), [](const auto& target) {
            return target.expected_operation_resource_generation <= kMaximumIJsonInteger;
          });
        }
      },
      selector);
}

[[nodiscard]] bool terminal_state(OperationStateKind state) noexcept {
  switch (state) {
    case OperationStateKind::kCompleted:
    case OperationStateKind::kStopped:
    case OperationStateKind::kFailed:
    case OperationStateKind::kInterrupted:
    case OperationStateKind::kInterventionRequired:
    case OperationStateKind::kCancelledPreDispatch:
      return true;
    case OperationStateKind::kQueued:
    case OperationStateKind::kResolving:
    case OperationStateKind::kPlanning:
    case OperationStateKind::kValidating:
    case OperationStateKind::kPrepared:
    case OperationStateKind::kDispatching:
    case OperationStateKind::kExecuting:
    case OperationStateKind::kStopping:
      return false;
  }
  return false;
}

}  // namespace

std::optional<std::string_view> NormalizedStopIntentFieldError(const StopIntentDTO& intent) {
  return NormalizedStopIntentFieldError(ViewStopIntent(intent));
}

std::optional<std::string_view> NormalizedStopIntentFieldError(const StopIntentView& intent) {
  const auto field = stop_intent_field_error(intent);
  if (field.has_value() && *field != "stop_reason_invalid") {
    return field;
  }
  if ((field == "stop_reason_invalid" && stop_selector_field_error(intent.selector)) ||
      !selector_expectations_safe(intent.selector)) {
    return "selector";
  }
  return std::nullopt;
}

bool stop_requires_containment(const OperationStateKind state, const bool effect_uncertain) noexcept {
  return !terminal_state(state) || effect_uncertain;
}

StopTargetResolution classify_stop_operation_target(
    const StopOperationTargetDTO& target, const std::optional<OperationRevision> current_revision,
    const bool requires_containment, const bool known_historical) noexcept {
  if (!current_revision.has_value()) {
    return known_historical ? StopTargetResolution::kNoEffect : StopTargetResolution::kUnknown;
  }
  if (!requires_containment) return StopTargetResolution::kNoEffect;
  return target.expected_operation_revision == *current_revision
             ? StopTargetResolution::kExact
             : StopTargetResolution::kStaleMetadata;
}

const StopScopeComponentSnapshotDTO* find_stop_component(
    const std::span<const StopScopeComponentSnapshotDTO> components,
    std::string_view component) noexcept {
  const auto found = std::lower_bound(
      components.begin(), components.end(), component,
      [](const auto& row, std::string_view id) {
        return row.controllable_component_id.value() < id;
      });
  return found != components.end() && found->controllable_component_id.value() == component
             ? &*found : nullptr;
}

const StopScopeComponentSnapshotDTO* find_stop_resource_owner(
    const std::span<const StopScopeComponentSnapshotDTO> components,
    std::string_view resource) noexcept {
  for (const auto& component : components) {
    if (std::ranges::any_of(component.resources, [&](const auto& id) { return id.value() == resource; }))
      return &component;
  }
  return nullptr;
}

}  // namespace manyforge::core
