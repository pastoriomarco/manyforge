#pragma once

// A Stop's outcome for one node, recorded by the run owner (model E12, §2.8;
// OD-395, OD-396; D17). Port of B's `manyforge_behavior/stop_outcome.py`
// (merge-s1-obs; B-CARRYOVER §1): the classification and its helpers carry
// over unchanged (plan §4), with the changes the model names:
//
// - The request phases are not entered / sent / answered (D9, E4): B's
//   `queued` and `withdrawn_by_program_stop` and their branches are gone
//   (B-CARRYOVER §1 row 3 and row 4: L214-222 deleted, L223-226 becomes
//   "sent and not answered: nothing to record").
// - The snapshot the classification reads is built from pushed facts only
//   (D17): the request's F4 `operation_assessment` (operation, full
//   `kernel_recovery_assessment.v2`, participants) and its `result`, mapped
//   as base's production port mapped an operation (b71aa446
//   production_ports.py `_observation`, 3180-3240). The owner sends no read.
//
// Pure, memory only, no I/O: used on the event loop.
//
// The outcome by node kind (B's module text, kept): motion and commanded
// grippers stop physically: an operation the Stop ended is recorded by its
// recovery class (`ordinary_operator_stop` holds for intervention under
// `operator_stop_policy`; a retired take-over newcomer with no effect or a
// settled effect while the node is held is held before admission, except
// once the run is ending: the owner then records nothing, OD-438; a Program
// Stop, a collision Stop or an unknown fault fails with its typed cause). A
// completed operation is not affected. I/O and valve writes are atomic
// (nothing to record). Reads, waits, the question, pure and timed nodes:
// nothing to record. An interrupt motion records only once its
// participants' stops ended (the owner keeps it undecided until then).

#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

/// B's `OPERATOR_STOP_POLICY`: the operator-Stop pause parameter.
inline constexpr std::string_view kOperatorStopPolicy = "operator_stop_policy";
/// The message base gave every interrupted native operation.
inline constexpr std::string_view kInterruptedMessage = "native operation was interrupted";
/// `PROGRAM_MOTION_STOP_RECOVERY_CLASS`.
inline constexpr std::string_view kOrdinaryOperatorStopClass = "ordinary_operator_stop";

enum class StopOutcomeKind : std::uint8_t {
  /// Nothing to record (no request, sent and not answered, atomic, waits,
  /// completed, or not decided yet: the operation still runs or stops).
  kNone,
  /// `ordinary_operator_stop`: the hold for intervention.
  kHoldIntervention,
  /// Held before admission (a retired operation with no_effect or
  /// effect_settled facts while the node is held; a Start the element held).
  kHoldAdmission,
  /// Program Stop, collision, unknown fault: the node fails with its cause.
  kFail,
};

[[nodiscard]] std::string_view StopOutcomeKindName(StopOutcomeKind kind) noexcept;

/// The node's request at the Stop (D9: B's five phases become three).
enum class RequestPhase : std::uint8_t {
  /// Not entered, or entered without a request (engine-local).
  kNone,
  /// Sent, not accepted yet: the element's table decides (E4).
  kSent,
  /// The element accepted it: an operation exists and its facts are pushed.
  kAnswered,
};

/// B's `OwnerTaskState`.
enum class OperationState : std::uint8_t { kActive, kInterrupted, kFailed, kSucceeded };

/// B's `OwnerTaskSnapshot` with the metadata the classification reads, built
/// from the request's pushed facts (OperationSnapshotFromFacts).
struct OperationSnapshot {
  /// The node's request (B: the owner task id).
  std::uint64_t task_id{};
  OperationState state{OperationState::kActive};
  std::optional<std::int64_t> stop_event_id;
  /// False once the Kernel retired the operation (B `resident`).
  std::optional<bool> resident;
  std::optional<CanonicalValue::Object> assessment;
  std::optional<std::string> authored_failure_policy;
  std::optional<std::string> authored_failure_policy_parameter;
  /// `operation_failure`: {operation_id?, reason_code, message,
  /// terminal_facts [{kind, effect}]}; nullopt before the terminal facts.
  std::optional<CanonicalValue::Object> operation_failure;
  std::string reason_code;
  std::string message;
  std::optional<CanonicalValue::Object> details;
  friend bool operator==(const OperationSnapshot &, const OperationSnapshot &) = default;
};

