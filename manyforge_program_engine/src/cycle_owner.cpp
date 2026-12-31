#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/catalog_rules.hpp"

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

namespace el = engine_link;
using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Str(const std::string_view text) { return CanonicalValue(std::string(text)); }
[[nodiscard]] CanonicalValue Count(const std::uint64_t value) {
  return IntegerValue(static_cast<std::int64_t>(value));
}
/// A wall-clock ns as the schema's JSON view writes an int64 (common.fbs:
/// a number, decimal text beyond the safe range; OD-499 (62) B8: one integer
/// ns representation).
[[nodiscard]] CanonicalValue Time(const std::optional<Nanoseconds> &at) {
  return at.has_value() ? content_identity::nonnegative_int64_value(*at) : CanonicalValue();
}

using link::schema_json::FindMember;

[[nodiscard]] std::string Text(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

/// The refusal's own `effect_disposition` says the effect never happened
/// (`known_no_effect`, runtime.py 6807-6824): the typed member of the arms
/// that carry one.
[[nodiscard]] bool KnownNoEffect(const TypedError &error) {
  if (error.empty())
    return false;
  const link::LinkError &failure = error.error();
  const auto disposition = [](const auto *details) {
    return details != nullptr && details->effect_disposition().has_value() &&
           *details->effect_disposition() == link::ErrorDetailsInvalidRequestEffectDisposition::known_no_effect;
  };
  switch (failure.details_type()) {
    case link::ErrorDetails::program_run: {
      const auto *details = failure.details_as_program_run();
      return details != nullptr && details->effect_disposition() != nullptr &&
             details->effect_disposition()->string_view() == "known_no_effect";
    }
    case link::ErrorDetails::invalid_request:
      return disposition(failure.details_as_invalid_request());
    case link::ErrorDetails::kernel_refusal:
      return disposition(failure.details_as_kernel_refusal());
    case link::ErrorDetails::planning_failure:
      return disposition(failure.details_as_planning_failure());
    case link::ErrorDetails::rule_hold:
      return disposition(failure.details_as_rule_hold());
    default:
      return false;
  }
}

/// An error as the status and the journal show it (the schema's writer:
/// code, reason, details, producer, cause, external text).
[[nodiscard]] Object ErrorObject(const TypedError &error) {
  CanonicalValue value = ErrorValue(error);
  return value.is_object() ? value.as_object() : Object{};
}

/// runtime.py: an Active TCP reset failure is the scene restore's, with the
/// host's refusal as its typed cause (behaviour row B-6).
[[nodiscard]] TypedError ActiveTcpResetFailed(const TypedError &cause) {
  return TypedError::Make(codes::kProgramCycleResetScenePreparationFailed, ErrorReason::active_tcp_reset_failed,
                          {.cause = &cause.error()});
}

/// The code beneath a failure: the cause it carries, else empty.
[[nodiscard]] std::string_view CauseCode(const TypedError &error) {
  if (error.empty())
    return {};
  const link::ErrorCause *cause = error.cause();
  return cause != nullptr && cause->code() != nullptr ? cause->code()->string_view() : std::string_view();
}

/// F18: the gripper targets the Program's `gripper.wait_for_status` nodes
/// name ({component_id, command_target_id}); their status is a declared
/// subject.
[[nodiscard]] std::set<std::pair<std::string, std::string>> GripperWaitTargets(const link::ProgramDocument &program) {
  std::set<std::pair<std::string, std::string>> targets;
  ForEachProgramNode(program, [&targets](const link::ProgramNode &node) {
    if (node.parameters_type() != link::NodeParameters::gripper_wait_for_status)
      return;
    const auto parameters = params::FromTable(node.parameters_type(), node.parameters());
    const auto &wait = std::get<params::GripperWaitForStatusParameters>(parameters);
    if (wait.target.has_value() && !wait.target->component_id.empty() && !wait.target->command_target_id.empty())
      targets.emplace(wait.target->component_id, wait.target->command_target_id);
  });
  return targets;
}

/// A text member of `object`; null when absent or not text.
[[nodiscard]] const std::string *TextMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_string() ? &value->as_string() : nullptr;
}

/// A terminal run state's History outcome (`program_run_finished`).
[[nodiscard]] link::P4RunEventOutcome RunEventOutcomeOf(const RunState state) noexcept {
  switch (state) {
    case RunState::kSucceeded:
      return link::P4RunEventOutcome::succeeded;
    case RunState::kFailed:
      return link::P4RunEventOutcome::failed;
    default:
      return link::P4RunEventOutcome::stopped;
  }
}

/// P1's run commands and the run owner's kind for each (F5: by tag;
/// `reset_runtime_blackboard` comes from a stored-value Reset, not from P1).
// `apply_recovery_action` is CycleRecoveryActionRequest {offer_id,
// offer_revision, action_id, reason?}: a hold's offer or an operator
// question's (the option id is the action); the run checks it.
[[nodiscard]] std::optional<RunCommandKind> RunKindOf(const link::P1Command command) noexcept {
  switch (command) {
    case link::P1Command::resume_motion:
      return RunCommandKind::kResumeMotion;
    case link::P1Command::start_motion:
      return RunCommandKind::kStartMotion;
    case link::P1Command::resume_halt:
      return RunCommandKind::kResumeHalt;
    case link::P1Command::apply_recovery_action:
      return RunCommandKind::kApplyRecoveryAction;
    case link::P1Command::write_runtime_blackboard:
      return RunCommandKind::kWriteRuntimeBlackboard;
    case link::P1Command::prepare_manual_handover:
      return RunCommandKind::kPrepareManualHandover;
    case link::P1Command::stage_manual_result:
      return RunCommandKind::kManualResult;
    default:
      return std::nullopt;
  }
}


template <class T, class Variant>
struct IsAlternative;
template <class T, class... Alternatives>
struct IsAlternative<T, std::variant<Alternatives...>>
    : std::bool_constant<(std::is_same_v<T, Alternatives> || ...)> {};

/// A run command's members (RunRequest's alternatives), else nullopt.
[[nodiscard]] std::optional<RunRequest> RunRequestOf(OperatorRequest request) {
  return std::visit(
      [](auto &&members) -> std::optional<RunRequest> {
        using T = std::decay_t<decltype(members)>;
        if constexpr (IsAlternative<T, RunRequest>::value)
          return RunRequest(std::forward<decltype(members)>(members));
        else
          return std::nullopt;
      },
      std::move(request));
}

/// A count as the wire's JSON shows it (above 2^53 - 1: decimal text).
[[nodiscard]] CanonicalValue WireCount(const std::uint64_t value) {
  return value > 9007199254740991U ? CanonicalValue(std::to_string(value))
                                   : CanonicalValue(static_cast<double>(value));
}
template <class T>
[[nodiscard]] CanonicalValue OrNull(const std::optional<T> &value) {
  if (!value.has_value())
    return CanonicalValue();
  if constexpr (std::is_same_v<T, std::string>)
    return Str(*value);
  else
    return WireCount(*value);
}

/// The Reset request's members as sent (`ProgramCycleResetRequest`,
/// headless_api models.py 833-848; p1.fbs P1ResetCycleRequest: every member,
/// an absent nullable one null), whose digest names the accepted Reset.
[[nodiscard]] Object ResetPayload(const ResetCycleRequest &request) {
  return {{"request_key", Str(request.request_key)},
          {"source_label", Str(request.source_label)},
          {"reload_initial_scene", CanonicalValue(request.reload_initial_scene)},
          {"reset_robot_position", CanonicalValue(request.reset_robot_position)},
          {"reset_stored_values", CanonicalValue(request.reset_stored_values)},
          {"program_run_id", OrNull(request.program_run_id)},
          {"expected_cycle_generation", OrNull(request.expected_cycle_generation)},
          {"expected_claim_generation", OrNull(request.expected_claim_generation)},
          {"terminal_reference", OrNull(request.terminal_reference)},
          {"settlement_evidence_digest", OrNull(request.settlement_evidence_digest)}};
}

/// The run start's and the Reset's member-less requests (encoded inside Send).
const link::ManagerAppliedSelectionCommandIn kSelectionCommand{};
const link::ManagerManagerGraphCommandIn kManagerGraphCommand{};
const link::ManagerNodeEnvironmentCommandIn kEnvironmentCommand{};
const link::TargetsCommandIn kTargetsCommand{};
const link::ResetRuleActivationCommandIn kResetRuleActivation{};

/// A claim receipt as canonical JSON: an identity edge (its settlement
/// digests, the journal row's claim text), from the typed table
/// (schema_json; owed: the byte-identity test against 0.4.1's JSON).
[[nodiscard]] CanonicalValue ClaimJson(const link::CellAdmissionClaim &claim) {
  static const int index = link::schema_json::TableIndex("CellAdmissionClaim");
  return link::schema_json::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&claim), index);
}

/// The Applied selection as canonical JSON: the run start's reapplied
/// check compares the selection read before and after the claim.
[[nodiscard]] std::string SelectionJson(const link::AppliedSelection &selection) {
  return link::schema_json::CanonicalJsonOf(&selection, "AppliedSelection");
}

/// The engine's cycle states as the Kernel's (shared.fbs ProgramCycleState).
[[nodiscard]] link::ProgramCycleState WireCycleState(const CycleState state) noexcept {
  switch (state) {
    case CycleState::kIdleAfterReset:
      return link::ProgramCycleState::idle_after_reset;
    case CycleState::kStarting:
      return link::ProgramCycleState::starting;
    case CycleState::kRunning:
      return link::ProgramCycleState::running;
    case CycleState::kResetting:
      return link::ProgramCycleState::resetting;
    case CycleState::kTerminalAwaitingReset:
      return link::ProgramCycleState::terminal_awaiting_reset;
  }
  return link::ProgramCycleState::idle_after_reset;
}

/// The `edge_member` numbers of the "ordered" facts this owner reads
/// (l1_values.fbs: RuleStateValue.state, RunScopeValue's hold `frozen`).
constexpr std::uint8_t kRuleStateMember = 0U;
constexpr std::uint8_t kRunScopeFrozenMember = 3U;

/// Each edge of `member` an ordered fact carries (OD-470 (bp) 145, form A:
/// the first `edge_count` entries), in order.
template <class Visit>
void ForEachEdge(const link::L1FactFrame &fact, const std::uint8_t member, Visit &&visit) {
  const auto *edges = fact.edges();
  const std::uint32_t count = std::min<std::uint32_t>(fact.edge_count(), edges->size());
  for (std::uint32_t i = 0U; i < count; ++i)
    if (const link::FactEdge *edge = edges->Get(i); edge->member() == member)
      visit(*edge);
}

/// `interrupt_state.<rule>`'s value (program_values.hpp
/// kInterruptStateValues); another state (`unknown`) or none: no value.
[[nodiscard]] std::optional<link::RuleState> InterruptState(const std::optional<link::RuleState> state) {
  if (!state.has_value())
    return std::nullopt;
  const std::string_view name = link::EnumNameRuleState(*state);
  return std::find(kInterruptStateValues.begin(), kInterruptStateValues.end(), name) != kInterruptStateValues.end()
             ? state
             : std::nullopt;
}

/// program_runtime.py `_effectful_targets` (421-473), per node of the
/// Applied Program: the targets of the build catalog's effectful
/// `target_binding` requirements of the node's kind (a `when` condition and
/// the target parameter take the node's typed value, its literal or the
/// build's default, OD-493 D3; a signal reference resolves through the
/// binding's `signal_bindings`). A reference the rule cannot resolve refuses
/// the run as `program_run_admission_failed` with reason
/// `effectful_node_target_invalid` (runtime.py 4858-4859).
using EffectTargetMap = std::map<std::string, std::vector<std::pair<std::string, std::string>>, std::less<>>;
[[nodiscard]] std::variant<EffectTargetMap, TypedError> EffectTargets(const AppliedProgram &applied) {
  EffectTargetMap out;
  const link::ProgramDocument *program = applied.program();
  if (program == nullptr)
    return out;
  const CatalogParameterRules &catalog = CatalogParameterRules::Build();
  const link::ProgramBindingDocument *binding = applied.binding();
  std::optional<TypedError> refused;
  const auto refuse = [&refused](const link::ProgramNode &node, const std::string_view path,
                                 const ProblemKind problem) {
    if (refused.has_value())
      return;
    link::ValidationProblemIn finding;
    finding.path = path;
    finding.problem = problem;
    link::ErrorDetailsProgramRunIn details;
    details.problem = &finding;
    details.node_instance_id = node.instance_id()->string_view();
    refused = TypedError::Encode(codes::kProgramRunAdmissionFailed, ErrorReason::effectful_node_target_invalid,
                                 details);
  };
  const auto object = [](const CanonicalValue *value) -> const Object * {
    return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
  };
  // A signal reference's one captured target (component, command target).
  const auto signal_target = [binding](const std::string &component, const std::string &signal)
      -> std::optional<std::pair<std::string, std::string>> {
    std::optional<std::pair<std::string, std::string>> target;
    std::size_t matches = 0U;
    if (binding != nullptr)
      for (const link::ProgramBindingSignal *row : *binding->signal_bindings())
        if (row->reference()->component_id()->string_view() == component &&
            row->reference()->signal_name()->string_view() == signal) {
          ++matches;
          target.emplace(row->target()->component_id()->str(), row->target()->command_target_id()->str());
        }
    return matches == 1U ? target : std::nullopt;
  };
  ForEachProgramNode(*program, [&](const link::ProgramNode &node) {
    if (refused.has_value())
      return;
    const NodeKindRules *rules = catalog.Kind(node.parameters_type());
    if (rules == nullptr)
      return;
    std::optional<params::Parameters> parameters;
    std::set<std::pair<std::string, std::string>> targets;
    for (const CapabilityRequirement &requirement : rules->capabilities) {
      if (requirement.scope != "target_binding" || !requirement.target_parameter.has_value() || !requirement.effectful)
        continue;
      if (!parameters.has_value())
        parameters = params::FromTable(node.parameters_type(), node.parameters());
      if (requirement.when_parameter.has_value()) {
        const auto value = params::MemberValue(*parameters, *requirement.when_parameter);
        if (!value.has_value() || *value != requirement.when_equals)
          continue;
      }
      // OD-432: with `target_item_field`, each item of a list parameter.
      const auto selected = params::MemberValue(*parameters, *requirement.target_parameter);
      std::vector<const Object *> references;
      if (!requirement.target_item_field.empty()) {
        if (!selected.has_value() || !selected->is_array())
          return refuse(node, "target", ProblemKind::missing);
        for (const auto &item : selected->as_array())
          references.push_back(object(object(&item) != nullptr ? FindMember(*object(&item), requirement.target_item_field)
                                                               : nullptr));
      } else {
        references.push_back(selected.has_value() ? object(&*selected) : nullptr);
      }
      for (const Object *reference : references) {
        if (reference == nullptr)
          return refuse(node, "target", ProblemKind::missing);
        const std::string component = Text(*reference, "component_id");
        if (FindMember(*reference, "signal_name") != nullptr) {
          const auto target = signal_target(component, Text(*reference, "signal_name"));
          if (!target.has_value())
          return refuse(node, "target", ProblemKind::ambiguous_reference);
          if (target->first != component)
          return refuse(node, "target", ProblemKind::mismatch);
          targets.insert(*target);
          continue;
        }
        const std::string command = Text(*reference, "command_target_id");
        if (component.empty() || command.empty())
          return refuse(node, "target", ProblemKind::empty);
        targets.emplace(component, command);
      }
    }
    if (!targets.empty())
      out.emplace(node.instance_id()->str(),
                  std::vector<std::pair<std::string, std::string>>(targets.begin(), targets.end()));
  });
  if (refused.has_value())
    return *std::move(refused);
  return out;
}

