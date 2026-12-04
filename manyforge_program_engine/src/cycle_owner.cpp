#include "manyforge_program_engine/cycle_owner.hpp"

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/request_keys.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] FactKey ResetPositionFactKey() {
  return MakeFactKey(std::string(engine_link::kFactResetPositionCapability), {});
}
namespace el = engine_link;
using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Str(const std::string_view text) { return CanonicalValue(std::string(text)); }
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return IntegerValue(static_cast<std::int64_t>(value));
}
[[nodiscard]] CanonicalValue Time(const std::optional<Nanoseconds> &at) {
  return at.has_value() ? CanonicalValue(std::to_string(*at)) : CanonicalValue();
}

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

[[nodiscard]] bool Flag(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr && value->is_bool() && value->as_bool();
}

[[nodiscard]] TypedError Error(const std::string_view code, std::string message, Object details = {}) {
  TypedError error;
  error.code = std::string(code);
  error.message = std::move(message);
  error.details = std::move(details);
  return error;
}

[[nodiscard]] Object ErrorObject(const TypedError &error) {
  return {{"code", Str(error.code)},
          {"message", Str(error.message)},
          {"details", CanonicalValue(error.details)},
          {"producer", error.producer.empty() ? CanonicalValue() : Str(error.producer)}};
}

/// P1's run commands and the run owner's kind for each.
[[nodiscard]] std::optional<std::string> RunCommandKind(const OperatorCommand &command) {
  // `apply_recovery_action` is CycleRecoveryActionRequest {offer_id,
  // offer_revision, action_id, reason?}: a hold's offer or an operator
  // question's (the option id is the action); the run checks it.
  if (command.kind == "resume_motion" || command.kind == "start_motion" ||
      command.kind == "resume_halt" || command.kind == "apply_recovery_action" ||
      command.kind == "write_runtime_blackboard" || command.kind == "prepare_manual_handover")
    return command.kind;
  if (command.kind == "stage_manual_result")
    return std::string("manual_result");
  return std::nullopt;
}

[[nodiscard]] CanonicalValue MemberOr(const Object &object, const std::string_view name) {
  const CanonicalValue *value = Member(object, name);
  return value != nullptr ? *value : CanonicalValue();
}

/// program_runtime.py `_effectful_targets` (421-473), per node of the
/// Applied Program: the targets of the catalog entry's effectful
/// `target_binding` requirements (a `when` condition and the target
/// parameter take the node's literal value, else the catalog default; a
/// signal reference resolves through the binding's `signal_bindings`). A
/// reference the rule cannot resolve refuses the run with the runner's
/// ProgramRuntimeError text, which its start mapped to
/// `program_run_admission_failed` (runtime.py 4858-4859, no details).
using EffectTargetMap = std::map<std::string, std::vector<std::pair<std::string, std::string>>, std::less<>>;
[[nodiscard]] std::variant<EffectTargetMap, TypedError> EffectTargets(const Object &applied,
                                                                      const Object &environment) {
  EffectTargetMap out;
  const auto refuse = [](std::string message) {
    return Error(codes::kProgramRunAdmissionFailed, std::move(message));
  };
  const auto object = [](const CanonicalValue *value) -> const Object * {
    return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
  };
  const auto array = [](const CanonicalValue *value) -> const CanonicalValue::Array * {
    return value != nullptr && value->is_array() ? &value->as_array() : nullptr;
  };
  std::map<std::string, const Object *, std::less<>> entries;
  if (const Object *catalog = object(Member(environment, "catalog")))
    if (const auto *rows = array(Member(*catalog, "entries")))
      for (const auto &row : *rows)
        if (const Object *entry = object(&row))
          entries.emplace(Text(*entry, "id"), entry);
  const Object *binding = object(Member(applied, "program_binding"));
  const CanonicalValue *signal_rows = binding != nullptr ? Member(*binding, "signal_bindings") : nullptr;
  const auto *signals = array(signal_rows);
  const Object *program = object(Member(applied, "program"));
  std::vector<const Object *> pending;
  if (program != nullptr)
    if (const Object *tree = object(Member(*program, "tree")))
      pending.push_back(tree);
  while (!pending.empty()) {
    const Object &node = *pending.back();
    pending.pop_back();
    if (const auto *children = array(Member(node, "children")))
      for (const auto &child : *children)
        if (const Object *next = object(&child))
          pending.push_back(next);
    const auto entry = entries.find(Text(node, "node_id"));
    if (entry == entries.end())
      continue;
    const Object *parameters = object(Member(node, "parameters"));
    const auto effective = [&](const std::string &id) -> const CanonicalValue * {
      if (parameters != nullptr)
        if (const CanonicalValue *value = Member(*parameters, id))
          return value;
      if (const auto *declared = array(Member(*entry->second, "parameters")))
        for (const auto &parameter : *declared)
          if (const Object *row = object(&parameter); row != nullptr && Text(*row, "id") == id)
            return Member(*row, "default");
      return nullptr;
    };
    std::set<std::pair<std::string, std::string>> targets;
    if (const auto *requirements = array(Member(*entry->second, "required_capabilities")))
      for (const auto &item : *requirements) {
        const Object *requirement = object(&item);
        if (requirement == nullptr || Text(*requirement, "scope") != "target_binding" ||
            Text(*requirement, "target_parameter").empty())
          continue;
        const CanonicalValue *effectful = Member(*requirement, "effectful");
        if (effectful == nullptr || !effectful->is_bool() || !effectful->as_bool())
          continue;
        if (const Object *when = object(Member(*requirement, "when"))) {
          const CanonicalValue *value = effective(Text(*when, "parameter"));
          const CanonicalValue *equals = Member(*when, "equals");
          if (value == nullptr || equals == nullptr || *value != *equals)
            continue;
        }
        // OD-432: with `target_item_field`, each item of a list parameter.
        std::vector<const Object *> references;
        const CanonicalValue *selected = effective(Text(*requirement, "target_parameter"));
        if (const std::string field = Text(*requirement, "target_item_field"); !field.empty()) {
          const auto *items = array(selected);
          if (items == nullptr)
            return refuse("effectful node has no component reference");
          for (const auto &item : *items)
            references.push_back(object(object(&item) != nullptr ? Member(*object(&item), field) : nullptr));
        } else {
          references.push_back(object(selected));
        }
        for (const Object *reference : references) {
          if (reference == nullptr)
            return refuse("effectful node has no component reference");
          const Object *target = reference;
          if (Member(*reference, "signal_name") != nullptr) {
            if (signal_rows != nullptr && signals == nullptr)
              return refuse("captured signal bindings are invalid");
            target = nullptr;
            std::size_t matches = 0U;
            if (signals != nullptr)
              for (const auto &row : *signals)
                if (const Object *signal = object(&row);
                    signal != nullptr && Member(*signal, "reference") != nullptr &&
                    *Member(*signal, "reference") == CanonicalValue(*reference)) {
                  ++matches;
                  target = object(Member(*signal, "target"));
                }
            if (matches != 1U || target == nullptr)
              return refuse("effectful signal has no unique captured target");
            if (Member(*target, "component_id") == nullptr ||
                *Member(*target, "component_id") != MemberOr(*reference, "component_id"))
              return refuse("effectful signal target has a different component");
          }
          const std::string component = Text(*target, "component_id");
          const std::string command = Text(*target, "command_target_id");
          if (component.empty() || command.empty())
            return refuse("effectful node target is invalid");
          targets.emplace(component, command);
        }
      }
    if (!targets.empty())
      out.emplace(Text(node, "instance_id"),
                  std::vector<std::pair<std::string, std::string>>(targets.begin(), targets.end()));
  }
  return out;
}

/// production_ports.py `_require_captured_deployment`: the host still serves
/// the run's captured deployment (one L1 `targets`, an owner request). The
/// problem's text, or nullopt.
class PreviewDeploymentCheck final : public OwnerAnswerSink {
 public:
  using Done = std::function<void(std::optional<std::string>)>;
  PreviewDeploymentCheck(std::string graph_revision, std::string retained_bundle_id, Done done)
      : graph_revision_(std::move(graph_revision)), retained_bundle_id_(std::move(retained_bundle_id)),
        done_(std::move(done)) {}
  void OnAnswer(const RequestRef, const ReceiverAnswer &frame) override {
    const auto *result = std::get_if<el::Result>(&frame);
    if (result == nullptr)
      return;  // accepted, facts: the result follows
    if (!result->ok()) {
      Finish(std::get<el::LinkError>(result->outcome).message);
      return;
    }
    const CanonicalValue *identity = Member(std::get<Object>(result->outcome), "identity");
    const Object empty;
    const Object &status = identity != nullptr && identity->is_object() ? identity->as_object() : empty;
    if (Text(status, "graph_revision") != graph_revision_ || Text(status, "retained_bundle_id") != retained_bundle_id_)
      Finish(std::string("native execution owner and captured Program deployment disagree"));
    else
      Finish(std::nullopt);
  }
  void OnLinkLost(const RequestRef, const LinkLost &) override {
    Finish(std::string("the execution host connection was lost"));
  }
  void Finish(std::optional<std::string> problem) {
    if (done_) {
      auto done = std::move(done_);
      done_ = nullptr;
      done(std::move(problem));
    }
  }

 private:
  std::string graph_revision_;
  std::string retained_bundle_id_;
  Done done_;
};

}  // namespace

std::string_view CycleStateName(const CycleState state) noexcept {
  switch (state) {
    case CycleState::kIdleAfterReset:
      return "idle_after_reset";
    case CycleState::kStarting:
      return "starting";
    case CycleState::kRunning:
      return "running";
    case CycleState::kResetting:
      return "resetting";
    case CycleState::kTerminalAwaitingReset:
      return "terminal_awaiting_reset";
  }
  return "idle_after_reset";
}

CycleOwner::CycleOwner(const MonotonicClock &clock, EventLoop &loop, OwnerRequests &requests,
                       RunStarter &starter, CommandReplies &replies, StatusSink &status,
                       CycleJournal &journal, SceneTargetSource &scene_targets)
    : clock_(clock), loop_(loop), requests_(requests), starter_(starter), replies_(replies),
      status_(status), journal_(journal), scene_targets_(scene_targets) {
  loop_.SetClient(*this);
  Journal();
}

CycleOwner::~CycleOwner() {
  // An open run is closed as at a Reset: the loop's Run (with its node
  // actions, which release their store watches) before the starter's store,
  // so no action outlives the store it watches.
  if (run_.has_value()) {
    loop_.CloseRun(*run_);
    starter_.Release(*run_);
  }
  if (scene_ != nullptr)
    loop_.ForgetOwnerSink(*scene_);
  for (const auto &[id, read] : availability_reads_)
    loop_.ForgetOwnerSink(*read);
  for (const auto &read : ended_reads_)
    loop_.ForgetOwnerSink(*read);
  if (stored_command_ != nullptr)
    loop_.ForgetOwnerSink(*stored_command_);
  if (cell_source_ != nullptr)
    loop_.ForgetOwnerSink(*cell_source_);
  for (const auto &[id, check] : preview_checks_)
    loop_.ForgetOwnerSink(*check);
  for (const auto &check : ended_checks_)
    loop_.ForgetOwnerSink(*check);
  loop_.ForgetOwnerSink(*this);
}

// ---------------------------------------------------------------------------
// Intake (NM-3, OD-144, OD-214, R3).
// ---------------------------------------------------------------------------

void CycleOwner::OnOperatorCommand(OperatorCommand command) {
  if (command.kind == "node_availability") {
    StartNodeAvailability(std::move(command));
    return;
  }
  if (command.kind == "preview_node_correction") {
    StartNodePreview(std::move(command));
    return;
  }
  const std::string key = command.request_key.value_or(std::string());
  // R3: a resent key gets its kept row or its refusal back, and runs nothing.
  if (!key.empty()) {
    if (current_.has_value() && current_->request_key == key) {
      if (current_->replied)
        ReplyAccepted(command.reply_id, *current_);
      else
        replies_.Refused(command.reply_id, Error(codes::kExecutionControlCommandInProgress,
                                                 "the exact command is already in progress"));
      return;
    }
    for (const Row &row : ended_)
      if (row.request_key == key) {
        if (row.refused_at_acceptance && row.refusal.has_value())
          replies_.Refused(command.reply_id, *row.refusal);
        else
          ReplyAccepted(command.reply_id, row);
        return;
      }
  }
  // G.11: one command at a time; another meets the runner busy at once.
  if (current_.has_value()) {
    replies_.Refused(command.reply_id,
                     Error(codes::kExecutionControlIngressBusy,
                           "another Program command is in progress: " + current_->kind,
                           {{"command_in_progress", Str(current_->kind)}}));
    return;
  }
  Row row;
  row.id = next_row_++;
  row.reply_id = command.reply_id;
  row.kind = command.kind;
  row.request_key = key;
  if (command.kind == "reset_cycle") {
    // Its History outcome names what the operator asked (runtime.py
    // `_record_reset`), also when it is refused at once.
    row.reset_members = command.members;
    row.reset_run = run_;
  }
  current_ = std::move(row);
  Row &held = *current_;
  if (!Allowed(command.kind)) {
    // runtime.py `start_run` checks in this order: a cycle not Idle after an
    // explicit Reset first (`program_cycle_reset_required`), then the scene.
    if (command.kind == "start_run" && state_ != CycleState::kIdleAfterReset) {
      End(held, Error(codes::kProgramCycleResetRequired, "Program cycle is not Idle after an explicit Reset"));
      return;
    }
    if (command.kind == "start_run" && failure_.has_value() &&
        failure_->code == codes::kProgramScenePreparationFailed) {
      // The allowed-commands table's reason (runtime.py): the scene is not
      // prepared until a preparation or a Reset converges it.
      End(held, Error(codes::kProgramScenePreparationFailed, failure_->message));
      return;
    }
    End(held, Error("program_cycle_state_" + std::string(CycleStateName(state_)),
                    "the Program cycle is " + std::string(CycleStateName(state_))));
    return;
  }
  if (command.kind == "start_run") {
    StartRun(held, command);
    return;
  }
  if (command.kind == "reset_cycle") {
    StartReset(held, command);
    return;
  }
  if (command.kind == "apply_recovery_action" && owner_ != nullptr) {
    // runtime.py 6201-6250: an offer's `reset_cycle` authorizes the ordinary
    // Reset, which owns stopping, settlement and restoration; it is this
    // action's, with the key's nested-Reset part (request_keys.py
    // Part.NESTED_RESET = 3), no options, the current cycle and claim.
    const std::string offer_id = Text(command.members, "offer_id");
    const CanonicalValue *revision = Member(command.members, "offer_revision");
    if (Text(command.members, "action_id") == "reset_cycle")
      for (const auto &offer : owner_->Offers()) {
        if (offer.offer_id != offer_id || revision == nullptr || !revision->is_number() ||
            static_cast<double>(offer.offer_revision) != revision->as_number() ||
            std::find(offer.actions.begin(), offer.actions.end(), "reset_cycle") == offer.actions.end())
          continue;
        const auto nested = WithKeyPart(key, 3U);
        const CanonicalValue *claim_generation = claim_.has_value() ? Member(*claim_, "claim_generation") : nullptr;
        OperatorCommand reset = command;
        reset.kind = "reset_cycle";
        reset.members = {{"request_key", Str(nested.value_or(key))},
                         {"source_label", Member(command.members, "source_label") != nullptr
                                              ? *Member(command.members, "source_label")
                                              : CanonicalValue()},
                         {"program_run_id", run_.has_value() ? Count(*run_) : CanonicalValue()},
                         {"expected_cycle_generation", Count(generation_)},
                         {"expected_claim_generation",
                          claim_generation != nullptr ? *claim_generation : CanonicalValue()}};
        held.nested_reset_key = nested.value_or(key);
        held.reset_members = reset.members;
        held.reset_run = run_;
        StartReset(held, reset);
        return;
      }
  }
  if (command.kind == "prepare_applied_scene") {
    StartScenePreparation(held, command);
    return;
  }
  if (const auto action = StoredValueCommand::ActionOf(command.kind)) {
    StartStoredValueCommand(held, *action, command);
    return;
  }
  const auto kind = RunCommandKind(command);
  if (!kind.has_value() || owner_ == nullptr) {
    End(held, Error(codes::kProgramSelectionInvalid, "unknown Program command '" + command.kind + "'"));
    return;
  }
  // Applied by the run at the start of its next tick (RB-02); the reply is
  // its first step or its refusal there (as the runner's tick intent).
  // The command's own key rides with it: the run sends today's selection
  // and attention requests under it (program_run_owner.py `request_key`).
  if (!held.request_key.empty() && Member(command.members, "request_key") == nullptr)
    command.members.emplace_back("request_key", Str(held.request_key));
  // runtime.py `_control_effect` (5103-5180): a runtime control naming the
  // current run is accepted before its effect ("applying" for a value
  // write, else "admitting"); the run's refusal then ends the accepted row
  // refused (`an_accepted_command_ends_refused_or_unknown_as_the_journal_
  // records_it`). A recovery action and Execute after Halt are checked by
  // the run before their acceptance, as the runner's.
  // runtime.py `_control_effect` (5163-5175): fence runtime controls other
  // than start_motion/resume_motion on `expected_run_revision` before
  // acceptance so a stale write/manual_result/resume_halt ends refused with
  // accepted_at_ns == null.
  if (*kind == "write_runtime_blackboard" || *kind == "manual_result" || *kind == "resume_halt" ||
      *kind == "prepare_manual_handover") {
    if (const CanonicalValue *expected = Member(command.members, "expected_run_revision");
        expected != nullptr &&
        !(expected->is_number() && expected->as_number() == static_cast<double>(owner_->revision()))) {
      End(held, TypedError{std::string(codes::kProgramRuntimeControlStale),
                           "Program run changed before runtime control admission",
                           {{"expected_run_revision", *expected},
                            {"current_run_revision", Count(owner_->revision())}},
                           {}});
      return;
    }
  }
  if (*kind == "write_runtime_blackboard" || *kind == "manual_result" || *kind == "resume_motion" ||
      *kind == "start_motion" || *kind == "prepare_manual_handover")
    Accept(held, *kind == "write_runtime_blackboard" ? "applying" : "admitting");
  owner_->Post(RunCommand{held.id, *kind, std::move(command.members)});
  Changed();
}

