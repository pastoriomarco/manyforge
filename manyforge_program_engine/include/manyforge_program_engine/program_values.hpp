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
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/node_parameters_native.generated.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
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
/// `io_anomaly.<component_id>.<name>`: an I/O device's anomaly counters (int64),
/// written by the engine from the host's F7 `io_anomaly` facts and read like
/// any key.
inline constexpr std::string_view kIoAnomalyNamespace = "io_anomaly";
inline constexpr std::array<std::string_view, 3> kIoAnomalyCounters{
    "output_overwritten", "wrong_io_seq_number", "output_externally_set"};

/// `node_outcome.<id>` holds `none` from run start and from each new attempt
/// of its node until that attempt's result.
inline constexpr std::string_view kNodeOutcomeNone = "none";
/// `stopped_by_earlier_failure`: a motion stopped by an earlier node's late
/// failure (spec 400 §7.4.5, D33, OD-411 A2).
inline constexpr std::array<std::string_view, 8> kNodeEndedOutcomes{
    "completed", "failed",      "preempted",       "superseded",
    "refused_by_priority", "signal_trip", "no_signal_trip", "stopped_by_earlier_failure"};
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
[[nodiscard]] std::string IoAnomalyKey(std::string_view component_id, std::string_view name);
[[nodiscard]] bool IsIoAnomalyKey(std::string_view key) noexcept;
/// The component of `io_anomaly.<component_id>.<name>` when `name` is one of
/// the four anomaly keys; none otherwise.
[[nodiscard]] std::optional<std::string_view> IoAnomalyKeyComponent(std::string_view key) noexcept;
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
  /// A stored_pose key's `allowed_frames` (frame references); nullopt
  /// admits every declared frame (program.py `_require_allowed_frame`).
  std::optional<std::vector<CanonicalValue>> allowed_frames;
  /// A computed key's formula: its value is always the formula's result.
  std::optional<std::string> expression;
  /// A persistent key's structure fingerprint (DeclarationFingerprint),
  /// computed once at Compile (F7); empty for other keys.
  std::string fingerprint;
};

/// The complete declared structure (type and field types, not `initial:`):
/// "sha256:" + SHA-256 of Python's compact ASCII JSON of
/// {"fields": {name: type}, "type": type}. The stored-values register keeps
/// it beside each row.
[[nodiscard]] std::string DeclarationFingerprint(const KeyDeclaration &declaration);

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

/// The captured frame facts of the Applied Program (program_frame_facts.py
/// `ProgramFrameFacts`): for each direct component frame reference, how many
/// frames of the applied component model match it (1 or 2); a reference
/// not listed matches none.
using FrameFacts = std::map<std::pair<std::string, std::string>, std::int64_t>;

/// The text bound of every runtime Program value (OD-642): the UTF-8 bytes
/// of one text, or of all the texts of one list together. One fixed
/// constant, the schema's (common.fbs TextCapacity program_value), so every
/// link row that carries Program value texts has a compile-time bound.
/// Larger content travels by reference (History, files, scene resources).
inline constexpr std::size_t kProgramValueTextBytes = link::catalog::kProgramValueBytes;

/// The Program setting `value_capacity` (OD-470 (c); spec 420 §9.2): what
/// one list value holds at most, fixed at run open. `list_items`: the
/// items of one list. A record, pose or path value is bounded member by
/// member; a pose's `position_m` and orientation (`xyzw`, `rpy_deg`) are
/// fixed-size numbers, not lists. Default 4096 items (OD-470 (ad)); the
/// range is a maintainer decision (policy rule 2a). Texts:
/// kProgramValueTextBytes.
struct ValueCapacity {
  std::size_t list_items{4096U};
};
inline constexpr std::size_t kValueCapacityListItemsMinimum = 1U;
inline constexpr std::size_t kValueCapacityListItemsMaximum = 65536U;

/// One value against kProgramValueTextBytes and `capacity` (every text,
/// every list, the texts of a list together):
/// `program_value_capacity_exceeded` with details {key, limit (`text_bytes`
/// / `list_items`), capacity, size}.
[[nodiscard]] std::optional<TypedError> CheckValueCapacity(const ValueCapacity &capacity, std::string_view key,
                                                           const CanonicalValue &value);

/// The largest text of a value, in the unit CheckValueCapacity counts: one
/// text's UTF-8 bytes, or the texts of a list of texts together; for a record
/// or a list of values, the largest inside. Nullopt when the value holds no
/// text (an empty list holds none). No allocation.
[[nodiscard]] std::optional<std::size_t> LargestTextBytes(const CanonicalValue &value);