/// production_ports.py `_require_captured_deployment`: the host still serves
/// the run's captured deployment (one L1 `targets`, an owner request). The
/// problem's text, or nullopt.
class PreviewDeploymentCheck final : public OwnerAnswerSink {
 public:
  using Done = std::function<void(std::optional<TypedError>)>;
  PreviewDeploymentCheck(std::string graph_revision, std::string retained_bundle_id, Done done)
      : graph_revision_(std::move(graph_revision)), retained_bundle_id_(std::move(retained_bundle_id)),
        done_(std::move(done)) {}
  void OnAnswer(const RequestRef, const LinkFrame &frame) override {
    const link::L1ResultFrame *result = frame.l1_result();
    if (result == nullptr)
      return;  // accepted, facts: the result follows
    if (const link::LinkError *error = result->error()) {
      Finish(TypedError::Make(codes::kExecutionOwnerUnavailable, std::nullopt, {.cause = error}));
      return;
    }
    const link::TargetsReply *reply = result->value_as_run_targets();
    const link::ExecutionIdentity *identity = reply != nullptr ? reply->identity() : nullptr;
    if (identity == nullptr || identity->graph_revision()->string_view() != graph_revision_ ||
        identity->retained_bundle_id()->string_view() != retained_bundle_id_)
      Finish(TypedError::Make(codes::kExecutionOwnerUnavailable));
    else
      Finish(std::nullopt);
  }
  void OnLinkLost(const RequestRef, const LinkLost &) override {
    Finish(TypedError::Make(codes::kExecutionOwnerUnavailable));
  }
  void Finish(std::optional<TypedError> problem) {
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
                       RunStarter &starter, CommandReplies &replies, StatusPublisher &status,
                       SceneTargetSource &scene_targets)
    : clock_(clock), loop_(loop), requests_(requests), starter_(starter), replies_(replies),
      status_(status), scene_targets_(scene_targets) {
  loop_.SetClient(*this);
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
  if (subject_reads_ != nullptr)
    loop_.ForgetOwnerSink(*subject_reads_);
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
  if (const auto *availability = std::get_if<NodeAvailabilityRequest>(&command.request)) {
    StartNodeAvailability(command.reply_id, *availability);
    return;
  }
  if (const auto *preview = std::get_if<NodePreviewRequest>(&command.request)) {
    StartNodePreview(command.reply_id, *preview);
    return;
  }
  const link::P1Command tag = command.kind;
  const std::string key = command.request_key.value_or(std::string());
  // R3: a resent key gets its kept row or its refusal back, and runs nothing.
  if (!key.empty()) {
    if (current_.has_value() && current_->request_key == key) {
      if (current_->replied)
        ReplyAccepted(command.reply_id, *current_);
      else
        replies_.Refused(command.reply_id, TypedError::Make(codes::kExecutionControlCommandInProgress));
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
    link::ErrorDetailsExecutionControlIn busy;
    busy.command_in_progress = current_->kind;
    replies_.Refused(command.reply_id, TypedError::Encode(codes::kExecutionControlIngressBusy, busy));
    return;
  }
  Row row;
  row.id = next_row_++;
  row.reply_id = command.reply_id;
  row.kind = link::EnumNameP1Command(tag);
  row.request_key = key;
  std::visit(
      [&row](const auto &members) {
        if constexpr (requires { members.source_label; })
          row.source_label = members.source_label;
        if constexpr (requires { members.key; })
          if (!members.key.empty())
            row.key = members.key;
        if constexpr (requires { members.node_instance_id; })
          row.node_instance_id = std::string(members.node_instance_id);
      },
      command.request);
  if (const auto *reset = std::get_if<ResetCycleRequest>(&command.request)) {
    // Its History outcome names what the operator asked (runtime.py
    // `_record_reset`), also when it is refused at once.
    row.reset_request = *reset;
    row.reset_run = run_;
  }
  current_ = std::move(row);
  Row &held = *current_;
  if (!Allowed(tag)) {
    // runtime.py `start_run` checks in this order: a cycle not Idle after an
    // explicit Reset first (`program_cycle_reset_required`), then the scene.
    if (tag == link::P1Command::start_run && state_ != CycleState::kIdleAfterReset) {
      End(held, TypedError::Make(codes::kProgramCycleResetRequired));
      return;
    }
    if (tag == link::P1Command::start_run && failure_.has_value() &&
        failure_->code() == codes::kProgramScenePreparationFailed) {
      // The allowed-commands table's reason (runtime.py): the scene is not
      // prepared until a preparation or a Reset converges it.
      End(held, TypedError::Make(codes::kProgramScenePreparationFailed, failure_->reason()));
      return;
    }
    End(held, TypedError::Make("program_cycle_state_" + std::string(CycleStateName(state_))));
    return;
  }
  if (tag == link::P1Command::start_run) {
    StartRun(held, std::get<StartRunRequest>(command.request));
    return;
  }
  if (tag == link::P1Command::reset_cycle) {
    const auto &reset = std::get<ResetCycleRequest>(command.request);
    StartReset(held, reset, ResetPayload(reset));
    return;
  }
  // OD-470 (r), C-053: a run command must name the current run (was: applied
  // to the current run whatever run it named).
  if (owner_ != nullptr && command.program_run_id.has_value() && *command.program_run_id != owner_->id() &&
      RunKindOf(tag).has_value()) {
    link::ErrorDetailsProgramRunIn details;
    details.program_run_id = *command.program_run_id;
    End(held, TypedError::Encode(codes::kProgramRunNotFound, ErrorReason::not_current_run, details));
    return;
  }
  if (const auto *recovery = std::get_if<RecoveryActionRequest>(&command.request);
      recovery != nullptr && owner_ != nullptr) {
    // runtime.py 6201-6250: an offer's `reset_cycle` authorizes the ordinary
    // Reset, which owns stopping, settlement and restoration; it is this
    // action's, with the key's nested-Reset part (request_keys.py
    // Part.NESTED_RESET = 3), no options, the current cycle and claim.
    if (recovery->action_id == "reset_cycle")
      for (const auto &offer : owner_->Offers()) {
        if (offer.offer_id != recovery->offer_id || recovery->offer_revision != offer.offer_revision ||
            std::find(offer.actions.begin(), offer.actions.end(), "reset_cycle") == offer.actions.end())
          continue;
        const auto nested = WithKeyPart(key, 3U);
        const std::optional<std::uint64_t> claim_generation = ClaimGeneration();
        ResetCycleRequest reset;
        reset.request_key = nested.value_or(key);
        reset.source_label = recovery->source_label;
        reset.program_run_id = run_;
        reset.expected_cycle_generation = generation_;
        reset.expected_claim_generation = claim_generation;
        // The nested Reset's own members (its digest names it).
        const Object payload{{"request_key", Str(reset.request_key)},
                             {"source_label", Str(reset.source_label)},
                             {"program_run_id", run_.has_value() ? Count(*run_) : CanonicalValue()},
                             {"expected_cycle_generation", Count(generation_)},
                             {"expected_claim_generation",
                              claim_generation.has_value() ? Count(*claim_generation) : CanonicalValue()}};
        held.nested_reset_key = reset.request_key;
        held.reset_request = reset;
        held.reset_run = run_;
        StartReset(held, reset, payload);
        return;
      }
  }
  if (tag == link::P1Command::prepare_applied_scene) {
    StartScenePreparation(held, std::get<ScenePreparationRequest>(command.request));
    return;
  }
  if (const auto action = StoredValueCommand::ActionOf(link::EnumNameP1Command(tag))) {
    // `reconcile_persistent_values` has no members.
    auto *edit = std::get_if<PersistentEditRequest>(&command.request);
    StartStoredValueCommand(held, *action, edit != nullptr ? std::move(*edit) : PersistentEditRequest{});
    return;
  }
  const auto kind = RunKindOf(tag);
  auto request = RunRequestOf(std::move(command.request));
  if (!kind.has_value() || !request.has_value() || owner_ == nullptr) {
    link::ErrorDetailsProgramSelectionIn details;
    details.command = held.kind;
    End(held, TypedError::Encode(codes::kProgramSelectionInvalid, ErrorReason::command_unknown, details));
    return;
  }
  // Applied by the run at once (OD-470 (aw) B6); the reply is its first
  // step or its refusal.
  // The command's own key rides with it: the run sends today's selection
  // and attention requests under it (program_run_owner.py `request_key`).
  std::visit(
      [&held](auto &members) {
        if (!held.request_key.empty() && members.request_key.empty())
          members.request_key = held.request_key;
      },
      *request);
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
  // (write_runtime_blackboard, manual_result, resume_halt and
  // prepare_manual_handover: the commands with `expected_run_revision`.)
  // F5 (coordinator ruling 2026-12-07): this is the run's one fence; the run
  // owner applies the command in this turn (RunOwner::Post), so the revision
  // cannot move in between. A manual handover must name its revision (an
  // absent one is refused, expected shown as 0: the run revision starts at 1).
  const std::optional<std::uint64_t> expected = std::visit(
      [](const auto &members) -> std::optional<std::uint64_t> {
        if constexpr (requires { members.expected_run_revision; })
          return members.expected_run_revision;
        else
          return std::nullopt;
      },
      *request);
  const bool revision_required = *kind == RunCommandKind::kPrepareManualHandover;
  if ((expected.has_value() && *expected != owner_->revision()) || (revision_required && !expected.has_value())) {
    link::ErrorDetailsProgramRunIn stale;
    stale.expected_run_revision = static_cast<std::int64_t>(expected.value_or(0U));
    stale.current_run_revision = static_cast<std::int64_t>(owner_->revision());
    End(held, TypedError::Encode(codes::kProgramRuntimeControlStale,
                                 ErrorReason::run_changed_before_admission, stale));
    return;
  }
  switch (*kind) {
    case RunCommandKind::kWriteRuntimeBlackboard:
      Accept(held, "applying");
      break;
    case RunCommandKind::kManualResult:
    case RunCommandKind::kResumeMotion:
    case RunCommandKind::kStartMotion:
    case RunCommandKind::kPrepareManualHandover:
      Accept(held, "admitting");
      break;
    case RunCommandKind::kResumeHalt:
    case RunCommandKind::kApplyRecoveryAction:
    case RunCommandKind::kResetRuntimeBlackboard:  // a stored-value Reset only
      break;
  }
  owner_->Post(RunCommand{held.id, *kind, std::move(*request)});
  Changed();
}

bool CycleOwner::Allowed(const link::P1Command kind) const {
  // runtime.py `_cycle_status_projection` allowed_by_state, without R2's
  // reconciliation and `recovery_required`.
  if (kind == link::P1Command::start_run)
    return state_ == CycleState::kIdleAfterReset &&
           !(failure_.has_value() && failure_->code() == codes::kProgramScenePreparationFailed);
  if (kind == link::P1Command::reset_cycle)
    return state_ == CycleState::kIdleAfterReset || state_ == CycleState::kRunning ||
           state_ == CycleState::kTerminalAwaitingReset;
  if (kind == link::P1Command::prepare_applied_scene)
    return true;  // its own refusal (`authoring_not_ready`) below
  if (kind == link::P1Command::set_persistent_value || kind == link::P1Command::reset_persistent_value ||
      kind == link::P1Command::clear_persistent_values || kind == link::P1Command::reconcile_persistent_values)
    return true;  // runtime.py `_persistent_edit`: not gated by the cycle state
  return state_ == CycleState::kRunning;
}

// ---------------------------------------------------------------------------
// Run start (R13; JR-40, MR-86).
// ---------------------------------------------------------------------------

void CycleOwner::StartRun(Row &row, const StartRunRequest &request) {
  // runtime.py `start_run` (R13, RP-08). The run number is the cycle
  // generation, announced once the claim is held (K-6, MR-86).
  run_ = generation_;
  start_scope_.Clear();
  stop_requested_ = false;
  failure_.reset();
  failed_phase_ = Phase::kNone;
  prior_scene_failure_.reset();
  claim_.Clear();
  ReviseClaimAndFailure();
  terminal_reference_.reset();
  described_.reset();
  start_catalog_.reset();
  catalog_targets_publication_.reset();
  applied_.Clear();
  targets_.Clear();
  start_request_ = request;
  phase_ = Phase::kOpening;
  // Accepted (OD-214): what follows asks other processes.
  Accept(row, "admitting");
  start_step_ = StartStep::kApplied;
  SendManagerRead(link::L2Request::manager_applied_selection, &kSelectionCommand);
}

TypedError CycleOwner::StartedThenFailed(const TypedError &cause) const {
  // runtime.py `start_run`: a held Program-cycle claim is an accepted start,
  // so its later failure is `program_run_started_then_failed`, naming the
  // start's refusal whole as its cause (its own external text and cut mark
  // travel with it) and that a Reset is needed.
  link::ErrorDetailsProgramRunIn details;
  if (const auto generation = ClaimGeneration())
    details.claim_generation = static_cast<std::int64_t>(*generation);
  details.needs_reset = true;
  if (run_.has_value())
    details.program_run_id = *run_;
  return TypedError::Encode(codes::kProgramRunStartedThenFailed, details,
                            {.cause = cause.empty() ? nullptr : &cause.error()});
}

std::optional<TypedError> CycleOwner::NodeAvailabilityStale() const {
  // OD-470 (ay): the identity part of the Manager's node-availability join
  // (manyforge_headless node_availability_join.cpp, from service.py
  // `node_environment`), with its codes; the engine is its producer. The
  // availability's source is this start's selection and its digest and
  // binding are those of this start's reads, so what can differ is the
  // selection against the active environment, and the installed palette.
  const link::AppliedSelection *selection = applied_.selection();
  const link::NodeEnvironmentProjection *environment = applied_.node_environment();
  using Field = link::ErrorDetailsProgramNodeMismatchedFieldsItem;
  std::vector<Field> stale;
  if (selection->graph_revision()->string_view() != environment->graph_revision()->string_view())
    stale.push_back(Field::graph_revision);
  if (selection->node_environment_digest()->string_view() != environment->environment_digest()->string_view())
    stale.push_back(Field::node_environment_digest);
  if (selection->retained_bundle_id()->string_view() != environment->retained_bundle_id()->string_view())
    stale.push_back(Field::retained_bundle_id);
  if (!stale.empty()) {
    // OD-498 (a) B-4: the fields and the two digests typed, as 0.4.1's
    // (error_details.yaml program_node_availability_stale).
    const link::ErrorDetailsProgramNodeNodeEnvironmentDigestIn digests{
        environment->environment_digest()->string_view(), selection->node_environment_digest()->string_view(),
        std::nullopt};
    link::ErrorDetailsProgramNodeIn details;
    details.mismatched_fields = link::Seq<Field>{stale.data(), stale.size()};
    details.node_environment_digest = &digests;
    // OD-470 (bg) 112: the engine is the producer.
    return TypedError::Encode(codes::kProgramNodeAvailabilityStale, details, {.producer = kEngineProducer});
  }
  // The installed palette catalog's environment (the Manager's verified
  // catalog and manifest) must be the active one.
  const auto *installed = environment->installed_environment_digest();
  if (installed == nullptr || installed->string_view() != environment->environment_digest()->string_view())
    return TypedError::Make(codes::kProgramNodeAvailabilityStale, std::nullopt, {.producer = kEngineProducer});
  return std::nullopt;
}

std::string CycleOwner::StartSettlementDigest(const link::CellAdmissionClaim *claim) const {
  // The digest of a failed start's `proven_no_effect` settlement (runtime.py
  // `_terminalize_failed_start`): over today's canonical JSON, the claim
  // written by the schema's writer (an identity edge).
  return content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(Object{
      {"schema_version", Str("manyforge.program_cycle_start_settlement.v2")},
      {"kind", Str("proven_no_effect")},
      {"claim", claim != nullptr ? ClaimJson(*claim) : CanonicalValue()},
      {"program_run_id", run_.has_value() ? Count(*run_) : CanonicalValue()},
      {"prepared_scene", CanonicalValue(Object{})}})));
}

void CycleOwner::FailAfterClaim(TypedError refusal) {
  // runtime.py `_terminalize_failed_start` (0.4.0, OD-470 (bd) C-264): the
  // claim is held, so the start is terminal; nothing of the run took effect,
  // which its settlement records: the digest of the proof is the cycle's
  // terminal reference, the Reset's settlement evidence.
  failure_ = refusal;
  failed_phase_ = Phase::kNone;
  terminal_reference_ = StartSettlementDigest(HeldClaim());
  ReviseClaimAndFailure();
  SetState(CycleState::kTerminalAwaitingReset);
  if (Row *row = Current())
    End(*row, std::move(refusal));
}

void CycleOwner::StartRefused(TypedError refusal) {
  // Before the claim nothing was acquired: the cycle stays Idle. After it,
  // the failed start is terminal and a Reset releases the claim.
  phase_ = Phase::kNone;
  if (claim_.present()) {
    FailAfterClaim(StartedThenFailed(refusal));
    return;
  }
  owner_.reset();
  run_.reset();
  // cycle_journal.py `cancel_rejected_acquire`: the command clears, the key stays.
  if (lifecycle_kind_ == "program_run")
    lifecycle_kind_.reset();
  SetState(CycleState::kIdleAfterReset);
  if (Row *row = Current())
    End(*row, std::move(refusal));
}