bool CycleOwner::Allowed(const std::string_view kind) const {
  // runtime.py `_cycle_status_projection` allowed_by_state, without R2's
  // reconciliation and `recovery_required`.
  if (kind == "start_run")
    return state_ == CycleState::kIdleAfterReset &&
           !(failure_.has_value() && failure_->code == "program_scene_preparation_failed");
  if (kind == "reset_cycle")
    return state_ == CycleState::kIdleAfterReset || state_ == CycleState::kRunning ||
           state_ == CycleState::kTerminalAwaitingReset;
  if (kind == "prepare_applied_scene")
    return true;  // its own refusal (`authoring_not_ready`) below
  if (StoredValueCommand::ActionOf(kind).has_value())
    return true;  // runtime.py `_persistent_edit`: not gated by the cycle state
  return state_ == CycleState::kRunning;
}

// ---------------------------------------------------------------------------
// Run start (R13; JR-40, MR-86).
// ---------------------------------------------------------------------------

void CycleOwner::StartRun(Row &row, const OperatorCommand &command) {
  // runtime.py `start_run` (R13, RP-08). The run number is the cycle
  // generation, announced once the claim is held (K-6, MR-86).
  for (const char *member : {"expected_applied_record_digest", "scenario_id", "source_document_digest"})
    if (const CanonicalValue *value = Member(command.members, member); value == nullptr || !value->is_string()) {
      End(row, Error(codes::kProgramSelectionInvalid, std::string("start_run names no ") + member));
      return;
    }
  run_ = generation_;
  start_scope_.reset();
  stop_requested_ = false;
  failure_.reset();
  prior_scene_failure_.reset();
  claim_.reset();
  terminal_reference_.reset();
  described_.reset();
  start_members_ = command.members;
  phase_ = Phase::kOpening;
  // Accepted (OD-214): what follows asks other processes.
  Accept(row, "admitting");
  start_step_ = StartStep::kApplied;
  SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "applied_selection", {});
}

TypedError CycleOwner::StartedThenFailed(TypedError cause) const {
  // runtime.py `start_run`: a held Program-cycle claim is an accepted start,
  // so its later failure is `program_run_started_then_failed`, naming the
  // cause and that a Reset is needed.
  Object details = cause.details;
  details.emplace_back("cause_code", Str(cause.code));
  details.emplace_back("cause_message", Str(cause.message));
  details.emplace_back("program_run_id", run_.has_value() ? Count(*run_) : CanonicalValue());
  const CanonicalValue *generation = claim_.has_value() ? Member(*claim_, "claim_generation") : nullptr;
  details.emplace_back("claim_generation", generation != nullptr ? *generation : CanonicalValue());
  details.emplace_back("needs_reset", CanonicalValue(true));
  details.emplace_back("cause_producer",
                       Str(cause.producer.empty() ? std::string("program_runner") : cause.producer));
  const std::string run = run_.has_value() ? std::to_string(*run_) : std::string();
  return Error(codes::kProgramRunStartedThenFailed,
               "Program run " + run + " started, then failed: " + cause.message +
                   ". Reset the Program cycle before another Run.",
               std::move(details));
}

void CycleOwner::StartRefused(TypedError refusal) {
  // Before the claim nothing was acquired: the cycle stays Idle. After it,
  // the failed start is terminal and a Reset releases the claim.
  phase_ = Phase::kNone;
  if (claim_.has_value()) {
    refusal = StartedThenFailed(std::move(refusal));
    failure_ = refusal;
    SetState(CycleState::kTerminalAwaitingReset);
  } else {
    owner_.reset();
    run_.reset();
    // cycle_journal.py `cancel_rejected_acquire`: the command clears, the key stays.
    if (lifecycle_kind_ == "program_run")
      lifecycle_kind_.reset();
    SetState(CycleState::kIdleAfterReset);
  }
  if (Row *row = Current())
    End(*row, std::move(refusal));
}

void CycleOwner::StartAnswer(const Object &reply) {
  // The manager element's reads answer `{read, value}` (S1.10).
  const CanonicalValue *read = Member(reply, "read");
  const CanonicalValue *inner = read != nullptr ? Member(reply, "value") : nullptr;
  const Object &value = inner != nullptr && inner->is_object() ? inner->as_object() : reply;
  const auto text = [&](const Object &object, const std::string_view name) {
    const CanonicalValue *member = Member(object, name);
    return member != nullptr && member->is_string() ? member->as_string() : std::string();
  };
  Row *row = Current();
  switch (start_step_) {
    case StartStep::kApplied: {
      const CanonicalValue *source = Member(value, "source");
      if (source == nullptr || !source->is_object() ||
          text(source->as_object(), "record_digest") != text(start_members_, "expected_applied_record_digest") ||
          text(value, "scenario_id") != text(start_members_, "scenario_id") ||
          text(value, "source_document_digest") != text(start_members_, "source_document_digest")) {
        StartRefused(Error(codes::kProgramRunAppliedSelectionStale, "Applied Program changed before Run admission"));
        return;
      }
      const CanonicalValue *draft = Member(start_members_, "draft_program_revision");
      const CanonicalValue *applied_revision = Member(value, "program_revision");
      if (draft == nullptr || applied_revision == nullptr ||
          content_identity::canonical_json(*draft) != content_identity::canonical_json(*applied_revision)) {
        StartRefused(Error(codes::kProgramRunDraftAppliedMismatch, "Draft and Applied Program revisions differ"));
        return;
      }
      // The selection names identities; each artifact is read by the
      // identity it named (S1.10b).
      applied_selection_ = value;
      applied_ = value;
      start_step_ = StartStep::kAppliedProgram;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "applied_program",
                       {{"program_revision", *applied_revision}});
      return;
    }
    case StartStep::kAppliedProgram: {
      // The selection's `program` names the revision; the artifact replaces it.
      const CanonicalValue *program = Member(value, "program");
      if (program == nullptr) {
        StartRefused(Error(codes::kExecutionCommandResponseInvalid, "applied_program omitted its Program"));
        return;
      }
      PutMember(applied_, "program", *program);
      const CanonicalValue *binding = Member(applied_selection_, "program_binding_id");
      if (binding == nullptr || !binding->is_string()) {
        StartRefused(Error(codes::kExecutionCommandResponseInvalid,
                           "the Applied selection names no Program binding"));
        return;
      }
      start_step_ = StartStep::kAppliedBinding;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "applied_binding",
                       {{"program_binding_id", *binding}});
      return;
    }
    case StartStep::kAppliedBinding: {
      const CanonicalValue *binding = Member(value, "program_binding");
      if (binding == nullptr) {
        StartRefused(Error(codes::kExecutionCommandResponseInvalid,
                           "applied_binding omitted its Program binding"));
        return;
      }
      PutMember(applied_, "program_binding", *binding);
      // The retained model map the frame facts are derived from (runtime.py
      // `program_frame_facts`; the Manager no longer ships them).
      const CanonicalValue *bundle = Member(applied_selection_, "retained_bundle_id");
      if (bundle == nullptr || !bundle->is_string()) {
        StartRefused(Error(codes::kProgramAppliedSelectionInvalid,
                           "the Applied selection names no retained bundle"));
        return;
      }
      start_step_ = StartStep::kModelMap;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "retained_model_map",
                       {{"retained_bundle_id", *bundle}});
      return;
    }
    case StartStep::kModelMap: {
      PutMember(applied_, "retained_model_map", CanonicalValue(value));
      // The Manager graph the simulator check reads (runtime.py
      // `_simulation_context_requirement`: `manager_graph()`).
      start_step_ = StartStep::kManagerGraph;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "manager_graph", {});
      return;
    }
    case StartStep::kManagerGraph: {
      PutMember(applied_, "manager_graph", CanonicalValue(value));
      start_step_ = StartStep::kEnvironment;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "node_environment", {});
      return;
    }
    case StartStep::kEnvironment: {
      node_environment_ = value;
      // The Deployment's rules as F6 pushed them (runtime.py read the host's
      // rule catalog, `_applied_global_rule_ids`).
      CanonicalValue::Array rules;
      for (const auto &[rule_id, read_keys] : rule_catalog_)
        rules.emplace_back(Object{{"rule_id", Str(rule_id)}, {"read_keys", read_keys}});
      PutMember(applied_, "rule_catalog", CanonicalValue(std::move(rules)));
      auto described = starter_.Describe(*run_, start_members_, applied_, node_environment_);
      if (auto *refused = std::get_if<TypedError>(&described)) {
        StartRefused(std::move(*refused));
        return;
      }
      described_ = std::move(std::get<RunStarter::Described>(described));
      // L3 (S2.6): the model receiver's link, made at the first run start
      // whose Program has a model node; the run's model context with it.
      if (model_link_ != nullptr)
        if (auto refused = model_link_->ConnectFor(applied_)) {
          StartRefused(std::move(*refused));
          return;
        }
      model_context_ = ModelRunContext::FromAppliedSelection(applied_);
      // The readiness gate (`_require_run_readiness("can_execute")`) with the
      // engine's own cycle facts (G2).
      start_step_ = StartStep::kReadiness;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "run_readiness",
                       {{"program_cycle", CanonicalValue(Object{{"state", Str(CycleStateName(state_))},
                                                               {"resume_halt_allowed", CanonicalValue(false)}})}});
      return;
    }
    case StartStep::kReadiness: {
      const CanonicalValue *can = Member(value, "can_execute");
      if (can == nullptr || !can->is_bool() || !can->as_bool()) {
        // The first blocked reason, with its details (runtime.py).
        // Readiness refuses with a reason (runtime.py reads `reasons[0]`);
        // a refusal without one is a malformed reply.
        TypedError refusal = Error(codes::kExecutionCommandResponseInvalid,
                                   "run readiness refused Execute without a reason");
        if (const CanonicalValue *reasons = Member(value, "blocked_reasons");
            reasons != nullptr && reasons->is_array() && !reasons->as_array().empty() &&
            reasons->as_array().front().is_object()) {
          const Object &first = reasons->as_array().front().as_object();
          refusal.code = text(first, "code");
          refusal.message = text(first, "message");
          refusal.details.clear();
          for (const auto &[name, member] : first)
            if (name != "code" && name != "message")
              refusal.details.emplace_back(name, member);
        }
        StartRefused(std::move(refusal));
        return;
      }
      // The end-effector TCP check (`_require_end_effector_tcps`).
      start_step_ = StartStep::kTargets;
      SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("run")}}, "targets", {});
      return;
    }
    case StartStep::kTargets: {
      const CanonicalValue *targets = Member(value, "targets");
      const CanonicalValue *components =
          targets != nullptr && targets->is_object() ? Member(targets->as_object(), "components") : nullptr;
      if (components == nullptr || !components->is_array()) {
        StartRefused(Error(codes::kExecutionCommandResponseInvalid,
                           "execution targets omitted their component inventory"));
        return;
      }
      for (const auto &component : components->as_array()) {
        if (!component.is_object())
          continue;
        const CanonicalValue *rows = Member(component.as_object(), "targets");
        if (rows == nullptr || !rows->is_array())
          continue;
        for (const auto &target : rows->as_array()) {
          if (!target.is_object() || text(target.as_object(), "presentation") != "motion")
            continue;
          const CanonicalValue *command = Member(target.as_object(), "command");
          const CanonicalValue *tcp = command != nullptr && command->is_object()
                                          ? Member(command->as_object(), "tcp_frame")
                                          : nullptr;
          if (tcp == nullptr || tcp->is_null()) {
            const std::string robot = text(component.as_object(), "controllable_component_id");
            StartRefused(Error(codes::kProgramEndEffectorTcpUnavailable,
                               robot + " has no end-effector TCP: the tool on its flange has no TCP",
                               {{"controllable_component_id", Str(robot)}}));
            return;
          }
        }
      }
      targets_ = value;  // RunStarter::Admitted (S2.7)
      // Stored values reconciled before any claim (a refusal refuses Run).
      if (auto refused = starter_.ReconcileStoredValues(applied_)) {
        StartRefused(std::move(*refused));
        return;
      }
      Claim();
      return;
    }
    case StartStep::kClaim: {
      const CanonicalValue *claim = Member(value, "claim");
      if (claim == nullptr || !claim->is_object()) {
        StartRefused(Error(codes::kExecutionCommandResponseInvalid, "the cell claim reply omitted its claim"));
        return;
      }
      // "Only a claim of this exact intent is this acquisition's"
      // (cell_admission.py `acquire`), as the Reset's claim.
      // A receipt that names no intent is no proof either (the host's
      // receipt always names it).
      const CanonicalValue *intent = Member(claim->as_object(), "intent");
      if (intent == nullptr || !start_claim_intent_.has_value() ||
          content_identity::canonical_json(*intent) !=
              content_identity::canonical_json(CanonicalValue(*start_claim_intent_))) {
        StartRefused(Error(codes::kProgramCycleReconciliationRequired,
                           "the cell claim receipt does not match the run start's intent"));
        return;
      }
      claim_ = claim->as_object();
      Journal();
      if (row != nullptr)
        OnStep(row->id, "starting_run");
      // Re-read Applied once the claim excludes any Apply (runtime.py).
      start_step_ = StartStep::kReapplied;
      SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "applied_selection", {});
      return;
    }
    case StartStep::kReapplied: {
      if (content_identity::canonical_json(CanonicalValue(value)) !=
          content_identity::canonical_json(CanonicalValue(applied_selection_))) {
        StartRefused(Error(codes::kProgramRunAppliedSelectionStale, "Applied Program changed during Run admission"));
        return;
      }
      if (auto refused = starter_.ReconcileStoredValues(applied_)) {  // the backstop after the claim
        StartRefused(std::move(*refused));
        return;
      }
      // The capture (`register_program_run_capture` = `open_run`).
      const CanonicalValue *generation = Member(*claim_, "claim_generation");
      Object members = described_->open_run;
      members.emplace_back("schema_version", Str("manyforge.program_run_execution_capture.v2"));
      members.emplace_back("claim_generation", generation != nullptr ? *generation : CanonicalValue());
      members.emplace_back("program_run_id", Count(*run_));
      start_step_ = StartStep::kCapture;
      SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("run")}}, "open_run", std::move(members));
      return;
    }
    case StartStep::kCapture:
      // OD-429: the run exists on L1 from this answer, which carries its
      // starting scope (F3's value); later changes come as F3.
      if (const CanonicalValue *scope = Member(value, "run_scope"); scope != nullptr && scope->is_object()) {
        start_scope_ = scope->as_object();
        // JR-40: a Stop accepted during `starting` is in this scope.
        if (const CanonicalValue *hold = Member(*start_scope_, "program_run_hold"); hold != nullptr && hold->is_object())
          if (const CanonicalValue *frozen = Member(hold->as_object(), "frozen");
              frozen != nullptr && frozen->is_string() && frozen->as_string() == "program_end")
            stop_requested_ = true;
      }
      Opened();
      return;
  }
}

