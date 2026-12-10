#include "manyforge_program_engine/stop_outcome.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <utility>

namespace manyforge::program_engine {
namespace {

/// `_valid_stop_event`.
[[nodiscard]] bool ValidStopEvent(const OperationSnapshot &snapshot) {
  return snapshot.stop_event_id.has_value() && *snapshot.stop_event_id >= 1;
}

[[nodiscard]] std::optional<std::int64_t> StopEventOf(const link::OperationState &operation) {
  const auto id = operation.stop_event_id();
  return id.has_value() ? std::optional<std::int64_t>(static_cast<std::int64_t>(*id)) : std::nullopt;
}

// Base production_ports.py `_ACTIVE_STATES` and orchestration_ports.py
// `INTERRUPTED_EXECUTION_STATES` / `FAILED_EXECUTION_STATES`, over the host's
// operation state names (execution_host_responses.cpp `StateName`).
[[nodiscard]] std::optional<OperationState> StateOf(const link::OperationStateName state) {
  using S = link::OperationStateName;
  switch (state) {
    case S::queued:
    case S::resolving:
    case S::planning:
    case S::validating:
    case S::prepared:
    case S::dispatching:
    case S::executing:
    case S::stopping:
      return OperationState::kActive;
    case S::completed:
      return OperationState::kSucceeded;
    case S::stopped:
    case S::interrupted:
    case S::cancelled_pre_dispatch:
      return OperationState::kInterrupted;
    case S::failed:
    case S::intervention_required:
      return OperationState::kFailed;
    case S::unknown:
      break;
  }
  return std::nullopt;
}

/// `operation_<state>` for the states a snapshot takes a reason from.
[[nodiscard]] std::string_view StateReason(const link::OperationStateName state) {
  using S = link::OperationStateName;
  switch (state) {
    case S::stopped:
      return "operation_stopped";
    case S::interrupted:
      return "operation_interrupted";
    case S::cancelled_pre_dispatch:
      return "operation_cancelled_pre_dispatch";
    case S::failed:
      return "operation_failed";
    case S::intervention_required:
      return "operation_intervention_required";
    default:
      break;
  }
  return "operation_unknown";
}

[[nodiscard]] std::string_view View(const flatbuffers::String *text) {
  return text != nullptr ? std::string_view(text->c_str(), text->size()) : std::string_view();
}

/// The operation a snapshot reads: the result's, else the F4 row's.
[[nodiscard]] const link::OperationState *OperationOf(const RequestFacts &facts) {
  const link::OperationState *operation = facts.result != nullptr ? facts.result->operation() : nullptr;
  if (operation == nullptr && facts.assessment != nullptr)
    operation = facts.assessment->operation();
  return operation;
}

/// production_ports.py `_terminal_error`: the first participant's typed
/// terminal error.
[[nodiscard]] const link::ExecutionError *TerminalError(const link::OperationState &operation) {
  if (operation.participants() == nullptr)
    return nullptr;
  for (const auto *participant : *operation.participants()) {
    const auto *error = participant->terminal_error();
    if (error != nullptr && error->code()->size() > 0U)
      return error;
  }
  return nullptr;
}

}  // namespace

std::string_view StopOutcomeKindName(const StopOutcomeKind kind) noexcept {
  switch (kind) {
    case StopOutcomeKind::kNone:
      return "none";
    case StopOutcomeKind::kHoldIntervention:
      return "hold_intervention";
    case StopOutcomeKind::kHoldAdmission:
      return "hold_admission";
    case StopOutcomeKind::kFail:
      return "fail";
  }
  return "none";
}

bool AssessmentPending(const link::RecoveryAssessment *assessment) noexcept {
  return assessment != nullptr && assessment->status() == link::RecoveryAssessmentStatus::waiting &&
         View(assessment->reason_code()) == "terminal_cleanup_pending";
}

std::optional<std::optional<bool>> ResidentOf(const std::uint64_t request_id, const RequestFacts &facts) {
  static_cast<void>(request_id);  // the snapshot's task id; residency does not read it
  const link::OperationState *observed = facts.assessment != nullptr ? facts.assessment->operation() : nullptr;
  const link::OperationState *operation = OperationOf(facts);
  if (operation == nullptr || !StateOf(operation->state()).has_value())
    return std::nullopt;  // no snapshot
  const bool same_operation = observed != nullptr && operation->operation_id() == observed->operation_id();
  // A last F4 can prove retirement after the terminal Result. Only the
  // same operation can supply that proof.
  std::optional<bool> resident;
  if (facts.result != nullptr)
    if (const auto said = facts.result->resident(); said.has_value())
      resident = *said;
  if (same_operation && resident != std::optional<bool>(false))
    resident = facts.retired ? false : facts.assessment->resident();
  return resident;
}

std::optional<OperationState> OperationStateOf(const RequestFacts &facts) {
  const link::OperationState *operation = OperationOf(facts);
  return operation != nullptr ? StateOf(operation->state()) : std::nullopt;
}

StopOutcome HeldBeforeAdmission(const std::optional<std::uint64_t> hold_revision, const std::string_view message) {
  StopOutcome outcome;
  outcome.kind = StopOutcomeKind::kHoldAdmission;
  outcome.message = std::string(message);
  outcome.hold_revision = hold_revision;
  return outcome;
}

bool OperationFailureComplete(const OperationSnapshot &snapshot) noexcept {
  const link::OperationState *operation = snapshot.operation;
  if (operation == nullptr || operation->operation_revision() < 1U || operation->participants() == nullptr)
    return false;
  for (const auto *participant : *operation->participants())
    if (participant->resources() != nullptr)
      for (const auto *resource : *participant->resources())
        if (resource->size() > 0U)
          return true;
  return false;
}

bool StoppedUnstarted(const OperationSnapshot &snapshot) {
  if (snapshot.resident != std::optional<bool>(false) || !ValidStopEvent(snapshot) ||
      !OperationFailureComplete(snapshot))
    return false;
  bool any = false;
  bool settled = true;
  ForEachTerminalFact(*snapshot.operation, [&](const TerminalFact &fact) {
    any = true;
    settled = settled && (fact.effect == link::ParticipantEffectKnowledge::no_effect ||
                          fact.effect == link::ParticipantEffectKnowledge::effect_settled);
  });
  return any && settled;
}

std::string DescribedMessage(const OperationSnapshot &snapshot) {
  if (!snapshot.described)
    return std::string(snapshot.message);
  // Presentation (types.hpp DescribeOwnerFailure): the cause's details as
  // today's JSON, read once when the outcome is recorded.
  namespace sj = link::schema_json;
  CanonicalValue::Object details;
  if (snapshot.cause != nullptr) {
    const CanonicalValue json = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(snapshot.cause),
                                                     sj::TableIndex("ExecutionError"));
    if (const CanonicalValue *member = json.is_object() ? json.find_object_member("details") : nullptr;
        member != nullptr && member->is_object())
      details = member->as_object();
  } else if (snapshot.result_cause != nullptr) {
    const CanonicalValue json = sj::ToCanonicalValue(
        reinterpret_cast<const flatbuffers::Table *>(snapshot.result_cause), sj::TableIndex("ExecutionError"));
    if (const CanonicalValue *member = json.is_object() ? json.find_object_member("details") : nullptr;
        member != nullptr && member->is_object())
      details = member->as_object();
  }
  return DescribeOwnerFailure(std::string(snapshot.message), details);
}