void CycleOwner::StartAnswer(const LinkFrame &frame) {
  Row *row = Current();
  const link::L2ResultFrame *l2 = frame.l2_result();
  const link::L1ResultFrame *l1 = frame.l1_result();
  const auto invalid = [this] {
    StartRefused(TypedError::Make(codes::kExecutionCommandResponseInvalid, ErrorReason::readiness_answer_invalid));
  };
  switch (start_step_) {
    case StartStep::kApplied: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_applied_selection() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      const link::AppliedSelection *value = read->value();
      if (value->source()->record_digest()->string_view() != start_request_.expected_applied_record_digest ||
          value->scenario_id()->string_view() != start_request_.scenario_id ||
          value->source_document_digest()->string_view() != start_request_.source_document_digest) {
        StartRefused(TypedError::Make(codes::kProgramRunAppliedSelectionStale, ErrorReason::changed_before_admission));
        return;
      }
      if (value->program_revision()->string_view() != start_request_.draft_program_revision) {
        StartRefused(TypedError::Make(codes::kProgramRunDraftAppliedMismatch));
        return;
      }
      // The selection names identities; each artifact is read by the
      // identity it named (S1.10b).
      applied_.Keep(AppliedProgram::Part::kSelection, frame.message(), value);
      start_step_ = StartStep::kAppliedProgram;
      const link::ManagerAppliedProgramCommandIn command{value->program_revision()->string_view()};
      SendManagerRead(link::L2Request::manager_applied_program, &command);
      return;
    }
    case StartStep::kAppliedProgram: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_applied_program() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      applied_.Keep(AppliedProgram::Part::kProgram, frame.message(), read->value());
      start_step_ = StartStep::kAppliedBinding;
      const link::ManagerAppliedBindingCommandIn command{applied_.selection()->program_binding_id()->string_view()};
      SendManagerRead(link::L2Request::manager_applied_binding, &command);
      return;
    }
    case StartStep::kAppliedBinding: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_applied_binding() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      applied_.Keep(AppliedProgram::Part::kBinding, frame.message(), read->value());
      // OD-470 (x): the frame facts the Manager computes for this Applied
      // capture (runtime.py `program_frame_facts`), read by the selection's
      // identities (as AppliedReads); the Manager refuses identities that
      // are not its own.
      const link::AppliedSelection *selection = applied_.selection();
      const link::FrameFactsIdentitiesIn identities{
          selection->graph_revision()->string_view(), selection->program_binding_id()->string_view(),
          selection->program_revision()->string_view(), selection->source()->record_digest()->string_view(),
          selection->retained_bundle_id()->string_view()};
      start_step_ = StartStep::kFrameFacts;
      SendManagerRead(link::L2Request::manager_program_frame_facts, &identities);
      return;
    }
    case StartStep::kFrameFacts: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_program_frame_facts() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      applied_.Keep(AppliedProgram::Part::kFrameFacts, frame.message(), read->value());
      // The Manager graph the simulator check reads (runtime.py
      // `_simulation_context_requirement`: `manager_graph()`).
      start_step_ = StartStep::kManagerGraph;
      SendManagerRead(link::L2Request::manager_manager_graph, &kManagerGraphCommand);
      return;
    }
    case StartStep::kManagerGraph: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_manager_graph() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      applied_.Keep(AppliedProgram::Part::kManagerGraph, frame.message(), read->value());
      start_step_ = StartStep::kEnvironment;
      SendManagerRead(link::L2Request::manager_node_environment, &kEnvironmentCommand);
      return;
    }
    case StartStep::kEnvironment: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_node_environment() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      applied_.Keep(AppliedProgram::Part::kNodeEnvironment, frame.message(), read->value());
      // OD-470 (ay): the node-availability join the Manager made before it
      // relayed the start, first after the selection's checks, today's codes.
      if (auto stale = NodeAvailabilityStale()) {
        StartRefused(std::move(*stale));
        return;
      }
      DescribeAtCatalog(LatestCell());
      return;
    }
    case StartStep::kCatalogTargets: {
      // OD-650 round 5: the host's identity resolves a catalog naming
      // another Applied identity. A host serving another bundle or graph:
      // the selection is no longer the host's (stale, as an Apply since the
      // selection read).
      const auto *reply = l1 != nullptr ? l1->value_as_run_targets() : nullptr;
      if (reply == nullptr) {
        invalid();
        return;
      }
      const link::ExecutionIdentity *identity = reply->identity();
      const link::AppliedSelection *selection = applied_.selection();
      if (identity->retained_bundle_id()->string_view() != selection->retained_bundle_id()->string_view() ||
          identity->graph_revision()->string_view() != selection->graph_revision()->string_view()) {
        StartRefused(TypedError::Make(codes::kProgramRunAppliedSelectionStale, ErrorReason::changed_during_admission));
        return;
      }
      catalog_targets_publication_ = identity->active_publication_generation();
      DescribeAtCatalog(LatestCell());
      return;
    }
    case StartStep::kCatalog:
      return;  // no request outstanding (DescribeAtCatalog)
    case StartStep::kReadiness: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_run_readiness() : nullptr;
      if (read == nullptr) {
        invalid();
        return;
      }
      const link::RunReadiness *readiness = read->value();
      if (!readiness->can_execute()) {
        // The first blocked reason, with its details (runtime.py reads
        // `reasons[0]`); a refusal without one is a malformed reply.
        const auto *reasons = readiness->blocked_reasons();
        if (reasons->size() == 0U) {
          invalid();
          return;
        }
        const link::ReadinessReason *first = reasons->Get(0U);
        // A rule hold names every blocking component, typed (the rule_hold
        // arm); another reason's code keeps the arm the shape table gives it.
        if (first->code()->string_view() == "rule_holds") {
          std::vector<std::string_view> components;
          if (const auto *ids = first->component_ids()) {
            components.reserve(ids->size());
            for (const auto *id : *ids)
              components.push_back(id->string_view());
          }
          link::ErrorDetailsRuleHoldIn details;
          if (first->rule_id() != nullptr)
            details.rule_id = first->rule_id()->string_view();
          if (first->scope().has_value())
            details.scope = first->scope().value();
          if (first->component_ids() != nullptr)
            details.component_ids = link::Seq<std::string_view>{components.data(), components.size()};
          StartRefused(TypedError::Encode(first->code()->string_view(), details));
          return;
        }
        StartRefused(TypedError::Make(first->code()->string_view()));
        return;
      }
      // The end-effector TCP check (`_require_end_effector_tcps`).
      start_step_ = StartStep::kTargets;
      SendHostRequest(link::L1Request::run_targets, &kTargetsCommand);
      return;
    }
    case StartStep::kTargets: {
      const auto *reply = l1 != nullptr ? l1->value_as_run_targets() : nullptr;
      if (reply == nullptr) {
        invalid();
        return;
      }
      for (const auto *component : *reply->targets()->components()) {
        if (component->targets() == nullptr)
          continue;
        for (const auto *target : *component->targets()) {
          if (target->presentation() != link::TargetPresentation::motion)
            continue;
          // The host writes `tcp_frame` null when the robot has no
          // End-effector TCP (shared.fbs MotionTargetCommand).
          if (target->command_as_motion() == nullptr || target->command_as_motion()->tcp_frame() == nullptr) {
            const std::string robot = component->controllable_component_id()->str();
            link::ErrorDetailsProgramRunIn details;
            details.controllable_component_id = component->controllable_component_id()->string_view();
            StartRefused(TypedError::Encode(codes::kProgramEndEffectorTcpUnavailable, details));
            return;
          }
        }
      }
      targets_.Keep(frame.message(), reply);  // RunStarter::Admitted (S2.7)
      // Stored values reconciled before any claim (a refusal refuses Run).
      if (auto refused = starter_.ReconcileStoredValues(applied_)) {
        StartRefused(std::move(*refused));
        return;
      }
      ClaimAtTargetsPublication(LatestCell());
      return;
    }
    case StartStep::kTargetsCell:
      return;  // no request outstanding (ClaimAtTargetsPublication)
    case StartStep::kClaim: {
      const auto *reply = l1 != nullptr ? l1->value_as_run_cell_admission_acquire() : nullptr;
      if (reply == nullptr) {
        invalid();
        return;
      }
      // "Only a claim of this exact intent is this acquisition's"
      // (cell_admission.py `acquire`), as the Reset's claim.
      claim_.Keep(frame.message(), reply->claim());
      if (!start_claim_intent_.has_value() || !start_claim_intent_->Matches(*reply->claim()->intent())) {
        // OD-470 (bd) C-081: the claim the host holds is kept, so the
        // cycle ends terminal and the Reset releases it (close_run, then
        // cell_admission_release); the code stays.
        FailAfterClaim(TypedError::Make(codes::kProgramCycleReconciliationRequired,
                                        ErrorReason::claim_receipt_mismatch));
        return;
      }
      ReviseClaimAndFailure();
      Revise();
      if (row != nullptr)
        OnStep(row->id, "starting_run");
      // Re-read Applied once the claim excludes any Apply (runtime.py).
      start_step_ = StartStep::kReapplied;
      SendManagerRead(link::L2Request::manager_applied_selection, &kSelectionCommand);
      return;
    }
    case StartStep::kReapplied: {
      const auto *read = l2 != nullptr ? l2->value_as_manager_applied_selection() : nullptr;
      if (read == nullptr || SelectionJson(*read->value()) != SelectionJson(*applied_.selection())) {
        StartRefused(TypedError::Make(codes::kProgramRunAppliedSelectionStale,
                                      ErrorReason::changed_during_admission));
        return;
      }
      if (auto refused = starter_.ReconcileStoredValues(applied_)) {  // the backstop after the claim
        StartRefused(std::move(*refused));
        return;
      }
      // The capture (`register_program_run_capture` = `open_run`).
      const link::AppliedSelection *selection = applied_.selection();
      link::OpenRunMembersIn members;
      members.schema_version = link::ProgramRunExecutionCaptureSchema::v2;
      members.claim_generation = ClaimGeneration().value_or(0U);
      members.program_run_id = *run_;
      members.program_revision = selection->program_revision()->string_view();
      members.program_binding_id = selection->program_binding_id()->string_view();
      members.retained_bundle_id = selection->retained_bundle_id()->string_view();
      members.graph_revision = selection->graph_revision()->string_view();
      members.route_capacity = described_->route_capacity;
      start_step_ = StartStep::kCapture;
      SendHostRequest(link::L1Request::run_open_run, &members);
      return;
    }
    case StartStep::kCapture: {
      // OD-429: the run exists on L1 from this answer, which carries its
      // starting scope (F3's value); later changes come as F3.
      const auto *opened = l1 != nullptr ? l1->value_as_run_open_run() : nullptr;
      if (opened != nullptr && opened->run_scope() != nullptr) {
        start_scope_.Keep(frame.message(), opened->run_scope());
        // JR-40: a Stop accepted during `starting` is in this scope.
        if (const auto *hold = opened->run_scope()->program_run_hold();
            hold != nullptr && hold->frozen() == link::RunFrozenLevel::program_end)
          stop_requested_ = true;
      }
      Opened();
      return;
    }
  }
}

bool CycleOwner::ClaimIntent::Matches(const link::CellAdmissionClaimIntent &receipt) const {
  // Every member of the intent as sent (today: canonical JSON equality).
  const auto *evidence = receipt.program_cycle_evidence();
  const bool same_evidence =
      program_cycle_evidence.has_value()
          ? evidence != nullptr &&
                evidence->draft_program_revision()->string_view() == program_cycle_evidence->first &&
                evidence->applied_program_revision()->string_view() == program_cycle_evidence->second
          : evidence == nullptr;
  return receipt.claim_kind() == kind && receipt.owner_role() == link::ApplicationRole::program_runner &&
         receipt.owner_transaction_id() == owner_transaction_id &&
         receipt.request_key()->string_view() == request_key &&
         receipt.expected_admission_generation() == expected_admission_generation &&
         receipt.scope()->resources()->size() == 0U && receipt.scope()->configurations()->size() == 0U &&
         receipt.intervention_evidence() == nullptr && receipt.program_node_evidence() == nullptr && same_evidence;
}

link::CellAdmissionClaimIntentIn CycleOwner::ClaimIntent::In(
    link::CellAdmissionScopeIn &scope, link::CellAdmissionProgramCycleEvidenceIn &evidence) const {
  link::CellAdmissionClaimIntentIn in;
  in.claim_kind = kind;
  in.expected_admission_generation = expected_admission_generation;
  in.owner_role = link::ApplicationRole::program_runner;
  in.owner_transaction_id = owner_transaction_id;
  in.request_key = request_key;
  scope = link::CellAdmissionScopeIn{};
  in.scope = &scope;
  if (program_cycle_evidence.has_value()) {
    evidence = link::CellAdmissionProgramCycleEvidenceIn{program_cycle_evidence->second,
                                                          program_cycle_evidence->first};
    in.program_cycle_evidence = &evidence;
  }
  return in;
}

const link::CellAdmissionClaim *CycleOwner::HeldClaim() const {
  return claim_.as<link::CellAdmissionClaim>();
}

const link::CellAdmissionClaim *CycleOwner::ResetClaim() const {
  return reset_claim_.as<link::CellAdmissionClaim>();
}

std::optional<std::uint64_t> CycleOwner::ClaimGeneration() const {
  const link::CellAdmissionClaim *claim = HeldClaim();
  return claim != nullptr ? std::optional<std::uint64_t>(claim->claim_generation()) : std::nullopt;
}

void CycleOwner::DescribeAtCatalog(const link::CellValue *cell) {
  // OD-650 round 4: the run is described with the complete rule catalog of
  // the publication it starts on: F8's, once it names the Applied selection
  // (the host derives it once per publication; F6's per-rule rows may still
  // be those of an earlier one). No fact yet: refused as the claim refuses
  // it (Claim).
  if (cell == nullptr) {
    StartRefused(TypedError::Make(codes::kAuthoringNotReady, ErrorReason::authoring_generation_unknown));
    return;
  }
  // Round 6: once the host's publication P is known (its `targets` read),
  // every fact below P is waited through, one naming the selection too (a
  // queued A -> B -> A: Describe only with a fact of P or later).
  if (catalog_targets_publication_.has_value() &&
      cell->publication_generation() < *catalog_targets_publication_) {
    start_step_ = StartStep::kCatalog;
    return;
  }
  if (!CatalogNames(*cell, *applied_.selection())) {
    // Round 5: two observed F8 generations say nothing of the selection's
    // own; the host's `targets` read does (its identity, its active
    // publication P; its refusal or the link's loss refuses the start). A
    // fact older than P is waited for: the host publishes the fact of each
    // Apply. A fact of P or newer that still names another identity means
    // the selection is no longer the host's: stale. The host's link closed
    // before this entry: no fact comes, the start ends with the link.
    if (host_link_lost_.has_value()) {
      StartRefused(*host_link_lost_);
      return;
    }
    if (!catalog_targets_publication_.has_value()) {
      start_step_ = StartStep::kCatalogTargets;
      SendHostRequest(link::L1Request::run_targets, &kTargetsCommand);
      return;
    }
    // A fact of P or newer (the floor above) still naming another identity.
    StartRefused(TypedError::Make(codes::kProgramRunAppliedSelectionStale, ErrorReason::changed_during_admission));
    return;
  }
  start_catalog_ = RuleCatalogOf(*cell);
  // runtime.py read the host's rule catalog (`_applied_global_rule_ids`).
  auto described = starter_.Describe(*run_, start_request_, applied_, *start_catalog_);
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
  const link::RunReadinessCycleIn cycle{false, WireCycleState(state_)};
  const link::ManagerRunReadinessCommandIn command{&cycle};
  SendManagerRead(link::L2Request::manager_run_readiness, &command);
}

void CycleOwner::ClaimAtTargetsPublication(const link::CellValue *cell) {
  // OD-510 (6): the run reads the host's capacities from the `cell` fact
  // (Admitted). The fact and the `targets` reply travel independently, and
  // the claim does not prove the fact current (the host never compares its
  // expected admission generation), so the start matches the fact's
  // publication to the reply's. An older fact is waited for (the host
  // publishes the fact of each Apply); a newer one names an Apply since the
  // targets read. No fact yet: Claim refuses, as before.
  const std::uint64_t publication = targets_.as<link::TargetsReply>()->identity()->active_publication_generation();
  if (cell != nullptr && cell->publication_generation() < publication) {
    start_step_ = StartStep::kTargetsCell;
    return;
  }
  if (cell != nullptr && cell->publication_generation() > publication) {
    StartRefused(TypedError::Make(codes::kProgramRunAppliedSelectionStale,
                                  ErrorReason::changed_during_admission));
    return;
  }
  // OD-650 round 4: the run was described with the catalog pinned before
  // Describe. The claim's publication (the targets reply's) must carry that
  // same catalog for the same Applied identity (round 5: bundle, graph and
  // Program binding, CatalogNames); another identity or other contents (a
  // rule added, dropped or rebound since) supersede the start: stale. An
  // equal one moves the pin (OD-510 (6): a reply that overtook its fact
  // still waits for it, never refuses). Membership only: the rules' F6
  // states are not part of the pin.
  if (cell != nullptr) {
    const auto catalog = CatalogNames(*cell, *applied_.selection()) ? RuleCatalogOf(*cell) : std::nullopt;
    if (!catalog.has_value() || catalog->rule_ids != start_catalog_->rule_ids ||
        catalog->read_keys != start_catalog_->read_keys) {
      StartRefused(TypedError::Make(codes::kProgramRunAppliedSelectionStale, ErrorReason::changed_during_admission));
      return;
    }
    start_catalog_->publication_generation = catalog->publication_generation;
  }
  Claim(cell);
}

void CycleOwner::Claim(const link::CellValue *cell) {
  // The claim is the Run's first Kernel action (1.15.2): its intent as the
  // runner's, the admission generation from F8 (claim evidence only).
  if (cell == nullptr) {
    StartRefused(TypedError::Make(codes::kAuthoringNotReady, ErrorReason::authoring_generation_unknown));
    return;
  }
  ClaimIntent intent;
  intent.kind = link::CellAdmissionClaimKind::program_cycle;
  intent.owner_transaction_id = *run_;
  intent.request_key = start_request_.request_key;
  intent.expected_admission_generation = cell->admission_generation();
  intent.program_cycle_evidence =
      std::pair(start_request_.draft_program_revision, applied_.selection()->program_revision()->str());
  // cycle_journal.py `begin_acquire`: the run's command and its key.
  lifecycle_kind_ = "program_run";
  causal_key_ = intent.request_key;
  SetState(CycleState::kStarting);
  if (Row *row = Current())
    OnStep(row->id, "claiming");
  start_step_ = StartStep::kClaim;
  start_claim_intent_ = std::move(intent);
  link::CellAdmissionScopeIn scope;
  link::CellAdmissionProgramCycleEvidenceIn evidence;
  const link::CellAdmissionClaimIntentIn request = start_claim_intent_->In(scope, evidence);
  const link::CellAdmissionAcquireCommandIn command{&request, nullptr};
  SendHostRequest(link::L1Request::run_cell_admission_acquire, &command);
}

CycleOwner::WireCycleStatus CycleOwner::KernelStatus() const {
  // `_kernel_cycle_status`: the six-field shape the Kernel validates Reset
  // proofs against (OD-139; cell_admission_command_codec `CycleStatus`).
  WireCycleStatus status;
  status.status.cycle_generation = generation_;
  status.status.state = WireCycleState(state_);
  if (run_.has_value() && claim_.present())
    status.status.program_run_id = *run_;
  status.status.cycle_claim_generation = ClaimGeneration();
  if (terminal_reference_.has_value())
    status.status.terminal_or_settlement_reference = *terminal_reference_;
  if (state_ == CycleState::kResetting && !reset_request_key_.empty()) {
    status.reset.request_key = reset_request_key_;
    status.reset.request_payload_digest = reset_payload_digest_;
    status.reset.reload_initial_scene = reload_initial_scene_;
    status.reset.reset_robot_position = reset_robot_position_;
    if (const auto *claim = ResetClaim())
      status.reset.reset_claim_generation = claim->claim_generation();
    // `status.status.accepted_reset` is set by the user of the copy
    // (WireCycleStatus::In): the struct holds its own reset row.
    status.has_reset = true;
  }
  return status;
}