void CycleOwner::Claim() {
  // The claim is the Run's first Kernel action (1.15.2): its intent as the
  // runner's, the admission generation from F8 (claim evidence only).
  const Object *cell = loop_.LatestFact(CellFactKey());
  const CanonicalValue *generation = cell != nullptr ? Member(*cell, "admission_generation") : nullptr;
  if (generation == nullptr) {
    StartRefused(Error(codes::kAuthoringNotReady, "the authoring admission generation (F8) is not known yet"));
    return;
  }
  const CanonicalValue *key = Member(start_members_, "request_key");
  const Object intent{
      {"claim_kind", Str("program_cycle")},
      {"owner_role", Str("program_runner")},
      {"owner_transaction_id", Count(*run_)},
      {"request_key", key != nullptr ? *key : CanonicalValue()},
      {"expected_admission_generation", *generation},
      {"scope", CanonicalValue(Object{{"resources", CanonicalValue(CanonicalValue::Array{})},
                                      {"configurations", CanonicalValue(CanonicalValue::Array{})}})},
      {"program_cycle_evidence",
       CanonicalValue(Object{{"draft_program_revision",
                              Member(start_members_, "draft_program_revision") != nullptr
                                  ? *Member(start_members_, "draft_program_revision")
                                  : CanonicalValue()},
                             {"applied_program_revision",
                              Member(applied_, "program_revision") != nullptr ? *Member(applied_, "program_revision")
                                                                               : CanonicalValue()}})},
      {"intervention_evidence", CanonicalValue()}};
  // cycle_journal.py `begin_acquire`: the run's command and its key.
  lifecycle_kind_ = "program_run";
  causal_key_ = key != nullptr && key->is_string() ? std::optional<std::string>(key->as_string()) : std::nullopt;
  SetState(CycleState::kStarting);
  if (Row *row = Current())
    OnStep(row->id, "claiming");
  start_step_ = StartStep::kClaim;
  start_claim_intent_ = intent;
  SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("run")}}, "cell_admission_acquire",
                   {{"request", CanonicalValue(intent)}});
}

Object CycleOwner::KernelCycleStatus() const {
  // `_kernel_cycle_status`: the six-field shape the Kernel validates Reset
  // proofs against (OD-139; cell_admission_command_codec `CycleStatus`).
  const CanonicalValue *claim_generation = claim_.has_value() ? Member(*claim_, "claim_generation") : nullptr;
  return {{"cycle_generation", Count(generation_)},
          {"state", Str(CycleStateName(state_))},
          {"program_run_id",
           run_.has_value() && claim_.has_value() ? Count(*run_) : CanonicalValue()},
          {"cycle_claim_generation", claim_generation != nullptr ? *claim_generation : CanonicalValue()},
          {"terminal_or_settlement_reference",
           terminal_reference_.has_value() ? Str(*terminal_reference_) : CanonicalValue()},
          {"accepted_reset",
           state_ == CycleState::kResetting && !reset_request_key_.empty()
               ? CanonicalValue(Object{
                     {"request_key", Str(reset_request_key_)},
                     {"request_payload_digest", Str(reset_payload_digest_)},
                     {"reload_initial_scene", CanonicalValue(reload_initial_scene_)},
                     {"reset_robot_position", CanonicalValue(reset_robot_position_)},
                     {"reset_claim_generation",
                      reset_claim_.has_value() && Member(*reset_claim_, "claim_generation") != nullptr
                          ? *Member(*reset_claim_, "claim_generation")
                          : CanonicalValue()}})
               : CanonicalValue()}};
}

void CycleOwner::OnUnroutedRunFact(const RunId run, const el::Fact &fact) {
  // JR-40: a Stop during `starting` is kept in memory; the record follows.
  if (state_ != CycleState::kStarting || run_ != run || fact.fact != el::kFactRunScope)
    return;
  if (const CanonicalValue *hold = Member(fact.value, "program_run_hold");
      hold != nullptr && hold->is_object())
    if (const CanonicalValue *frozen = Member(hold->as_object(), "frozen");
        frozen != nullptr && frozen->is_string() && frozen->as_string() == "program_end")
      stop_requested_ = true;
}

void CycleOwner::Opened() {
  phase_ = Phase::kNone;
  RunOwnerSetup setup_owner = std::move(described_->owner);
  setup_owner.program_run_id = *run_;
  setup_owner.history = history_;
  setup_owner.fault_latch = fault_latch_;
  setup_owner.model_context = model_context_.has_value() ? &*model_context_ : nullptr;
  // The offers' fences (runtime.py `_run_recovery_fences`, from the Applied
  // selection, the deployment identity and the claim's admission
  // generation) and clocks.
  setup_owner.cycle_generation = generation_;
  if (const CanonicalValue *claim_generation = claim_.has_value() ? Member(*claim_, "claim_generation") : nullptr;
      claim_generation != nullptr && claim_generation->is_number())
    setup_owner.claim_generation = static_cast<std::uint64_t>(claim_generation->as_number());
  // ExecutableProgramRun's construction (program_run_owner.py 1498, at the
  // host start after the capture): an effectful target the rule cannot
  // resolve fails the start; the claim is held, so the cycle is terminal.
  auto effects = EffectTargets(applied_, node_environment_);
  if (auto *refused = std::get_if<TypedError>(&effects)) {
    failure_ = *refused;
    SetState(CycleState::kTerminalAwaitingReset);
    if (Row *row = Current())
      End(*row, std::move(*refused));
    return;
  }
  setup_owner.effect_targets = std::move(std::get<EffectTargetMap>(effects));
  if (const CanonicalValue *binding = Member(applied_, "program_binding"); binding != nullptr && binding->is_object())
    if (const CanonicalValue *targets = Member(binding->as_object(), "target_bindings");
        targets != nullptr && targets->is_array())
      setup_owner.target_bindings = targets->as_array();
  setup_owner.clock = &clock_;
  if (history_ != nullptr)
    setup_owner.utc = [history = history_] { return history->UtcNow(); };
  {
    // runtime.py `_run_recovery_fences` (2439-2467, after the claim): the
    // Applied selection's generation and the execution host's publication
    // generation, from the start's targets read (the runner's
    // `kernel.identity()`), which must serve the Applied bundle and graph;
    // otherwise the start fails after the claim.
    const CanonicalValue *source = Member(applied_selection_, "source");
    const CanonicalValue *identity = Member(targets_, "identity");
    const auto positive = [](const CanonicalValue *object, const std::string_view name) -> std::optional<CanonicalValue> {
      const CanonicalValue *value = object != nullptr && object->is_object() ? Member(object->as_object(), name) : nullptr;
      if (value == nullptr || !value->is_number() || value->as_number() < 1.0 ||
          value->as_number() != static_cast<double>(static_cast<std::uint64_t>(value->as_number())))
        return std::nullopt;
      return *value;
    };
    const auto same = [&](const std::string_view name) {
      const CanonicalValue *ours = Member(applied_selection_, name);
      const CanonicalValue *theirs = identity != nullptr && identity->is_object() ? Member(identity->as_object(), name) : nullptr;
      return ours != nullptr && theirs != nullptr && *ours == *theirs;
    };
    const auto program_generation = positive(source, "source_generation");
    const auto deployment_generation = positive(identity, "active_publication_generation");
    if (!same("retained_bundle_id") || !same("graph_revision") || !program_generation || !deployment_generation) {
      // After the claim: a start that failed (StartRefused, the claim held).
      StartRefused(Error(codes::kProgramRunRecoveryFenceUnavailable,
                         "current owners did not provide exact recovery generations"));
      return;
    }
    const CanonicalValue *intent = claim_.has_value() ? Member(*claim_, "intent") : nullptr;
    const CanonicalValue *epoch =
        intent != nullptr && intent->is_object() ? Member(intent->as_object(), "expected_admission_generation") : nullptr;
    setup_owner.recovery_fences = {
        {"program_generation", *program_generation},
        {"deployment_generation", *deployment_generation},
        {"scene_admission_epoch", epoch != nullptr && epoch->is_number() ? *epoch : Count(0U)},
        {"pose_source_apply_generation", Count(0U)}};
  }
  owner_ = std::make_unique<RunOwner>(std::move(setup_owner), requests_, *this, *this);
  // The cell-level source ends where the run's begins (runtime.py
  // `_start_bbkey_publication`: previous sources end here).
  if (cell_source_ != nullptr)
    cell_source_->Retire();
  starter_.Admitted(*run_, targets_, claim_.has_value() ? *claim_ : Object{});
  auto built = starter_.Build(*run_, *owner_, keys_);
  Row *row = Current();
  if (auto *refused = std::get_if<TypedError>(&built)) {
    *refused = StartedThenFailed(std::move(*refused));
    failure_ = *refused;
    SetState(CycleState::kTerminalAwaitingReset);
    if (row != nullptr)
      End(*row, std::move(*refused));
    return;
  }
  RunSetup setup = std::move(std::get<RunSetup>(built));
  setup.program_run_id = *run_;
  setup.observer = owner_.get();
  setup.holds = owner_.get();
  auto opened = loop_.OpenRun(std::move(setup));
  if (auto *refused = std::get_if<TypedError>(&opened)) {
    *refused = StartedThenFailed(std::move(*refused));
    failure_ = *refused;
    SetState(CycleState::kTerminalAwaitingReset);
    if (row != nullptr)
      End(*row, std::move(*refused));
    return;
  }
  owner_->Attach(*std::get<Run *>(opened));
  // The run's scope as the host pushed it during the start (what is held
  // until its groups are started), before its first tick.
  if (start_scope_.has_value())
    owner_->StartFromScope(*start_scope_);
  owner_->StartFromActiveTcp([this](const FactKey &key) { return loop_.LatestFact(key); });
  start_scope_.reset();
  // The new run's `interrupt_state.*` keys start from the rules' latest F6
  // (interrupt_state_mirror.py seeds each run's store from the mirror).
  for (const auto &[rule, keys] : rule_catalog_) {
    static_cast<void>(keys);
    owner_->OnRuleState(rule, loop_.LatestFact(MakeFactKey(std::string(el::kFactRuleState),
                                                           {{"rule_id", CanonicalValue(rule)}})));
  }
  journal_.SetRun(*run_, owner_->revision(),
                  content_identity::canonical_json(CanonicalValue(owner_->StatusObject())), false);
  SetState(CycleState::kRunning);
  if (history_ != nullptr) {
    // runtime.py `_record_run_started`: the run, the Applied Program it runs
    // and who started it (OD-381 P2).
    Object facts;
    const auto add = [&facts](const char *name, const Object &from, const char *member) {
      if (const CanonicalValue *value = Member(from, member); value != nullptr && value->is_string())
        facts.emplace_back(name, *value);
    };
    add("scenario_id", start_members_, "scenario_id");
    add("program_revision", applied_, "program_revision");
    add("applied_record_digest", start_members_, "expected_applied_record_digest");
    add("program_binding_id", applied_, "program_binding_id");
    add("request_key", start_members_, "request_key");
    add("source_label", start_members_, "source_label");
    history_->RunEvent(*run_, "program_run_started", "started", std::move(facts));
  }
  if (row != nullptr)
    End(*row, std::nullopt);
  if (stop_requested_)
    owner_->EndRun(std::nullopt);  // JR-40: the Stop that came during starting
}

// ---------------------------------------------------------------------------
// Reset (R1, RP-14; the typed Reset cause, plan §4).
// ---------------------------------------------------------------------------

void CycleOwner::StartReset(Row &row, const OperatorCommand &command) {
  // runtime.py 7042-7054, 7182-7192, 7242-7252, 7417-7449: Reset must
  // identify the current Program cycle by cycle_generation (required: absent
  // or null is stale), program_run_id, expected_claim_generation, and
  // terminal_reference / settlement_evidence_digest.
  const auto absent_or_null = [&](const std::string_view name) {
    const CanonicalValue *v = Member(command.members, name);
    return v == nullptr || v->is_null();
  };
  const auto matches_uint = [&](const std::string_view name, const std::uint64_t expected) {
    const CanonicalValue *v = Member(command.members, name);
    return v != nullptr && v->is_number() && v->as_number() == static_cast<double>(expected);
  };
  const auto matches_string = [&](const std::string_view name, const std::string &expected) {
    const CanonicalValue *v = Member(command.members, name);
    return v != nullptr && v->is_string() && v->as_string() == expected;
  };
  if (!matches_uint("expected_cycle_generation", generation_)) {
    End(row, Error(codes::kProgramCycleResetStale, "Reset does not identify the current Program cycle"));
    return;
  }
  if (!claim_.has_value() && !run_.has_value()) {
    // Idle cycle (runtime.py 7046-7049): none of the run/claim/terminal
    // fences may be populated.
    if (!absent_or_null("program_run_id") || !absent_or_null("expected_claim_generation") ||
        !absent_or_null("terminal_reference") || !absent_or_null("settlement_evidence_digest")) {
      End(row, Error(codes::kProgramCycleResetStale, "Reset does not identify the current idle cycle"));
      return;
    }
  } else {
    // Non-idle cycle (runtime.py 7418-7449).
    const bool run_ok =
        run_.has_value() ? matches_uint("program_run_id", *run_) : absent_or_null("program_run_id");
    const CanonicalValue *claim_gen = claim_.has_value() ? Member(*claim_, "claim_generation") : nullptr;
    const bool claim_ok = (claim_gen != nullptr && claim_gen->is_number())
                              ? matches_uint("expected_claim_generation",
                                             static_cast<std::uint64_t>(claim_gen->as_number()))
                              : absent_or_null("expected_claim_generation");
    bool terminal_ok = true;
    if (state_ == CycleState::kTerminalAwaitingReset) {
      if (terminal_reference_.has_value()) {
        terminal_ok = matches_string("terminal_reference", *terminal_reference_) &&
                      matches_string("settlement_evidence_digest", *terminal_reference_);
      } else {
        terminal_ok = absent_or_null("terminal_reference") && absent_or_null("settlement_evidence_digest");
      }
    } else if (state_ == CycleState::kRunning) {
      terminal_ok = absent_or_null("terminal_reference") && absent_or_null("settlement_evidence_digest");
    }
    if (!run_ok || !claim_ok || !terminal_ok) {
      End(row, Error(codes::kProgramCycleResetStale, "Reset does not identify the current Program cycle"));
      return;
    }
  }
  // The Reset request's own members (`ProgramCycleResetRequest`,
  // headless_api models.py 833-848), forwarded as sent.
  const Object &chosen = command.members;
  reload_initial_scene_ = Flag(chosen, "reload_initial_scene");
  reset_robot_position_ = Flag(chosen, "reset_robot_position");
  reset_stored_values_ = Flag(chosen, "reset_stored_values");
  expected_deployment_identity_.reset();
  if (reset_robot_position_) {
    // runtime.py `_require_reset_robot_position_available` (6768-6784):
    // refused before any effect when the capability is unavailable, now
    // from the pushed F19 (OD-415 NM-6); its identity is the one the
    // position reset names.
    const Object *capability = loop_.LatestFact(ResetPositionFactKey());
    const CanonicalValue *available = capability != nullptr ? Member(*capability, "available") : nullptr;
    if (available == nullptr || !available->is_bool() || !available->as_bool()) {
      const CanonicalValue *reason = capability != nullptr ? Member(*capability, "reason") : nullptr;
      End(row, Error(codes::kProgramCycleResetPositionUnavailable,
                     reason != nullptr && reason->is_string()
                         ? reason->as_string()
                         : std::string("Position-reset capability is unavailable (not pushed yet)")));
      return;
    }
    const CanonicalValue *identity = Member(*capability, "expected_deployment_identity");
    if (identity != nullptr && identity->is_object())
      expected_deployment_identity_ = identity->as_object();
  }
  // The accepted occurrence (`_accepted_reset_context`, 6718-6736): the
  // Reset's key and the digest of its request payload (`_digest`, 1593).
  reset_request_key_ = row.nested_reset_key.empty() ? row.request_key : row.nested_reset_key;
  reset_payload_digest_ = content_identity::sha256_digest(
      content_identity::canonical_json(CanonicalValue(command.members)));
  reset_claim_.reset();
  reset_claim_intent_.reset();
  applied_check_pending_ = false;
  applied_checked_ = false;
  reset_applied_.reset();
  // cycle_journal.py `begin_resetting` / `begin_idle_resetting` /
  // `resume_resetting`: a run's Reset, or an idle Reset with an effect
  // selected, records the Reset and its key; an idle Reset of the stored
  // values alone (`publish_idle_reset`) leaves both.
  refused_reset_kind_ = lifecycle_kind_;
  refused_reset_key_ = causal_key_;
  if (run_.has_value() || reload_initial_scene_ || reset_robot_position_ || state_ != CycleState::kIdleAfterReset) {
    lifecycle_kind_ = "program_reset";
    causal_key_ = reset_request_key_;
  }
  // OD-457: the accepted Reset releases every failure hold of its run, by
  // the operator's key (an offer's nested Reset: the offer action's key).
  if (run_.has_value())
    RecordFailureRelease({*run_, std::nullopt, 0U, row.request_key});
  // The phase before the state: a published Resetting frame always names
  // its phase (headless program_cycle.py "Resetting Program cycle requires
  // its phase").
  phase_ = Phase::kStopping;
  SetState(CycleState::kResetting);
  if (owner_ != nullptr &&
      (!RunStateTerminal(owner_->state()) || (claim_.has_value() && !reset_containment_settled_))) {
    // Accepted, but answered only once its Stop is sent: the Stop goes to
    // the host before the status is built and before the reply, which then
    // follows the read model (OD-467 (1)).
    row.replied = true;
    Accept(row, "stopping");
    // The engine's own Program Stop: the host ends the run (F3
    // `program_end`), the run owner ends the tree and reports its end.
    // Today's members (production_ports.py 3857-3865): the Reset's key with
    // its Forced Program End part (request_keys.py Part.RESET_FORCED_END = 1);
    // the reason stays local.
    reset_stop_ = SendCycleRequest(
        LinkId::kExecutionHost, {{"kind", Str("run")}}, "stop_program_run",
        {{"request",
          CanonicalValue(Object{{"request_context",
                                 CanonicalValue(Object{{"request_key", Str(WithKeyPart(reset_request_key_, 1U)
                                                                               .value_or(reset_request_key_))},
                                                       {"source_label", Str("manyforge_behavior")}})},
                                {"program_run_id", Count(*run_)}})}});
    // A refused send ended the row (ResetFailed): it is the newest ended.
    const Row &answered = current_.has_value() ? *current_ : ended_.front();
    ReplyAccepted(answered.reply_id, answered);
    return;
  }
  Accept(row, "stopping");
  ResetNext();
}

