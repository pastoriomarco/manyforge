#include "manyforge_program_engine/run_owner.hpp"

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/request_keys.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace el = engine_link;
using Object = CanonicalValue::Object;

[[nodiscard]] const CanonicalValue *Member(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}

/// The runner's reason for an attempt the tree ended (nodes/interruption.py
/// NODE_INTERRUPTED_REASON and its message; S2.8).
[[nodiscard]] const NodeFailure &ProgramNodeInterrupted() {
  static const NodeFailure reason{std::string(codes::kProgramNodeInterrupted), "the running attempt was stopped", {}, {}};
  return reason;
}

[[nodiscard]] std::string TextMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

[[nodiscard]] std::optional<std::uint64_t> CountMember(const Object &object,
                                                       const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  const double number = value->as_number();
  if (!std::isfinite(number) || number < 0.0 || std::floor(number) != number)
    return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return IntegerValue(static_cast<std::int64_t>(value));
}

[[nodiscard]] CanonicalValue Str(const std::string_view text) {
  return CanonicalValue(std::string(text));
}

[[nodiscard]] Object RunElement() { return {{"kind", Str("run")}}; }

/// Today's request context (execution_host_commands.cpp
/// `DecodeRequestContext`): the request's key and its source.
[[nodiscard]] CanonicalValue RequestContext(const std::string &key, const std::string_view label) {
  return CanonicalValue(Object{{"request_key", Str(key)}, {"source_label", Str(label)}});
}

/// A key of the run's own bookkeeping that no operator command carries:
/// the class 2 key of (run, attempt, phase) with its part
/// (request_keys.py; parts as `Part`: 5 a hold release, 8 a Stop).
[[nodiscard]] std::string OwnKey(const std::uint64_t run, const std::uint64_t attempt,
                                 const KeyPhase phase, const std::uint8_t part) {
  return ProgramKey(run, attempt == 0U ? 1U : attempt, static_cast<std::uint16_t>(phase), part)
      .value_or(std::string());
}

/// Today's selection request (program_runtime.py
/// `execution_selection_request`); `extra`: a release's `node_instance_id`
/// (with no group) or a Stop's `stopped_by_node_instance_id`.
[[nodiscard]] CanonicalValue SelectionRequest(const std::uint64_t run, CanonicalValue::Array ids,
                                              const std::string &key, Object extra = {}) {
  Object request{{"schema_version", Str("manyforge.program_execution_selection.v3")},
                 {"program_run_id", Count(run)},
                 {"group_ids", CanonicalValue(std::move(ids))},
                 {"request_context", RequestContext(key, "program_selection_control")}};
  request.insert(request.end(), extra.begin(), extra.end());
  return CanonicalValue(std::move(request));
}

/// Today's attention check (program_runtime.py
/// `node_motion_attention_request`).
[[nodiscard]] CanonicalValue AttentionRequest(const std::uint64_t run, const std::string &node,
                                              const std::string &key) {
  return CanonicalValue(Object{{"schema_version", Str("manyforge.program_node_motion_attention_check.v2")},
                               {"program_run_id", Count(run)},
                               {"node_instance_id", Str(node)},
                               {"request_context", RequestContext(key, "program_recovery_control")}});
}

[[nodiscard]] TypedError Error(const std::string_view code, std::string message,
                               Object details = {}) {
  TypedError error;
  error.code = std::string(code);
  error.message = std::move(message);
  error.details = std::move(details);
  return error;
}

[[nodiscard]] TypedError ErrorOf(const el::LinkError &error) {
  TypedError typed;
  typed.code = error.code;
  typed.message = error.message;
  typed.details = error.details;
  typed.producer = error.producer;
  return typed;
}

// An accepted close or replan retires the exact operation; a refused
// release can be tried again without recovering the operation a second time.
void NoteRecoveryRetirement(std::optional<Object> &fact, const OutgoingRequest &request) {
  if (!fact)
    return;
  const CanonicalValue *operation = Member(*fact, "operation_id");
  const CanonicalValue *recovered = Member(request.members, "operation_id");
  if (operation == nullptr || recovered == nullptr || *operation != *recovered)
    return;
  std::erase_if(*fact, [](const auto &entry) { return entry.first == "resident"; });
  fact->emplace_back("resident", CanonicalValue(false));
}

/// The selected groups of a selection command: `group_ids` [..] or one
/// `group_id`; `all` names every group (the runner's `_SCOPE_GROUPS`).
[[nodiscard]] std::vector<std::string> SelectedGroups(
    const Object &members, const std::map<std::string, std::vector<std::string>, std::less<>> &groups) {
  std::vector<std::string> selected;
  if (const CanonicalValue *ids = Member(members, "group_ids"); ids != nullptr && ids->is_array()) {
    for (const auto &id : ids->as_array())
      if (id.is_string())
        selected.push_back(id.as_string());
  } else if (const std::string one = TextMember(members, "group_id"); !one.empty()) {
    if (one == "all" && groups.contains("all"))
      selected.push_back(one);  // the runner's own `all` selection
    else if (one == "all")
      for (const auto &[group, nodes] : groups) {
        static_cast<void>(nodes);
        selected.push_back(group);
      }
    else
      selected.push_back(one);
  }
  return selected;
}

}  // namespace

std::string_view RunStateName(const RunState state) noexcept {
  switch (state) {
    case RunState::kRunning:
      return "running";
    case RunState::kInterventionRequired:
      return "intervention_required";
    case RunState::kHalting:
      return "halting";
    case RunState::kHalted:
      return "halted";
    case RunState::kStopping:
      return "stopping";
    case RunState::kFinalizing:
      return "finalizing";
    case RunState::kStopped:
      return "stopped";
    case RunState::kSucceeded:
      return "succeeded";
    case RunState::kFailed:
      return "failed";
  }
  return "running";
}

bool RunStateTerminal(const RunState state) noexcept {
  return state == RunState::kStopped || state == RunState::kSucceeded ||
         state == RunState::kFailed;
}

RunOwner::RunOwner(RunOwnerSetup setup, OwnerRequests &requests, CommandProgress &progress,
                   RunStateSink &state_sink)
    : setup_(std::move(setup)), requests_(requests), progress_(progress),
      state_sink_(state_sink) {
  for (const auto &[node, leaf] : setup_.leaves) {
    static_cast<void>(leaf);
    nodes_.emplace(node, NodeRecord{});
  }
}

RunOwner::~RunOwner() {
  // A newer source supersedes this run's (runtime.py `clear_runner_fault`).
  if (setup_.fault_latch != nullptr)
    for (const auto &[publisher, reference] : latched_faults_)
      setup_.fault_latch->ClearPublicationFault(reference);
}

void RunOwner::StartFromActiveTcp(const std::function<const Object *(const FactKey &)> &latest) {
  const std::string fact(el::kFactSystemValue);
  for (const auto &component : setup_.active_tcp_components) {
    Object subject{{"kind", Str("active_tcp")}, {"target", CanonicalValue(Object{{"component_id", Str(component)}})}};
    const Object *value = latest(MakeFactKey(fact, subject));
    if (value == nullptr)
      continue;
    el::Fact current;
    current.fact = fact;
    current.subject = std::move(subject);
    current.value = *value;
    OnFrame(LinkFrame{LinkId::kExecutionHost, std::move(current)});
  }
}

void RunOwner::Attach(Run &run) {
  run_ = &run;
  // OD-455: the run's counts and flight recorder, reserved for its counted
  // leaves (instant kinds).
  if (setup_.history != nullptr) {
    std::vector<HistoryRecorder::CountedNode> counted;
    for (const auto &[node, leaf] : setup_.leaves)
      if (leaf.counted_in_history)
        counted.push_back({node, leaf.node_id});
    setup_.history->OpenRun(setup_.program_run_id, std::move(counted));
  }
  // F7 is engine-wide: the run watches the subjects its keys mirror.
  const std::string fact(el::kFactSystemValue);
  for (const auto &component : setup_.active_tcp_components)
    run.WatchFact(MakeFactKey(fact, {{"kind", Str("active_tcp")},
                                     {"target", CanonicalValue(Object{{"component_id", Str(component)}})}}));
  for (const auto &[target, key] : setup_.grasp_lost_keys) {
    static_cast<void>(key);
    const auto slash = target.find('/');
    if (slash == std::string::npos)
      continue;
    run.WatchFact(MakeFactKey(
        fact, {{"kind", Str("grasp_lost")},
               {"target", CanonicalValue(Object{{"command_target_id", Str(target.substr(slash + 1U))},
                                                {"component_id", Str(target.substr(0U, slash))}})}}));
  }
  // F6 is engine-wide too: the rules whose `interrupt_state.<rule>` the
  // Program declares.
  if (setup_.store != nullptr) {
    const std::string prefix = std::string(kInterruptStateNamespace) + ".";
    for (const auto &[key, declaration] : setup_.store->program().keys()) {
      static_cast<void>(declaration);
      if (key.size() > prefix.size() && key.compare(0U, prefix.size(), prefix) == 0)
        run.WatchFact(MakeFactKey(std::string(el::kFactRuleState), {{"rule_id", Str(key.substr(prefix.size()))}}));
    }
  }
}

void RunOwner::SendMockPause() {
  // As the runner's port (production_ports.py 5260): only once a Mock START
  // established the run's pause state (the Mock lane's).
  if (!setup_.mock_lane || !mock_started_)
    return;
  const bool paused = frozen_ == "halt";
  std::vector<std::string> held;
  for (const auto &[node, leaf] : setup_.leaves) {
    if (!leaf.mock_script)
      continue;
    NodeSpec spec;
    spec.node_instance_id = node;
    if (Held(spec))
      held.push_back(node);  // sorted: the map's order
  }
  if (mock_pause_sent_.has_value() && mock_pause_sent_->first == paused && mock_pause_sent_->second == held)
    return;  // the same snapshot: never sent twice
  mock_pause_sent_ = std::make_pair(paused, held);
  ++mock_pause_revision_;
  CanonicalValue::Array ids;
  for (const auto &node : held)
    ids.push_back(Str(node));
  Pending pending;
  pending.kind = Pending::For::kStopGroups;
  pending.request = OutgoingRequest{
      RunElement(), "set_mock_io_run_paused",
      {{"request",
        CanonicalValue(Object{
            {"schema_version", Str("manyforge.mock_io_run_pause.v2")},
            {"program_binding_id", Member(setup_.capture, "program_binding_id") != nullptr
                                       ? *Member(setup_.capture, "program_binding_id")
                                       : CanonicalValue()},
            {"claim_generation", Count(setup_.claim_generation)},
            {"program_run_id", Count(setup_.program_run_id)},
            {"run_revision", Str(std::to_string(mock_pause_revision_))},
            {"paused", CanonicalValue(paused)},
            {"held_node_instance_ids", CanonicalValue(std::move(ids))}})}},
      false};
  Send(std::move(pending), RunElement());
}

void RunOwner::OnRuleState(const std::string_view rule_id, const CanonicalValue::Object *value) {
  if (setup_.store == nullptr)
    return;
  std::optional<std::string> state;
  if (value != nullptr) {
    const std::string text = TextMember(*value, "state");
    if (std::find(kInterruptStateValues.begin(), kInterruptStateValues.end(), text) != kInterruptStateValues.end())
      state = text;
  }
  bool declared = false;
  static_cast<void>(setup_.store->WriteInterruptState(rule_id, state, declared));
}

// ---------------------------------------------------------------------------
// Commands.
// ---------------------------------------------------------------------------

void RunOwner::Post(RunCommand command) {
  // A run whose tree ended is never ticked again: its commands are taken
  // and answered now, with the run's refusal (runtime.py: commands for a run
  // not being ticked are still answered).
  if (tree_end_.has_value()) {
    Apply(std::move(command));
    return;
  }
  inbox_.push_back(std::move(command));
  // The run's next tick applies it (RB-02); an engine-local event wakes it.
  if (run_ != nullptr)
    run_->DeliverLocal(Command{setup_.program_run_id, std::nullopt, "run_owner_command", {}});
}

void RunOwner::OnTickEnd() {
  PauseStop();
  // A composite's status moves inside the tree's steps, after the leaf
  // callbacks that published the change (run.cpp Propagate).
  if (run_->composite_revision() != composite_revision_seen_)
    Changed();
}

void RunOwner::PauseStop() {
  if (pause_stops_.empty())
    return;
  std::set<std::string, std::less<>> groups;
  bool all = false;
  for (const auto &[node, record] : nodes_) {
    if (!record.failure_hold.has_value())
      continue;
    for (const auto &group : setup_.leaves.at(node).intervention_stop_scope) {
      all = all || group == "all";
      groups.insert(group);
    }
  }
  std::vector<std::string> stopped;
  if (all)
    stopped.emplace_back("all");
  else
    stopped.assign(groups.begin(), groups.end());
  // One Stop over the union of the round's holds, naming no node (the
  // runner's failure-pause Stop); `first` keys it.
  const std::string first = pause_stops_.front();
  pause_stops_.clear();
  StopGroups(stopped, "failure_pause", first);
  // The Stop sent makes the pauses' offers `containment_pending` (its
  // answer ends it, Pending::For::kStopGroups): the run status is published.
  Changed();
}

void RunOwner::OnTickStart() {
  // Commands posted since the last tick, in arrival order (NM-3: each was
  // accepted on arrival; per run they are applied in that order).
  while (!inbox_.empty()) {
    RunCommand command = std::move(inbox_.front());
    inbox_.pop_front();
    Apply(std::move(command));
  }
}

void RunOwner::Apply(RunCommand command) {
  if (RunStateTerminal(state_) || state_ == RunState::kStopping ||
      state_ == RunState::kFinalizing) {
    Refuse(command.row, codes::kProgramSelectionNotReleasable,
           "the run is " + std::string(RunStateName(state_)));
    return;
  }
  if (command.kind == "resume_motion") {
    ApplySelection(std::move(command), false);
  } else if (command.kind == "start_motion") {
    ApplySelection(std::move(command), true);
  } else if (command.kind == "resume_halt") {
    ApplyResumeHalt(command);
  } else if (command.kind == "apply_recovery_action") {
    ApplyRecoveryAction(command);
  } else if (command.kind == "manual_result") {
    ApplyManualResult(command);
  } else if (command.kind == "write_runtime_blackboard") {
    ApplyWrite(command);
  } else if (command.kind == "reset_runtime_blackboard") {
    ApplyResetValue(command);
  } else if (command.kind == "prepare_manual_handover") {
    ApplyManualHandover(command);
  } else {
    // TODO(S2.4 owed): `prepare_manual_handover` and the preview (R12) need
    // the captured binding (S2.7): refused typed until then.
    Refuse(command.row, codes::kProgramSelectionInvalid,
           "the engine does not carry out '" + command.kind + "' yet");
  }
}

std::optional<std::string> RunOwner::GroupSettling(const std::string &group) const {
  const auto found = setup_.groups.find(group);
  if (found == setup_.groups.end())
    return std::nullopt;
  return NodesSettling(found->second);
}

std::optional<std::string> RunOwner::NodesSettling(const std::vector<std::string> &nodes) const {
  for (const auto &node : nodes) {
    if (!scope_.held_nodes.contains(node))
      continue;
    const NodeRecord *record = Node(node);
    // OD-447: the Kernel's Stop still running, or the engine's node still
    // stopping (its stopped operation not reported yet).
    if (scope_.stopping_nodes.contains(node) || (record != nullptr && StopEnding(node, *record)))
      return std::string("selected_motion_is_stopping");
    if (record != nullptr) {
      const auto snapshot = FactsOf(node, *record).snapshot;
      if (snapshot.has_value() && snapshot->state == OperationState::kInterrupted &&
          snapshot->resident != std::optional<bool>(false) &&
          (!snapshot->assessment || AssessmentPending(&*snapshot->assessment)))
        return std::string("terminal_cleanup_pending");
    }
  }
  return std::nullopt;
}

void RunOwner::ApplySelection(RunCommand command, const bool start) {
  const auto groups = SelectedGroups(command.members, setup_.groups);
  if (groups.empty()) {
    Refuse(command.row, codes::kProgramSelectionInvalid, "the selection names no motion group");
    return;
  }
  for (const auto &group : groups)
    if (!setup_.groups.contains(group)) {
      Refuse(command.row, codes::kProgramSelectionUnknown, "unknown motion group '" + group + "'",
             {{"group_id", Str(group)}});
      return;
    }
  const auto expected = CountMember(command.members, "expected_hold_revision");
  if (!expected.has_value() || expected != scope_.hold_revision) {
    Refuse(command.row, codes::kProgramSelectionRevisionStale,
           "the hold revision moved since the selection was read",
           {{"expected_hold_revision", expected.has_value() ? Count(*expected) : CanonicalValue()},
            {"hold_revision",
             scope_.hold_revision.has_value() ? Count(*scope_.hold_revision) : CanonicalValue()}});
    return;
  }
  // OD-420 (D): groups whose motion still runs are left undisturbed; only the
  // held or stopped groups are released. A faulted group needs its recovery.
  std::vector<std::string> release;
  bool settling = false;
  for (const auto &group : groups) {
    bool held = false;
    for (const auto &node : setup_.groups.at(group)) {
      if (scope_.faulted_nodes.contains(node) && scope_.held_nodes.contains(node)) {
        Refuse(command.row, codes::kProgramSelectionRecoveryRequired,
               "a Stop of group '" + group + "' faulted and needs its recovery",
               {{"group_id", Str(group)}});
        return;
      }
      held = held || scope_.held_nodes.contains(node);
    }
    if (!held)
      continue;
    if (GroupSettling(group).has_value())
      settling = true;
    release.push_back(group);
  }
  if (release.empty()) {
    if (groups.size() == 1U) {
      // As today (the runner's `selection_not_held`): a single group that
      // runs has nothing to release.
      Refuse(command.row, codes::kSelectionNotHeld, "the selected motion group is not held",
             {{"group_id", Str(groups.front())}});
      return;
    }
    progress_.OnEnded(command.row, std::nullopt);  // already running (OD-420 D)
    return;
  }
  if (settling) {
    // OD-396: accepted; it waits as the visible step until the pushed
    // assessment changes (or the hold revision moves, which ends it with its
    // refusal). No timer, no read.
    const bool first = std::none_of(waiting_.begin(), waiting_.end(), [&](const WaitingCommand &w) {
      return w.command.row == command.row;
    });
    if (first)
      progress_.OnStep(command.row, kWaitingForStopToSettle);
    waiting_.push_back(WaitingCommand{std::move(command), scope_.hold_revision});
    return;
  }
  CanonicalValue::Array ids;
  for (const auto &group : release)
    ids.push_back(Str(group));
  Pending pending;
  pending.kind = start ? Pending::For::kStart : Pending::For::kRelease;
  pending.row = command.row;
  pending.offer_id = TextMember(command.members, "_recovery_offer_id");
  pending.action = TextMember(command.members, "_recovery_action");
  pending.node = TextMember(command.members, "_recovery_node");
  pending.attempt = CountMember(command.members, "_recovery_attempt").value_or(0U);
  const std::string command_key = TextMember(command.members, "request_key");
  pending.request = OutgoingRequest{
      RunElement(), start ? "start_program_selection" : "release_program_selection",
      {{"request", SelectionRequest(setup_.program_run_id, std::move(ids), command_key)},
       {"expected_hold_revision", Count(*scope_.hold_revision)}},
      false};
  // O5 (contract §3.2): the motion-attention check is made again on Resume,
  // before the release, for each held motion of the selection. Run-scope
  // bookkeeping, never a node result.
  std::vector<std::pair<std::string, std::uint64_t>> motions;
  for (const auto &group : release)
    for (const auto &node : setup_.groups.at(group))
      if (const auto leaf = setup_.leaves.find(node);  // `all` holds composites too
          leaf != setup_.leaves.end() && scope_.held_nodes.contains(node) && leaf->second.motion)
        if (const NodeRecord *record = Node(node))
          motions.emplace_back(node, record->attempt);
  // program_run_owner.py `_recovery_candidates` (selected = the released
  // groups' held work, ready work excluded): an operator-Stop hold whose
  // assessment offers `replan_from_stopped_state` is recovered before the
  // release; a held task otherwise blocks the selection, its reason the code
  // (`_blocked_refusal`).
  std::vector<Pending> recoveries;
  {
    std::set<std::string, std::less<>> seen;
    const std::string reason_text = TextMember(command.members, "reason");
    for (const auto &group : release)
      for (const auto &node : setup_.groups.at(group)) {
        if (!seen.insert(node).second || !scope_.held_nodes.contains(node) || scope_.ready_nodes.contains(node))
          continue;
        auto found = RecoveryFor(node, command.row, command_key, reason_text, recoveries.size());
        if (!found.blocked.empty()) {
          Refuse(command.row, found.blocked, found.blocked, {{"node_instance_id", Str(node)}});
          return;
        }
        if (found.recovery.has_value())
          recoveries.push_back(std::move(*found.recovery));
      }
  }
  if (!start && !motions.empty()) {
    progress_.OnStep(command.row, "checking_motion_attention");
    resume_attention_[command.row] = ResumeAfterAttention{motions.size(), std::move(pending), std::move(recoveries), false, 0U};
    for (const auto &[node, attempt] : motions) {
      Pending check;
      check.kind = Pending::For::kResumeAttention;
      check.row = command.row;
      check.node = node;
      check.attempt = attempt;
      check.request = OutgoingRequest{RunElement(), "check_program_node_motion_attention",
                                      {{"request", AttentionRequest(setup_.program_run_id, node, command_key)}},
                                      false};
      Send(std::move(check), RunElement());
    }
    return;
  }
  RecoverThenRelease(command.row, std::move(recoveries), std::move(pending));
}

RunOwner::NodeRecovery RunOwner::RecoveryFor(const std::string &node, const std::uint64_t row,
                                             const std::string &command_key, const std::string &reason_text,
                                             const std::size_t index) const {
  // program_run_owner.py `_recovery_candidates` for one held node: an
  // operator-Stop hold whose assessment offers `replan_from_stopped_state`
  // is recovered; a held task otherwise blocks (`_blocked_refusal`).
  NodeRecovery out;
  const NodeRecord *record = Node(node);
  if (record == nullptr || !record->request.has_value() || record->cancelled)
    return out;  // a node the tree ended has nothing to recover (D4)
  std::string &blocked = out.blocked;
  if (!record->hold.has_value()) {
    const NodeStopFacts facts = FactsOf(node, *record);
    if (facts.snapshot.has_value() && facts.snapshot->state == OperationState::kInterrupted &&
        facts.snapshot->resident != std::optional<bool>(false))
      blocked = "selected_motion_stop_settling";  // its Stop is not recorded yet
    else
      return out;
  } else if (record->hold->outcome.kind == StopOutcomeKind::kHoldAdmission) {
    return out;  // retired before admission: nothing to recover, released with the rest
  } else {
    const StopOutcome &held = record->hold->outcome;
    // program_run_owner.py `_refresh_stop_assessment`: the latest pushed
    // assessment (F4), not the one recorded with the hold.
    const CanonicalValue *latest = record->assessment_fact.has_value()
                                       ? Member(*record->assessment_fact, "recovery_assessment")
                                       : nullptr;
    const Object *assessment = latest != nullptr && latest->is_object() ? &latest->as_object()
                               : held.assessment.has_value()           ? &*held.assessment
                                                                       : nullptr;
    bool offers_replan = false;
    if (const CanonicalValue *actions = assessment != nullptr ? Member(*assessment, "allowed_actions") : nullptr;
        actions != nullptr && actions->is_array())
      for (const auto &action : actions->as_array())
        offers_replan = offers_replan || (action.is_string() && action.as_string() == "replan_from_stopped_state");
    const CanonicalValue *operation_id =
        record->assessment_fact.has_value() ? Member(*record->assessment_fact, "operation_id") : nullptr;
    const CanonicalValue *operation =
        record->assessment_fact.has_value() ? Member(*record->assessment_fact, "operation") : nullptr;
    const CanonicalValue *revision = operation != nullptr && operation->is_object()
                                         ? Member(operation->as_object(), "operation_revision")
                                         : nullptr;
    if (held.policy_parameter == std::optional<std::string>(kOperatorStopPolicy) && assessment != nullptr &&
        TextMember(*assessment, "reason_code") == "terminal_cleanup_pending") {
      blocked = "selected_motion_stop_settling";
    } else if (held.policy_parameter != std::optional<std::string>(kOperatorStopPolicy) || !offers_replan ||
               operation_id == nullptr || revision == nullptr || !record->element.has_value()) {
      blocked = "selected_owner_recovery_unavailable";
    } else {
      const auto key = WithKeyPart(command_key, static_cast<std::uint8_t>(16U + index));
      if (!key.has_value() || index >= 48U) {
        blocked = "selected_owner_recovery_unavailable";
      } else {
        const auto expected = [assessment](const std::string_view name) {
          const CanonicalValue *value = Member(*assessment, name);
          return value != nullptr ? *value : CanonicalValue();
        };
        Pending recovery;
        recovery.kind = Pending::For::kSelectionRecovery;
        recovery.row = row;
        recovery.node = node;
        recovery.attempt = record->attempt;
        recovery.request = OutgoingRequest{
            *record->element, "apply_operation_recovery",
            {{"operation_id", *operation_id},
             {"expected_operation_revision", *revision},
             {"request", CanonicalValue(Object{
                             {"request_key", Str(*key)},
                             {"action", Str("replan_from_stopped_state")},
                             {"principal_id", Str("program_runner")},
                             {"expected_assessment_revision", expected("assessment_revision")},
                             {"expected_control_command_epoch", expected("control_command_epoch")},
                             {"expected_execution_id", expected("execution_id")},
                             {"reason", Str(reason_text)}})}},
            false};
        out.recovery = std::move(recovery);
      }
    }
  }
  return out;
}