Object CycleOwner::KernelCycleStatus() const {
  // P3's KernelCycleStatus (presentation, the Manager's projection): the
  // same six members as JSON.
  const WireCycleStatus kernel = KernelStatus();
  const auto count = [](const std::optional<std::uint64_t> &value) {
    return value.has_value() ? Count(*value) : CanonicalValue();
  };
  return {{"cycle_generation", Count(kernel.status.cycle_generation)},
          {"state", Str(CycleStateName(state_))},
          {"program_run_id", count(kernel.status.program_run_id)},
          {"cycle_claim_generation", count(kernel.status.cycle_claim_generation)},
          {"terminal_or_settlement_reference",
           terminal_reference_.has_value() ? Str(*terminal_reference_) : CanonicalValue()},
          {"accepted_reset",
           kernel.has_reset
               ? CanonicalValue(Object{{"request_key", Str(reset_request_key_)},
                                       {"request_payload_digest", Str(reset_payload_digest_)},
                                       {"reload_initial_scene", CanonicalValue(reload_initial_scene_)},
                                       {"reset_robot_position", CanonicalValue(reset_robot_position_)},
                                       {"reset_claim_generation", count(kernel.reset.reset_claim_generation)}})
               : CanonicalValue()}};
}

void CycleOwner::OnUnroutedRunFact(const RunId run, const LinkFrame &frame) {
  // JR-40: a Stop during `starting` is kept in memory; the record follows.
  // F3 is "ordered" (S2-HANDBACK-W2 item 7): a `program_end` freeze seen
  // since the last delivery is among the edges even when the latest value
  // has moved on.
  const auto *fact = frame.l1_fact();
  const auto *scope = fact != nullptr ? fact->fact_as_run_scope() : nullptr;
  if (state_ != CycleState::kStarting || run_ != run || scope == nullptr)
    return;
  if (const auto *hold = scope->value()->program_run_hold();
      hold != nullptr && hold->frozen() == link::RunFrozenLevel::program_end)
    stop_requested_ = true;
  ForEachEdge(*fact, kRunScopeFrozenMember, [this](const link::FactEdge &edge) {
    if (edge.value() == static_cast<std::uint32_t>(link::RunFrozenLevel::program_end))
      stop_requested_ = true;
  });
}

void CycleOwner::Opened() {
  phase_ = Phase::kNone;
  RunOwnerSetup setup_owner = std::move(described_->owner);
  setup_owner.program_run_id = *run_;
  setup_owner.history = history_;
  setup_owner.fault_latch = fault_latch_;
  // The engine's log: the run's own lines (a publication fault with its
  // whole cause, a failed grasp-lost write).
  setup_owner.log = &loop_.log();
  setup_owner.model_context = model_context_.has_value() ? &*model_context_ : nullptr;
  // The offers' fences (runtime.py `_run_recovery_fences`, from the Applied
  // selection, the deployment identity and the claim's admission
  // generation) and clocks.
  setup_owner.cycle_generation = generation_;
  const link::CellAdmissionClaim *claim = HeldClaim();
  setup_owner.claim_generation = claim != nullptr ? claim->claim_generation() : 0U;
  // ExecutableProgramRun's construction (program_run_owner.py 1498, at the
  // host start after the capture): an effectful target the rule cannot
  // resolve fails the start; the claim is held, so the cycle is terminal.
  auto effects = EffectTargets(applied_);
  if (auto *refused = std::get_if<TypedError>(&effects)) {
    FailAfterClaim(StartedThenFailed(*refused));
    return;
  }
  setup_owner.effect_targets = std::move(std::get<EffectTargetMap>(effects));
  // The binding's `target_bindings`, read in place (request to A:
  // RunOwnerSetup::target_bindings typed; the binding outlives the run:
  // applied_ is cleared only at the next start).
  setup_owner.target_bindings = applied_.binding()->target_bindings();
  setup_owner.clock = &clock_;
  if (history_ != nullptr)
    setup_owner.utc = [history = history_] { return history->UtcNow(); };
  {
    // runtime.py `_run_recovery_fences` (2439-2467, after the claim): the
    // Applied selection's generation and the execution host's publication
    // generation, from the start's targets read (the runner's
    // `kernel.identity()`), which must serve the Applied bundle and graph;
    // otherwise the start fails after the claim.
    const link::AppliedSelection *selection = applied_.selection();
    const link::ExecutionIdentity *identity = targets_.as<link::TargetsReply>()->identity();
    const std::uint64_t program_generation = selection->source()->source_generation();
    const std::uint64_t deployment_generation = identity->active_publication_generation();
    if (selection->retained_bundle_id()->string_view() != identity->retained_bundle_id()->string_view() ||
        selection->graph_revision()->string_view() != identity->graph_revision()->string_view() ||
        program_generation == 0U || deployment_generation == 0U) {
      // After the claim: a start that failed (StartRefused, the claim held).
      StartRefused(TypedError::Make(codes::kProgramRunRecoveryFenceUnavailable));
      return;
    }
    // Request to A: RunOwnerSetup::recovery_fences typed (RecoveryFences).
    setup_owner.recovery_fences = RunOwnerSetup::RecoveryFences{
        program_generation, deployment_generation,
        claim != nullptr ? claim->intent()->expected_admission_generation() : 0U, 0U};
  }
  owner_ = std::make_unique<RunOwner>(std::move(setup_owner), requests_, keys_, *this, *this);
  // The cell-level source ends where the run's begins (runtime.py
  // `_start_bbkey_publication`: previous sources end here).
  if (cell_source_ != nullptr)
    cell_source_->Retire();
  starter_.Admitted(*run_, *targets_.as<link::TargetsReply>(), *claim, *LatestCell()->capacities());
  auto built = starter_.Build(*run_, *owner_, keys_);
  Row *row = Current();
  if (auto *refused = std::get_if<TypedError>(&built)) {
    FailAfterClaim(StartedThenFailed(*refused));
    return;
  }
  RunSetup setup = std::move(std::get<RunSetup>(built));
  setup.program_run_id = *run_;
  setup.observer = owner_.get();
  setup.holds = owner_.get();
  auto opened = loop_.OpenRun(std::move(setup));
  if (auto *refused = std::get_if<TypedError>(&opened)) {
    FailAfterClaim(StartedThenFailed(*refused));
    return;
  }
  owner_->Attach(*std::get<Run *>(opened));
  // The run's scope as the host pushed it during the start (what is held
  // until its groups are started), before its first tick.
  if (start_scope_.present())
    owner_->StartFromScope(start_scope_);
  owner_->StartFromActiveTcp([this](const FactKey &key) { return loop_.LatestFact(key); });
  owner_->StartFromIoAnomaly([this](const FactKey &key) { return loop_.LatestFact(key); });
  start_scope_.Clear();
  // The new run's `interrupt_state.*` keys start from the rules' latest F6
  // (interrupt_state_mirror.py seeds each run's store from the mirror). A
  // seed has no edges to replay: the kept fact is the rule's latest; later
  // ones, with their edges, arrive as the run's facts. The kept fact is not
  // proven this publication's (F6 carries none, OD-650 round 5): a rebound
  // rule may show its predecessor's state until the host's next row.
  for (const auto &rule : start_catalog_->rule_ids)
    owner_->OnRuleState(rule, loop_.LatestFact(RuleStateFactKey(rule)));
  SetState(CycleState::kRunning);
  if (history_ != nullptr) {
    // runtime.py `_record_run_started`: the run, the Applied Program it runs
    // and who started it (OD-381 P2).
    history_->RunStarted(*run_, RunStartedFacts{start_request_.scenario_id,
                                                std::string(applied_.selection()->program_revision()->string_view()),
                                                start_request_.expected_applied_record_digest,
                                                std::string(applied_.selection()->program_binding_id()->string_view()),
                                                start_request_.request_key, start_request_.source_label});
  }
  if (row != nullptr)
    End(*row, std::nullopt);
  if (stop_requested_)
    owner_->EndRun(std::nullopt);  // JR-40: the Stop that came during starting
}

// ---------------------------------------------------------------------------
// Reset (R1, RP-14; the typed Reset cause, plan §4).
// ---------------------------------------------------------------------------

void CycleOwner::StartReset(Row &row, const ResetCycleRequest &request, const Object &payload) {
  // runtime.py 7042-7054, 7182-7192, 7242-7252, 7417-7449: Reset must
  // identify the current Program cycle by cycle_generation (required: absent
  // or null is stale), program_run_id, expected_claim_generation, and
  // terminal_reference / settlement_evidence_digest.
  if (request.expected_cycle_generation != generation_) {
    End(row, TypedError::Make(codes::kProgramCycleResetStale, ErrorReason::cycle_not_current));
    return;
  }
  if (!claim_.present() && !run_.has_value()) {
    // Idle cycle (runtime.py 7046-7049): none of the run/claim/terminal
    // fences may be populated.
    if (request.program_run_id.has_value() || request.expected_claim_generation.has_value() ||
        request.terminal_reference.has_value() || request.settlement_evidence_digest.has_value()) {
      End(row, TypedError::Make(codes::kProgramCycleResetStale, ErrorReason::idle_cycle_not_current));
      return;
    }
  } else {
    // Non-idle cycle (runtime.py 7418-7449).
    const bool run_ok = request.program_run_id == run_;
    const bool claim_ok = request.expected_claim_generation == ClaimGeneration();
    const bool terminal_absent =
        !request.terminal_reference.has_value() && !request.settlement_evidence_digest.has_value();
    bool terminal_ok = true;
    if (state_ == CycleState::kTerminalAwaitingReset) {
      if (terminal_reference_.has_value()) {
        terminal_ok = request.terminal_reference == terminal_reference_ &&
                      request.settlement_evidence_digest == terminal_reference_;
      } else {
        terminal_ok = terminal_absent;
      }
    } else if (state_ == CycleState::kRunning) {
      terminal_ok = terminal_absent;
    }
    if (!run_ok || !claim_ok || !terminal_ok) {
      End(row, TypedError::Make(codes::kProgramCycleResetStale, ErrorReason::cycle_not_current));
      return;
    }
  }
  // The Reset request's own members (`ProgramCycleResetRequest`,
  // headless_api models.py 833-848), forwarded as sent.
  reload_initial_scene_ = request.reload_initial_scene;
  reset_robot_position_ = request.reset_robot_position;
  reset_stored_values_ = request.reset_stored_values;
  expected_deployment_identity_.reset();
  if (reset_robot_position_) {
    // runtime.py `_require_reset_robot_position_available` (6768-6784):
    // refused before any effect when the capability is unavailable, now
    // from the pushed F19 (OD-415 NM-6); its identity is the one the
    // position reset names.
    const KeptFact *kept = loop_.LatestFact(ResetPositionCapabilityFactKey());
    const auto *capability = kept != nullptr ? kept->as<link::ResetPositionCapabilityValue>() : nullptr;
    if (capability == nullptr || !capability->available()) {
      if (capability == nullptr) {
        End(row, TypedError::Make(codes::kProgramCycleResetPositionUnavailable,
                                  ErrorReason::capability_not_pushed));
        return;
      }
      link::ErrorDetailsProgramRunIn details;
      if (capability->reason() != nullptr)
        details.capability_reason = capability->reason()->string_view();
      End(row, TypedError::Encode(codes::kProgramCycleResetPositionUnavailable,
                                  ErrorReason::capability_unavailable, details));
      return;
    }
    if (const auto *identity = capability->expected_deployment_identity())
      expected_deployment_identity_ = DeploymentIdentity{identity->active_publication_generation(),
                                                         identity->application_start_id()->str(),
                                                         identity->graph_revision()->str(),
                                                         identity->retained_bundle_id()->str()};
  }
  // OD-470 (bj) 131 (Q8): a claim held by a failed idle Reset (the host keeps
  // it; a second acquire is refused while it is held, kernel_cell_admission_
  // owner.cpp AdmissionLocked) is released first, under that Reset's key,
  // settled `proven_no_effect`; this Reset's own acquire follows on the same
  // element, so the host takes them in that order (E5).
  if (reset_claim_.present() && !run_.has_value())
    held_release_ = ReleaseResetClaim(true);
  // The accepted occurrence (`_accepted_reset_context`, 6718-6736): the
  // Reset's key and the digest of its request payload (`_digest`, 1593).
  reset_request_key_ = row.nested_reset_key.empty() ? row.request_key : row.nested_reset_key;
  reset_payload_digest_ = content_identity::sha256_digest(
      content_identity::canonical_json(CanonicalValue(payload)));
  reset_claim_.Clear();
  reset_claim_intent_.reset();
  reset_claim_pending_ = false;
  applied_check_pending_ = false;
  applied_checked_ = false;
  manual_release_.reset();
  manual_released_ = false;
  reset_applied_.Clear();
  if (!run_.has_value() && !claim_.present()) {
    // OD-563 (runtime.py `_reset_idle_cycle` 7037-7150): an idle Reset keeps
    // the cycle as it is through its checks (the row `admitting`); one with
    // a selected effect enters `resetting` in that effect's phase
    // (`begin_idle_resetting`, ResetNext); the stored values alone never
    // leave Idle (`publish_idle_reset`).
    phase_ = Phase::kAdmitting;
    Accept(row, "admitting");
    ResetNext();
    return;
  }
  // cycle_journal.py `begin_resetting` / `resume_resetting`: a run's Reset
  // records the Reset and its key.
  lifecycle_kind_ = "program_reset";
  causal_key_ = reset_request_key_;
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
      (!RunStateTerminal(owner_->state()) || (claim_.present() && !reset_containment_settled_))) {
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
    const std::string stop_key = WithKeyPart(reset_request_key_, 1U).value_or(reset_request_key_);
    const link::RequestContextIn context{stop_key, "manyforge_behavior"};
    const link::ProgramRunEndIntentIn intent{&context, *run_};
    const link::StopProgramRunCommandIn stop{AttributionOf(link::L1Request::run_stop_program_run), &intent};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::run_stop_program_run, &stop}};
    request.run_work = true;  // the run's own routes (OD-495 (8) rule 2: RunStopRoutes counts it)
    auto sent = requests_.Send(run_.value_or(0U), request, *this);
    if (auto *ref = std::get_if<RequestRef>(&sent)) {
      reset_stop_ = *ref;
    } else if (std::get<TypedError>(sent).code() == LinkConnectionLostCode(LinkId::kExecutionHost)) {
      // OD-494 (4): a Stop refused by link loss continues to the existing
      // settling wait; the lost link ends the run (OD-405), and its end
      // moves the Reset on (kSettling, OnRunEnded).
      ResetNext();
    } else {
      ResetFailed(std::move(std::get<TypedError>(sent)));
    }
    // A refused send may have ended the row: it is then the newest ended.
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
    case Phase::kAdmitting:
      // OD-563: an idle Reset's checks, the cycle as it was.
      if (reload_initial_scene_ && !applied_checked_) {
        // An idle Reload first reads the Applied selection: no Applied
        // Scenario refuses it before the cycle, the claim or the stored
        // values change (runtime.py `_reset_idle_cycle` 7088-7101; S2.8).
        applied_checked_ = true;
        applied_check_pending_ = true;
        SendManagerRead(link::L2Request::manager_applied_selection, &kSelectionCommand);
        return;
      }
      // Before the claim: the Kernel admits it only with no manual operation.
      if (!ManualOperationsReleased())
        return;
      if (reload_initial_scene_ || reset_robot_position_) {
        // cycle_journal.py `begin_idle_resetting`: the Reset and its key,
        // `resetting` in its first selected effect's phase; then the Program
        // Reset claim, proven from that status (runtime.py 7102-7110,
        // `_acquire_reset_effect_claim`).
        lifecycle_kind_ = "program_reset";
        causal_key_ = reset_request_key_;
        phase_ = reload_initial_scene_ ? Phase::kRestoringScene : Phase::kRestoringPosition;
        SetState(CycleState::kResetting);
        if (row != nullptr)
          OnStep(row->id, PhaseName(phase_));
        AcquireResetClaim();
        return;
      }
      ResetEffects();  // the stored values alone: the cycle stays Idle
      return;
    case Phase::kStopping:
      phase_ = Phase::kSettling;
      if (row != nullptr)
        OnStep(row->id, "settling");
      if (owner_ != nullptr && owner_->attached() && !RunStateTerminal(owner_->state()))
        return;  // OnRunEnded continues
      [[fallthrough]];
    case Phase::kSettling:
      // runtime.py 7708-7713: the run's controls record the Reset once
      // (`mark_reset`), attributed to the Reset's key and source.
      if (owner_ != nullptr && !reset_request_key_.empty()) {
        owner_->MarkReset(reset_request_key_, row != nullptr && row->reset_request.has_value()
                                                  ? Str(row->reset_request->source_label)
                                                  : CanonicalValue());
      }
      if (run_.has_value() && !host_run_closed_) {
        // runtime.py 7700-7707 (`self._host.reset_run`): the ended run's
        // terminal Kernel operations retire before any Reset effect (a
        // Stopped motion stays resident until then, and the Kernel refuses
        // the position reset while one is: `program_reset_effects_not_settled`).
        // close_run releases everything scoped to the run (contract §3.2);
        // what follows on the host is cycle-scoped (OD-429). Its answer moves
        // the Reset on.
        if (!host_close_run_.has_value()) {
          const link::CloseRunMembersIn close{*run_};
          host_close_run_ = SendHostRequest(link::L1Request::run_close_run, &close);
        }
        return;
      }
      if (!ManualOperationsReleased())
        return;
      phase_ = Phase::kRestoringScene;
      ResetEffects();
      return;
    case Phase::kRestoringScene:
      if (reset_robot_position_) {
        // runtime.py `_reset_robot_position_after_reset` (6786-6806).
        phase_ = Phase::kRestoringPosition;
        if (row != nullptr)
          OnStep(row->id, "restoring_position");
        WireCycleStatus kernel = KernelStatus();
        link::ResetPositionAuthorizationIn authorization;
        authorization.cycle_generation = generation_;
        authorization.request_key = reset_request_key_;
        authorization.request_payload_digest = reset_payload_digest_;
        authorization.program_run_id = run_;
        authorization.cycle_claim_generation = ClaimGeneration();
        if (terminal_reference_.has_value())
          authorization.terminal_or_settlement_reference = *terminal_reference_;
        if (const auto *claim = ResetClaim())
          authorization.reset_claim_generation = claim->claim_generation();
        authorization.program_cycle_status = &kernel.In();  // the Kernel validates this in memory (OD-139)
        link::ExpectedDeploymentIdentityIn identity;
        if (expected_deployment_identity_.has_value())
          identity = {expected_deployment_identity_->application_start_id,
                      expected_deployment_identity_->active_publication_generation,
                      expected_deployment_identity_->retained_bundle_id, expected_deployment_identity_->graph_revision};
        const link::ResetRobotPositionCommandIn command{
            &authorization, expected_deployment_identity_.has_value() ? &identity : nullptr};
        SendHostRequest(link::L1Request::run_reset_robot_position, &command);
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
        releases_left_ = 1U + (reset_claim_.present() ? 1U : 0U) + (claim_.present() ? 1U : 0U);
        // kernel_client.py `reset_rule_activation`: no members (every rule).
        SendHostRequest(link::L1Request::rules_reset_rule_activation, &kResetRuleActivation);
        if (reset_claim_.present())
          static_cast<void>(ReleaseResetClaim(false));
        if (claim_.present())
          ReleaseRunClaim();
        return;
      }
      if (reset_claim_.present()) {
        // runtime.py 7120-7129: an idle Reset with effects releases its
        // Program Reset claim (its refusal fails the Reset) before the cycle
        // is Idle again.
        releases_left_ = 1U;
        static_cast<void>(ReleaseResetClaim(false));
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

bool CycleOwner::ManualOperationsReleased() {
  if (manual_released_ || manual_release_.has_value())
    return manual_released_;
  // The Reset's key with the operation Reset part (request_keys.py
  // Part.OPERATION_RESET = 10) and its source.
  const std::string key = WithKeyPart(reset_request_key_, 10U).value_or(reset_request_key_);
  const Row *row = Current();
  const link::RequestContextIn context{
      key, row != nullptr && row->reset_request.has_value() ? std::string_view(row->reset_request->source_label)
                                                            : std::string_view("manyforge_behavior")};
  const link::ReleaseManualOperationsMembersIn members{&context};
  manual_release_ = SendHostRequest(link::L1Request::run_release_manual_operations, &members);
  return false;
}

void CycleOwner::ManualReleaseFailed(TypedError cause) {
  if (phase_ == Phase::kAdmitting)
    IdleResetRefused(std::move(cause));  // before any effect of the Reset
  else if (phase_ != Phase::kNone)
    ResetFailed(std::move(cause));
}

std::optional<RequestRef> CycleOwner::ReleaseResetClaim(const bool proven_no_effect) {
  // `_release_reset_effect_claim` (6986-7016): settlement
  // `explicit_reset`, its evidence the digest of the settlement. A failed
  // idle Reset's claim, released by the next Reset (OD-470 (bj) 131), is
  // settled `proven_no_effect` with the form of a failed start's (98).
  const link::CellAdmissionClaim *claim = ResetClaim();
  const Object settlement =
      proven_no_effect
          ? Object{{"schema_version", Str("manyforge.program_cycle_start_settlement.v2")},
                   {"kind", Str("proven_no_effect")},
                   {"claim", ClaimJson(*claim)},
                   {"program_run_id", CanonicalValue()},
                   {"prepared_scene", CanonicalValue(Object{})}}
          : Object{{"schema_version", Str("manyforge.program_reset_effect_settlement.v2")},
                   {"cycle_generation", Count(generation_)},
                   {"request_key", Str(reset_request_key_)},
                   {"request_payload_digest", Str(reset_payload_digest_)},
                   {"claim", ClaimJson(*claim)}};
  // The settlement digest is an identity edge (canonical JSON, schema_json).
  const std::string evidence =
      content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(settlement)));
  const link::CellAdmissionSettlementIn settled{
      evidence, proven_no_effect ? link::CellAdmissionSettlementKind::proven_no_effect
                                 : link::CellAdmissionSettlementKind::explicit_reset};
  const link::CellAdmissionClaimReleaseIn release{link::ApplicationRole::program_runner,
                                                  std::nullopt,
                                                  reset_request_key_,
                                                  claim->acquired_admission_generation(),
                                                  claim->claim_generation(),
                                                  &settled};
  const link::CellAdmissionReleaseCommandIn command{&release};
  return SendHostRequest(link::L1Request::run_cell_admission_release, &command);
}