void CycleOwner::ResetNext() {
  Row *row = Current();
  switch (phase_) {
    case Phase::kStopping:
      phase_ = Phase::kSettling;
      if (row != nullptr)
        OnStep(row->id, "settling");
      if (owner_ != nullptr && !RunStateTerminal(owner_->state()))
        return;  // OnRunEnded continues
      [[fallthrough]];
    case Phase::kSettling:
      // runtime.py 7708-7713: the run's controls record the Reset once
      // (`mark_reset`), attributed to the Reset's key and source.
      if (owner_ != nullptr && !reset_request_key_.empty()) {
        const CanonicalValue *label =
            row != nullptr && row->reset_members.has_value() ? Member(*row->reset_members, "source_label") : nullptr;
        owner_->MarkReset(reset_request_key_, label != nullptr ? *label : CanonicalValue());
      }
      if (run_.has_value() && !host_run_closed_) {
        // runtime.py 7700-7707 (`self._host.reset_run`): the ended run's
        // terminal Kernel operations retire before any Reset effect (a
        // Stopped motion stays resident until then, and the Kernel refuses
        // the position reset while one is: `program_reset_effects_not_settled`).
        // close_run releases everything scoped to the run (contract §3.2);
        // what follows on the host is cycle-scoped (OD-429). Its answer moves
        // the Reset on.
        if (!host_close_run_.has_value())
          host_close_run_ = SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("run")}}, "close_run",
                                             {{"program_run_id", Count(*run_)}});
        return;
      }
      if ((reload_initial_scene_ || reset_robot_position_) && !claim_.has_value() && !reset_claim_.has_value()) {
        // An idle Reload first reads the Applied selection: no Applied
        // Scenario refuses it before the cycle, the claim or the stored
        // values change (runtime.py `_reset_idle_cycle` 7088-7101; S2.8).
        if (reload_initial_scene_ && !applied_checked_) {
          applied_checked_ = true;
          applied_check_pending_ = true;
          SendCycleRequest(LinkId::kManager, {{"kind", Str("manager")}}, "applied_selection", {});
          return;
        }
        // An idle Reset that reloads the scene acquires the Program Reset
        // claim first (runtime.py 7770-7772, `_acquire_reset_effect_claim`).
        AcquireResetClaim();
        return;
      }
      phase_ = Phase::kRestoringScene;
      // runtime.py: the stored values first ("keys first: a refused key
      // reset leaves the Scene as it is"; without a reload, before the
      // position reset). An idle Reset asks the register too (runtime.py
      // 7130-7133); with no effect selected its refusal leaves the cycle
      // Idle (S2.8).
      if (reset_stored_values_ && !run_.has_value() && !reset_applied_.has_value()) {
        // An idle Reset reads the committed Applied Program first, in its
        // `restoring_scene` phase (the read model follows it).
        Changed();
        if (reset_reads_ == nullptr) {
          reset_reads_ = std::make_unique<AppliedReads>(
              requests_, std::nullopt, false, [this](std::variant<AppliedReads::Result, TypedError> outcome) {
                if (reset_reads_ != nullptr)
                  ended_reads_.push_back(std::move(reset_reads_));
                if (auto *refused = std::get_if<TypedError>(&outcome)) {
                  TypedError cause = std::move(*refused);
                  TypedError failure = Error(codes::kProgramCycleResetPersistentKeysFailed,
                                             "persistent keys could not be reset to their initial values: " +
                                                 cause.message,
                                             {{"cause_code", Str(cause.code)}});
                  if (!reload_initial_scene_ && !reset_robot_position_)
                    IdleResetRefused(std::move(failure));
                  else
                    ResetFailed(std::move(failure));
                  return;
                }
                reset_applied_ = std::move(std::get<AppliedReads::Result>(outcome).applied);
                phase_ = Phase::kSettling;
                ResetNext();
              });
          reset_reads_->Start();
        }
        return;
      }
      if (reset_stored_values_)
        if (auto refused = starter_.ResetStoredValues(run_.value_or(0U),
                                                      run_.has_value() ? applied_ : *reset_applied_)) {
          if (!run_.has_value() && !reload_initial_scene_ && !reset_robot_position_)
            IdleResetRefused(std::move(*refused));
          else
            ResetFailed(std::move(*refused));
          return;
        }
      if (reload_initial_scene_) {
        if (row != nullptr)
          OnStep(row->id, "restoring_scene");
        // `_prepare_scene_after_reset` (RP-09): converge and verify the
        // current Applied scene. The Reset's scene authorization (OD-139)
        // comes with the engine's cell claim (owed); without it the commits
        // carry the authoring admission generation, as the runner's path
        // without an authorization.
        // OD-139: with the run's claim the commits carry the Reset's scene
        // authorization and this cycle's status (runtime.py
        // `_prepare_scene_after_reset`).
        ScenePreparation::Options options{ScenePreparation::Mode::kPrepare, std::nullopt, std::nullopt,
                                          std::nullopt};
        if (claim_.has_value() && terminal_reference_.has_value() && run_.has_value()) {
          const CanonicalValue *generation = Member(*claim_, "claim_generation");
          options.reset_authorization =
              Object{{"program_run_id", Count(*run_)},
                     {"cycle_claim_generation", generation != nullptr ? *generation : CanonicalValue()},
                     {"terminal_or_settlement_reference", Str(*terminal_reference_)},
                     {"program_cycle_status", CanonicalValue(KernelCycleStatus())}};
        } else if (reset_claim_.has_value()) {
          // The idle variant (6950-6958; production_ports.py `_commit`).
          const CanonicalValue *generation = Member(*reset_claim_, "claim_generation");
          options.reset_authorization = Object{
              {"cycle_generation", Count(generation_)},
              {"reset_claim", CanonicalValue(Object{
                                  {"request_key", Str(reset_request_key_)},
                                  {"request_payload_digest", Str(reset_payload_digest_)},
                                  {"reset_claim_generation", generation != nullptr ? *generation : CanonicalValue()}})},
              {"program_cycle_status", CanonicalValue(KernelCycleStatus())}};
        }
        StartScene(std::move(options), SceneFor::kReset);
        return;
      }
      [[fallthrough]];
    case Phase::kRestoringScene:
      if (reset_robot_position_) {
        // runtime.py `_reset_robot_position_after_reset` (6786-6806).
        phase_ = Phase::kRestoringPosition;
        if (row != nullptr)
          OnStep(row->id, "restoring_position");
        const CanonicalValue *claim_generation = claim_.has_value() ? Member(*claim_, "claim_generation") : nullptr;
        const CanonicalValue *reset_generation =
            reset_claim_.has_value() ? Member(*reset_claim_, "claim_generation") : nullptr;
        SendCycleRequest(
            LinkId::kExecutionHost, {{"kind", Str("run")}}, "reset_robot_position",
            {{"authorization",
              CanonicalValue(Object{
                  {"cycle_generation", Count(generation_)},
                  {"request_key", Str(reset_request_key_)},
                  {"request_payload_digest", Str(reset_payload_digest_)},
                  {"program_run_id", run_.has_value() ? Count(*run_) : CanonicalValue()},
                  {"cycle_claim_generation", claim_generation != nullptr ? *claim_generation : CanonicalValue()},
                  {"terminal_or_settlement_reference",
                   terminal_reference_.has_value() ? Str(*terminal_reference_) : CanonicalValue()},
                  {"reset_claim_generation", reset_generation != nullptr ? *reset_generation : CanonicalValue()},
                  // The Kernel validates this in memory (OD-139).
                  {"program_cycle_status", CanonicalValue(KernelCycleStatus())}})},
             {"expected_deployment_identity", expected_deployment_identity_.has_value()
                                                  ? CanonicalValue(*expected_deployment_identity_)
                                                  : CanonicalValue()}});
        return;
      }
      [[fallthrough]];
    case Phase::kRestoringPosition:
      phase_ = Phase::kReleasing;
      if (row != nullptr)
        OnStep(row->id, "releasing");
      if (run_.has_value()) {
        // The host closed the run in settling (its operations retired), so
        // the claims go now: a refused or late retirement kept them.
        releases_left_ = 2U + (reset_claim_.has_value() ? 1U : 0U) + (claim_.has_value() ? 1U : 0U);
        SendCycleRequest(LinkId::kManager, {{"kind", Str("scene")}}, "close_run",
                         {{"program_run_id", Count(*run_)}});
        // kernel_client.py `reset_rule_activation`: no members (every rule).
        SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("rules")}}, "reset_rule_activation", {});
        if (reset_claim_.has_value())
          ReleaseResetClaim();
        if (claim_.has_value())
          ReleaseRunClaim();
        return;
      }
      if (reset_claim_.has_value()) {
        // runtime.py 7120-7129: an idle Reset with effects releases its
        // Program Reset claim (its refusal fails the Reset) before the cycle
        // is Idle again.
        releases_left_ = 1U;
        ReleaseResetClaim();
        return;
      }
      FinishReset();
      return;
    case Phase::kReleasing:
      if (releases_left_ == 0U)
        FinishReset();
      return;
    case Phase::kNone:
    case Phase::kOpening:
      return;
  }
}

void CycleOwner::ReleaseResetClaim() {
  // `_release_reset_effect_claim` (6986-7016): settlement
  // `explicit_reset`, its evidence the digest of the settlement.
  const auto member = [&](const char *name) {
    const CanonicalValue *value = Member(*reset_claim_, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  const Object settlement{{"schema_version", Str("manyforge.program_reset_effect_settlement.v2")},
                          {"cycle_generation", Count(generation_)},
                          {"request_key", Str(reset_request_key_)},
                          {"request_payload_digest", Str(reset_payload_digest_)},
                          {"claim", CanonicalValue(*reset_claim_)}};
  SendCycleRequest(
      LinkId::kExecutionHost, {{"kind", Str("run")}}, "cell_admission_release",
      {{"request",
        CanonicalValue(Object{
            {"owner_role", Str("program_runner")},
            {"owner_transaction_id", CanonicalValue()},
            {"request_key", Str(reset_request_key_)},
            {"acquired_admission_generation", member("acquired_admission_generation")},
            {"claim_generation", member("claim_generation")},
            {"settlement", CanonicalValue(Object{
                               {"settlement_kind", Str("explicit_reset")},
                               {"evidence_digest", Str(content_identity::sha256_digest(
                                                       content_identity::canonical_json(
                                                           CanonicalValue(settlement))))}})}})}});
}

void CycleOwner::ReleaseRunClaim() {
  const auto member = [&](const char *name) {
    const CanonicalValue *value = Member(*claim_, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  const Row *reset_row = Current();
  // After `close_run`: run 0 (the host no longer routes this run).
  SendCycleRequest(
      LinkId::kExecutionHost, {{"kind", Str("run")}}, "cell_admission_release",
      {{"request",
        CanonicalValue(Object{
            {"owner_role", Str("program_runner")},
            {"owner_transaction_id", Count(*run_)},
            {"request_key", reset_row != nullptr ? Str(reset_row->request_key) : CanonicalValue()},
            {"acquired_admission_generation", member("acquired_admission_generation")},
            {"claim_generation", member("claim_generation")},
            {"settlement", CanonicalValue(Object{
                               {"settlement_kind", Str("explicit_reset")},
                               {"evidence_digest",
                                terminal_reference_.has_value() ? Str(*terminal_reference_) : CanonicalValue()}})}})}});
}

void CycleOwner::ResetRuleActivation() {
  // kernel_client.py `reset_rule_activation`: no members (every rule).
  if (auto sent = SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("rules")}}, "reset_rule_activation", {}))
    unawaited_.insert(*sent);
}

void CycleOwner::FinishReset() {
  const bool idle = !run_.has_value();
  phase_ = Phase::kNone;
  // cycle_journal.py `publish_reset` clears the command (the key stays);
  // `publish_idle_reset` leaves both.
  if (lifecycle_kind_ == "program_reset")
    lifecycle_kind_.reset();
  if (run_.has_value()) {
    loop_.CloseRun(*run_);
    starter_.Release(*run_);
  }
  if (owner_ != nullptr)
    loop_.ForgetOwnerSink(*owner_);
  owner_.reset();
  run_.reset();
  // cycle_journal.py `publish_reset`: a Reset that did not reload the scene
  // keeps the scene preparation's failure (the Run stays refused); a
  // completed reload has cleared it already.
  failure_ = reload_initial_scene_ ? std::nullopt : SceneFailure();
  prior_scene_failure_.reset();
  claim_.reset();
  terminal_reference_.reset();
  reset_claim_.reset();
  reset_claim_intent_.reset();
  reset_request_key_.clear();
  reset_payload_digest_.clear();
  reset_containment_settled_ = false;
  host_close_run_.reset();
  host_run_closed_ = false;
  ++generation_;
  SetState(CycleState::kIdleAfterReset);
  // The new Idle cycle's between-runs source (runtime.py: Reset's end).
  if (cell_source_ != nullptr)
    cell_source_->Follow();
  if (Row *row = Current())
    End(*row, std::nullopt);
  // runtime.py 7143-7147: an idle Reset, once published, returns every
  // global rule to its start state (a run's Reset did it among its releases).
  if (idle)
    ResetRuleActivation();
}

void CycleOwner::IdleResetRefused(TypedError cause) {
  phase_ = Phase::kNone;
  // Refused before `begin_idle_resetting`: the row keeps what it had.
  lifecycle_kind_ = refused_reset_kind_;
  causal_key_ = refused_reset_key_;
  SetState(CycleState::kIdleAfterReset);
  if (Row *row = Current()) {
    row->rejected = true;  // no effect: the cycle stays Idle
    End(*row, std::move(cause));
  }
}

std::optional<TypedError> CycleOwner::SceneFailure() const {
  if (failure_.has_value() && failure_->code == codes::kProgramScenePreparationFailed)
    return failure_;
  return prior_scene_failure_;
}

CanonicalValue CycleOwner::FailureValue() const {
  if (!failure_.has_value())
    return CanonicalValue();
  Object failure = ErrorObject(*failure_);
  // cycle_journal.py `fail_reset`: the scene preparation failure kept
  // beneath a later failure.
  if (prior_scene_failure_.has_value() && failure_->code != codes::kProgramScenePreparationFailed)
    failure.emplace_back("prior_scene_preparation_failure", CanonicalValue(ErrorObject(*prior_scene_failure_)));
  return CanonicalValue(std::move(failure));
}

void CycleOwner::ResetFailed(TypedError cause) {
  phase_ = Phase::kNone;
  host_close_run_.reset();
  // cycle_journal.py `fail_reset`: a prior scene preparation failure is
  // kept, nested beneath the Reset's.
  prior_scene_failure_ = SceneFailure();
  failure_ = cause;
  SetState(CycleState::kTerminalAwaitingReset);
  if (Row *row = Current())
    End(*row, std::move(cause));
}

std::optional<RequestRef> CycleOwner::SendCycleRequest(const LinkId link, Object element, std::string command,
                                                       Object members) {
  auto sent = requests_.Send(run_.value_or(0U), link, OutgoingRequest{std::move(element), std::move(command),
                                                                       std::move(members), false},
                             *this);
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    if (phase_ == Phase::kNone)
      return std::nullopt;  // the rule reset at a run's end: nothing waits for it
    if (phase_ == Phase::kOpening) {
      StartRefused(std::move(*refused));
      return std::nullopt;
    }
    ResetFailed(std::move(*refused));
    return std::nullopt;
  }
  return std::get<RequestRef>(sent);
}

