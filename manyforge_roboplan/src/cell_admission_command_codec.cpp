#include "cell_admission_command_codec.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::detail {
namespace cm = manyforge::component_manager::detail;
namespace ci = manyforge::content_identity;
namespace core = manyforge::core;
namespace {

using Value = ci::CanonicalValue;
constexpr std::uint64_t kMaximumSafeInteger = 9'007'199'254'740'991U;

[[noreturn]] void Fail(std::string message) {
  throw std::invalid_argument(std::move(message));
}
void Require(bool condition, std::string message) {
  if (!condition)
    Fail(std::move(message));
}

// The typed command bodies (OD-470 (b)): the caller verified the buffer, so
// required members are present; the value rules below are today's.
std::string Text(const flatbuffers::String &v,
                 std::size_t maximum = core::kMaximumCellAdmissionIdentityBytes) {
  Require(v.size() <= maximum, "cell-admission text field is oversized");
  return v.str();
}
core::RequestKey Key(const flatbuffers::String &v) {
  const auto key = core::ParseRequestKey(Text(v));
  Require(key.has_value(), "cell-admission request key is not 32 hex characters");
  return *key;
}
std::uint64_t Counter(std::uint64_t n, std::uint64_t minimum = 0U,
                      std::uint64_t maximum = kMaximumSafeInteger) {
  Require(n >= minimum && n <= maximum && n <= kMaximumSafeInteger,
          "cell-admission counter is out of range");
  return n;
}
void Collection(std::size_t size) {
  Require(size <= core::kMaximumCellAdmissionClaims,
          "cell-admission collection is oversized");
}
// A nullable positive number (a generation or a run id).
template <class T>
std::optional<T> OptionalNumber(const flatbuffers::Optional<std::uint64_t> n,
                                const char *out_of_range) {
  if (!n.has_value())
    return std::nullopt;
  Require(*n >= 1U && *n <= kMaximumSafeInteger, out_of_range);
  return T(*n);
}

core::CellAdmissionClaimKindDTO ClaimKind(link::CellAdmissionClaimKind v) {
  switch (v) {
  case link::CellAdmissionClaimKind::program_cycle:
    return core::CellAdmissionClaimKindDTO::kProgramCycle;
  case link::CellAdmissionClaimKind::program_reset:
    return core::CellAdmissionClaimKindDTO::kProgramReset;
  case link::CellAdmissionClaimKind::authoring_mutation:
    return core::CellAdmissionClaimKindDTO::kAuthoringMutation;
  case link::CellAdmissionClaimKind::manager_apply:
    return core::CellAdmissionClaimKindDTO::kManagerApply;
  case link::CellAdmissionClaimKind::authored_scene:
    return core::CellAdmissionClaimKindDTO::kAuthoredScene;
  case link::CellAdmissionClaimKind::manual_operation:
    return core::CellAdmissionClaimKindDTO::kManualOperation;
  case link::CellAdmissionClaimKind::intervention_or_recovery:
    return core::CellAdmissionClaimKindDTO::kInterventionOrRecovery;
  }
  Fail("unknown cell-admission claim_kind");
}
// Only the six claim-owner roles; every other role is refused.
core::ApplicationRole OwnerRole(link::ApplicationRole v) {
  switch (v) {
  case link::ApplicationRole::program_runner:
    return core::ApplicationRole::kProgramRunner;
  case link::ApplicationRole::authoring_owner:
    return core::ApplicationRole::kAuthoringOwner;
  case link::ApplicationRole::manager:
    return core::ApplicationRole::kManager;
  case link::ApplicationRole::authored_scene_owner:
    return core::ApplicationRole::kAuthoredSceneOwner;
  case link::ApplicationRole::manual_operation_owner:
    return core::ApplicationRole::kManualOperationOwner;
  case link::ApplicationRole::intervention_or_recovery_owner:
    return core::ApplicationRole::kInterventionOrRecoveryOwner;
  default:
    break;
  }
  Fail("unknown cell-admission owner_role");
}
core::ProgramCycleStateDTO CycleState(link::ProgramCycleState v) {
  switch (v) {
  case link::ProgramCycleState::idle_after_reset:
    return core::ProgramCycleStateDTO::kIdleAfterReset;
  case link::ProgramCycleState::starting:
    return core::ProgramCycleStateDTO::kStarting;
  case link::ProgramCycleState::running:
    return core::ProgramCycleStateDTO::kRunning;
  case link::ProgramCycleState::stopping:
    return core::ProgramCycleStateDTO::kStopping;
  case link::ProgramCycleState::terminal_awaiting_reset:
    return core::ProgramCycleStateDTO::kTerminalAwaitingReset;
  case link::ProgramCycleState::intervention_or_recovery:
    return core::ProgramCycleStateDTO::kInterventionOrRecovery;
  case link::ProgramCycleState::resetting:
    return core::ProgramCycleStateDTO::kResetting;
  case link::ProgramCycleState::recovery_required:
    return core::ProgramCycleStateDTO::kRecoveryRequired;
  }
  Fail("unknown cell-admission program-cycle state");
}
core::CellAdmissionSettlementKindDTO
SettlementKind(link::CellAdmissionSettlementKind v) {
  switch (v) {
  case link::CellAdmissionSettlementKind::owner_commit:
    return core::CellAdmissionSettlementKindDTO::kOwnerCommit;
  case link::CellAdmissionSettlementKind::proven_no_effect:
    return core::CellAdmissionSettlementKindDTO::kProvenNoEffect;
  case link::CellAdmissionSettlementKind::terminal_effects_settled:
    return core::CellAdmissionSettlementKindDTO::kTerminalEffectsSettled;
  case link::CellAdmissionSettlementKind::explicit_reset:
    return core::CellAdmissionSettlementKindDTO::kExplicitReset;
  }
  Fail("unknown cell-admission settlement_kind");
}

core::CellAdmissionScopeDTO Scope(const link::CellAdmissionScope &v) {
  core::CellAdmissionScopeDTO result;
  const auto &resources = *v.resources();
  Collection(resources.size());
  result.resources.reserve(resources.size());
  for (const auto *x : resources) {
    Require(x->size() <= core::kMaximumCellAdmissionIdentityBytes,
            "cell-admission resource is invalid");
    result.resources.emplace_back(x->str());
  }
  const auto &configurations = *v.configurations();
  Collection(configurations.size());
  result.configurations.reserve(configurations.size());
  for (const auto *x : configurations)
    result.configurations.push_back(
        {core::ControlDomainId(Text(*x->control_domain_id())),
         core::ActiveControlConfigurationId(Text(*x->active_configuration_id())),
         core::ActiveControlConfigurationGeneration(
             Counter(x->active_configuration_generation(), 1U))});
  Require(result.resources.size() <= core::kMaximumCellAdmissionScopeEntries &&
              result.configurations.size() <=
                  core::kMaximumCellAdmissionScopeEntries,
          "cell-admission scope is oversized");
  return result;
}
// An owner transaction number (or null) typed by the owner role.
std::optional<core::CellAdmissionOwnerTransactionId>
TransactionId(const flatbuffers::Optional<std::uint64_t> n,
              core::ApplicationRole role) {
  if (!n.has_value())
    return std::nullopt;
  Require(*n >= 1U && *n <= kMaximumSafeInteger,
          "cell-admission transaction id is out of range");
  const auto id = core::CellAdmissionOwnerTransactionIdFor(role, *n);
  Require(id.has_value(), "cell-admission owner role carries no transaction id");
  return *id;
}
Value TransactionIdValue(const std::optional<core::CellAdmissionOwnerTransactionId> &v) {
  return v ? Value(static_cast<double>(core::CellAdmissionOwnerTransactionNumber(*v)))
           : Value(nullptr);
}
core::CellAdmissionClaimIntentDTO Intent(const link::CellAdmissionClaimIntent &v) {
  const auto role = OwnerRole(v.owner_role());
  core::CellAdmissionClaimIntentDTO result{
      ClaimKind(v.claim_kind()),
      role,
      TransactionId(v.owner_transaction_id(), role),
      Key(*v.request_key()),
      core::AdmissionGeneration(Counter(v.expected_admission_generation())),
      Scope(*v.scope()),
      std::nullopt,
      std::nullopt};
  if (const auto *x = v.program_cycle_evidence())
    result.program_cycle_evidence = core::ProgramCycleAdmissionEvidenceDTO{
        core::ProgramRevision(Text(*x->draft_program_revision())),
        core::ProgramRevision(Text(*x->applied_program_revision()))};
  if (const auto *x = v.intervention_evidence()) {
    const auto offering_role = OwnerRole(x->offering_owner_role());
    result.intervention_evidence = core::CellAdmissionInterventionEvidenceDTO{
        offering_role,
        TransactionId(x->offer_transaction_id(), offering_role),
        core::ContentDigest(Text(*x->offer_digest())),
        OptionalNumber<core::CellAdmissionClaimGeneration>(
            x->parent_program_cycle_claim_generation(),
            "cell-admission claim generation is out of range")};
  }
  if (const auto *x = v.program_node_evidence())
    result.program_node_evidence = core::ProgramNodeAdmissionEvidenceDTO{
        core::ProgramRunNumber(Counter(x->program_run_id(), 1U)),
        core::CellAdmissionClaimGeneration(
            Counter(x->parent_program_cycle_claim_generation(), 1U)),
        Text(*x->node_instance_id()),
        core::NodeAttemptNumber(Counter(x->node_attempt_id(), 1U)),
        Text(*x->owner_api())};
  Require(core::ValidateCellAdmissionClaimIntent(result).ok(),
          "cell-admission claim intent is invalid");
  return result;
}
core::CellAdmissionClaimDTO Claim(const link::CellAdmissionClaim &v) {
  auto result = core::CellAdmissionClaimDTO{
      Intent(*v.intent()),
      core::CellAdmissionClaimGeneration(Counter(v.claim_generation(), 1U)),
      core::AdmissionGeneration(
          Counter(v.acquired_admission_generation(), 1U)),
      v.accepted_at_ns()};
  if (result.accepted_at_ns < 0)
    throw ci::CanonicalValueError("exact nonnegative int64 scalar required");
  return result;
}
core::CellAdmissionClaimReleaseDTO Release(const link::CellAdmissionClaimRelease &v) {
  const auto &settlement = *v.settlement();
  const auto role = OwnerRole(v.owner_role());
  core::CellAdmissionClaimReleaseDTO result{
      role,
      TransactionId(v.owner_transaction_id(), role),
      Key(*v.request_key()),
      core::AdmissionGeneration(
          Counter(v.acquired_admission_generation(), 1U)),
      core::CellAdmissionClaimGeneration(Counter(v.claim_generation(), 1U)),
      {SettlementKind(settlement.settlement_kind()),
       core::ContentDigest(Text(*settlement.evidence_digest()))}};
  Require(core::ValidateCellAdmissionClaimRelease(result).ok(),
          "cell-admission claim release is invalid");
  return result;
}
core::ProgramCycleStatusDTO CycleStatus(const link::ProgramCycleStatus &x) {
  const auto *reference = x.terminal_or_settlement_reference();
  const auto *reset = x.accepted_reset();
  return core::ProgramCycleStatusDTO{
      Counter(x.cycle_generation()),
      CycleState(x.state()),
      // `starting` may name no run yet (contract 1.15.5).
      OptionalNumber<core::ProgramRunNumber>(x.program_run_id(),
                                             "program_run_id is out of range"),
      OptionalNumber<core::CellAdmissionClaimGeneration>(
          x.cycle_claim_generation(), "cycle_claim_generation is out of range"),
      reference != nullptr
          ? std::optional<core::ContentDigest>(core::ContentDigest(reference->str()))
          : std::nullopt,
      reset != nullptr
          ? std::optional<core::AcceptedProgramResetDTO>(core::AcceptedProgramResetDTO{
                Key(*reset->request_key()),
                core::ContentDigest(Text(*reset->request_payload_digest())),
                reset->reload_initial_scene(), reset->reset_robot_position(),
                OptionalNumber<core::CellAdmissionClaimGeneration>(
                    reset->reset_claim_generation(),
                    "reset_claim_generation is out of range")})
          : std::nullopt};
}
std::uint32_t Count(std::uint64_t n) {
  return static_cast<std::uint32_t>(
      Counter(n, 0U, std::numeric_limits<std::uint32_t>::max()));
}
core::CellAdmissionReadinessSnapshotDTO
Readiness(const link::CellAdmissionReadinessSnapshot &v) {
  core::CellAdmissionReadinessSnapshotDTO result;
  result.program_cycle_status_current = v.program_cycle_status_current();
  if (const auto *x = v.program_cycle_status())
    result.program_cycle_status = CycleStatus(*x);
  if (const auto *x = v.program_runner_loss()) {
    const std::string_view predicate =
        link::EnumNameProgramRunnerLossPredicate(x->failure_predicate());
    Require(!predicate.empty(), "Program Runner loss predicate is unsupported");
    result.program_runner_loss = core::ProgramRunnerContactLossDTO{
        CycleStatus(*x->established_cycle()), std::string(predicate),
        Text(*x->message(), 1024U),
        x->fault_code() == nullptr
            ? std::nullopt
            : std::optional<std::string>(Text(*x->fault_code(), 128U))};
  }
  result.required_component_status_current =
      v.required_component_status_current();
  result.required_component_total = Count(v.required_component_total());
  result.required_component_current_compatible_ready_converged =
      Count(v.required_component_current_compatible_ready_converged());
  result.deployment_status_current = v.deployment_status_current();
  result.deployment_converged = v.deployment_converged();
  result.blocking_fault_count = Count(v.blocking_fault_count());
  result.unresolved_owner_count = Count(v.unresolved_owner_count());
  result.unsettled_effect_count = Count(v.unsettled_effect_count());
  Require(result.required_component_current_compatible_ready_converged <=
              result.required_component_total &&
              (!result.program_cycle_status.has_value() ||
               core::ValidateProgramCycleStatus(*result.program_cycle_status).ok()) &&
              (!result.program_runner_loss.has_value() ||
               core::ValidateProgramRunnerContactLoss(*result.program_runner_loss).ok()),
          "cell-admission readiness snapshot is invalid");
  return result;
}
core::CellAdmissionRecoveryReceiptQueryDTO
RecoveryQuery(const link::CellAdmissionRecoveryReceiptQuery &v) {
  auto result = core::CellAdmissionRecoveryReceiptQueryDTO{
      Intent(*v.intent()),
      v.expected_claim() != nullptr
          ? std::optional<core::CellAdmissionClaimDTO>(Claim(*v.expected_claim()))
          : std::nullopt,
      v.expected_release() != nullptr
          ? std::optional<core::CellAdmissionClaimReleaseDTO>(
                Release(*v.expected_release()))
          : std::nullopt};
  Require(core::ValidateCellAdmissionRecoveryReceiptQuery(result).ok(),
          "cell-admission recovery receipt query is invalid");
  return result;
}

core::OperatorAlarmAttentionSnapshotDTO
OperatorAlarmAttention(const link::OperatorAlarmAttentionSnapshot &v) {
  constexpr auto kText = core::kMaximumOperatorAlarmAttentionTextBytes;
  Require(v.schema_version() == link::OperatorAlarmAttentionSchema::v4,
          "operator-alarm attention schema is unsupported");
  core::OperatorAlarmAttentionSnapshotDTO snapshot;
  if (const auto *x = v.active_configuration())
    snapshot.active_configuration = core::OperatorAlarmAttentionConfigurationDTO{
        core::RetainedBundleId(Text(*x->retained_bundle_id(), kText)),
        core::GraphRevision(Text(*x->graph_revision(), kText))};
  snapshot.cell_id = core::CellId(Text(*v.cell_id(), kText));
  snapshot.owner_host_boot_id = Text(*v.owner_host_boot_id(), kText);
  snapshot.generation = Counter(v.generation());
  snapshot.reconciled = v.reconciled();
  // OD-215: the disk check's alarm is active (manual moves and a Reset's move
  // back are then refused too).
  snapshot.disk_cannot_keep_records = v.disk_cannot_keep_records();
  const auto &members = *v.members();
  Require(members.size() <= core::kMaximumOperatorAlarmAttentionMembers,
          "operator-alarm attention membership is malformed or oversized");
  snapshot.members.reserve(members.size());
  for (const auto *row : members) {
    core::OperatorAlarmAttentionMemberDTO member;
    member.condition_id = Text(*row->condition_id(), kText);
    member.activation_id = Text(*row->activation_id(), kText);
    member.record_revision = Counter(row->record_revision(), 1U);
    const auto &subject = *row->subject();
    member.subject_kind = Text(*subject.subject_kind(), kText);
    member.subject_id = Text(*subject.subject_id(), kText);
    const auto &resources = *subject.resource_ids();
    Require(resources.size() <= core::kMaximumOperatorAlarmSubjectResources,
            "operator-alarm subject resources are malformed or oversized");
    member.resource_ids.reserve(resources.size());
    for (const auto *resource : resources)
      member.resource_ids.emplace_back(resource->str());
    snapshot.members.push_back(std::move(member));
  }
  return snapshot;
}

Value OptionalValue(const auto &v, auto encode) {
  return v.has_value() ? encode(*v) : Value(nullptr);
}
Value ScopeValue(const core::CellAdmissionScopeDTO &v) {
  Value::Array resources;
  for (const auto &x : v.resources)
    resources.emplace_back(x.value());
  Value::Array configurations;
  for (const auto &x : v.configurations)
    configurations.emplace_back(Value::Object{
        {"active_configuration_generation",
         Value(static_cast<double>(x.active_configuration_generation.value()))},
        {"active_configuration_id", Value(x.active_configuration_id.value())},
        {"control_domain_id", Value(x.control_domain_id.value())}});
  return Value(Value::Object{{"configurations", Value(std::move(configurations))},
                             {"resources", Value(std::move(resources))}});
}
Value IntentValue(const core::CellAdmissionClaimIntentDTO &v) {
  Value::Object fields{
      {"claim_kind", Value(std::string(core::to_string(v.claim_kind)))},
      {"expected_admission_generation",
       Value(static_cast<double>(v.expected_admission_generation.value()))},
      {"intervention_evidence",
       OptionalValue(v.intervention_evidence, [](const auto &x) {
         return Value(Value::Object{
             {"offer_digest", Value(x.offer_digest.value())},
             {"offer_transaction_id", TransactionIdValue(x.offer_transaction_id)},
             {"offering_owner_role",
              Value(std::string(core::ApplicationRoleText(x.offering_owner_role)))},
             {"parent_program_cycle_claim_generation",
              OptionalValue(x.parent_program_cycle_claim_generation,
                            [](const auto &n) {
                              return Value(static_cast<double>(n.value()));
                            })}});
       })},
      {"owner_role", Value(std::string(core::ApplicationRoleText(v.owner_role)))},
      {"owner_transaction_id", TransactionIdValue(v.owner_transaction_id)},
      {"program_cycle_evidence",
       OptionalValue(v.program_cycle_evidence, [](const auto &x) {
         return Value(Value::Object{
             {"applied_program_revision",
              Value(x.applied_program_revision.value())},
             {"draft_program_revision", Value(x.draft_program_revision.value())}});
       })},
      {"request_key", Value(core::RequestKeyText(v.request_key))},
      {"scope", ScopeValue(v.scope)}};
  if (v.program_node_evidence.has_value()) {
    const auto& x = *v.program_node_evidence;
    fields.emplace_back("program_node_evidence", Value(Value::Object{
        {"program_run_id", Value(static_cast<double>(x.program_run_id.value()))},
        {"parent_program_cycle_claim_generation",
         Value(static_cast<double>(x.parent_program_cycle_claim_generation.value()))},
        {"node_instance_id", Value(x.node_instance_id)},
        {"node_attempt_id", Value(static_cast<double>(x.node_attempt_id.value()))},
        {"owner_api", Value(x.owner_api)},
    }));
  }
  return Value(std::move(fields));
}
Value ClaimValue(const core::CellAdmissionClaimDTO &v) {
  return Value(Value::Object{
      {"accepted_at_ns", ci::nonnegative_int64_value(v.accepted_at_ns)},
      {"acquired_admission_generation",
       Value(static_cast<double>(v.acquired_admission_generation.value()))},
      {"claim_generation",
       Value(static_cast<double>(v.claim_generation.value()))},
      {"intent", IntentValue(v.intent)}});
}
Value ReleaseValue(const core::CellAdmissionClaimReleaseDTO &v) {
  return Value(Value::Object{
      {"acquired_admission_generation",
       Value(static_cast<double>(v.acquired_admission_generation.value()))},
      {"claim_generation",
       Value(static_cast<double>(v.claim_generation.value()))},
      {"owner_role", Value(std::string(core::ApplicationRoleText(v.owner_role)))},
      {"owner_transaction_id", TransactionIdValue(v.owner_transaction_id)},
      {"request_key", Value(core::RequestKeyText(v.request_key))},
      {"settlement",
       Value(Value::Object{
           {"evidence_digest", Value(v.settlement.evidence_digest.value())},
           {"settlement_kind",
            Value(std::string(core::to_string(v.settlement.settlement_kind)))}})}});
}
Value RecoveryReceiptValue(
    const core::CellAdmissionRecoveryReceiptDTO &v) {
  Require(core::ValidateCellAdmissionRecoveryReceipt(v).ok(),
          "cell-admission recovery receipt is invalid");
  Value::Array held;
  for (const auto &claim : v.held_claims)
    held.push_back(ClaimValue(claim));
  return Value(Value::Object{
      {"admission_generation",
       Value(static_cast<double>(v.admission_generation.value()))},
      {"held_claims", Value(std::move(held))},
      {"matched_claim",
       OptionalValue(v.matched_claim,
                     [](const auto &x) { return ClaimValue(x); })},
      {"matched_release",
       OptionalValue(v.matched_release,
                     [](const auto &x) { return ReleaseValue(x); })},
      {"status", Value(std::string(core::to_string(v.status)))}});
}
Value AdmissionValue(const core::AuthoringAdmissionDTO &v) {
  return Value(Value::Object{
      {"admission_generation",
       Value(static_cast<double>(v.admission_generation.value()))},
      {"authoring_allowed", Value(v.authoring_allowed)}});
}
Value ErrorValue(const core::ErrorDTO &v, const std::string_view producer) {
  Value::Object details;
  for (const auto &[key, value] : v.details)
    details.emplace_back(key, Value(value));
  return Value(Value::Object{{"code", Value(v.code)},
                             {"details", Value(std::move(details))},
                             {"message", Value(v.message)},
                             {"producer", Value(std::string(producer))}});
}
bool IsCommand(std::string_view v) {
  return v == "cell_admission_get" ||
         v == "cell_admission_update_readiness" ||
         v == "cell_admission_acquire" || v == "cell_admission_release" ||
         v == "cell_admission_recovery_receipt" ||
         v == cm::kPublishOperatorAlarmAttentionCommand;
}
} // namespace