void CycleOwner::ReleaseRunClaim() {
  const link::CellAdmissionClaim *claim = HeldClaim();
  const Row *reset_row = Current();
  // OD-470 (r), C-116: under the key the Reset runs under: an offer's
  // nested Reset's own key (was: the offer action's key). The request key
  // is required on the wire: with no row (none is current only when the
  // Reset's row has ended) it is empty, as the 0.4.1 null was refused.
  const std::string_view release_key = reset_row == nullptr                  ? std::string_view()
                                       : !reset_row->nested_reset_key.empty() ? reset_row->nested_reset_key
                                                                               : reset_row->request_key;
  // The settlement's evidence is the cycle's terminal reference, which a
  // run's Reset always has (FailAfterClaim, OnRunEnded).
  const link::CellAdmissionSettlementIn settled{terminal_reference_.has_value() ? *terminal_reference_ : std::string_view(),
                                                link::CellAdmissionSettlementKind::explicit_reset};
  const link::CellAdmissionClaimReleaseIn release{link::ApplicationRole::program_runner,
                                                  *run_,
                                                  release_key,
                                                  claim->acquired_admission_generation(),
                                                  claim->claim_generation(),
                                                  &settled};
  const link::CellAdmissionReleaseCommandIn command{&release};
  // After `close_run`: run 0 (the host no longer routes this run).
  SendHostRequest(link::L1Request::run_cell_admission_release, &command);
}

void CycleOwner::ResetRuleActivation() {
  // OD-497 (29b): one in flight; a newer one is sent at its answer (it
  // resets every rule again then).
  if (rule_reset_.has_value()) {
    rule_reset_due_ = true;
    return;
  }
  // kernel_client.py `reset_rule_activation`: no members (every rule).
  rule_reset_ = SendHostRequest(link::L1Request::rules_reset_rule_activation, &kResetRuleActivation);
}

bool CycleOwner::UnawaitedEnded(const RequestRef request) {
  // OD-497 (29b): a rule reset or a current_facts read ended; the newer one
  // waiting for it goes now.
  if (rule_reset_ == std::optional<RequestRef>(request)) {
    rule_reset_.reset();
    if (std::exchange(rule_reset_due_, false))
      ResetRuleActivation();
    return true;
  }
  if (current_facts_ == std::optional<RequestRef>(request)) {
    current_facts_.reset();
    if (current_facts_due_.has_value()) {
      std::vector<SubjectDeclaration> subjects = std::move(*current_facts_due_);
      current_facts_due_.reset();
      ReadCurrentFacts(subjects);
    }
    ApplyNoticeProgress();
    return true;
  }
  return false;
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
  failed_phase_ = Phase::kNone;
  prior_scene_failure_.reset();
  claim_.Clear();
  ReviseClaimAndFailure();
  terminal_reference_.reset();
  reset_claim_.Clear();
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
  // OD-650 round 5: subjects whose read ended during the run are declared
  // now (with the catalog of their selection, once in).
  DeclareAtCatalog(LatestCell());
  if (Row *row = Current())
    End(*row, std::nullopt);
  // runtime.py 7143-7147: an idle Reset, once published, returns every
  // global rule to its start state (a run's Reset did it among its releases).
  if (idle)
    ResetRuleActivation();
}

void CycleOwner::IdleResetRefused(TypedError cause) {
  // Refused before `begin_idle_resetting` (OD-563): the cycle never left
  // its state, and its command and key are as they were.
  phase_ = Phase::kNone;
  if (Row *row = Current()) {
    row->rejected = true;  // no effect: the cycle stays Idle
    End(*row, std::move(cause));
  }
}

std::optional<TypedError> CycleOwner::SceneFailure() const {
  if (failure_.has_value() && failure_->code() == codes::kProgramScenePreparationFailed)
    return failure_;
  return prior_scene_failure_;
}

CanonicalValue CycleOwner::FailureValue() const {
  if (!failure_.has_value())
    return CanonicalValue();
  Object failure = ErrorObject(*failure_);
  // cycle_journal.py `fail_reset`: a failed Reset names its phase.
  if (failed_phase_ != Phase::kNone)
    failure.emplace_back("failed_phase", Str(PhaseName(failed_phase_)));
  // cycle_journal.py `fail_reset`: the scene preparation failure kept
  // beneath a later failure.
  if (prior_scene_failure_.has_value() && failure_->code() != codes::kProgramScenePreparationFailed)
    failure.emplace_back("prior_scene_preparation_failure", CanonicalValue(ErrorObject(*prior_scene_failure_)));
  return CanonicalValue(std::move(failure));
}

std::string_view CycleOwner::PhaseName(const Phase phase) noexcept {
  switch (phase) {
    case Phase::kStopping:
      return "stopping";
    case Phase::kSettling:
      return "settling";
    case Phase::kRestoringScene:
      return "restoring_scene";
    case Phase::kRestoringPosition:
      return "restoring_position";
    case Phase::kReleasing:
      return "releasing";
    case Phase::kNone:
    case Phase::kOpening:
    case Phase::kAdmitting:
      break;
  }
  return {};
}

void CycleOwner::ResetFailed(TypedError cause) {
  failed_phase_ = phase_;
  phase_ = Phase::kNone;
  host_close_run_.reset();
  // cycle_journal.py `fail_reset`: a prior scene preparation failure is
  // kept, nested beneath the Reset's.
  prior_scene_failure_ = SceneFailure();
  failure_ = cause;
  ReviseClaimAndFailure();
  SetState(CycleState::kTerminalAwaitingReset);
  if (Row *row = Current())
    End(*row, std::move(cause));
}

std::optional<RequestRef> CycleOwner::SendManagerRead(const link::L2Request body, const void *command) {
  OutgoingRequest request;
  request.frame = OutgoingRequest::L2{link::L2ElementIn{}, {body, command}};
  return Sent(requests_.Send(run_.value_or(0U), request, *this));
}

std::optional<RequestRef> CycleOwner::SendHostRequest(const link::L1Request body, const void *command) {
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{link::ElementIn{}, {body, command}};
  return Sent(requests_.Send(run_.value_or(0U), request, *this));
}

std::optional<RequestRef> CycleOwner::Sent(std::variant<RequestRef, TypedError> sent) {
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    if (phase_ == Phase::kNone)
      return std::nullopt;  // the rule reset at a run's end: nothing waits for it
    if (phase_ == Phase::kOpening) {
      StartRefused(std::move(*refused));
      return std::nullopt;
    }
    if (phase_ == Phase::kAdmitting) {
      IdleResetRefused(std::move(*refused));  // the Applied selection read: before any effect
      return std::nullopt;
    }
    ResetFailed(std::move(*refused));
    return std::nullopt;
  }
  return std::get<RequestRef>(sent);
}