StopOutcome ClassifyStopOutcome(const NodeStopFacts &facts, const StopScope &scope) {
  // D9: B's withdrawn-start branch (L214-222) is deleted. A request that is
  // not answered (none, sent) has nothing to record: the element's table
  // decides it (E4), and its result follows.
  if (facts.request_phase != RequestPhase::kAnswered || !facts.snapshot.has_value())
    return StopOutcome{};
  const OperationSnapshot &snapshot = *facts.snapshot;
  if (snapshot.state != OperationState::kInterrupted && snapshot.state != OperationState::kFailed)
    return StopOutcome{};  // Running/stopping, or completed: the node's own path.
  const link::RecoveryAssessment *assessment = snapshot.assessment;
  const bool operator_stop_class =
      assessment != nullptr && assessment->recovery_class() == link::RecoveryClass::ordinary_operator_stop;
  const auto base = [&](const StopOutcomeKind kind) {
    StopOutcome outcome;
    outcome.kind = kind;
    outcome.owner_task_id = snapshot.task_id;
    outcome.has_assessment = assessment != nullptr;
    outcome.stop_event_id = snapshot.stop_event_id;
    return outcome;
  };
  const auto hold = [&] {
    StopOutcome outcome = base(StopOutcomeKind::kHoldIntervention);
    outcome.reason_code = snapshot.reason_code.empty() ? std::string("operator_intervention_required")
                                                       : std::string(snapshot.reason_code);
    outcome.message = DescribedMessage(snapshot);
    outcome.policy_parameter = std::string(kOperatorStopPolicy);
    return outcome;
  };
  if (!(snapshot.state == OperationState::kInterrupted && operator_stop_class) && snapshot.pause_for_operator_stop)
    return hold();  // Base `_settle`'s authored pause for the operator's Stop.
  if (snapshot.state != OperationState::kInterrupted)
    return StopOutcome{};  // Failed: the node's own path.
  if (operator_stop_class) {
    if (!ValidStopEvent(snapshot)) {
      StopOutcome outcome = base(StopOutcomeKind::kFail);
      outcome.reason_code = "owner_stop_identity_missing";
      outcome.message = "ordinary operator Stop omitted its Stop event";
      return outcome;
    }
    return hold();
  }
  if (StoppedUnstarted(snapshot) && scope.held_nodes.contains(facts.node_instance_id)) {
    StopOutcome outcome = HeldBeforeAdmission(scope.hold_revision, snapshot.message);
    outcome.stop_event_id = snapshot.stop_event_id;
    return outcome;
  }
  StopOutcome outcome = base(StopOutcomeKind::kFail);
  outcome.reason_code = std::string(snapshot.reason_code);
  outcome.message = DescribedMessage(snapshot);
  return outcome;
}