Value ProgramRunnerLossValue(const core::ProgramRunnerContactLossDTO &loss,
                            const core::ApplicationStartId application_start_id) {
  Require(core::ValidateProgramRunnerContactLoss(loss).ok(),
          "Program Runner loss snapshot is invalid");
  const auto &cycle = loss.established_cycle;
  const auto optional_counter = [](const auto &number) {
    return Value(static_cast<double>(number.value()));
  };
  return Value(Value::Object{
      // The start, once at the top level (contract 1.16.4 rule 2).
      {"application_start_id",
       Value(std::string(core::FormatApplicationStartId(application_start_id).data(), 16U))},
      {"failure_predicate", Value(loss.failure_predicate)},
      {"message", Value(loss.message)},
      {"fault_code", OptionalValue(loss.fault_code,
                                   [](const std::string &code) { return Value(code); })},
      {"established_cycle", Value(Value::Object{
          {"cycle_generation", Value(static_cast<double>(cycle.cycle_generation))},
          {"state", Value(std::string(core::to_string(cycle.state)))},
          {"program_run_id", OptionalValue(cycle.program_run_id, optional_counter)},
          {"cycle_claim_generation", OptionalValue(cycle.cycle_claim_generation, optional_counter)},
          {"terminal_or_settlement_reference", Value(nullptr)},
          {"accepted_reset", Value(nullptr)}})},
  });
}