/// B's `NodeStopFacts` (memory only, from the owner's node table).
struct NodeStopFacts {
  std::string node_instance_id;
  RequestPhase request_phase{RequestPhase::kNone};
  std::optional<OperationSnapshot> snapshot;
  bool pneumatic{false};
};

/// The run's operator-Stop scope from F3 (`program_execution_scope.v4`).
struct StopScope {
  std::optional<std::uint64_t> hold_revision;
  std::set<std::string, std::less<>> held_nodes;
  std::set<std::string, std::less<>> stopping_nodes;
  std::set<std::string, std::less<>> faulted_nodes;
  std::set<std::string, std::less<>> ready_nodes;
  friend bool operator==(const StopScope &, const StopScope &) = default;
};

/// B's `StopOutcome`.
struct StopOutcome {
  StopOutcomeKind kind{StopOutcomeKind::kNone};
  std::optional<std::string> reason_code;
  std::optional<std::string> message;
  std::optional<CanonicalValue::Object> details;
  std::optional<std::string> policy_parameter;
  std::optional<std::uint64_t> owner_task_id;
  std::optional<CanonicalValue::Object> assessment;
  std::optional<std::uint64_t> hold_revision;
  /// kFail: the snapshot's `operation_failure` (nullopt when base recorded
  /// none).
  std::optional<CanonicalValue::Object> failure;
  /// The snapshot the outcome was classified on.
  std::optional<OperationSnapshot> snapshot;
};

/// OD-396: the interrupted execution's terminal cleanup still runs.
[[nodiscard]] bool AssessmentPending(const CanonicalValue::Object *assessment);
/// A Stop held the node before admission at `hold_revision`.
[[nodiscard]] StopOutcome HeldBeforeAdmission(
    std::optional<std::uint64_t> hold_revision,
    std::string message = std::string(kInterruptedMessage));
/// Base `_hold_stopped_unstarted`'s condition: interrupted, retired, with a
/// Stop event, every terminal fact `no_effect` or `effect_settled`.
[[nodiscard]] bool StoppedUnstarted(const OperationSnapshot &snapshot);
/// One node's Stop outcome (pure). kNone also while it is not decided yet.
/// A pending terminal cleanup decides as the settled one would, with that
/// assessment (OD-396).
[[nodiscard]] StopOutcome ClassifyStopOutcome(const NodeStopFacts &facts,
                                              const CanonicalValue::Object *assessment,
                                              const StopScope &scope);

/// The snapshot of a request from its latest F4 value (`{operation,
/// operation_id, recovery_assessment|null, recovery_participants}`, S1.6)
/// and, once it arrived, its `result` value. Mapped as base's production
/// port did (production_ports.py 3180-3240): an `ordinary_operator_stop`
/// assessment holds (`pause_for_operator`, `operator_stop_policy`); a
/// Program or collision Stop takes the terminal error as its cause.
// Member names as the host sends them (execution_host_responses.cpp
// `EncodeOperationState`, `StateName`; execution_host_surface_engine.cpp,
// the motion result): `operation.state`, `operation.stop_event_id`,
// `operation.participants[].{state, resources, terminal_error,
// terminal_fact}`, and the top-level `resident` of the motion result and of
// the operation's last F4 (false once the Kernel retired it).
[[nodiscard]] std::optional<OperationSnapshot> OperationSnapshotFromFacts(
    std::uint64_t request_id, const CanonicalValue::Object *assessment_fact,
    const CanonicalValue::Object *result_value);

/// F3's value (`{scope, program_run_hold, last_stop_event_id,
/// stop_progress_sequence}`), with node indices mapped to node instance ids
/// in capture order. Nullopt for a value without its scope.
[[nodiscard]] std::optional<StopScope> StopScopeFromFact(
    const CanonicalValue::Object &run_scope_value, const std::vector<std::string> &node_ids);

}  // namespace manyforge::program_engine
