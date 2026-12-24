#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <manyforge_core/types/io_signal.hpp>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::core {

/// Scalar subset of the existing Program expression value contract. No pose,
/// records, arithmetic or scripting. Construct string alternatives explicitly
/// with std::string/in_place_type<string>, never an implicitly converted char*.
using IoConditionValueDTO = std::variant<bool, std::int64_t, double, std::string>;

enum class IoConditionValueKind { kBoolean, kInt64, kFloat64, kString };

struct IoConditionBlackboardKeyDTO final {
  std::string name;
  friend auto operator<=>(const IoConditionBlackboardKeyDTO&,
                          const IoConditionBlackboardKeyDTO&) = default;
};

/// The state of one global rule, `interrupt_state.<rule>` in a node
/// condition (OD-510 (9), OD-515 (A1)): a string `inactive | clear |
/// tripped` read from the I/O service's slot of that rule; `unknown` is an
/// unavailable input. The rule id resolves to its slot at arm.
struct IoConditionRuleStateDTO final {
  InterruptPolicyId rule_id;
  friend auto operator<=>(const IoConditionRuleStateDTO&,
                          const IoConditionRuleStateDTO&) = default;
};

/// The names of an I/O device's anomaly values, `io_anomaly.<component>.<name>`
/// in a condition: three int64 counters. They are read from the I/O
/// service's slot of that device, which the host feeds at every change of the
/// counters; there is no engine round trip.
inline constexpr std::string_view kIoAnomalyOutputOverwritten = "output_overwritten";
inline constexpr std::string_view kIoAnomalyWrongIoSeqNumber = "wrong_io_seq_number";
inline constexpr std::string_view kIoAnomalyOutputExternallySet = "output_externally_set";

/// The slot field of an anomaly value name (counters 0..2);
/// `npos` for any other name.
inline constexpr std::size_t kIoAnomalyFieldCount = 3U;
inline constexpr std::size_t kIoAnomalyUnknownField = static_cast<std::size_t>(-1);
[[nodiscard]] inline constexpr std::size_t IoAnomalyField(std::string_view name) {
  return name == kIoAnomalyOutputOverwritten    ? 0U
         : name == kIoAnomalyWrongIoSeqNumber   ? 1U
         : name == kIoAnomalyOutputExternallySet ? 2U
                                                 : kIoAnomalyUnknownField;
}

struct IoConditionIoAnomalyDTO final {
  ControllableComponentId component_id;
  std::string name;
  friend auto operator<=>(const IoConditionIoAnomalyDTO&,
                          const IoConditionIoAnomalyDTO&) = default;
};

/// Inputs are already resolved by the existing Program/activation binding.
/// There is no parameter alternative and no source lookup/cache in evaluation.
using IoConditionInputSourceDTO = std::variant<IoSignalId, IoConditionBlackboardKeyDTO,
                                               IoConditionRuleStateDTO, IoConditionIoAnomalyDTO>;

struct IoConditionInputDTO final {
  IoConditionInputSourceDTO source;
  IoConditionValueKind value_kind;
};

struct IoConditionInputReferenceDTO final {
  std::size_t input_index;
};

using IoConditionOperandDTO = std::variant<IoConditionInputReferenceDTO, IoConditionValueDTO>;

enum class IoConditionComparison {
  kEqual,
  kNotEqual,
  kLess,
  kLessEqual,
  kGreater,
  kGreaterEqual,
};

struct IoConditionCompareDTO final {
  IoConditionComparison comparison;
  IoConditionOperandDTO left;
  IoConditionOperandDTO right;
};

struct IoConditionAllDTO final {
  std::vector<std::size_t> children;
};

struct IoConditionAnyDTO final {
  std::vector<std::size_t> children;
};

struct IoConditionNotDTO final {
  std::size_t child;
};

using IoConditionNodeDTO =
    std::variant<IoConditionCompareDTO, IoConditionAllDTO, IoConditionAnyDTO, IoConditionNotDTO>;

/// Canonical postorder: every child index is smaller than its parent. All/Any
/// have at least two children; the last node is the root, and every declared
/// input/node is reachable. This bounds validation/evaluation without recursion.
struct IoConditionDefinitionDTO final {
  std::vector<IoConditionInputDTO> inputs;
  std::vector<IoConditionNodeDTO> nodes;
};

/// Explicit caller bounds, with no product defaults or imported script limits.
struct IoConditionLimitsDTO final {
  std::size_t maximum_inputs;
  std::size_t maximum_nodes;
  std::size_t maximum_edges;
  std::size_t maximum_depth;
  std::size_t maximum_identity_bytes;
  std::size_t maximum_string_bytes;
};

}  // namespace manyforge::core