core::CellAdmissionClaimDTO DecodeCellAdmissionClaim(const link::CellAdmissionClaim &claim) {
  return Claim(claim);
}

cm::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionGetCommand &) {
  return {"cell_admission_get", std::monostate{}};
}
cm::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionAcquireCommand &command) {
  auto intent = Intent(*command.request());
  // A Program Reset claim carries the runner's current cycle status beside
  // its intent (OD-139); no other claim kind carries it.
  const auto *status = command.program_cycle_status();
  const bool reset =
      intent.claim_kind == core::CellAdmissionClaimKindDTO::kProgramReset;
  Require(reset == (status != nullptr),
          "cell-admission DTO has an unknown or missing field");
  if (reset)
    return {"cell_admission_acquire",
            cm::ProgramResetClaimAcquireRequest{std::move(intent), CycleStatus(*status)}};
  return {"cell_admission_acquire", std::move(intent)};
}
cm::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionUpdateReadinessCommand &command) {
  return {"cell_admission_update_readiness", Readiness(*command.request())};
}
cm::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionReleaseCommand &command) {
  return {"cell_admission_release", Release(*command.request())};
}
cm::KernelCellAdmissionRpcPacket
DecodeCellAdmissionBody(const link::CellAdmissionRecoveryReceiptCommand &command) {
  return {"cell_admission_recovery_receipt", RecoveryQuery(*command.request())};
}
cm::KernelCellAdmissionRpcPacket DecodeCellAdmissionBody(
    const link::CellAdmissionPublishOperatorAlarmAttentionCommand &command) {
  return {std::string(cm::kPublishOperatorAlarmAttentionCommand),
          OperatorAlarmAttention(*command.request())};
}