void CycleOwner::OnAnswer(const RequestRef request, const ReceiverAnswer &frame) {
  const auto *result = std::get_if<el::Result>(&frame);
  if (result == nullptr)
    return;
  if (unawaited_.erase(request) != 0U)
    return;  // a rule reset: nothing waits for it
  if (phase_ != Phase::kStopping && reset_stop_.has_value() && request == *reset_stop_) {
    // The containment Stop's answer, accepted or refused, arrived after the
    // run's end moved the Reset on (the scene restore, the position reset or
    // the releases may be waiting): the run's end already contained it, and
    // it is not their answer.
    reset_stop_.reset();
    reset_containment_settled_ = true;
    return;
  }
  if (!result->ok()) {
    const auto &error = std::get<el::LinkError>(result->outcome);
    TypedError cause = Error(error.code, error.message, error.details);
    cause.producer = error.producer;  // the typed Reset cause keeps its producer
    if (phase_ == Phase::kOpening) {
      StartRefused(std::move(cause));
      return;
    }
    if (phase_ == Phase::kRestoringPosition) {
      // runtime.py 6807-6824: a known no-effect refusal keeps its code;
      // any other leaves the robot position unknown.
      const CanonicalValue *disposition = Member(error.details, "effect_disposition");
      if (disposition != nullptr && disposition->is_string() && disposition->as_string() == "known_no_effect") {
        ResetFailed(std::move(cause));
        return;
      }
      Object details{{"cause_code", Str(error.code)}};
      if (!error.producer.empty())
        details.emplace_back("cause_producer", Str(error.producer));
      ResetFailed(Error(codes::kProgramCycleReconciliationRequired,
                        "Robot position unknown after a failed position reset.", std::move(details)));
      return;
    }
    if (phase_ == Phase::kSettling && applied_check_pending_) {
      // runtime.py 7091-7101: no Applied Scenario refuses the Reload by
      // name, before any effect; another error refuses with its own.
      applied_check_pending_ = false;
      if (error.code == codes::kProgramAppliedSelectionNotFound)
        cause = Error(codes::kProgramAppliedSelectionNotFound,
                      "Reload initial scene needs a loaded Scenario; Load one first");
      IdleResetRefused(std::move(cause));
      return;
    }
    if (phase_ == Phase::kRestoringScene && active_tcp_reset_pending_) {
      // runtime.py: an Active TCP reset failure is the scene restore's.
      active_tcp_reset_pending_ = false;
      ResetFailed(Error(codes::kProgramCycleResetScenePreparationFailed, "Active TCP reset failed",
                        {{"cause_code", Str("active_tcp_reset_failed")},
                         {"cause_error", CanonicalValue(ErrorObject(cause))}}));
      return;
    }
    if (phase_ != Phase::kNone)
      ResetFailed(std::move(cause));
    return;
  }
  switch (phase_) {
    case Phase::kOpening:
      StartAnswer(std::get<Object>(result->outcome));
      return;
    case Phase::kStopping:
      reset_stop_.reset();
      reset_containment_settled_ = true;
      if (owner_ == nullptr || RunStateTerminal(owner_->state()))
        ResetNext();
      return;  // for a running run, the run's end (F3, the tree) moves the Reset on
    case Phase::kRestoringScene:
      if (active_tcp_reset_pending_) {
        // cycle_journal.py `update_reset_phase(scene_preparation_completed)`:
        // the completed reload clears the prior scene failure before the
        // Reset goes on.
        if (failure_.has_value() && failure_->code == codes::kProgramScenePreparationFailed)
          failure_.reset();
        prior_scene_failure_.reset();
      }
      active_tcp_reset_pending_ = false;
      ResetNext();
      return;
    case Phase::kRestoringPosition:
      ResetNext();
      return;
    case Phase::kReleasing:
      if (releases_left_ > 0U)
        --releases_left_;
      ResetNext();
      return;
    case Phase::kSettling:
      if (host_close_run_.has_value() && request == *host_close_run_) {
        host_close_run_.reset();
        host_run_closed_ = true;
        ResetNext();  // kSettling again: the run's work has retired
        return;
      }
      if (applied_check_pending_) {
        applied_check_pending_ = false;
        ResetNext();  // kSettling again: now the claim
        return;
      }
      if (reset_claim_pending_) {
        reset_claim_pending_ = false;
        const CanonicalValue *claim = Member(std::get<Object>(result->outcome), "claim");
        const CanonicalValue *intent =
            claim != nullptr && claim->is_object() ? Member(claim->as_object(), "intent") : nullptr;
        // "Only a claim of this exact intent is this acquisition's"
        // (cell_admission.py `acquire`; runtime.py 6935).
        if (claim == nullptr || !claim->is_object() || intent == nullptr ||
            content_identity::canonical_json(*intent) !=
                content_identity::canonical_json(CanonicalValue(*reset_claim_intent_))) {
          ResetFailed(Error(codes::kProgramCycleReconciliationRequired,
                            "Idle Reset claim receipt does not match its retained intent"));
          return;
        }
        reset_claim_ = claim->as_object();
        ResetNext();  // kSettling again, now with the claim
      }
      return;
    case Phase::kNone:
      return;
  }
}

void CycleOwner::AcquireResetClaim() {
  // runtime.py 6909-6920: part 2 of the Reset's key (Part.RESET_CLAIM).
  const auto key = WithKeyPart(reset_request_key_, 2U);
  if (!key.has_value()) {
    ResetFailed(Error(codes::kProgramCycleJournalInvalid, "the Reset's request key is not a request key"));
    return;
  }
  const Object *cell = loop_.LatestFact(CellFactKey());
  const CanonicalValue *generation = cell != nullptr ? Member(*cell, "admission_generation") : nullptr;
  reset_claim_intent_ = Object{
      {"claim_kind", Str("program_reset")},
      {"owner_role", Str("program_runner")},
      {"owner_transaction_id", CanonicalValue()},
      {"request_key", Str(*key)},
      {"expected_admission_generation", generation != nullptr ? *generation : CanonicalValue()},
      {"scope", CanonicalValue(Object{{"resources", CanonicalValue(CanonicalValue::Array{})},
                                      {"configurations", CanonicalValue(CanonicalValue::Array{})}})},
      {"program_cycle_evidence", CanonicalValue()},
      {"intervention_evidence", CanonicalValue()}};
  reset_claim_pending_ = true;
  // The Kernel proves the Reset claim from this cycle's status (OD-139).
  SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("run")}}, "cell_admission_acquire",
                   {{"request", CanonicalValue(*reset_claim_intent_)},
                    {"program_cycle_status", CanonicalValue(KernelCycleStatus())}});
}

void CycleOwner::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  if (unawaited_.erase(request) != 0U || phase_ == Phase::kNone)
    return;
  TypedError cause = Error(lost.closed != nullptr ? std::string_view(lost.closed->code)
                                                  : LinkConnectionLostCode(lost.link),
                           "the link closed before the answer");
  if (phase_ == Phase::kOpening) {
    StartRefused(std::move(cause));
    return;
  }
  ResetFailed(std::move(cause));
}

// ---------------------------------------------------------------------------
// The run owner's side.
// ---------------------------------------------------------------------------

void CycleOwner::OnStep(const std::uint64_t row_id, const std::string_view step) {
  Row *row = Find(row_id);
  if (row == nullptr)
    return;
  if (!row->replied)
    Accept(*row, step);
  else
    row->step = std::string(step);
  Changed();
}

void CycleOwner::OnEnded(const std::uint64_t row_id, std::optional<TypedError> refusal) {
  Row *row = Find(row_id);
  if (row == nullptr)
    return;
  // A run's refusal is a no-effect rejection (runtime.py
  // `_command_refused_by_journal`, `_retain_rejection`).
  row->rejected = refusal.has_value();
  if (row->persistent_request && refusal.has_value() && run_.has_value()) {
    // runtime.py `_edit_persistent_value`: the run's refusal of the edit.
    Object details{{"cause_code", Str(refusal->code)}};
    refusal = Error(codes::kPersistentKeyRunConflict,
                    "Program run " + std::to_string(*run_) + " refused the edit: " + refusal->message,
                    std::move(details));
  }
  End(*row, std::move(refusal));
}

void CycleOwner::OnRunChanged(const RunId run) {
  if (run_ == run)
    Changed();
}

void CycleOwner::OnFailureHoldReleased(const RunId run, const std::string &node, const std::uint64_t attempt,
                                       const std::optional<std::uint64_t> command_row) {
  if (run_ != run)
    return;
  ++pending_release_advances_;
  // OD-457: released by the operator command in progress (commands run one
  // at a time, OD-144); a branch's end names none.
  if (command_row.has_value() && current_.has_value() && current_->id == *command_row)
    RecordFailureRelease({run, node, attempt, current_->request_key});
  Changed();
}

void CycleOwner::RecordFailureRelease(FailureRelease release) {
  failure_releases_.push_front(std::move(release));
  while (failure_releases_.size() > kMaximumFailureReleases)
    failure_releases_.pop_back();
}

void CycleOwner::OnRunEnded(const RunId run, const RunState state) {
  if (run_ != run || owner_ == nullptr)
    return;
  // runtime.py `_run_end_with_cell_fault` (3194-3210): read once at the end,
  // the latch (F8 `cell_latch`) names the run's end.
  if (state != RunState::kSucceeded)
    if (const Object *cell = loop_.LatestFact(CellFactKey()))
      if (const CanonicalValue *latch = Member(*cell, "cell_latch"); latch != nullptr && latch->is_object())
        if (const CanonicalValue *latched = Member(latch->as_object(), "latched");
            latched != nullptr && latched->is_bool() && latched->as_bool())
          if (const CanonicalValue *causes = Member(latch->as_object(), "causes");
              causes != nullptr && causes->is_array() && !causes->as_array().empty() &&
              causes->as_array().front().is_object())
            if (const CanonicalValue *component = Member(causes->as_array().front().as_object(), "component_id");
                component != nullptr && component->is_string() && !component->as_string().empty())
              owner_->EndedByCellFault(component->as_string());
  const Object status = owner_->StatusObject();
  const std::string snapshot = content_identity::canonical_json(CanonicalValue(status));
  // The terminal reference (OD-139): the digest of the terminal run
  // snapshot, the Reset's settlement evidence and its scene authorization's.
  terminal_reference_ = content_identity::sha256_digest(snapshot);
  journal_.SetRun(run, owner_->revision(), snapshot, true);
  if (history_ != nullptr) {
    // runtime.py `_record_run_finished`: once per run, its end state, the
    // names its end gives and, for a failed run, its typed error.
    Object facts{{"run_revision", Count(owner_->revision())}};
    std::optional<TypedError> error;
    // runtime.py 3242-3253: the names the final `run_end` gives.
    if (const CanonicalValue *end = Member(status, "run_end"); end != nullptr && end->is_object()) {
      if (const CanonicalValue *reason = Member(end->as_object(), "end_reason"); reason != nullptr && reason->is_string())
        facts.emplace_back("end_reason", *reason);
      if (const CanonicalValue *details = Member(end->as_object(), "details"); details != nullptr && details->is_object())
        for (const char *name : {"stopped_by", "rule_id", "component_id", "node_instance_id"})
          if (const CanonicalValue *value = Member(details->as_object(), name); value != nullptr && value->is_string())
            facts.emplace_back(name, *value);
    }
    if (state == RunState::kFailed) {
      const auto &reason = owner_->reason();
      error = reason.has_value() ? *reason
                                 : Error(codes::kProgramTreeFailed, "the Program tree failed");
      error->producer.clear();
    }
    history_->RunEvent(run, "program_run_finished", std::string(RunStateName(state)),
                       std::move(facts), std::move(error));
    history_->ForgetRun(run);
  }
  if (state_ == CycleState::kResetting) {
    if (phase_ == Phase::kStopping || phase_ == Phase::kSettling) {
      reset_containment_settled_ = true;
      phase_ = Phase::kSettling;
      ResetNext();
    }
  } else {
    SetState(CycleState::kTerminalAwaitingReset);
    // RP-16: every global rule returns to its start state at every run end.
    ResetRuleActivation();
  }
  Changed();
}

// ---------------------------------------------------------------------------
// Scene preparation of the Applied Program (RP-09).
// ---------------------------------------------------------------------------

void CycleOwner::StartScenePreparation(Row &row, const OperatorCommand &command) {
  // runtime.py `prepare_applied_scene`: only an authoritative Idle cycle.
  if (state_ != CycleState::kIdleAfterReset) {
    End(row, Error(codes::kAuthoringNotReady, "Applied Program scene preparation requires authoritative Idle"));
    return;
  }
  // The authoring admission must be open (runtime.py: `authoring_allowed`
  // of the cell admission), from F8's pushed `authoring_allowed`.
  const Object *cell = loop_.LatestFact(CellFactKey());
  const CanonicalValue *allowed = cell != nullptr ? Member(*cell, "authoring_allowed") : nullptr;
  if (allowed == nullptr || !allowed->is_bool() || !allowed->as_bool()) {
    Object details{{"authoring_allowed", allowed != nullptr ? *allowed : CanonicalValue()}};
    if (cell != nullptr)
      if (const CanonicalValue *generation = Member(*cell, "admission_generation"))
        details.emplace_back("admission_generation", *generation);
    if (const CanonicalValue *expected = Member(command.members, "expected_admission_generation"))
      details.emplace_back("expected_admission_generation", *expected);
    End(row, Error(codes::kAuthoringNotReady, "authoring admission is not ready for scene preparation",
                   std::move(details)));
    return;
  }
  ScenePreparation::Options options;
  if (const CanonicalValue *digest = Member(command.members, "expected_applied_record_digest");
      digest != nullptr && digest->is_string())
    options.expected_record_digest = digest->as_string();
  if (Flag(command.members, "clear_empty_scene")) {
    options.mode = ScenePreparation::Mode::kClear;
    if (const CanonicalValue *generation = Member(command.members, "expected_publication_generation"))
      options.expected_publication_generation = *generation;
  }
  StartScene(std::move(options), SceneFor::kCommand);
}

void CycleOwner::StartScene(ScenePreparation::Options options, const SceneFor purpose) {
  if (scene_ != nullptr)
    loop_.ForgetOwnerSink(*scene_);
  scene_for_ = purpose;
  scene_ = std::make_unique<ScenePreparation>(requests_, loop_, keys_, scene_targets_, *this, std::move(options),
                                              run_.value_or(0U));
  scene_->Start();
}

void CycleOwner::OnSceneStep(const std::string_view step) {
  // The scene preparation's own step belongs to the scene-preparation
  // command only; a Reset stays in its `restoring_scene` phase (runtime.py
  // `_command_accepted("preparing_scene")` is on the command path only).
  if (scene_for_ != SceneFor::kCommand)
    return;
  if (Row *row = Current())
    OnStep(row->id, step);
}