void RunOwner::RecoverThenRelease(const std::uint64_t row, std::vector<Pending> recoveries, Pending release) {
  if (recoveries.empty()) {
    progress_.OnStep(row, "releasing");
    Send(std::move(release), RunElement());
    return;
  }
  progress_.OnStep(row, "recovering");
  resume_recovery_[row] = ResumeAfterAttention{recoveries.size(), std::move(release), {}, false, 0U};
  for (auto &recovery : recoveries) {
    const Object element = recovery.request.element;
    Send(std::move(recovery), element);
  }
}

void RunOwner::ApplyResumeHalt(const RunCommand &command) {
  // runtime.py `_control_effect` (5163-5175): fence on `expected_run_revision`.
  if (const CanonicalValue *expected = Member(command.members, "expected_run_revision");
      expected != nullptr &&
      !(expected->is_number() && expected->as_number() == static_cast<double>(revision_))) {
    Refuse(command.row, codes::kProgramRuntimeControlStale,
           "Program run changed before runtime control admission",
           {{"expected_run_revision", *expected}, {"current_run_revision", Count(revision_)}});
    return;
  }
  // program_run_owner.py `resume_halt` (3596-3597): validate bounded `reason`.
  const CanonicalValue *reason = Member(command.members, "reason");
  if (reason != nullptr && !reason->is_null() &&
      (!reason->is_string() || reason->as_string().size() > 4096U)) {
    Refuse(command.row, codes::kProgramSelectionInvalid, "reason must be bounded text");
    return;
  }
  if (state_ == RunState::kHalting) {
    Refuse(command.row, codes::kProgramSelectionNotReleasable, "Halt is still settling");
    return;
  }
  if (state_ != RunState::kHalted || frozen_ != "halt") {
    Refuse(command.row, codes::kProgramSelectionNotReleasable,
           "Execute requires the exact preserved halted run");
    return;
  }
  // The run event names its run itself: a fact `program_run_id` would
  // repeat that member and History would drop the record
  // (`activity_record_invalid`).
  Audit("halt_resumed", {{"reason", reason != nullptr && reason->is_string() ? *reason : CanonicalValue()}});
  Pending pending;
  pending.kind = Pending::For::kReleaseHalt;
  pending.row = command.row;
  pending.request = OutgoingRequest{
      RunElement(), "release_halt",
      {{"program_run_id", Count(setup_.program_run_id)},
       {"expected_hold_revision",
        scope_.hold_revision.has_value() ? Count(*scope_.hold_revision) : CanonicalValue()}},
      false};
  progress_.OnStep(command.row, "releasing_halt");
  Send(std::move(pending), RunElement());
}

void RunOwner::ApplyManualHandover(const RunCommand &command) {
  // runtime.py `prepare_manual_handover` (6511-6568): the Kernel's proof of
  // the held Program first; its producers' stopped attempts are then retired
  // without releasing any hold (program_run_owner.py 2692-2735). No motion.
  if (const CanonicalValue *expected = Member(command.members, "expected_run_revision");
      expected == nullptr || !expected->is_number() || expected->as_number() != static_cast<double>(revision_)) {
    Refuse(command.row, codes::kProgramRuntimeControlStale, "Program run changed before runtime control admission",
           {{"expected_run_revision", expected != nullptr ? *expected : CanonicalValue()},
            {"current_run_revision", Count(revision_)}});
    return;
  }
  const CanonicalValue *operation = Member(command.members, "operation");
  const CanonicalValue *context =
      operation != nullptr && operation->is_object() ? operation->find_object_member("manual_handover") : nullptr;
  if (context == nullptr || !context->is_object()) {
    Refuse(command.row, codes::kManualHandoverContextInvalid, "manual cleanup must name the operation's held Program");
    return;
  }
  handovers_[command.row] = Handover{*context, TextMember(command.members, "request_key"),
                                     TextMember(command.members, "reason")};
  Pending read;
  read.kind = Pending::For::kHandoverRead;
  read.row = command.row;
  read.request = OutgoingRequest{RunElement(), "read_manual_handover",
                                 {{"attribution", CanonicalValue(Object{{"assurance", Str("unverified")},
                                                                        {"principal_id", CanonicalValue()},
                                                                        {"transport", Str("internal")}})},
                                  {"operation", *operation}},
                                 false};
  Send(std::move(read), RunElement());
}

void RunOwner::HandoverProof(const std::uint64_t row, const Object *answer, std::optional<TypedError> refusal) {
  const auto found = handovers_.find(row);
  if (found == handovers_.end())
    return;
  const Handover handover = std::move(found->second);
  handovers_.erase(found);
  // This read cannot retire work: a lost or malformed reply is a known
  // no-effect failure.
  const CanonicalValue *proof = answer != nullptr ? Member(*answer, "handover") : nullptr;
  if (refusal.has_value() || proof == nullptr || !proof->is_object()) {
    progress_.OnEnded(row, Error(codes::kManualHandoverQueryUnavailable,
                                 refusal.has_value() ? refusal->message : "the Kernel gave no manual handover proof"));
    return;
  }
  const CanonicalValue *context = proof->find_object_member("context");
  if (context == nullptr || *context != handover.context) {
    progress_.OnEnded(row, Error(codes::kManualHandoverScopeStale, "Kernel held Program changed before cleanup"));
    return;
  }
  const CanonicalValue *indices = proof->find_object_member("producer_node_indices");
  std::vector<std::string> nodes;
  if (indices != nullptr && indices->is_array())
    for (const auto &index : indices->as_array()) {
      const auto at = index.is_number() ? std::optional<double>(index.as_number()) : std::nullopt;
      if (!at.has_value() || *at < 0.0 || *at >= static_cast<double>(setup_.node_ids.size())) {
        progress_.OnEnded(row, Error(codes::kManualHandoverEvidenceInvalid,
                                     "manual handover index is outside its captured Program"));
        return;
      }
      nodes.push_back(setup_.node_ids[static_cast<std::size_t>(*at)]);
    }
  if (nodes.empty()) {
    progress_.OnEnded(row, std::nullopt);
    return;
  }
  // `_recover_motion_selection` fenced on the proof's hold revision.
  const CanonicalValue *hold = context->find_object_member("hold_revision");
  if (hold == nullptr || !hold->is_number() || !scope_.hold_revision.has_value() ||
      hold->as_number() != static_cast<double>(*scope_.hold_revision)) {
    progress_.OnEnded(row, Error(codes::kProgramSelectionRevisionStale,
                                 "the hold revision moved since the manual handover was read"));
    return;
  }
  std::vector<Pending> recoveries;
  for (const auto &node : nodes) {
    if (!scope_.held_nodes.contains(node))
      continue;
    auto recovery = RecoveryFor(node, row, handover.request_key, handover.reason, recoveries.size());
    if (!recovery.blocked.empty()) {
      progress_.OnEnded(row, Error(recovery.blocked, recovery.blocked, {{"node_instance_id", Str(node)}}));
      return;
    }
    if (recovery.recovery.has_value())
      recoveries.push_back(std::move(*recovery.recovery));
  }
  if (recoveries.empty()) {
    progress_.OnEnded(row, std::nullopt);
    return;
  }
  progress_.OnStep(row, "applying");
  ResumeAfterAttention cleanup;
  cleanup.outstanding = recoveries.size();
  cleanup.total = recoveries.size();
  cleanup.handover = true;
  resume_recovery_[row] = std::move(cleanup);
  for (auto &recovery : recoveries) {
    const Object element = recovery.request.element;
    Send(std::move(recovery), element);
  }
}