Value CellAdmissionResponseValue(
    std::string_view command,
    const cm::KernelCellAdmissionRpcResponse &response,
    const std::string_view producer) {
  Require(IsCommand(command), "unknown cell-admission response command");
  if (const auto *error = std::get_if<core::ErrorDTO>(&response))
    return Value(Value::Object{
        {"api_version", Value(std::string(kCellAdmissionResponseApiVersion))},
        {"command", Value(std::string(command))},
        {"error", ErrorValue(*error, producer)},
        {"ok", Value(false)}});
  Value::Object result{
      {"api_version", Value(std::string(kCellAdmissionResponseApiVersion))},
      {"command", Value(std::string(command))},
      {"ok", Value(true)}};
  if (const auto *claim = std::get_if<core::CellAdmissionClaimDTO>(&response))
    result.emplace_back("claim", ClaimValue(*claim));
  else if (const auto *receipt =
               std::get_if<core::CellAdmissionRecoveryReceiptDTO>(&response))
    result.emplace_back("recovery_receipt",
                        RecoveryReceiptValue(*receipt));
  else if (const auto *attention =
               std::get_if<core::OperatorAlarmAttentionAcceptedDTO>(&response))
    result.emplace_back(
        "operator_alarm_attention",
        Value(Value::Object{
            {"generation",
             Value(static_cast<double>(attention->generation))}}));
  else
    result.emplace_back(
        "authoring_admission",
        AdmissionValue(std::get<core::AuthoringAdmissionDTO>(response)));
  return Value(std::move(result));
}

