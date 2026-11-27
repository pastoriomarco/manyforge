#pragma once

// The Program values a run reads and writes (model §2.1 "Program values"; E3,
// D23; spec 420's `blackboard_keys`): the declared keys with their types,
// access, persistence and initial values, the computed keys and the
// value-source expressions, checked once with the one C++ expression engine
// (manyforge_deployment/expression.hpp, the engine the Python binding calls
// today). Built once per captured Program (S2.7 reads Program v5 into
// ProgramValuesInput) and shared, immutable, by the run's value store and its
// input resolver.
//
// Runner map: manyforge_behavior/orchestration_values.py
// (`validate_blackboard_value`, `_matches_scalar_type`, `_validate_fields`,
// `_evaluate`, `_program_parameter_values`), program_expressions.py
// (`_ENGINE_TYPES`, `ExpressionEnvironment.from_declarations`,
// `computed_key_order`, `engine_value`, `evaluate`) and program.py (the
// system-owned key namespaces).

#include "manyforge_program_engine/types.hpp"

#include <manyforge_deployment/expression.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

namespace expr = deployment::expression;

// ---------------------------------------------------------------------------
// System-owned keys (program.py): written by the engine only, read like any
// key. Operator edits and these system writes are inputs, not writers
// (OD-406).
// ---------------------------------------------------------------------------

inline constexpr std::string_view kNodeOutcomeNamespace = "node_outcome";
inline constexpr std::string_view kInterruptStateNamespace = "interrupt_state";
inline constexpr std::string_view kMotionGroupStateNamespace = "motion_group_state";
inline constexpr std::string_view kActiveTcpNamespace = "active_tcp";

/// `node_outcome.<id>` holds `none` from run start and from each new attempt
/// of its node until that attempt's result.
inline constexpr std::string_view kNodeOutcomeNone = "none";
inline constexpr std::array<std::string_view, 7> kNodeEndedOutcomes{
    "completed", "failed",      "preempted",       "superseded",
    "refused_by_priority", "signal_trip", "no_signal_trip"};
inline constexpr std::array<std::string_view, 3> kInterruptStateValues{
    "inactive", "clear", "tripped"};
inline constexpr std::array<std::string_view, 7> kMotionGroupStateValues{
    "ready", "running", "stopping", "held", "mixed", "faulted", "unavailable"};

[[nodiscard]] std::string NodeOutcomeKey(std::string_view node_instance_id);
[[nodiscard]] std::string InterruptStateKey(std::string_view rule_id);
[[nodiscard]] std::string MotionGroupStateKey(std::string_view group_id);
[[nodiscard]] std::string ActiveTcpKey(std::string_view component_id,
                                       std::string_view command_target_id);
[[nodiscard]] bool IsNodeOutcomeKey(std::string_view key) noexcept;
[[nodiscard]] bool IsInterruptStateKey(std::string_view key) noexcept;
[[nodiscard]] bool IsMotionGroupStateKey(std::string_view key) noexcept;
/// `active_tcp/<component>/<target>`; the identifier grammar is the Program
/// validator's (S2.7), so the engine checks only the shape.
[[nodiscard]] bool IsActiveTcpKey(std::string_view key) noexcept;

// ---------------------------------------------------------------------------
// Declarations.
// ---------------------------------------------------------------------------

enum class KeyAccess : std::uint8_t { kRead, kWrite, kReadWrite };
enum class KeyPersistence : std::uint8_t { kRun, kPersistent };

[[nodiscard]] constexpr bool Readable(const KeyAccess access) noexcept {
  return access != KeyAccess::kWrite;
}
[[nodiscard]] constexpr bool Writable(const KeyAccess access) noexcept {
  return access != KeyAccess::kRead;
}

struct KeyField {
  std::string name;
  std::string type;
  friend bool operator==(const KeyField &, const KeyField &) = default;
};

/// One declared key (program.py `BlackboardKeyDeclaration`).
struct KeyDeclaration {
  std::string key;
  /// The declared type name: bool, int64, float64, string, scene_resource,
  /// string_list, stored_pose, tcp_entry, cartesian_path,
  /// coordinate_position, or a record type with `fields`.
  std::string type;
  KeyAccess access{KeyAccess::kReadWrite};
  KeyPersistence persistence{KeyPersistence::kRun};
  /// In field-name order.
  std::vector<KeyField> fields;
  /// `initial:`; nullopt leaves the key empty until written.
  std::optional<CanonicalValue> initial;
  /// A computed key's formula: its value is always the formula's result.
  std::optional<std::string> expression;
};

/// A Program parameter: constant for a run (its Program default,
/// orchestration_values.py `_program_parameter_values`).
struct ParameterDeclaration {
  std::string id;
  std::string type;
  CanonicalValue value;
};

/// One `value_sources` entry of kind `expression` (node, value path), with
/// the destination type the node's parameter schema gives it (S2.7).
struct ValueSourceExpression {
  std::string node_instance_id;
  std::string path;
  std::string text;
  expr::ValueKind destination{expr::ValueKind::kFloat64};
};

