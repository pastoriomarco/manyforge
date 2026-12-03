#include "manyforge_program_engine/stop_outcome.hpp"

#include "node_action_base.hpp"

#include <cmath>
#include <utility>

namespace manyforge::program_engine {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] const CanonicalValue *Member(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}

[[nodiscard]] std::string Text(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

[[nodiscard]] std::optional<std::int64_t> Integer(const CanonicalValue *value) {
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  const double number = value->as_number();
  if (!std::isfinite(number) || std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::int64_t>(number);
}

[[nodiscard]] const Object *ObjectMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}

/// `_valid_stop_event`.
[[nodiscard]] bool ValidStopEvent(const OperationSnapshot &snapshot) {
  return snapshot.stop_event_id.has_value() && *snapshot.stop_event_id >= 1;
}

// Base production_ports.py `_ACTIVE_STATES` and orchestration_ports.py
// `INTERRUPTED_EXECUTION_STATES` / `FAILED_EXECUTION_STATES`, over the host's
// operation state names (execution_host_responses.cpp `StateName`).
[[nodiscard]] std::optional<OperationState> StateOf(const std::string &state) {
  if (state == "queued" || state == "resolving" || state == "planning" || state == "validating" ||
      state == "prepared" || state == "dispatching" || state == "executing" || state == "stopping")
    return OperationState::kActive;
  if (state == "completed")
    return OperationState::kSucceeded;
  if (state == "stopped" || state == "interrupted" || state == "cancelled_pre_dispatch")
    return OperationState::kInterrupted;
  if (state == "failed" || state == "intervention_required")
    return OperationState::kFailed;
  return std::nullopt;
}

/// production_ports.py `_terminal_error`: the first participant's typed
/// terminal error.
[[nodiscard]] const Object *TerminalError(const Object &operation) {
  const CanonicalValue *participants = Member(operation, "participants");
  if (participants == nullptr || !participants->is_array())
    return nullptr;
  for (const auto &participant : participants->as_array()) {
    if (!participant.is_object())
      continue;
    const Object *error = ObjectMember(participant.as_object(), "terminal_error");
    if (error != nullptr && !Text(*error, "code").empty())
      return error;
  }
  return nullptr;
}

/// production_ports.py `_operation_failure_fact`: the terminal facts of the
/// participants that did not complete; nullopt when the facts are incomplete
/// (no revision, no participants, no resources).
[[nodiscard]] std::optional<Object> FailureFact(const Object &operation, const std::string &reason,
                                                const std::string &message) {
  const auto revision = Integer(Member(operation, "operation_revision"));
  const CanonicalValue *participants = Member(operation, "participants");
  if (!revision.has_value() || *revision < 1 || participants == nullptr || !participants->is_array())
    return std::nullopt;
  std::set<std::string> resources;
  CanonicalValue::Array facts;
  for (const auto &participant : participants->as_array()) {
    if (!participant.is_object())
      return std::nullopt;
    const Object &row = participant.as_object();
    if (const CanonicalValue *list = Member(row, "resources"); list != nullptr && list->is_array())
      for (const auto &resource : list->as_array())
        if (resource.is_string() && !resource.as_string().empty())
          resources.insert(resource.as_string());
    const Object *fact = ObjectMember(row, "terminal_fact");
    if (fact != nullptr && Text(row, "state") != "completed" && !Text(*fact, "kind").empty() &&
        !Text(*fact, "effect").empty())
      facts.emplace_back(Object{{"kind", CanonicalValue(Text(*fact, "kind"))},
                                {"effect", CanonicalValue(Text(*fact, "effect"))}});
  }
  if (resources.empty())
    return std::nullopt;
  CanonicalValue::Array ids;
  for (const auto &resource : resources)
    ids.emplace_back(resource);
  const CanonicalValue *operation_id = Member(operation, "operation_id");
  return Object{{"operation", CanonicalValue(Object{{"operation_id", operation_id != nullptr ? *operation_id : CanonicalValue()},
                                                    {"operation_revision", *Member(operation, "operation_revision")}})},
                {"resource_ids", CanonicalValue(std::move(ids))},
                {"failure", CanonicalValue(Object{{"code", CanonicalValue(reason)},
                                                  {"message", CanonicalValue(message.substr(0, 4096))}})},
                {"terminal_facts", CanonicalValue(std::move(facts))}};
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

bool AssessmentPending(const CanonicalValue::Object *assessment) {
  return assessment != nullptr && Text(*assessment, "status") == "waiting" &&
         Text(*assessment, "reason_code") == "terminal_cleanup_pending";
}

StopOutcome HeldBeforeAdmission(const std::optional<std::uint64_t> hold_revision,
                                std::string message) {
  StopOutcome outcome;
  outcome.kind = StopOutcomeKind::kHoldAdmission;
  outcome.message = std::move(message);
  outcome.hold_revision = hold_revision;
  return outcome;
}

bool StoppedUnstarted(const OperationSnapshot &snapshot) {
  if (snapshot.resident != std::optional<bool>(false) || !ValidStopEvent(snapshot) ||
      !snapshot.operation_failure.has_value())
    return false;
  const CanonicalValue *facts = Member(*snapshot.operation_failure, "terminal_facts");
  if (facts == nullptr || !facts->is_array() || facts->as_array().empty())
    return false;
  for (const auto &item : facts->as_array()) {
    if (!item.is_object())
      return false;
    const std::string effect = Text(item.as_object(), "effect");
    if (effect != "no_effect" && effect != "effect_settled")
      return false;
  }
  return true;
}

StopOutcome ClassifyStopOutcome(const NodeStopFacts &facts,
                                const CanonicalValue::Object *assessment,
                                const StopScope &scope) {
  // D9: B's withdrawn-start branch (L214-222) is deleted. A request that is
  // not answered (none, sent) has nothing to record: the element's table
  // decides it (E4), and its result follows.
  if (facts.request_phase != RequestPhase::kAnswered || !facts.snapshot.has_value())
    return StopOutcome{};
  const OperationSnapshot &snapshot = *facts.snapshot;
  if (snapshot.state != OperationState::kInterrupted && snapshot.state != OperationState::kFailed)
    return StopOutcome{};  // Running/stopping, or completed: the node's own path.
  if (assessment == nullptr && snapshot.assessment.has_value())
    assessment = &*snapshot.assessment;
  const bool operator_stop_class =
      assessment != nullptr && Text(*assessment, "recovery_class") == kOrdinaryOperatorStopClass;
  const auto hold = [&] {
    StopOutcome outcome;
    outcome.kind = StopOutcomeKind::kHoldIntervention;
    outcome.reason_code =
        snapshot.reason_code.empty() ? std::string("operator_intervention_required") : snapshot.reason_code;
    outcome.message = snapshot.message;
    outcome.policy_parameter = std::string(kOperatorStopPolicy);
    outcome.owner_task_id = snapshot.task_id;
    if (assessment != nullptr)
      outcome.assessment = *assessment;
    outcome.snapshot = snapshot;
    return outcome;
  };
  if (!(snapshot.state == OperationState::kInterrupted && operator_stop_class) &&
      snapshot.authored_failure_policy == std::optional<std::string>("pause_for_operator") &&
      snapshot.authored_failure_policy_parameter == std::optional<std::string>(kOperatorStopPolicy))
    return hold();  // Base `_settle`'s authored pause for the operator's Stop.
  if (snapshot.state != OperationState::kInterrupted)
    return StopOutcome{};  // Failed: the node's own path.
  if (operator_stop_class) {
    if (!ValidStopEvent(snapshot)) {
      StopOutcome outcome;
      outcome.kind = StopOutcomeKind::kFail;
      outcome.reason_code = "owner_stop_identity_missing";
      outcome.message = "ordinary operator Stop omitted its Stop event";
      outcome.owner_task_id = snapshot.task_id;
      if (assessment != nullptr)
        outcome.assessment = *assessment;
      outcome.snapshot = snapshot;
      return outcome;
    }
    return hold();
  }
  if (StoppedUnstarted(snapshot) && scope.held_nodes.contains(facts.node_instance_id))
    return HeldBeforeAdmission(scope.hold_revision, snapshot.message);
  StopOutcome outcome;
  outcome.kind = StopOutcomeKind::kFail;
  outcome.reason_code = snapshot.reason_code;
  outcome.message = snapshot.message;
  outcome.details = snapshot.details;
  outcome.owner_task_id = snapshot.task_id;
  if (assessment != nullptr)
    outcome.assessment = *assessment;
  outcome.failure = snapshot.operation_failure;
  outcome.snapshot = snapshot;
  return outcome;
}

std::optional<OperationSnapshot> OperationSnapshotFromFacts(
    const std::uint64_t request_id, const CanonicalValue::Object *assessment_fact,
    const CanonicalValue::Object *result_value) {
  const Object *observed = assessment_fact != nullptr ? ObjectMember(*assessment_fact, "operation") : nullptr;
  const Object *operation = result_value != nullptr ? ObjectMember(*result_value, "operation") : nullptr;
  if (operation == nullptr)
    operation = observed;
  if (operation == nullptr)
    return std::nullopt;
  OperationSnapshot snapshot;
  snapshot.task_id = request_id;
  const std::string state = Text(*operation, "state");
  snapshot.stop_event_id = Integer(Member(*operation, "stop_event_id"));
  const auto id = Integer(Member(*operation, "operation_id"));
  const bool same_operation =
      observed != nullptr && id.has_value() && id == Integer(Member(*observed, "operation_id"));
  // A last F4 can prove retirement after the terminal Result. Only the
  // same operation can supply that proof.
  for (const Object *carrier : {result_value, same_operation ? assessment_fact : nullptr}) {
    const CanonicalValue *resident = carrier != nullptr ? Member(*carrier, "resident") : nullptr;
    if (resident != nullptr && resident->is_bool() && snapshot.resident != std::optional<bool>(false))
      snapshot.resident = resident->as_bool();
  }
  const auto mapped = StateOf(state);
  if (!mapped.has_value())
    return std::nullopt;
  snapshot.state = *mapped;
  if (snapshot.state == OperationState::kActive || snapshot.state == OperationState::kSucceeded)
    return snapshot;
  const Object *assessment =
      assessment_fact != nullptr ? ObjectMember(*assessment_fact, "recovery_assessment") : nullptr;
  if (assessment != nullptr && snapshot.state == OperationState::kInterrupted) {
    const std::string execution = Text(*assessment, "execution_state");
    const auto revision = Integer(Member(*operation, "operation_revision"));
    if (!same_operation || !revision.has_value() || revision != Integer(Member(*observed, "operation_revision")) ||
        StateOf(Text(*observed, "state")) != OperationState::kInterrupted || !snapshot.stop_event_id.has_value() ||
        snapshot.stop_event_id != Integer(Member(*observed, "stop_event_id")) ||
        snapshot.stop_event_id != Integer(Member(*assessment, "stop_event_id")) ||
        (execution != "Stopped" && execution != "Interrupted"))
      assessment = nullptr;
  }
  snapshot.reason_code = "operation_" + state;
  snapshot.message = std::string(kInterruptedMessage);
  const std::string recovery_class = assessment != nullptr ? Text(*assessment, "recovery_class") : std::string();
  if (assessment != nullptr)
    snapshot.assessment = *assessment;
  if (recovery_class == kOrdinaryOperatorStopClass) {
    // Only an operator's (or other non-Program) Stop holds.
    snapshot.authored_failure_policy = "pause_for_operator";
    snapshot.authored_failure_policy_parameter = std::string(kOperatorStopPolicy);
  }
  const bool failed = snapshot.state == OperationState::kFailed;
  if (failed || recovery_class == "ordinary_program_stop" || recovery_class == "runtime_collision") {
    // Ordinary failure and Program/collision Stop carry the exact cause of
    // their own operation. The result can supply the error when F4 has none.
    const Object *terminal = TerminalError(*operation);
    if (terminal == nullptr && result_value != nullptr)
      if (const Object *carried = ObjectMember(*result_value, "terminal_error");
          carried != nullptr && !Text(*carried, "code").empty())
        terminal = carried;
    if (terminal != nullptr && (failed || Text(*terminal, "code") != "operation_failed")) {
      snapshot.reason_code = Text(*terminal, "code");
      snapshot.message = Text(*terminal, "message");
      if (const Object *details = ObjectMember(*terminal, "details")) {
        snapshot.details = *details;
        if (failed)
          snapshot.message = DescribeOwnerFailure(snapshot.message, *details);
      }
    } else if (failed) {
      snapshot.reason_code = "operation_failed";
      snapshot.message = "native operation did not succeed";
    }
  }
  snapshot.operation_failure = FailureFact(*operation, snapshot.reason_code, snapshot.message);
  return snapshot;
}

std::optional<StopScope> StopScopeFromFact(const CanonicalValue::Object &run_scope_value,
                                           const std::vector<std::string> &node_ids) {
  const Object *scope = ObjectMember(run_scope_value, "scope");
  if (scope == nullptr)
    return std::nullopt;
  StopScope result;
  if (const auto revision = Integer(Member(*scope, "hold_revision")); revision.has_value() && *revision >= 0)
    result.hold_revision = static_cast<std::uint64_t>(*revision);
  const auto nodes = [&](const std::string_view member, std::set<std::string, std::less<>> &into) {
    const CanonicalValue *indices = Member(*scope, member);
    if (indices == nullptr || !indices->is_array())
      return;
    for (const auto &index : indices->as_array()) {
      const auto at = Integer(&index);
      if (at.has_value() && *at >= 0 && static_cast<std::size_t>(*at) < node_ids.size())
        into.insert(node_ids[static_cast<std::size_t>(*at)]);
    }
  };
  nodes("held_node_indices", result.held_nodes);
  nodes("stopping_node_indices", result.stopping_nodes);
  nodes("faulted_node_indices", result.faulted_nodes);
  nodes("ready_node_indices", result.ready_nodes);
  // program_runtime.py 1376-1410: the held set is every phase's nodes:
  // ready (never started), held, stopping and faulted.
  for (const auto *phase : {&result.ready_nodes, &result.stopping_nodes, &result.faulted_nodes})
    result.held_nodes.insert(phase->begin(), phase->end());
  return result;
}

}  // namespace manyforge::program_engine