namespace {

using Fbb = flatbuffers::FlatBufferBuilder;
template <class T> using Offset = flatbuffers::Offset<T>;

// A core token as the schema enum of the same name (the JSON form wrote the
// token; the schema's enum names are those tokens, values contiguous from 0).
template <class E>
E LinkEnum(const char *const *names, const std::string_view token, const char *what) {
  for (std::size_t i = 0U; names[i] != nullptr; ++i)
    if (token == names[i]) return static_cast<E>(i);
  Fail(what);
}
link::ApplicationRole LinkRole(const core::ApplicationRole role) {
  return LinkEnum<link::ApplicationRole>(link::EnumNamesApplicationRole(), core::ApplicationRoleText(role),
                                         "cell-admission owner role has no schema name");
}
flatbuffers::Optional<std::uint64_t>
TransactionNumber(const std::optional<core::CellAdmissionOwnerTransactionId> &v) {
  return v ? flatbuffers::Optional<std::uint64_t>(core::CellAdmissionOwnerTransactionNumber(*v)) : flatbuffers::nullopt;
}
Offset<link::CellAdmissionScope> WriteScope(Fbb &fbb, const core::CellAdmissionScopeDTO &v) {
  std::vector<Offset<link::ActiveConfigurationReference>> configurations;
  configurations.reserve(v.configurations.size());
  for (const auto &x : v.configurations) {
    const auto id = fbb.CreateString(x.active_configuration_id.value());
    const auto domain = fbb.CreateString(x.control_domain_id.value());
    configurations.push_back(
        link::CreateActiveConfigurationReference(fbb, x.active_configuration_generation.value(), id, domain));
  }
  const auto configuration_vector = fbb.CreateVector(configurations);
  std::vector<Offset<flatbuffers::String>> resources;
  resources.reserve(v.resources.size());
  for (const auto &x : v.resources) resources.push_back(fbb.CreateString(x.value()));
  const auto resource_vector = fbb.CreateVector(resources);
  return link::CreateCellAdmissionScope(fbb, configuration_vector, resource_vector);
}
Offset<link::CellAdmissionClaimIntent> WriteIntent(Fbb &fbb, const core::CellAdmissionClaimIntentDTO &v) {
  Offset<link::CellAdmissionInterventionEvidence> intervention;
  if (v.intervention_evidence) {
    const auto &x = *v.intervention_evidence;
    const auto digest = fbb.CreateString(x.offer_digest.value());
    intervention = link::CreateCellAdmissionInterventionEvidence(
        fbb, digest, TransactionNumber(x.offer_transaction_id), LinkRole(x.offering_owner_role),
        x.parent_program_cycle_claim_generation
            ? flatbuffers::Optional<std::uint64_t>(x.parent_program_cycle_claim_generation->value())
            : flatbuffers::nullopt);
  }
  Offset<link::CellAdmissionProgramCycleEvidence> cycle;
  if (v.program_cycle_evidence) {
    const auto applied = fbb.CreateString(v.program_cycle_evidence->applied_program_revision.value());
    const auto draft = fbb.CreateString(v.program_cycle_evidence->draft_program_revision.value());
    cycle = link::CreateCellAdmissionProgramCycleEvidence(fbb, applied, draft);
  }
  Offset<link::CellAdmissionProgramNodeEvidence> node;
  if (v.program_node_evidence) {
    const auto &x = *v.program_node_evidence;
    const auto instance = fbb.CreateString(x.node_instance_id);
    const auto api = fbb.CreateString(x.owner_api);
    node = link::CreateCellAdmissionProgramNodeEvidence(fbb, x.program_run_id.value(),
                                                        x.parent_program_cycle_claim_generation.value(), instance,
                                                        x.node_attempt_id.value(), api);
  }
  const auto request_key = fbb.CreateString(core::RequestKeyText(v.request_key));
  const auto scope = WriteScope(fbb, v.scope);
  return link::CreateCellAdmissionClaimIntent(
      fbb,
      LinkEnum<link::CellAdmissionClaimKind>(link::EnumNamesCellAdmissionClaimKind(), core::to_string(v.claim_kind),
                                             "cell-admission claim kind has no schema name"),
      v.expected_admission_generation.value(), intervention, LinkRole(v.owner_role),
      TransactionNumber(v.owner_transaction_id), cycle, request_key, scope, node);
}
Offset<link::CellAdmissionClaim> WriteClaim(Fbb &fbb, const core::CellAdmissionClaimDTO &v) {
  const auto intent = WriteIntent(fbb, v.intent);
  return link::CreateCellAdmissionClaim(fbb, v.accepted_at_ns, v.acquired_admission_generation.value(),
                                        v.claim_generation.value(), intent);
}
Offset<link::CellAdmissionClaimRelease> WriteRelease(Fbb &fbb, const core::CellAdmissionClaimReleaseDTO &v) {
  const auto request_key = fbb.CreateString(core::RequestKeyText(v.request_key));
  const auto digest = fbb.CreateString(v.settlement.evidence_digest.value());
  const auto settlement = link::CreateCellAdmissionSettlement(
      fbb, digest,
      LinkEnum<link::CellAdmissionSettlementKind>(link::EnumNamesCellAdmissionSettlementKind(),
                                                  core::to_string(v.settlement.settlement_kind),
                                                  "cell-admission settlement kind has no schema name"));
  return link::CreateCellAdmissionClaimRelease(fbb, LinkRole(v.owner_role), TransactionNumber(v.owner_transaction_id),
                                               request_key, v.acquired_admission_generation.value(),
                                               v.claim_generation.value(), settlement);
}
Offset<link::CellAdmissionRecoveryReceipt> WriteRecoveryReceipt(Fbb &fbb,
                                                               const core::CellAdmissionRecoveryReceiptDTO &v) {
  Require(core::ValidateCellAdmissionRecoveryReceipt(v).ok(), "cell-admission recovery receipt is invalid");
  std::vector<Offset<link::CellAdmissionClaim>> held;
  held.reserve(v.held_claims.size());
  for (const auto &claim : v.held_claims) held.push_back(WriteClaim(fbb, claim));
  const auto held_vector = fbb.CreateVector(held);
  const auto matched_claim = v.matched_claim ? WriteClaim(fbb, *v.matched_claim) : Offset<link::CellAdmissionClaim>();
  const auto matched_release =
      v.matched_release ? WriteRelease(fbb, *v.matched_release) : Offset<link::CellAdmissionClaimRelease>();
  return link::CreateCellAdmissionRecoveryReceipt(
      fbb, v.admission_generation.value(), held_vector, matched_claim, matched_release,
      LinkEnum<link::CellAdmissionRecoveryReceiptStatus>(link::EnumNamesCellAdmissionRecoveryReceiptStatus(),
                                                         core::to_string(v.status),
                                                         "cell-admission recovery status has no schema name"));
}

} // namespace

