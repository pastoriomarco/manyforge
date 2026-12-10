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

#include <manyforge_link_schema/l1_values_generated.h>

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

/// The pushed facts of one request a Stop outcome is classified from (D17),
/// typed views into the reader's own kept copies (the run owner's F4 copy
/// and result copy, a leaf's latches; DESIGN-042-typed-judge.md §1): valid
/// while those copies are unchanged. Nothing here owns or allocates.
struct RequestFacts {
  /// The request's latest F4 `operation_assessment` row.
  const link::OperationAssessmentValue *assessment{nullptr};
  /// Its `result` (robot or gripper `submit`), once it arrived.
  const link::SubmitResult *result{nullptr};
  /// An accepted owner close or replan retired the row's operation
  /// (program_run_owner.py `_recover_stopped_item`): the row's `resident`
  /// reads false until the next row.
  bool retired{false};
  /// An accepted owner recovery's resulting assessment
  /// (program_run_owner.py `refresh_owner_assessment`): it replaces the
  /// row's `recovery_assessment` until the next row.
  const link::RecoveryAssessment *recovery{nullptr};

  /// The recovery assessment in effect: the owner's resulting one, else the
  /// row's (null when neither).
  [[nodiscard]] const link::RecoveryAssessment *recovery_assessment() const noexcept {
    return recovery != nullptr ? recovery : assessment != nullptr ? assessment->recovery_assessment() : nullptr;
  }
};

/// B's `OwnerTaskSnapshot` with the metadata the classification reads, built
/// from the request's pushed facts (OperationSnapshotFromFacts). Views into
/// the RequestFacts it was made from (C2: making it allocates nothing).
struct OperationSnapshot {
  /// The node's request (B: the owner task id).
  std::uint64_t task_id{};
  OperationState state{OperationState::kActive};
  std::optional<std::int64_t> stop_event_id;
  /// False once the Kernel retired the operation (B `resident`).
  std::optional<bool> resident;
  /// The recovery assessment the snapshot is judged with (null: none).
  const link::RecoveryAssessment *assessment{nullptr};
  /// B's authored failure policy `pause_for_operator` with the parameter
  /// `operator_stop_policy` (an `ordinary_operator_stop` assessment).
  bool pause_for_operator_stop{false};
  /// The operation (the result's, else the row's); its participants carry
  /// the terminal facts of `operation_failure` (OperationFailureOf).
  const link::OperationState *operation{nullptr};
  /// `reason_code`: `operation_<state>`, or the cause's typed code.
  std::string_view reason_code;
  /// The cause's message as the producer gave it (DescribedMessage adds
  /// the structured cause, presentation).
  std::string_view message;
  /// The typed cause (the first participant's terminal error, else the
  /// result's); null when the reason is the state's own.
  const link::ExecutionError *cause{nullptr};
  /// The result's own terminal error (SubmitResult's ExecutionError, OD-502
  /// (67)) when it is the cause.
  const link::ExecutionError *result_cause{nullptr};
  /// The cause's message is described (DescribedMessage) for a failed
  /// operation (production_ports.py `_owner_failure_message`).
  bool described{false};
  friend bool operator==(const OperationSnapshot &, const OperationSnapshot &) = default;
};