void CycleOwner::OnScenePrepared(std::variant<Object, TypedError> outcome) {
  Row *row = Current();
  if (scene_for_ == SceneFor::kReset) {
    if (auto *failure = std::get_if<TypedError>(&outcome)) {
      // runtime.py `_prepare_scene_after_reset` (2789-2823): the details are
      // exactly {cause_code, cause_producer}, the typed cause of what the
      // scene preparation raised: the owner's when an owner refused it
      // (`cause_code` of the preparation's details), else the preparation's
      // own code. Each member once.
      const CanonicalValue *owner_code = Member(failure->details, "cause_code");
      const CanonicalValue *owner_producer = Member(failure->details, "cause_producer");
      const bool owner = owner_code != nullptr && owner_code->is_string();
      Object details{
          {"cause_code", owner ? *owner_code : Str(failure->code)},
          {"cause_producer", owner ? (owner_producer != nullptr && owner_producer->is_string() &&
                                              !owner_producer->as_string().empty()
                                          ? *owner_producer
                                          : CanonicalValue())
                                   : (failure->producer.empty() ? CanonicalValue() : Str(failure->producer))}};
      // runtime.py `_record_reset`: History's `cause_code` is the code beneath
      // the Reset's error. The runner's error was the
      // `program_cycle_recovery_required` wrapper over this one; R2 drops the
      // wrapper, so the code beneath is the scene preparation's failure that
      // this Reset failure was raised from (`raise ... from error`).
      if (row != nullptr)
        row->reset_cause_code = failure->code;
      ResetFailed(Error(codes::kProgramCycleResetScenePreparationFailed, failure->message, std::move(details)));
      return;
    }
    // What this Reset's History row names (runtime.py 2780-2788, OD-305):
    // the Applied Program's revision and record digest, the scene revision
    // the reload left.
    if (Row *reset = Current()) {
      const Object &prepared = std::get<Object>(outcome);
      const CanonicalValue *proof = Member(prepared, "prepared_scene");
      const CanonicalValue *revision = Member(prepared, "scene_revision");
      const auto text = [](const CanonicalValue *value) {
        return value != nullptr && value->is_string() ? std::optional<std::string>(value->as_string()) : std::nullopt;
      };
      const auto of = [](const CanonicalValue *object, const char *name) {
        return object != nullptr && object->is_object() ? Member(object->as_object(), name) : nullptr;
      };
      // `revision_id` is the Manager's unsigned number (owner_publication.cpp 91).
      const auto count = [](const CanonicalValue *value) {
        return value != nullptr && value->is_number() && value->as_number() >= 1.0 &&
                       std::floor(value->as_number()) == value->as_number()
                   ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(value->as_number()))
                   : std::nullopt;
      };
      reset->reset_scene = ResetScene{text(Member(prepared, "program_revision")),
                                      text(of(proof, "applied_record_digest")), count(of(revision, "revision_id")),
                                      text(of(revision, "content_hash"))};
    }
    // runtime.py `_prepare_scene_after_reset`: the Active TCP reset follows
    // the scene (`_reset_active_tcp`); its answer moves the Reset on. The
    // new values reach the run stores as F7 (OD-422 (2)).
    active_tcp_reset_pending_ = true;
    SendCycleRequest(LinkId::kExecutionHost, {{"kind", Str("run")}}, "reset_active_tcp",
                     {{"attribution", CanonicalValue(Object{{"assurance", Str("unverified")},
                                                            {"principal_id", CanonicalValue()},
                                                            {"transport", Str("internal")}})}});
    return;
  }
  if (auto *failure = std::get_if<TypedError>(&outcome)) {
    // `journal.record_scene_preparation_failure`: the next Run is refused
    // until a preparation succeeds.
    TypedError recorded = Error(codes::kProgramScenePreparationFailed, failure->message, failure->details);
    failure_ = recorded;
    prior_scene_failure_.reset();
    if (row != nullptr)
      End(*row, std::move(recorded));
    Changed();
    return;
  }
  failure_.reset();  // `complete_scene_preparation`
  prior_scene_failure_.reset();
  if (row != nullptr) {
    row->result = std::get<Object>(std::move(outcome));
    End(*row, std::nullopt);
  }
  Changed();
}

Object CycleOwner::ResetPositionStatus() const {
  const Object *capability = loop_.LatestFact(ResetPositionFactKey());
  if (capability == nullptr)
    return {{"available", CanonicalValue(false)},
            {"reason", Str("Position-reset capability is unavailable (not pushed yet)")}};
  const CanonicalValue *available = Member(*capability, "available");
  const CanonicalValue *reason = Member(*capability, "reason");
  return {{"available", available != nullptr ? *available : CanonicalValue(false)},
          {"reason", reason != nullptr ? *reason : CanonicalValue()}};
}

void CycleOwner::OnGlobalFact(const el::Fact &fact) {
  if (fact.fact == el::kFactRuleState) {
    const CanonicalValue *rule = Member(fact.subject, "rule_id");
    const CanonicalValue *keys = Member(fact.value, "read_keys");
    const CanonicalValue *installed = Member(fact.value, "installed");
    if (rule != nullptr && rule->is_string()) {
      // A rule an Apply dropped: its last row says `installed: false`.
      if (installed != nullptr && installed->is_bool() && !installed->as_bool())
        rule_catalog_.erase(rule->as_string());
      else
        rule_catalog_[rule->as_string()] =
            keys != nullptr && keys->is_array() ? *keys : CanonicalValue(CanonicalValue::Array{});
      // The between-runs store mirrors `interrupt_state.<rule>` too.
      if (cell_source_ != nullptr) {
        const std::string state = Text(fact.value, "state");
        cell_source_->OnRuleState(rule->as_string(),
                                  std::find(kInterruptStateValues.begin(), kInterruptStateValues.end(), state) !=
                                          kInterruptStateValues.end()
                                      ? std::optional<std::string>(state)
                                      : std::nullopt);
      }
    }
  }
  // F7 Active TCP: the between-runs store keeps the robots' TCP keys (W0).
  if (fact.fact == el::kFactSystemValue && cell_source_ != nullptr && Text(fact.subject, "kind") == "active_tcp")
    if (const CanonicalValue *target = Member(fact.subject, "target"); target != nullptr && target->is_object())
      cell_source_->OnActiveTcp(Text(target->as_object(), "component_id"), fact.value);
  // O20: the run-less source's ready fact names a null run (a run's names
  // its run and reaches that run's owner).
  if (fact.fact == el::kFactValueSourceReady && cell_source_ != nullptr)
    if (const CanonicalValue *run = Member(fact.subject, "program_run_id"); run != nullptr && run->is_null())
      cell_source_->SourceReady();
  if (fact.fact == el::kFactResetPositionCapability)
    Changed();  // the status shows it
  if (fact.fact == el::kFactCell)
    OnCellLatch(fact.value);
  if (scene_ != nullptr && !scene_->finished() &&
      (fact.fact == el::kFactCell || fact.fact == el::kFactSceneRevision))
    scene_->OnSceneFact();
}

void CycleOwner::OnCellLatch(const Object &cell) {
  // OD-455: the cell latching (an alarm) saves the active run's flight
  // recorder, once per rise of F8's `cell_latch.latched`, with its first
  // cause's typed code.
  const CanonicalValue *latch = Member(cell, "cell_latch");
  if (latch == nullptr || !latch->is_object())
    return;
  const CanonicalValue *latched = Member(latch->as_object(), "latched");
  const bool now = latched != nullptr && latched->is_bool() && latched->as_bool();
  const bool rose = now && !cell_latched_;
  cell_latched_ = now;
  if (!rose || history_ == nullptr || !run_.has_value() || owner_ == nullptr || RunStateTerminal(owner_->state()))
    return;
  std::optional<std::string> code;
  if (const CanonicalValue *causes = Member(latch->as_object(), "causes");
      causes != nullptr && causes->is_array() && !causes->as_array().empty() && causes->as_array().front().is_object())
    if (const CanonicalValue *reason = Member(causes->as_array().front().as_object(), "reason");
        reason != nullptr && reason->is_object())
      if (const CanonicalValue *typed = Member(reason->as_object(), "code");
          typed != nullptr && typed->is_string() && !typed->as_string().empty())
        code = typed->as_string();
  history_->SaveFlightRecorder(*run_, FlightRecorderTrigger{"cell_latched", std::nullopt, std::nullopt,
                                                            std::nullopt, std::move(code)});
}

// ---------------------------------------------------------------------------
// Rows (OD-214) and status (R17, NM-7).
// ---------------------------------------------------------------------------

CycleOwner::Row *CycleOwner::Current() { return current_.has_value() ? &*current_ : nullptr; }

CycleOwner::Row *CycleOwner::Find(const std::uint64_t row) {
  return current_.has_value() && current_->id == row ? &*current_ : nullptr;
}

Nanoseconds CycleOwner::WallNow() const {
  // The rows' times are UTC ns since the epoch (program_cycle.py
  // `_EPOCH_NS`), from the History producer's wall clock; without one (a
  // test setup) the monotonic clock.
  return history_ != nullptr ? history_->UtcNow() : clock_.Now();
}

void CycleOwner::Accept(Row &row, const std::string_view step) {
  row.accepted_at = WallNow();
  row.step = std::string(step);
  // runtime.py `prepare_applied_scene` returns its preparation result to
  // Headless (the Scene clear and the Apply completion read it): its reply
  // waits for the end; every other command is answered at acceptance.
  if (!row.request_key.empty())  // a keyed command, as the runner's in-flight rows
    journal_.AddInflight(InflightPut{row.request_key, row.kind, "{}", generation_});
  Changed();
  if (!row.replied && row.kind != "prepare_applied_scene") {
    row.replied = true;
    ReplyAccepted(row.reply_id, row);
  }
}

void CycleOwner::End(Row &row, std::optional<TypedError> refusal) {
  row.finished_at = WallNow();
  if (row.kind == "reset_cycle" || !row.nested_reset_key.empty())
    RecordReset(row, refusal);
  // A completed stored-value request is never applied again (runtime.py
  // `complete_persistent_value_request`, cycle_journal.py 127-131, 1585:
  // action is `set` / `reset` / `clear`, matching the SQLite CHECK).
  if (row.persistent_request && !refusal.has_value() && !row.request_key.empty()) {
    const std::string action = row.kind == "set_persistent_value"    ? "set"
                               : row.kind == "reset_persistent_value" ? "reset"
                               : row.kind == "clear_persistent_values" ? "clear"
                                                                       : row.kind;
    journal_.AddPersistentRequest(row.request_key, action);
  }
  if (!row.replied && row.kind == "prepare_applied_scene" && row.accepted_at.has_value()) {
    // The scene preparation's own reply: its result, or its refusal.
    row.replied = true;
    if (refusal.has_value())
      replies_.Refused(row.reply_id, *refusal);
    else {
      // The runner's result, without `scene_revision` (kept on the row
      // for the Reset's History row, OD-305; Headless checks the members).
      CanonicalValue::Object answer;
      if (row.result.has_value())
        for (const auto &[name, value] : *row.result)
          if (name != "scene_revision")
            answer.emplace_back(name, value);
      replies_.Answered(row.reply_id, CanonicalValue(std::move(answer)));
    }
  }
  bool accepted_at_end = false;
  if (!row.replied) {
    row.replied = true;
    if (refusal.has_value()) {
      row.refused_at_acceptance = true;
      replies_.Refused(row.reply_id, *refusal);
    } else {
      row.accepted_at = row.finished_at;  // decided and done at once
      accepted_at_end = true;  // answered below, once a frame shows the row
    }
  }
  row.refusal = std::move(refusal);
  if (!row.request_key.empty())
    journal_.RemoveInflight(row.request_key);
  Row ended = std::move(row);
  current_.reset();
  ended_.push_front(std::move(ended));
  while (ended_.size() > kMaximumEndedCommandRows)
    ended_.pop_back();
  Changed();
  if (accepted_at_end)
    ReplyAccepted(ended_.front().reply_id, ended_.front());
}

Object CycleOwner::View(const Row &row) {
  // ProgramCommandReplyDTO: the command's row as `runner_commands` shows it
  // (runtime.py `run_command`). The scene preparation (no key of its own,
  // answered with its result) keeps its own reply.
  if (row.kind != "prepare_applied_scene")
    return StatusRow(row);
  Object end;
  if (row.finished_at.has_value())
    end = {{"finished_at_ns", Time(row.finished_at)},
           {"outcome", Str(row.refusal.has_value() ? "refused" : "succeeded")},
           {"error", row.refusal.has_value() ? CanonicalValue(ErrorObject(*row.refusal)) : CanonicalValue()}};
  return {{"kind", Str(row.kind)},
          {"request_key", row.request_key.empty() ? CanonicalValue() : Str(row.request_key)},
          {"accepted_at_ns", Time(row.accepted_at)},
          {"step", row.step.empty() ? CanonicalValue() : Str(row.step)},
          {"result", row.result.has_value() ? CanonicalValue(*row.result) : CanonicalValue()},
          {"end", row.finished_at.has_value() ? CanonicalValue(std::move(end)) : CanonicalValue()}};
}

namespace {

/// The step a row shows: the runner's closed token for its kind
/// (program_cycle.py `RunnerCommandStep`, Composer commandRows.ts
/// `RUNNER_COMMAND_STEPS`). The engine's finer steps are shown as the
/// runner's phase they belong to: the O5 check before a Retry is admission,
/// the release and the wait for a Stop to settle are its resumption, the
/// write's publication and a selection's release are applying, the wait for
/// the authoring admission is the scene preparation.
[[nodiscard]] std::string_view RunnerStep(const std::string_view kind, const std::string_view step) {
  static const std::set<std::string_view> kReset{"stopping", "settling", "restoring_scene", "restoring_position",
                                                 "releasing"};
  if (kind == "start" || kind == "reset")
    return step;
  if (kind == "scene_preparation")
    return step == "admitting" ? step : std::string_view("preparing_scene");
  if (kind == "recovery_action") {
    if (step == "admitting" || step == "recovering" || step == "resuming" || kReset.contains(step))
      return step;
    if (step == "checking_motion_attention")
      return "admitting";
    if (step == "applying")
      return "recovering";
    return "resuming";
  }
  if (kind == "runtime_blackboard_write" || kind.starts_with("persistent_value"))
    return "applying";
  return step == "admitting" ? step : std::string_view("applying");
}

}  // namespace

std::string_view CycleOwner::RowOutcome(const Row &row, const std::optional<TypedError> &refusal) {
  // runtime.py `_command_end` (352-382): refused before its acceptance;
  // unknown when its effect could not be confirmed; failed after an effect;
  // a no-effect rejection after acceptance is refused; any other failure
  // after acceptance failed.
  if (!refusal.has_value())
    return "succeeded";
  if (row.refused_at_acceptance || !row.accepted_at.has_value())
    return "refused";
  const std::string &code = refusal->code;
  const CanonicalValue *cause = Member(refusal->details, "cause_code");
  const bool cause_unknown =
      cause != nullptr && cause->is_string() && cause->as_string() == codes::kProgramCycleReconciliationRequired;
  if (code == codes::kProgramCycleReconciliationRequired ||
      (code == codes::kProgramCycleRecoveryRequired && cause_unknown) ||
      code == LinkConnectionLostCode(LinkId::kExecutionHost) || code == LinkConnectionLostCode(LinkId::kManager))
    return "unknown";
  if (code == codes::kProgramCycleRecoveryRequired || code == codes::kProgramRunStartedThenFailed)
    return "failed";
  return row.rejected ? "refused" : "failed";
}

Object CycleOwner::StatusRow(const Row &row) {
  // The engine's P1 command names as the runner's command kinds
  // (program_cycle.py `RunnerCommandKind`); the others are the same name.
  static const std::map<std::string_view, std::string_view> kKinds{
      {"start_run", "start"},
      {"reset_cycle", "reset"},
      {"prepare_applied_scene", "scene_preparation"},
      {"write_runtime_blackboard", "runtime_blackboard_write"},
      {"stage_manual_result", "manual_result_stage"},
      {"apply_recovery_action", "recovery_action"},
      {"set_persistent_value", "persistent_value_set"},
      {"reset_persistent_value", "persistent_value_reset"},
      {"clear_persistent_values", "persistent_values_clear"}};
  const auto kind = kKinds.find(row.kind);
  // `CommandEndDTO`: the typed code with the error's own details, unless it
  // succeeded (no text: the catalogue gives it).
  Object end;
  if (row.finished_at.has_value()) {
    const bool refused = row.refusal.has_value();
    end = {{"outcome", Str(RowOutcome(row, row.refusal))},
           {"code", refused ? Str(row.refusal->code) : CanonicalValue()},
           {"details", refused && !row.refusal->details.empty() ? CanonicalValue(row.refusal->details)
                                                                : CanonicalValue()},
           {"finished_at_ns", Time(row.finished_at)}};
  }
  const std::string_view shown_kind = kind != kKinds.end() ? kind->second : std::string_view(row.kind);
  return {{"kind", Str(shown_kind)},
          {"request_key", row.request_key.empty() ? CanonicalValue() : Str(row.request_key)},
          {"step", row.step.empty() ? CanonicalValue() : Str(RunnerStep(shown_kind, row.step))},
          {"accepted_at_ns", Time(row.accepted_at)},
          {"end", row.finished_at.has_value() ? CanonicalValue(std::move(end)) : CanonicalValue()}};
}

StatusChange ClassifyStatusChange(const CycleFrame &previous, const CycleFrame &next) {
  // Both frames are Frame()'s: the same members in the same order.
  if (previous.kernel_cycle_status != next.kernel_cycle_status || !previous.program_cycle.is_object() ||
      !next.program_cycle.is_object())
    return StatusChange::kTransition;
  const Object &before = previous.program_cycle.as_object();
  const Object &after = next.program_cycle.as_object();
  if (before.size() != after.size())
    return StatusChange::kTransition;
  bool progress = false;
  for (std::size_t i = 0U; i < before.size(); ++i) {
    if (before[i].first != after[i].first)
      return StatusChange::kTransition;
    if (before[i].second == after[i].second)
      continue;
    if (before[i].first != "run" || !before[i].second.is_object() || !after[i].second.is_object())
      return StatusChange::kTransition;
    const Object &run_before = before[i].second.as_object();
    const Object &run_after = after[i].second.as_object();
    if (run_before.size() != run_after.size())
      return StatusChange::kTransition;
    for (std::size_t j = 0U; j < run_before.size(); ++j) {
      if (run_before[j].first != run_after[j].first)
        return StatusChange::kTransition;
      if (run_before[j].second == run_after[j].second)
        continue;
      if (run_before[j].first != "node_wait_values")
        return StatusChange::kTransition;
      progress = true;
    }
  }
  return progress ? StatusChange::kProgress : StatusChange::kNone;
}