std::optional<OperationSnapshot> OperationSnapshotFromFacts(const std::uint64_t request_id,
                                                            const RequestFacts &facts) {
  const link::OperationState *observed = facts.assessment != nullptr ? facts.assessment->operation() : nullptr;
  const link::OperationState *operation = OperationOf(facts);
  if (operation == nullptr)
    return std::nullopt;
  OperationSnapshot snapshot;
  snapshot.task_id = request_id;
  snapshot.operation = operation;
  snapshot.stop_event_id = StopEventOf(*operation);
  const bool same_operation = observed != nullptr && operation->operation_id() == observed->operation_id();
  // ResidentOf owns the residency (the same carriers, without the snapshot).
  if (const auto resident = ResidentOf(request_id, facts))
    snapshot.resident = *resident;
  const auto mapped = StateOf(operation->state());
  if (!mapped.has_value())
    return std::nullopt;
  snapshot.state = *mapped;
  if (snapshot.state == OperationState::kActive || snapshot.state == OperationState::kSucceeded)
    return snapshot;
  const link::RecoveryAssessment *assessment = facts.recovery_assessment();
  if (assessment != nullptr && snapshot.state == OperationState::kInterrupted) {
    const link::ExecutionState execution = assessment->execution_state();
    if (!same_operation || operation->operation_revision() != observed->operation_revision() ||
        StateOf(observed->state()) != OperationState::kInterrupted || !snapshot.stop_event_id.has_value() ||
        snapshot.stop_event_id != StopEventOf(*observed) ||
        *snapshot.stop_event_id != static_cast<std::int64_t>(assessment->stop_event_id()) ||
        (execution != link::ExecutionState::Stopped && execution != link::ExecutionState::Interrupted))
      assessment = nullptr;
  }
  snapshot.reason_code = StateReason(operation->state());
  snapshot.message = kInterruptedMessage;
  snapshot.assessment = assessment;
  const link::RecoveryClass recovery_class =
      assessment != nullptr ? assessment->recovery_class() : link::RecoveryClass::unknown;
  // Only an operator's (or other non-Program) Stop holds.
  snapshot.pause_for_operator_stop =
      assessment != nullptr && recovery_class == link::RecoveryClass::ordinary_operator_stop;
  const bool failed = snapshot.state == OperationState::kFailed;
  if (failed || (assessment != nullptr && (recovery_class == link::RecoveryClass::ordinary_program_stop ||
                                           recovery_class == link::RecoveryClass::runtime_collision))) {
    // Ordinary failure and Program/collision Stop carry the exact cause of
    // their own operation. The result can supply the error when F4 has none.
    const link::ExecutionError *terminal = TerminalError(*operation);
    const link::ExecutionError *carried = nullptr;
    if (terminal == nullptr && facts.result != nullptr)
      if (const auto *error = facts.result->terminal_error(); error != nullptr && error->code()->size() > 0U)
        carried = error;
    const std::string_view code =
        terminal != nullptr ? View(terminal->code()) : carried != nullptr ? View(carried->code()) : std::string_view();
    if ((terminal != nullptr || carried != nullptr) && (failed || code != "operation_failed")) {
      snapshot.reason_code = code;
      snapshot.message = terminal != nullptr ? View(terminal->message()) : View(carried->message());
      snapshot.cause = terminal;
      snapshot.result_cause = carried;
      // 0.4.1 described a failed cause that carried details (an error
      // without its `details` member was not).
      snapshot.described = failed && (terminal != nullptr || carried->details() != nullptr);
    } else if (failed) {
      snapshot.reason_code = "operation_failed";
      snapshot.message = "native operation did not succeed";
    }
  }
  return snapshot;
}

StopScope StopScopeFromFact(const link::RunScopeValue &run_scope_value, const std::vector<std::string> &node_ids) {
  const link::ProgramExecutionScope &scope = *run_scope_value.scope();
  StopScope result;
  result.hold_revision = scope.hold_revision();
  const auto nodes = [&](const flatbuffers::Vector<std::uint64_t> *indices, std::set<std::string, std::less<>> &into) {
    if (indices == nullptr)
      return;
    for (const std::uint64_t at : *indices)
      if (at < node_ids.size())
        into.insert(node_ids[static_cast<std::size_t>(at)]);
  };
  nodes(scope.held_node_indices(), result.held_nodes);
  nodes(scope.stopping_node_indices(), result.stopping_nodes);
  nodes(scope.faulted_node_indices(), result.faulted_nodes);
  nodes(scope.ready_node_indices(), result.ready_nodes);
  // program_runtime.py 1376-1410: the held set is every phase's nodes:
  // ready (never started), held, stopping and faulted.
  for (const auto *phase : {&result.ready_nodes, &result.stopping_nodes, &result.faulted_nodes})
    result.held_nodes.insert(phase->begin(), phase->end());
  return result;
}

}  // namespace manyforge::program_engine