/// B's `NodeStopFacts` (memory only, from the owner's node table).
struct NodeStopFacts {
  std::string_view node_instance_id;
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

/// B's `StopOutcome`, as recorded (it owns its texts). The deciding row's
/// assessment, the outcome's payload (OD-491 157 option iii), is the
/// recorder's own copy of that row (RunOwner: the hold's assessment copy):
/// ClassifyStopOutcome reports only whether the outcome carries it.
struct StopOutcome {
  StopOutcomeKind kind{StopOutcomeKind::kNone};
  std::optional<std::string> reason_code;
  std::optional<std::string> message;
  std::optional<std::string> policy_parameter;
  std::optional<std::uint64_t> owner_task_id;
  /// The outcome carries the deciding row's assessment (its payload).
  bool has_assessment{false};
  std::optional<std::uint64_t> hold_revision;
  /// The Stop event of the snapshot it was classified on.
  std::optional<std::int64_t> stop_event_id;
};

/// OD-396: the interrupted execution's terminal cleanup still runs.
/// Allocates nothing (judged per F4 row).
[[nodiscard]] bool AssessmentPending(const link::RecoveryAssessment *assessment) noexcept;
/// The `resident` of the snapshot OperationSnapshotFromFacts makes from the
/// same facts, without making it: nullopt when there is no snapshot (no
/// operation, or a state it does not map); else the snapshot's `resident`
/// (nullopt: not said).
[[nodiscard]] std::optional<std::optional<bool>> ResidentOf(std::uint64_t request_id, const RequestFacts &facts);
/// The `state` of the snapshot OperationSnapshotFromFacts makes from the
/// same facts: nullopt when there is no snapshot (no operation, or a state
/// it does not map).
[[nodiscard]] std::optional<OperationState> OperationStateOf(const RequestFacts &facts);
/// A Stop held the node before admission at `hold_revision`.
[[nodiscard]] StopOutcome HeldBeforeAdmission(std::optional<std::uint64_t> hold_revision,
                                              std::string_view message = kInterruptedMessage);
/// Base `_hold_stopped_unstarted`'s condition: interrupted, retired, with a
/// Stop event, every terminal fact `no_effect` or `effect_settled`.
[[nodiscard]] bool StoppedUnstarted(const OperationSnapshot &snapshot);
/// One node's Stop outcome (pure). kNone also while it is not decided yet.
/// A pending terminal cleanup decides as the settled one would, with that
/// assessment (OD-396). Allocates only the outcome's texts (a Stop that is
/// recorded).
[[nodiscard]] StopOutcome ClassifyStopOutcome(const NodeStopFacts &facts, const StopScope &scope);

/// The snapshot of a request from its latest F4 row and, once it arrived,
/// its `result`. Mapped as base's production port did (production_ports.py
/// 3180-3240): an `ordinary_operator_stop` assessment holds
/// (`pause_for_operator`, `operator_stop_policy`); a Program or collision
/// Stop takes the terminal error as its cause.
[[nodiscard]] std::optional<OperationSnapshot> OperationSnapshotFromFacts(std::uint64_t request_id,
                                                                          const RequestFacts &facts);

/// The snapshot's message as recorded: a failed operation's cause with its
/// structured cause and failed reference named once
/// (orchestration_ports.py `describe_owner_failure`, read from the typed
/// details); the message as it is otherwise. Allocates (a recorded failure).
[[nodiscard]] std::string DescribedMessage(const OperationSnapshot &snapshot);

/// One terminal fact of a participant that did not complete
/// (production_ports.py `_operation_failure_fact`).
struct TerminalFact {
  link::ParticipantExecutionFactKind kind{};
  link::ParticipantEffectKnowledge effect{};
  friend bool operator==(const TerminalFact &, const TerminalFact &) = default;
};
/// Whether the snapshot's operation has its `operation_failure`
/// (production_ports.py `_operation_failure_fact`): a revision >= 1, its
/// participants, and at least one resource. Allocates nothing.
[[nodiscard]] bool OperationFailureComplete(const OperationSnapshot &snapshot) noexcept;
/// Calls `fact(TerminalFact)` for each participant that did not complete and
/// has its terminal fact, in participant order (allocates nothing).
template <class Fact>
void ForEachTerminalFact(const link::OperationState &operation, Fact &&fact) {
  if (operation.participants() == nullptr)
    return;
  for (const auto *participant : *operation.participants()) {
    const auto *terminal = participant->terminal_fact();
    if (terminal != nullptr && participant->state() != link::OperationStateName::completed)
      fact(TerminalFact{terminal->kind(), terminal->effect()});
  }
}

/// F3's value (`{scope, program_run_hold, last_stop_event_id,
/// stop_progress_sequence}`), with node indices mapped to node instance ids
/// in capture order.
[[nodiscard]] StopScope StopScopeFromFact(const link::RunScopeValue &run_scope_value,
                                          const std::vector<std::string> &node_ids);

}  // namespace manyforge::program_engine