/// S2.7: the checks of a key value that need the Program's own facts
/// (program.py `validate_key_value`, `validate_pose_frame`): declared scene
/// resources, target roles, a pose key's `allowed_frames`, the captured
/// frame facts. The engine checks the value's shape first
/// (`ProgramValues::Check`); this adds the Program's rules. Returns the
/// refusal text, or nullopt when the value is valid. Called on the event
/// loop; memory only.
class KeyValueRules {
 public:
  virtual ~KeyValueRules() = default;
  [[nodiscard]] virtual std::optional<std::string> Check(
      const KeyDeclaration &declaration, const CanonicalValue &value,
      std::string_view label, bool check_frame_facts) const = 0;
};

struct ProgramValuesInput {
  std::vector<KeyDeclaration> keys;
  std::vector<ParameterDeclaration> parameters;
  std::vector<ValueSourceExpression> value_expressions;
  /// Shared with the captured Program; may be null (shape checks only).
  std::shared_ptr<const KeyValueRules> rules;
};

/// An expression that could not be evaluated
/// (orchestration_values.py `ExpressionEvaluationError`).
struct ExpressionFailure {
  /// "<label> = '<text>': <code> at character <n>: <message>".
  std::string message;
  /// The engine's diagnostic, when the engine refused.
  std::optional<expr::Diagnostic> diagnostic;
  /// The computed key whose own formula failed, when it is one.
  std::optional<std::string> computed_key;
  /// A key or parameter the expression reads has no value.
  [[nodiscard]] bool missing() const noexcept {
    return diagnostic.has_value() && diagnostic->code == "missing_value";
  }
};

using KeyValues = std::map<std::string, CanonicalValue, std::less<>>;

class ProgramValues {
 public:
  /// Checks every computed key against its declared type and every
  /// value-source expression against its destination, orders the computed
  /// keys so each follows the computed keys it reads, and refuses a cycle.
  /// A Program the engine cannot use is refused with
  /// `program_capture_resolution_failed` and details {key or node, problem}.
  [[nodiscard]] static std::variant<std::shared_ptr<const ProgramValues>,
                                    TypedError>
  Compile(ProgramValuesInput input);

  [[nodiscard]] const KeyDeclaration *Find(std::string_view key) const;
  [[nodiscard]] const std::map<std::string, KeyDeclaration, std::less<>> &
  keys() const noexcept {
    return keys_;
  }
  [[nodiscard]] const KeyValues &parameters() const noexcept {
    return parameters_;
  }
  [[nodiscard]] const std::vector<std::string> &computed_order() const noexcept {
    return computed_order_;
  }
  [[nodiscard]] const expr::CheckedExpression *Computed(
      std::string_view key) const;
  [[nodiscard]] const expr::CheckedExpression *ValueSource(
      std::string_view node_instance_id, std::string_view path) const;
  /// The `key.` names an expression reads.
  [[nodiscard]] static std::vector<std::string> KeyReferences(
      const expr::CheckedExpression &checked);
  /// The stored keys a computed key reads, through other computed keys.
  [[nodiscard]] const std::vector<std::string> &StoredInputs(
      std::string_view computed_key) const;

  /// The one check of every value a key receives, loads and writes alike
  /// (`validate_blackboard_value`); nullopt when valid, else the refusal
  /// text naming `label`.
  [[nodiscard]] std::optional<std::string> Check(
      const KeyDeclaration &declaration, const CanonicalValue &value,
      std::string_view label, bool check_frame_facts = true) const;

  /// Evaluates from one snapshot of keys (a key absent from `keys` is
  /// missing) and the run's Program parameters.
  [[nodiscard]] std::variant<CanonicalValue, ExpressionFailure> Evaluate(
      const expr::CheckedExpression &checked, const KeyValues &keys,
      std::string_view label) const;

 private:
  ProgramValues() = default;

  std::map<std::string, KeyDeclaration, std::less<>> keys_;
  KeyValues parameters_;
  std::map<std::string, std::string, std::less<>> parameter_types_;
  std::map<std::string, expr::CheckedExpression, std::less<>> computed_;
  std::vector<std::string> computed_order_;
  std::map<std::string, std::vector<std::string>, std::less<>> stored_inputs_;
  std::map<std::pair<std::string, std::string>, expr::CheckedExpression>
      value_sources_;
  std::shared_ptr<const KeyValueRules> rules_;
};

/// The expression engine's type of a declared Program type (with record
/// fields), or nullopt when expressions cannot read it.
[[nodiscard]] std::optional<expr::ValueType> ExpressionType(
    std::string_view type, const std::vector<KeyField> &fields);

/// The engine value of a Program value of `type` (the binding's
/// `ExpressionValue` with `engine_value`'s field filter); the refusal text
/// when it does not have the type's shape.
[[nodiscard]] std::variant<expr::Value, std::string> ToExpressionValue(
    const CanonicalValue &value, const expr::ValueType &type);

/// A scalar result as a Program value; an int64 outside the exact JSON
/// integer range is refused.
[[nodiscard]] std::variant<CanonicalValue, std::string> FromExpressionValue(
    const expr::Value &value);

/// An exact JSON integer (|n| ≤ 2^53 − 1) held as a number.
[[nodiscard]] bool IsExactInteger(const CanonicalValue &value) noexcept;
[[nodiscard]] CanonicalValue IntegerValue(std::int64_t value);

}  // namespace manyforge::program_engine
