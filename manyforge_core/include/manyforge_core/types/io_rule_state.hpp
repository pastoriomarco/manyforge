#pragma once

#include <cstddef>
#include <cstdint>
#include <manyforge_core/types/io_rule.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::core {

/// State key `interrupt_state.<rule_id>`: `inactive | clear |
/// tripped`. `kUnknown` is an active rule that can't watch its signals: the
/// key is withdrawn (absent) and the rule gates its scope.
enum class IoGlobalRuleState { kInactive, kClear, kTripped, kUnknown };

/// Exact installed activation, independent of a Run or operation token. These
/// are existing owner/catalog/publication identities, never a new cursor.
struct IoRuleStateContextDTO final {
  std::uint64_t catalog_generation;
  ActiveBundlePublicationGeneration active_publication_generation{0U};
  RetainedBundleId retained_bundle_id;
  GraphRevision graph_revision;
  friend bool operator==(const IoRuleStateContextDTO&, const IoRuleStateContextDTO&) = default;
};

struct IoRuleStateDTO final {
  InterruptPolicyId rule_id;
  IoGlobalRuleState state;
  /// Actual retained causal acquisition only. Baseline matches and clear
  /// transitions do not manufacture a source event.
  std::optional<IoRuleAcquisitionKeyDTO> triggering_acquisition{};
  /// Typed cause while the rule can't watch (`kUnknown`); absent otherwise.
  std::optional<ErrorDTO> unavailable_reason{};
  friend bool operator==(const IoRuleStateDTO&, const IoRuleStateDTO&) = default;
};

struct IoRuleStateChangeDTO final {
  IoRuleStateContextDTO context;
  IoRuleStateDTO rule;
  TimePoint occurred_at_ns;
  friend bool operator==(const IoRuleStateChangeDTO&, const IoRuleStateChangeDTO&) = default;
};

/// One rule's state as the engine's fact F6 (`rule_state`) carries it:
/// `sequence` rises at every change of the rule's state (from 1; 0 before
/// its first change since install), `changed_at_ns` is that change's Kernel
/// clock time. A trip and clear between two reads shows as a sequence step
/// of two; a wait on the rule is kept at the source (RuleStateWatch, D8).
struct IoRuleStateFactDTO final {
  InterruptPolicyId rule_id;
  IoGlobalRuleState state{IoGlobalRuleState::kUnknown};
  std::uint64_t sequence{};
  TimePoint changed_at_ns{};
  /// The Program blackboard keys the rule's condition reads, sorted and
  /// unique (the installed catalog's, contract F6 "the rule catalog at
  /// install"): the engine's value-write default and `interrupt_state.*`.
  std::vector<std::string> read_keys{};
  friend bool operator==(const IoRuleStateFactDTO&, const IoRuleStateFactDTO&) = default;
};

/// One changed rule state as the Kernel hands it to the I/O service after
/// its unlock (OD-515 (A1)): the rule's index in the installed catalog, its
/// state, the F6 `sequence` of that change and, while `kUnknown`, its typed
/// cause. The service keeps one slot per rule; a newer sequence wins.
struct IoRuleStateSlotDTO final {
  std::size_t rule_index{};
  IoGlobalRuleState state{IoGlobalRuleState::kUnknown};
  std::uint64_t state_sequence{};
  std::optional<ErrorDTO> unavailable_reason{};
  friend bool operator==(const IoRuleStateSlotDTO&, const IoRuleStateSlotDTO&) = default;
};

/// One I/O device's anomaly values as the host hands them to the I/O service
/// at every change (`io_anomaly.<component>.<name>` in a condition). The
/// service keeps one slot per device of its catalog; a row of a device with no
/// slot has no consumer and is ignored.
struct IoAnomalyRowDTO final {
  ControllableComponentId component_id;
  std::int64_t output_overwritten{};
  std::int64_t wrong_io_seq_number{};
  std::int64_t output_externally_set{};
  friend bool operator==(const IoAnomalyRowDTO&, const IoAnomalyRowDTO&) = default;
};