void CycleOwner::OnAnswer(const RequestRef request, const LinkFrame &frame) {
  if (!frame.is_result())
    return;
  // OD-470 (bg) 111: the declared subjects' current values (DeclareSubjects).
  if (const auto *read = frame.l1_result(); read != nullptr)
    if (const auto *current = read->value_as_run_current_facts())
      loop_.ApplyCurrentFacts(frame.message(), *current);
  if (const link::LinkError *error = frame.refusal();
      error != nullptr && current_facts_ == std::optional<RequestRef>(request))
    NoteSubjectsFailure(TypedError::Of(frame.message(), *error));
  if (UnawaitedEnded(request))
    return;  // a rule reset, a current_facts read: nothing else waits for it
  if (held_release_.has_value() && request == *held_release_) {
    // OD-470 (bj) 131: the release of a failed idle Reset's claim, sent
    // before this Reset's own acquire; a refusal fails this Reset.
    held_release_.reset();
    if (const link::LinkError *error = frame.refusal(); error != nullptr && phase_ != Phase::kNone)
      ResetFailed(TypedError::Of(frame.message(), *error));
    return;
  }
  if (manual_release_.has_value() && request == *manual_release_) {
    manual_release_.reset();
    if (const link::LinkError *error = frame.refusal()) {
      ManualReleaseFailed(TypedError::Of(frame.message(), *error));
      return;
    }
    manual_released_ = true;
    ResetNext();  // kAdmitting or kSettling again: the Reset's effects
    return;
  }
  if (phase_ != Phase::kStopping && reset_stop_.has_value() && request == *reset_stop_) {
    // The containment Stop's answer, accepted or refused, arrived after the
    // run's end moved the Reset on (the scene restore, the position reset or
    // the releases may be waiting): the run's end already contained it, and
    // it is not their answer.
    reset_stop_.reset();
    reset_containment_settled_ = true;
    return;
  }
  if (reset_claim_pending_) {
    // The idle Reset's Program Reset claim, the one request its first effect
    // phase waits for (AcquireResetClaim).
    reset_claim_pending_ = false;
    if (const link::LinkError *error = frame.refusal()) {
      ResetFailed(TypedError::Of(frame.message(), *error));
      return;
    }
    const auto *l1 = frame.l1_result();
    const auto *reply = l1 != nullptr ? l1->value_as_run_cell_admission_acquire() : nullptr;
    // "Only a claim of this exact intent is this acquisition's"
    // (cell_admission.py `acquire`; runtime.py 6935).
    if (reply == nullptr || !reset_claim_intent_.has_value() ||
        !reset_claim_intent_->Matches(*reply->claim()->intent())) {
      ResetFailed(TypedError::Make(codes::kProgramCycleReconciliationRequired, ErrorReason::idle_reset_claim_mismatch));
      return;
    }
    reset_claim_.Keep(frame.message(), reply->claim());
    ResetEffects();
    return;
  }
  if (const link::LinkError *error = frame.refusal()) {
    TypedError cause = TypedError::Of(frame.message(), *error);  // the typed Reset cause keeps its producer
    if (phase_ == Phase::kOpening) {
      StartRefused(std::move(cause));
      return;
    }
    if (phase_ == Phase::kRestoringPosition) {
      // runtime.py 6807-6824: a known no-effect refusal keeps its code;
      // any other leaves the robot position unknown.
      if (KnownNoEffect(cause)) {
        ResetFailed(std::move(cause));
        return;
      }
      ResetFailed(TypedError::Make(codes::kProgramCycleReconciliationRequired,
                                   ErrorReason::position_unknown_after_reset, {.cause = &cause.error()}));
      return;
    }
    if (phase_ == Phase::kAdmitting && applied_check_pending_) {
      // runtime.py 7091-7101: no Applied Scenario refuses the Reload by
      // name, before any effect; another error refuses with its own.
      applied_check_pending_ = false;
      if (cause.code() == codes::kProgramAppliedSelectionNotFound)
        cause = TypedError::Make(codes::kProgramAppliedSelectionNotFound);
      IdleResetRefused(std::move(cause));
      return;
    }
    if (phase_ == Phase::kRestoringScene && active_tcp_reset_pending_) {
      // runtime.py: an Active TCP reset failure is the scene restore's.
      active_tcp_reset_pending_ = false;
      ResetFailed(ActiveTcpResetFailed(cause));
      return;
    }
    if (phase_ != Phase::kNone)
      ResetFailed(std::move(cause));
    return;
  }
  switch (phase_) {
    case Phase::kOpening:
      StartAnswer(frame);
      return;
    case Phase::kStopping:
      reset_stop_.reset();
      reset_containment_settled_ = true;
      // A run that never opened in the loop (Build or OpenRun refused) has
      // no end to report: the Stop's answer moves the Reset on.
      if (owner_ == nullptr || !owner_->attached() || RunStateTerminal(owner_->state()))
        ResetNext();
      return;  // for a running run, the run's end (F3, the tree) moves the Reset on
    case Phase::kRestoringScene:
      if (active_tcp_reset_pending_) {
        // cycle_journal.py `update_reset_phase(scene_preparation_completed)`:
        // the completed reload clears the prior scene failure before the
        // Reset goes on.
        if (failure_.has_value() && failure_->code() == codes::kProgramScenePreparationFailed) {
          failure_.reset();
          failed_phase_ = Phase::kNone;
        }
        prior_scene_failure_.reset();
        ReviseClaimAndFailure();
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
      return;
    case Phase::kAdmitting:
      if (applied_check_pending_) {
        applied_check_pending_ = false;
        ResetNext();  // kAdmitting again: the Reset begins
      }
      return;
    case Phase::kNone:
      return;
  }
}

void CycleOwner::ResetEffects() {
  Row *row = Current();
  // OD-563: an idle Reset of the stored values alone (`publish_idle_reset`).
  const auto values_only_idle = [this] {
    return !run_.has_value() && !claim_.present() && !reload_initial_scene_ && !reset_robot_position_;
  };
  // runtime.py: the stored values first ("keys first: a refused key
  // reset leaves the Scene as it is"; without a reload, before the
  // position reset). An idle Reset asks the register too (runtime.py
  // 7130-7133); with no effect selected its refusal leaves the cycle
  // as it was (S2.8).
  if (reset_stored_values_ && !run_.has_value() && !reset_applied_.has(AppliedProgram::Part::kSelection)) {
    // A no-run Reset reads the committed Applied Program first (the read
    // model follows it).
    Changed();
    if (reset_reads_ == nullptr) {
      reset_reads_ = std::make_unique<AppliedReads>(
          requests_, std::nullopt, false,
          [this, values_only_idle](std::variant<AppliedReads::Result, TypedError> outcome) {
            if (reset_reads_ != nullptr)
              ended_reads_.push_back(std::move(reset_reads_));
            if (phase_ == Phase::kNone)
              return;  // the Reset ended meanwhile (a refused held-claim release)
            if (auto *refused = std::get_if<TypedError>(&outcome)) {
              const TypedError &cause = *refused;
              TypedError failure = TypedError::Make(codes::kProgramCycleResetPersistentKeysFailed, std::nullopt,
                                                    {.cause = &cause.error()});
              if (values_only_idle())
                IdleResetRefused(std::move(failure));
              else
                ResetFailed(std::move(failure));
              return;
            }
            reset_applied_ = std::move(std::get<AppliedReads::Result>(outcome).applied);
            ResetEffects();
          });
      reset_reads_->Start();
    }
    return;
  }
  if (reset_stored_values_)
    if (auto refused = starter_.ResetStoredValues(run_.value_or(0U), run_.has_value() ? applied_ : reset_applied_)) {
      if (values_only_idle())
        IdleResetRefused(std::move(*refused));
      else
        ResetFailed(std::move(*refused));
      return;
    }
  if (values_only_idle()) {
    FinishReset();  // runtime.py 7129-7147: Idle throughout, a new generation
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
    // OD-468 (12): the Reset restore removes the observed sets.
    options.program_reset = true;
    // Request to C: ScenePreparation::Options::reset_authorization typed
    // (the L2 commit's authorization table).
    if (claim_.present() && terminal_reference_.has_value() && run_.has_value()) {
      options.reset_authorization =
          Object{{"program_run_id", Count(*run_)},
                 {"cycle_claim_generation", Count(HeldClaim()->claim_generation())},
                 {"terminal_or_settlement_reference", Str(*terminal_reference_)},
                 {"program_cycle_status", CanonicalValue(KernelCycleStatus())}};
    } else if (reset_claim_.present()) {
      // The idle variant (6950-6958; production_ports.py `_commit`).
      options.reset_authorization = Object{
          {"cycle_generation", Count(generation_)},
          {"reset_claim", CanonicalValue(Object{
                              {"request_key", Str(reset_request_key_)},
                              {"request_payload_digest", Str(reset_payload_digest_)},
                              {"reset_claim_generation", Count(ResetClaim()->claim_generation())}})},
          {"program_cycle_status", CanonicalValue(KernelCycleStatus())}};
    }
    StartScene(std::move(options), SceneFor::kReset);
    return;
  }
  // No scene selected: the position step follows.
  phase_ = Phase::kRestoringScene;
  ResetNext();
}

void CycleOwner::AcquireResetClaim() {
  // runtime.py 6909-6920: part 2 of the Reset's key (Part.RESET_CLAIM).
  const auto key = WithKeyPart(reset_request_key_, 2U);
  if (!key.has_value()) {
    link::ValidationProblemIn finding;
    finding.path = "request_key";
    finding.problem = ProblemKind::invalid_identifier;
    link::ErrorDetailsValidationProblemIn details;
    details.problem = &finding;
    ResetFailed(TypedError::Encode(codes::kRequestKeyInvalid, details));
    return;
  }
  const link::CellValue *cell = LatestCell();
  ClaimIntent intent;
  intent.kind = link::CellAdmissionClaimKind::program_reset;
  intent.request_key = *key;
  // No F8 yet: 0, which the Kernel refuses `claim_identity_invalid` as it
  // refused the 0.4.1 null (behaviour row).
  intent.expected_admission_generation = cell != nullptr ? cell->admission_generation() : 0U;
  reset_claim_intent_ = std::move(intent);
  reset_claim_pending_ = true;
  // The Kernel proves the Reset claim from this cycle's status (OD-139).
  WireCycleStatus kernel = KernelStatus();
  link::CellAdmissionScopeIn scope;
  link::CellAdmissionProgramCycleEvidenceIn evidence;
  const link::CellAdmissionClaimIntentIn request = reset_claim_intent_->In(scope, evidence);
  const link::CellAdmissionAcquireCommandIn command{&request, &kernel.In()};
  SendHostRequest(link::L1Request::run_cell_admission_acquire, &command);
}

void CycleOwner::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  const auto lost_cause = [&lost] {
    const std::string_view code =
        lost.closed != nullptr ? std::string_view(lost.closed->code) : LinkConnectionLostCode(lost.link);
    return lost.error() != nullptr ? TypedError::Make(code, std::nullopt, {.cause = lost.error()})
                                   : TypedError::Make(code);
  };
  if (current_facts_ == std::optional<RequestRef>(request))
    NoteSubjectsFailure(lost_cause());
  if (UnawaitedEnded(request) || phase_ == Phase::kNone)
    return;
  if (reset_stop_.has_value() && request == *reset_stop_) {
    // OD-494 (4): the Reset's Stop lost with its link: the run ends with the
    // link (OD-405); the Reset waits for that end in its settling phase.
    reset_stop_.reset();
    if (phase_ == Phase::kStopping)
      ResetNext();
    return;
  }
  TypedError cause = lost_cause();
  if (manual_release_.has_value() && request == *manual_release_) {
    manual_release_.reset();
    ManualReleaseFailed(std::move(cause));
    return;
  }
  if (phase_ == Phase::kOpening) {
    StartRefused(std::move(cause));
    return;
  }
  if (phase_ == Phase::kAdmitting && applied_check_pending_) {
    IdleResetRefused(std::move(cause));  // the Applied selection read: before any effect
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
    link::ErrorDetailsPersistentKeyIn details;
    details.program_run_id = *run_;
    refusal = TypedError::Encode(codes::kPersistentKeyRunConflict, ErrorReason::run_refused_edit, details,
                                 {.cause = &refusal->error()});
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

void RecordRunFinished(HistoryRecorder &history, const RunOwner &owner, const Object &status, const RunId run,
                       const RunState state, const LateCounts &late) {
  // runtime.py `_record_run_finished`: once per run, its end state, the
  // names its end gives and, for a failed run, its typed error.
  RunFinishedFacts facts;
  facts.run_revision = owner.revision();
  if (late.late_spans != 0U) {
    facts.late_ticks = late.late_spans;
    facts.longest_tick_ms = static_cast<double>(late.longest_ns) / 1e6;
  }
  std::optional<TypedError> error;
  // runtime.py 3242-3253: the names the final `run_end` gives (read from
  // the status object while it is still built; F19, E-values).
  if (const CanonicalValue *end = FindMember(status, "run_end"); end != nullptr && end->is_object()) {
    if (const std::string *reason = TextMember(end->as_object(), "end_reason"))
      for (const link::P4RunEndReason value : link::EnumValuesP4RunEndReason())
        if (link::EnumNameP4RunEndReason(value) == *reason)
          facts.end_reason = value;
    if (const CanonicalValue *details = FindMember(end->as_object(), "details"); details != nullptr && details->is_object()) {
      const Object &d = details->as_object();
      if (const std::string *by = TextMember(d, "stopped_by")) {
        if (*by == "operator")
          facts.stopped_by = link::P2RunStoppedBy::operator_;
        else if (*by == "rule")
          facts.stopped_by = link::P2RunStoppedBy::rule;
      }
      if (const std::string *rule = TextMember(d, "rule_id"))
        facts.rule_id = *rule;
      if (const std::string *component = TextMember(d, "component_id"))
        facts.component_id = *component;
      if (const std::string *node = TextMember(d, "node_instance_id"))
        facts.node_instance_id = *node;
    }
  }
  if (state == RunState::kFailed) {
    const auto &reason = owner.reason();
    error = reason.has_value() ? *reason
                               : TypedError::Make(codes::kProgramTreeFailed);
  } else if (state == RunState::kStopped && owner.fault_after_end().has_value()) {
    // A publication fault after the Stop that ended the run (its first
    // cause) and before this one write of its end: the end's error (OD-650
    // (4a)). A fault after it is kept by the publication fault latch only.
    error = *owner.fault_after_end();
  }
  // The history record names no producer (runtime.py
  // `_record_run_finished`).
  if (error.has_value())
    error->SetProducer({});
  history.RunFinished(run, RunEventOutcomeOf(state), std::move(facts), std::move(error));
}

void RecordRunTextSizes(HistoryRecorder &history, const ValueStore *store, const RunId run) {
  if (store == nullptr)
    return;
  const auto held = store->TextSizes();
  std::vector<RunTextValueSize> sizes;
  sizes.reserve(held.size());
  for (const auto &size : held)
    sizes.push_back({std::string(size.key), size.bytes});
  history.RunTextSizes(run, std::move(sizes));
}

void CycleOwner::OnRunEnded(const RunId run, const RunState state) {
  if (run_ != run || owner_ == nullptr)
    return;
  // runtime.py `_run_end_with_cell_fault` (3194-3210): read once at the end,
  // the latch (F8 `cell_latch`) names the run's end.
  if (state != RunState::kSucceeded)
    if (const link::CellValue *cell = LatestCell(); cell != nullptr && cell->cell_latch()->latched())
      if (const auto *causes = cell->cell_latch()->causes(); causes->size() != 0U)
        if (const auto *component = causes->Get(0U)->component_id(); component->size() != 0U)
          owner_->EndedByCellFault(component->str());
  const Object status = owner_->StatusObject();
  // The terminal reference (OD-139): the Reset's settlement evidence and its
  // scene authorization's. OD-496 F6: the digest of the run's typed end
  // (program_run_id, final run_revision, end state), not of the JSON status
  // snapshot; it stays a `sha256:` digest on the wire.
  terminal_reference_ = content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(
      Object{{"end_state", Str(RunStateName(state))},
             {"program_run_id", Count(run)},
             {"run_revision", Count(owner_->revision())}})));
  if (history_ != nullptr) {
    // Immediately before the run's finished event, so an observer that closes
    // on `program_run_finished` has the sizes; the run_end counts follow it.
    RecordRunTextSizes(*history_, owner_->store(), run);
    RecordRunFinished(*history_, *owner_, status, run, state, loop_.LateCountsOf(run));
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

void CycleOwner::StartScenePreparation(Row &row, const ScenePreparationRequest &request) {
  // runtime.py `prepare_applied_scene`: only an authoritative Idle cycle.
  if (state_ != CycleState::kIdleAfterReset) {
    End(row, TypedError::Make(codes::kAuthoringNotReady, ErrorReason::not_authoritative_idle));
    return;
  }
  // The authoring admission must be open (runtime.py: `authoring_allowed`
  // of the cell admission), from F8's pushed `authoring_allowed`.
  const link::CellValue *cell = LatestCell();
  if (cell == nullptr || !cell->authoring_allowed()) {
    // F8's member (false), or null without the fact.
    const link::HistNullableBoolIn allowed{cell != nullptr ? std::optional<bool>(false) : std::nullopt};
    link::ErrorDetailsAuthoringAdmissionIn details;
    details.authoring_allowed = &allowed;
    link::HistInt64ValueIn generation;
    if (cell != nullptr) {
      generation.value = static_cast<std::int64_t>(cell->admission_generation());
      details.admission_generation = {
          link::ErrorDetailsAuthoringAdmissionAdmissionGenerationValue::integer_value, &generation};
    }
    if (request.expected_admission_generation.has_value())
      details.expected_admission_generation = static_cast<std::int64_t>(*request.expected_admission_generation);
    End(row, TypedError::Encode(codes::kAuthoringNotReady, ErrorReason::scene_preparation_admission, details));
    return;
  }
  ScenePreparation::Options options;
  options.expected_record_digest = request.expected_applied_record_digest;
  if (request.clear_empty_scene) {
    options.mode = ScenePreparation::Mode::kClear;
    // The wire's member, null when the request names none.
    options.expected_publication_generation = OrNull(request.expected_publication_generation);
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
      // runtime.py `_prepare_scene_after_reset` (2789-2823): the Reset's
      // failure carries the scene preparation as its cause, whole; when the
      // preparation names an owner's refusal, that refusal is the cause
      // (`raise ... from error`).
      const link::ErrorCause *beneath = failure->cause();
      if (row != nullptr)
        row->reset_cause_code = std::string(failure->code());
      ResetFailed(TypedError::Make(codes::kProgramCycleResetScenePreparationFailed,
                                   ErrorReason::scene_preparation_failed,
                                   {.cause = beneath != nullptr ? ErrorCauseRef(beneath)
                                                                : ErrorCauseRef(&failure->error())}));
      return;
    }
    // What this Reset's History row names (runtime.py 2780-2788, OD-305):
    // the Applied Program's revision and record digest, the scene revision
    // the reload left.
    if (Row *reset = Current()) {
      const Object &prepared = std::get<Object>(outcome);
      const CanonicalValue *proof = FindMember(prepared, "prepared_scene");
      const CanonicalValue *revision = FindMember(prepared, "scene_revision");
      const auto text = [](const CanonicalValue *value) {
        return value != nullptr && value->is_string() ? std::optional<std::string>(value->as_string()) : std::nullopt;
      };
      const auto of = [](const CanonicalValue *object, const char *name) {
        return object != nullptr && object->is_object() ? FindMember(object->as_object(), name) : nullptr;
      };
      // `revision_id` is the Manager's unsigned number (owner_publication.cpp 91).
      const auto count = [](const CanonicalValue *value) {
        return value != nullptr && value->is_number() && value->as_number() >= 1.0 &&
                       std::floor(value->as_number()) == value->as_number()
                   ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(value->as_number()))
                   : std::nullopt;
      };
      reset->reset_scene = ResetScene{text(FindMember(prepared, "program_revision")),
                                      text(of(proof, "applied_record_digest")), count(of(revision, "revision_id")),
                                      text(of(revision, "content_hash"))};
    }
    // runtime.py `_prepare_scene_after_reset`: the Active TCP reset follows
    // the scene (`_reset_active_tcp`); its answer moves the Reset on. The
    // new values reach the run stores as F7 (OD-422 (2)).
    active_tcp_reset_pending_ = true;
    const link::ResetActiveTcpCommandIn command{AttributionOf(link::L1Request::run_reset_active_tcp), true};
    SendHostRequest(link::L1Request::run_reset_active_tcp, &command);
    return;
  }
  if (auto *failure = std::get_if<TypedError>(&outcome)) {
    // `journal.record_scene_preparation_failure`: the next Run is refused
    // until a preparation succeeds.
    // The preparation's failures are this code with its shape, or a plain
    // code (`program_run_applied_selection_stale`), recorded under it with
    // the same (text) details.
    TypedError recorded =
        failure->code() == codes::kProgramScenePreparationFailed
            ? *failure
            : TypedError::Make(codes::kProgramScenePreparationFailed, ErrorReason::selection_stale,
                               {.cause = &failure->error()});
    failure_ = recorded;
    failed_phase_ = Phase::kNone;
    prior_scene_failure_.reset();
    ReviseClaimAndFailure();
    if (row != nullptr)
      End(*row, std::move(recorded));
    Changed();
    return;
  }
  failure_.reset();  // `complete_scene_preparation`
  failed_phase_ = Phase::kNone;
  prior_scene_failure_.reset();
  ReviseClaimAndFailure();
  if (row != nullptr) {
    row->result = std::get<Object>(std::move(outcome));
    End(*row, std::nullopt);
  }
  Changed();
}

Object CycleOwner::ResetPositionStatus() const {
  const KeptFact *kept = loop_.LatestFact(ResetPositionCapabilityFactKey());
  const auto *capability = kept != nullptr ? kept->as<link::ResetPositionCapabilityValue>() : nullptr;
  if (capability == nullptr)
    return {{"available", CanonicalValue(false)},
            {"reason", Str("Position-reset capability is unavailable (not pushed yet)")}};
  return {{"available", CanonicalValue(capability->available())},
          {"reason", capability->reason() != nullptr ? Str(capability->reason()->string_view()) : CanonicalValue()}};
}

void CycleOwner::OnGlobalFact(const LinkFrame &frame) {
  if (const auto *scene = frame.l2_fact()) {
    static_cast<void>(scene);
    if (scene_ != nullptr && !scene_->finished())
      scene_->OnSceneFact();  // F17
    return;
  }
  const auto *fact = frame.l1_fact();
  if (fact == nullptr)
    return;
  if (const auto *rule_state = fact->fact_as_rule_state()) {
    const std::string_view rule = rule_state->subject()->rule_id()->string_view();
    const link::RuleStateValue *value = rule_state->value();
    // The rule's live state only: the catalog is F8's (OD-650 round 4).
    // The between-runs store mirrors `interrupt_state.<rule>` too. F6 is
    // "ordered" (OD-470 (bp) 145; S2-HANDBACK-W2 item 6): each `state` edge
    // since the last delivery in order, then the latest.
    if (cell_source_ != nullptr) {
      ForEachEdge(*fact, kRuleStateMember, [this, rule](const link::FactEdge &edge) {
        cell_source_->OnRuleState(rule, InterruptState(static_cast<link::RuleState>(edge.value())));
      });
      cell_source_->OnRuleState(rule, InterruptState(value->state()));
    }
    return;
  }
  // F7 Active TCP: the between-runs store keeps the robots' TCP keys (W0).
  if (const auto *system = fact->fact_as_system_value()) {
    if (const auto *tcp = system->subject_as_active_tcp(); tcp != nullptr && cell_source_ != nullptr)
      cell_source_->OnActiveTcp(tcp->target()->component_id()->string_view(), *system->value_as_active_tcp());
    else if (const auto *anomaly = system->subject_as_io_anomaly(); anomaly != nullptr && cell_source_ != nullptr)
      cell_source_->OnIoAnomaly(anomaly->target()->component_id()->string_view(), *system->value_as_io_anomaly());
    return;
  }
  // O20: the run-less source's ready fact names a null run (a run's names
  // its run and reaches that run's owner).
  if (const auto *ready = fact->fact_as_value_source_ready()) {
    if (cell_source_ != nullptr && !ready->subject()->program_run_id().has_value())
      cell_source_->SourceReady();
    return;
  }
  if (fact->fact_as_reset_position_capability() != nullptr) {
    Changed();  // the status shows it
    return;
  }
  if (const auto *cell = fact->fact_as_cell()) {
    OnCellLatch(*cell->value());
    if (phase_ == Phase::kOpening && start_step_ == StartStep::kCatalog)  // a start waiting for its catalog
      DescribeAtCatalog(cell->value());  // the loop keeps it after this call
    else if (phase_ == Phase::kOpening && start_step_ == StartStep::kTargetsCell)  // a start waiting for it
      ClaimAtTargetsPublication(cell->value());  // the loop keeps it after this call
    // A between-runs source waiting for its publication's catalog.
    if (cell_source_ != nullptr)
      cell_source_->OnCatalog(*cell->value());
    // OD-650 round 5: the subjects' Applied read waiting for its catalog
    // (no new read: F8 alone never starts one).
    DeclareAtCatalog(cell->value());
    if (scene_ != nullptr && !scene_->finished())
      scene_->OnSceneFact();
  }
}