RunOwner::FailureClose RunOwner::FailureCloseRequest(const RecoveryOffer &offer, const NodeRecord &record,
                                                     const std::string &request_key) const {
  FailureClose out;
  const CanonicalValue *id = Member(offer.wire, "operation_id");
  if (id == nullptr || !id->is_number())
    return out;
  out.names_operation = true;
  const CanonicalValue *operation = record.assessment_fact.has_value() ? Member(*record.assessment_fact, "operation")
                                                                       : nullptr;
  const auto revision = operation != nullptr && operation->is_object()
                            ? CountMember(operation->as_object(), "operation_revision")
                            : std::nullopt;
  const CanonicalValue *eligible = offer.assessment ? Member(*offer.assessment, "eligible_close") : nullptr;
  if (!revision || !record.element || eligible == nullptr || !eligible->is_bool() || !eligible->as_bool())
    return out;
  const auto expected = [&offer](const std::string_view name) {
    const CanonicalValue *value = Member(*offer.assessment, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  out.request = OutgoingRequest{
      *record.element, "apply_operation_recovery",
      {{"operation_id", *id},
       {"expected_operation_revision", Count(*revision)},
       {"request", CanonicalValue(Object{{"request_key", Str(request_key)},
                                         {"action", Str("close_operation")},
                                         {"principal_id", Str("program_runner")},
                                         {"expected_assessment_revision", expected("assessment_revision")},
                                         {"expected_control_command_epoch", expected("control_command_epoch")},
                                         {"expected_execution_id", expected("execution_id")},
                                         {"reason", Str("Program node finished with a failure")}})}},
      false};
  return out;
}

void RunOwner::ApplyRecoveryAction(const RunCommand &command) {
  // runtime.py `apply_recovery_action`: the offer id names an operator
  // question or one held node's offer; its revision and the action (or the
  // question's option) must be current, else `cycle_recovery_offer_stale`
  // (with the focused offer as it is now). No expiry (R11).
  const std::string offer_id = TextMember(command.members, "offer_id");
  const auto offer_revision = CountMember(command.members, "offer_revision");
  const std::string action = TextMember(command.members, "action_id");
  const auto stale = [&](std::string message) {
    Object details;
    if (const auto focused = FocusedOffer())
      details.emplace_back("recovery_offer", CanonicalValue(focused->wire));
    Refuse(command.row, codes::kCycleRecoveryOfferStale, std::move(message), std::move(details));
  };
  for (const auto &question : QuestionOffers()) {
    if (TextMember(question, "offer_id") != offer_id)
      continue;
    bool offered = false;
    if (const CanonicalValue *options = Member(question, "options"); options != nullptr && options->is_array())
      for (const auto &item : options->as_array())
        offered = offered || (item.is_object() && TextMember(item.as_object(), "option_id") == action);
    if (CountMember(question, "offer_revision") != offer_revision || !offered) {
      stale("operator question or chosen option is no longer current");
      return;
    }
    ApplyAnswer(command, question, action);
    return;
  }
  std::optional<RecoveryOffer> offer;
  for (auto &candidate : Offers())
    if (candidate.offer_id == offer_id)
      offer = std::move(candidate);
  const CanonicalValue *row = nullptr;
  if (offer.has_value())
    if (const CanonicalValue *actions = Member(offer->wire, "actions"); actions != nullptr && actions->is_array())
      for (const auto &item : actions->as_array())
        if (item.is_object() && TextMember(item.as_object(), "action_id") == action)
          row = &item;
  if (!offer.has_value() || offer->offer_revision != offer_revision || row == nullptr ||
      Member(row->as_object(), "enabled") == nullptr || !Member(row->as_object(), "enabled")->as_bool()) {
    stale("recovery offer or selected action is no longer current");
    return;
  }
  const std::string node = offer->node_instance_id;
  NodeRecord &record = *Node(node);
  const auto applied = [&](const bool resumed) {
    Audit("cycle_recovery_action_applied",
          {{"offer_id", Str(offer_id)},
           {"action_id", Str(action)},
           {"node_instance_id", Str(node)},
           {"node_attempt_id", Count(offer->node_attempt_id)},
           {"cycle_resumed", CanonicalValue(resumed)}});
  };
  const bool retry = action == "retry_runtime_step" || action == "retry_motion_from_current_state" ||
                     action == "retry_after_scene_repair";
  // The O5 attention check (runtime.py 5990-6024) before a motion's owner
  // retry, as before its runtime-step retry.
  bool attention_first = false;
  if (offer->kind == "failure") {
    if (action == "continue_with_failure") {
      Pending close;
      close.kind = Pending::For::kContinueClose;
      close.row = command.row;
      close.node = node;
      close.attempt = record.attempt;
      close.offer_id = offer_id;
      close.hold_revision = scope_.hold_revision;
      close.continue_releases = FailureReleaseRequests(node, record.attempt, FailureHoldRelease(node));
      FailureClose closing = FailureCloseRequest(*offer, record, TextMember(command.members, "request_key"));
      if (closing.names_operation && !closing.request.has_value()) {
        Refuse(command.row, codes::kCycleRecoveryActionRejected, "the held operation has no current eligible closure");
        return;
      }
      if (closing.request.has_value()) {
        close.request = std::move(*closing.request);
        progress_.OnStep(command.row, "recovering");
        const Object element = close.request.element;
        Send(std::move(close), element);
      } else {
        AdvanceContinue(std::move(close));
      }
      return;
    }
    if (retry) {
      // The captured policy's Retry predicate, revalidated at the command
      // (runtime_controls.py `require_retry_capacity`).
      if (!RetryPermitted(node)) {
        const CanonicalValue *allow = Member(RecoveryPolicyOf(node), "allow_intervention");
        const bool allowed = allow != nullptr && allow->is_bool() && allow->as_bool();
        Refuse(command.row,
               allowed ? codes::kProgramRuntimeRetryLimitReached : codes::kProgramRuntimeRetryForbiddenByPolicy,
               allowed ? "the captured node's retry limit is reached"
                       : "the captured node policy does not allow intervention");
        return;
      }
      // Counted and audited once the hold is released (after the O5 check
      // of a motion), as runtime.py `note_retry` after its effect.
      retry_audits_[command.row] = {{"offer_id", Str(offer_id)},
                                    {"action_id", Str(action)},
                                    {"node_instance_id", Str(node)},
                                    {"node_attempt_id", Count(offer->node_attempt_id)},
                                    {"cycle_resumed", CanonicalValue(true)}};
      // runtime.py 6252-6273 with program_run_owner.py 3005-3031: an owner
      // action (`retry_motion_from_current_state`, `retry_after_scene_repair`)
      // is the failed step's owner recovery first; the hold is released once
      // it is accepted (OwnerRecoveryAnswered). `retry_runtime_step` has none.
      const bool owner_retry = action != "retry_runtime_step";
      attention_first = owner_retry && setup_.leaves.at(node).motion;
      if (!owner_retry && setup_.leaves.at(node).motion) {
        SendRetryAfterAttention(command.row, node);
        return;
      }
      if (!owner_retry) {
        progress_.OnStep(command.row, "recovering");
        ReleaseFailureHold(node, ParkedOutcome::kEnterAgain, command.row);
        NoteRetry(command.row, node);
        progress_.OnEnded(command.row, std::nullopt);
        return;
      }
    }
  } else if (action == "retry_runtime_step" && !scope_.held_nodes.contains(node)) {
    // runtime.py 6275-6284: the held node is retried (`resume_recovery`
    // `retry`), no owner request.
    progress_.OnStep(command.row, "resuming");
    record.hold.reset();
    record.offer_id = 0U;
    if (run_ != nullptr)
      run_->HoldsChanged();
    UpdateInterventionState();
    applied(true);
    progress_.OnEnded(command.row, std::nullopt);
    return;
  } else if (scope_.held_nodes.contains(node) &&
             (action == "replan_from_stopped_state" || action == "retry_runtime_step")) {
    // The operator-Stop hold's motion resumes (runtime.py 6286-6300:
    // `resume_motion` at the selection's hold revision; the Resume's own
    // checks apply; audit only once the release settles). OD-467 (G7): only
    // the node's own selection, its motion groups (`all` for a node in no
    // named group, which only a Stop of `all` holds); groups another Stop
    // held stay held.
    const std::vector<std::string> &own = setup_.leaves.at(node).groups;
    CanonicalValue::Array own_ids;
    for (const auto &group : own)
      own_ids.push_back(Str(group));
    Object resume_members{
        {own.empty() ? "group_id" : "group_ids", own.empty() ? Str("all") : CanonicalValue(std::move(own_ids))},
        {"expected_hold_revision",
         scope_.hold_revision.has_value() ? Count(*scope_.hold_revision) : CanonicalValue()},
        {"_recovery_offer_id", Str(offer->offer_id)},
        {"_recovery_action", Str(action)},
        {"_recovery_node", Str(node)},
        {"_recovery_attempt", Count(offer->node_attempt_id)},
    };
    if (const CanonicalValue *rk = Member(command.members, "request_key"); rk != nullptr)
      resume_members.emplace_back("request_key", *rk);
    RunCommand resume{command.row, "resume_motion", std::move(resume_members)};
    ApplySelection(std::move(resume), false);
    return;
  }
  // runtime.py 6286-6366 (the last branch): the owner's own recovery of the
  // held operation (`apply_owner_recovery` -> production_ports.py
  // `_build_operation_recovery`, `_send_operation_recovery` -> the Kernel's
  // `apply_operation_recovery`). program_run_owner.py 2018: a node the
  // selection Stop holds resumes only through the selection's Resume.
  // (`reset_cycle` is the cycle owner's: an enabled one never reaches here.)
  if (action == "reset_cycle") {
    stale("recovery offer or selected action is no longer current");
    return;
  }
  if (scope_.held_nodes.contains(node) && offer->kind == "operator_stop") {
    Refuse(command.row, codes::kCycleRecoveryActionRejected, "a selected Stop requires selected-batch Resume");
    return;
  }
  const Object *assessment = offer->assessment.has_value() ? &*offer->assessment : nullptr;
  const CanonicalValue *operation =
      record.assessment_fact.has_value() ? Member(*record.assessment_fact, "operation") : nullptr;
  const CanonicalValue *operation_id =
      record.assessment_fact.has_value() ? Member(*record.assessment_fact, "operation_id") : nullptr;
  const CanonicalValue *revision =
      operation != nullptr && operation->is_object() ? Member(operation->as_object(), "operation_revision") : nullptr;
  if (assessment == nullptr || operation_id == nullptr || revision == nullptr || !record.element.has_value()) {
    Refuse(command.row, codes::kCycleRecoveryActionRejected, "operation recovery identity is incomplete");
    return;
  }
  const auto expected = [assessment](const std::string_view name) {
    const CanonicalValue *value = Member(*assessment, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  const CanonicalValue *reason = Member(command.members, "reason");
  Pending pending;
  pending.kind = Pending::For::kOwnerRecovery;
  pending.row = command.row;
  pending.node = node;
  pending.attempt = offer->node_attempt_id;
  pending.action = action;
  pending.offer_id = offer_id;
  pending.hold_revision = scope_.hold_revision;
  pending.request = OutgoingRequest{
      *record.element, "apply_operation_recovery",
      {{"operation_id", *operation_id},
       {"expected_operation_revision", *revision},
       {"request", CanonicalValue(Object{
                       {"request_key", Str(TextMember(command.members, "request_key"))},
                       {"action", Str(action)},
                       {"principal_id", Str("program_runner")},
                       {"expected_assessment_revision", expected("assessment_revision")},
                       {"expected_control_command_epoch", expected("control_command_epoch")},
                       {"expected_execution_id", expected("execution_id")},
                       {"reason", reason != nullptr && reason->is_string() ? *reason : Str("")}})}},
      false};
  if (attention_first) {
    // Sent once the check is accepted (kAttention); a refusal ends the row
    // before any owner effect.
    owner_after_attention_[command.row] = std::move(pending);
    SendRetryAfterAttention(command.row, node);
    return;
  }
  progress_.OnStep(command.row, "recovering");
  const Object element = *record.element;
  Send(std::move(pending), element);
}

void RunOwner::OwnerRecoveryAnswered(const Pending &pending, const Object *envelope, std::optional<TypedError> refusal) {
  // execution_host_surface.cpp: the Kernel's outcome is nested under `result`
  // (kernel_client.py `recover` unwraps it).
  static const Object kNoResult;
  const CanonicalValue *nested = envelope != nullptr ? Member(*envelope, "result") : nullptr;
  const Object *value = envelope == nullptr ? nullptr : nested != nullptr && nested->is_object() ? &nested->as_object() : &kNoResult;
  // production_ports.py `_send_operation_recovery`: a no-effect refusal
  // comes back as `accepted: false` with its error; runtime.py 6304-6352
  // refuses the action with it.
  if (!refusal.has_value() && value != nullptr) {
    const CanonicalValue *accepted = Member(*value, "accepted");
    if (accepted == nullptr || !accepted->is_bool() || !accepted->as_bool()) {
      const CanonicalValue *error = Member(*value, "error");
      const Object empty;
      const Object &failed = error != nullptr && error->is_object() ? error->as_object() : empty;
      TypedError typed = Error(TextMember(failed, "code").empty() ? std::string(codes::kCycleRecoveryActionRejected)
                                                                  : TextMember(failed, "code"),
                               TextMember(failed, "message").empty() ? std::string("addressed owner rejected recovery")
                                                                     : TextMember(failed, "message"));
      if (const CanonicalValue *details = Member(failed, "details"); details != nullptr && details->is_object())
        typed.details = details->as_object();
      refusal = std::move(typed);
    }
  }
  if (refusal.has_value()) {
    retry_audits_.erase(*pending.row);
    progress_.OnEnded(*pending.row, std::move(refusal));
    return;
  }
  NodeRecord *record = Node(pending.node);
  if (record == nullptr || record->attempt != pending.attempt) {
    Refuse(*pending.row, codes::kCycleRecoveryOfferStale, "held Program attempt is no longer current");
    return;
  }
  // The resulting assessment becomes the hold's (program_run_owner.py
  // `refresh_owner_assessment`), with production_ports.py's additions.
  if (const CanonicalValue *resulting = Member(*value, "resulting_assessment");
      resulting != nullptr && resulting->is_object() && record->assessment_fact.has_value()) {
    Object assessment = resulting->as_object();
    const CanonicalValue *operation = Member(*record->assessment_fact, "operation");
    const CanonicalValue *revision =
        operation != nullptr && operation->is_object() ? Member(operation->as_object(), "operation_revision") : nullptr;
    const CanonicalValue *previous = Member(*record->assessment_fact, "recovery_assessment");
    const CanonicalValue *participants =
        previous != nullptr && previous->is_object() ? Member(previous->as_object(), "participants") : nullptr;
    std::erase_if(assessment, [](const auto &member) {
      return member.first == "operation_revision" || member.first == "participants" ||
             member.first == "acknowledged_non_moving";
    });
    assessment.emplace_back("operation_revision", revision != nullptr ? *revision : CanonicalValue());
    assessment.emplace_back("participants",
                            participants != nullptr ? *participants : CanonicalValue(CanonicalValue::Array{}));
    assessment.emplace_back("acknowledged_non_moving", CanonicalValue(pending.action == "acknowledge_and_continue"));
    for (auto &[name, member] : *record->assessment_fact)
      if (name == "recovery_assessment")
        member = CanonicalValue(std::move(assessment));
  }
  // program_run_owner.py `_release_failure_hold`: the release is fenced on
  // the hold revision captured before the recovery; a Stop that landed
  // meanwhile wins: nothing is released, the motion stays held
  // (runtime.py 6417-6426: `program_motion_resume_incomplete`, its cleanup
  // accepted).
  if (pending.action != "acknowledge_and_continue" && record->failure_hold.has_value() &&
      scope_.hold_revision != pending.hold_revision) {
    retry_audits_.erase(*pending.row);
    Refuse(*pending.row, codes::kProgramMotionResumeIncomplete, "Program motion was stopped again during the Retry",
           {{"cleanup_accepted", CanonicalValue(true)}});
    Changed();
    return;
  }
  bool resumed = false;
  if (pending.action != "acknowledge_and_continue") {
    // runtime.py 6358-6366: the held node is retried (`resume_recovery`
    // `retry`): its hold ends and it is entered again.
    resumed = true;
    progress_.OnStep(*pending.row, "resuming");
    if (record->failure_hold.has_value()) {
      ReleaseFailureHold(pending.node, ParkedOutcome::kEnterAgain, *pending.row);
      if (retry_audits_.contains(*pending.row)) {
        NoteRetry(*pending.row, pending.node);  // counted, and its applied event
        progress_.OnEnded(*pending.row, std::nullopt);
        return;
      }
    } else {
      record->hold.reset();
      record->offer_id = 0U;
      if (run_ != nullptr)
        run_->HoldsChanged();
      UpdateInterventionState();
    }
  }
  Audit("cycle_recovery_action_applied", {{"offer_id", Str(pending.offer_id)},
                                          {"action_id", Str(pending.action)},
                                          {"node_instance_id", Str(pending.node)},
                                          {"node_attempt_id", Count(pending.attempt)},
                                          {"cycle_resumed", CanonicalValue(resumed)}});
  progress_.OnEnded(*pending.row, std::nullopt);
}

void RunOwner::ApplyManualResult(const RunCommand &command) {
  // runtime.py `_control_effect` (5163-5175): fence on `expected_run_revision`.
  if (const CanonicalValue *expected = Member(command.members, "expected_run_revision");
      expected != nullptr &&
      !(expected->is_number() && expected->as_number() == static_cast<double>(revision_))) {
    Refuse(command.row, codes::kProgramRuntimeControlStale,
           "Program run changed before runtime control admission",
           {{"expected_run_revision", *expected}, {"current_run_revision", Count(revision_)}});
    return;
  }
  // runtime.py `stage_manual_result`: the focused hold's exact attempt; an
  // operator Stop resumes only through its owner action; the captured policy
  // and the owner's acknowledgement decide (`manual_result_availability`,
  // on the latest pushed assessment, D17).
  const std::string node = TextMember(command.members, "node_instance_id");
  const auto attempt = CountMember(command.members, "node_attempt_id");
  const std::string outcome = TextMember(command.members, "outcome");
  const auto focused = FocusedOffer();
  if (!focused.has_value() || focused->node_instance_id != node || focused->node_attempt_id != attempt) {
    Refuse(command.row, codes::kProgramRuntimeControlStale, "manual result identifies a stale node attempt");
    return;
  }
  if (focused->kind != "failure") {
    Refuse(command.row, codes::kOperatorStopRequiresOwnerRecovery,
           "operator Stop must resume through the exact owner action");
    return;
  }
  if (outcome != "succeeded" && outcome != "failed") {
    Refuse(command.row, codes::kProgramSelectionInvalid, "a manual result is succeeded or failed");
    return;
  }
  const CanonicalValue *manual = Member(focused->wire, "manual_result");
  const CanonicalValue *enabled = manual != nullptr ? Member(manual->as_object(), "enabled") : nullptr;
  if (enabled == nullptr || !enabled->as_bool()) {
    const std::string reason = manual != nullptr ? TextMember(manual->as_object(), "disabled_reason_code") : "";
    Refuse(command.row, reason.empty() ? std::string(codes::kProgramManualResultForbidden) : reason,
           "manual result is unavailable for the exact held attempt");
    return;
  }
  // recovery.py `observed_state_refusal` (198-229): press-time freshness and
  // at-rest check on the latest pushed F4 assessment (D17).
  if (const NodeRecord *record = Node(node); record != nullptr) {
    const Object *assessment = nullptr;
    if (record->assessment_fact.has_value())
      if (const CanonicalValue *ra = Member(*record->assessment_fact, "recovery_assessment");
          ra != nullptr && ra->is_object())
        assessment = &ra->as_object();
    const auto is_true = [](const Object *obj, const std::string_view name) {
      const CanonicalValue *v = obj != nullptr ? Member(*obj, name) : nullptr;
      return v != nullptr && v->is_bool() && v->as_bool();
    };
    const bool current_available = is_true(assessment, "observed_state_available");
    if (record->had_observed_state || current_available) {
      std::string refusal_reason;
      if (!current_available) {
        refusal_reason = "observed_state_unavailable";
      } else {
        std::int64_t deadline = 0;
        if (const CanonicalValue *raw = Member(*assessment, "observed_state_valid_until_ns"); raw != nullptr) {
          if (raw->is_number() && raw->as_number() >= 0.0) {
            deadline = static_cast<std::int64_t>(raw->as_number());
          } else if (raw->is_string() && !raw->as_string().empty()) {
            std::uint64_t parsed = 0U;
            bool ok = true;
            for (const char ch : raw->as_string()) {
              if (ch < '0' || ch > '9') {
                ok = false;
                break;
              }
              parsed = parsed * 10U + static_cast<std::uint64_t>(ch - '0');
            }
            if (ok)
              deadline = static_cast<std::int64_t>(parsed);
          }
        }
        const Nanoseconds now = setup_.clock != nullptr ? setup_.clock->Now() : 0;
        if (!is_true(assessment, "observed_state_fresh") || (deadline > 0 && deadline <= now))
          refusal_reason = "observed_state_stale";
        else if (!is_true(assessment, "observed_state_at_rest"))
          refusal_reason = "observed_state_not_at_rest";
      }
      if (!refusal_reason.empty()) {
        Refuse(command.row, codes::kRecoveryActionRejected,
               "manual result refused by observed owner state",
               {{"action", Str("manual_result")}, {"reason", Str(refusal_reason)}});
        return;
      }
    }
  }
  progress_.OnStep(command.row, "applying");
  // runtime.py:5929, v2_owner.py:1188-1201: a succeeded manual result carries
  // `output` into the node's written key; a failed result has no output.
  const CanonicalValue *output = Member(command.members, "output");
  ParkedOutcome parked = outcome == "succeeded" ? ParkedOutcome::kSucceeded : ParkedOutcome::kFailed;
  if (outcome == "succeeded" && output != nullptr && !output->is_null() && setup_.store != nullptr) {
    if (const auto leaf = setup_.leaves.find(node);
        leaf != setup_.leaves.end() && !leaf->second.written_key.empty()) {
      WriteOrigin origin;
      origin.value_source = "program_node";
      origin.program_run_id = setup_.program_run_id;
      origin.node_instance_id = node;
      origin.node_attempt_id = *attempt;
      origin.node_id = leaf->second.node_id;
      auto written = setup_.store->WriteInput(leaf->second.written_key, *output, origin);
      if (std::holds_alternative<TypedError>(written))
        parked = ParkedOutcome::kFailed;
    }
  }
  // OD-445 (4): a failed manual result is the latest failure, as Continue's:
  // if it ends the tree, it is the run's reason.
  if (const NodeRecord *held = Node(node); parked == ParkedOutcome::kFailed && held != nullptr &&
                                           held->failure_hold.has_value())
    last_failure_ = std::pair<std::string, NodeFailure>{node, *held->failure_hold};
  ReleaseFailureHold(node, parked, command.row);
  Object audit_details{
      {"node_instance_id", Str(node)}, {"node_attempt_id", Count(*attempt)}, {"outcome", Str(outcome)}};
  if (outcome == "succeeded" && output != nullptr && !output->is_null())
    audit_details.emplace_back("output", *output);
  Audit("manual_result_staged", std::move(audit_details));
  progress_.OnEnded(command.row, std::nullopt);
}

void RunOwner::SendRetryAfterAttention(const std::uint64_t row, const std::string &node) {
  // O5: run-scope bookkeeping before a motion's Retry; never a node result.
  Pending pending;
  pending.kind = Pending::For::kAttention;
  pending.row = row;
  pending.node = node;
  pending.attempt = Node(node)->attempt;
  pending.request = OutgoingRequest{
      RunElement(), "check_program_node_motion_attention",
      {{"request", AttentionRequest(setup_.program_run_id, node,
                                    OwnKey(setup_.program_run_id, pending.attempt, KeyPhase::kProgramControl, 6U))}},
      false};
  progress_.OnStep(row, "checking_motion_attention");
  Send(std::move(pending), RunElement());
}

void RunOwner::ReleaseFailureHold(const std::string &node, const ParkedOutcome outcome, const std::uint64_t row) {
  auto releases = FailureReleaseRequests(node, Node(node)->attempt, FailureHoldRelease(node));
  for (auto &request : releases) {
    Pending pending;
    pending.kind = Pending::For::kRelease;
    pending.request = std::move(request);
    Send(std::move(pending), RunElement());
  }
  ResolveFailureHold(node, outcome, row);
}

bool RunOwner::ClearFailureHold(const std::string &node, NodeRecord &record) {
  record.failure_hold.reset();
  record.offer_id = 0U;
  const bool had_row = operation_failures_.erase(node) > 0U;
  failure_paused_ = std::any_of(nodes_.begin(), nodes_.end(),
                                [](const auto &entry) { return entry.second.failure_hold.has_value(); });
  return had_row;
}

void RunOwner::ResolveFailureHold(const std::string &node, const ParkedOutcome outcome, const std::uint64_t row) {
  NodeRecord &record = *Node(node);
  // runtime.py `_released_failure_hold` (242-248) and `_complete_control`
  // (5247-5269): an accepted effect that resolved an operation-failure row
  // held before it advances the cycle's execution-control revision once.
  if (ClearFailureHold(node, record))
    state_sink_.OnFailureHoldReleased(setup_.program_run_id, node, record.attempt, row);
  // The parked branch propagates its result without finishing the leaf again.
  if (run_ != nullptr && run_->SetParkedOutcome(node, outcome) && outcome == ParkedOutcome::kFailed)
    record.status = "failed";
  // R4, OD-414 (2) O18: releasing one hold ends the dormant pause; the tree
  // ticks again while every other failure hold keeps its own node held
  // (program_run_owner.py `resolve_intervention`).
  dormant_ = false;
  if (run_ != nullptr) {
    if (frozen_ != "halt")
      run_->SetTreeScheduled(true);
    run_->HoldsChanged();
  }
  UpdateInterventionState();
  Changed();
}

std::optional<std::vector<std::string>> RunOwner::FailureHoldRelease(const std::string &node) const {
  // program_run_owner.py `_failure_hold_release`: the named groups the other
  // active holds own (`all` for a hold in no named group).
  std::set<std::string, std::less<>> taken;
  bool taken_all = false;
  for (const auto &[other, record] : nodes_) {
    if (other == node || !record.failure_hold.has_value())
      continue;
    const auto &groups = setup_.leaves.at(other).groups;
    taken_all = taken_all || groups.empty();
    taken.insert(groups.begin(), groups.end());
  }
  const bool any_taken = taken_all || !taken.empty();
  const OwnedLeaf &leaf = setup_.leaves.at(node);
  const auto own = [&leaf](const std::string &group) {
    return std::find(leaf.groups.begin(), leaf.groups.end(), group) != leaf.groups.end();
  };
  std::vector<std::string> release;
  if (leaf.groups.empty()) {
    // In no named group: every named group no other hold owns, or `all`
    // when it is the only hold.
    if (!any_taken)
      return std::nullopt;
    for (const auto &[group, members] : setup_.groups)
      if (group != "all" && !taken.contains(group))
        release.push_back(group);
    return release;
  }
  // `own_groups` (the pause stopped exactly the node's own groups,
  // captured_program.cpp FillOwnerSetup): its own groups.
  if (leaf.intervention_stop_scope == leaf.groups)
    return leaf.groups;
  if (!any_taken)
    return std::nullopt;
  if (taken_all)
    return leaf.groups;
  for (const auto &[group, members] : setup_.groups)
    if (group != "all" && (own(group) || !taken.contains(group)))
      release.push_back(group);
  return release;
}

std::vector<OutgoingRequest> RunOwner::FailureReleaseRequests(
    const std::string &node, const std::uint64_t attempt,
    const std::optional<std::vector<std::string>> &release) const {
  std::vector<OutgoingRequest> requests;
  if (!scope_.hold_revision.has_value())
    return requests;
  // `selected`: the held or ready work of the released groups, less the
  // groups kept for the other holds.
  std::set<std::string, std::less<>> kept;
  if (release.has_value())
    // program_run_owner.py 2950-2955: the built-in `all` is never a kept group.
    for (const auto &[group, members] : setup_.groups)
      if (group != "all" && std::find(release->begin(), release->end(), group) == release->end())
        kept.insert(members.begin(), members.end());
  const auto releasable = [this, &kept](const std::string &member) {
    return !kept.contains(member) && (scope_.held_nodes.contains(member) || scope_.ready_nodes.contains(member));
  };
  bool selected = false;
  if (!release.has_value()) {
    selected = std::any_of(setup_.node_ids.begin(), setup_.node_ids.end(), releasable);
  } else {
    for (const auto &group : *release)
      if (const auto members = setup_.groups.find(group); members != setup_.groups.end())
        selected = selected || std::any_of(members->second.begin(), members->second.end(), releasable);
  }
  // A hold in no named group is only in `all`: next to other holds it
  // releases its own node by `node_instance_id`.
  const bool node_release =
      release.has_value() && setup_.leaves.at(node).groups.empty() && scope_.held_nodes.contains(node);
  std::uint64_t revision = *scope_.hold_revision;
  if (selected) {
    CanonicalValue::Array ids;
    if (release.has_value())
      for (const auto &group : *release)
        ids.push_back(Str(group));
    else
      ids.push_back(Str("all"));
    requests.push_back(OutgoingRequest{
        RunElement(), "release_program_selection",
        {{"request", SelectionRequest(setup_.program_run_id, std::move(ids),
                                      OwnKey(setup_.program_run_id, attempt, KeyPhase::kProgramControl, 5U))},
         {"expected_hold_revision", Count(revision)}},
        false});
    ++revision;
  }
  if (node_release)
    requests.push_back(OutgoingRequest{
        RunElement(), "release_program_selection",
        {{"request", SelectionRequest(setup_.program_run_id, {},
                                      OwnKey(setup_.program_run_id, attempt, KeyPhase::kProgramControl, 7U),
                                      {{"node_instance_id", Str(node)}})},
         {"expected_hold_revision", Count(revision)}},
        false});
  return requests;
}

void RunOwner::AdvanceContinue(Pending pending) {
  // OD-445 (2): a hold its branch's ending resolved has no command row; its
  // hold already ended (OnHeldResultEnded), only its releases follow.
  const bool ended = !pending.row.has_value();
  const NodeRecord *record = Node(pending.node);
  if (!ended && (record == nullptr || record->attempt != pending.attempt || !record->failure_hold)) {
    Refuse(*pending.row, codes::kCycleRecoveryOfferStale, "the failure hold ended meanwhile");
    return;
  }
  if (!pending.continue_releases.empty()) {
    pending.kind = Pending::For::kContinueRelease;
    pending.request = std::move(pending.continue_releases.front());
    pending.continue_releases.erase(pending.continue_releases.begin());
    if (!ended)
      progress_.OnStep(*pending.row, "releasing");
    Send(std::move(pending), RunElement());
    return;
  }
  if (ended)
    return;
  // OD-442: the continued failure is the latest one: if it ends the tree,
  // it is the run's reason.
  last_failure_ = std::pair<std::string, NodeFailure>{pending.node, *record->failure_hold};
  ResolveFailureHold(pending.node, ParkedOutcome::kFailed, *pending.row);
  Audit("cycle_recovery_action_applied",
        {{"offer_id", Str(pending.offer_id)}, {"action_id", Str("continue_with_failure")},
         {"node_instance_id", Str(pending.node)}, {"node_attempt_id", Count(pending.attempt)},
         {"cycle_resumed", CanonicalValue(true)}});
  progress_.OnEnded(*pending.row, std::nullopt);
}

void RunOwner::ApplyAnswer(const RunCommand &command, const Object &question, const std::string &option) {
  // runtime.py `_answer_operator_question`: no Kernel effect, no motion; the
  // run hands the answer to the node, which ends on its next tick.
  const std::string node = TextMember(question, "node_instance_id");
  const auto attempt = CountMember(question, "node_attempt_id");
  Object chosen;
  if (const CanonicalValue *options = Member(question, "options"); options != nullptr && options->is_array())
    for (const auto &item : options->as_array())
      if (item.is_object() && TextMember(item.as_object(), "option_id") == option)
        chosen = item.as_object();
  progress_.OnStep(command.row, "recovering");
  if (run_ != nullptr && attempt.has_value())
    run_->DeliverLocal(Command{setup_.program_run_id, el::NodeAddress{node, *attempt},
                               "answer_operator_question", {{"option_id", Str(option)}}});
  const CanonicalValue *label = Member(chosen, "label");
  const CanonicalValue *result = Member(chosen, "result");
  const CanonicalValue *label_text = Member(command.members, "source_label");
  Audit("program_operator_choice_answered",
        {{"node_instance_id", Str(node)},
         {"node_attempt_id", attempt.has_value() ? Count(*attempt) : CanonicalValue()},
         {"option_id", Str(option)},
         {"label", label != nullptr ? *label : CanonicalValue()},
         {"result", result != nullptr ? *result : CanonicalValue()},
         {"request_key", Str(TextMember(command.members, "request_key"))},
         {"source_label", label_text != nullptr ? *label_text : CanonicalValue()}});
  progress_.OnEnded(command.row, std::nullopt);
}

void RunOwner::ApplyWrite(const RunCommand &command) {
  // runtime.py `_control_effect` (5163-5175): fence on `expected_run_revision`.
  if (const CanonicalValue *expected = Member(command.members, "expected_run_revision");
      expected != nullptr &&
      !(expected->is_number() && expected->as_number() == static_cast<double>(revision_))) {
    Refuse(command.row, codes::kProgramRuntimeControlStale,
           "Program run changed before runtime control admission",
           {{"expected_run_revision", *expected}, {"current_run_revision", Count(revision_)}});
    return;
  }
  const std::string key = TextMember(command.members, "key");
  const CanonicalValue *value = Member(command.members, "value");
  if (setup_.store == nullptr || key.empty() || value == nullptr) {
    Refuse(command.row, codes::kBlackboardWriteFailed, "the write names no key and value");
    return;
  }
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = setup_.program_run_id;
  // A persistent-value edit names its request and source (the register's
  // audit, S2.5).
  if (const std::string request_key = TextMember(command.members, "request_key"); !request_key.empty())
    origin.request_key = request_key;
  // The edit made through the live run is the run's runtime control's: its
  // audit names `runtime_control` (persistent_values.py
  // `a_live_run_owns_the_values_and_serializes_operator_edits`), not the
  // caller's label.
  auto written = setup_.store->WriteInput(key, *value, origin);
  if (auto *refused = std::get_if<TypedError>(&written)) {
    progress_.OnEnded(command.row, std::move(*refused));
    return;
  }
  // D23, S2.2: the operator's reply waits for the answers of the frames the
  // write sent; the loop does not wait: the reply goes with the last answer.
  const auto &sequences = std::get<InputWrite>(written).sequences;
  if (sequences.empty()) {
    progress_.OnEnded(command.row, std::nullopt);
  } else {
    progress_.OnStep(command.row, "publishing");
    write_waits_[command.row].insert(sequences.begin(), sequences.end());
  }
  Changed();
}

void RunOwner::ApplyResetValue(const RunCommand &command) {
  // runtime.py `reset_runtime_blackboard`: an operator Reset of a writable
  // persistent key, which starts again from `initial:` (S2.2 ResetToInitial).
  const std::string key = TextMember(command.members, "key");
  if (setup_.store == nullptr || key.empty()) {
    Refuse(command.row, codes::kBlackboardWriteFailed, "the Reset names no key");
    return;
  }
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = setup_.program_run_id;
  if (const std::string request_key = TextMember(command.members, "request_key"); !request_key.empty())
    origin.request_key = request_key;
  // The edit made through the live run is the run's runtime control's: its
  // audit names `runtime_control` (persistent_values.py
  // `a_live_run_owns_the_values_and_serializes_operator_edits`), not the
  // caller's label.
  auto reset = setup_.store->ResetToInitial(key, origin);
  if (auto *refused = std::get_if<TypedError>(&reset)) {
    progress_.OnEnded(command.row, std::move(*refused));
    return;
  }
  const auto &sequences = std::get<InputWrite>(reset).sequences;
  if (sequences.empty()) {
    progress_.OnEnded(command.row, std::nullopt);
  } else {
    progress_.OnStep(command.row, "publishing");
    write_waits_[command.row].insert(sequences.begin(), sequences.end());
  }
  Changed();
}

void RunOwner::EndRun(std::optional<TypedError> reason) {
  if (RunStateTerminal(state_) || state_ == RunState::kStopping || state_ == RunState::kFinalizing)
    return;
  if (reason.has_value() && !reason_.has_value())
    reason_ = std::move(reason);
  stop_requested_ = true;
  SetState(RunState::kStopping);
  // E4, OD-438: a Start held before admission (an earlier Stop's or Halt's)
  // shows not started once the run ends.
  for (auto &[node, record] : nodes_)
    if (!record.active && (record.status == "waiting" ||
                           (record.hold.has_value() && record.hold->outcome.kind == StopOutcomeKind::kHoldAdmission)))
      record.status = "idle";
  if (run_ == nullptr)
    return;
  // A Program Stop ends the run even while it is halted or paused: the tree
  // is scheduled so that the ended leaves' confirmations are taken (S2.1
  // open question 6; reported).
  run_->SetHalted(false);
  run_->SetTreeScheduled(true);
  run_->EndTree();
  Changed();
}

void RunOwner::Refuse(const std::uint64_t row, const std::string_view code, std::string message,
                      Object details) {
  progress_.OnEnded(row, Error(code, std::move(message), std::move(details)));
}

void RunOwner::Send(Pending pending, const Object &element) {
  static_cast<void>(element);
  auto sent = requests_.Send(setup_.program_run_id, pending.link, pending.request, *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    if (pending.kind == Pending::For::kFrame && pending.frame.has_value() && setup_.store != nullptr) {
      // Not sent: the frame's outcome is source loss (S2.2 `OnUnknown`).
      if (ValuePublisher *publisher = setup_.store->publisher()) {
        std::vector<PublicationFrame> next;
        static_cast<void>(publisher->OnUnknown(*pending.frame, refused->code, next));
        for (auto &frame : next)
          SendFrame(*publisher, std::move(frame));
      }
      FrameAnswered(pending.frame->sequence);
      return;
    }
    if (pending.kind == Pending::For::kResumeAttention && pending.row.has_value() &&
        resume_attention_.erase(*pending.row) == 0U)
      return;  // its Resume already ended
    if (pending.row.has_value())
      progress_.OnEnded(*pending.row, std::move(*refused));
    if (pending.keeps_route.has_value())
      ReleaseRouteIfDone(pending.node, *pending.keeps_route);
    return;
  }
  pending_.emplace(std::get<RequestRef>(sent), std::move(pending));
}

// ---------------------------------------------------------------------------
// Answers of the owner's requests.
// ---------------------------------------------------------------------------

void RunOwner::OnAnswer(const RequestRef request, const ReceiverAnswer &frame) {
  const auto *result = std::get_if<el::Result>(&frame);
  if (result == nullptr)
    return;  // accepted, facts: the result follows (R1)
  const auto found = pending_.find(request);
  if (found == pending_.end())
    return;
  Pending pending = std::move(found->second);
  pending_.erase(found);
  std::optional<TypedError> refusal;
  if (!result->ok())
    refusal = ErrorOf(std::get<el::LinkError>(result->outcome));
  switch (pending.kind) {
    case Pending::For::kAttention:
      if (refusal.has_value()) {
        retry_audits_.erase(*pending.row);
        owner_after_attention_.erase(*pending.row);
        progress_.OnEnded(*pending.row, std::move(refusal));
        return;
      }
      if (const NodeRecord *record = Node(pending.node);
          record == nullptr || !record->failure_hold.has_value() || record->attempt != pending.attempt) {
        retry_audits_.erase(*pending.row);
        owner_after_attention_.erase(*pending.row);
        Refuse(*pending.row, codes::kCycleRecoveryOfferStale, "the failure hold ended meanwhile");
        return;
      }
      if (const auto owner = owner_after_attention_.find(*pending.row); owner != owner_after_attention_.end()) {
        // An owner retry: the failed step's owner recovery now.
        Pending recovery = std::move(owner->second);
        owner_after_attention_.erase(owner);
        recovery.hold_revision = scope_.hold_revision;  // captured as it is sent
        progress_.OnStep(*pending.row, "recovering");
        const Object element = recovery.request.element;
        Send(std::move(recovery), element);
        return;
      }
      ReleaseFailureHold(pending.node, ParkedOutcome::kEnterAgain, *pending.row);
      NoteRetry(*pending.row, pending.node);
      progress_.OnEnded(*pending.row, std::nullopt);
      return;
    case Pending::For::kContinueClose: {
      // production_ports.py `_close_task`: closed only when the Kernel
      // accepted it (the outcome is nested under `result`).
      bool closed = false;
      if (!refusal.has_value() && result->ok()) {
        const CanonicalValue *nested = Member(std::get<Object>(result->outcome), "result");
        const CanonicalValue *accepted =
            nested != nullptr && nested->is_object() ? Member(nested->as_object(), "accepted") : nullptr;
        closed = accepted != nullptr && accepted->is_bool() && accepted->as_bool();
      }
      if (!closed) {
        TypedError cause = refusal.has_value() ? std::move(*refusal)
                                               : Error(codes::kCycleRecoveryActionRejected,
                                                       "the held operation is not eligible to close");
        if (pending.row.has_value())
          progress_.OnEnded(*pending.row, std::move(cause));
        else  // OD-445 (2): the resolution without a command is never silent
          Audit("held_failure_resolution_refused",
                {{"node_instance_id", Str(pending.node)}, {"code", Str(cause.code)}});
        return;
      }
      if (NodeRecord *record = Node(pending.node); record != nullptr && record->attempt == pending.attempt) {
        NoteRecoveryRetirement(record->assessment_fact, pending.request);
        Changed();  // OD-467 (h): the offer and the status follow the retirement
      }
      if (scope_.hold_revision != pending.hold_revision) {
        // A newer Stop meanwhile: nothing is released (its own Resume does).
        if (pending.row.has_value())
          Refuse(*pending.row, codes::kProgramMotionResumeIncomplete,
                 "Program motion was stopped again during Continue", {{"cleanup_accepted", CanonicalValue(true)}});
        Changed();
        return;
      }
      AdvanceContinue(std::move(pending));
      return;
    }
    case Pending::For::kContinueRelease:
      if (refusal.has_value()) {
        if (pending.row.has_value())
          progress_.OnEnded(*pending.row, std::move(refusal));
        else  // OD-445 (2): the resolution without a command is never silent
          Audit("held_failure_resolution_refused",
                {{"node_instance_id", Str(pending.node)}, {"code", Str(refusal->code)}});
        return;
      }
      AdvanceContinue(std::move(pending));
      return;
    case Pending::For::kAfterResult:
      if (pending.keeps_route.has_value())
        ReleaseRouteIfDone(pending.node, *pending.keeps_route);
      return;
    case Pending::For::kFrame:
      if (pending.frame.has_value() && setup_.store != nullptr) {
        if (ValuePublisher *publisher = setup_.store->publisher()) {
          std::vector<PublicationFrame> next;
          static_cast<void>(publisher->OnResult(*pending.frame, *result, next));
          for (auto &frame : next)
            SendFrame(*publisher, std::move(frame));
        }
        FrameAnswered(pending.frame->sequence);
      }
      return;
    case Pending::For::kResumeAttention: {
      const auto waiting = resume_attention_.find(*pending.row);
      if (waiting == resume_attention_.end())
        return;  // already refused by another check
      if (refusal.has_value()) {
        resume_attention_.erase(waiting);
        progress_.OnEnded(*pending.row, std::move(refusal));
        return;
      }
      if (--waiting->second.outstanding > 0U)
        return;
      Pending release = std::move(waiting->second.release);
      std::vector<Pending> recoveries = std::move(waiting->second.recoveries);
      resume_attention_.erase(waiting);
      RecoverThenRelease(*pending.row, std::move(recoveries), std::move(release));
      return;
    }
    case Pending::For::kSelectionRecovery: {
      const auto waiting = resume_recovery_.find(*pending.row);
      if (waiting == resume_recovery_.end())
        return;  // already refused by another recovery
      // production_ports.py `_send_operation_recovery`: `accepted: false`
      // is the owner's no-effect refusal.
      if (!refusal.has_value() && result->ok()) {
        // The Kernel's outcome is nested under `result` (kernel_client.py `recover`).
        static const Object kNoResult;
        const CanonicalValue *nested = Member(std::get<Object>(result->outcome), "result");
        const Object &value = nested != nullptr && nested->is_object() ? nested->as_object() : kNoResult;
        if (const CanonicalValue *accepted = Member(value, "accepted");
            accepted == nullptr || !accepted->is_bool() || !accepted->as_bool()) {
          const CanonicalValue *error = Member(value, "error");
          const Object empty;
          const Object &failed = error != nullptr && error->is_object() ? error->as_object() : empty;
          refusal = Error(TextMember(failed, "code").empty() ? std::string(codes::kCycleRecoveryActionRejected)
                                                             : TextMember(failed, "code"),
                          TextMember(failed, "message").empty() ? std::string("addressed owner rejected recovery")
                                                                : TextMember(failed, "message"));
        }
      }
      if (refusal.has_value()) {
        // A handover whose cleanup was partly accepted says so
        // (runtime.py `manual_handover_cleanup_incomplete`).
        if (waiting->second.handover && waiting->second.outstanding < waiting->second.total)
          refusal = Error(codes::kManualHandoverCleanupIncomplete, refusal->message,
                          {{"cleanup_accepted", CanonicalValue(true)}});
        resume_recovery_.erase(waiting);
        progress_.OnEnded(*pending.row, std::move(refusal));
        return;
      }
      // program_run_owner.py `_recover_stopped_item` (2778-2782): an accepted
      // recovery resolves the node's intervention before the release, so a
      // refused release is retried later without recovering it again.
      if (NodeRecord *record = Node(pending.node); record != nullptr && record->attempt == pending.attempt) {
        NoteRecoveryRetirement(record->assessment_fact, pending.request);
        record->hold.reset();
        record->offer_id = 0U;
        UpdateInterventionState();
        Changed();
      }
      if (--waiting->second.outstanding > 0U)
        return;
      if (waiting->second.handover) {
        resume_recovery_.erase(waiting);
        progress_.OnEnded(*pending.row, std::nullopt);  // retired; every hold stays
        return;
      }
      Pending release = std::move(waiting->second.release);
      resume_recovery_.erase(waiting);
      progress_.OnStep(*pending.row, "releasing");
      Send(std::move(release), RunElement());
      return;
    }
    case Pending::For::kHandoverRead:
      HandoverProof(*pending.row, !refusal.has_value() && result->ok() ? &std::get<Object>(result->outcome) : nullptr,
                    std::move(refusal));
      return;
    case Pending::For::kOwnerRecovery:
      OwnerRecoveryAnswered(pending, result->ok() ? &std::get<Object>(result->outcome) : nullptr,
                            std::move(refusal));
      return;
    case Pending::For::kStopGroups:
      // The Stop's facts follow on F3 (D17). Its answer itself ends a
      // failure pause's `containment_pending` (the offer's moving actions),
      // which may be the last change: the run status is published again.
      Changed();
      return;
    case Pending::For::kRelease:
    case Pending::For::kStart:
    case Pending::For::kReleaseHalt:
      // R3: the F3 with the moved hold revision precedes this result.
      if (pending.kind == Pending::For::kRelease) {
        if (!refusal.has_value()) {
          if (!pending.action.empty())
            Audit("cycle_recovery_action_applied",
                  {{"offer_id", Str(pending.offer_id)},
                   {"action_id", Str(pending.action)},
                   {"node_instance_id", Str(pending.node)},
                   {"node_attempt_id", Count(pending.attempt)},
                   {"cycle_resumed", CanonicalValue(true)}});
        } else {
          if (refusal->code == codes::kProgramMotionResumeIncomplete &&
              Member(refusal->details, "cleanup_accepted") == nullptr)
            refusal->details.emplace_back("cleanup_accepted", CanonicalValue(true));
          if (!pending.action.empty() && Member(refusal->details, "recovery_offer") == nullptr) {
            if (const auto current = FocusedOffer(); current.has_value())
              refusal->details.emplace_back("recovery_offer", CanonicalValue(current->wire));
          }
        }
      }
      if (pending.row.has_value())
        progress_.OnEnded(*pending.row, std::move(refusal));
      return;
  }
}

void RunOwner::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  const auto found = pending_.find(request);
  if (found == pending_.end())
    return;
  if (found->second.kind == Pending::For::kFrame && found->second.frame.has_value()) {
    const PublicationFrame frame = *found->second.frame;
    pending_.erase(found);
    if (setup_.store != nullptr)
      if (ValuePublisher *publisher = setup_.store->publisher()) {
        std::vector<PublicationFrame> next;
        static_cast<void>(publisher->OnUnknown(
            frame, lost.closed != nullptr ? std::string_view(lost.closed->code) : LinkConnectionLostCode(lost.link),
            next));
      }
    FrameAnswered(frame.sequence);
    return;
  }
  if (found->second.row.has_value()) {
    TypedError error = Error(lost.closed != nullptr ? std::string_view(lost.closed->code)
                                                    : LinkConnectionLostCode(lost.link),
                             "the link closed before the answer: the outcome is unknown");
    progress_.OnEnded(*found->second.row, std::move(error));
  }
  pending_.erase(found);
}

// ---------------------------------------------------------------------------
// Events (E12: the facts the Stop is recorded from, in arrival order).
// ---------------------------------------------------------------------------

void RunOwner::OnEvent(const RunEvent &event) {
  if (const auto *frame = std::get_if<LinkFrame>(&event)) {
    OnFrame(*frame);
    return;
  }
  if (const auto *lost = std::get_if<LinkLost>(&event)) {
    // OD-405: a component fault; every run ends. F3 may not come again: an
    // end that waits for it ends now.
    link_lost_ = true;
    EndRun(Error(lost->closed != nullptr ? std::string_view(lost->closed->code)
                                         : LinkConnectionLostCode(lost->link),
                 "the " + std::string(LinkName(lost->link)) + " link closed"));
    if (tree_end_.has_value() && !RunStateTerminal(state_))
      FinishRun();
  }
}

void RunOwner::OnFrame(const LinkFrame &frame) {
  if (const auto *fact = std::get_if<el::Fact>(&frame.frame)) {
    if (fact->fact == el::kFactRunScope) {
      OnRunScope(fact->value);
      return;
    }
    if (fact->fact == el::kFactRuleState) {
      OnRuleState(TextMember(fact->subject, "rule_id"), &fact->value);
      return;
    }
    if (fact->fact == el::kFactValueSourceReady) {
      // O20: the host's ready fact for this run's pending source: a new
      // baseline from the values now (the store ignores it unless pending).
      if (setup_.store != nullptr)
        setup_.store->SourceReady();
      return;
    }
    if (fact->fact == el::kFactSystemValue && setup_.store != nullptr) {
      // OD-422 (2): every F7 and every loss, once each, in arrival order.
      const std::string kind = TextMember(fact->subject, "kind");
      const CanonicalValue *target_value = Member(fact->subject, "target");
      const Object *target =
          target_value != nullptr && target_value->is_object() ? &target_value->as_object() : nullptr;
      const std::string component = target != nullptr ? TextMember(*target, "component_id") : std::string();
      if (kind == "active_tcp" && !component.empty()) {
        // S1.6 F7 (execution_host_surface.cpp EngineFactSystemValues):
        // subject {kind, target {component_id}}, value {entry {target
        // {component_id, command_target_id}, frame} | null,
        // registration_generation, sequence}; the key is the entry's target
        // (active_tcp_mirror.py). A null entry makes the robot's last
        // written key unavailable.
        // runtime.py `_write_store_active_tcp` (3848-3853): the robot's
        // entry (or null) under each of its Binding command targets.
        std::optional<CanonicalValue> entry;
        if (const CanonicalValue *e = Member(fact->value, "entry"); e != nullptr && e->is_object())
          entry = *e;
        if (const auto roles = setup_.active_tcp_roles.find(component); roles != setup_.active_tcp_roles.end())
          for (const auto &command_target : roles->second) {
            bool declared = false;
            static_cast<void>(setup_.store->WriteActiveTcp(component, command_target, entry, declared));
          }
      } else if (kind == "grasp_lost" && !component.empty()) {
        // S1.6 F7: subject {kind, target {component_id, command_target_id}},
        // value {object, sequence (the loss event)}. The Program key comes
        // from the captured binding (D38; the host no longer carries the
        // runner's `set_key`); each loss once (OD-422 (2)).
        const std::string target_id = TextMember(*target, "command_target_id");
        const auto key = setup_.grasp_lost_keys.find(component + "/" + target_id);
        const CanonicalValue *sequence = Member(fact->value, "sequence");
        const std::string event = component + "/" + target_id + "#" +
                                  (sequence != nullptr ? content_identity::canonical_json(*sequence) : std::string());
        if (key != setup_.grasp_lost_keys.end() && mirrored_.insert(event).second) {
          WriteOrigin origin;
          origin.value_source = "grasp_lost";
          origin.program_run_id = setup_.program_run_id;
          const auto wrote = setup_.store->WriteInput(key->second, CanonicalValue(true), origin);
          if (const auto *refused = std::get_if<TypedError>(&wrote); refused != nullptr && setup_.log != nullptr)
            setup_.log->Line(core::LogSeverity::kWarning, refused->code,
                             "grasp-lost key " + key->second + " could not be written: " + refused->message);
        }
      }
      return;
    }
    const auto request = NamedRequestId(frame.frame);
    if (fact->fact == el::kFactOperationAssessment && request.has_value()) {
      const RequestRef ref{frame.link, *request};
      if (const auto node = NodeOfRequest(ref)) {
        NodeRecord &record = *Node(*node);
        record.assessment_fact = fact->value;
        if (const CanonicalValue *ra = Member(fact->value, "recovery_assessment"); ra != nullptr && ra->is_object()) {
          const CanonicalValue *avail = Member(ra->as_object(), "observed_state_available");
          if (avail != nullptr && avail->is_bool() && avail->as_bool())
            record.had_observed_state = true;
          // Match kernel_client.py's exact recovery projection. F4 carries
          // the revision and recovery participants outside the assessment.
          Object assessment = ra->as_object();
          const CanonicalValue *operation = Member(fact->value, "operation");
          const CanonicalValue *revision = operation != nullptr && operation->is_object()
                                              ? Member(operation->as_object(), "operation_revision")
                                              : nullptr;
          const CanonicalValue *participants = Member(fact->value, "recovery_participants");
          std::erase_if(assessment, [](const auto &member) {
            return member.first == "operation_revision" || member.first == "participants";
          });
          if (revision != nullptr && revision->is_number())
            assessment.emplace_back("operation_revision", *revision);
          if (participants != nullptr && participants->is_array())
            assessment.emplace_back("participants", *participants);
          for (auto &[name, member] : *record.assessment_fact)
            if (name == "recovery_assessment")
              member = CanonicalValue(std::move(assessment));
        }
        if (record.phase == RequestPhase::kSent)
          record.phase = RequestPhase::kAnswered;
      }
      RecordStops();
      WakeWaiting();
      Changed();
    }
    return;
  }
  const auto request = NamedRequestId(frame.frame);
  if (!request.has_value())
    return;
  const RequestRef ref{frame.link, *request};
  const auto node = NodeOfRequest(ref);
  if (!node.has_value())
    return;
  NodeRecord &record = *Node(*node);
  if (const auto *accepted = std::get_if<el::Accepted>(&frame.frame)) {
    // O4 with spec 260: the request's first answer carries its input
    // script's acknowledged START.
    if (const CanonicalValue *start = Member(accepted->value, "mock_simulation"))
      RecordMockStart(*node, record, *start);
    record.phase = RequestPhase::kAnswered;
    return;
  }
  const auto &result = std::get<el::Result>(frame.frame);
  if (!result.ok()) {
    const auto &error = std::get<el::LinkError>(result.outcome);
    // O4 with spec 260: a request refused after its input script's START
    // was acknowledged carries that START in its details.
    if (const CanonicalValue *start = Member(error.details, "mock_simulation"))
      RecordMockStart(*node, record, *start);
    // The Stop's fence held the Start before admission (B's held
    // preparation): held before admission while the Stop holds the node.
    // An ending run (a Program Stop, Reset) records nothing for it: not
    // started, as if it never ran (E4, OD-438).
    if ((error.code == codes::kProgramNodeStopFenceActive ||
         error.code == codes::kProgramRunStopFenceActive) &&
        scope_.held_nodes.contains(*node) && !record.recorded_without_event && !RunEnding()) {
      record.recorded_without_event = true;
      Record(*node, record, HeldBeforeAdmission(scope_.hold_revision, error.message));
      WakeWaiting();  // OD-447: the node is no longer stopping
    }
    return;
  }
  {
    record.result_value = std::get<Object>(result.outcome);
    // O4 with spec 260: a request answered without an acceptance carries its
    // input script's acknowledged START on its result.
    if (const CanonicalValue *start = Member(*record.result_value, "mock_simulation"))
      RecordMockStart(*node, record, *start);
    const std::string outcome = TextMember(*record.result_value, "outcome");
    if (outcome == "not_started" || outcome == "held_before_admission") {
      // A Start the element held before admission while the Stop holds the
      // node (B's held preparation, `OwnerInvocationHeldError`).
      if (scope_.held_nodes.contains(*node) && !record.recorded_without_event && !RunEnding()) {
        record.recorded_without_event = true;
        Record(*node, record, HeldBeforeAdmission(scope_.hold_revision));
        WakeWaiting();  // OD-447: the node is no longer stopping
      }
      return;
    }
    record.phase = RequestPhase::kAnswered;
  }
  // A pneumatic command's result ends its `stopping` (no Kernel facts
  // follow it); a halted tree takes a result only at Execute, so it is shown
  // now (SucceededWhileHalted).
  const bool shown = record.command == "gripper_command" || (run_ != nullptr && run_->halted());
  RecordStops();
  WakeWaiting();  // OD-447: a stop recorded from the result ends `stopping`
  if (shown)
    Changed();
}

void RunOwner::OnRunScope(const Object &value) {
  const auto scope = StopScopeFromFact(value, setup_.node_ids);
  // The Halt's cause (kind, source label) before this fact (S2.8).
  const auto halt_cause = [this] {
    return run_hold_.has_value() ? std::pair{TextMember(*run_hold_, "frozen_kind"),
                                             TextMember(*run_hold_, "frozen_source_label")}
                                 : std::pair<std::string, std::string>{};
  };
  const auto cause_before = halt_cause();
  std::string frozen = "none";
  if (const CanonicalValue *hold = Member(value, "program_run_hold"); hold != nullptr && hold->is_object()) {
    frozen = TextMember(hold->as_object(), "frozen");
    run_hold_ = hold->as_object();
  }
  if (frozen.empty())
    frozen = "none";
  const bool holds_moved = scope.has_value() && *scope != scope_;
  const auto hold_revision_before = scope_.hold_revision;
  if (scope.has_value()) {
    if (!has_initial_scope_) {
      initial_ready_nodes_ = scope->ready_nodes;
      has_initial_scope_ = true;
    }
    scope_ = *scope;
  }
  // OD-455: a Stop or Halt that touches the run (a new freeze, or a hold of
  // its nodes moved) saves the flight recorder, once per Stop event (F3's
  // `last_stop_event_id`), before the run reacts (a Program Stop may end
  // it in this fact).
  if (const auto stop_event = CountMember(value, "last_stop_event_id");
      setup_.history != nullptr && !RunStateTerminal(state_) && stop_event.has_value() && *stop_event >= 1U &&
      stop_event != flight_recorder_stop_event_ &&
      ((frozen != frozen_ && frozen != "none") ||
       (holds_moved && (frozen != "none" || !scope_.held_nodes.empty())))) {
    flight_recorder_stop_event_ = stop_event;
    setup_.history->SaveFlightRecorder(
        setup_.program_run_id,
        FlightRecorderTrigger{frozen == "halt" ? "halt" : "stop", std::nullopt, std::nullopt, *stop_event, std::nullopt});
  }
  if (const CanonicalValue *fact = Member(value, "scope"); fact != nullptr && fact->is_object())
    scope_fact_ = fact->as_object();
  UpdateHeldClock();
  // Once the run is ending (a Program Stop, finalizing, ended), a freeze fact
  // changes nothing (test_program_run_owner.py
  // `facts_change_nothing_while_the_run_is_ending`; S2.8).
  const bool ending =
      RunStateTerminal(state_) || state_ == RunState::kStopping || state_ == RunState::kFinalizing;
  if (frozen != frozen_ && !ending) {
    const std::string before = frozen_;
    frozen_ = frozen;
    if (frozen == "program_end") {
      EndRun(std::nullopt);  // a Program Stop: the run ends stopped, no fault
    } else if (frozen == "halt") {
      if (run_ != nullptr)
        run_->SetHalted(true);
      SetState(scope_.stopping_nodes.empty() ? RunState::kHalted : RunState::kHalting);
      SendMockPause();
    } else if (before == "halt") {
      if (run_ != nullptr) {
        run_->SetHalted(false);
        if (dormant_)
          run_->SetTreeScheduled(false);
      }
      SendMockPause();
      SetState(RunState::kRunning);
    }
  } else if (!ending && frozen_ == "halt") {
    const auto revision_before = revision_;
    if (state_ == RunState::kHalting && scope_.stopping_nodes.empty())
      SetState(RunState::kHalted);
    // The same freeze with a new cause or a newer Halt (a new hold
    // revision) is republished at a new run revision, once: a pending
    // Execute naming the earlier one is stale
    // (`a_halt_without_a_freezing_kind_publishes_no_cause`,
    // `a_newer_freeze_of_a_halted_run_raises_its_run_revision`; S2.8).
    if (revision_ == revision_before && (state_ == RunState::kHalting || state_ == RunState::kHalted) &&
        (halt_cause() != cause_before || scope_.hold_revision != hold_revision_before))
      ++revision_;
  }
  RecordStops();
  if (holds_moved && run_ != nullptr)
    run_->HoldsChanged();
  if (holds_moved)
    SendMockPause();  // a changed held mask (`the_held_mask_is_every_node_...`)
  WakeWaiting();
  // program_run_owner.py 3542 (`_set_runner_failure`): a Halt's or a Program
  // Stop's Stop that faulted a node fails the run's Stop (the runner's plain
  // reason code, test_program_run_owner.py 1733, 7638).
  if (!scope_.faulted_nodes.empty() && !reason_.has_value() &&
      (frozen_ == "halt" || frozen_ == "program_end" || state_ == RunState::kStopping))
    reason_ = Error("program_run_stop_failed", "Kernel Program-run scope is unknown");
  UpdateInterventionState();
  // program_run_owner.py `_advance_once`: a changed Stop observation (held,
  // stopping, settled, faulted) of a running run moves its revision once;
  // the same fact again changes nothing.
  if (holds_moved && (state_ == RunState::kRunning || state_ == RunState::kInterventionRequired))
    ++revision_;
  // A Program Stop's end waits while F3 still shows a node stopping.
  if (tree_end_.has_value() && !RunStateTerminal(state_) && !EndWaitsForStop())
    FinishRun();
  Changed();
}

void RunOwner::UpdateInterventionState() {
  if (RunStateTerminal(state_) || state_ == RunState::kStopping || state_ == RunState::kFinalizing ||
      frozen_ == "halt")
    return;
  // A failure hold or a recorded intervention (its offer); a node the scope
  // merely holds (ready, or completed while held) is none.
  const bool intervention = failure_paused_ || std::any_of(nodes_.begin(), nodes_.end(), [](const auto &entry) {
                              return entry.second.offer_id != 0U;
                            });
  SetState(intervention ? RunState::kInterventionRequired : RunState::kRunning);
}

NodeStopFacts RunOwner::FactsOf(const std::string &node, const NodeRecord &record) const {
  NodeStopFacts facts;
  facts.node_instance_id = node;
  facts.request_phase = record.phase;
  if (record.request.has_value())
    facts.snapshot = OperationSnapshotFromFacts(
        record.request->request_id, record.assessment_fact ? &*record.assessment_fact : nullptr,
        record.result_value ? &*record.result_value : nullptr);
  return facts;
}

bool RunOwner::InterruptParticipantsStopping(const NodeRecord &record) const {
  // B InterruptMotionTaskAdapter._take_stop_outcome: an interrupt motion
  // records only once its participants' stops ended (the operation's
  // `participants[].state`, F4 or the result).
  const Object *operation = nullptr;
  if (record.result_value.has_value())
    if (const CanonicalValue *value = Member(*record.result_value, "operation"); value != nullptr && value->is_object())
      operation = &value->as_object();
  if (operation == nullptr && record.assessment_fact.has_value())
    if (const CanonicalValue *value = Member(*record.assessment_fact, "operation"); value != nullptr && value->is_object())
      operation = &value->as_object();
  if (operation == nullptr)
    return true;
  const CanonicalValue *participants = Member(*operation, "participants");
  if (participants == nullptr || !participants->is_array())
    return false;
  for (const auto &participant : participants->as_array())
    if (participant.is_object()) {
      const std::string state = TextMember(participant.as_object(), "state");
      if (state == "queued" || state == "planning" || state == "dispatching" || state == "executing" ||
          state == "stopping")
        return true;
    }
  return false;
}

void RunOwner::RecordStops() {
  for (auto &[node, record] : nodes_) {
    if (!record.request.has_value() || record.cancelled)
      continue;  // D4/E4: a node the tree ended shows only its result
    const NodeStopFacts facts = FactsOf(node, record);
    // An ended node is judged too while its interruption is not recorded:
    // its F4 usually follows the result that ended it (its route is kept).
    if (!record.active &&
        (record.hold.has_value() || record.fail_recorded || !facts.snapshot.has_value() ||
         facts.snapshot->state != OperationState::kInterrupted))
      continue;
    const bool held = scope_.held_nodes.contains(node);
    const bool stopped = facts.snapshot.has_value() &&
                         (facts.snapshot->state == OperationState::kInterrupted ||
                          facts.snapshot->authored_failure_policy_parameter ==
                              std::optional<std::string>(kOperatorStopPolicy));
    if (!held && !stopped)
      continue;  // Not held, and not ended by a Stop: the node's own path.
    // B `_settle` (test_motion_automatic_retry.py `a_failure_arriving_
    // before_its_assessment_settles_waits_read_only`): an interrupted
    // operation is judged once its recovery assessment (F4) is known; its
    // arrival runs this again.
    if (facts.snapshot.has_value() && facts.snapshot->state == OperationState::kInterrupted &&
        facts.snapshot->resident != std::optional<bool>(false) &&
        !facts.snapshot->assessment.has_value())
      continue;
    StopOutcome outcome = ClassifyStopOutcome(facts, nullptr, scope_);
    if (outcome.kind == StopOutcomeKind::kNone)
      continue;
    if (outcome.kind == StopOutcomeKind::kHoldAdmission && RunEnding())
      continue;  // E4, OD-438: not started, as if it never ran
    if (setup_.leaves.at(node).interrupt_motion && InterruptParticipantsStopping(record))
      continue;  // undecided until its participants' stops ended
    const std::int64_t event =
        facts.snapshot.has_value() && facts.snapshot->stop_event_id.has_value()
            ? *facts.snapshot->stop_event_id
            : -1;
    if (record.recorded_events.contains(event))
      continue;  // E12: once
    record.recorded_events.insert(event);
    Record(node, record, std::move(outcome));
  }
}

void RunOwner::Record(const std::string &node, NodeRecord &record, StopOutcome outcome) {
  RecordedStop recorded;
  recorded.node_instance_id = node;
  recorded.node_attempt_id = record.attempt;
  if (outcome.snapshot.has_value())
    recorded.stop_event_id = outcome.snapshot->stop_event_id;
  recorded.outcome = std::move(outcome);
  const StopOutcomeKind kind = recorded.outcome.kind;
  if (kind == StopOutcomeKind::kFail) {
    record.fail_recorded = true;
    record.status = "failed";
  } else {
    record.hold = recorded;
    record.status = "held";
    if (kind == StopOutcomeKind::kHoldIntervention) {
      record.offer_id = next_offer_++;
      record.offer_revision = 1U;
    }
  }
  recorded_.push_back(std::move(recorded));
  ++revision_;
  if (kind == StopOutcomeKind::kFail && run_ != nullptr)
    run_->HoldsChanged();  // a failed node is not held: its branch goes on
  UpdateInterventionState();
  Changed();
}

void RunOwner::WakeWaiting() {
  if (waiting_.empty())
    return;
  std::vector<WaitingCommand> waiting;
  waiting.swap(waiting_);
  for (auto &row : waiting) {
    bool due = row.hold_revision != scope_.hold_revision;
    if (!due) {
      due = true;
      for (const auto &group : SelectedGroups(row.command.members, setup_.groups))
        if (GroupSettling(group).has_value())
          due = false;
    }
    if (due)
      Apply(std::move(row.command));
    else
      waiting_.push_back(std::move(row));
  }
}

// ---------------------------------------------------------------------------
// The tree.
// ---------------------------------------------------------------------------

void RunOwner::OnLeafEntered(const NodeAttempt &attempt) {
  NodeRecord *record = Node(attempt.node_instance_id);
  if (record == nullptr)
    return;
  // production_ports.py `start` (5266-5276) with `_settle_run_pause`
  // (5176-5214): the run's first Mock START sends the run's pause state
  // first; a run that never starts a script makes no Mock call (5260). The
  // run owner is told of the entry before the leaf sends its request (run.cpp
  // EnterLeaf), so the pause precedes the START on the link; the host serves
  // both on arrival, in that order.
  if (setup_.mock_lane && !mock_started_)
    if (const auto leaf = setup_.leaves.find(attempt.node_instance_id);
        leaf != setup_.leaves.end() && leaf->second.mock_script) {
      mock_started_ = true;
      SendMockPause();
    }
  if (record->request.has_value()) {
    request_nodes_.erase(*record->request);
    // The earlier attempt's route (kept for a hold's pushed assessment, C)
    // ends unless its bookkeeping still runs.
    ReleaseRouteIfDone(attempt.node_instance_id, *record->request);
  }
  // S2.8 step 1: the held attempt's History record, now that its hold ended
  // by the node's next attempt: `stopped`, no error, as the runner's
  // `_NodeAttemptHistory.begin` closed it (program_runtime.py:350-356); a
  // Start held before admission `not_started` with its cause (OD-440).
  if (record->held_attempt.has_value()) {
    const NodeRecord::HeldAttempt &held = *record->held_attempt;
    if (held.not_started.has_value())
      RecordAttempt(held.attempt, LeafEnd::kNotStarted, &*held.not_started, *record);
    else
      RecordAttempt(held.attempt, LeafEnd::kEnded, nullptr, *record);
  }
  const bool had_offer = record->offer_id != 0U;
  *record = NodeRecord{};
  record->attempt = attempt.node_attempt_id;
  record->active = true;
  record->status = "running";
  if (had_offer)
    UpdateInterventionState();  // its recorded intervention ended with the hold
  if (setup_.history != nullptr)
    setup_.history->AttemptStarted(attempt);
  {
    // Model §2.4: the walk starts at each branch's executing leaf, whatever
    // its kind.
    executing_leaves_.push_back(attempt.node_instance_id);
    UpdateLookAhead();
  }
  Changed();
}

void RunOwner::OnRequestSent(const NodeAttempt &attempt, const RequestRef request,
                             const std::string_view command, const Object &element) {
  NodeRecord *record = Node(attempt.node_instance_id);
  if (record == nullptr || record->attempt != attempt.node_attempt_id)
    return;
  if (command == "cancel") {
    record->cancelled = true;
    return;
  }
  // The node's own request (its first, or a fresh one of the same command:
  // an automatic retry, a watch registered again after a Halt); a cancel or
  // a release is not.
  if (record->phase != RequestPhase::kNone && command != record->command)
    return;
  if (record->request.has_value()) {
    request_nodes_.erase(*record->request);
    ReleaseRouteIfDone(attempt.node_instance_id, *record->request);
  }
  record->request = request;
  record->command = std::string(command);
  if (const auto leaf = setup_.leaves.find(attempt.node_instance_id);
      leaf != setup_.leaves.end() && leaf->second.mock_script)
    mock_started_ = true;
  record->element = element;
  record->phase = RequestPhase::kSent;
  record->cancelled = false;
  record->assessment_fact.reset();
  record->result_value.reset();
  request_nodes_[request] = attempt.node_instance_id;
}

void RunOwner::OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end,
                              const bool ended_by_parent, const NodeFailure *failure) {
  NodeRecord *record = Node(attempt.node_instance_id);
  if (record == nullptr || record->attempt != attempt.node_attempt_id)
    return;
  const OwnedLeaf &leaf = setup_.leaves.at(attempt.node_instance_id);
  // Contract §5.2 row 3: a pneumatic command (no Kernel operation, so no
  // recorded hold) that a hold of its node ended is held like a recorded
  // hold: `held`, its attempt `stopped` when it runs again (OD-448).
  const bool pneumatic_held = !ended_by_parent && end == LeafEnd::kInterrupted &&
                              PneumaticHeld(attempt.node_instance_id, *record);
  record->active = false;
  // The latest node failure: a failed tree's terminal failure (the run's
  // reason, program_runtime.py `terminal_failure`). An interruption that is
  // no hold is the node's failure too (run.cpp FinishLeaf): the tree takes
  // it as one, with its cause (the Program's own Stop, OD-373).
  {
    NodeSpec own;
    own.node_instance_id = attempt.node_instance_id;
    const bool unheld_interruption =
        (end == LeafEnd::kInterrupted || end == LeafEnd::kStoppedByEarlierFailure) && !Held(own);
    if (failure != nullptr && !ended_by_parent && (end == LeafEnd::kFailed || unheld_interruption))
      last_failure_ = std::pair<std::string, NodeFailure>{attempt.node_instance_id, *failure};
  }
  static_cast<void>(leaf);
  {
    std::erase(executing_leaves_, attempt.node_instance_id);
    UpdateLookAhead();
  }
  // S2.8 step 1: an attempt a Stop holds is recorded once its hold ends
  // (OnLeafEntered, OnTreeFinished), with the outcome and the time the hold
  // ends in, as the runner's attempt runs through its hold. A Start held
  // before admission likewise: `not_started` with its cause when the hold
  // ends (its next attempt, the run's end), at once when the tree ended it
  // (OD-440).
  if (end == LeafEnd::kNotStarted) {
    NodeFailure cause = failure != nullptr
                            ? *failure
                            : Error(codes::kProgramNodeStopFenceActive, "held before admission");
    // The Stop that held it: the hold revision its fence answered in.
    const std::optional<std::uint64_t> hold_revision =
        record->hold.has_value() && record->hold->outcome.kind == StopOutcomeKind::kHoldAdmission
            ? record->hold->outcome.hold_revision
            : scope_.hold_revision;
    if ((cause.code == codes::kProgramNodeStopFenceActive || cause.code == codes::kProgramRunStopFenceActive) &&
        hold_revision.has_value() && Member(cause.details, "hold_revision") == nullptr)
      cause.details.emplace_back("hold_revision", Count(*hold_revision));
    if (ended_by_parent || RunEnding())
      RecordAttempt(attempt, end, &cause, *record);
    else
      record->held_attempt = NodeRecord::HeldAttempt{attempt, std::move(cause)};
  } else if (!ended_by_parent && (record->hold.has_value() || pneumatic_held) &&
             (end == LeafEnd::kInterrupted || end == LeafEnd::kStoppedByEarlierFailure)) {
    record->held_attempt = NodeRecord::HeldAttempt{attempt, std::nullopt};
  } else if (ended_by_parent && (end == LeafEnd::kInterrupted || end == LeafEnd::kEnded)) {
    // Ended by the tree (a Program Stop, a Reset, its parent): the runner's
    // `terminate` records the one reason for every such interruption
    // (nodes/interruption.py `_record_interruption`, NODE_INTERRUPTED_REASON),
    // for every node kind: one ended in place (a timer, a dwell, a value
    // wait, a question; nothing sent or nothing to cancel) too (OD-448).
    RecordAttempt(attempt, LeafEnd::kInterrupted, &ProgramNodeInterrupted(), *record);
  } else {
    RecordAttempt(attempt, end, failure, *record);
  }
  // An interruption that is no hold is the node's failure (S2.3, run.cpp
  // FinishLeaf): it takes the failure pause like any failure (R4).
  NodeSpec spec;
  spec.node_instance_id = attempt.node_instance_id;
  const bool interrupted = end == LeafEnd::kInterrupted || end == LeafEnd::kStoppedByEarlierFailure;
  if (interrupted && !ended_by_parent && !Held(spec) && failure != nullptr &&
      leaf.recovery_policy == RecoveryPolicy::kPauseForOperator && state_ != RunState::kStopping &&
      state_ != RunState::kFinalizing) {
    record->status = "failed";
    EnterFailurePause(attempt.node_instance_id, *failure);
    Changed();
    return;
  }
  switch (end) {
    case LeafEnd::kSucceeded:
      record->status = "succeeded";
      break;
    case LeafEnd::kFailed:
      record->status = "failed";
      // A preempted (superseded, refused by priority) node is neither held
      // nor retried (`a_preempted_node_under_an_intervention_policy_is_
      // neither_held_nor_retried`): its `preempted_result` decides.
      if (!ended_by_parent && failure != nullptr &&
          leaf.recovery_policy == RecoveryPolicy::kPauseForOperator &&
          failure->code != codes::kMotionPreempted && failure->code != codes::kMotionSuperseded &&
          failure->code != codes::kRefusedByPriority &&
          state_ != RunState::kStopping && state_ != RunState::kFinalizing) {
        EnterFailurePause(attempt.node_instance_id, *failure);
      }
      break;
    case LeafEnd::kNotStarted:
      // E4, OD-438: an ending run shows it not started; otherwise it waits
      // for its groups' release (R21).
      record->status = RunEnding() ? "idle" : "waiting";
      if (failure != nullptr && failure->code == codes::kSimulationNotPlaying) {
        // R21: an operator Stop of the node's groups, not a failure.
        StopGroups(leaf.groups, "simulation_not_playing", attempt.node_instance_id);
      }
      break;
    case LeafEnd::kInterrupted:
    case LeafEnd::kStoppedByEarlierFailure:
      record->status = record->hold.has_value() || pneumatic_held ? "held"
                       : record->fail_recorded                    ? "failed"
                                                                  : "stopped";
      break;
    case LeafEnd::kEnded:
      record->status = "stopped";
      break;
  }
  // C: a request sent with `facts_follow_result` stays routed only while
  // its bookkeeping runs or a recorded hold (an operator Stop's, or a
  // failure pause's: its offer follows the pushed assessment) waits for its
  // pushed assessment (OD-396); otherwise its route ends with the node.
  // An interrupted operation still waiting for its assessment keeps its
  // route too: the F4 that records its Stop follows the result.
  bool awaiting_assessment = false;
  if (record->request.has_value()) {
    const NodeStopFacts facts = FactsOf(attempt.node_instance_id, *record);
    awaiting_assessment = facts.snapshot.has_value() && facts.snapshot->state == OperationState::kInterrupted &&
                          facts.snapshot->resident != std::optional<bool>(false) &&
                          (!facts.snapshot->assessment.has_value() || AssessmentPending(&*facts.snapshot->assessment));
  }
  if (record->request.has_value() && !record->hold.has_value() && !record->failure_hold.has_value() &&
      !awaiting_assessment)
    ReleaseRouteIfDone(attempt.node_instance_id, *record->request);
  WakeWaiting();  // OD-447: an ended node is no longer stopping
  Changed();
}

void RunOwner::RecordAttempt(const NodeAttempt &attempt, const LeafEnd end,
                             const NodeFailure *failure, const NodeRecord &record) const {
  // runtime.py `_attempt_result` and `_NodeAttemptHistory._close`, with v3's
  // members (contract §7): one entry per attempt, at its end.
  if (setup_.history == nullptr)
    return;
  // program_runtime.py `_SCENE_OPERATIONS`.
  static const std::map<std::string, std::string, std::less<>> kSceneOperations{
      {"scene.add_object", "add_object"},
      {"scene.upsert_object", "upsert_object"},
      {"scene.remove_object", "remove_object"},
      {"scene.update_object_pose", "update_object_pose"},
      {"scene.attach_carried_object", "attach_carried_object"},
      {"scene.detach_carried_object", "detach_carried_object_at_current_pose"},
  };
  const OwnedLeaf &leaf = setup_.leaves.at(attempt.node_instance_id);
  AttemptRecordFacts facts;
  facts.attempt = attempt;
  facts.node_id = leaf.node_id;
  const auto error = [failure](const std::string_view fallback) {
    if (failure != nullptr)
      return *failure;
    TypedError typed;
    typed.code = std::string(fallback);
    return typed;
  };
  // program_runtime.py `_attempt_result` (310-312): a preempted attempt
  // (preempted, superseded, refused by priority) is `preempted` whatever
  // literal result its `preempted_result` gave the tree; checked first.
  const auto preemption = [](const std::string_view what) {
    return what == "preempted" || what == "superseded" || what == "refused_by_priority" ||
           what == codes::kMotionPreempted || what == codes::kMotionSuperseded || what == codes::kRefusedByPriority;
  };
  const bool preempted =
      (end == LeafEnd::kSucceeded || end == LeafEnd::kFailed) &&
      ((record.result_value.has_value() && preemption(TextMember(*record.result_value, "outcome"))) ||
       (failure != nullptr && preemption(failure->code)));
  switch (preempted ? LeafEnd::kSucceeded : end) {
    case LeafEnd::kSucceeded:
      facts.outcome = preempted ? "preempted" : "succeeded";
      break;
    case LeafEnd::kFailed:
      facts.outcome = "failed";
      facts.error = error(codes::kProgramNodeFailed);
      break;
    case LeafEnd::kInterrupted:
      facts.outcome = "interrupted";
      facts.error = error(codes::kComponentActionInterruptedByStop);
      break;
    case LeafEnd::kStoppedByEarlierFailure: {
      facts.outcome = "stopped_by_earlier_failure";
      // The node's reason names the causing node (node_actions.cpp).
      const CanonicalValue *caused = failure != nullptr ? Member(failure->details, "caused_by") : nullptr;
      NodeAttempt cause;
      cause.program_run_id = attempt.program_run_id;
      if (caused != nullptr && caused->is_object()) {
        cause.node_instance_id = TextMember(caused->as_object(), "node_instance_id");
        if (const CanonicalValue *id = Member(caused->as_object(), "node_attempt_id");
            id != nullptr && id->is_number() && id->as_number() >= 1.0)
          cause.node_attempt_id = static_cast<std::uint64_t>(id->as_number());
      }
      facts.caused_by = std::move(cause);
      break;
    }
    case LeafEnd::kNotStarted:
      // OD-440: held before admission, with its cause.
      facts.outcome = "not_started";
      facts.error = error(codes::kProgramNodeStopFenceActive);
      break;
    case LeafEnd::kEnded:
      facts.outcome = "stopped";
      break;
  }
  if (record.result_value.has_value()) {
    const std::string ended_by = TextMember(*record.result_value, "ended_by");
    if (ended_by == "target" || ended_by == "commit" || ended_by == "condition" ||
        ended_by == "end_reached")
      facts.ended_by = ended_by;
    if (const CanonicalValue *triggers = Member(*record.result_value, "triggers");
        triggers != nullptr && !triggers->is_null())
      facts.triggers = *triggers;
  }
  if (const auto operation = kSceneOperations.find(leaf.node_id); operation != kSceneOperations.end())
    facts.scene_operation = operation->second;
  setup_.history->AttemptFinished(std::move(facts), leaf.counted_in_history);
}

void RunOwner::EnterFailurePause(const std::string &node, const NodeFailure &failure) {
  NodeRecord &record = *Node(node);
  record.failure_hold = failure;
  record.status = "held";
  record.offer_id = next_offer_++;
  record.offer_revision = 1U;
  failure_paused_ = true;
  dormant_ = true;
  // OD-455: the failure pause saves the flight recorder (the failed attempt
  // is its last).
  if (setup_.history != nullptr)
    setup_.history->SaveFlightRecorder(setup_.program_run_id,
                                       FlightRecorderTrigger{"failure_pause", node, record.attempt, std::nullopt,
                                                             failure.code.empty() ? std::nullopt
                                                                                  : std::optional(failure.code)});
  // R4: the tree dormant, the Program clock standing still. Each failure of
  // the same turn still takes its own pause (run.cpp Tick: the branches that
  // take results are stepped; R4, OD-411 (7); O18, OD-414 (2)).
  if (run_ != nullptr)
    run_->SetTreeScheduled(false);
  SetState(RunState::kInterventionRequired);
  // R4, O18: the groups of its intervention_stop_scope are stopped; the
  // element discards their prepared and armed motions as any Stop does. One
  // Stop for the round's holds, at its end (PauseStop): each Stop is a Stop
  // event, as in the runner.
  pause_stops_.push_back(node);
  ++revision_;
  // The held operation's own failure row, with the run revision the
  // operator sees.
  if (auto row = OperationFailureRow(node, record)) {
    row->emplace_back("operator_facing_run_revision", Count(revision_));
    operation_failures_[node] = std::move(*row);
  }
}

std::optional<Object> RunOwner::OperationFailureRow(const std::string &node, const NodeRecord &record) const {
  // program_runtime.py `operation_failure` with v2_owner.py
  // `_note_operation_failure`: the node's operation's own failure facts and
  // the assessment's recovery class; none when the Kernel facts are
  // incomplete or no operation failed.
  if (!record.request.has_value())
    return std::nullopt;
  const auto snapshot = OperationSnapshotFromFacts(record.request->request_id,
                                                   record.assessment_fact ? &*record.assessment_fact : nullptr,
                                                   record.result_value ? &*record.result_value : nullptr);
  if (!snapshot.has_value() || !snapshot->operation_failure.has_value() || !snapshot->assessment.has_value() ||
      TextMember(*snapshot->assessment, "recovery_class").empty())
    return std::nullopt;
  const CanonicalValue *operation = Member(*snapshot->operation_failure, "operation");
  if (operation == nullptr || !operation->is_object() ||
      CountMember(operation->as_object(), "operation_id").value_or(0U) == 0U)
    return std::nullopt;
  Object row{{"node_instance_id", Str(node)}, {"node_attempt_id", Count(record.attempt)}};
  row.insert(row.end(), snapshot->operation_failure->begin(), snapshot->operation_failure->end());
  row.emplace_back("recovery_class", Str(TextMember(*snapshot->assessment, "recovery_class")));
  return row;
}

void RunOwner::StopGroups(const std::vector<std::string> &groups, const std::string_view reason,
                          const std::string &node) {
  if (groups.empty())
    return;
  CanonicalValue::Array ids;
  for (const auto &group : groups)
    ids.push_back(Str(group));
  Pending pending;
  pending.kind = Pending::For::kStopGroups;
  pending.node = node;
  // The reason stays local (the Kernel's record names the kind). A node's
  // own Stop of its groups names that node as `stopped_by`
  // (program_run_owner.py `stop_selection`); the failure pause's Stop names
  // none, as the runner's `stop_motion` over `_failure_pause_stop_groups`.
  const NodeRecord *record = Node(node);
  Object extra;
  if (reason != "failure_pause")
    extra.emplace_back("stopped_by_node_instance_id", Str(node));
  pending.request = OutgoingRequest{
      RunElement(), "stop_program_selection",
      {{"request", SelectionRequest(setup_.program_run_id, std::move(ids),
                                    OwnKey(setup_.program_run_id, record != nullptr ? record->attempt : 1U,
                                           KeyPhase::kProgramControl, 8U),
                                    std::move(extra))}},
      false};
  Send(std::move(pending), RunElement());
}

void RunOwner::OnHeldResultEnded(const NodeSpec &node) {
  // OD-442, OD-445: the branch's parent decided without this failure (a
  // Parallel another failure ended): the node stays failed, its hold, offer
  // and operation-failure row end. A run that ends (a Program Stop, Reset;
  // OD-445 (3)) settles the rest itself. Otherwise the hold is resolved as
  // Continue with `failed` resolves it (2): its failed operation is closed,
  // then only its own groups are released; the tree has already moved on.
  const std::string &id = node.node_instance_id;
  NodeRecord *record = Node(id);
  if (record == nullptr || !record->failure_hold.has_value())
    return;
  const bool resolve = !RunEnding();
  Pending close;
  bool closes = false;
  if (resolve) {
    close.kind = Pending::For::kContinueClose;
    close.node = id;
    close.attempt = record->attempt;
    close.hold_revision = scope_.hold_revision;
    close.continue_releases = FailureReleaseRequests(id, record->attempt, FailureHoldRelease(id));
    if (const auto offer = OfferOf(id, *record))
      if (auto closing = FailureCloseRequest(
              *offer, *record, OwnKey(setup_.program_run_id, record->attempt, KeyPhase::kProgramClose, 9U));
          closing.request.has_value()) {
        close.request = std::move(*closing.request);
        closes = true;
      }
  }
  const bool had_row = ClearFailureHold(id, *record);
  record->status = "failed";
  if (resolve && had_row)
    state_sink_.OnFailureHoldReleased(setup_.program_run_id, id, record->attempt, std::nullopt);
  UpdateInterventionState();
  Changed();
  if (!resolve)
    return;
  if (!closes) {
    AdvanceContinue(std::move(close));
    return;
  }
  const Object element = close.request.element;
  Send(std::move(close), element);
}

void RunOwner::OnTreeFinished(const TreeEnd end) {
  tree_end_ = end;
  // program_run_owner.py `reconcile_stop`: a Program Stop's run stays
  // `stopping` while F3 still shows a node stopping (a pushed fact, no read;
  // OnRunScope ends it).
  if (EndWaitsForStop()) {
    Changed();
    return;
  }
  FinishRun();
}

bool RunOwner::EndWaitsForStop() const {
  return state_ == RunState::kStopping && frozen_ == "program_end" && !scope_.stopping_nodes.empty() && !link_lost_;
}

void RunOwner::FinishRun() {
  if (state_ == RunState::kStopping || state_ == RunState::kFinalizing || stop_requested_)
    SetState(RunState::kStopped);
  else
    SetState(*tree_end_ == TreeEnd::kSucceeded ? RunState::kSucceeded : RunState::kFailed);
  // S2.8 step 1 (E4, E12): a node still held by a Stop when the run ends is
  // interrupted, as the runner reported it (nodes/interruption.py
  // NODE_INTERRUPTED_REASON); its held attempt is recorded once with it.
  for (auto &[node, record] : nodes_) {
    static_cast<void>(node);
    // A Start held before admission: `not_started`, its hold ended with the
    // run (OD-440).
    if (record.held_attempt.has_value() && record.held_attempt->not_started.has_value()) {
      RecordAttempt(record.held_attempt->attempt, LeafEnd::kNotStarted, &*record.held_attempt->not_started, record);
      record.held_attempt.reset();
    }
    if ((!record.hold.has_value() && !record.held_attempt.has_value()) || record.status != "held")
      continue;
    record.status = "stopped";  // run status v6: interrupted
    if (record.held_attempt.has_value()) {
      RecordAttempt(record.held_attempt->attempt, LeafEnd::kInterrupted, &ProgramNodeInterrupted(), record);
      record.held_attempt.reset();
    }
  }
  if (setup_.history != nullptr) {
    // OD-455: a failed run saves its flight recorder (with the counts of
    // this instant), then the counts since the last write close the run.
    // Its cause as the run's end names it (StatusObject `run_end`): the
    // owner's reason, else the tree's last failure and its node.
    if (state_ == RunState::kFailed) {
      FlightRecorderTrigger trigger{"run_failed", std::nullopt, std::nullopt, std::nullopt,
                                    std::string(codes::kProgramTreeFailed)};
      if (reason_.has_value()) {
        trigger.code = reason_->code;
      } else if (last_failure_.has_value()) {
        trigger.node_instance_id = last_failure_->first;
        trigger.code = last_failure_->second.code;
      }
      setup_.history->SaveFlightRecorder(setup_.program_run_id, std::move(trigger));
    }
    setup_.history->FlushCounts(setup_.program_run_id, "run_end");
  }
  state_sink_.OnRunEnded(setup_.program_run_id, state_);
  // Commands waiting for a Stop to settle end with the run's refusal.
  std::vector<WaitingCommand> waiting;
  waiting.swap(waiting_);
  for (auto &row : waiting)
    Refuse(row.command.row, codes::kProgramSelectionNotReleasable, "the run ended");
  Changed();
}

// ---------------------------------------------------------------------------
// The interfaces S2.3 asked for.
// ---------------------------------------------------------------------------

bool RunOwner::Held(const NodeSpec &node) const {
  const NodeRecord *record = Node(node.node_instance_id);
  if (record != nullptr && record->failure_hold.has_value())
    return true;  // R4
  const auto leaf = setup_.leaves.find(node.node_instance_id);
  if (leaf == setup_.leaves.end())
    return false;  // composites, the root (spec 400 §7.2)
  if (record != nullptr && record->fail_recorded)
    return false;  // a recorded failure is not held: it fails
  if (leaf->second.stop_policy != StopPolicy::kHold)
    // `continue` keeps running, unless the Stop interrupted it and its
    // intervention was recorded: then it is held as with `inherit`
    // (test_program_run_owner.py
    // `test_selected_resume_refreshes_siblings_and_retains_partial_cleanup`,
    // policy `continue`; S2.8).
    return record != nullptr && record->hold.has_value() && scope_.held_nodes.contains(node.node_instance_id);
  return scope_.held_nodes.contains(node.node_instance_id);
}

bool RunOwner::NotStartedWaits(const NodeSpec &node) const {
  // E4, OD-438: the Start was held at the hold revision recorded with it;
  // once the current run scope has moved past that revision, the element no
  // longer holds the Start for it, and the tree decides on the scope it has
  // (a refusal taken late, at Execute after a Halt, needs no further F3).
  const NodeRecord *record = Node(node.node_instance_id);
  if (record == nullptr || !record->hold.has_value() ||
      record->hold->outcome.kind != StopOutcomeKind::kHoldAdmission)
    return true;
  const auto &held_at = record->hold->outcome.hold_revision;
  return !held_at.has_value() || !scope_.hold_revision.has_value() || *scope_.hold_revision <= *held_at;
}

bool RunOwner::HoldsResult(const NodeSpec &node) const {
  const NodeRecord *record = Node(node.node_instance_id);
  return record != nullptr && record->failure_hold.has_value();
}

void RunOwner::UpdateHeldClock() {
  if (run_ == nullptr)
    return;
  const Nanoseconds now = run_->program_clock().Now();
  std::set<std::string, std::less<>> held_scopes;
  for (const auto &node : scope_.held_nodes)
    if (const auto leaf = setup_.leaves.find(node); leaf != setup_.leaves.end() &&
                                                    !leaf->second.hold_scope.empty())
      held_scopes.insert(leaf->second.hold_scope);
  for (auto it = held_since_.begin(); it != held_since_.end();) {
    if (!held_scopes.contains(it->first)) {
      held_total_[it->first] += now - it->second;
      it = held_since_.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto &held : held_scopes)
    held_since_.try_emplace(held, now);
}

Nanoseconds RunOwner::HeldNanoseconds(const std::string_view hold_scope) const {
  Nanoseconds total = 0;
  if (const auto found = held_total_.find(hold_scope); found != held_total_.end())
    total = found->second;
  if (const auto since = held_since_.find(hold_scope); since != held_since_.end() && run_ != nullptr)
    total += run_->program_clock().Now() - since->second;
  return total;
}

void RunOwner::AfterResult(const NodeAttempt &attempt, const LinkId link, OutgoingRequest request) {
  Pending pending;
  pending.kind = Pending::For::kAfterResult;
  pending.node = attempt.node_instance_id;
  pending.attempt = attempt.node_attempt_id;
  pending.link = link;
  pending.request = std::move(request);
  if (const NodeRecord *record = Node(attempt.node_instance_id);
      record != nullptr && record->attempt == attempt.node_attempt_id && record->request.has_value())
    pending.keeps_route = record->request;
  // v2_owner.py `_fail_to_tree`: a node whose own recovery policy holds its
  // failure keeps its failed operation live for the operator: its close
  // waits for Continue.
  if (pending.request.command == "apply_operation_recovery") {
    const CanonicalValue *inner = Member(pending.request.members, "request");
    const auto leaf = setup_.leaves.find(attempt.node_instance_id);
    if (inner != nullptr && inner->is_object() && TextMember(inner->as_object(), "action") == "close_operation" &&
        leaf != setup_.leaves.end() && leaf->second.recovery_policy == RecoveryPolicy::kPauseForOperator) {
      return;
    }
  }
  Send(std::move(pending), {});
}

void RunOwner::SendFrame(const ValuePublisher &publisher, PublicationFrame frame) {
  static_cast<void>(publisher);  // one source per run: the store's publisher
  Pending pending;
  pending.kind = Pending::For::kFrame;
  pending.request = frame.request;
  // Today's members (kernel_client.py `publish_program_bbkeys`): the frame
  // is the command's `request` (the internal attribution is added on send).
  pending.request.members = {{"request", CanonicalValue(std::move(pending.request.members))}};
  pending.frame = std::move(frame);
  Send(std::move(pending), {});
}

void RunOwner::OnPublicationFault(const ValuePublisher &publisher, const TypedError &fault) {
  // Hand-over only (no call back into the store): the run's Forced Program
  // End, as the runner's publication fault latch (RP-17c); the host's
  // `program_end` then ends the tree. The fault fences every command until
  // the loss is confirmed (liveness.py `latch_runner_fault`).
  if (!reason_.has_value())
    reason_ = fault;
  if (setup_.fault_latch != nullptr && !latched_faults_.contains(&publisher))
    if (auto reference = setup_.fault_latch->LatchPublicationFault(fault.message))
      latched_faults_[&publisher] = std::move(*reference);
  Pending pending;
  pending.kind = Pending::For::kStopGroups;
  // Today's members (production_ports.py 3857-3865): {request_context,
  // program_run_id}; the reason stays local.
  pending.request = OutgoingRequest{
      RunElement(), "stop_program_run",
      {{"request", CanonicalValue(Object{
                       {"request_context",
                        RequestContext(OwnKey(setup_.program_run_id, 1U, KeyPhase::kProgramClose, 8U),
                                       "manyforge_behavior")},
                       {"program_run_id", Count(setup_.program_run_id)}})}},
      false};
  Send(std::move(pending), RunElement());
}

void RunOwner::OnLossSettled(const ValuePublisher &publisher, const bool confirmed) {
  // RP-17c: a loss the host confirmed settles the fault and its fence; an
  // unconfirmed one keeps it.
  if (!confirmed || setup_.fault_latch == nullptr)
    return;
  const auto found = latched_faults_.find(&publisher);
  if (found == latched_faults_.end())
    return;
  setup_.fault_latch->ClearPublicationFault(found->second);
  latched_faults_.erase(found);
}

void RunOwner::FrameAnswered(const std::uint64_t sequence) {
  for (auto it = write_waits_.begin(); it != write_waits_.end();) {
    it->second.erase(sequence);
    if (it->second.empty()) {
      const std::uint64_t row = it->first;
      it = write_waits_.erase(it);
      progress_.OnEnded(row, std::nullopt);  // the write committed at once (OD-406)
    } else {
      ++it;
    }
  }
}

bool RunOwner::BookkeepingPending(const RequestRef request) const {
  for (const auto &[ref, pending] : pending_)
    if (pending.kind == Pending::For::kAfterResult && pending.keeps_route == std::optional<RequestRef>(request))
      return true;
  return false;
}

void RunOwner::ReleaseRouteIfDone(const std::string &node, const RequestRef request) {
  static_cast<void>(node);
  if (run_ != nullptr && !BookkeepingPending(request))
    run_->ReleaseRequest(request);
}

void RunOwner::Open(const NodeAttempt &attempt, Object question) {
  if (NodeRecord *record = Node(attempt.node_instance_id);
      record != nullptr && record->attempt == attempt.node_attempt_id) {
    record->question = std::move(question);
    record->status = "waiting";
    Changed();
  }
}

void RunOwner::Close(const NodeAttempt &attempt) {
  if (NodeRecord *record = Node(attempt.node_instance_id);
      record != nullptr && record->attempt == attempt.node_attempt_id) {
    record->question.reset();
    Changed();
  }
}

void RunOwner::Observed(const NodeAttempt &attempt, Object observation) {
  // v2_pure.py / v2_owner.py `_observe`: kept with the UTC time the read was
  // first seen; the same read again changes nothing.
  if (!setup_.utc)
    return;
  const NodeRecord *record = Node(attempt.node_instance_id);
  if (record == nullptr || record->attempt != attempt.node_attempt_id)
    return;
  const auto seen = wait_seen_.find(attempt.node_instance_id);
  if (seen != wait_seen_.end() && seen->second.first == attempt.node_attempt_id) {
    Object previous = seen->second.second;
    std::erase_if(previous, [](const auto &member) { return member.first == "observed_at_utc_ns"; });
    if (CanonicalValue(previous) == CanonicalValue(observation))
      return;
  }
  observation.emplace_back("observed_at_utc_ns", content_identity::nonnegative_int64_value(setup_.utc()));
  wait_seen_[attempt.node_instance_id] = {attempt.node_attempt_id, std::move(observation)};
  Changed();
}

std::optional<Object> RunOwner::ProgramNodeEvidence(const NodeAttempt &attempt,
                                                    const std::string_view owner_api) const {
  // runtime.py `_program_node_admission_evidence`: the running run's claim
  // names the node's transaction; without a current running claim there is
  // none (the runner refused the node, `program_node_parent_not_current`;
  // the Manager refuses the commit without its evidence).
  if (setup_.claim_generation == 0U || RunStateTerminal(state_) ||
      setup_.leaves.find(attempt.node_instance_id) == setup_.leaves.end())
    return std::nullopt;
  return Object{{"program_run_id", Count(setup_.program_run_id)},
                {"parent_program_cycle_claim_generation", Count(setup_.claim_generation)},
                {"node_instance_id", Str(attempt.node_instance_id)},
                {"node_attempt_id", Count(attempt.node_attempt_id)},
                {"owner_api", Str(owner_api)}};
}

// ---------------------------------------------------------------------------
// Reads.
// ---------------------------------------------------------------------------

namespace {

/// runtime_controls.py `_digest`: SHA-256 of the domain, a NUL and the RFC
/// 8785 bytes of the value.
[[nodiscard]] std::string DomainDigestOfBytes(const std::string_view domain, const std::string_view canonical) {
  std::string bytes(domain);
  bytes.push_back('\0');
  bytes += canonical;
  return content_identity::sha256_digest(bytes);
}

[[nodiscard]] bool True(const Object *object, const std::string_view name) {
  const CanonicalValue *value = object != nullptr ? Member(*object, name) : nullptr;
  return value != nullptr && value->is_bool() && value->as_bool();
}

[[nodiscard]] CanonicalValue MemberOr(const Object *object, const std::string_view name, CanonicalValue fallback) {
  const CanonicalValue *value = object != nullptr ? Member(*object, name) : nullptr;
  return value != nullptr ? *value : fallback;
}

/// recovery.py OWNER_RECOVERY_ACTIONS.
[[nodiscard]] bool OwnerRecoveryAction(const std::string_view action) {
  return action == "retry_motion_from_current_state" || action == "acknowledge_and_continue" ||
         action == "retry_after_scene_repair" || action == "replan_from_stopped_state";
}

/// recovery.py `is_non_moving_recovery`.
[[nodiscard]] bool NonMovingRecovery(const std::string_view action) {
  return action == "acknowledge_and_continue" || action == "reset_cycle";
}

[[nodiscard]] Object Action(const std::string_view id, const bool confirmation, const bool reset, const bool enabled,
                            const std::string_view reason) {
  return {{"action_id", Str(id)},
          {"requires_confirmation", CanonicalValue(confirmation)},
          {"performs_backend_reset", CanonicalValue(reset)},
          {"enabled", CanonicalValue(enabled)},
          {"disabled_reason_code", enabled ? CanonicalValue() : Str(reason)}};
}

/// A node failure's `origin` (failure_details.py `failure_origin`): `owner`
/// when an owner refused or failed the node's request, else `program_node`;
/// both name the node.
[[nodiscard]] CanonicalValue NodeFailureOrigin(const std::string &node, const OwnedLeaf *leaf,
                                               const NodeFailure &failure) {
  const bool owner = !failure.producer.empty() && failure.producer != "program_runner" &&
                     failure.producer != "program_engine";
  const CanonicalValue api =
      owner && leaf != nullptr && !leaf->owner_api.empty() ? Str(leaf->owner_api) : CanonicalValue();
  return CanonicalValue(Object{{"kind", Str(owner ? "owner" : "program_node")},
                               {"node_instance_id", Str(node)},
                               {"owner_api", api}});
}

}  // namespace

std::string RunOwner::ApplicationStartId() const {
  // The capture's own owner identity (`owner_identities`, role
  // `program_runner`): the runner's application start.
  if (const CanonicalValue *owners = Member(setup_.capture, "owner_identities");
      owners != nullptr && owners->is_array())
    for (const auto &owner : owners->as_array())
      if (owner.is_object() && TextMember(owner.as_object(), "role") == "program_runner")
        return TextMember(owner.as_object(), "application_start_id");
  return {};
}

Object RunOwner::Fences() const {
  Object fences;
  for (const char *name :
       {"program_generation", "deployment_generation", "scene_admission_epoch", "pose_source_apply_generation"}) {
    const CanonicalValue *value = Member(setup_.recovery_fences, name);
    fences.emplace_back(name, value != nullptr ? *value : Count(0U));
  }
  return fences;
}

Object RunOwner::RecoveryPolicyOf(const std::string &node) const {
  // The capture omits nodes whose policy is the canonical default
  // (runtime.py `_offer_for`); program.py CANONICAL_DEFAULT_RECOVERY_POLICY.
  if (const CanonicalValue *policies = Member(setup_.capture, "node_policies");
      policies != nullptr && policies->is_array()) {
    for (const auto &policy : policies->as_array())
      if (policy.is_object() && TextMember(policy.as_object(), "instance_id") == node)
        if (const CanonicalValue *recovery = Member(policy.as_object(), "recovery_policy");
            recovery != nullptr && recovery->is_object())
          return recovery->as_object();
  } else if (setup_.program != nullptr) {
    // No capture policies (a test setup): the compiled Program's.
    if (const CapturedNode *captured = setup_.program->Node(node)) {
      Object policy{{"allow_intervention", CanonicalValue(captured->recovery_policy == RecoveryPolicy::kPauseForOperator)},
                    {"max_retries", Count(static_cast<std::uint64_t>(captured->max_retries))}};
      if (captured->own_groups_only)
        policy.emplace_back("intervention_stop_scope", Str("own_groups"));
      return policy;
    }
  } else if (const auto leaf = setup_.leaves.find(node); leaf != setup_.leaves.end()) {
    return {{"allow_intervention", CanonicalValue(leaf->second.recovery_policy == RecoveryPolicy::kPauseForOperator)},
            {"max_retries", Count(0U)}};
  }
  return {{"allow_intervention", CanonicalValue(false)}, {"max_retries", Count(0U)}};
}

bool RunOwner::RetryPermitted(const std::string &node) const {
  // recovery.py `recovery_retry_permitted`: intervention opted in, and
  // `max_retries` 0 (Unlimited) or not yet used up.
  const Object policy = RecoveryPolicyOf(node);
  const auto max = CountMember(policy, "max_retries").value_or(0U);
  const auto used = retry_counts_.find(node);
  const std::uint64_t retries = used != retry_counts_.end() ? used->second : 0U;
  return True(&policy, "allow_intervention") && (max == 0U || retries < max);
}

std::optional<RecoveryOffer> RunOwner::OfferOf(const std::string &node, const NodeRecord &record) const {
  return OfferOf(node, record, nullptr, nullptr);
}

std::optional<RecoveryOffer> RunOwner::OfferOf(const std::string &node, const NodeRecord &record,
                                               OfferMemo *const refresh, std::uint64_t *const revision) const {
  // runtime_controls.py `recovery_offer`, member for member.
  RecoveryOffer offer;
  offer.node_instance_id = node;
  offer.node_attempt_id = record.attempt;
  const bool operator_stop = !record.failure_hold.has_value();
  if (operator_stop && !record.hold.has_value())
    return std::nullopt;
  offer.kind = operator_stop ? "operator_stop" : "failure";
  // The owner's assessment: the latest pushed one (OD-396), else the one the
  // Stop was recorded with; the Kernel operation's number with it.
  std::optional<Object> owner;
  CanonicalValue operation_id;
  bool owner_task = false;
  if (record.assessment_fact.has_value()) {
    if (const CanonicalValue *assessment = Member(*record.assessment_fact, "recovery_assessment");
        assessment != nullptr && assessment->is_object())
      owner = assessment->as_object();
    // production_ports.py `_close_task`: an operation the Kernel already
    // retired (its last F4, `resident: false`) leaves nothing to close.
    const CanonicalValue *resident = Member(*record.assessment_fact, "resident");
    const bool retired = resident != nullptr && resident->is_bool() && !resident->as_bool();
    if (const CanonicalValue *id = Member(*record.assessment_fact, "operation_id");
        id != nullptr && !id->is_null() && !retired) {
      owner_task = true;
      if (id->is_number())
        operation_id = *id;
    }
  }
  if (!owner.has_value() && operator_stop)
    owner = record.hold->outcome.assessment;
  const Object *assessment = owner.has_value() ? &*owner : nullptr;
  if (operator_stop && assessment != nullptr && TextMember(*assessment, "recovery_class") == "none" &&
      TextMember(*assessment, "status") == "unavailable")
    return std::nullopt;  // a released ordinary Stop's stale row
  if (operator_stop) {
    offer.reason_code = record.hold->outcome.reason_code.value_or("");
    offer.message = record.hold->outcome.message.value_or("");
  } else {
    offer.reason_code = record.failure_hold->code;
    offer.message = record.failure_hold->message;
  }
  const Object policy = RecoveryPolicyOf(node);
  const bool intervention_allowed = True(&policy, "allow_intervention");
  const auto used = retry_counts_.find(node);
  const std::uint64_t retries_used = used != retry_counts_.end() ? used->second : 0U;
  const bool retry_available = RetryPermitted(node);
  std::vector<Object> rows;
  if (const CanonicalValue *allowed = assessment != nullptr ? Member(*assessment, "allowed_actions") : nullptr;
      allowed != nullptr && allowed->is_array())
    for (const auto &id : allowed->as_array()) {
      if (!id.is_string() || !OwnerRecoveryAction(id.as_string()))
        continue;
      const bool acknowledge = id.as_string() == "acknowledge_and_continue";
      const bool enabled = acknowledge ? intervention_allowed : (operator_stop || retry_available);
      rows.push_back(Action(id.as_string(), acknowledge, false, enabled,
                                  intervention_allowed ? "recovery_retry_limit_reached"
                                                       : "recovery_action_forbidden_by_captured_policy"));
    }
  if (retry_available && (!owner_task || True(assessment, "acknowledged_non_moving")))
    rows.push_back(Action("retry_runtime_step", false, false, true, ""));
  if (!operator_stop) {
    const bool closable =
        !owner_task || True(assessment, "eligible_close") || True(assessment, "acknowledged_non_moving");
    const bool enabled = intervention_allowed && closable;
    rows.push_back(Action("continue_with_failure", true, false, enabled,
                                !intervention_allowed ? "recovery_action_forbidden_by_captured_policy"
                                                      : "recovery_close_not_eligible"));
  }
  bool settled = false;
  if (assessment != nullptr) {
    const auto stop_event = CountMember(*assessment, "stop_event_id");
    const std::string status = TextMember(*assessment, "status");
    bool reset_offered = false;
    if (const CanonicalValue *allowed = Member(*assessment, "allowed_actions"); allowed != nullptr && allowed->is_array())
      for (const auto &id : allowed->as_array())
        reset_offered = reset_offered || (id.is_string() && id.as_string() == "reset_cycle");
    settled = TextMember(*assessment, "recovery_class") == "ordinary_operator_stop" &&
              (status == "retry_ready" || status == "reset_required") &&
              TextMember(*assessment, "execution_state") == "Stopped" &&
              True(assessment, "backend_stop_confirmed") && stop_event.has_value() && *stop_event > 0U &&
              reset_offered;
  }
  const bool reset_enabled = operator_stop && settled && True(assessment, "retry_admissible");
  rows.push_back(Action("reset_cycle", true, true, reset_enabled,
                              operator_stop ? "operator_stop_not_physically_settled" : "cycle_not_terminal"));
  // A failure pause whose Stop of the other motion is not confirmed yet:
  // only the non-moving actions stay (`containment_pending`).
  bool containment_pending = false;
  if (!operator_stop) {
    containment_pending = !scope_.stopping_nodes.empty();
    for (const auto &[ref, pending] : pending_)
      containment_pending = containment_pending || pending.kind == Pending::For::kStopGroups;
  }
  CanonicalValue::Array actions;
  for (auto &row : rows) {
    if (containment_pending && !NonMovingRecovery(TextMember(row, "action_id")))
      for (auto &[name, value] : row) {
        if (name == "enabled")
          value = CanonicalValue(false);
        else if (name == "disabled_reason_code")
          value = Str("failure_pause_containment_unconfirmed");
      }
    actions.emplace_back(std::move(row));
  }
  // OD-467 (h): a read never moves the memo or the revision; RefreshOffers
  // does, at every change of the running cycle (only it needs the
  // semantic material).
  if (refresh == nullptr) {
    offer.wire = offer_memo_.at(node).second;
  } else {
    // The held node's own failure: details and origin only for a failure.
    CanonicalValue details;
    CanonicalValue origin;
    if (!operator_stop) {
      if (!record.failure_hold->details.empty())
        details = CanonicalValue(record.failure_hold->details);
      const auto leaf_it = setup_.leaves.find(node);
      origin = NodeFailureOrigin(node, leaf_it != setup_.leaves.end() ? &leaf_it->second : nullptr,
                                 *record.failure_hold);
    }
    // `manual_result_availability`.
    bool manual_enabled = false;
    std::string manual_reason = "operator_stop_requires_owner_recovery";
    if (!operator_stop) {
      if (!intervention_allowed) {
        manual_reason = "manual_result_forbidden_by_captured_policy";
      } else if (owner_task && !True(assessment, "acknowledged_non_moving")) {
        manual_reason = "manual_result_owner_not_acknowledged";
      } else {
        manual_enabled = true;
        manual_reason.clear();
      }
    }
    const Object manual{{"enabled", CanonicalValue(manual_enabled)},
                        {"disabled_reason_code", manual_enabled ? CanonicalValue() : Str(manual_reason)}};
    // The semantic material: the owner's observation deadline is freshness,
    // not offer semantics.
    CanonicalValue owner_material;
    if (assessment != nullptr) {
      Object trimmed;
      for (const auto &[name, value] : *assessment)
        if (name != "observed_state_valid_until_ns")
          trimmed.emplace_back(name, value);
      owner_material = CanonicalValue(std::move(trimmed));
    }
    const Object fences = Fences();
    Object material{{"cycle_generation", Count(CycleGeneration())},
                    {"program_run_id", Count(setup_.program_run_id)},
                    {"node_instance_id", Str(node)},
                    {"node_attempt_id", Count(record.attempt)},
                    {"application_start_id", Str(ApplicationStartId())},
                    {"owner_assessment", owner_material},
                    {"actions", CanonicalValue(actions)},
                    {"manual_result", CanonicalValue(manual)},
                    {"policy", CanonicalValue(policy)},
                    {"retries_used", Count(retries_used)},
                    {"recovery_fences", CanonicalValue(fences)},
                    {"reason_code", Str(offer.reason_code)},
                    {"message", Str(offer.message)},
                    {"details", details},
                    {"origin", origin}};
    // The opaque offer also fences a newer selection Stop.
    if (operator_stop && scope_.held_nodes.contains(node) && scope_.hold_revision.has_value())
      material.emplace_back("hold_revision", Count(*scope_.hold_revision));
    // A new offer when the material's canonical bytes changed (equal
    // material: equal bytes, no encoding).
    auto &memo = *refresh;
    if (memo.first != material) {
      std::string bytes = content_identity::canonical_json(CanonicalValue(material));
      if (bytes == content_identity::canonical_json(CanonicalValue(memo.first))) {
        memo.first = std::move(material);
      } else {
        ++*revision;
        std::string status = assessment != nullptr ? TextMember(*assessment, "status") : std::string();
        if (True(assessment, "acknowledged_non_moving"))
          status = "retry_ready";
        else if (status.empty())
          status = "action_required";
        const std::string recovery_class =
            assessment != nullptr && !TextMember(*assessment, "recovery_class").empty()
                ? TextMember(*assessment, "recovery_class")
                : std::string("unknown_fault");
        Object wire{{"schema_version", Str("manyforge.cycle_recovery_offer.v6")},
                    {"offer_id", Str(DomainDigestOfBytes("manyforge.cycle_recovery_offer.v6", bytes))},
                    {"offer_revision", Count(*revision)},
                    {"generated_at_ns",
                     Count(setup_.clock != nullptr ? static_cast<std::uint64_t>(setup_.clock->Now()) : 0U)},
                    {"kernel_assessment_revision", MemberOr(assessment, "assessment_revision", Count(0U))},
                    {"control_command_epoch", MemberOr(assessment, "control_command_epoch", Count(0U))},
                    {"operation_id", operation_id},
                    {"operation_revision", MemberOr(assessment, "operation_revision", CanonicalValue())},
                    {"program_run_id", Count(setup_.program_run_id)},
                    {"program_binding_id", MemberOr(&setup_.capture, "program_binding_id", CanonicalValue())},
                    {"node_instance_id", Str(node)},
                    {"node_attempt_id", Count(record.attempt)},
                    {"participants", MemberOr(assessment, "participants", CanonicalValue(CanonicalValue::Array{}))},
                    {"graph_revision", MemberOr(&setup_.capture, "graph_revision", CanonicalValue())},
                    {"retained_bundle_id", MemberOr(&setup_.capture, "retained_bundle_id", CanonicalValue())},
                    {"cycle_generation", Count(CycleGeneration())}};
        for (const auto &fence : fences)
          wire.push_back(fence);
        wire.insert(wire.end(),
                    {{"status", Str(status)},
                     {"recovery_class", Str(recovery_class)},
                     {"actions", CanonicalValue(actions)},
                     {"manual_result", CanonicalValue(manual)},
                     {"reason_code", Str(offer.reason_code)},
                     {"message", Str(offer.message)},
                     {"details", details},
                     {"origin", origin},
                     {"evidence_refs", MemberOr(assessment, "evidence_refs", CanonicalValue(CanonicalValue::Array{}))},
                     {"policy", CanonicalValue(policy)},
                     {"retries_used", Count(retries_used)}});
        memo = {std::move(material), std::move(wire)};
      }
    }
    offer.wire = memo.second;
  }
  offer.offer_id = TextMember(offer.wire, "offer_id");
  offer.offer_revision = CountMember(offer.wire, "offer_revision").value_or(0U);
  offer.status = TextMember(offer.wire, "status");
  offer.assessment = owner;
  for (const auto &action : actions)
    if (True(&action.as_object(), "enabled"))
      offer.actions.push_back(TextMember(action.as_object(), "action_id"));
  return offer;
}

std::vector<RecoveryOffer> RunOwner::Offers() const {
  // One current offer per held node (runtime.py `_recovery_offers`, and the
  // operator-Stop holds' offers).
  std::vector<RecoveryOffer> offers;
  for (const auto &[node, record] : nodes_) {
    if (record.offer_id == 0U)
      continue;
    if (auto offer = OfferOf(node, record))
      offers.push_back(std::move(*offer));
  }
  return offers;
}

namespace {

/// runtime.py `_recovery_offer`: a failure hold first, else an operator
/// Stop hold.
[[nodiscard]] std::optional<std::size_t> Focused(const std::vector<RecoveryOffer> &offers) {
  for (const std::string_view kind : {"failure", "operator_stop"})
    for (std::size_t at = 0U; at < offers.size(); ++at)
      if (offers[at].kind == kind)
        return at;
  return std::nullopt;
}

}  // namespace

std::optional<RecoveryOffer> RunOwner::FocusedOffer() const {
  auto offers = Offers();
  if (const auto at = Focused(offers))
    return std::move(offers[*at]);
  return std::nullopt;
}

std::vector<Object> RunOwner::QuestionOffers() const {
  // OD-467 (h): as RefreshOffers last left them.
  std::vector<Object> offers;
  for (const auto &[node, record] : nodes_)
    if (record.question.has_value())
      offers.push_back(question_memo_.at(node).second);
  return offers;
}

void RunOwner::RefreshOffers() {
  // OD-467 (h): in the order the frame reads them (Offers(), then the
  // questions), so the revisions advance as a frame built now would show.
  bool asked = false;
  for (const auto &[node, record] : nodes_) {
    if (record.offer_id != 0U)
      static_cast<void>(OfferOf(node, record, &offer_memo_[node], &offer_revision_));
    asked = asked || record.question.has_value();
  }
  if (asked)  // no question: nothing to refresh (no fences, no second walk)
    RefreshQuestions();
}

void RunOwner::RefreshQuestions() {
  // runtime_controls.py `operator_question_offer`, one per asking node.
  const Object fences = Fences();
  for (const auto &[node, record] : nodes_) {
    if (!record.question.has_value())
      continue;
    CanonicalValue::Array options;
    if (const CanonicalValue *given = Member(*record.question, "options"); given != nullptr && given->is_array())
      for (const auto &option : given->as_array())
        if (option.is_object())
          options.emplace_back(Object{{"option_id", MemberOr(&option.as_object(), "option_id", CanonicalValue())},
                                      {"label", MemberOr(&option.as_object(), "label", CanonicalValue())},
                                      {"result", MemberOr(&option.as_object(), "result", CanonicalValue())}});
    // The groups the question holds (the node's `hold_motion`), when its
    // action names them.
    const CanonicalValue groups =
        MemberOr(&*record.question, "hold_motion_group_ids", CanonicalValue(CanonicalValue::Array{}));
    const Object question{{"node_instance_id", Str(node)},
                          {"node_attempt_id", Count(record.attempt)},
                          {"message", MemberOr(&*record.question, "message", CanonicalValue())},
                          {"severity", MemberOr(&*record.question, "severity", CanonicalValue())},
                          {"options", CanonicalValue(options)},
                          {"hold_motion_group_ids", groups}};
    Object material{{"cycle_generation", Count(CycleGeneration())},
                    {"program_run_id", Count(setup_.program_run_id)},
                    {"application_start_id", Str(ApplicationStartId())},
                    {"recovery_fences", CanonicalValue(fences)}};
    material.insert(material.end(), question.begin(), question.end());
    // A new offer when the material's canonical bytes changed (equal
    // material: equal bytes, no encoding).
    auto &memo = question_memo_[node];
    if (memo.first == material)
      continue;
    std::string bytes = content_identity::canonical_json(CanonicalValue(material));
    if (bytes == content_identity::canonical_json(CanonicalValue(memo.first))) {
      memo.first = std::move(material);
      continue;
    }
    ++offer_revision_;
    Object wire{{"schema_version", Str("manyforge.program_operator_question.v1")},
                {"offer_id", Str(DomainDigestOfBytes("manyforge.program_operator_question.v1", bytes))},
                {"offer_revision", Count(offer_revision_)},
                {"program_run_id", Count(setup_.program_run_id)}};
    wire.insert(wire.end(), question.begin(), question.end());
    memo = {std::move(material), std::move(wire)};
  }
}

void RunOwner::Audit(std::string kind, Object facts) {
  // runtime_controls.py `_event`: {event_revision, kind, ...facts}; the
  // revision moves; the last 256 are kept; History gets the same facts.
  Object entry{{"event_revision", Count(control_revision_)}, {"kind", Str(kind)}};
  entry.insert(entry.end(), facts.begin(), facts.end());
  if (setup_.history != nullptr) {
    Object recorded{{"event_revision", Count(control_revision_)}};
    recorded.insert(recorded.end(), facts.begin(), facts.end());
    setup_.history->RunEvent(setup_.program_run_id, kind, "recorded", std::move(recorded));
  }
  audit_.push_back(std::move(entry));
  while (audit_.size() > 256U)
    audit_.pop_front();
  ++control_revision_;
  Changed();
}

void RunOwner::RecordMockStart(const std::string &node, const NodeRecord &record, const CanonicalValue &start) {
  // v2_owner.py `_mock_simulation_start`: one record per acknowledged START
  // (the host sends it on the request's first answer only), its rows split
  // by the host's status.
  const Object &answer = start.as_object();
  CanonicalValue::Array applied;
  CanonicalValue::Array inactive;
  if (const CanonicalValue *signals = Member(answer, "signals"); signals != nullptr && signals->is_array())
    for (const auto &row : signals->as_array()) {
      const CanonicalValue *signal = Member(row.as_object(), "signal");
      const std::string status = TextMember(row.as_object(), "status");
      if (signal != nullptr && (status == "applied" || status == "inactive"))
        (status == "applied" ? applied : inactive).push_back(*signal);
    }
  const auto member = [&answer](const char *name) {
    const CanonicalValue *value = Member(answer, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  Audit("program_node_mock_simulation", {{"node_instance_id", Str(node)},
                                         {"node_attempt_id", Count(record.attempt)},
                                         {"node_start_index", member("node_start_index")},
                                         {"started_at_ns", member("started_at_ns")},
                                         {"applied", CanonicalValue(std::move(applied))},
                                         {"inactive", CanonicalValue(std::move(inactive))}});
}

void RunOwner::MarkReset(const std::string &request_key, const CanonicalValue &source_label) {
  if (!audit_.empty() && TextMember(audit_.back(), "kind") == "program_runtime_controls_reset")
    return;  // the same Reset continued (runtime_controls.py `mark_reset`)
  Audit("program_runtime_controls_reset",
        {{"request_key", Str(request_key)}, {"source_label", source_label}, {"action_id", Str("reset_cycle")}});
}

void RunOwner::NoteRetry(const std::uint64_t row, const std::string &node) {
  const std::uint64_t count = ++retry_counts_[node];
  Audit("program_node_retry", {{"node_instance_id", Str(node)}, {"retry_count", Count(count)}});
  if (const auto stashed = retry_audits_.find(row); stashed != retry_audits_.end()) {
    Audit("cycle_recovery_action_applied", std::move(stashed->second));
    retry_audits_.erase(stashed);
  }
}

bool RunOwner::StopEnding(const std::string &node, const NodeRecord &record) const {
  // OD-447 (contract §5.1, §5.2): a Stop covering the robot or servo gripper
  // ends the operation a node opened (`submit`) at the element; the node is
  // held from the Stop's acceptance (F3) until its stopped operation is
  // recorded (a hold, or a failure) or its result ends it. A pneumatic
  // command (`gripper_command`, §5.2 row 3) is ended by the element on the
  // same hold; it is stopping until its result arrives. A Ready node is held
  // for Run, not stopped.
  if (!record.active || record.status != "running" || !record.request.has_value() || record.cancelled ||
      record.hold.has_value() || record.fail_recorded)
    return false;
  if (record.command != "submit" && (record.command != "gripper_command" || record.result_value.has_value()))
    return false;
  // An operation that ended by itself (completed, or failed: its result or
  // F4 says so) has no Stop to report: the node is no longer stopping (a
  // servo gripper that completed as a Halt landed; its tree takes the result
  // at Execute).
  if (const auto snapshot = FactsOf(node, record).snapshot;
      snapshot.has_value() &&
      (snapshot->state == OperationState::kSucceeded || snapshot->state == OperationState::kFailed))
    return false;
  return StopHeld(node);
}

bool RunOwner::StopHeld(const std::string &node) const {
  const auto leaf = setup_.leaves.find(node);
  return leaf != setup_.leaves.end() && leaf->second.stop_policy == StopPolicy::kHold &&
         scope_.held_nodes.contains(node) && !scope_.ready_nodes.contains(node);
}

bool RunOwner::PneumaticHeld(const std::string &node, const NodeRecord &record) const {
  // Contract §5.2 row 3, OD-447, OD-448: a pneumatic command a hold ended
  // (its result `interrupted`, the tree not yet past it: a halted tree
  // takes it at Execute) is held; the tree enters it again after Resume.
  return record.active && record.status == "running" && record.command == "gripper_command" && !record.cancelled &&
         record.result_value.has_value() && TextMember(*record.result_value, "outcome") == "interrupted" &&
         StopHeld(node);
}

bool RunOwner::SucceededWhileHalted(const NodeRecord &record) const {
  // OD-439: a Halt freezes what the Program does next, not its bookkeeping:
  // a node whose own request reported success while the tree is halted (an
  // operation that completed by itself, a pneumatic command whose valves
  // were written) shows its real result; the tree takes it at Execute.
  return run_ != nullptr && run_->halted() && record.active && record.status == "running" && !record.cancelled &&
         record.result_value.has_value() && TextMember(*record.result_value, "outcome") == "succeeded";
}

std::map<std::string, std::string, std::less<>> RunOwner::NodeStatuses() const {
  std::map<std::string, std::string, std::less<>> statuses;
  for (const auto &[node, record] : nodes_)
    statuses.emplace(node, StopEnding(node, record)      ? std::string("stopping")
                           : PneumaticHeld(node, record) ? std::string("held")
                           : SucceededWhileHalted(record) ? std::string("succeeded")
                                                          : record.status);
  if (run_ != nullptr) {
    // OD-458: a node not reached yet in its enclosing composites' current
    // pass shows idle, as 0.3.1 (py_trees resets a re-entered composite's
    // children). Display only; a leaf that is running, waiting, held or
    // stopping keeps its status.
    static constexpr std::array<std::string_view, 4> kNames{"idle", "running", "succeeded", "failed"};
    run_->VisitNodes([&statuses](const NodeSpec &node, const CompositeStatus status, const bool not_reached) {
      if (node.kind != NodeKind::kLeaf) {
        statuses.emplace(node.node_instance_id, not_reached ? "idle" : kNames[static_cast<std::size_t>(status)]);
        return;
      }
      const auto shown = statuses.find(node.node_instance_id);
      if (not_reached && shown != statuses.end() &&
          (shown->second == "succeeded" || shown->second == "failed" || shown->second == "stopped"))
        shown->second = "idle";
    });
  }
  return statuses;
}

RunOwner::GroupState RunOwner::GroupStateOf(const std::vector<std::string> &nodes) const {
  // B `_selection_group_state` (program_run_owner.py 323-391).
  const bool halted = state_ == RunState::kHalting || state_ == RunState::kHalted;
  std::size_t held = 0U;
  std::size_t ready = 0U;
  std::size_t initial_ready = 0U;
  std::size_t ordinary = 0U;  // held and not ready: stopped work
  bool faulted = false;
  bool stopping = false;
  for (const auto &node : nodes) {
    ready += scope_.ready_nodes.contains(node) ? 1U : 0U;
    initial_ready += initial_ready_nodes_.contains(node) ? 1U : 0U;
    if (!scope_.held_nodes.contains(node))
      continue;
    ++held;
    ordinary += scope_.ready_nodes.contains(node) ? 0U : 1U;
    faulted = faulted || scope_.faulted_nodes.contains(node);
    const NodeRecord *record = Node(node);
    stopping = stopping || scope_.stopping_nodes.contains(node) || (record != nullptr && StopEnding(node, *record));
  }
  if (faulted)
    return {"faulted", std::string("selected_stop_fault_requires_recovery")};
  if (halted)
    return {state_ == RunState::kHalting ? "stopping" : "held", std::nullopt};
  if (stopping)
    return {"stopping", std::string("selected_motion_is_stopping")};
  if (ready > 0U)
    // Every initially-Ready node held and ready and none held only because it
    // was stopped (program_run_owner.py:352, 365-371).
    return {ready == initial_ready && ordinary == 0U ? "ready" : "mixed", NodesSettling(nodes)};
  if (held == 0U)
    return {"running", std::string("selection_not_held")};
  return {ordinary == nodes.size() ? "held" : "mixed", NodesSettling(nodes)};
}

std::map<std::string, RunOwner::GroupState, std::less<>> RunOwner::Groups() const {
  std::map<std::string, GroupState, std::less<>> groups;
  for (const auto &[group, nodes] : setup_.groups)
    groups.emplace(group, GroupStateOf(nodes));
  return groups;
}

std::vector<Object> RunOwner::OpenQuestions() const {
  std::vector<Object> questions;
  for (const auto &[node, record] : nodes_)
    if (record.question.has_value()) {
      Object question = *record.question;
      question.emplace_back("node_instance_id", Str(node));
      question.emplace_back("node_attempt_id", Count(record.attempt));
      questions.push_back(std::move(question));
    }
  return questions;
}

namespace {

/// Run status v6's node status set (manyforge_headless_api/service.py
/// `_validate_program_run_snapshot`: idle, running, stopping, held, success,
/// failure, interrupted) for the engine's names. `waiting` is a node asking
/// the operator (running) or one parked before admission (R21: held while
/// its groups are). `stopping`: a Stop is ending its operation (OD-447).
[[nodiscard]] std::string_view V6NodeStatus(const std::string_view status, const bool held) {
  if (status == "succeeded")
    return "success";
  if (status == "failed")
    return "failure";
  if (status == "stopped")
    return "interrupted";
  if (status == "waiting")
    return held ? "held" : "running";
  return status;  // idle, running, stopping, held
}

/// The engine's statuses in their v6 names, in place.
void ToV6NodeStatuses(std::map<std::string, std::string, std::less<>> &statuses, const StopScope &scope) {
  for (auto &[node, status] : statuses)
    if (const std::string_view shown = V6NodeStatus(status, scope.held_nodes.contains(node));
        shown.data() != status.data())
      status.assign(shown);
}

}  // namespace

namespace {

/// failure_details.py `bounded_failure_details` (79-133): only the registered
/// keys, in their order; scalars only (text up to 256 bytes, integers within
/// I-JSON); `reference` an object of text beside its `reference_type`; at most
/// 16 entries and 2,048 canonical bytes. Null when nothing remains.
CanonicalValue BoundedFailureDetails(const Object &details) {
  static constexpr std::array<std::string_view, 12> kKeys{
      "reason", "reference_type", "reference", "reference_id", "input_problem", "path",
      "source_kind", "source_reference", "rule_id", "component_id", "retryable", "required_action"};
  constexpr double kMaxSafeInteger = 9007199254740991.0;
  const auto scalar = [&](const CanonicalValue &value) {
    if (value.is_null() || value.is_bool())
      return true;
    if (value.is_number())
      return std::isfinite(value.as_number()) &&
             !(std::floor(value.as_number()) == value.as_number() && std::fabs(value.as_number()) > kMaxSafeInteger);
    return value.is_string() && value.as_string().size() <= 256U;
  };
  Object bounded;
  for (const std::string_view key : kKeys) {
    if (bounded.size() >= 16U)
      break;
    const CanonicalValue *value = nullptr;
    for (const auto &[name, member] : details)
      if (name == key)
        value = &member;
    if (value == nullptr)
      continue;
    bool kept = false;
    if (key == "reference") {
      const CanonicalValue *type = nullptr;
      for (const auto &[name, member] : details)
        if (name == "reference_type")
          type = &member;
      kept = type != nullptr && type->is_string() && value->is_object() &&
             std::all_of(value->as_object().begin(), value->as_object().end(),
                         [](const auto &row) { return row.second.is_string() && row.second.as_string().size() <= 512U; });
    } else {
      kept = scalar(*value);
    }
    if (!kept)
      continue;
    Object candidate = bounded;
    candidate.emplace_back(std::string(key), *value);
    if (content_identity::canonical_json(CanonicalValue(candidate)).size() > 2048U)
      continue;
    bounded = std::move(candidate);
  }
  return bounded.empty() ? CanonicalValue() : CanonicalValue(std::move(bounded));
}

}  // namespace

Object RunOwner::StatusObject() const {
  CanonicalValue::Array failures;
  for (const auto &[node, row] : operation_failures_)
    failures.emplace_back(row);
  // program_run_owner.py 4403: the failed run's own operation failure (the
  // failed tip's), until Reset.
  if (state_ == RunState::kFailed && last_failure_.has_value())
    if (const NodeRecord *failed = Node(last_failure_->first))
      if (auto row = OperationFailureRow(last_failure_->first, *failed)) {
        row->emplace_back("operator_facing_run_revision", Count(revision_));
        failures.emplace_back(std::move(*row));
      }
  // program_run_owner.py `_snapshot`: the settlement sample of the run's
  // active operations, unknown while it runs (production_ports.py
  // `_observe_scope`: its operations still active), from the pushed facts.
  CanonicalValue active_operations;
  if (state_ != RunState::kRunning && state_ != RunState::kInterventionRequired) {
    std::uint64_t active = 0U;
    for (const auto &[node, record] : nodes_) {
      const auto leaf = setup_.leaves.find(node);
      if (!record.request.has_value() || leaf == setup_.leaves.end() || !leaf->second.motion)
        continue;
      const auto snapshot = FactsOf(node, record).snapshot;
      if (snapshot.has_value() ? snapshot->state == OperationState::kActive : record.phase == RequestPhase::kSent)
        ++active;
    }
    active_operations = Count(std::min<std::uint64_t>(active, 4096U));
  }
  Object since;
  Object waits;
  if (!RunStateTerminal(state_)) {
    for (const auto &[node, stamp] : running_since_)
      since.emplace_back(node, content_identity::nonnegative_int64_value(stamp));
    // runtime.py `_wait_value`: a running wait's last read, text cut to 256
    // bytes, a value not a JSON scalar as compact JSON text; at most 32.
    const auto cut = [](std::string text) {
      if (text.size() <= 256U)
        return text;
      // UTF-8 cut to 256 bytes; a character cut in two goes whole.
      std::size_t end = 256U;
      std::size_t lead = end;
      while (lead > 0U && (static_cast<unsigned char>(text[lead - 1U]) & 0xC0U) == 0x80U)
        --lead;
      if (lead > 0U) {
        const auto first = static_cast<unsigned char>(text[lead - 1U]);
        const std::size_t length = first < 0x80U ? 1U : first >= 0xF0U ? 4U : first >= 0xE0U ? 3U : 2U;
        if (lead - 1U + length > end)
          end = lead - 1U;
      }
      text.resize(end);
      return text;
    };
    if (!since.empty())
      for (const auto &[node, seen] : wait_seen_) {
        const NodeRecord *record = Node(node);
        if (record == nullptr || record->attempt != seen.first || !running_since_.contains(node))
          continue;
        Object shown;
        for (const auto &[name, value] : seen.second) {
          if (value.is_string())
            shown.emplace_back(name, Str(cut(value.as_string())));
          else if (name == "value" && (value.is_array() || value.is_object()))
            shown.emplace_back(name, Str(cut(content_identity::canonical_json(value))));
          else
            shown.emplace_back(name, value);
        }
        waits.emplace_back(node, CanonicalValue(std::move(shown)));
        if (waits.size() == 32U)
          break;
      }
  }
  const auto shown = NodeStatuses();
  Object statuses;
  statuses.reserve(shown.size());
  for (const auto &[node, status] : shown)
    statuses.emplace_back(node, Str(V6NodeStatus(status, scope_.held_nodes.contains(node))));
  // B's `tree_status`: the root's status (invalid before the run's tree and
  // once it was ended).
  std::string_view tree = run_ != nullptr ? "running" : "invalid";
  if (tree_end_.has_value())
    tree = *tree_end_ == TreeEnd::kSucceeded ? "success" : *tree_end_ == TreeEnd::kFailed ? "failure" : "invalid";
  // The run's reason (program_run_owner.py `_set_reason`): the owner's own
  // (a Forced Program End, a publication fault: origin the runner); else a
  // failed tree's terminal failure, or a failure pause's held failure (the
  // node's failure with its origin). A succeeded run carries none.
  CanonicalValue reason_code;
  std::string message;
  CanonicalValue origin;
  CanonicalValue details;
  std::string failed_node;
  if (reason_.has_value() && state_ != RunState::kSucceeded) {
    reason_code = Str(reason_->code);
    message = reason_->message;
    origin = CanonicalValue(Object{{"kind", Str("program_runner")},
                                   {"node_instance_id", CanonicalValue()},
                                   {"owner_api", CanonicalValue()}});
    if (!reason_->details.empty())
      details = BoundedFailureDetails(reason_->details);
  } else {
    const std::pair<std::string, NodeFailure> *shown = nullptr;
    std::pair<std::string, NodeFailure> held;
    if (state_ == RunState::kFailed && last_failure_.has_value()) {
      shown = &*last_failure_;
    } else if (state_ == RunState::kInterventionRequired) {
      for (const auto &[node, record] : nodes_)
        if (record.failure_hold.has_value()) {
          held = {node, *record.failure_hold};
          shown = &held;
          break;
        }
      // program_run_owner.py 4286-4302: else an operator Stop's
      // intervention, its reason (no details, no origin).
      if (shown == nullptr)
        for (const auto &[node, record] : nodes_)
          if (record.hold.has_value() && record.offer_id != 0U && record.hold->outcome.reason_code.has_value()) {
            reason_code = Str(*record.hold->outcome.reason_code);
            message = record.hold->outcome.message.value_or("");
            break;
          }
    }
    if (shown != nullptr) {
      reason_code = Str(shown->second.code);
      message = shown->second.message;
      const auto leaf_it = setup_.leaves.find(shown->first);
      origin = NodeFailureOrigin(shown->first, leaf_it != setup_.leaves.end() ? &leaf_it->second : nullptr,
                                 shown->second);
      details = BoundedFailureDetails(shown->second.details);
      failed_node = shown->first;
    }
  }
  // F3's Halt cause while the run is halting or halted (B `halt_cause`).
  CanonicalValue halt;
  if ((state_ == RunState::kHalting || state_ == RunState::kHalted) && run_hold_.has_value()) {
    const std::string kind = TextMember(*run_hold_, "frozen_kind");
    const CanonicalValue *label = Member(*run_hold_, "frozen_source_label");
    if (!kind.empty())
      halt = CanonicalValue(Object{{"kind", Str(kind)},
                                   {"source_label", label != nullptr && label->is_string() ? *label
                                                                                           : CanonicalValue()}});
  }
  // B `program_run_end` (null while the run goes on).
  CanonicalValue run_end;
  if (cell_fault_component_.has_value() && (state_ == RunState::kFailed || state_ == RunState::kStopped)) {
    run_end = CanonicalValue(Object{{"end_reason", Str("cell_fault")},
                                    {"details", CanonicalValue(Object{{"component_id", Str(*cell_fault_component_)}})}});
  } else if (state_ == RunState::kSucceeded) {
    run_end = CanonicalValue(Object{{"end_reason", Str("completed")}, {"details", CanonicalValue(Object{})}});
  } else if (state_ == RunState::kFailed) {
    // `program_run_end`: the error, and the node its origin names.
    const Object error{{"code", reason_code.is_null() ? Str("program_tree_failed") : reason_code},
                       {"message", Str(message)}};
    Object failed{{"error", CanonicalValue(error)}};
    if (!failed_node.empty())
      failed.emplace_back("node_instance_id", Str(failed_node));
    run_end = CanonicalValue(Object{{"end_reason", Str("failed")}, {"details", CanonicalValue(std::move(failed))}});
  } else if (state_ == RunState::kStopped) {
    const std::string rule = run_hold_.has_value() ? TextMember(*run_hold_, "held_by_rule") : std::string();
    run_end = CanonicalValue(Object{
        {"end_reason", Str("stopped")},
        {"details", rule.empty() ? CanonicalValue(Object{{"stopped_by", Str("operator")}})
                                 : CanonicalValue(Object{{"stopped_by", Str("rule")}, {"rule_id", Str(rule)}})}});
  }
  return {{"schema_version", Str("manyforge.program_run_status.v8")},
          {"owner_id", Str(kEngineOwnerId)},
          {"run_revision", Count(revision_)},
          {"state", Str(RunStateName(state_))},
          {"capture", CanonicalValue(setup_.capture)},
          {"tree_status", Str(tree)},
          {"node_status_revision", Count(node_status_revision_)},
          {"node_statuses", CanonicalValue(std::move(statuses))},
          {"active_operation_count", std::move(active_operations)},
          {"reason_code", reason_code},
          {"message", Str(message)},
          {"details", std::move(details)},
          {"origin", std::move(origin)},
          // One row per active failure hold whose operation failed
          // (program_cycle.py `program_operation_failures`).
          {"operation_failures", CanonicalValue(std::move(failures))},
          // Memory only (runtime.py `_running_node_facts`): since when each
          // running node runs (UTC ns, at most 64; none once the run ended).
          // and what each running wait last read (at most 32).
          {"node_running_since_utc_ns", CanonicalValue(std::move(since))},
          {"node_wait_values", CanonicalValue(std::move(waits))},
          {"halt", std::move(halt)},
          // S2.7: the walk's cursor; no marks, since nothing is prepared
          // before the Kernel's Prepare (phase 4).
          {"look_ahead", CanonicalValue(LookAheadArray(look_ahead_))},
          {"motion_marks", CanonicalValue(Object{})},
          {"run_end", std::move(run_end)}};
}

Object RunOwner::ExecutionSelections() const {
  // B `read_selection_controls`: Run and Resume are one release, available
  // to a held or mixed selection of a running run with no blocking reason.
  const bool eligible = state_ == RunState::kRunning || state_ == RunState::kInterventionRequired;
  const bool halted = state_ == RunState::kHalting || state_ == RunState::kHalted;
  // F3's scope: the Program-node Stop holds (`program_held_nodes`: [held
  // node index, requesting node index]) and the Kernel's release block.
  std::map<std::string, std::string, std::less<>> program_holds;
  // The built-in `all` group's block, and each captured group's own.
  std::string release_block;
  std::map<std::string, std::string, std::less<>> group_blocks;
  if (scope_fact_.has_value()) {
    release_block = TextMember(*scope_fact_, "selection_release_block_reason");
    if (const CanonicalValue *rows = Member(*scope_fact_, "group_release_block_reasons"); rows != nullptr && rows->is_array())
      for (const auto &row : rows->as_array())
        if (row.is_object())
          group_blocks.emplace(TextMember(row.as_object(), "group_id"), TextMember(row.as_object(), "reason"));
    if (const CanonicalValue *pairs = Member(*scope_fact_, "program_held_nodes"); pairs != nullptr && pairs->is_array())
      for (const auto &pair : pairs->as_array()) {
        if (!pair.is_array() || pair.as_array().size() != 2U)
          continue;
        const auto held_at = CountMember(Object{{"i", pair.as_array()[0]}}, "i");
        const auto by_at = CountMember(Object{{"i", pair.as_array()[1]}}, "i");
        if (held_at && by_at && *held_at < setup_.node_ids.size() && *by_at < setup_.node_ids.size())
          program_holds.emplace(setup_.node_ids[*held_at], setup_.node_ids[*by_at]);
      }
  }
  // No Program motion is active and none can start until a release: every
  // effectful node (of any selection) is held and settled (B `motion_held`).
  bool effectful = false;
  bool motion_settled = true;
  CanonicalValue::Array groups;
  const auto select = [&](const std::string &group, const std::vector<std::string> &nodes) {
    GroupState row = GroupStateOf(nodes);
    // program_run_owner.py `_selection_observation`: a run that is not
    // running names why (`program_run_not_running`); its groups are
    // `unavailable` unless a Halt holds them or a Stop faulted
    // (`_selection_group_state`).
    if (!eligible && row.state != "faulted") {
      row.reason = std::string("program_run_not_running");
      if (!halted)
        row.state = "unavailable";
    }
    // OD-342 `_program_stop_fields`: `program` when the whole group is held
    // and each stopped node is held by a Program node's own Stop; the first
    // such node's (by id) requester.
    std::size_t held = 0U;
    std::size_t ordinary = 0U;
    bool all_held = true;
    bool program_held = true;
    const std::string *first_stopped = nullptr;
    for (const auto &node : nodes) {
      const bool node_held = scope_.held_nodes.contains(node);
      const bool ready = scope_.ready_nodes.contains(node);
      if (node_held) {
        ++held;
        ordinary += ready ? 0U : 1U;
      }
      all_held = all_held && node_held;
      effectful = true;
      motion_settled = motion_settled && node_held && !scope_.stopping_nodes.contains(node) &&
                       !scope_.faulted_nodes.contains(node);
      if (!ready) {
        program_held = program_held && program_holds.contains(node);
        if (first_stopped == nullptr || node < *first_stopped)
          first_stopped = &node;
      }
    }
    bool release = eligible && !row.reason.has_value() &&
                   (row.state == "ready" || row.state == "held" || row.state == "mixed");
    // The Kernel's own block of this group's release (F3 `scope`: the group's
    // `group_release_block_reasons` row; `all`: `selection_release_block_reason`).
    // A Resume of `all` releases every node, also when a captured group is named `all`.
    const auto group_block = group != "all" ? group_blocks.find(group) : group_blocks.end();
    const std::string &block = group_block != group_blocks.end() ? group_block->second : release_block;
    if (release && !block.empty()) {
      release = false;
      row.reason = block;
    }
    const CanonicalValue release_reason =
        release ? CanonicalValue() : Str(row.reason.value_or("selection_not_releasable"));
    // The runtime-scale selector: the group's captured motion targets, each
    // with one binding (program_run_owner.py 287-320, program_runtime.py
    // 556-566 and 579-585: motion and interrupt-motion nodes).
    std::set<std::pair<std::string, std::string>> targets;
    if (setup_.program != nullptr)
      for (const auto &node : nodes)
        if (const CapturedNode *captured = setup_.program->Node(node);
            captured != nullptr && !captured->robot_component_id.empty())
          targets.emplace(captured->robot_component_id, captured->robot_command_target_id);
    CanonicalValue selector;
    std::string scale_reason = targets.empty() ? "selection_has_no_motion_targets" : "";
    std::set<std::string> resources;
    CanonicalValue::Array ordered;
    for (const auto &[component, target] : targets) {
      std::size_t matches = 0U;
      for (const auto &binding : setup_.target_bindings) {
        const CanonicalValue *identity = binding.is_object() ? Member(binding.as_object(), "target") : nullptr;
        if (identity == nullptr || !identity->is_object() ||
            TextMember(identity->as_object(), "component_id") != component ||
            TextMember(identity->as_object(), "command_target_id") != target)
          continue;
        ++matches;
      }
      if (matches != 1U)
        scale_reason = "captured_motion_target_binding_unavailable";
      ordered.emplace_back(Object{{"component_id", Str(component)}, {"command_target_id", Str(target)}});
    }
    if (scale_reason.empty()) {
      Object chosen{{"program_binding_id", Member(setup_.capture, "program_binding_id") != nullptr
                                               ? *Member(setup_.capture, "program_binding_id")
                                               : CanonicalValue()}};
      if (ordered.size() == 1U)
        for (const auto &member : ordered.front().as_object())
          chosen.push_back(member);
      else
        chosen.emplace_back("group_targets", CanonicalValue(ordered));
      selector = CanonicalValue(std::move(chosen));
    }
    // The Kernel resources of the group's release: every effectful target of
    // its nodes through the binding's resource roles (program_run_owner.py
    // 418-446, `_selection_resource_ids`; program_runtime.py 567-578).
    std::set<std::pair<std::string, std::string>> effects;
    for (const auto &node : nodes)
      if (const auto found = setup_.effect_targets.find(node); found != setup_.effect_targets.end())
        effects.insert(found->second.begin(), found->second.end());
    for (const auto &binding : setup_.target_bindings) {
      const CanonicalValue *identity = binding.is_object() ? Member(binding.as_object(), "target") : nullptr;
      if (identity == nullptr || !identity->is_object() ||
          !effects.contains({TextMember(identity->as_object(), "component_id"),
                             TextMember(identity->as_object(), "command_target_id")}))
        continue;
      if (const CanonicalValue *roles = Member(binding.as_object(), "resource_role_bindings");
          roles != nullptr && roles->is_array())
        for (const auto &role : roles->as_array())
          if (const CanonicalValue *ids = role.is_object() ? Member(role.as_object(), "resource_ids") : nullptr;
              ids != nullptr && ids->is_array())
            for (const auto &id : ids->as_array())
              if (id.is_string())
                resources.insert(id.as_string());
    }
    CanonicalValue::Array resource_ids;
    for (const auto &resource : resources)
      resource_ids.push_back(Str(resource));
    CanonicalValue stopped_by;
    CanonicalValue stopped_by_node;
    if (first_stopped != nullptr && all_held && program_held) {
      stopped_by = Str("program");
      stopped_by_node = Str(program_holds.at(*first_stopped));
    }
    // A halted run holds every node (the Halt's freeze); during a Halt the
    // stopped work per group is not known.
    const bool halt_held = halted && state_ != RunState::kHalting && row.state == "held";
    const bool counted = !halted && row.state != "stopping" && row.state != "faulted";
    groups.push_back(CanonicalValue(Object{
        {"group_id", Str(group)},
        {"node_count", Count(nodes.size())},
        {"held_node_count", Count(halt_held ? nodes.size() : held)},
        {"ordinary_held_node_count", counted ? Count(ordinary) : CanonicalValue()},
        {"state", Str(row.state)},
        {"stop_allowed", CanonicalValue(eligible && row.state != "held" && row.state != "ready")},
        {"start_allowed", CanonicalValue(release)},
        {"start_unavailable_reason", release_reason},
        {"resume_allowed", CanonicalValue(release)},
        {"resume_unavailable_reason", release_reason},
        {"runtime_scale_selector", selector},
        {"runtime_scale_unavailable_reason", scale_reason.empty() ? CanonicalValue() : Str(scale_reason)},
        {"resource_ids", CanonicalValue(std::move(resource_ids))},
        {"stopped_by", stopped_by},
        {"stopped_by_node_instance_id", stopped_by_node}}));
  };
  // The named groups, and the built-in `all` (every node of the tree,
  // program.py `_resolve_execution_selections`, 1300-1322) in its place
  // among them by id, unless a named group is `all`.
  static const std::string kAll = "all";
  bool all_listed = setup_.groups.contains(kAll);
  for (const auto &[group, nodes] : setup_.groups) {
    if (!all_listed && kAll < group) {
      select(kAll, setup_.node_ids);
      all_listed = true;
    }
    select(group, nodes);
  }
  if (!all_listed)
    select(kAll, setup_.node_ids);
  const bool motion_held = eligible && effectful && motion_settled;
  return {{"hold_revision", Count(scope_.hold_revision.value_or(0U))},
          {"motion_held", CanonicalValue(motion_held)},
          {"groups", CanonicalValue(std::move(groups))}};
}

Object RunOwner::RuntimeControlsObject(const bool cycle_running) const {
  // runtime.py `_runtime_controls_projection`. Offers and questions exist
  // only while the run's cycle runs (`_offer_cycle_current`).
  CanonicalValue focused;
  CanonicalValue::Array holds;
  CanonicalValue::Array questions;
  if (cycle_running) {
    const auto offers = Offers();
    if (const auto at = Focused(offers))
      focused = CanonicalValue(offers[*at].wire);
    // Every failure hold with its own motion groups and captured Stop scope
    // (`_recovery_offers`, program_runtime.py `node_motion_groups`: the named
    // groups containing the node, or `all`).
    for (const auto &offer : offers) {
      if (offer.kind != "failure")
        continue;
      CanonicalValue::Array groups;
      if (const auto leaf = setup_.leaves.find(offer.node_instance_id); leaf != setup_.leaves.end())
        for (const auto &group : leaf->second.groups)
          if (group != "all")
            groups.push_back(Str(group));
      if (groups.empty())
        groups.push_back(Str("all"));
      const Object policy = RecoveryPolicyOf(offer.node_instance_id);
      const std::string scope = TextMember(policy, "intervention_stop_scope");
      holds.push_back(CanonicalValue(Object{{"motion_group_ids", CanonicalValue(std::move(groups))},
                                            {"intervention_stop_scope", Str(scope.empty() ? "all" : scope)},
                                            {"offer", CanonicalValue(offer.wire)}}));
    }
    for (auto &question : QuestionOffers())
      questions.push_back(CanonicalValue(std::move(question)));
  }
  // The run-scoped controls (`manyforge.program_runtime_controls.v4`).
  CanonicalValue::Array audit;
  for (const auto &event : audit_)
    audit.emplace_back(event);
  Object retries;
  for (const auto &[node, count] : retry_counts_)
    retries.emplace_back(node, Count(count));
  const Object controls{{"schema_version", Str("manyforge.program_runtime_controls.v4")},
                        {"program_run_id", Count(setup_.program_run_id)},
                        {"runtime_control_revision", Count(control_revision_)},
                        {"recovery_fences", CanonicalValue(Fences())},
                        {"retry_counts", CanonicalValue(std::move(retries))},
                        {"audit", CanonicalValue(std::move(audit))}};
  return {{"schema_version", Str("manyforge.program_runtime_control_projection.v11")},
          {"owner_id", Str(kEngineOwnerId)},
          {"program_run_id", Count(setup_.program_run_id)},
          {"run_revision", Count(revision_)},
          {"runtime_controls", CanonicalValue(controls)},
          {"recovery_offer", std::move(focused)},
          {"recovery_offers", CanonicalValue(std::move(holds))},
          {"operator_questions", CanonicalValue(std::move(questions))},
          {"execution_selections", CanonicalValue(ExecutionSelections())}};
}

// ---------------------------------------------------------------------------
// Helpers.
// ---------------------------------------------------------------------------

void RunOwner::SetState(const RunState state) {
  if (state_ == state || RunStateTerminal(state_))
    return;
  state_ = state;
  ++revision_;
}

void RunOwner::UpdateLookAhead() {
  if (setup_.program != nullptr)
    look_ahead_ = WalkLookAhead(*setup_.program, executing_leaves_);
}

void RunOwner::PublishMotionGroupStates() {
  // program_run_owner.py `_publish_motion_group_states` (2528-2551, OD-339):
  // each motion group's state, as the runtime controls show it, into its
  // `motion_group_state.<group>` key; the store writes only changed values.
  if (setup_.store == nullptr)
    return;
  const bool eligible = state_ == RunState::kRunning || state_ == RunState::kInterventionRequired;
  const bool halted = state_ == RunState::kHalting || state_ == RunState::kHalted;
  const auto publish = [&](const std::string &group, const std::vector<std::string> &nodes) {
    GroupState row = GroupStateOf(nodes);
    if (!eligible && row.state != "faulted" && !halted)
      row.state = "unavailable";
    static_cast<void>(setup_.store->WriteMotionGroupState(group, row.state));
  };
  for (const auto &[group, nodes] : setup_.groups)
    publish(group, nodes);
  if (!setup_.groups.contains("all"))
    publish("all", setup_.node_ids);
}

void RunOwner::Changed() {
  // OD-467 (h): the offers and `offer_revision` follow the run's state here;
  // building the status only reads them.
  RefreshOffers();
  PublishMotionGroupStates();
  // The status's `node_status_revision` moves with the shown statuses.
  if (run_ != nullptr)
    composite_revision_seen_ = run_->composite_revision();
  auto statuses = NodeStatuses();
  ToV6NodeStatuses(statuses, scope_);
  if (statuses != node_statuses_seen_) {
    node_statuses_seen_ = std::move(statuses);
    ++node_status_revision_;
    // runtime.py `_stamp_running_nodes`: the UTC time a node is first seen
    // running, kept while it runs (at most 64); leaves only, whose waits
    // it times.
    std::map<std::string, std::int64_t, std::less<>> running;
    if (setup_.utc)
      for (const auto &[node, status] : node_statuses_seen_) {
        if (status != "running" || !nodes_.contains(node))
          continue;
        const auto seen = running_since_.find(node);
        running.emplace(node, seen != running_since_.end() ? seen->second : setup_.utc());
        if (running.size() == 64U)
          break;
      }
    running_since_ = std::move(running);
  }
  state_sink_.OnRunChanged(setup_.program_run_id);
}

RunOwner::NodeRecord *RunOwner::Node(const std::string_view node) {
  const auto found = nodes_.find(node);
  return found == nodes_.end() ? nullptr : &found->second;
}

const RunOwner::NodeRecord *RunOwner::Node(const std::string_view node) const {
  const auto found = nodes_.find(node);
  return found == nodes_.end() ? nullptr : &found->second;
}

std::optional<std::string> RunOwner::NodeOfRequest(const RequestRef request) const {
  const auto found = request_nodes_.find(request);
  if (found == request_nodes_.end())
    return std::nullopt;
  return found->second;
}

}  // namespace manyforge::program_engine