struct ProgramValuesInput {
  std::vector<KeyDeclaration> keys;
  std::vector<ParameterDeclaration> parameters;
  std::vector<ValueSourceExpression> value_expressions;
  /// The Program's declared scene resources (`scene[].scene_resource_id`).
  std::set<std::string, std::less<>> scene_resource_ids;
  /// The Applied capture's frame facts; nullopt: no captured-frame check.
  std::optional<FrameFacts> frame_facts;
  ValueCapacity capacity;
};

/// An expression that could not be evaluated
/// (orchestration_values.py `ExpressionEvaluationError`).
struct ExpressionFailure {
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

/// A captured frame a pose names that matches no frame, or more than one, of
/// the applied component model (program.py `ProgramFrameReferenceError`:
/// details {component_id, reason, reference_id, reference_type:
/// component_frame}).
struct FrameRefusal {
  std::string component_id;
  std::string frame_id;
  /// `reference_ambiguous` (more than one), else `frame_missing`.
  bool ambiguous{false};
};

/// A value the Program refuses (OD-516 (3.1)): the value at `path` is not
/// acceptable (`problem`). The boundary puts it on its own code's
/// `problem` member; C++ renders no text.
struct ValueProblem {
  std::string path;
  link::ProblemKind problem{link::ProblemKind::invalid_value};
  friend bool operator==(const ValueProblem &, const ValueProblem &) = default;
};

/// Where a checked value comes from (OD-650 (1)). An authored value (from
/// the Program document: an initial value, a literal or Program-parameter
/// input; or an operator's entry) names a declared scene resource. A value
/// the run produced (a node's result, a key's value passed on as an input)
/// may name an object created at runtime: it is checked as a well-formed
/// identifier, and the node that uses it checks it against the live Scene.
enum class ValueProvenance { kAuthored, kRuntime };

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
  /// (orchestration_values.py `validate_blackboard_value` with program.py
  /// `validate_key_value`, `validate_pose_frame`): the value's shape, then
  /// the Program's rules: a scene_resource names a declared scene resource
  /// (an authored value) or is a well-formed identifier (a runtime value,
  /// `provenance`);
  /// a pose's frame is a declared frame (scene resources declared, direct
  /// references well formed), one of the key's `allowed_frames`, and, with
  /// captured facts, matches exactly one frame of the applied component
  /// model; the same for the poses inside a cartesian path and a record's
  /// pose fields. Nullopt when valid, else the refusal naming the value's
  /// `path` and its `problem`.
  /// A captured-frame refusal also fills `frame` (when given)
  /// (`ProgramFrameReferenceError`).
  [[nodiscard]] std::optional<ValueProblem> Check(
      const KeyDeclaration &declaration, const CanonicalValue &value,
      std::string_view label, ValueProvenance provenance,
      std::optional<FrameRefusal> *frame = nullptr) const;

  /// The value against kProgramValueTextBytes and the run's `value_capacity`
  /// (every text, every list, the texts of a list together):
  /// `program_value_capacity_exceeded` with
  /// details {key, limit (`text_bytes` / `list_items`), capacity, size}.
  [[nodiscard]] std::optional<TypedError> CheckCapacity(
      const KeyDeclaration &declaration, const CanonicalValue &value) const;
  [[nodiscard]] const ValueCapacity &capacity() const noexcept { return capacity_; }

  /// Evaluates from one snapshot of keys (a key absent from `keys` is
  /// missing) and the run's Program parameters.
  [[nodiscard]] std::variant<CanonicalValue, ExpressionFailure> Evaluate(
      const expr::CheckedExpression &checked, const KeyValues &keys) const;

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
  std::set<std::string, std::less<>> scene_resource_ids_;
  std::optional<FrameFacts> frame_facts_;
  ValueCapacity capacity_;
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

/// A typed Program value (shared.fbs ProgramValue) as the store's value.
[[nodiscard]] CanonicalValue ProgramValueJson(const link::params::ProgramValue &value);
/// A stored pose as the Program value (`_pose3` with its frame).
[[nodiscard]] CanonicalValue StoredPoseJson(const link::params::StoredPose &pose);
/// A pose's `frame_ref` as the Program value has it.
[[nodiscard]] CanonicalValue PoseFrameRefJson(const link::params::PoseFrameRef &frame);

}  // namespace manyforge::program_engine