void CycleOwner::OnLinkClosed(const LinkLost &lost) {
  // OD-517 E-5, C18/C19: the link's connection-lost error, the close cause
  // its reason, the peer's error frame (when it sent one) its typed cause.
  const TypedError fault = LinkClosedError(lost);
  // OD-650 round 4: work waiting for a host fact (its catalog, the fact of
  // the targets reply's publication; no request outstanding) ends with its
  // link. Round 5: the link never reopens; a wait entered later ends at its
  // entry (host_link_lost_).
  if (lost.link == LinkId::kExecutionHost) {
    host_link_lost_ = fault;
    if (phase_ == Phase::kOpening &&
        (start_step_ == StartStep::kCatalog || start_step_ == StartStep::kTargetsCell))
      StartRefused(fault);
    if (cell_source_ != nullptr)
      cell_source_->CatalogLost();
    if (subjects_wait_.has_value()) {
      subjects_wait_.reset();
      NoteSubjectsFailure(fault);
      ApplyNoticeProgress();
    }
  }
  if (fault_latch_ == nullptr)
    return;
  loop_.log().Warning(fault.code(), ErrorJson(fault));
  fault_latch_->LatchLinkFault(lost.link, fault);
}

const link::CellValue *CycleOwner::LatestCell() const {
  const KeptFact *cell = loop_.LatestFact(CellFactKey());
  return cell != nullptr ? cell->as<link::CellValue>() : nullptr;
}