/// A wait on `interrupt_state.<rule>` (contract §5.4, D8): evaluated at
/// every change of the rule's state, kept once met until released. Level:
/// met when the state is `expected` (the current state at registration
/// included). Edge: met at the first change into `expected` after
/// registration.
struct IoRuleStateWatchRequestDTO final {
  ProgramRunNumber program_run_id;
  InterruptPolicyId rule_id;
  IoGlobalRuleState expected{IoGlobalRuleState::kTripped};
  IoWatchTrigger trigger{IoWatchTrigger::kLevel};
  /// Wait for value's `!=` (the rule state key is a string: `==` and `!=`
  /// only): met by a known state other than `expected`. Last field.
  bool not_equal{};
};

/// Whether `state` meets the watch's condition (an unknown state, the key
/// withdrawn, never does; Wait for value keeps waiting on an empty key).
[[nodiscard]] inline bool rule_state_watch_meets(const IoRuleStateWatchRequestDTO& request,
                                                 const IoGlobalRuleState state) noexcept {
  if (state == IoGlobalRuleState::kUnknown) return false;
  return request.not_equal ? state != request.expected : state == request.expected;
}

struct IoRuleStateWatchResultDTO final {
  /// kPending, kMatched, or kReleased once released (or never registered).
  IoWatchState state{IoWatchState::kReleased};
  /// The rule's state change that met it (or its state at registration).
  std::optional<IoRuleStateFactDTO> matched{};
};

/// Every rule's current state, captured from Kernel memory under one lock;
/// neither silence nor an absent catalog can be interpreted as fabricated clear.
struct IoRuleStateBaselineDTO final {
  IoRuleStateContextDTO context;
  std::vector<IoRuleStateDTO> states;
  friend bool operator==(const IoRuleStateBaselineDTO&, const IoRuleStateBaselineDTO&) = default;
};

inline std::string_view io_global_rule_state_token(IoGlobalRuleState state) noexcept {
  switch (state) {
    case IoGlobalRuleState::kInactive:
      return "inactive";
    case IoGlobalRuleState::kClear:
      return "clear";
    case IoGlobalRuleState::kTripped:
      return "tripped";
    case IoGlobalRuleState::kUnknown:
      return "unknown";
  }
  return {};
}

inline std::optional<std::string_view> io_rule_state_context_field_error(
    const IoRuleStateContextDTO& context) noexcept {
  const auto identity = [](const auto& id) {
    return !id.empty() && id.value().find('\0') == std::string::npos;
  };
  if (!identity(context.retained_bundle_id) ||
      !identity(context.graph_revision) || context.catalog_generation == 0U ||
      !context.active_publication_generation.nonzero() ||
      context.active_publication_generation.value() > 9'007'199'254'740'991ULL)
    return "io_rule_state_context_invalid";
  return std::nullopt;
}

inline std::optional<std::string_view> io_rule_state_field_error(
    const IoRuleStateContextDTO& context, const IoRuleStateDTO& row) noexcept {
  if (const auto error = io_rule_state_context_field_error(context)) return error;
  if (row.rule_id.empty() || row.rule_id.value().find('\0') != std::string::npos ||
      io_global_rule_state_token(row.state).empty() ||
      (row.state != IoGlobalRuleState::kTripped && row.triggering_acquisition) ||
      (row.state == IoGlobalRuleState::kUnknown) != row.unavailable_reason.has_value() ||
      (row.unavailable_reason && row.unavailable_reason->code.empty()))
    return "io_rule_state_row_invalid";
  if (row.triggering_acquisition) {
    const auto& acquired = *row.triggering_acquisition;
    if (acquired.source_id.empty() || acquired.incarnation.empty() ||
        acquired.source_id.value().find('\0') != std::string::npos ||
        acquired.incarnation.value().find('\0') != std::string::npos ||
        acquired.source_sequence == 0U || acquired.source_cursor.record_sequence == 0U ||
        acquired.source_cursor.source_id != acquired.source_id ||
        acquired.source_cursor.catalog_generation != context.catalog_generation)
      return "io_rule_state_acquisition_invalid";
  }
  return std::nullopt;
}

inline std::optional<std::string_view> io_rule_state_baseline_field_error(
    const IoRuleStateBaselineDTO& baseline) noexcept {
  if (const auto error = io_rule_state_context_field_error(baseline.context)) return error;
  const IoRuleStateDTO* previous = nullptr;
  for (const auto& row : baseline.states) {
    if (const auto error = io_rule_state_field_error(baseline.context, row)) return error;
    if (previous && previous->rule_id >= row.rule_id) return "io_rule_state_rows_not_canonical";
    previous = &row;
  }
  return std::nullopt;
}

}  // namespace manyforge::core