CycleFrame CycleOwner::Frame() const {
  // The operator commands only (runtime.py `_runner_commands`): Headless's
  // reconciliation after an Apply is the engine's own step, never a row.
  const auto listed = [](const Row &row) { return row.kind != "reconcile_persistent_values"; };
  CanonicalValue::Array ended;
  for (const Row &row : ended_)
    if (listed(row))
      ended.emplace_back(StatusRow(row));
  // K-6 / MR-86 (1.15.5): the run number is announced once the run's claim
  // is held, or once it is opened.
  // While the start is admitted the cycle is still Idle: not yet announced.
  const bool announced = run_.has_value() && (claim_.has_value() || (state_ != CycleState::kStarting &&
                                                                     state_ != CycleState::kIdleAfterReset));
  const CanonicalValue program_run_id = announced ? Count(*run_) : CanonicalValue();
  // runtime.py `_cycle_status_projection`: what a command names.
  const CanonicalValue target(Object{{"cycle_generation", Count(generation_)}, {"program_run_id", program_run_id}});
  // runtime.py `_cycle_status_projection` allowed_by_state (sorted by
  // kind; v5 has no reconciliation fence), refined by the run's state as
  // `cycle_projection` does (`exact_run_permissions`).
  const CycleState st = state_;
  const bool running = st == CycleState::kRunning;
  const bool scene_failed = failure_.has_value() && failure_->code == codes::kProgramScenePreparationFailed;
  const std::string run_state =
      owner_ != nullptr && announced ? std::string(RunStateName(owner_->state())) : std::string();
  const bool stoppable = run_state == "running" || run_state == "intervention_required";
  const std::string state_reason = "program_cycle_state_" + std::string(CycleStateName(st));
  const std::string run_reason = "program_run_state_" + (run_state.empty() ? std::string("unavailable") : run_state);
  struct Permission {
    std::string_view kind;
    bool base;
    /// The run's refinement: nullopt when the kind does not depend on it.
    std::optional<bool> exact;
  };
  const Permission permissions[]{
      {"execution_recovery", running, std::nullopt},
      {"halt", true, std::nullopt},
      {"operation_reset", st != CycleState::kStarting, std::nullopt},
      {"operation_start", st == CycleState::kIdleAfterReset || running, std::nullopt},
      {"operation_stop", st != CycleState::kResetting, std::nullopt},
      {"program_discard_halt", false, running && run_state == "halted"},
      {"program_manual_handover", running, running && stoppable},
      {"program_manual_result_stage", running, running && run_state == "running"},
      {"program_motion_resume", running, running && stoppable},
      {"program_motion_start", running, running && stoppable},
      {"program_motion_stop", st == CycleState::kStarting || running, running && stoppable},
      {"program_reset", Allowed("reset_cycle"),
       Allowed("reset_cycle") && (!running || stoppable || run_state == "halted")},
      {"program_resume_halt", false, running && run_state == "halted"},
      {"program_run", st == CycleState::kIdleAfterReset && !scene_failed, std::nullopt},
      {"program_runtime_blackboard_write", running, running && stoppable},
      {"runtime_scale", true, std::nullopt},
      {"stop_all", true, std::nullopt},
  };
  CanonicalValue::Array allowed;
  allowed.reserve(std::size(permissions));
  for (const auto &permission : permissions) {
    const bool ok = permission.exact.value_or(permission.base);
    std::string reason;
    if (!ok)
      reason = permission.exact.has_value()            ? run_reason
               : permission.kind == "program_run" && scene_failed ? std::string(codes::kProgramScenePreparationFailed)
                                                                 : state_reason;
    // Built in place (an initializer list would copy each member again).
    Object row;
    row.reserve(4U);
    row.emplace_back("command_kind", Str(permission.kind));
    row.emplace_back("semantic_target", target);
    row.emplace_back("allowed", CanonicalValue(ok));
    row.emplace_back("disabled_reason", ok ? CanonicalValue() : Str(reason));
    allowed.emplace_back(std::move(row));
  }
  std::string_view phase;
  switch (phase_) {
    case Phase::kStopping:
      phase = "stopping";
      break;
    case Phase::kSettling:
      phase = "settling";
      break;
    case Phase::kRestoringScene:
      phase = "restoring_scene";
      break;
    case Phase::kRestoringPosition:
      phase = "restoring_position";
      break;
    case Phase::kReleasing:
      phase = "releasing";
      break;
    case Phase::kNone:
    case Phase::kOpening:
      break;
  }
  // The claim, the terminal evidence and the accepted Reset of the cycle
  // (runtime.py `cycle_projection`; the six members the Manager's
  // ValidateProgramCycleStatus reads from P3, and the Kernel from Reset
  // proofs: KernelCycleStatus).
  const Object kernel = KernelCycleStatus();
  const auto kernel_member = [&kernel](const std::string_view name) {
    const CanonicalValue *value = Member(kernel, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  // The cycle's lifecycle command and the key that caused it (runtime.py:
  // `program_run` from Execute, `program_reset` from Reset).
  // (An offer's nested Reset records the Reset's own key.)
  const CanonicalValue current_kind = lifecycle_kind_.has_value() ? Str(*lifecycle_kind_) : CanonicalValue();
  const CanonicalValue causal_key = causal_key_.has_value() ? Str(*causal_key_) : CanonicalValue();
  // The announced run's projections (runtime.py `cycle_projection`): its
  // status, its runtime controls, and the revisions that pair them.
  const auto member = [](const Object &object, const std::string_view name) {
    const CanonicalValue *value = Member(object, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  CanonicalValue run;
  CanonicalValue controls;
  CanonicalValue recovery_offer;
  CanonicalValue run_end;
  CanonicalValue run_revision;
  CanonicalValue node_status_revision;
  CanonicalValue control_revision;
  if (owner_ != nullptr && announced) {
    Object status = owner_->StatusObject();
    run_revision = member(status, "run_revision");
    node_status_revision = member(status, "node_status_revision");
    run_end = member(status, "run_end");
    Object projection = owner_->RuntimeControlsObject(state_ == CycleState::kRunning);
    recovery_offer = member(projection, "recovery_offer");
    if (const CanonicalValue inner = member(projection, "runtime_controls"); inner.is_object())
      control_revision = member(inner.as_object(), "runtime_control_revision");
    run = CanonicalValue(std::move(status));
    controls = CanonicalValue(std::move(projection));
  }
  // OD-457: the failure holds operator commands released, newest first.
  CanonicalValue::Array releases;
  for (const FailureRelease &release : failure_releases_)
    releases.emplace_back(Object{{"program_run_id", Count(release.run)},
                                 {"node_instance_id", release.node.has_value() ? Str(*release.node) : CanonicalValue()},
                                 {"node_attempt_id", release.node.has_value() ? Count(release.attempt) : CanonicalValue()},
                                 {"request_key", Str(release.request_key)}});
  Object frame{
      {"cycle_generation", Count(generation_)},
      {"state", Str(CycleStateName(state_))},
      {"program_run_id", program_run_id},
      {"cycle_claim_generation", kernel_member("cycle_claim_generation")},
      {"terminal_or_settlement_reference", kernel_member("terminal_or_settlement_reference")},
      // The journaled cycle row's revision (Journal: it moves with the row).
      {"execution_control_revision", Count(journal_.cycle().execution_control_revision)},
      {"causal_request_key", std::move(causal_key)},
      {"current_command_kind", std::move(current_kind)},
      {"runner_commands", CanonicalValue(Object{
                              {"in_progress", current_.has_value() && listed(*current_)
                                                  ? CanonicalValue(StatusRow(*current_))
                                                  : CanonicalValue()},
                              {"ended", CanonicalValue(std::move(ended))}})},
      {"failure", FailureValue()},
      {"failure_releases", CanonicalValue(std::move(releases))},
      {"reset_phase", phase.empty() ? CanonicalValue() : Str(phase)},
      {"reset_options",
       state_ == CycleState::kResetting
           ? CanonicalValue(Object{{"reload_initial_scene", CanonicalValue(reload_initial_scene_)},
                                   {"reset_robot_position", CanonicalValue(reset_robot_position_)},
                                   {"reset_stored_values", CanonicalValue(reset_stored_values_)}})
           : CanonicalValue()},
      // runtime.py 1985-1990 (`add_reset_robot_position`), from F19.
      {"reset_robot_position", CanonicalValue(ResetPositionStatus())},
      {"allowed_commands", CanonicalValue(std::move(allowed))},
      {"run_revision", std::move(run_revision)},
      {"node_status_revision", std::move(node_status_revision)},
      {"runtime_control_revision", std::move(control_revision)},
      {"recovery_offer", std::move(recovery_offer)},
      {"run", std::move(run)},
      {"runtime_controls", std::move(controls)},
      {"run_end", std::move(run_end)}};
  return CycleFrame{CanonicalValue(std::move(frame)), kernel};
}

void CycleOwner::PublishInitial() {
  dirty_ = true;
  BuildStatus();
}

void CycleOwner::Changed() {
  Journal();
  dirty_ = true;
}

void CycleOwner::BuildStatus() {
  if (!dirty_)
    return;
  dirty_ = false;
  // OD-467 (f): the read model follows the changes (memory only:
  // the frame built, one pointer swap under the surface's leaf lock).
  auto next = std::make_shared<const CycleFrame>(Frame());
  const StatusChange change = frame_ != nullptr ? ClassifyStatusChange(*frame_, *next) : StatusChange::kTransition;
  if (change == StatusChange::kNone) {
    PublishValues();  // a value-only change (the run's keys) still reaches P2
    return;
  }
  frame_ = std::move(next);
  status_.Update(frame_);
  const Nanoseconds now = clock_.Now();
  if (change == StatusChange::kTransition) {
    // Sent at once; the window restarts from it (a pending progress frame
    // is older: this newer full state carries it).
    rate_.Published(now);
    Send();
  } else if (rate_.Changed(now)) {
    Send();
  }
}

void CycleOwner::Send() {
  status_.Send(frame_);
  PublishValues();
}

void CycleOwner::ReplyAccepted(const std::uint64_t reply_id, const Row &row) {
  // OD-467 (1): the client follows the row in `cycle_status` from the reply
  // on, so the read model shows it first (built now when this turn changed
  // it; a resent key's row is shown already).
  BuildStatus();
  replies_.Accepted(reply_id, View(row));
}

void CycleOwner::OnTurnEnd() {
  for (const auto &read : ended_reads_)
    loop_.ForgetOwnerSink(*read);
  ended_reads_.clear();
  if (cell_source_ != nullptr)
    cell_source_->ReleaseEnded();
  for (const auto &check : ended_checks_)
    loop_.ForgetOwnerSink(*check);
  ended_checks_.clear();
  // OD-467 (f): when the loop has nothing left to run (it goes idle),
  // after the turns' requests were sent.
  if (!loop_.RunReady())
    BuildStatus();
  if (rate_.Due(clock_.Now()))
    Send();  // the coalesced progress: the newest frame
  // OD-455: the counts whose period ended (a records deadline, never a
  // run's: no run is woken for it).
  if (history_ != nullptr)
    history_->FlushDueCounts();
}

std::optional<Nanoseconds> CycleOwner::Deadline() const {
  const auto status = rate_.Deadline();
  const auto counts = history_ != nullptr ? history_->Deadline() : std::nullopt;
  if (!counts.has_value())
    return status;
  return status.has_value() ? std::min(*status, *counts) : counts;
}

void CycleOwner::SetState(const CycleState state) {
  if (state_ == state)
    return;
  state_ = state;
  Changed();
}

void CycleOwner::Journal() {
  // Memory first: a commit is posted only when the row changed.
  CycleRow row;
  row.cycle_generation = generation_;
  row.state = std::string(CycleStateName(state_));
  row.program_run_id = run_;
  if (claim_.has_value())
    row.claim_json = content_identity::canonical_json(CanonicalValue(*claim_));
  row.terminal_reference = terminal_reference_;
  row.current_command_kind = lifecycle_kind_;
  row.causal_request_key = causal_key_;
  if (failure_.has_value())
    row.failure_json = content_identity::canonical_json(FailureValue());
  switch (phase_) {
    case Phase::kStopping:
      row.reset_phase = "stopping";
      break;
    case Phase::kSettling:
      row.reset_phase = "settling";
      break;
    case Phase::kRestoringScene:
      row.reset_phase = "restoring_scene";
      break;
    case Phase::kRestoringPosition:
      row.reset_phase = "restoring_position";
      break;
    case Phase::kReleasing:
      row.reset_phase = "releasing";
      break;
    case Phase::kNone:
    case Phase::kOpening:
      break;
  }
  // `execution_control_revision` (cycle_journal.py: + 1 with each change of
  // the cycle row), the frame's control key with the generation.
  const CycleRow &previous = journal_.cycle();
  row.execution_control_revision = previous.execution_control_revision;
  // An accepted failure-hold release advances it once, though the row is
  // otherwise unchanged (runtime.py: the Runner advances it for each
  // release; test_failure_release_revision.py; S2.8).
  if (pending_release_advances_ > 0U) {
    row.execution_control_revision += pending_release_advances_;
    pending_release_advances_ = 0U;
  } else if (!(row == previous)) {
    ++row.execution_control_revision;
  }
  journal_.SetCycle(std::move(row));
}

// ---------------------------------------------------------------------------
// Stored-value commands (S2.5; runtime.py `_persistent_edit`).
// ---------------------------------------------------------------------------

void CycleOwner::StartStoredValueCommand(Row &row, const StoredValueCommand::Action action,
                                         const OperatorCommand &command) {
  if (applied_values_ == nullptr || stored_values_ == nullptr) {
    End(row, Error(stored_values_ == nullptr ? codes::kPersistentKeyRegisterUnavailable
                                             : codes::kPersistentKeyProgramUnavailable,
                   "the Program engine cannot read the Applied Program's stored values"));
    return;
  }
  const bool edit = action != StoredValueCommand::Action::kReconcile;
  if (edit && !row.request_key.empty() && journal_.HasPersistentRequest(row.request_key)) {
    End(row, Error(codes::kPersistentKeyRequestReplayed,
                   "request " + row.request_key + " was already applied; it is never applied again"));
    return;
  }
  std::optional<StoredValueCommand::LiveRun> live;
  if (owner_ != nullptr && run_.has_value() && !RunStateTerminal(owner_->state()))
    live = StoredValueCommand::LiveRun{*run_, owner_->revision(),
                                       Text(start_members_, "expected_applied_record_digest")};
  if (stored_command_ != nullptr)
    loop_.ForgetOwnerSink(*stored_command_);
  const std::uint64_t id = row.id;
  stored_command_ = std::make_unique<StoredValueCommand>(
      requests_, stored_values_, *applied_values_, action, command.members, std::move(live),
      [this, id](StoredValueCommand::Outcome outcome) { StoredValueDone(id, std::move(outcome)); });
  // An edit is accepted here (OD-214: its reply is the row); the
  // reconciliation is answered after its work, with its result (app.py
  // "lane").
  if (edit)
    Accept(row, "applying");
  stored_command_->Start();
}

void CycleOwner::StoredValueDone(const std::uint64_t row_id, StoredValueCommand::Outcome outcome) {
  Row *row = Find(row_id);
  if (row == nullptr)
    return;
  if (auto *refused = std::get_if<TypedError>(&outcome)) {
    End(*row, std::move(*refused));
    return;
  }
  if (auto *to_run = std::get_if<StoredValueCommand::ToRun>(&outcome)) {
    if (owner_ == nullptr) {
      End(*row, Error(codes::kPersistentKeyRunConflict, "the run holding these values ended"));
      return;
    }
    // The run's own store takes the edit (D23: its reply waits for the
    // publication frames' answers); the row ends with the run's answer.
    row->persistent_request = true;
    owner_->Post(RunCommand{row->id, std::move(to_run->kind), std::move(to_run->members)});
    Changed();
    return;
  }
  if (stored_command_ != nullptr && stored_command_->read_values().has_value())
    last_applied_values_ = stored_command_->read_values();
  row->result = std::get<Object>(std::move(outcome));
  row->persistent_request = row->kind != "reconcile_persistent_values";
  if (cell_source_ == nullptr || stored_command_ == nullptr) {
    End(*row, std::nullopt);
    return;
  }
  if (stored_command_->action() == StoredValueCommand::Action::kReconcile) {
    // A committed Apply: the between-runs source follows it (an unchanged
    // identity keeps its source; runtime.py `reconcile_persistent_values`).
    cell_source_->Follow();
    End(*row, std::nullopt);
    return;
  }
  // An edit without a run: mirrored into the between-runs source; the row
  // ends once the host answered its frames (`_follow_idle_persistent_edit`).
  const Object &members = stored_command_->members();
  std::vector<MirroredEdit> edits;
  if (stored_command_->action() == StoredValueCommand::Action::kClear) {
    if (const auto &values = stored_command_->read_values(); values.has_value() && values->activation.program)
      for (const auto &[key, declaration] : values->activation.program->keys())
        if (declaration.persistence == KeyPersistence::kPersistent &&
            (declaration.access == KeyAccess::kWrite || declaration.access == KeyAccess::kReadWrite))
          edits.push_back(MirroredEdit{key, std::nullopt});
  } else {
    const CanonicalValue *value = Member(members, "value");
    edits.push_back(MirroredEdit{Text(members, "key"),
                                 stored_command_->action() == StoredValueCommand::Action::kSet && value != nullptr
                                     ? std::optional<CanonicalValue>(*value)
                                     : std::nullopt});
  }
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  if (!row->request_key.empty())
    origin.request_key = row->request_key;
  if (const std::string label = Text(members, "source_label"); !label.empty())
    origin.source_label = label;
  cell_source_->Mirror(edits, origin, [this, row_id] {
    if (Row *waiting = Find(row_id))
      End(*waiting, std::nullopt);
  });
}

void CycleOwner::SetStoredValues(PersistentRegister *stored, AppliedValueSource *applied, LogSink *log) {
  stored_values_ = stored;
  applied_values_ = applied;
  if (cell_source_ != nullptr)
    loop_.ForgetOwnerSink(*cell_source_);
  cell_source_.reset();
  if (stored == nullptr || applied == nullptr)
    return;  // No register: no between-runs source can exist.
  cell_source_ = std::make_unique<CellValueSource>(requests_, *stored, *applied,
                                                   [this] { return BetweenRunsContext(); });
  cell_source_->SetFaultLatch(fault_latch_);
  cell_source_->SetLog(log);
}

void CycleOwner::EstablishBetweenRunsSource() {
  // runtime.py `_establish_startup_bbkey_source`: idle cycle only.
  if (cell_source_ != nullptr && state_ == CycleState::kIdleAfterReset && !run_.has_value())
    cell_source_->Follow();
}

CellContext CycleOwner::BetweenRunsContext() const {
  CellContext context;
  context.cycle_generation = generation_;
  context.run_open = run_.has_value();
  context.latest_fact = [this](const FactKey &key) { return loop_.LatestFact(key); };
  for (const auto &[rule, keys] : rule_catalog_) {
    if (keys.is_array())
      for (const auto &key : keys.as_array())
        if (key.is_string())
          context.rule_keys.insert(key.as_string());
    const Object *fact =
        loop_.LatestFact(MakeFactKey(std::string(el::kFactRuleState), {{"rule_id", CanonicalValue(rule)}}));
    const std::string state = fact != nullptr ? Text(*fact, "state") : std::string();
    context.rule_states.emplace_back(
        rule, std::find(kInterruptStateValues.begin(), kInterruptStateValues.end(), state) != kInterruptStateValues.end()
                  ? std::optional<std::string>(state)
                  : std::nullopt);
  }
  return context;
}

// ---------------------------------------------------------------------------
// P1 reads served by the loop or from what it published (S2.5).
// ---------------------------------------------------------------------------

void CycleOwner::StartNodeAvailability(OperatorCommand command) {
  // The Manager's run-start check sends the selection's identities only
  // (S1.10b): {applied: {graph_revision, node_environment_digest,
  // program_binding_id, program_revision, retained_bundle_id, scenario_id,
  // source: {record_digest}}}.
  const CanonicalValue *applied = Member(command.members, "applied");
  bool valid = command.members.size() == 1U && applied != nullptr && applied->is_object() &&
               applied->as_object().size() == 7U;
  if (valid) {
    for (const char *name : {"graph_revision", "node_environment_digest", "program_binding_id",
                             "program_revision", "retained_bundle_id", "scenario_id"})
      valid = valid && !Text(applied->as_object(), name).empty();
    const CanonicalValue *source = Member(applied->as_object(), "source");
    valid = valid && source != nullptr && source->is_object() && source->as_object().size() == 1U &&
            !Text(source->as_object(), "record_digest").empty();
  }
  if (!valid) {
    TypedError refusal = Error(codes::kProgramEngineRequestInvalid,
                               "the Program engine refused a malformed request");
    refusal.producer = std::string(kEngineProducer);
    replies_.Refused(command.reply_id, std::move(refusal));
    return;
  }
  const std::uint64_t read = next_read_++;
  const std::uint64_t reply = command.reply_id;
  Object identities = applied->as_object();
  // The owner facts too: the Manager graph (L2) and the host's targets (L1).
  auto reads = std::make_unique<AppliedReads>(
      requests_, identities, true,
      [this, read, reply, identities](std::variant<AppliedReads::Result, TypedError> outcome) {
        NodeAvailabilityDone(read, reply, identities, std::move(outcome));
      },
      nullptr, true);
  AppliedReads &started = *reads;
  availability_reads_.emplace(read, std::move(reads));
  started.Start();
}

void CycleOwner::StartNodePreview(OperatorCommand command) {
  // runtime.py `preview_node_correction`: P1 compared the path and the body
  // (`program_run_path_invalid`); the body's shape is the request model's.
  const auto request = DecodeNodePreviewRequest(command.program_run_id.value_or(0U), command.members);
  if (!request.has_value()) {
    TypedError refusal = Error(codes::kProgramEngineRequestInvalid,
                               "the Program engine refused a malformed request");
    refusal.producer = std::string(kEngineProducer);
    replies_.Refused(command.reply_id, std::move(refusal));
    return;
  }
  if (!run_.has_value() || *run_ != request->program_run_id || owner_ == nullptr) {
    replies_.Refused(command.reply_id, Error(codes::kProgramRunNotFound,
                                             "Program run " + std::to_string(request->program_run_id) +
                                                 " is not known"));
    return;
  }
  // The exact held attempt of this node (`intervention(node_attempt_id)`):
  // one of the run owner's offers (a failure or an operator-Stop hold).
  bool held = false;
  for (const auto &offer : owner_->Offers())
    held = held || (offer.node_attempt_id == request->node_attempt_id &&
                    offer.node_instance_id == request->node_instance_id);
  auto previewed = starter_.PreviewNodeCorrection(*run_, owner_->revision(), held, *request);
  if (auto *refused = std::get_if<TypedError>(&previewed)) {
    replies_.Refused(command.reply_id, std::move(*refused));
    return;
  }
  Object reply = std::get<Object>(std::move(previewed));
  const CanonicalValue *operation = Member(reply, "operation");
  if (operation == nullptr || operation->is_null()) {
    replies_.Answered(command.reply_id, CanonicalValue(std::move(reply)));
    return;
  }
  // The host still serves the captured deployment, read without waiting.
  const std::uint64_t check_id = next_read_++;
  const std::uint64_t reply_id = command.reply_id;
  const std::string graph = Text(reply, "graph_revision");
  const std::string bundle = Text(reply, "retained_bundle_id");
  auto check = std::make_unique<PreviewDeploymentCheck>(
      graph, bundle, [this, check_id, reply_id, reply](std::optional<std::string> problem) mutable {
        if (const auto found = preview_checks_.find(check_id); found != preview_checks_.end()) {
          ended_checks_.push_back(std::move(found->second));
          preview_checks_.erase(found);
        }
        if (problem.has_value()) {
          PutMember(reply, "target", CanonicalValue());
          PutMember(reply, "operation", CanonicalValue());
          PutMember(reply, "unavailable_reason",
                    CanonicalValue(Object{{"code", Str(codes::kExecutionOwnerUnavailable)},
                                          {"message", Str(problem->empty() ? std::string(codes::kExecutionOwnerUnavailable)
                                                                           : *problem)}}));
        }
        replies_.Answered(reply_id, CanonicalValue(std::move(reply)));
      });
  PreviewDeploymentCheck &started = *check;
  preview_checks_.emplace(check_id, std::move(check));
  auto sent = requests_.Send(0U, LinkId::kExecutionHost,
                             OutgoingRequest{{{"kind", Str("run")}}, "targets", {}, false}, started);
  if (auto *refused = std::get_if<TypedError>(&sent))
    started.Finish(refused->message);
}

void CycleOwner::NodeAvailabilityDone(const std::uint64_t read, const std::uint64_t reply,
                                      const Object &identities,
                                      std::variant<AppliedReads::Result, TypedError> outcome) {
  // Ended from inside its own answer: released at the turn end.
  if (const auto found = availability_reads_.find(read); found != availability_reads_.end()) {
    ended_reads_.push_back(std::move(found->second));
    availability_reads_.erase(found);
  }
  if (auto *refused = std::get_if<TypedError>(&outcome)) {
    replies_.Refused(reply, std::move(*refused));
    return;
  }
  auto &result = std::get<AppliedReads::Result>(outcome);
  const Object environment = result.node_environment.value_or(Object{});
  if (const std::string digest = Text(environment, "environment_digest");
      !digest.empty() && digest != Text(identities, "node_environment_digest")) {
    replies_.Refused(reply, Error(codes::kProgramNodeAvailabilityIncompatible,
                                  "the node environment changed since the Manager's check"));
    return;
  }
  auto availability = starter_.NodeAvailability(result.applied, environment, result.targets);
  if (auto *refused = std::get_if<TypedError>(&availability)) {
    replies_.Refused(reply, std::move(*refused));
    return;
  }
  // runtime.py `node_availability`: the facts it was computed from, and
  // their digest with it.
  const Object *cell = loop_.LatestFact(CellFactKey());
  const CanonicalValue *admission = cell != nullptr ? Member(*cell, "admission_generation") : nullptr;
  const CanonicalValue *source = Member(identities, "source");
  Object facts{
      {"admission_generation", admission != nullptr ? *admission : CanonicalValue()},
      {"applied_record_digest", source != nullptr && source->is_object()
                                    ? *Member(source->as_object(), "record_digest")
                                    : CanonicalValue()},
      {"cycle_generation", Count(generation_)},
      {"graph_revision", *Member(identities, "graph_revision")},
      {"node_environment_digest", *Member(identities, "node_environment_digest")},
      {"owner_id", Str("program-runner")},
      {"program_binding_id", *Member(identities, "program_binding_id")},
      {"program_revision", *Member(identities, "program_revision")},
      {"retained_bundle_id", *Member(identities, "retained_bundle_id")},
      {"scenario_id", *Member(identities, "scenario_id")},
  };
  Object digested = facts;
  digested.emplace_back("availability", std::get<CanonicalValue>(availability));
  facts.emplace_back("content_digest",
                     Str(content_identity::sha256_digest(
                         content_identity::canonical_json(CanonicalValue(std::move(digested))))));
  replies_.Answered(reply, CanonicalValue(Object{
                               {"schema_version", Str("manyforge.program_node_availability.v2")},
                               {"source", CanonicalValue(std::move(facts))},
                               {"availability", std::move(std::get<CanonicalValue>(availability))},
                           }));
}

namespace {

[[nodiscard]] std::string_view AccessName(const KeyAccess access) {
  switch (access) {
    case KeyAccess::kRead:
      return "read";
    case KeyAccess::kWrite:
      return "write";
    case KeyAccess::kReadWrite:
      return "read_write";
  }
  return "read_write";
}

}  // namespace

void CycleOwner::PublishValues() {
  if (values_sink_ == nullptr)
    return;
  // runtime.py `read_runtime_blackboard`: the run's declared keys with
  // their current values (display only).
  CanonicalValue blackboard;
  if (owner_ != nullptr && owner_->store() != nullptr && run_.has_value()) {
    CanonicalValue::Array keys;
    for (const auto &row : owner_->store()->CurrentValues()) {
      Object entry{{"key", Str(row.key)}, {"type", Str(row.type)}, {"value_state", Str(row.value_state)}};
      if (row.value.has_value())
        entry.emplace_back("value", *row.value);
      keys.emplace_back(std::move(entry));
    }
    blackboard = CanonicalValue(Object{
        {"schema_version", Str("manyforge.program_runtime_blackboard_values.v1")},
        {"owner_id", Str("program-runner")},
        {"program_run_id", Count(*run_)},
        {"run_revision", Count(owner_->revision())},
        {"node_status_revision", Count(owner_->revision())},
        {"keys", CanonicalValue(std::move(keys))},
    });
  }
  // runtime.py `_persistent_values`: the Applied project's stored values, as
  // a run would restore them, once a stored-value command read the Applied
  // Program (Headless sends `reconcile_persistent_values` after each Apply).
  CanonicalValue persistent;
  if (stored_values_ != nullptr && last_applied_values_.has_value() &&
      last_applied_values_->activation.program != nullptr) {
    const AppliedValues &values = *last_applied_values_;
    const auto &activation = values.activation;
    const auto &stored = stored_values_->activation();
    const bool reconciled = stored.has_value() && stored->record_digest == activation.record_digest &&
                            stored->project_path == activation.project_path;
    const auto rows = reconciled ? stored_values_->Values(activation.project_path)
                                 : std::map<std::string, StoredValue>{};
    const KeyValues restorable =
        reconciled ? stored_values_->Restore(activation.project_path, *activation.program) : KeyValues{};
    CanonicalValue::Array keys;
    for (const auto &[key, declaration] : activation.program->keys()) {
      if (declaration.persistence != KeyPersistence::kPersistent)
        continue;
      const auto row = rows.find(key);
      const bool present = row != rows.end() && restorable.contains(key);
      keys.emplace_back(Object{
          {"key", Str(key)},
          {"type", Str(declaration.type)},
          {"access", Str(AccessName(declaration.access))},
          {"has_initial", CanonicalValue(declaration.initial.has_value())},
          {"initial", declaration.initial.value_or(CanonicalValue())},
          {"stored", CanonicalValue(present)},
          {"value", present ? row->second.value : CanonicalValue()},
          {"sequence", present ? row->second.sequence : CanonicalValue()},
      });
    }
    const bool live = owner_ != nullptr && run_.has_value() && !RunStateTerminal(owner_->state()) &&
                      Text(start_members_, "expected_applied_record_digest") == activation.record_digest;
    CanonicalValue::Array edits;
    for (auto &edit : stored_values_->Edits(activation.project_path))
      edits.push_back(std::move(edit));
    persistent = CanonicalValue(Object{
        {"schema_version", Str("manyforge.persistent_key_values.v3")},
        {"scenario_id", Str(values.scenario_id)},
        {"project_path", Str(activation.project_path)},
        {"program_revision", Str(values.program_revision)},
        {"program_run_id", live ? Count(*run_) : CanonicalValue()},
        {"sequence", Count(stored_values_->sequence())},
        {"keys", CanonicalValue(std::move(keys))},
        {"edits", CanonicalValue(std::move(edits))},
    });
  }
  values_sink_->PublishValues(Object{{"persistent_register_configured", CanonicalValue(stored_values_ != nullptr)},
                                     {"runtime_blackboard", std::move(blackboard)},
                                     {"persistent_values", std::move(persistent)}});
}

// ---------------------------------------------------------------------------
// The Reset's History outcome (S2.5, P4; runtime.py `_record_reset`).
// ---------------------------------------------------------------------------

void CycleOwner::RecordReset(const Row &row, const std::optional<TypedError> &refusal) {
  if (history_ == nullptr)
    return;
  ResetOutcomeFacts facts;
  const Object empty;
  const Object &chosen = row.reset_members.has_value() ? *row.reset_members : empty;
  facts.reload_initial_scene = Flag(chosen, "reload_initial_scene");
  facts.reset_robot_position = Flag(chosen, "reset_robot_position");
  facts.reset_stored_values = Flag(chosen, "reset_stored_values");
  facts.program_run_id = row.reset_run;
  // Set only when this Reset reloaded and verified the scene (OD-305).
  if (row.reset_scene.has_value()) {
    facts.program_revision = row.reset_scene->program_revision;
    facts.applied_record_digest = row.reset_scene->applied_record_digest;
    facts.scene_revision_id = row.reset_scene->scene_revision_id;
    facts.scene_content_hash = row.reset_scene->scene_content_hash;
  }
  if (!refusal.has_value()) {
    facts.outcome = "succeeded";
  } else {
    // runtime.py `_record_reset`: the outcome its command row ends with.
    facts.outcome = std::string(RowOutcome(row, refusal));
    facts.error = refusal;
    if (row.reset_cause_code.has_value())
      facts.cause_code = row.reset_cause_code;
    else if (const CanonicalValue *cause = Member(refusal->details, "cause_code"); cause != nullptr && cause->is_string())
      facts.cause_code = cause->as_string();
  }
  history_->ResetOutcome(facts);
}

}  // namespace manyforge::program_engine