void CycleOwner::OnCellLatch(const link::CellValue &cell) {
  // OD-455: the cell latching (an alarm) saves the active run's flight
  // recorder, once per rise of F8's `cell_latch.latched`, with its first
  // cause's typed code.
  const link::CellLatch *latch = cell.cell_latch();
  const bool now = latch->latched();
  const bool rose = now && !cell_latched_;
  cell_latched_ = now;
  if (!rose || history_ == nullptr || !run_.has_value() || owner_ == nullptr || RunStateTerminal(owner_->state()))
    return;
  std::optional<std::string> code;
  if (latch->causes()->size() != 0U)
    if (const auto *reason = latch->causes()->Get(0U)->reason(); reason != nullptr && reason->code()->size() != 0U)
      code = reason->code()->str();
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
  else if (refusal.has_value())
    RecordCommandFailed(row, *refusal);
  RecordDroppedValues();
  // A completed stored-value request is never applied again (runtime.py
  // `complete_persistent_value_request`, cycle_journal.py 127-131, 1585:
  // action is `set` / `reset` / `clear`, matching the SQLite CHECK).
  if (row.persistent_request && !refusal.has_value() && !row.request_key.empty() &&
      completed_stored_requests_.insert(row.request_key).second) {
    completed_stored_order_.push_back(row.request_key);
    if (completed_stored_order_.size() > kMaximumCompletedStoredValueRequests) {
      completed_stored_requests_.erase(completed_stored_order_.front());
      completed_stored_order_.pop_front();
    }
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
  const std::string_view code = refusal->code();
  if (code == codes::kProgramCycleReconciliationRequired ||
      code == LinkConnectionLostCode(LinkId::kExecutionHost) || code == LinkConnectionLostCode(LinkId::kManager))
    return "unknown";
  if (code == codes::kProgramRunStartedThenFailed)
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
  // `CommandEndDTO`: the refusal's typed error whole, unless it succeeded
  // (no text: the catalogue gives it; p2.fbs P2CommandEnd.error).
  Object end;
  if (row.finished_at.has_value()) {
    end = {{"outcome", Str(RowOutcome(row, row.refusal))},
           {"error", row.refusal.has_value() ? CanonicalValue(ErrorObject(*row.refusal)) : CanonicalValue()},
           {"finished_at_ns", Time(row.finished_at)}};
  }
  const std::string_view shown_kind = kind != kKinds.end() ? kind->second : std::string_view(row.kind);
  return {{"kind", Str(shown_kind)},
          {"request_key", row.request_key.empty() ? CanonicalValue() : Str(row.request_key)},
          {"step", row.step.empty() ? CanonicalValue() : Str(RunnerStep(shown_kind, row.step))},
          {"accepted_at_ns", Time(row.accepted_at)},
          {"end", row.finished_at.has_value() ? CanonicalValue(std::move(end)) : CanonicalValue()}};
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
  const bool announced = run_.has_value() && (claim_.present() || (state_ != CycleState::kStarting &&
                                                                     state_ != CycleState::kIdleAfterReset));
  const CanonicalValue program_run_id = announced ? Count(*run_) : CanonicalValue();
  // runtime.py `_cycle_status_projection`: what a command names.
  const CanonicalValue target(Object{{"cycle_generation", Count(generation_)}, {"program_run_id", program_run_id}});
  // runtime.py `_cycle_status_projection` allowed_by_state (sorted by
  // kind; v5 has no reconciliation fence), refined by the run's state as
  // `cycle_projection` does (`exact_run_permissions`).
  const CycleState st = state_;
  const bool running = st == CycleState::kRunning;
  const bool scene_failed = failure_.has_value() && failure_->code() == codes::kProgramScenePreparationFailed;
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
      {"program_reset", Allowed(link::P1Command::reset_cycle),
       Allowed(link::P1Command::reset_cycle) && (!running || stoppable || run_state == "halted")},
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
  const std::string_view phase = PhaseName(phase_);
  // The claim, the terminal evidence and the accepted Reset of the cycle
  // (runtime.py `cycle_projection`; the six members the Manager's
  // ValidateProgramCycleStatus reads from P3, and the Kernel from Reset
  // proofs: KernelCycleStatus).
  const Object kernel = KernelCycleStatus();
  const auto kernel_member = [&kernel](const std::string_view name) {
    const CanonicalValue *value = FindMember(kernel, name);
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
    const CanonicalValue *value = FindMember(object, name);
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
      // The cycle row's revision (Revise: it moves with the row).
      {"execution_control_revision", Count(execution_control_revision_)},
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

void CycleOwner::Changed() {
  Revise();
  dirty_ = true;
}

void CycleOwner::BuildStatus() {
  if (!dirty_)
    return;
  dirty_ = false;
  // OD-467 (f): what differs since the last message sent (each section
  // encoded alone and compared; status_stream.hpp).
  const auto change = status_.Prepare();
  if (!change.has_value())
    return;
  const Nanoseconds now = clock_.Now();
  if (*change == StatusChange::kTransition) {
    // Sent at once; the window restarts from it (a pending progress delta
    // is older: this one carries it).
    rate_.Published(now);
    status_.Publish();
  } else if (rate_.Changed(now)) {
    status_.Publish();
  }
}

void CycleOwner::ReplyAccepted(const std::uint64_t reply_id, const Row &row) {
  // OD-467 (1): the client follows the row in `cycle_status` from the reply
  // on, so the read model shows it first (built now when this turn changed
  // it; a resent key's row is shown already).
  BuildStatus();
  replies_.Accepted(reply_id, row);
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
  // W13, OD-470 (ao): a committed value of the run (a node's write or an
  // input) is a change of its status.
  if (owner_ != nullptr && owner_->store() != nullptr && owner_->store()->revision() != values_revision_shown_) {
    values_revision_shown_ = owner_->store()->revision();
    Changed();
  }
  // OD-467 (f): when the loop has nothing left to run (it goes idle),
  // after the turns' requests were sent.
  if (!loop_.RunReady())
    BuildStatus();
  if (rate_.Due(clock_.Now()) && status_.Prepare().has_value())
    status_.Publish();  // the coalesced progress: the newest state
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

void CycleOwner::ReviseClaimAndFailure() {
  // M7: the row's claim and failure, taken where they change (cold: the
  // errors compare by their canonical JSON, the bytes the row kept).
  const link::CellAdmissionClaim *claim = claim_.present() ? HeldClaim() : nullptr;
  ClaimAndFailure taken;
  if (claim != nullptr)
    taken.claim_generation = claim->claim_generation();
  taken.failure = failure_;
  if (failure_.has_value()) {
    taken.failed_phase = failed_phase_;
    // FailureValue: the prior scene failure shows beneath a later one only.
    if (failure_->code() != codes::kProgramScenePreparationFailed)
      taken.prior_scene_failure = prior_scene_failure_;
  }
  if (taken == claim_and_failure_)
    return;
  claim_and_failure_ = std::move(taken);
  ++claim_and_failure_changes_;
}

void CycleOwner::Revise() {
  RowKey row{generation_,     state_,           run_, terminal_reference_, lifecycle_kind_,
             causal_key_,     PhaseName(phase_), claim_and_failure_changes_};
  // An accepted failure-hold release advances it once, though the row is
  // otherwise unchanged (runtime.py: the Runner advances it for each
  // release; test_failure_release_revision.py; S2.8).
  if (pending_release_advances_ > 0U) {
    execution_control_revision_ += pending_release_advances_;
    pending_release_advances_ = 0U;
  } else if (row == row_) {
    return;
  } else {
    ++execution_control_revision_;
  }
  row_ = std::move(row);
}

// ---------------------------------------------------------------------------
// Stored-value commands (S2.5; runtime.py `_persistent_edit`).
// ---------------------------------------------------------------------------

void CycleOwner::StartStoredValueCommand(Row &row, const StoredValueCommand::Action action,
                                         PersistentEditRequest request) {
  // OD-470 (bg) 111: the Apply notice declares the subjects, whatever the
  // stored values do (F16). OD-492 (D3), C23: its row ends only once they
  // and their current values are in (EndStoredRow), so no run can start
  // between the Apply and its subjects (one command at a time).
  if (action == StoredValueCommand::Action::kReconcile && !run_.has_value()) {
    apply_notice_ = ApplyNotice{row.id, std::nullopt, std::nullopt};
    FollowSubjects();
  }
  if (applied_values_ == nullptr || stored_values_ == nullptr) {
    if (stored_values_ == nullptr)
      EndStoredRow(row, TypedError::Make(codes::kPersistentKeyRegisterUnavailable));
    else
      EndStoredRow(row, TypedError::Make(codes::kPersistentKeyProgramUnavailable, ErrorReason::program_missing));
    return;
  }
  const bool edit = action != StoredValueCommand::Action::kReconcile;
  if (edit && !row.request_key.empty() && completed_stored_requests_.contains(row.request_key)) {
    link::ErrorDetailsPersistentKeyIn details;
    details.request_key = row.request_key;
    End(row, TypedError::Encode(codes::kPersistentKeyRequestReplayed, details));
    return;
  }
  std::optional<StoredValueCommand::LiveRun> live;
  if (owner_ != nullptr && run_.has_value() && !RunStateTerminal(owner_->state()))
    live = StoredValueCommand::LiveRun{*run_, owner_->revision(),
                                       start_request_.expected_applied_record_digest};
  if (stored_command_ != nullptr)
    loop_.ForgetOwnerSink(*stored_command_);
  const std::uint64_t id = row.id;
  stored_command_ = std::make_unique<StoredValueCommand>(
      requests_, stored_values_, *applied_values_, action, std::move(request), std::move(live),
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
    EndStoredRow(*row, std::move(*refused));
    return;
  }
  if (auto *to_run = std::get_if<StoredValueCommand::ToRun>(&outcome)) {
    if (owner_ == nullptr) {
      End(*row, TypedError::Make(codes::kPersistentKeyRunConflict, ErrorReason::run_ended));
      return;
    }
    // The run's own store takes the edit (D23: its reply waits for the
    // publication frames' answers); the row ends with the run's answer.
    row->persistent_request = true;
    owner_->Post(RunCommand{row->id, to_run->kind, std::move(to_run->request)});
    Changed();
    return;
  }
  if (stored_command_ != nullptr && stored_command_->read_values().has_value())
    last_applied_values_ = stored_command_->read_values();
  row->result = std::get<Object>(std::move(outcome));
  row->persistent_request = row->kind != "reconcile_persistent_values";
  if (cell_source_ == nullptr || stored_command_ == nullptr) {
    EndStoredRow(*row, std::nullopt);
    return;
  }
  if (stored_command_->action() == StoredValueCommand::Action::kReconcile) {
    // A committed Apply: the between-runs source follows it (an unchanged
    // identity keeps its source; runtime.py `reconcile_persistent_values`).
    cell_source_->Follow();
    EndStoredRow(*row, std::nullopt);
    return;
  }
  // An edit without a run: mirrored into the between-runs source; the row
  // ends once the host answered its frames (`_follow_idle_persistent_edit`).
  const PersistentEditRequest &request = stored_command_->request();
  std::vector<InputEdit> edits;
  if (stored_command_->action() == StoredValueCommand::Action::kClear) {
    if (const auto &values = stored_command_->read_values(); values.has_value() && values->activation.program)
      for (const auto &[key, declaration] : values->activation.program->keys())
        if (declaration.persistence == KeyPersistence::kPersistent &&
            (declaration.access == KeyAccess::kWrite || declaration.access == KeyAccess::kReadWrite))
          edits.push_back(InputEdit{key, std::nullopt});
  } else {
    edits.push_back(InputEdit{request.key, stored_command_->action() == StoredValueCommand::Action::kSet
                                                  ? request.value
                                                  : std::nullopt});
  }
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  if (!row->request_key.empty())
    origin.request_key = row->request_key;
  if (!request.source_label.empty())
    origin.source_label = request.source_label;
  cell_source_->Mirror(std::move(edits), origin, [this, row_id] {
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

void CycleOwner::FollowSubjects() {
  // OD-470 (bg) 111 (F16: with or without the stored-values register): the
  // Applied Program and binding read, then the subjects declared. OD-497
  // (29b): one in flight; a newer follow supersedes it: its answer declares
  // nothing and the newer read starts then. OD-650 round 5: an answer still
  // waiting for its catalog is superseded too.
  subjects_wait_.reset();
  if (subject_reads_ != nullptr) {
    follow_due_ = true;
    return;
  }
  subject_reads_ = std::make_unique<AppliedReads>(
      requests_, std::nullopt, false, [this](std::variant<AppliedReads::Result, TypedError> outcome) {
        // Ended from inside its own answer: released at the turn end.
        if (subject_reads_ != nullptr)
          ended_reads_.push_back(std::move(subject_reads_));
        if (std::exchange(follow_due_, false)) {
          FollowSubjects();  // superseded: the newer read declares
          return;
        }
        if (auto *refused = std::get_if<TypedError>(&outcome))
          NoteSubjectsFailure(std::move(*refused));
        // No Applied Program yet (before the first Load): nothing to declare.
        // OD-650 round 5: the subjects are declared with the rules of the
        // catalog F8 carries for this selection, once it is in
        // (DeclareAtCatalog). A run can exist here only after the startup
        // follow (main.cpp): an Apply notice's row holds every run start
        // until it ends (OD-492 D3); the idle Reset's end declares then.
        if (auto *read = std::get_if<AppliedReads::Result>(&outcome)) {
          subjects_wait_ = std::move(*read);
          DeclareAtCatalog(LatestCell());
        }
        ApplyNoticeProgress();
      });
  subject_reads_->Start();
}

void CycleOwner::DeclareAtCatalog(const link::CellValue *cell) {
  if (!subjects_wait_.has_value() || run_.has_value())
    return;
  if (host_link_lost_.has_value()) {  // no fact comes (OnLinkClosed)
    subjects_wait_.reset();
    NoteSubjectsFailure(*host_link_lost_);
    return;
  }
  // Any fact naming the selection carries its rule ids, whatever its
  // publication (OD-650 round 6: the installed rule ids are the retained
  // bundle's own, see od650-REPORT.md Round 6), so no publication floor
  // applies here.
  if (cell == nullptr || !CatalogNames(*cell, *subjects_wait_->applied.selection()))
    return;  // a later fact, or a newer Apply notice's read (FollowSubjects)
  AppliedReads::Result read = std::move(*subjects_wait_);
  subjects_wait_.reset();
  DeclareSubjects(read.applied, *cell);
  // Round 6: a current-facts read refused at its send leaves nothing to
  // answer; the notice settles now (an accepted one keeps it open).
  ApplyNoticeProgress();
}

void CycleOwner::EndStoredRow(Row &row, std::optional<TypedError> outcome) {
  if (apply_notice_.has_value() && apply_notice_->row_id == row.id) {
    apply_notice_->outcome = std::move(outcome);
    ApplyNoticeProgress();
    return;
  }
  End(row, std::move(outcome));
}

void CycleOwner::NoteSubjectsFailure(TypedError failure) {
  // The first failure of the subjects' reads an Apply notice waits for.
  if (apply_notice_.has_value() && !apply_notice_->subjects_failure.has_value())
    apply_notice_->subjects_failure = std::move(failure);
}

void CycleOwner::ApplyNoticeProgress() {
  // OD-492 (D3), C23: the Apply notice's row ends once its own work ended and
  // no subject read is in flight or due (the newest follow declared what this
  // Apply's runs read); one typed settlement (C24): its own refusal, else the
  // subjects' first failure.
  if (!apply_notice_.has_value() || !apply_notice_->outcome.has_value() || subject_reads_ != nullptr ||
      follow_due_ || subjects_wait_.has_value() || current_facts_.has_value() || current_facts_due_.has_value())
    return;
  ApplyNotice notice = std::move(*apply_notice_);
  apply_notice_.reset();
  std::optional<TypedError> outcome = std::move(*notice.outcome);
  if (!outcome.has_value())
    outcome = std::move(notice.subjects_failure);
  if (Row *row = Find(notice.row_id))
    End(*row, std::move(outcome));
}

void CycleOwner::DeclareSubjects(const AppliedProgram &applied, const link::CellValue &cell) {
  // OD-470 (bg) 111: the engine-wide subjects of this Deployment and Applied
  // Program, declared between runs (N4); then one read of their current
  // values: the host pushes each declared subject's fact it holds (an
  // ordinary fact, kept by the loop), then answers; changes follow (C8).
  std::set<std::string> robots;
  std::set<std::string> devices;
  std::set<std::pair<std::string, std::string>> targets;
  std::map<std::string, std::string, std::less<>> grasp;
  if (const link::ProgramDocument *program = applied.program()) {
    // The robots, grasp-lost keys and F18 gripper targets the nodes' typed
    // parameters name (OD-493).
    for (auto &robot : ActiveTcpComponents(*program))
      robots.insert(std::move(robot));
    // A refusal here refuses the run start (Describe); nothing to declare.
    if (auto keys = GraspLostKeys(*program); std::holds_alternative<std::map<std::string, std::string, std::less<>>>(keys))
      grasp = std::get<std::map<std::string, std::string, std::less<>>>(std::move(keys));
    targets = GripperWaitTargets(*program);
    // The I/O devices whose `io_anomaly.<component_id>.*` keys the Program
    // declares.
    for (auto &device : IoAnomalyComponents(*program))
      devices.insert(std::move(device));
  }
  // The robots whose TCP the binding names (runtime.py `_active_tcp_targets`).
  if (const link::ProgramBindingDocument *binding = applied.binding())
    for (const link::ProgramTargetBinding *row : *binding->target_bindings())
      if (row->robot_tcps() != nullptr && row->target()->component_id()->size() != 0U &&
          row->target()->command_target_id()->size() != 0U)
        robots.insert(row->target()->component_id()->str());
  std::vector<SubjectDeclaration> subjects;
  const auto declare = [&subjects](const link::L1Fact fact, const link::SystemValueSubject system, std::string first,
                                   std::string second) {
    SubjectDeclaration declared;
    declared.fact = fact;
    declared.system = system;
    declared.first = std::move(first);
    declared.second = std::move(second);
    subjects.push_back(std::move(declared));
  };
  for (const auto &robot : robots)
    declare(link::L1Fact::system_value, link::SystemValueSubject::active_tcp, robot, {});
  for (const auto &[target, key] : grasp) {
    static_cast<void>(key);
    const auto slash = target.find('/');
    if (slash != std::string::npos)
      declare(link::L1Fact::system_value, link::SystemValueSubject::grasp_lost, target.substr(0U, slash),
              target.substr(slash + 1U));
  }
  for (const auto &device : devices)
    declare(link::L1Fact::system_value, link::SystemValueSubject::io_anomaly, device, {});
  for (const auto &[component, command] : targets)
    declare(link::L1Fact::gripper_status, link::SystemValueSubject::NONE, component, command);
  // OD-650 round 4: the rules of the catalog F8 carries for this selection
  // (round 5: DeclareAtCatalog matched it).
  for (const auto *rule : *cell.rule_catalog()->rule_ids())
    declare(link::L1Fact::rule_state, link::SystemValueSubject::NONE, rule->str(), {});
  loop_.DeclareSubjects(subjects);
  // OD-470 (bg) 111: one read of their current values; the host answers the
  // values in the result (run_current_facts), which the loop applies to the
  // declared subjects (ApplyCurrentFacts, at the answer); changes follow (C8).
  // OD-497 (29b): one in flight; a newer declaration's read is sent at its
  // answer (the older answer's rows of subjects no longer declared change
  // nothing, EventLoop::ApplyCurrentFacts).
  if (current_facts_.has_value()) {
    current_facts_due_ = std::move(subjects);
    return;
  }
  ReadCurrentFacts(subjects);
}

void CycleOwner::ReadCurrentFacts(const std::vector<SubjectDeclaration> &subjects) {
  // The input views live until Send returns (it encodes at once).
  const std::size_t count = subjects.size();
  std::vector<link::ComponentReferenceIn> components(count);
  std::vector<link::TargetReferenceIn> references(count);
  std::vector<link::ActiveTcpSubjectIn> tcps(count);
  std::vector<link::GraspLostSubjectIn> losses(count);
  std::vector<link::IoAnomalySubjectIn> anomalies(count);
  std::vector<link::SystemValueSubjectRowIn> systems(count);
  std::vector<link::GripperStatusSubjectIn> grippers(count);
  std::vector<link::RuleStateSubjectIn> rules(count);
  std::vector<link::CurrentFactSubjectRowIn> rows(count);
  for (std::size_t i = 0U; i < count; ++i) {
    const SubjectDeclaration &declared = subjects[i];
    switch (declared.fact) {
      case link::L1Fact::system_value:
        if (declared.system == link::SystemValueSubject::active_tcp) {
          components[i].component_id = declared.first;
          tcps[i].target = &components[i];
          systems[i].subject = {link::SystemValueSubject::active_tcp, &tcps[i]};
        } else if (declared.system == link::SystemValueSubject::io_anomaly) {
          components[i].component_id = declared.first;
          anomalies[i].target = &components[i];
          systems[i].subject = {link::SystemValueSubject::io_anomaly, &anomalies[i]};
        } else {
          references[i] = {declared.first, declared.second};
          losses[i].target = &references[i];
          systems[i].subject = {link::SystemValueSubject::grasp_lost, &losses[i]};
        }
        rows[i].subject = {link::CurrentFactSubject::system_value, &systems[i]};
        break;
      case link::L1Fact::gripper_status:
        grippers[i] = {declared.second, declared.first};
        rows[i].subject = {link::CurrentFactSubject::gripper_status, &grippers[i]};
        break;
      default:  // rule_state
        rules[i].rule_id = declared.first;
        rows[i].subject = {link::CurrentFactSubject::rule_state, &rules[i]};
        break;
    }
  }
  const link::CurrentFactsMembersIn members{{rows.data(), rows.size()}};
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::run_current_facts, &members}};
  auto sent = requests_.Send(0U, request, *this);
  if (const auto *read = std::get_if<RequestRef>(&sent))
    current_facts_ = *read;  // its answer is applied at arrival (OnAnswer)
  else
    NoteSubjectsFailure(std::get<TypedError>(std::move(sent)));
}

void CycleOwner::EstablishBetweenRunsSource() {
  // runtime.py `_establish_startup_bbkey_source`: idle cycle only.
  if (state_ != CycleState::kIdleAfterReset || run_.has_value())
    return;
  FollowSubjects();  // OD-470 (bg) 111: the subjects at startup
  if (cell_source_ != nullptr)
    cell_source_->Follow();
}

std::optional<link::RuleState> CycleOwner::LatestRuleState(const std::string_view rule) const {
  const KeptFact *fact = loop_.LatestFact(RuleStateFactKey(rule));
  const auto *value = fact != nullptr ? fact->as<link::RuleStateValue>() : nullptr;
  return value != nullptr ? InterruptState(value->state()) : std::nullopt;
}

CellContext CycleOwner::BetweenRunsContext() const {
  CellContext context;
  context.cycle_generation = generation_;
  context.run_open = run_.has_value();
  context.latest_fact = [this](const FactKey &key) { return loop_.LatestFact(key); };
  context.rule_state = [this](const std::string_view rule) { return LatestRuleState(rule); };
  return context;
}

// ---------------------------------------------------------------------------
// P1 reads served by the loop or from what it published (S2.5).
// ---------------------------------------------------------------------------

void CycleOwner::StartNodeAvailability(const std::uint64_t reply, const NodeAvailabilityRequest &request) {
  // The Manager's run-start check sends the selection's identities only
  // (S1.10b): {applied: {graph_revision, node_environment_digest,
  // program_binding_id, program_revision, retained_bundle_id, scenario_id,
  // source: {record_digest}}}.
  if (request.graph_revision.empty() || request.node_environment_digest.empty() ||
      request.program_binding_id.empty() || request.program_revision.empty() ||
      request.retained_bundle_id.empty() || request.scenario_id.empty() || request.source_record_digest.empty()) {
    replies_.Refused(reply, TypedError::Make(codes::kProgramEngineRequestInvalid, ErrorReason::request_malformed,
                                             {.producer = kEngineProducer}));
    return;
  }
  const std::uint64_t read = next_read_++;
  const SelectionIdentities identities{request.graph_revision,     request.node_environment_digest,
                                       request.program_binding_id, request.program_revision,
                                       request.retained_bundle_id, request.scenario_id,
                                       request.source_record_digest};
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

void CycleOwner::StartNodePreview(const std::uint64_t reply_id, const NodePreviewRequest &request) {
  // runtime.py `preview_node_correction`: P1 compared the path and the body
  // (`program_run_path_invalid`); the body's shape is the request model's.
  if (!ValidNodePreviewRequest(request)) {
    replies_.Refused(reply_id, TypedError::Make(codes::kProgramEngineRequestInvalid,
                                                ErrorReason::request_malformed, {.producer = kEngineProducer}));
    return;
  }
  if (!run_.has_value() || *run_ != request.program_run_id || owner_ == nullptr) {
    link::ErrorDetailsProgramRunIn details;
    details.program_run_id = request.program_run_id;
    replies_.Refused(reply_id, TypedError::Encode(codes::kProgramRunNotFound, ErrorReason::run_unknown, details));
    return;
  }
  // The exact held attempt of this node (`intervention(node_attempt_id)`):
  // one of the run owner's offers (a failure or an operator-Stop hold).
  bool held = false;
  for (const auto &offer : owner_->Offers())
    held = held || (offer.node_attempt_id == request.node_attempt_id &&
                    offer.node_instance_id == request.node_instance_id);
  auto previewed = starter_.PreviewNodeCorrection(*run_, owner_->revision(), held, request);
  if (auto *refused = std::get_if<TypedError>(&previewed)) {
    replies_.Refused(reply_id, std::move(*refused));
    return;
  }
  NodePreviewReply reply = std::get<NodePreviewReply>(std::move(previewed));
  if (!reply.operation.has_value()) {
    replies_.Previewed(reply_id, std::move(reply));
    return;
  }
  // The host still serves the captured deployment, read without waiting.
  const std::uint64_t check_id = next_read_++;
  const std::string graph = Text(reply.members, "graph_revision");
  const std::string bundle = Text(reply.members, "retained_bundle_id");
  auto check = std::make_unique<PreviewDeploymentCheck>(
      graph, bundle, [this, check_id, reply_id, reply](std::optional<TypedError> problem) mutable {
        if (const auto found = preview_checks_.find(check_id); found != preview_checks_.end()) {
          ended_checks_.push_back(std::move(found->second));
          preview_checks_.erase(found);
        }
        if (problem.has_value()) {
          PutMember(reply.members, "target", CanonicalValue());
          reply.operation.reset();
          PutMember(reply.members, "unavailable_reason", ErrorValue(*problem));
        }
        replies_.Previewed(reply_id, std::move(reply));
      });
  PreviewDeploymentCheck &started = *check;
  preview_checks_.emplace(check_id, std::move(check));
  OutgoingRequest targets;
  targets.frame = OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::run_targets, &kTargetsCommand}};
  auto sent = requests_.Send(0U, targets, started);
  if (auto *refused = std::get_if<TypedError>(&sent))
    started.Finish(std::move(*refused));
}

void CycleOwner::NodeAvailabilityDone(const std::uint64_t read, const std::uint64_t reply,
                                      const SelectionIdentities &identities,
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
  const link::NodeEnvironmentProjection *environment = result.applied.node_environment();
  if (environment != nullptr && environment->environment_digest()->size() != 0U &&
      environment->environment_digest()->string_view() != identities.node_environment_digest) {
    replies_.Refused(reply, TypedError::Make(codes::kProgramNodeAvailabilityIncompatible,
                                             ErrorReason::environment_changed));
    return;
  }
  auto availability = starter_.NodeAvailability(result.applied,
                                                result.targets.present() ? &result.targets : nullptr);
  if (auto *refused = std::get_if<TypedError>(&availability)) {
    replies_.Refused(reply, std::move(*refused));
    return;
  }
  // runtime.py `node_availability`: the facts it was computed from, and
  // their digest with it.
  const link::CellValue *cell = LatestCell();
  Object facts{
      {"admission_generation", cell != nullptr ? Count(cell->admission_generation()) : CanonicalValue()},
      {"applied_record_digest", Str(identities.record_digest)},
      {"cycle_generation", Count(generation_)},
      {"graph_revision", Str(identities.graph_revision)},
      {"node_environment_digest", Str(identities.node_environment_digest)},
      {"owner_id", Str("program-runner")},
      {"program_binding_id", Str(identities.program_binding_id)},
      {"program_revision", Str(identities.program_revision)},
      {"retained_bundle_id", Str(identities.retained_bundle_id)},
      {"scenario_id", Str(identities.scenario_id)},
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

Object CycleOwner::CurrentValues() const {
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
                      start_request_.expected_applied_record_digest == activation.record_digest;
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
  return {{"persistent_register_configured", CanonicalValue(stored_values_ != nullptr)},
          {"runtime_blackboard", std::move(blackboard)},
          {"persistent_values", std::move(persistent)}};
}

// ---------------------------------------------------------------------------
// The Reset's History outcome (S2.5, P4; runtime.py `_record_reset`).
// ---------------------------------------------------------------------------

void CycleOwner::RecordReset(const Row &row, const std::optional<TypedError> &refusal) {
  if (history_ == nullptr)
    return;
  ResetOutcomeFacts facts;
  if (row.reset_request.has_value()) {
    facts.reload_initial_scene = row.reset_request->reload_initial_scene;
    facts.reset_robot_position = row.reset_request->reset_robot_position;
    facts.reset_stored_values = row.reset_request->reset_stored_values;
  }
  facts.program_run_id = row.reset_run;
  if (const std::string &key = row.nested_reset_key.empty() ? row.request_key : row.nested_reset_key; !key.empty())
    facts.request_key = key;
  if (!row.source_label.empty())
    facts.source_label = row.source_label;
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
    else if (const std::string_view cause = CauseCode(*refusal); !cause.empty())
      facts.cause_code = std::string(cause);
  }
  history_->ResetOutcome(facts);
}

// ---------------------------------------------------------------------------
// What a command's caller was not told: its end after its acceptance, and
// what happened to the stored values.
// ---------------------------------------------------------------------------

void CycleOwner::RecordCommandFailed(const Row &row, const TypedError &refusal) {
  // A refusal before the acceptance and a scene preparation's end are the
  // command's reply: Headless records them. The reconciliation after an Apply
  // is answered to no operator.
  const bool reconciliation = row.kind == "reconcile_persistent_values";
  if (history_ == nullptr || (!reconciliation && !row.accepted_at.has_value()) || row.kind == "prepare_applied_scene")
    return;
  CommandFinishedFacts facts;
  facts.command = row.kind;
  facts.outcome = link::P4ResetOutcome::failed;
  const std::string_view outcome = reconciliation ? std::string_view("failed") : RowOutcome(row, refusal);
  for (const link::P4ResetOutcome value : link::EnumValuesP4ResetOutcome())
    if (link::EnumNameP4ResetOutcome(value) == outcome)
      facts.outcome = value;
  facts.error = refusal;
  if (!row.request_key.empty())
    facts.request_key = row.request_key;
  if (!row.source_label.empty())
    facts.source_label = row.source_label;
  facts.program_run_id = run_;
  facts.node_instance_id = row.node_instance_id;
  facts.key = row.key;
  history_->CommandFailed(std::move(facts));
}

void CycleOwner::RecordDroppedValues() {
  if (stored_values_ == nullptr)
    return;
  const auto notices = stored_values_->TakeNotices();
  if (history_ == nullptr)
    return;
  // One record per reason: the Program starts these keys from `initial:`.
  std::map<std::string_view, CommandFinishedFacts> records;
  for (const auto &notice : notices) {
    CommandFinishedFacts &facts = records[notice.reason];
    if (!facts.key_count.has_value()) {
      facts.command = std::string(kStoredValuesDropped);
      facts.reason = notice.reason;
      facts.program_run_id = run_;
      facts.keys.emplace();
      facts.key_count = 0U;
    }
    if (notice.error.has_value() && !facts.error.has_value()) {
      facts.outcome = link::P4ResetOutcome::failed;
      facts.error = notice.error;
    }
    ++*facts.key_count;
    if (notice.key.has_value())
      AppendKey(*facts.keys, *notice.key);
  }
  for (const auto &[reason, facts] : records)
    history_->CommandFinished(facts);
}

}  // namespace manyforge::program_engine