link::RefusedCommand CellAdmissionRefusedCommand(const std::string_view command) {
  Require(IsCommand(command), "unknown cell-admission response command");
  return LinkEnum<link::RefusedCommand>(link::EnumNamesRefusedCommand(), command,
                                        "unknown cell-admission response command");
}

host_detail::ReplyOutcome CellAdmissionReply(Fbb &fbb, const std::string_view command,
                                             const cm::KernelCellAdmissionRpcResponse &response,
                                             const std::string_view producer) {
  const auto refused = CellAdmissionRefusedCommand(command);
  if (const auto *error = std::get_if<core::ErrorDTO>(&response)) {
    host_detail::ReplyRefusal refusal;
    refusal.error = *error;
    refusal.producer = producer;
    refusal.refused_command = refused;
    return refusal;
  }
  if (const auto *claim = std::get_if<core::CellAdmissionClaimDTO>(&response))
    return host_detail::Ok(link::Reply::cell_admission_acquire,
                           link::CreateCellAdmissionAcquireReply(fbb, WriteClaim(fbb, *claim)));
  if (const auto *receipt = std::get_if<core::CellAdmissionRecoveryReceiptDTO>(&response))
    return host_detail::Ok(link::Reply::cell_admission_recovery_receipt,
                           link::CreateCellAdmissionRecoveryReceiptReply(fbb, WriteRecoveryReceipt(fbb, *receipt)));
  if (const auto *attention = std::get_if<core::OperatorAlarmAttentionAcceptedDTO>(&response))
    return host_detail::Ok(
        link::Reply::cell_admission_publish_operator_alarm_attention,
        link::CreateCellAdmissionPublishOperatorAlarmAttentionReply(
            fbb, link::CreateOperatorAlarmAttentionAccepted(fbb, attention->generation)));
  const auto &admission = std::get<core::AuthoringAdmissionDTO>(response);
  const auto value =
      link::CreateAuthoringAdmission(fbb, admission.admission_generation.value(), admission.authoring_allowed);
  switch (refused) {
  case link::RefusedCommand::cell_admission_get:
    return host_detail::Ok(link::Reply::cell_admission_get, link::CreateCellAdmissionGetReply(fbb, value));
  case link::RefusedCommand::cell_admission_update_readiness:
    return host_detail::Ok(link::Reply::cell_admission_update_readiness,
                           link::CreateCellAdmissionUpdateReadinessReply(fbb, value));
  case link::RefusedCommand::cell_admission_release:
    return host_detail::Ok(link::Reply::cell_admission_release, link::CreateCellAdmissionReleaseReply(fbb, value));
  default:
    break;
  }
  Fail("cell-admission answer has the wrong value for its command");
}

} // namespace manyforge::roboplan_backend::detail
