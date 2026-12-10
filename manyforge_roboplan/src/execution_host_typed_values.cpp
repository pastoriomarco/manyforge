#include "execution_host_typed_values.hpp"

#include <manyforge_core/execution_interrupt_support.hpp>
#include <manyforge_core/types/execution_status.hpp>
#include <manyforge_core/types/io_motion_rule.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_core/types/stop_event.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <variant>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::typed_values {

namespace sj = link::schema_json;
using content_identity::CanonicalValue;

int EnumIndexOf(const std::string_view enum_name) { return sj::EnumIndex(enum_name); }

std::int64_t EnumValueAt(const int enum_index, const std::string_view token) {
  const auto &desc = sj::EnumAt(enum_index);
  for (std::size_t i = 0U; i < desc.count; ++i)
    if (token == desc.values[i].json)
      return desc.values[i].value;
  throw std::logic_error(std::string("schema enum ") + desc.name + " has no value \"" + std::string(token) + "\"");
}

namespace {

using Fbb = flatbuffers::FlatBufferBuilder;

/// The offsets of a vector of tables being written: one stack per thread
/// (nested vectors push above their parent's entries and pop back), kept from
/// one reply to the next.
std::vector<flatbuffers::Offset<void>> &OffsetStack() {
  thread_local std::vector<flatbuffers::Offset<void>> stack;
  return stack;
}

/// A vector of `count` tables, each written by `write(i)`.
template <class T, class F>
flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<T>>> TableVector(Fbb &fbb, const std::size_t count,
                                                                             F &&write) {
  auto &stack = OffsetStack();
  const std::size_t base = stack.size();
  for (std::size_t i = 0U; i < count; ++i)
    stack.push_back(flatbuffers::Offset<void>(write(i).o));
  const auto vector =
      fbb.CreateVector(reinterpret_cast<const flatbuffers::Offset<T> *>(stack.data() + base), count);
  stack.resize(base);
  return vector;
}

/// A vector of `count` strings, each `text(i)`.
template <class F>
flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>> StringVector(
    Fbb &fbb, const std::size_t count, F &&text) {
  return TableVector<flatbuffers::String>(fbb, count, [&](const std::size_t i) { return fbb.CreateString(text(i)); });
}

template <class T>
flatbuffers::Optional<T> Opt(const std::optional<T> &value) {
  return value ? flatbuffers::Optional<T>(*value) : flatbuffers::nullopt;
}

std::uint64_t U64(const std::int64_t value) { return static_cast<std::uint64_t>(value < 0 ? 0 : value); }

/// `text` cut to at most `limit` bytes at a UTF-8 character boundary.
std::string_view Cut(const std::string_view text, const std::size_t limit, bool &cut) noexcept {
  if (text.size() <= limit)
    return text;
  cut = true;
  std::size_t end = limit;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
    --end;
  return text.substr(0U, end);
}

// error_details.fbs / execution_error_details.fbs capacities: code and
// producer "identity", message "message"; a rest entry's key "identity", its
// value "text", at most 64 entries.
constexpr std::size_t kIdentityBytes = static_cast<std::size_t>(link::TextCapacity::identity);
constexpr std::size_t kTextBytes = static_cast<std::size_t>(link::TextCapacity::text);
constexpr std::size_t kMessageBytes = static_cast<std::size_t>(link::TextCapacity::message);
constexpr std::size_t kRestEntries = 64U;

/// The error's canonical form (ErrorValue / ErrorValue(error, producer)).
CanonicalValue ErrorJson(const core::ErrorDTO &error, const std::optional<std::string_view> producer) {
  CanonicalValue::Object details;
  details.reserve(error.details.size());
  for (const auto &[key, value] : error.details)
    details.emplace_back(key, CanonicalValue(value));
  CanonicalValue::Object object{
      {"code", CanonicalValue(error.code)},
      {"details", CanonicalValue(std::move(details))},
      {"message", CanonicalValue(error.message)},
  };
  if (producer)
    object.emplace_back("producer", CanonicalValue(std::string(*producer)));
  return CanonicalValue(std::move(object));
}

/// Whether the generated reader writes `json` as table `table` (tried in a
/// scratch builder, so a refusal leaves the caller's builder untouched).
bool ReaderAccepts(const int table, const CanonicalValue &json) {
  thread_local Fbb scratch(1024U);
  scratch.Clear();
  try {
    static_cast<void>(sj::FromCanonicalValue(scratch, table, json));
    return true;
  } catch (const sj::SchemaJsonError &) {
    return false;
  }
}

/// Every details member as a text rest entry, each cut to its capacity, at
/// most kRestEntries (the fallback arm of both unions).
flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ExecutionErrorDetailEntry>>>
RestEntries(Fbb &fbb, const core::ErrorDTO &error, bool &cut) {
  if (error.details.empty())
    return 0;
  if (error.details.size() > kRestEntries)
    cut = true;
  const std::size_t count = std::min(error.details.size(), kRestEntries);
  auto entry = error.details.begin();
  return TableVector<link::ExecutionErrorDetailEntry>(fbb, count, [&](std::size_t) {
    const auto &[key, value] = *entry++;
    const auto key_offset = fbb.CreateString(Cut(key, kIdentityBytes, cut));
    const auto value_offset = fbb.CreateString(Cut(value, kTextBytes, cut));
    return link::CreateExecutionErrorDetailEntry(fbb, key_offset, value_offset);
  });
}

/// OD-511 (a): a rule row's, sample's, evaluation's or source loss's error,
/// its code and reason only (shared.fbs ErrorCodeReason); the whole error
/// stays once in the participant's terminal_error / terminal_fact.error.
flatbuffers::Offset<link::ErrorCodeReason> WriteErrorCodeReason(Fbb &fbb, const core::ErrorDTO &error) {
  bool cut = false;
  const auto code = fbb.CreateString(Cut(error.code, kIdentityBytes, cut));
  const auto found = error.details.find("reason");
  const auto reason = found == error.details.end() ? flatbuffers::Offset<flatbuffers::String>()
                                                   : fbb.CreateString(Cut(found->second, kTextBytes, cut));
  return link::CreateErrorCodeReason(fbb, code, reason);
}

flatbuffers::Offset<link::NodeAddress> WriteNodeAddress(Fbb &fbb, const core::ProgramNodeExecutionScopeDTO &scope) {
  return link::CreateNodeAddress(fbb, scope.node_attempt_id.value(), fbb.CreateString(scope.node_instance_id.value()));
}

link::StopKind StopKindOf(const core::StopKind kind) {
  return EnumOf<link::StopKind>("StopKind", core::to_string(kind));
}

flatbuffers::Offset<link::ParticipantStopObservation>
WriteParticipantStop(Fbb &fbb, const core::ParticipantStopObservationDTO &stop) {
  const auto plan_digest = stop.plan_digest ? fbb.CreateString(stop.plan_digest->value())
                                            : flatbuffers::Offset<flatbuffers::String>();
  const auto stage_id = stop.containing_stage_id ? fbb.CreateString(stop.containing_stage_id->value())
                                                 : flatbuffers::Offset<flatbuffers::String>();
  return link::CreateParticipantStopObservation(
      fbb, EnumOf<link::StopPhase>("StopPhase", core::to_string(stop.phase)), stop.attempt,
      stop.stop_event_id.value(), EnumOf<link::StopMode>("StopMode", core::to_string(stop.mode)),
      EnumOf<link::StopAttributionClass>("StopAttributionClass", core::to_string(stop.attribution_class)),
      plan_digest, stage_id,
      stop.containing_stage_index ? flatbuffers::Optional<std::uint64_t>(*stop.containing_stage_index)
                                  : flatbuffers::nullopt,
      stop.escalated);
}

std::string_view OperationStateToken(const core::OperationStateKind state) {
  switch (state) {
  case core::OperationStateKind::kQueued: return "queued";
  case core::OperationStateKind::kResolving: return "resolving";
  case core::OperationStateKind::kPlanning: return "planning";
  case core::OperationStateKind::kValidating: return "validating";
  case core::OperationStateKind::kPrepared: return "prepared";
  case core::OperationStateKind::kDispatching: return "dispatching";
  case core::OperationStateKind::kExecuting: return "executing";
  case core::OperationStateKind::kStopping: return "stopping";
  case core::OperationStateKind::kCompleted: return "completed";
  case core::OperationStateKind::kStopped: return "stopped";
  case core::OperationStateKind::kFailed: return "failed";
  case core::OperationStateKind::kInterrupted: return "interrupted";
  case core::OperationStateKind::kInterventionRequired: return "intervention_required";
  case core::OperationStateKind::kCancelledPreDispatch: return "cancelled_pre_dispatch";
  }
  return "unknown";
}

link::OperationStateName StateNameOf(const core::OperationStateKind state) {
  return EnumOf<link::OperationStateName>("OperationStateName", OperationStateToken(state));
}

// --- I/O rule outcome rows (shared.fbs IoRuleOutcome; OD-498 (a) G3-4): the
//     Kernel's rows written typed, member for member as core
//     io_rule_outcome_codec.cpp (IRO) writes them (decimal texts as there). ---

flatbuffers::Offset<flatbuffers::String> Decimal(Fbb &fbb, const std::uint64_t value) {
  return fbb.CreateString(std::to_string(value));
}

flatbuffers::Offset<flatbuffers::String> TimeText(Fbb &fbb, const core::TimePoint value) {
  return Decimal(fbb, static_cast<std::uint64_t>(value));  // IRO `time`: never negative
}

/// IRO `registration_value`: outcome rows are operation-scoped (IRO:644-645).
flatbuffers::Offset<link::IoRuleRegistration> WriteIoRuleRegistration(Fbb &fbb,
                                                                       const core::IoRuleRegistrationDTO &registration) {
  const auto &scope = std::get<core::IoOperationRuleScopeDTO>(registration.scope);
  const auto target = fbb.CreateString(scope.command_target_id.value());
  const auto component = fbb.CreateString(scope.controllable_component_id.value());
  const auto goal = link::CreateControllerGoalId(fbb, scope.controller_goal_id.generation,
                                                 scope.controller_goal_id.operation_id.value(),
                                                 scope.controller_goal_id.ordinal);
  const auto interrupt_scope = fbb.CreateString(scope.motion_interrupt_scope_id.value());
  const auto participant = link::CreateOperationParticipantId(fbb, scope.participant_id.operation_id.value(),
                                                              scope.participant_id.ordinal);
  const auto preparation = Decimal(fbb, scope.preparation_id);
  const auto digest = fbb.CreateString(scope.prepared_contract_digest.value());
  link::IoRuleRegistrationScopeBuilder scoped(fbb);
  scoped.add_command_target_id(target);
  scoped.add_controllable_component_id(component);
  scoped.add_controller_goal_id(goal);
  scoped.add_kind(link::IoRuleRegistrationScopeKind::operation);
  scoped.add_motion_interrupt_scope_id(interrupt_scope);
  scoped.add_operation_id(static_cast<std::int64_t>(scope.operation_id.value()));
  scoped.add_operation_revision(static_cast<std::int64_t>(scope.operation_revision.value()));
  scoped.add_participant_id(participant);
  scoped.add_preparation_id(preparation);
  scoped.add_prepared_contract_digest(digest);
  const auto scope_offset = scoped.Finish();
  const auto generation = Decimal(fbb, registration.catalog_generation);
  const auto policy = fbb.CreateString(registration.policy_id.value());
  const auto id = Decimal(fbb, registration.registration_id);
  link::IoRuleRegistrationBuilder builder(fbb);
  builder.add_catalog_generation(generation);
  builder.add_policy_id(policy);
  builder.add_registration_id(id);
  builder.add_scope(scope_offset);
  return builder.Finish();
}

link::IoSignalSampleValidity ValidityOf(const core::IoSampleValidity validity) {
  switch (validity) {
    case core::IoSampleValidity::kValid: return link::IoSignalSampleValidity::valid;
    case core::IoSampleValidity::kInvalid: return link::IoSignalSampleValidity::invalid;
    case core::IoSampleValidity::kUnavailable: return link::IoSignalSampleValidity::unavailable;
  }
  throw std::invalid_argument("invalid sample validity");  // IRO `sample_value`
}

/// IRO `sample_value`.
flatbuffers::Offset<link::IoSignalSample> WriteIoSignalSample(Fbb &fbb, const core::IoSignalSampleDTO &sample) {
  const auto &publication = sample.publication;
  const auto component = fbb.CreateString(publication.signal_id.controllable_component_id.value());
  const auto error = publication.error ? WriteErrorCodeReason(fbb, *publication.error)
                                       : flatbuffers::Offset<link::ErrorCodeReason>();
  const auto received = TimeText(fbb, sample.received_at_ns);
  const auto name = fbb.CreateString(publication.signal_id.name);
  const auto epoch = fbb.CreateString(publication.incarnation.value());
  const auto source = fbb.CreateString(publication.source_id.value());
  const auto sequence = Decimal(fbb, publication.source_sequence);
  link::IoSignalSampleBuilder builder(fbb);
  builder.add_controllable_component_id(component);
  if (!error.IsNull())
    builder.add_error(error);
  builder.add_received_at_ns(received);
  builder.add_signal_name(name);
  builder.add_source_epoch(epoch);
  builder.add_source_id(source);
  builder.add_source_sequence(sequence);
  builder.add_validity(ValidityOf(publication.validity));
  if (publication.value)
    builder.add_value(*publication.value);
  return builder.Finish();
}

/// IRO `bb_scope_value`.
flatbuffers::Offset<link::IoBlackboardScope> WriteIoBlackboardScope(Fbb &fbb,
                                                                    const core::IoProgramBlackboardScopeDTO &scope) {
  const auto binding = fbb.CreateString(scope.program_binding_id.value());
  link::IoBlackboardScopeBuilder builder(fbb);
  builder.add_active_publication_generation(static_cast<std::int64_t>(scope.active_publication_generation.value()));
  if (scope.claim_generation)
    builder.add_claim_generation(static_cast<std::int64_t>(scope.claim_generation->value()));
  builder.add_cycle_generation(static_cast<std::int64_t>(scope.cycle_generation));
  builder.add_program_binding_id(binding);
  if (scope.program_run_id)
    builder.add_program_run_id(static_cast<std::int64_t>(scope.program_run_id->value()));
  return builder.Finish();
}

/// IRO `bb_trip_value` / `bb_value` (a matched key always holds a value).
flatbuffers::Offset<link::IoRuleTripBlackboard> WriteIoRuleTripBlackboard(
    Fbb &fbb, const core::IoBlackboardTripEvidenceDTO &blackboard) {
  const auto values = TableVector<link::IoRuleTripBlackboardValuesItem>(
      fbb, blackboard.values.size(), [&](const std::size_t i) {
        const core::IoBlackboardValueDTO &value = *blackboard.values[i];
        const auto name = fbb.CreateString(value.name);
        using Arm = link::IoRuleTripBlackboardValuesItemValue;
        using Type = link::IoRuleTripBlackboardValuesItemValueType;
        Arm arm = Arm::NONE;
        Type type = Type::v_bool;
        flatbuffers::Offset<void> written;
        std::visit(
            [&](const auto &scalar) {
              using T = std::decay_t<decltype(scalar)>;
              if constexpr (std::is_same_v<T, bool>) {
                arm = Arm::v_bool;
                type = Type::v_bool;
                written = link::CreateBoolValue(fbb, scalar).Union();
              } else if constexpr (std::is_same_v<T, std::int64_t>) {
                arm = Arm::int64;
                type = Type::int64;
                written = link::CreateIoRuleBlackboardDecimal(fbb, fbb.CreateString(std::to_string(scalar))).Union();
              } else if constexpr (std::is_same_v<T, double>) {
                arm = Arm::float64;
                type = Type::float64;
                written = link::CreateFloat64Value(fbb, scalar).Union();
              } else {
                arm = Arm::v_string;
                type = Type::v_string;
                written = link::CreateIoRuleBlackboardText(fbb, fbb.CreateString(scalar)).Union();
              }
            },
            *value.value);
        link::IoRuleTripBlackboardValuesItemBuilder item(fbb);
        item.add_name(name);
        item.add_value_value_type(arm);
        item.add_value_value(written);
        item.add_value_type(type);
        return item.Finish();
      });
  const auto sequence = Decimal(fbb, blackboard.message_sequence);
  const auto received = TimeText(fbb, blackboard.trusted_received_at_ns);
  const auto scope = WriteIoBlackboardScope(fbb, blackboard.scope);
  const auto epoch = fbb.CreateString(blackboard.incarnation.value());
  const auto source = fbb.CreateString(blackboard.source_id.value());
  link::IoRuleTripBlackboardBuilder builder(fbb);
  builder.add_message_sequence(sequence);
  builder.add_received_at_ns(received);
  builder.add_scope(scope);
  builder.add_source_epoch(epoch);
  builder.add_source_id(source);
  builder.add_values(values);
  return builder.Finish();
}

/// IRO `trip_value`.
flatbuffers::Offset<link::IoRuleTrip> WriteIoRuleTrip(Fbb &fbb, const core::IoRuleTripEvidenceDTO &trip) {
  const auto blackboard = trip.blackboard ? WriteIoRuleTripBlackboard(fbb, *trip.blackboard)
                                          : flatbuffers::Offset<link::IoRuleTripBlackboard>();
  const auto evaluated = TimeText(fbb, trip.evaluated_at_ns);
  const auto samples = TableVector<link::IoSignalSample>(
      fbb, trip.matched_samples.size(), [&](const std::size_t i) { return WriteIoSignalSample(fbb, trip.matched_samples[i]); });
  const auto registration = WriteIoRuleRegistration(fbb, trip.registration);
  const auto cursors = TableVector<link::IoSourceCursor>(
      fbb, trip.source_cursors.size(), [&](const std::size_t i) { return WriteIoSourceCursor(fbb, trip.source_cursors[i]); });
  flatbuffers::Offset<link::RuleTriggeringAcquisition> acquisition;
  if (trip.triggering_acquisition) {
    const auto &key = *trip.triggering_acquisition;
    const auto source = fbb.CreateString(key.source_id.value());
    const auto epoch = fbb.CreateString(key.incarnation.value());
    const auto sequence = Decimal(fbb, key.source_sequence);
    const auto cursor = WriteIoSourceCursor(fbb, key.source_cursor);
    acquisition = link::CreateRuleTriggeringAcquisition(fbb, source, epoch, sequence, cursor);
  }
  link::IoRuleTripBuilder builder(fbb);
  if (!blackboard.IsNull())
    builder.add_blackboard(blackboard);
  builder.add_evaluated_at_ns(evaluated);
  builder.add_matched_samples(samples);
  builder.add_registration(registration);
  builder.add_source_cursors(cursors);
  if (!acquisition.IsNull())
    builder.add_triggering_acquisition(acquisition);
  return builder.Finish();
}

link::IoRuleSourceLossKind LossKindOf(const core::IoRuleSourceFailureKind kind) {
  switch (kind) {
    case core::IoRuleSourceFailureKind::kContinuityLoss: return link::IoRuleSourceLossKind::continuity_loss;
    case core::IoRuleSourceFailureKind::kMissing: return link::IoRuleSourceLossKind::missing;
    case core::IoRuleSourceFailureKind::kStale: return link::IoRuleSourceLossKind::stale;
    case core::IoRuleSourceFailureKind::kInvalid: return link::IoRuleSourceLossKind::invalid;
    case core::IoRuleSourceFailureKind::kUnavailable: return link::IoRuleSourceLossKind::unavailable;
  }
  throw std::invalid_argument("unknown source failure kind");  // IRO `failure_name`
}

link::IoRuleSourceLossSourceLossReason LossReasonOf(const core::IoSourceLossReason reason) {
  using R = link::IoRuleSourceLossSourceLossReason;
  switch (reason) {
    case core::IoSourceLossReason::kSequenceGap: return R::sequence_gap;
    case core::IoSourceLossReason::kDisconnected: return R::disconnected;
    case core::IoSourceLossReason::kIncarnationChanged: return R::incarnation_changed;
    case core::IoSourceLossReason::kIngressOverflow: return R::ingress_overflow;
    case core::IoSourceLossReason::kIngressLoss: return R::ingress_loss;
    case core::IoSourceLossReason::kSenderDeclaredLost: return R::sender_declared_lost;
  }
  throw std::invalid_argument("unknown source loss reason");  // IRO `loss_name`
}

/// IRO `source_loss_value` / `barrier_value`.
flatbuffers::Offset<link::IoRuleSourceLossSourceLoss> WriteIoSourceLoss(Fbb &fbb, const core::IoSourceLossDTO &loss) {
  const auto error = loss.error ? WriteErrorCodeReason(fbb, *loss.error) : flatbuffers::Offset<link::ErrorCodeReason>();
  const auto first = loss.first_lost_source_sequence ? Decimal(fbb, *loss.first_lost_source_sequence)
                                                     : flatbuffers::Offset<flatbuffers::String>();
  flatbuffers::Offset<link::IoRuleSourceLossSourceLossIngressBarrier> barrier;
  if (loss.ingress_barrier) {
    const auto &b = *loss.ingress_barrier;
    const auto after = Decimal(fbb, b.after_ingress_source_sequence);
    const auto first_received = TimeText(fbb, b.first_received_at_ns);
    const auto last_received = TimeText(fbb, b.last_received_at_ns);
    const auto reported = b.middleware_reported_lost_messages ? Decimal(fbb, *b.middleware_reported_lost_messages)
                                                              : flatbuffers::Offset<flatbuffers::String>();
    const auto epoch = fbb.CreateString(b.incarnation.value());
    const auto source = fbb.CreateString(b.source_id.value());
    link::IoRuleSourceLossSourceLossIngressBarrierBuilder builder(fbb);
    builder.add_after_ingress_source_sequence(after);
    builder.add_coalesced(b.coalesced);
    builder.add_disconnected(b.disconnected);
    builder.add_first_received_at_ns(first_received);
    builder.add_host_ingress_rejected(b.host_ingress_rejected);
    builder.add_last_received_at_ns(last_received);
    builder.add_middleware_message_lost(b.middleware_message_lost);
    if (!reported.IsNull())
      builder.add_middleware_reported_lost_messages(reported);
    builder.add_sequence_exhausted(b.sequence_exhausted);
    builder.add_source_epoch(epoch);
    builder.add_source_id(source);
    barrier = builder.Finish();
  }
  const auto last_accepted = Decimal(fbb, loss.last_accepted_source_sequence);
  const auto last = loss.last_lost_source_sequence ? Decimal(fbb, *loss.last_lost_source_sequence)
                                                   : flatbuffers::Offset<flatbuffers::String>();
  link::IoRuleSourceLossSourceLossBuilder builder(fbb);
  if (!error.IsNull())
    builder.add_error(error);
  if (!first.IsNull())
    builder.add_first_lost_source_sequence(first);
  if (!barrier.IsNull())
    builder.add_ingress_barrier(barrier);
  builder.add_last_accepted_source_sequence(last_accepted);
  if (!last.IsNull())
    builder.add_last_lost_source_sequence(last);
  builder.add_reason(LossReasonOf(loss.reason));
  return builder.Finish();
}

/// IRO `loss_value`.
flatbuffers::Offset<link::IoRuleSourceLoss> WriteIoRuleSourceLoss(Fbb &fbb,
                                                                  const core::IoRuleSourceLossEvidenceDTO &loss) {
  flatbuffers::Offset<link::IoRuleSourceLossBlackboard> blackboard;
  if (loss.blackboard) {
    const auto &b = *loss.blackboard;
    const auto sequence = Decimal(fbb, b.last_accepted_message_sequence);
    const auto scope = WriteIoBlackboardScope(fbb, b.scope);
    const auto epoch = fbb.CreateString(b.incarnation.value());
    const auto source = fbb.CreateString(b.source_id.value());
    const auto key = b.unavailable_key ? fbb.CreateString(*b.unavailable_key) : flatbuffers::Offset<flatbuffers::String>();
    link::IoRuleSourceLossBlackboardBuilder builder(fbb);
    builder.add_last_accepted_message_sequence(sequence);
    builder.add_scope(scope);
    builder.add_source_epoch(epoch);
    builder.add_source_id(source);
    if (!key.IsNull())
      builder.add_unavailable_key(key);
    blackboard = builder.Finish();
  }
  const auto cursor = WriteIoSourceCursor(fbb, loss.cursor);
  const auto evaluated = TimeText(fbb, loss.evaluated_at_ns);
  const auto registration = WriteIoRuleRegistration(fbb, loss.registration);
  const auto sample = loss.sample ? WriteIoSignalSample(fbb, *loss.sample) : flatbuffers::Offset<link::IoSignalSample>();
  const auto epoch = fbb.CreateString(loss.incarnation.value());
  const auto source = fbb.CreateString(loss.source_id.value());
  const auto source_loss = loss.source_loss ? WriteIoSourceLoss(fbb, *loss.source_loss)
                                            : flatbuffers::Offset<link::IoRuleSourceLossSourceLoss>();
  link::IoRuleSourceLossBuilder builder(fbb);
  if (!blackboard.IsNull())
    builder.add_blackboard(blackboard);
  builder.add_cursor(cursor);
  builder.add_evaluated_at_ns(evaluated);
  builder.add_kind(LossKindOf(loss.kind));
  builder.add_registration(registration);
  if (!sample.IsNull())
    builder.add_sample(sample);
  builder.add_source_epoch(epoch);
  builder.add_source_id(source);
  if (!source_loss.IsNull())
    builder.add_source_loss(source_loss);
  return builder.Finish();
}

link::IoRuleOutcomeTerminalCause TerminalCauseOf(const core::MotionExecutionTerminalCause cause) {
  using C = link::IoRuleOutcomeTerminalCause;
  switch (cause) {
    case core::MotionExecutionTerminalCause::kSignalTrip: return C::signal_trip;
    case core::MotionExecutionTerminalCause::kNoSignalTrip: return C::no_signal_trip;
    case core::MotionExecutionTerminalCause::kStopped: return C::stopped;
    case core::MotionExecutionTerminalCause::kFailed: return C::failed;
    case core::MotionExecutionTerminalCause::kInterruptedFault: return C::interrupted_fault;
    default: break;
  }
  throw std::invalid_argument("unsupported rule terminal cause");  // IRO `cause`
}

link::IoRuleOutcomeArbitrationDisposition DispositionOf(const core::IoRuleArbitrationDispositionDTO disposition) {
  using D = link::IoRuleOutcomeArbitrationDisposition;
  switch (disposition) {
    case core::IoRuleArbitrationDispositionDTO::kActive: return D::active;
    case core::IoRuleArbitrationDispositionDTO::kQueued: return D::queued;
    case core::IoRuleArbitrationDispositionDTO::kSuppressedByActiveMask: return D::suppressed_by_active_mask;
    case core::IoRuleArbitrationDispositionDTO::kSuperseded: return D::superseded;
  }
  throw std::invalid_argument("unknown arbitration disposition");  // IRO `arbitration`
}

/// IRO `outcome_value`.
flatbuffers::Offset<link::IoRuleOutcome> WriteIoRuleOutcome(Fbb &fbb, const core::IoMotionRuleOutcomeDTO &outcome) {
  const auto &evidence = outcome.evidence;
  const auto evaluation_error = evidence.evaluation_error ? WriteErrorCodeReason(fbb, *evidence.evaluation_error)
                                                          : flatbuffers::Offset<link::ErrorCodeReason>();
  const auto losses = TableVector<link::IoRuleSourceLoss>(
      fbb, evidence.source_losses.size(),
      [&](const std::size_t i) { return WriteIoRuleSourceLoss(fbb, evidence.source_losses[i]); });
  const auto trip = evidence.trip ? WriteIoRuleTrip(fbb, *evidence.trip) : flatbuffers::Offset<link::IoRuleTrip>();
  link::IoRuleOutcomeEvidenceBuilder evidence_builder(fbb);
  if (!evaluation_error.IsNull())
    evidence_builder.add_evaluation_error(evaluation_error);
  evidence_builder.add_source_losses(losses);
  evidence_builder.add_state(evidence.state == core::IoRuleRegistrationState::kArmed
                                 ? link::IoRuleOutcomeEvidenceState::armed
                                 : link::IoRuleOutcomeEvidenceState::retired);
  if (!trip.IsNull())
    evidence_builder.add_trip(trip);
  const auto evidence_offset = evidence_builder.Finish();
  const auto error = outcome.error ? WriteErrorCodeReason(fbb, *outcome.error) : flatbuffers::Offset<link::ErrorCodeReason>();
  const auto registration = WriteIoRuleRegistration(fbb, outcome.registration);
  link::IoRuleOutcomeBuilder builder(fbb);
  if (outcome.arbitration_disposition)
    builder.add_arbitration_disposition(DispositionOf(*outcome.arbitration_disposition));
  if (!error.IsNull())
    builder.add_error(error);
  builder.add_evidence(evidence_offset);
  builder.add_registration(registration);
  if (outcome.stop_event_id)
    builder.add_stop_event_id(static_cast<std::int64_t>(outcome.stop_event_id->value()));
  if (outcome.stop_result)
    builder.add_stop_result(EnumOf<link::StopEventResult>("StopEventResult", core::to_string(*outcome.stop_result)));
  if (outcome.terminal_cause)
    builder.add_terminal_cause(TerminalCauseOf(*outcome.terminal_cause));
  return builder.Finish();
}

flatbuffers::Offset<link::OperationParticipant>
WriteParticipant(Fbb &fbb, const core::OperationParticipantStateDTO &participant, const bool table_form) {
  const auto &controller = participant.binding_identity.controller;
  const auto *provider = participant.binding_identity.capability_provider();
  const auto capability_id = fbb.CreateString(participant.capability_id.value());
  const auto provider_id = provider != nullptr ? fbb.CreateString(provider->capability_provider_binding_id.value())
                                               : flatbuffers::Offset<flatbuffers::String>();
  const auto provider_revision = provider != nullptr
                                     ? fbb.CreateString(provider->capability_provider_binding_revision.value())
                                     : flatbuffers::Offset<flatbuffers::String>();
  const auto command_target_id = fbb.CreateString(participant.command_target_id.value());
  const auto component_id = fbb.CreateString(participant.controllable_component_id.value());
  const auto binding_id = fbb.CreateString(controller.control_binding_id.value());
  const auto binding_revision = fbb.CreateString(controller.control_binding_revision.value());
  const auto domain_id = fbb.CreateString(participant.binding_identity.control_domain_id.value());
  const auto domain_revision = fbb.CreateString(participant.binding_identity.control_domain_revision.value());
  const auto command_id = link::CreateControllerGoalId(fbb, participant.command_id.generation,
                                                       participant.command_id.operation_id.value(),
                                                       participant.command_id.ordinal);
  const auto participant_id = link::CreateOperationParticipantId(
      fbb, participant.participant_id.operation_id.value(), participant.participant_id.ordinal);
  const auto resources = StringVector(fbb, participant.resources.size(),
                                      [&](const std::size_t i) -> const std::string & {
                                        return participant.resources[i].value();
                                      });
  const auto terminal_error = participant.terminal_error ? WriteExecutionError(fbb, *participant.terminal_error)
                                                         : flatbuffers::Offset<link::ExecutionError>();
  const auto stop = participant.stop ? WriteParticipantStop(fbb, *participant.stop)
                                     : flatbuffers::Offset<link::ParticipantStopObservation>();
  flatbuffers::Offset<link::ParticipantTerminalFact> terminal_fact;
  if (participant.terminal_fact) {
    const auto &fact = *participant.terminal_fact;
    const auto error = fact.error ? WriteExecutionError(fbb, *fact.error) : flatbuffers::Offset<link::ExecutionError>();
    terminal_fact = link::CreateParticipantTerminalFact(
        fbb, EnumOf<link::ParticipantExecutionFactKind>("ParticipantExecutionFactKind", core::to_string(fact.kind)),
        EnumOf<link::ParticipantEffectKnowledge>("ParticipantEffectKnowledge", core::to_string(fact.effect)), error);
  }
  const auto scope = participant.execution_scope ? WriteNodeAddress(fbb, *participant.execution_scope)
                                                 : flatbuffers::Offset<link::NodeAddress>();
  // The participant's rule rows, only when non-empty (IRO:739-756).
  const auto rules = participant.io_rule_outcomes.empty()
                         ? flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::IoRuleOutcome>>>()
                         : TableVector<link::IoRuleOutcome>(fbb, participant.io_rule_outcomes.size(),
                                                            [&](const std::size_t i) {
                                                              return WriteIoRuleOutcome(fbb, participant.io_rule_outcomes[i]);
                                                            });
  link::OperationParticipantBuilder builder(fbb);
  builder.add_capability_id(capability_id);
  if (provider != nullptr) {
    builder.add_capability_provider_binding_id(provider_id);
    builder.add_capability_provider_binding_revision(provider_revision);
  }
  builder.add_command_target_id(command_target_id);
  builder.add_controllable_component_id(component_id);
  builder.add_control_binding_id(binding_id);
  builder.add_control_binding_revision(binding_revision);
  builder.add_control_domain_id(domain_id);
  builder.add_control_domain_revision(domain_revision);
  builder.add_command_id(command_id);
  builder.add_participant_id(participant_id);
  builder.add_payload_kind(participant.payload_kind == core::OperationParticipantPayloadKind::kMotion
                               ? link::ParticipantPayloadKind::motion
                               : link::ParticipantPayloadKind::capability_command);
  builder.add_resources(resources);
  builder.add_state(StateNameOf(participant.state));
  if (!terminal_error.IsNull())
    builder.add_terminal_error(terminal_error);
  if (!stop.IsNull())
    builder.add_stop(stop);
  if (!table_form)
    builder.add_progress(participant.progress);
  if (!terminal_fact.IsNull())
    builder.add_terminal_fact(terminal_fact);
  if (!scope.IsNull())
    builder.add_execution_scope(scope);
  if (!rules.IsNull())
    builder.add_io_rule_outcomes(rules);
  return builder.Finish();
}

flatbuffers::Offset<link::OperationState> WriteState(Fbb &fbb, const core::OperationStateDTO &state,
                                                    const bool table_form) {
  const auto participants = TableVector<link::OperationParticipant>(
      fbb, state.participants.size(),
      [&](const std::size_t i) { return WriteParticipant(fbb, state.participants[i], table_form); });
  const auto binding = fbb.CreateString(state.program_binding_id.value());
  flatbuffers::Offset<link::OperationPreemption> preemption;
  if (state.preemption) {
    const auto &fact = *state.preemption;
    const auto by = link::CreateOperationPreemptionActor(fbb, fact.by.operation_id.value(),
                                                         fbb.CreateString(fact.by.node_instance_id.value()),
                                                         fact.by.node_attempt_id.value());
    preemption = link::CreateOperationPreemption(
        fbb, EnumOf<link::OperationPreemptionKind>("OperationPreemptionKind", core::to_string(fact.kind)), by);
  }
  flatbuffers::Offset<link::MotionTakeover> takeover;
  if (state.motion_takeover) {
    const auto &decision = *state.motion_takeover;
    const auto cause = decision.cause ? WriteExecutionError(fbb, *decision.cause)
                                      : flatbuffers::Offset<link::ExecutionError>();
    takeover = link::CreateMotionTakeover(
        fbb, decision.incumbent_operation_id.value(),
        EnumOf<link::MotionTakeoverPath>("MotionTakeoverPath", core::to_string(decision.path)), cause,
        U64(decision.decided_at_ns), U64(decision.elapsed_since_acceptance_ns), U64(decision.preparation_budget_ns),
        U64(decision.planning_budget_ns),
        decision.stop_event_id ? flatbuffers::Optional<std::uint64_t>(decision.stop_event_id->value())
                               : flatbuffers::nullopt);
  }
  link::OperationStateBuilder builder(fbb);
  if (state.stop_event_id)
    builder.add_stop_event_id(state.stop_event_id->value());
  builder.add_operation_id(state.operation_id.value());
  builder.add_operation_revision(state.operation_revision.value());
  builder.add_participants(participants);
  builder.add_program_binding_id(binding);
  if (state.program_run_id)
    builder.add_program_run_id(state.program_run_id->value());
  if (state.runtime_scale_generation)
    builder.add_runtime_scale_generation(state.runtime_scale_generation->value());
  builder.add_state(StateNameOf(state.state));
  if (!table_form)
    builder.add_updated_at_ns(U64(state.updated_at_ns));
  if (!preemption.IsNull())
    builder.add_preemption(preemption);
  if (!takeover.IsNull())
    builder.add_motion_takeover(takeover);
  return builder.Finish();
}

/// A vector of node indices: those of `held` whose state is `state`.
flatbuffers::Offset<flatbuffers::Vector<std::uint64_t>>
NodeIndices(Fbb &fbb, const std::vector<core::ProgramNodeHoldDTO> &held, const core::ProgramNodeHoldStateDTO state) {
  std::size_t count = 0U;
  for (const auto &node : held)
    count += node.state == state ? 1U : 0U;
  std::uint64_t *data = nullptr;
  const auto vector = fbb.CreateUninitializedVector(count, &data);
  std::size_t i = 0U;
  for (const auto &node : held)
    if (node.state == state)
      flatbuffers::WriteScalar(data + i++, static_cast<std::uint64_t>(node.node_index));
  return vector;
}

std::string_view ReleaseBlockToken(const core::ProgramSelectionReleaseBlockReasonDTO reason) {
  return core::program_selection_release_block_reason_token(reason);
}

template <class Covered, class F>
flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<Covered>>>
CoveredVector(Fbb &fbb, const core::StopEventStatusDTO &status, F &&create) {
  return TableVector<Covered>(fbb, status.covered.size(), [&](const std::size_t i) {
    const auto &entry = status.covered[i];
    const auto error_code = entry.error_code ? fbb.CreateString(*entry.error_code)
                                             : flatbuffers::Offset<flatbuffers::String>();
    return create(fbb, entry.operation_id.value(), entry.participant_ordinal, entry.started, entry.done,
                  EnumOf<link::StopPhase>("StopPhase", core::to_string(entry.phase)),
                  entry.containing_stage_index
                      ? flatbuffers::Optional<std::uint64_t>(*entry.containing_stage_index)
                      : flatbuffers::nullopt,
                  entry.escalated, entry.stop_path_collision, error_code);
  });
}

}  // namespace

flatbuffers::Offset<link::ExecutionError> WriteExecutionError(Fbb &fbb, const core::ErrorDTO &error,
                                                              const std::string_view producer) {
  static const int table = sj::TableIndex("ExecutionError");
  const auto json = ErrorJson(error, producer.empty() ? std::nullopt : std::optional(producer));
  if (ReaderAccepts(table, json))
    return flatbuffers::Offset<link::ExecutionError>(sj::FromCanonicalValue(fbb, table, json).o);
  // A details shape the code's arm does not hold, or a text over its
  // capacity: every member kept as text in the fallback arm, texts and the
  // entry count cut to their capacities and marked (OD-491 (157)).
  bool cut = false;
  const auto code = fbb.CreateString(Cut(error.code, kIdentityBytes, cut));
  const auto rest = RestEntries(fbb, error, cut);
  link::ExecutionErrorDetailsFallbackBuilder fallback_builder(fbb);
  if (!rest.IsNull())
    fallback_builder.add_rest_members(rest);
  const auto fallback = fallback_builder.Finish();
  const auto message = fbb.CreateString(Cut(error.message, kMessageBytes, cut));
  const auto producer_offset = producer.empty() ? flatbuffers::Offset<flatbuffers::String>()
                                                : fbb.CreateString(Cut(producer, kIdentityBytes, cut));
  return link::CreateExecutionError(fbb, code, link::ExecutionErrorDetails::fallback, fallback.Union(), message,
                                    producer_offset, cut ? flatbuffers::Optional<bool>(true) : flatbuffers::nullopt);
}

flatbuffers::Offset<link::LinkError> WriteLinkError(Fbb &fbb, const core::ErrorDTO &error,
                                                    const std::string_view producer) {
  static const int table = sj::TableIndex("LinkError");
  const auto json = ErrorJson(error, producer);
  if (ReaderAccepts(table, json))
    return flatbuffers::Offset<link::LinkError>(sj::FromCanonicalValue(fbb, table, json).o);
  bool cut = false;
  const auto code = fbb.CreateString(Cut(error.code, kIdentityBytes, cut));
  const auto message = fbb.CreateString(Cut(error.message, kMessageBytes, cut));
  const auto rest = RestEntries(fbb, error, cut);
  link::HistErrorDetailsFallbackBuilder fallback_builder(fbb);
  if (!rest.IsNull())
    fallback_builder.add_rest_members(rest);
  const auto fallback = fallback_builder.Finish();
  const auto producer_offset = fbb.CreateString(Cut(producer, kIdentityBytes, cut));
  return link::CreateLinkError(fbb, code, message, link::HistErrorDetails::fallback, fallback.Union(),
                               producer_offset, cut ? flatbuffers::Optional<bool>(true) : flatbuffers::nullopt);
}

flatbuffers::Offset<link::OperationState> WriteOperationState(Fbb &fbb, const core::OperationStateDTO &state) {
  return WriteState(fbb, state, false);
}

flatbuffers::Offset<link::OperationState> WriteOperationTableState(Fbb &fbb, const core::OperationStateDTO &state) {
  return WriteState(fbb, state, true);
}

flatbuffers::Offset<link::ProgramExecutionScope>
WriteProgramExecutionScope(Fbb &fbb, const core::ProgramExecutionScopeStateDTO &scope) {
  using Hold = core::ProgramNodeHoldStateDTO;
  const auto schema_version = fbb.CreateString(core::kProgramExecutionScopeSchema);
  const auto ready = NodeIndices(fbb, scope.held_nodes, Hold::kReady);
  const auto held = NodeIndices(fbb, scope.held_nodes, Hold::kHeld);
  const auto stopping = NodeIndices(fbb, scope.held_nodes, Hold::kStopping);
  const auto faulted = NodeIndices(fbb, scope.held_nodes, Hold::kFaulted);
  const auto groups = TableVector<link::ProgramGroupReleaseBlock>(
      fbb, scope.group_release_block_reasons.size(), [&](const std::size_t i) {
        const auto &group = scope.group_release_block_reasons[i];
        const auto group_id = fbb.CreateString(group.group_id);
        return link::CreateProgramGroupReleaseBlock(
            fbb, group_id,
            group.reason ? flatbuffers::Optional<link::ProgramSelectionReleaseBlockReason>(
                               EnumOf<link::ProgramSelectionReleaseBlockReason>(
                                   "ProgramSelectionReleaseBlockReason", ReleaseBlockToken(*group.reason)))
                         : flatbuffers::nullopt);
      });
  const auto rule_id = scope.stopped_by_rule_id ? fbb.CreateString(*scope.stopped_by_rule_id)
                                                : flatbuffers::Offset<flatbuffers::String>();
  const auto program_held = TableVector<link::ProgramHeldNode>(
      fbb, scope.program_held_nodes.size(), [&](const std::size_t i) {
        return link::CreateProgramHeldNode(fbb, scope.program_held_nodes[i].node_index,
                                           scope.program_held_nodes[i].stopped_by_node_index);
      });
  link::ProgramExecutionScopeBuilder builder(fbb);
  builder.add_schema_version(schema_version);
  builder.add_claim_generation(scope.claim_generation.value());
  builder.add_program_run_id(scope.program_run_id.value());
  builder.add_hold_revision(scope.hold_revision);
  builder.add_ready_node_indices(ready);
  builder.add_held_node_indices(held);
  builder.add_stopping_node_indices(stopping);
  builder.add_faulted_node_indices(faulted);
  if (scope.selection_release_block_reason)
    builder.add_selection_release_block_reason(EnumOf<link::ProgramSelectionReleaseBlockReason>(
        "ProgramSelectionReleaseBlockReason", ReleaseBlockToken(*scope.selection_release_block_reason)));
  builder.add_group_release_block_reasons(groups);
  if (scope.stopped_by_rule_id) {
    // A rule's `hold` held the run (stopped_by: rule).
    builder.add_stopped_by(link::ScopeStoppedBy::rule);
    builder.add_rule_id(rule_id);
  }
  builder.add_program_held_nodes(program_held);
  builder.add_frozen(EnumOf<link::RunFrozenLevel>("RunFrozenLevel", core::to_string(scope.frozen)));
  if (scope.frozen_by)
    builder.add_frozen_by(scope.frozen_by->value());
  builder.add_all_groups_held(scope.all_groups_held);
  return builder.Finish();
}

flatbuffers::Offset<link::ProgramRunHold> WriteProgramRunHold(Fbb &fbb, const core::ProgramRunHoldFactsDTO &hold) {
  const auto held_by_rule = hold.held_by_rule ? fbb.CreateString(hold.held_by_rule->value())
                                              : flatbuffers::Offset<flatbuffers::String>();
  // The freezing event's requested kind and source label (absent when not
  // frozen or its record is no longer resident).
  const auto label = hold.frozen_source_label ? fbb.CreateString(*hold.frozen_source_label)
                                              : flatbuffers::Offset<flatbuffers::String>();
  return link::CreateProgramRunHold(
      fbb, hold.program_run_id.value(), hold.hold_revision,
      EnumOf<link::RunFrozenLevel>("RunFrozenLevel", core::to_string(hold.frozen)),
      hold.frozen_by ? flatbuffers::Optional<std::uint64_t>(hold.frozen_by->value()) : flatbuffers::nullopt,
      hold.all_groups_held, held_by_rule,
      hold.frozen_kind ? flatbuffers::Optional<link::StopKind>(StopKindOf(*hold.frozen_kind)) : flatbuffers::nullopt,
      label);
}

flatbuffers::Offset<link::RecoveryAssessment>
WriteRecoveryAssessment(Fbb &fbb, const core::KernelRecoveryAssessmentDTO &value) {
  static const int recovery_action = EnumIndexOf("RecoveryAction");
  std::uint8_t *actions_data = nullptr;
  const auto actions = fbb.CreateUninitializedVector(value.allowed_actions.size(), &actions_data);
  for (std::size_t i = 0U; i < value.allowed_actions.size(); ++i)
    actions_data[i] = static_cast<std::uint8_t>(
        EnumValueAt(recovery_action, core::recovery_action_name(value.allowed_actions[i])));
  const auto evidence = StringVector(fbb, value.evidence_refs.size(),
                                     [&](const std::size_t i) -> const std::string & { return value.evidence_refs[i]; });
  const auto authority_profile = fbb.CreateString(value.observed_state_authority_profile);
  const auto observed_source = fbb.CreateString(value.observed_state_source_id);
  const auto policy_id = fbb.CreateString(value.policy_id);
  const auto reason_code = fbb.CreateString(value.reason_code);
  const auto retry = link::CreateMotionRetryEligibility(
      fbb, EnumOf<link::MotionRetryCause>("MotionRetryCause", core::motion_retry_cause_name(value.retry_eligibility.cause)),
      EnumOf<link::MotionRetryEffect>("MotionRetryEffect",
                                      core::motion_retry_effect_name(value.retry_eligibility.effect)),
      value.retry_eligibility.eligible,
      EnumOf<link::MotionRetryIneligibilityReason>(
          "MotionRetryIneligibilityReason", core::motion_retry_ineligibility_reason_name(value.retry_eligibility.reason)));
  const auto schema_version = fbb.CreateString(value.schema_version);
  const auto source_id = fbb.CreateString(value.source_id);
  const auto stage_id = fbb.CreateString(value.containing_stage_id);
  link::RecoveryAssessmentBuilder builder(fbb);
  builder.add_allowed_actions(flatbuffers::Offset<flatbuffers::Vector<link::RecoveryAction>>(actions.o));
  builder.add_assessed_at_ns(U64(value.assessed_at_ns));
  builder.add_assessment_revision(value.assessment_revision);
  builder.add_backend_stop_confirmed(value.backend_stop_confirmed);
  builder.add_control_command_epoch(value.control_command_epoch);
  builder.add_evidence_refs(evidence);
  builder.add_execution_id(value.execution_id);
  builder.add_execution_state(EnumOf<link::ExecutionState>("ExecutionState", core::to_string(value.execution_state)));
  builder.add_observed_state_at_rest(value.observed_state_at_rest);
  builder.add_observed_state_authority_profile(authority_profile);
  builder.add_observed_state_available(value.observed_state_available);
  builder.add_observed_state_fresh(value.observed_state_fresh);
  builder.add_observed_state_measured(value.observed_state_measured);
  builder.add_observed_state_sequence(value.observed_state_sequence);
  builder.add_observed_state_source_id(observed_source);
  builder.add_observed_state_valid_until_ns(U64(value.observed_state_valid_until_ns));
  builder.add_policy_id(policy_id);
  builder.add_preemption_result(EnumOf<link::PreemptionResult>(
      "PreemptionResult", core::interrupt_preemption_result_name(value.preemption_result)));
  builder.add_reason_code(reason_code);
  builder.add_recovery_class(
      EnumOf<link::RecoveryClass>("RecoveryClass", core::recovery_class_name(value.recovery_class)));
  builder.add_eligible_close(value.eligible_close);
  builder.add_retry_admissible(value.retry_admissible);
  builder.add_retry_eligibility(retry);
  builder.add_schema_version(schema_version);
  builder.add_source_id(source_id);
  builder.add_status(EnumOf<link::RecoveryAssessmentStatus>(
      "RecoveryAssessmentStatus", core::recovery_assessment_status_name(value.status)));
  builder.add_stop_event_id(value.stop_event_id);
  builder.add_stop_phase(EnumOf<link::RecoveryAssessmentStopPhase>("RecoveryAssessmentStopPhase", value.stop_phase));
  builder.add_containing_stage_id(stage_id);
  builder.add_stop_owner_active(value.stop_owner_active);
  builder.add_stronger_authority_active(value.stronger_authority_active);
  return builder.Finish();
}

flatbuffers::Offset<link::StopEventStatus> WriteStopEventStatus(Fbb &fbb, const core::StopEventStatusDTO &status) {
  const auto covered = CoveredVector<link::StopCoveredStatus>(
      fbb, status, [](auto &&...args) { return link::CreateStopCoveredStatus(args...); });
  const auto schema_version = fbb.CreateString(core::kExecutionStopStatusSchema);
  const auto key = core::FormatRequestKey(status.request_key);
  const auto request_key = fbb.CreateString(key.data(), key.size());
  return link::CreateStopEventStatus(
      fbb, schema_version, status.event_id.value(), request_key, StopKindOf(status.requested),
      StopKindOf(status.applied),
      EnumOf<link::StopWidenReason>("StopWidenReason", core::to_string(status.widen_reason)),
      status.complete ? link::StopStatusState::complete : link::StopStatusState::pending,
      EnumOf<link::StopEventResult>("StopEventResult", core::to_string(status.result)), covered,
      status.accepted_at_ns,
      status.completed_at_ns ? flatbuffers::Optional<std::uint64_t>(U64(*status.completed_at_ns))
                             : flatbuffers::nullopt);
}

flatbuffers::Offset<link::StopStatus> WriteStopStatus(Fbb &fbb, const core::StopEventStatusDTO &status) {
  const auto covered = CoveredVector<link::StopCoveredParticipant>(
      fbb, status, [](auto &&...args) { return link::CreateStopCoveredParticipant(args...); });
  const auto key = core::FormatRequestKey(status.request_key);
  const auto request_key = fbb.CreateString(key.data(), key.size());
  return link::CreateStopStatus(
      fbb, link::StopStatusSchema::v2, status.event_id.value(), request_key, StopKindOf(status.requested),
      StopKindOf(status.applied),
      EnumOf<link::StopWidenReason>("StopWidenReason", core::to_string(status.widen_reason)),
      status.complete ? link::StopRecordState::complete : link::StopRecordState::pending,
      EnumOf<link::StopEventResult>("StopEventResult", core::to_string(status.result)), covered,
      status.accepted_at_ns,
      status.completed_at_ns ? flatbuffers::Optional<std::uint64_t>(U64(*status.completed_at_ns))
                             : flatbuffers::nullopt);
}

link::RefusedCommand RefusedCommandOf(const std::string_view command) {
  return EnumOf<link::RefusedCommand>("RefusedCommand", command);
}

std::span<const std::uint8_t> FinishExecutionReply(Fbb &fbb, const ReplyOutcome &outcome) {
  const auto cell_admission = [](const link::Reply type) {
    return type >= link::Reply::cell_admission_get && type <= link::Reply::cell_admission_publish_operator_alarm_attention;
  };
  flatbuffers::Offset<link::ExecutionReply> root;
  if (const auto *value = std::get_if<ReplyValue>(&outcome)) {
    root = link::CreateExecutionReply(fbb, link::catalog::kExecutionReplySchemaVersion,
                                      cell_admission(value->type) ? link::ResponseApiVersion::v5
                                                                  : link::ResponseApiVersion::v7,
                                      true, value->type, value->value, 0);
  } else {
    const auto &refusal = std::get<ReplyRefusal>(outcome);
    const auto error = WriteExecutionError(fbb, refusal.error, refusal.producer);
    link::ExecutionRefusalBuilder builder(fbb);
    builder.add_error(error);
    if (refusal.refused_command)
      builder.add_refused_command(*refusal.refused_command);
    if (refusal.admission_generation)
      builder.add_admission_generation(*refusal.admission_generation);
    if (!refusal.active_tcp.IsNull())
      builder.add_active_tcp(refusal.active_tcp);
    if (!refusal.diagnostic_preview.IsNull())
      builder.add_diagnostic_preview(refusal.diagnostic_preview);
    if (!refusal.events_facts.IsNull())
      builder.add_events_facts(refusal.events_facts);
    const auto body = builder.Finish();
    const bool v5 = refusal.refused_command && *refusal.refused_command != link::RefusedCommand::events;
    root = link::CreateExecutionReply(fbb, link::catalog::kExecutionReplySchemaVersion,
                                      v5 ? link::ResponseApiVersion::v5 : link::ResponseApiVersion::v7, false,
                                      link::Reply::NONE, 0, body);
  }
  link::FinishExecutionReplyBuffer(fbb, root);
  return {fbb.GetBufferPointer(), fbb.GetSize()};
}

// --- [R] Stop, planning-job and cell-admission writers ---------------------

flatbuffers::Offset<link::StopAccepted> WriteStopAccepted(Fbb &fbb, const core::StopAcceptedDTO &accepted) {
  const auto covered = TableVector<link::StopAcceptedParticipant>(fbb, accepted.covered.size(), [&](const std::size_t i) {
    const auto &participant = accepted.covered[i];
    return link::CreateStopAcceptedParticipant(fbb, participant.operation_id.value(), participant.participant_ordinal,
                                               participant.started);
  });
  const auto stale = TableVector<link::StopStaleDiagnostic>(fbb, accepted.stale_diagnostics.size(),
                                                            [&](const std::size_t i) {
    const auto &diagnostic = accepted.stale_diagnostics[i];
    return link::CreateStopStaleDiagnostic(fbb, diagnostic.current_operation_revision.value(),
                                           diagnostic.expected_operation_revision.value(),
                                           diagnostic.operation_id.value());
  });
  const auto request_key = fbb.CreateString(core::RequestKeyText(accepted.request_key));
  return link::CreateStopAccepted(
      fbb, accepted.accepted_at_ns, StopKindOf(accepted.applied), covered, accepted.event_id.value(),
      accepted.hold_revision,
      accepted.program_run_id ? flatbuffers::Optional<std::uint64_t>(accepted.program_run_id->value())
                              : flatbuffers::nullopt,
      EnumOf<link::RequestReplayStatus>("RequestReplayStatus", core::to_string(accepted.replay_status)), request_key,
      StopKindOf(accepted.requested), stale, accepted.stale_total,
      EnumOf<link::StopWidenReason>("StopWidenReason", core::to_string(accepted.widen_reason)));
}

flatbuffers::Offset<link::ProgramSelectionAccepted>
WriteProgramSelectionAccepted(Fbb &fbb, const core::ProgramExecutionSelectionAcceptedDTO &accepted,
                              const std::vector<std::string> &group_ids) {
  const auto schema_version = fbb.CreateString(core::kProgramExecutionSelectionSchema);
  const auto state = accepted.state ? WriteProgramExecutionScope(fbb, *accepted.state)
                                    : flatbuffers::Offset<link::ProgramExecutionScope>();
  const auto groups = StringVector(fbb, group_ids.size(), [&](const std::size_t i) { return group_ids[i]; });
  std::uint64_t *index_data = nullptr;
  const auto &selected = accepted.selected_node_indices;
  const auto indices = fbb.CreateUninitializedVector(selected.size(), &index_data);
  for (std::size_t i = 0U; i < selected.size(); ++i)
    flatbuffers::WriteScalar(index_data + i, static_cast<std::uint64_t>(selected[i]));
  const auto stop = WriteStopAccepted(fbb, accepted.stop);
  return link::CreateProgramSelectionAccepted(fbb, schema_version, state, groups, indices, stop);
}

flatbuffers::Offset<link::PlanningJob> WritePlanningJob(Fbb &fbb, const PlanningJobSnapshot &job) {
  flatbuffers::Offset<link::ExecutionError> error;
  flatbuffers::Offset<link::PickPlacePlanningResult> result;
  if (job.outcome && job.state == PlanningJobState::kDone) {
    if (const auto *planned = std::get_if<core::PickPlacePlanningResultDTO>(job.outcome.get()))
      result = WritePickPlacePlanningResult(
          fbb, job.job_id, job.pick ? core::PickPlaceExecutionKindDTO::kPick : core::PickPlaceExecutionKindDTO::kPlace,
          *planned);
  } else if (job.outcome && job.state == PlanningJobState::kFailed) {
    if (const auto *failure = std::get_if<PlanningJobFailure>(job.outcome.get()))
      error = WriteExecutionError(fbb, failure->error, failure->producer);
  }
  const auto job_id = fbb.CreateString(job.job_id);
  const auto schema_version = fbb.CreateString(std::string_view("manyforge.planning_job.v1"));
  const auto state = [&] {
    switch (job.state) {
    case PlanningJobState::kAccepted: return link::PlanningJobState::accepted;
    case PlanningJobState::kPlanning: return link::PlanningJobState::planning;
    case PlanningJobState::kDone: return link::PlanningJobState::done;
    case PlanningJobState::kFailed: return link::PlanningJobState::failed;
    case PlanningJobState::kCancelled: return link::PlanningJobState::cancelled;
    }
    return link::PlanningJobState::failed;
  }();
  return link::CreatePlanningJob(fbb, error, job_id, job.pick ? link::PickPlaceKind::pick : link::PickPlaceKind::place,
                                 result, schema_version, state);
}

// --- [A] operation and Program writers ---------------------------------------

namespace {

flatbuffers::Offset<link::TargetReference> WriteTargetReference(Fbb &fbb, const std::string_view component_id,
                                                                const std::string_view command_target_id) {
  const auto component = fbb.CreateString(component_id);
  const auto target = fbb.CreateString(command_target_id);
  return link::CreateTargetReference(fbb, component, target);
}

flatbuffers::Offset<flatbuffers::Vector<double>> Doubles(Fbb &fbb, const std::size_t count,
                                                         const auto &value) {
  double *data = nullptr;
  const auto vector = fbb.CreateUninitializedVector(count, &data);
  for (std::size_t i = 0U; i < count; ++i)
    data[i] = value(i);
  return vector;
}

flatbuffers::Offset<link::OperationParticipantId> WriteParticipantId(Fbb &fbb,
                                                                     const core::OperationParticipantId &id) {
  return link::CreateOperationParticipantId(fbb, id.operation_id.value(), id.ordinal);
}

flatbuffers::Offset<link::CartesianPath> WriteCartesianPath(Fbb &fbb, const core::CartesianPathDTO &path) {
  const auto waypoints = TableVector<link::Pose>(fbb, path.waypoints.size(),
                                                 [&](const std::size_t i) { return WritePose(fbb, path.waypoints[i]); });
  const auto blend = fbb.CreateVector(path.blend_radii_m);
  link::CartesianPathBuilder builder(fbb);
  builder.add_waypoints(waypoints);
  builder.add_max_translation_step_m(path.max_translation_step_m);
  builder.add_max_rotation_step_rad(path.max_rotation_step_rad);
  if (path.speed_mode)
    builder.add_speed_mode(EnumOf<link::CartesianSpeedMode>("CartesianSpeedMode",
                                                            core::cartesian_speed_mode_name(*path.speed_mode)));
  builder.add_max_angular_speed_rad_s(path.max_angular_speed_rad_s);
  builder.add_max_linear_acceleration_mps2(path.max_linear_acceleration_mps2);
  builder.add_max_angular_acceleration_rad_s2(path.max_angular_acceleration_rad_s2);
  builder.add_fallback_policy(path.fallback_policy == core::CartesianFallbackPolicyDTO::kFailClosed
                                  ? link::CartesianFallbackPolicy::fail_closed
                                  : link::CartesianFallbackPolicy::allow_joint_space_fallback);
  builder.add_blend_radii_m(blend);
  return builder.Finish();
}

/// MotionSpecValue: the `ReportedMotionSpec` arm and its table.
std::pair<link::ReportedMotionSpec, flatbuffers::Offset<void>> WriteReportedMotionSpec(
    Fbb &fbb, const core::MotionSpecDTO &motion) {
  return std::visit(
      [&](const auto &value) -> std::pair<link::ReportedMotionSpec, flatbuffers::Offset<void>> {
        using Motion = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Motion, core::JointGoalDTO>) {
          const auto names = StringVector(fbb, value.joint_names.size(),
                                          [&](const std::size_t i) -> const std::string & { return value.joint_names[i]; });
          const auto positions = fbb.CreateVector(value.positions_rad);
          return {link::ReportedMotionSpec::joint_goal, link::CreateJointGoal(fbb, names, positions).Union()};
        } else if constexpr (std::is_same_v<Motion, core::PoseGoalDTO>) {
          const auto goal = WritePose(fbb, value.goal);
          link::PoseGoalBuilder builder(fbb);
          builder.add_goal(goal);
          if (value.linear) {
            const auto &linear = *value.linear;
            builder.add_max_angular_acceleration_rad_s2(linear.max_angular_acceleration_rad_s2);
            builder.add_max_angular_speed_rad_s(linear.max_angular_speed_rad_s);
            builder.add_max_linear_acceleration_mps2(linear.max_linear_acceleration_mps2);
            builder.add_max_rotation_step_rad(linear.max_rotation_step_rad);
            builder.add_max_translation_step_m(linear.max_translation_step_m);
            builder.add_motion_type(link::PoseMotionType::linear);
            if (linear.speed_mode)
              builder.add_speed_mode(EnumOf<link::CartesianSpeedMode>(
                  "CartesianSpeedMode", core::cartesian_speed_mode_name(*linear.speed_mode)));
          }
          return {link::ReportedMotionSpec::pose_goal, builder.Finish().Union()};
        } else if constexpr (std::is_same_v<Motion, core::NamedTargetDTO>) {
          const auto name = fbb.CreateString(value.name);
          return {link::ReportedMotionSpec::named_target, link::CreateNamedTarget(fbb, name).Union()};
        } else {
          return {link::ReportedMotionSpec::cartesian_path, WriteCartesianPath(fbb, value).Union()};
        }
      },
      motion);
}

flatbuffers::Offset<link::PickCandidate> WritePickCandidate(Fbb &fbb, const core::PickPoseCandidateDTO &candidate) {
  const auto approach = WritePose(fbb, candidate.approach_pose);
  const auto pick_path = WriteCartesianPath(fbb, candidate.descend_path);
  const auto pick = WritePose(fbb, candidate.pick_pose);
  const auto retreat_path = WriteCartesianPath(fbb, candidate.retreat_path);
  const auto retreat = WritePose(fbb, candidate.retreat_pose);
  link::PickCandidateBuilder builder(fbb);
  builder.add_approach_pose(approach);
  builder.add_candidate_index(candidate.candidate_index);
  builder.add_min_tcp_z_applied(candidate.min_tcp_z_applied);
  builder.add_pick_cartesian_path_type(link::ReportedMotionSpec::cartesian_path);
  builder.add_pick_cartesian_path(pick_path.Union());
  builder.add_pick_pose(pick);
  builder.add_retreat_cartesian_path_type(link::ReportedMotionSpec::cartesian_path);
  builder.add_retreat_cartesian_path(retreat_path.Union());
  builder.add_retreat_pose(retreat);
  return builder.Finish();
}

flatbuffers::Offset<flatbuffers::String> OptionalString(Fbb &fbb, const auto &value) {
  return value ? fbb.CreateString(value->value()) : flatbuffers::Offset<flatbuffers::String>();
}

template <class Id>
flatbuffers::Optional<std::uint64_t> OptionalId(const std::optional<Id> &value) {
  return value ? flatbuffers::Optional<std::uint64_t>(value->value()) : flatbuffers::nullopt;
}

}  // namespace

flatbuffers::Offset<link::Pose> WritePose(Fbb &fbb, const core::Pose3DTO &pose) {
  const auto orientation =
      link::CreateQuaternion(fbb, pose.orientation.w, pose.orientation.x, pose.orientation.y, pose.orientation.z);
  const auto position = link::CreatePositionM(fbb, pose.position_m.x_m, pose.position_m.y_m, pose.position_m.z_m);
  return link::CreatePose(fbb, orientation, position);
}

flatbuffers::Offset<link::SceneRevision> WriteSceneRevision(Fbb &fbb, const core::SceneRevision &revision) {
  const auto hash = fbb.CreateString(revision.content_hash.value());
  const auto scene = fbb.CreateString(revision.scene_id.value());
  return link::CreateSceneRevision(fbb, hash, revision.revision_id, scene);
}

flatbuffers::Offset<link::ProjectionRevision> WriteProjectionRevision(Fbb &fbb,
                                                                      const core::ProjectionRevisionDTO &revision) {
  const auto graph = fbb.CreateString(revision.graph_revision.value());
  const auto bundle = fbb.CreateString(revision.retained_bundle_id.value());
  const auto scene = WriteSceneRevision(fbb, revision.scene_revision);
  return link::CreateProjectionRevision(fbb, graph, bundle, scene);
}

flatbuffers::Offset<link::ActiveTcpRobot> WriteActiveTcpRobot(Fbb &fbb, const std::string_view component_id,
                                                              const std::optional<core::TcpEntryReferenceDTO> &entry,
                                                              const std::uint64_t registration_generation,
                                                              const std::uint64_t sequence) {
  const auto component = fbb.CreateString(component_id);
  const auto reference = entry ? WriteTcpEntryReference(fbb, *entry) : flatbuffers::Offset<link::TcpEntryReference>();
  return link::CreateActiveTcpRobot(fbb, component, reference, registration_generation, sequence);
}

flatbuffers::Offset<link::OperationAccepted> WriteOperationAccepted(Fbb &fbb,
                                                                    const core::OperationAcceptedDTO &accepted) {
  const auto assignments = TableVector<link::ParticipantAssignment>(
      fbb, accepted.participant_assignments.size(), [&](const std::size_t i) {
        const auto &assignment = accepted.participant_assignments[i];
        const auto id = WriteParticipantId(fbb, assignment.participant_id);
        return link::CreateParticipantAssignment(fbb, assignment.input_index, id);
      });
  const auto request_key = fbb.CreateString(core::RequestKeyText(accepted.request_key));
  link::OperationAcceptedBuilder builder(fbb);
  builder.add_accepted_at_ns(accepted.accepted_at_ns);
  builder.add_operation_id(accepted.operation_id.value());
  builder.add_operation_revision(accepted.operation_revision.value());
  builder.add_participant_assignments(assignments);
  builder.add_replay_status(EnumOf<link::RequestReplayStatus>("RequestReplayStatus",
                                                              core::to_string(accepted.replay_status)));
  builder.add_request_key(request_key);
  return builder.Finish();
}

flatbuffers::Offset<link::OperationControlAccepted>
WriteOperationControlAccepted(Fbb &fbb, const core::OperationControlAcceptedDTO &accepted) {
  const auto request_key = fbb.CreateString(core::RequestKeyText(accepted.request_key));
  link::OperationControlAcceptedBuilder builder(fbb);
  builder.add_accepted_against_revision(accepted.accepted_against_revision.value());
  builder.add_accepted_at_ns(accepted.accepted_at_ns);
  builder.add_control(accepted.control == core::OperationControlKind::kReset
                          ? link::OperationControlKind::reset
                          : link::OperationControlKind::acknowledge_completed);
  builder.add_operation_id(accepted.operation_id.value());
  builder.add_operation_revision_after_acceptance(accepted.operation_revision_after_acceptance.value());
  builder.add_replay_status(EnumOf<link::RequestReplayStatus>("RequestReplayStatus",
                                                              core::to_string(accepted.replay_status)));
  builder.add_request_key(request_key);
  return builder.Finish();
}

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::RecoveryParticipant>>>
WriteRecoveryParticipants(Fbb &fbb, const std::vector<core::OperationRecoveryParticipantDTO> &participants) {
  return TableVector<link::RecoveryParticipant>(fbb, participants.size(), [&](const std::size_t i) {
    const auto &value = participants[i];
    const auto configuration = fbb.CreateString(value.active_control_configuration_id.value());
    const auto capability = fbb.CreateString(value.capability_id.value());
    const auto provider = OptionalString(fbb, value.capability_provider_binding_id);
    const auto target = fbb.CreateString(value.command_target_id.value());
    const auto component = fbb.CreateString(value.controllable_component_id.value());
    const auto binding = fbb.CreateString(value.control_binding_id.value());
    const auto domain = fbb.CreateString(value.control_domain_id.value());
    const auto route = fbb.CreateString(value.control_route_id.value());
    const auto participant = WriteParticipantId(fbb, value.operation_participant_id);
    const auto resources = StringVector(fbb, value.resource_ids.size(),
                                        [&](const std::size_t r) -> const std::string & { return value.resource_ids[r].value(); });
    link::RecoveryParticipantBuilder builder(fbb);
    builder.add_active_control_configuration_generation(value.active_control_configuration_generation.value());
    builder.add_active_control_configuration_id(configuration);
    builder.add_capability_id(capability);
    if (!provider.IsNull())
      builder.add_capability_provider_binding_id(provider);
    builder.add_command_target_id(target);
    builder.add_controllable_component_id(component);
    builder.add_control_binding_id(binding);
    builder.add_control_domain_id(domain);
    builder.add_control_route_id(route);
    builder.add_operation_participant_id(participant);
    builder.add_resource_ids(resources);
    return builder.Finish();
  });
}

flatbuffers::Offset<link::RecoveryActionResult> WriteRecoveryActionResult(
    Fbb &fbb, const core::KernelRecoveryActionResultDTO &result) {
  const auto error = result.error ? WriteExecutionError(fbb, *result.error) : flatbuffers::Offset<link::ExecutionError>();
  const auto request_key = fbb.CreateString(core::RequestKeyText(result.request_key));
  const auto assessment = WriteRecoveryAssessment(fbb, result.resulting_assessment);
  link::RecoveryActionResultBuilder builder(fbb);
  builder.add_accepted(result.accepted);
  builder.add_action(EnumOf<link::RecoveryAction>("RecoveryAction", core::recovery_action_name(result.action)));
  if (!error.IsNull())
    builder.add_error(error);
  builder.add_request_key(request_key);
  builder.add_resulting_assessment(assessment);
  return builder.Finish();
}

flatbuffers::Offset<link::RuntimeScaleControlStatus>
WriteRuntimeScaleControlStatus(Fbb &fbb, const core::RuntimeScaleControlStatusDTO &status) {
  const auto configuration = OptionalString(fbb, status.active_control_configuration_id);
  const auto binding = OptionalString(fbb, status.control_binding_id);
  const auto binding_revision = OptionalString(fbb, status.control_binding_revision);
  const auto domain = OptionalString(fbb, status.control_domain_id);
  const auto domain_revision = OptionalString(fbb, status.control_domain_revision);
  const auto reason = status.reason ? WriteExecutionError(fbb, *status.reason) : flatbuffers::Offset<link::ExecutionError>();
  const auto scaling_domain = OptionalString(fbb, status.scaling_domain_id);
  const auto selector = WriteRuntimeScaleControlSelector(fbb, status.selector);
  // Written only when the selector names a group (as the JSON form).
  const auto members =
      status.group_members.empty()
          ? flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::RuntimeScaleGroupMember>>>()
          : TableVector<link::RuntimeScaleGroupMember>(fbb, status.group_members.size(), [&](const std::size_t i) {
              const auto &member = status.group_members[i];
              return link::CreateRuntimeScaleGroupMemberDirect(
                  fbb, member.active_control_configuration_generation.value(),
                  member.active_control_configuration_id.value().c_str(), member.control_binding_id.value().c_str(),
                  member.control_binding_revision.value().c_str(), member.control_domain_id.value().c_str(),
                  member.control_domain_revision.value().c_str(), member.scaling_domain_id.value().c_str(),
                  member.target.component_id.value().c_str(), member.target.command_target_id.value().c_str());
            });
  link::RuntimeScaleControlStatusBuilder builder(fbb);
  if (status.active_control_configuration_generation)
    builder.add_active_control_configuration_generation(status.active_control_configuration_generation->value());
  if (!configuration.IsNull())
    builder.add_active_control_configuration_id(configuration);
  if (status.active_operation_id)
    builder.add_active_operation_id(status.active_operation_id->value());
  if (status.active_operation_revision)
    builder.add_active_operation_revision(status.active_operation_revision->value());
  if (status.active_operation_scale_generation)
    builder.add_active_operation_scale_generation(status.active_operation_scale_generation->value());
  if (status.application_state)
    builder.add_application_state(EnumOf<link::RuntimeScaleApplicationState>(
        "RuntimeScaleApplicationState", core::to_string(*status.application_state)));
  if (!binding.IsNull())
    builder.add_control_binding_id(binding);
  if (!binding_revision.IsNull())
    builder.add_control_binding_revision(binding_revision);
  if (!domain.IsNull())
    builder.add_control_domain_id(domain);
  if (!domain_revision.IsNull())
    builder.add_control_domain_revision(domain_revision);
  builder.add_control_generation(status.control_generation.value());
  if (status.effective_scale)
    builder.add_effective_scale(*status.effective_scale);
  builder.add_frozen(status.frozen);
  if (!reason.IsNull())
    builder.add_reason(reason);
  builder.add_requested_scale(status.requested_scale);
  if (!scaling_domain.IsNull())
    builder.add_scaling_domain_id(scaling_domain);
  builder.add_selector(selector);
  builder.add_supported(status.supported);
  if (!members.IsNull())
    builder.add_group_members(members);
  return builder.Finish();
}

flatbuffers::Offset<link::ReadManualHandoverReply>
WriteReadManualHandoverReply(Fbb &fbb, const core::ResolvedManualControlAvailability &availability,
                             const std::string_view intent_digest, const core::RequestKey &request_key) {
  const auto reason = availability.unavailable_reason ? fbb.CreateString(*availability.unavailable_reason)
                                                      : flatbuffers::Offset<flatbuffers::String>();
  const auto available =
      link::CreateManualControlAvailability(fbb, availability.available, availability.cleanup_required, reason);
  flatbuffers::Offset<link::ManualHandover> handover;
  if (availability.handover) {
    const auto &held = *availability.handover;
    const auto context = link::CreateManualHandoverContext(fbb, held.capture.claim_generation.value(),
                                                           held.hold_revision, held.capture.program_run_id.value());
    std::uint64_t *data = nullptr;
    const auto indices = fbb.CreateUninitializedVector(held.producer_node_indices.size(), &data);
    std::copy(held.producer_node_indices.begin(), held.producer_node_indices.end(), data);
    handover = link::CreateManualHandover(fbb, context, indices);
  }
  const auto digest = fbb.CreateString(intent_digest);
  const auto key = fbb.CreateString(core::RequestKeyText(request_key));
  return link::CreateReadManualHandoverReply(fbb, available, handover, digest, key);
}

flatbuffers::Offset<link::MotionPathPreview> WriteMotionPathPreview(Fbb &fbb, const core::MotionPathPreview &path,
                                                                    const core::RuntimeParticipantBindingDTO &binding,
                                                                    const std::string *diagnostic_reason) {
  const auto pairs = TableVector<link::MotionPreviewPair>(fbb, path.pairs.size(), [&](const std::size_t i) {
    return link::CreateMotionPreviewPairDirect(fbb, path.pairs[i].body_a.c_str(), path.pairs[i].body_b.c_str());
  });
  const auto samples = TableVector<link::MotionPreviewSample>(fbb, path.samples.size(), [&](const std::size_t i) {
    const auto &sample = path.samples[i];
    const auto contacts =
        TableVector<link::MotionPreviewContact>(fbb, sample.contacts.size(), [&](const std::size_t c) {
          const auto &contact = sample.contacts[c];
          const auto disposition =
              contact.disposition == core::MotionPreviewContactDisposition::kAllowed   ? link::MotionPreviewContactDisposition::allowed
              : contact.disposition == core::MotionPreviewContactDisposition::kRefused ? link::MotionPreviewContactDisposition::refused
                                                                                       : link::MotionPreviewContactDisposition::unknown;
          return link::CreateMotionPreviewContact(fbb, disposition, contact.pair_index);
        });
    const auto positions = fbb.CreateVector(sample.positions_rad);
    const auto violations =
        diagnostic_reason == nullptr
            ? flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::MotionPreviewClearanceViolation>>>()
            : TableVector<link::MotionPreviewClearanceViolation>(
                  fbb, sample.clearance_violations.size(), [&](const std::size_t v) {
                    const auto &violation = sample.clearance_violations[v];
                    return link::CreateMotionPreviewClearanceViolation(fbb, violation.distance_m, violation.pair_index,
                                                                       violation.required_clearance_m);
                  });
    link::MotionPreviewSampleBuilder builder(fbb);
    builder.add_contacts(contacts);
    builder.add_positions_rad(positions);
    builder.add_status(sample.status == core::MotionPreviewSampleStatus::kChecked
                           ? link::MotionPreviewSampleStatus::checked
                           : link::MotionPreviewSampleStatus::unknown);
    builder.add_time_from_start_s(sample.time_from_start_s);
    if (!violations.IsNull())
      builder.add_clearance_violations(violations);
    return builder.Finish();
  });
  const auto names = StringVector(fbb, path.joint_names.size(), [&](const std::size_t i) -> const std::string & {
    return *binding.resources[i].source_joint_name;
  });
  flatbuffers::Offset<flatbuffers::String> schema_version, reason;
  if (diagnostic_reason != nullptr) {
    schema_version = fbb.CreateString("manyforge.motion_preview_diagnostic.v2");
    reason = fbb.CreateString(*diagnostic_reason);
  }
  link::MotionPathPreviewBuilder builder(fbb);
  builder.add_pairs(pairs);
  builder.add_samples(samples);
  builder.add_source_joint_names(names);
  if (diagnostic_reason != nullptr) {
    builder.add_schema_version(schema_version);
    builder.add_kind(EnumOf<link::MotionPreviewDiagnosticKind>("MotionPreviewDiagnosticKind", path.diagnostic_kind));
    builder.add_reason(reason);
  }
  return builder.Finish();
}

namespace {

void CheckReceipt(const bool condition, const char *detail) {
  if (!condition) throw std::runtime_error(std::string("Execution host: ") + detail);
}

/// A receipt's `receipt_digest` while it is written: the digest's own length.
constexpr std::string_view kUnsealedReceiptDigest =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";

/// BATCH-050-ROWS-2 C3 (OD-499 (59)): `receipt_digest` is `sha256:` over the
/// receipt's canonical JSON without that member, read once from the typed
/// receipt through the generated canonical-JSON view (as Headless checks it,
/// manyforge_headless_api/execution.py), then written into the receipt.
template <class Receipt>
flatbuffers::Offset<Receipt> SealReceiptDigest(Fbb &fbb, const flatbuffers::Offset<Receipt> receipt,
                                               const int table_index) {
  auto *table = flatbuffers::GetMutableTemporaryPointer(fbb, receipt);
  auto value = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(table), table_index);
  auto members = value.as_object();
  std::erase_if(members, [](const auto &member) { return member.first == "receipt_digest"; });
  const auto digest = content_identity::sha256_digest(content_identity::canonical_json(CanonicalValue(std::move(members))));
  const auto *slot = table->receipt_digest();
  CheckReceipt(digest.size() == slot->size(), "preview receipt digest has an unexpected form");
  std::memcpy(const_cast<char *>(slot->c_str()), digest.data(), digest.size());
  return receipt;
}

}  // namespace

flatbuffers::Offset<link::MotionPreviewReceipt> WriteMotionPreviewReceipt(
    Fbb &fbb, const core::MotionPreviewResultDTO &preview, const core::OperationIntentDTO &intent,
    const std::string_view intent_digest, const core::RuntimeParticipantBindingDTO &binding,
    const flatbuffers::Offset<link::MotionPathPreview> path_preview) {
  // The receipt's shape (checked by its former JSON builder).
  CheckReceipt(preview.resolved_tcp.has_value(), "motion preview has no exact Active TCP capture");
  const auto &tcp = *preview.resolved_tcp;
  constexpr std::uint64_t kMaxExactJsonInteger = 9007199254740991ULL;
  CheckReceipt(tcp.registration_generation > 0U && tcp.registration_generation <= kMaxExactJsonInteger &&
                   tcp.sequence <= kMaxExactJsonInteger,
               "motion preview Active TCP capture is not representable");
  const auto &final_state = preview.final_controlled_state;
  const std::size_t count = binding.resources.size();
  CheckReceipt(final_state.resources.size() == count && final_state.joint_names.size() == count &&
                   final_state.positions.size() == count && preview.start_state.joint_names.size() == count &&
                   preview.start_state.positions_rad.size() == count,
               "motion preview result crosses its direct-control resource shape");
  for (std::size_t index = 0U; index < count; ++index) {
    const auto &resource = binding.resources[index];
    CheckReceipt(resource.source_joint_name.has_value() && final_state.resources[index] == resource.resource_id &&
                     final_state.joint_names[index] == resource.compiled_resource_name &&
                     preview.start_state.joint_names[index] == resource.compiled_resource_name,
                 "motion preview result crosses its source-local binding");
    CheckReceipt(std::holds_alternative<core::AngularPositionDTO>(final_state.positions[index]),
                 "joint motion preview returned a non-angular terminal state");
  }
  const auto world = link::CreateCollisionWorldRevision(
      fbb, fbb.CreateString(preview.collision_world_revision.content_hash), preview.collision_world_revision.revision_id);
  const auto final_positions = Doubles(fbb, count, [&](const std::size_t i) {
    return std::get<core::AngularPositionDTO>(final_state.positions[i]).value_rad;
  });
  const auto final_pose = WritePose(fbb, preview.final_tcp_pose);
  const auto graph = fbb.CreateString(binding.graph_revision.value());
  const auto digest = fbb.CreateString(intent_digest);
  const auto program_binding = fbb.CreateString(binding.program_binding_id.value());
  const auto program_revision = fbb.CreateString(binding.program_revision.value());
  const auto receipt = fbb.CreateString(kUnsealedReceiptDigest);
  const auto request_key = fbb.CreateString(core::RequestKeyText(intent.request_context.request_key));
  const auto capability = fbb.CreateString(intent.participants.front().required_capability_id.value());
  const auto entry = WriteTcpEntryReference(fbb, tcp.entry);
  const auto resolved = link::CreateResolvedPreviewTcp(
      fbb, entry, tcp.registration_generation, tcp.sequence,
      tcp.source == core::PreviewTcpCaptureSource::kJointFlangeFallback ? link::PreviewTcpSource::joint_flange_fallback
      : tcp.source == core::PreviewTcpCaptureSource::kExplicitEntry     ? link::PreviewTcpSource::explicit_entry
                                                                        : link::PreviewTcpSource::active_tcp);
  const auto bundle = fbb.CreateString(binding.retained_bundle_id.value());
  const auto scene = WriteSceneRevision(fbb, preview.projection_binding.projection_revision.scene_revision);
  const auto schema_version = fbb.CreateString("manyforge.direct_control_motion_preview.v5");
  const auto names = StringVector(fbb, count, [&](const std::size_t i) -> const std::string & {
    return *binding.resources[i].source_joint_name;
  });
  const auto start_positions =
      Doubles(fbb, count, [&](const std::size_t i) { return preview.start_state.positions_rad[i]; });
  const auto target =
      WriteTargetReference(fbb, binding.controllable_component_id.value(), binding.command_target_id.value());
  link::MotionPreviewReceiptBuilder builder(fbb);
  builder.add_collision_world_revision(world);
  builder.add_commit_eligible(true);
  builder.add_final_positions_rad(final_positions);
  builder.add_final_tcp_pose(final_pose);
  builder.add_graph_revision(graph);
  builder.add_intent_digest(digest);
  builder.add_path_preview(path_preview);
  builder.add_program_binding_id(program_binding);
  builder.add_program_revision(program_revision);
  if (intent.program_run_id)
    builder.add_program_run_id(intent.program_run_id->value());
  builder.add_receipt_digest(receipt);
  builder.add_request_key(request_key);
  builder.add_required_capability_id(capability);
  builder.add_resolved_tcp(resolved);
  builder.add_retained_bundle_id(bundle);
  builder.add_scene_revision(scene);
  builder.add_schema_version(schema_version);
  builder.add_source_joint_names(names);
  builder.add_start_positions_rad(start_positions);
  builder.add_target(target);
  static const int table_index = sj::TableIndex("MotionPreviewReceipt");
  return SealReceiptDigest(fbb, builder.Finish(), table_index);
}

flatbuffers::Offset<link::CapabilityCommandPreviewReceipt> WriteCapabilityCommandPreviewReceipt(
    Fbb &fbb, const core::CapabilityCommandPreviewResultDTO &preview, const core::OperationIntentDTO &intent,
    const std::string_view intent_digest, const std::optional<RetainedGripperPositionLimits> &limits) {
  const auto &binding = preview.binding;
  // The receipt's shape (checked by its former JSON builder).
  CheckReceipt(binding.resources.size() == 1U, "capability-command preview has no exact scalar resource");
  const auto &resource = binding.resources.front();
  const bool model_backed = resource.source_joint_name.has_value();
  CheckReceipt(binding.command_schema.has_value() &&
                   preview.command_request.gripper_id == binding.command_target_id.value() &&
                   preview.command_request.joint_name == resource.compiled_resource_name &&
                   model_backed == limits.has_value() &&
                   (!limits.has_value() ||
                    (limits->coordinate_kind == resource.coordinate_kind && std::isfinite(limits->lower_position) &&
                     std::isfinite(limits->upper_position) && limits->lower_position <= limits->upper_position &&
                     limits->lower_position <= preview.command_request.target_position &&
                     preview.command_request.target_position <= limits->upper_position)) &&
                   std::isfinite(preview.command_request.target_position),
               "capability-command preview crosses its direct-control binding");
  const auto schema_id = fbb.CreateString(binding.command_schema->command_schema_id.value());
  const auto schema_revision = fbb.CreateString(binding.command_schema->command_schema_revision.value());
  const auto graph = fbb.CreateString(binding.graph_revision.value());
  const auto digest = fbb.CreateString(intent_digest);
  const auto program_binding = fbb.CreateString(binding.program_binding_id.value());
  const auto program_revision = fbb.CreateString(binding.program_revision.value());
  const auto receipt = fbb.CreateString(kUnsealedReceiptDigest);
  const auto request_key = fbb.CreateString(core::RequestKeyText(intent.request_context.request_key));
  const auto capability = fbb.CreateString(intent.participants.front().required_capability_id.value());
  const auto bundle = fbb.CreateString(binding.retained_bundle_id.value());
  const auto schema_version = fbb.CreateString("manyforge.direct_control_capability_command_preview.v3");
  const auto coordinate = fbb.CreateString(model_backed ? *resource.source_joint_name : resource.compiled_resource_name);
  const auto target =
      WriteTargetReference(fbb, binding.controllable_component_id.value(), binding.command_target_id.value());
  link::CapabilityCommandPreviewReceiptBuilder builder(fbb);
  builder.add_command_schema_id(schema_id);
  builder.add_command_schema_revision(schema_revision);
  builder.add_commit_eligible(true);
  builder.add_coordinate_kind(resource.coordinate_kind == core::CoordinateKind::kAngular
                                  ? link::CoordinateKindName::angular_rad
                                  : link::CoordinateKindName::linear_m);
  builder.add_graph_revision(graph);
  builder.add_intent_digest(digest);
  if (limits) {
    builder.add_max_position(limits->upper_position);
    builder.add_min_position(limits->lower_position);
  }
  builder.add_program_binding_id(program_binding);
  builder.add_program_revision(program_revision);
  if (intent.program_run_id)
    builder.add_program_run_id(intent.program_run_id->value());
  builder.add_receipt_digest(receipt);
  builder.add_request_key(request_key);
  builder.add_required_capability_id(capability);
  builder.add_retained_bundle_id(bundle);
  builder.add_schema_version(schema_version);
  builder.add_source_coordinate_name(coordinate);
  builder.add_source_kind(model_backed ? link::CapabilityPreviewSourceKind::model_role
                                       : link::CapabilityPreviewSourceKind::component_local);
  builder.add_target(target);
  builder.add_target_position(preview.command_request.target_position);
  static const int table_index = sj::TableIndex("CapabilityCommandPreviewReceipt");
  return SealReceiptDigest(fbb, builder.Finish(), table_index);
}

flatbuffers::Offset<link::PickPlacePlanningResult>
WritePickPlacePlanningResult(Fbb &fbb, const std::string_view sequence_id, const core::PickPlaceExecutionKindDTO kind,
                             const core::PickPlacePlanningResultDTO &result) {
  flatbuffers::Offset<link::PickCandidate> last;
  if (result.last_attempted_pick_candidate)
    last = WritePickCandidate(fbb, *result.last_attempted_pick_candidate);
  flatbuffers::Offset<link::PickPlacePlan> plan;
  if (result.plan) {
    const auto &planned = *result.plan;
    const auto approach = WriteReportedMotionSpec(fbb, planned.approach_motion);
    const auto descend = WriteReportedMotionSpec(fbb, planned.descend_motion);
    const auto predecessor = WriteProjectionRevision(fbb, planned.predecessor_projection_revision);
    const auto successor = WriteProjectionRevision(fbb, planned.preview_successor_projection_revision);
    const auto retreat = WriteReportedMotionSpec(fbb, planned.retreat_motion);
    link::PickPlacePlanBuilder builder(fbb);
    builder.add_approach_motion_type(approach.first);
    builder.add_approach_motion(approach.second);
    builder.add_descend_motion_type(descend.first);
    builder.add_descend_motion(descend.second);
    builder.add_predecessor_projection_revision(predecessor);
    builder.add_preview_successor_projection_revision(successor);
    builder.add_retreat_motion_type(retreat.first);
    builder.add_retreat_motion(retreat.second);
    plan = builder.Finish();
  }
  const auto reports = TableVector<link::PickCandidateReport>(fbb, result.reports.size(), [&](const std::size_t i) {
    const auto &report = result.reports[i];
    const auto stages =
        TableVector<link::PickCandidateStageReport>(fbb, report.stages.size(), [&](const std::size_t s) {
          const auto &stage = report.stages[s];
          const auto error =
              stage.error ? WriteExecutionError(fbb, *stage.error) : flatbuffers::Offset<link::ExecutionError>();
          return link::CreatePickCandidateStageReport(
              fbb, error, EnumOf<link::PickCandidateStage>("PickCandidateStage", core::to_string(stage.stage)),
              stage.succeeded, stage.trajectory_duration_s, stage.trajectory_waypoint_count);
        });
    return link::CreatePickCandidateReport(fbb, report.candidate_index, stages);
  });
  const auto schema_version = fbb.CreateString("manyforge.pick_place_planning_result.v1");
  const auto object = fbb.CreateString(result.selected_object_id.value());
  const auto sequence = fbb.CreateString(sequence_id);
  link::PickPlacePlanningResultBuilder builder(fbb);
  builder.add_attempted_candidate_count(result.attempted_candidate_count);
  builder.add_kind(kind == core::PickPlaceExecutionKindDTO::kPick ? link::PickPlaceKind::pick
                                                                  : link::PickPlaceKind::place);
  if (!last.IsNull())
    builder.add_last_attempted_candidate(last);
  if (!plan.IsNull())
    builder.add_plan(plan);
  builder.add_reports(reports);
  builder.add_schema_version(schema_version);
  builder.add_selected_object_id(object);
  builder.add_sequence_id(sequence);
  builder.add_status(result.status == core::PickPlacePlanningStatusDTO::kPlanned
                         ? link::PickPlacePlanningStatus::planned
                         : link::PickPlacePlanningStatus::no_feasible_candidate);
  return builder.Finish();
}

// --- [B] target, status, component and I/O writers ---------------------------

flatbuffers::Offset<link::TcpEntryReference> WriteTcpEntryReference(Fbb &fbb, const core::TcpEntryReferenceDTO &entry) {
  const auto target = link::CreateTargetReferenceDirect(fbb, entry.target.component_id.value().c_str(),
                                                        entry.target.command_target_id.value().c_str());
  const auto frame = link::CreateFrameReferenceDirect(fbb, entry.frame.component_id.value().c_str(),
                                                      entry.frame.frame_id.value().c_str());
  return link::CreateTcpEntryReference(fbb, target, frame);
}

flatbuffers::Offset<link::ExecutionIdentity>
WriteExecutionIdentity(Fbb &fbb, const std::uint64_t active_publication_generation,
                       const std::string_view application_start_id, const std::string_view cell_id,
                       const std::string_view graph_revision, const std::string_view retained_bundle_id) {
  const auto start = fbb.CreateString(application_start_id);
  const auto cell = fbb.CreateString(cell_id);
  const auto graph = fbb.CreateString(graph_revision);
  const auto bundle = fbb.CreateString(retained_bundle_id);
  const auto schema = fbb.CreateString(std::string_view("manyforge.execution_identity.v3"));
  return link::CreateExecutionIdentity(fbb, active_publication_generation, start, cell,
                                       link::ControlManagementMode::component_lifecycle, graph, bundle, schema);
}

namespace {
link::IoSignalQuality QualityOf(const core::IoSignalAvailability value) {
  switch (value) {
    case core::IoSignalAvailability::kMissing: return link::IoSignalQuality::missing;
    case core::IoSignalAvailability::kFresh: return link::IoSignalQuality::fresh;
    case core::IoSignalAvailability::kStale: return link::IoSignalQuality::stale;
    case core::IoSignalAvailability::kInvalid: return link::IoSignalQuality::invalid;
    case core::IoSignalAvailability::kUnavailable: return link::IoSignalQuality::unavailable;
  }
  throw std::logic_error("I/O signal availability is invalid");
}

link::IoSignalLivenessMode LivenessOf(const core::IoSignalLivenessMode mode) {
  switch (mode) {
    case core::IoSignalLivenessMode::kInProcess: return link::IoSignalLivenessMode::in_process;
    case core::IoSignalLivenessMode::kPeriodic: return link::IoSignalLivenessMode::periodic;
    case core::IoSignalLivenessMode::kChangeOnly: return link::IoSignalLivenessMode::change_only;
  }
  throw std::invalid_argument("Invalid I/O liveness descriptor");
}

}  // namespace

flatbuffers::Offset<link::IoMatchedSample> WriteIoMatchedSample(Fbb &fbb, const core::IoSignalSampleDTO &sample) {
  const auto &publication = sample.publication;
  if (publication.validity != core::IoSampleValidity::kValid || !publication.value.has_value())
    throw std::logic_error("I/O watch matched sample is invalid");
  const auto sequence = std::to_string(publication.source_sequence);
  return link::CreateIoMatchedSampleDirect(
      fbb, publication.signal_id.controllable_component_id.value().c_str(), publication.signal_id.name.c_str(),
      publication.source_id.value().c_str(), publication.incarnation.value().c_str(), sequence.c_str(),
      *publication.value, U64(sample.received_at_ns));
}

flatbuffers::Offset<link::IoSignalObservation> WriteIoSignalObservation(Fbb &fbb,
                                                                        const core::IoSignalObservationDTO &value) {
  const auto &sample = value.latest_sample;
  const auto &error = value.source_error.has_value() ? value.source_error
                      : sample                       ? sample->publication.error
                                                     : value.source_error;
  flatbuffers::Offset<link::IoSignalLiveness> liveness;
  if (value.descriptor.liveness) {
    const auto mode = *value.descriptor.liveness;
    liveness = link::CreateIoSignalLiveness(
        fbb, LivenessOf(mode),
        mode == core::IoSignalLivenessMode::kChangeOnly
            ? flatbuffers::Optional<link::IoSignalLivenessWarning>(link::IoSignalLivenessWarning::liveness_unproven)
            : flatbuffers::nullopt);
  }
  const auto signal_name = fbb.CreateString(value.descriptor.signal_id.name);
  const auto source_id = fbb.CreateString(value.descriptor.source_id.value());
  const auto source_epoch = value.installed_incarnation ? fbb.CreateString(value.installed_incarnation->value())
                                                        : flatbuffers::Offset<flatbuffers::String>();
  const auto source_sequence = sample ? fbb.CreateString(std::to_string(sample->publication.source_sequence))
                                      : flatbuffers::Offset<flatbuffers::String>();
  const auto continuity = fbb.CreateString(std::to_string(value.continuity_loss_generation));
  const auto error_value = error ? WriteExecutionError(fbb, *error) : flatbuffers::Offset<link::ExecutionError>();
  link::IoSignalObservationBuilder builder(fbb);
  if (!liveness.IsNull()) builder.add_liveness(liveness);
  builder.add_signal_name(signal_name);
  builder.add_value_type(link::IoValueType::bool_);
  if (sample && sample->publication.value.has_value()) builder.add_value(*sample->publication.value);
  builder.add_quality(QualityOf(value.availability));
  builder.add_source_id(source_id);
  if (!source_epoch.IsNull()) builder.add_source_epoch(source_epoch);
  if (!source_sequence.IsNull()) builder.add_source_sequence(source_sequence);
  if (sample && value.evaluated_at_ns >= sample->received_at_ns)
    builder.add_receipt_age_ns(U64(value.evaluated_at_ns - sample->received_at_ns));
  builder.add_continuity_loss_generation(continuity);
  if (!error_value.IsNull()) builder.add_error(error_value);
  return builder.Finish();
}

flatbuffers::Offset<link::IoSignalTargetObservation>
WriteIoSignalTargetObservation(Fbb &fbb, const std::string_view program_binding_id,
                               const std::string_view component_id, const std::string_view signal_name,
                               const core::IoSignalObservationDTO &observation) {
  const auto binding = fbb.CreateString(program_binding_id);
  const auto schema = fbb.CreateString(std::string_view("manyforge.target_observation.v3"));
  const auto component = fbb.CreateString(component_id);
  const auto name = fbb.CreateString(signal_name);
  const auto signal = link::CreateSignalReference(fbb, component, name);
  const auto value = WriteIoSignalObservation(fbb, observation);
  return link::CreateIoSignalTargetObservation(fbb, U64(observation.evaluated_at_ns), binding, schema, signal,
                                               value);
}

flatbuffers::Offset<link::IoSourceCursor> WriteIoSourceCursor(Fbb &fbb, const core::IoSourceCursorDTO &cursor) {
  const auto catalog = std::to_string(cursor.catalog_generation);
  const auto record = std::to_string(cursor.record_sequence);
  return link::CreateIoSourceCursorDirect(fbb, catalog.c_str(), cursor.source_id.value().c_str(), record.c_str());
}

flatbuffers::Offset<link::IoWatchRegistration> WriteIoWatchRegistration(Fbb &fbb,
                                                                        const core::IoWatchRegistrationDTO &value) {
  const auto catalog = fbb.CreateString(std::to_string(value.catalog_generation));
  const auto registration = fbb.CreateString(std::to_string(value.registration_id));
  const auto node = link::CreateNodeAddressDirect(fbb, value.scope.node.node_attempt_id.value(),
                                                  value.scope.node.node_instance_id.value().c_str());
  const auto scope = link::CreateIoWatchScope(fbb, value.scope.program_run_id.value(), node);
  return link::CreateIoWatchRegistration(fbb, catalog, registration, scope);
}

flatbuffers::Offset<link::IoWatchResult> WriteIoWatchResult(Fbb &fbb, const core::IoWatchResultDTO &value) {
  const auto state = [&] {
    switch (value.state) {
      case core::IoWatchState::kPending: return link::IoWatchState::pending;
      case core::IoWatchState::kMatched: return link::IoWatchState::matched;
      case core::IoWatchState::kReleased: return link::IoWatchState::released;
    }
    throw std::logic_error("I/O watch state is invalid");
  }();
  const auto observation = value.observation ? WriteIoSignalObservation(fbb, *value.observation)
                                             : flatbuffers::Offset<link::IoSignalObservation>();
  const auto matched = value.matched_sample ? WriteIoMatchedSample(fbb, *value.matched_sample)
                                            : flatbuffers::Offset<link::IoMatchedSample>();
  return link::CreateIoWatchResult(fbb, state, observation, matched);
}

flatbuffers::Offset<link::IoOutputWriteResult> WriteIoOutputWriteResult(Fbb &fbb, const core::ActionOutcome outcome,
                                                                        const std::optional<core::ActionError> &error) {
  const auto error_value = error ? link::CreateIoOutputWriteErrorDirect(fbb, error->code.c_str(), error->message.c_str())
                                 : flatbuffers::Offset<link::IoOutputWriteError>();
  return link::CreateIoOutputWriteResult(fbb, error_value,
                                         EnumOf<link::ActionOutcome>("ActionOutcome", core::to_string(outcome)));
}

flatbuffers::Offset<link::ComponentStop> WriteComponentStop(Fbb &fbb, const core::ComponentStop &stop) {
  const auto message = fbb.CreateString(stop.message);
  const auto vendor_code = stop.vendor_code ? fbb.CreateString(*stop.vendor_code) : flatbuffers::Offset<flatbuffers::String>();
  const auto vendor_text = stop.vendor_text ? fbb.CreateString(*stop.vendor_text) : flatbuffers::Offset<flatbuffers::String>();
  return link::CreateComponentStop(fbb, EnumOf<link::ComponentStopCode>("ComponentStopCode", core::to_string(stop.code)),
                                   message, U64(stop.since_ns), U64(stop.since_utc_ns), vendor_code, vendor_text);
}

flatbuffers::Offset<link::RuntimeScaleControlSelector>
WriteRuntimeScaleControlSelector(Fbb &fbb, const core::RuntimeScaleControlSelectorDTO &selector) {
  const auto binding = fbb.CreateString(selector.program_binding_id.value());
  if (selector.group_targets.empty()) {
    const auto component = fbb.CreateString(selector.component_id.value());
    const auto target = fbb.CreateString(selector.command_target_id.value());
    return link::CreateRuntimeScaleControlSelector(fbb, binding, component, target);
  }
  const auto targets = TableVector<link::TargetReference>(fbb, selector.group_targets.size(), [&](const std::size_t i) {
    const auto &target = selector.group_targets[i];
    return link::CreateTargetReferenceDirect(fbb, target.component_id.value().c_str(),
                                             target.command_target_id.value().c_str());
  });
  return link::CreateRuntimeScaleControlSelector(fbb, binding, 0, 0, targets);
}

flatbuffers::Offset<link::RuntimeScaleControlAccepted>
WriteRuntimeScaleControlAccepted(Fbb &fbb, const core::RuntimeScaleControlAcceptedDTO &value) {
  const auto request_key = fbb.CreateString(core::RequestKeyText(value.request_key));
  const auto selector = WriteRuntimeScaleControlSelector(fbb, value.selector);
  link::RuntimeScaleControlAcceptedBuilder builder(fbb);
  builder.add_accepted_at_ns(value.accepted_at_ns);  // BATCH-050-ROWS-2 C5: as read
  if (value.active_operation_id) builder.add_active_operation_id(value.active_operation_id->value());
  if (value.active_operation_revision) builder.add_active_operation_revision(value.active_operation_revision->value());
  if (value.active_operation_scale_generation)
    builder.add_active_operation_scale_generation(value.active_operation_scale_generation->value());
  builder.add_control_generation(value.control_generation.value());
  builder.add_replay_status(
      EnumOf<link::RequestReplayStatus>("RequestReplayStatus", core::to_string(value.replay_status)));
  builder.add_request_key(request_key);
  builder.add_requested_scale(value.requested_scale);
  builder.add_selector(selector);
  return builder.Finish();
}

CoordinateValue WriteCoordinatePosition(Fbb &fbb, const core::CoordinatePositionDTO &position) {
  if (const auto *angular = std::get_if<core::AngularPositionDTO>(&position))
    return {link::CoordinatePosition::angular_rad, link::CreateAngularPosition(fbb, angular->value_rad).Union()};
  return {link::CoordinatePosition::linear_m,
          link::CreateLinearPosition(fbb, std::get<core::LinearPositionDTO>(position).value_m).Union()};
}

flatbuffers::Offset<link::Value> WriteValue(Fbb &fbb, const CanonicalValue &value) {
  static const int table = sj::TableIndex("Value");
  return flatbuffers::Offset<link::Value>(sj::FromCanonicalValue(fbb, table, value).o);
}

flatbuffers::Offset<link::CellStopAction> WriteCellStopAction(Fbb &fbb,
                                                              const core::CellStopActionProjectionDTO &value) {
  flatbuffers::Offset<link::CellStopLastCompleted> completed;
  if (value.last_completed) {
    const auto &last = *value.last_completed;
    completed = link::CreateCellStopLastCompleted(
        fbb, last.event_id.value(), StopKindOf(last.applied),
        EnumOf<link::StopEventResult>("StopEventResult", core::to_string(last.result)), last.escalated,
        U64(last.completed_at_ns));
  }
  // `unavailable_reason`: always null (the action is always available).
  const auto unavailable = link::CreateValue(fbb, link::ValueKind::Null);
  return link::CreateCellStopAction(
      fbb, true,
      value.last_event_id ? flatbuffers::Optional<std::uint64_t>(value.last_event_id->value()) : flatbuffers::nullopt,
      completed, unavailable);
}

MotionReferenceValue WriteMotionReference(Fbb &fbb, const core::ReferenceDTO &reference) {
  using Type = core::ReferenceDTO::Type;
  switch (reference.type) {
    case Type::kCellFrame:
      return {link::MotionReference::cell_frame, link::CreateCellFrameReference(fbb).Union()};
    case Type::kComponentFrame: {
      const auto &frame = std::get<core::ProgramFrameReferenceDTO>(reference.id);
      const auto value = link::CreateFrameReferenceDirect(fbb, frame.component_id.value().c_str(),
                                                          frame.frame_id.value().c_str());
      return {link::MotionReference::component_frame, link::CreateComponentFrameReference(fbb, value).Union()};
    }
    case Type::kComponentBody: {
      const auto &body = std::get<core::ProgramCollisionBodyReferenceDTO>(reference.id);
      const auto value = link::CreateComponentBodyRefDirect(fbb, body.component_id.value().c_str(),
                                                            body.collision_body_id.value().c_str());
      return {link::MotionReference::component_body, link::CreateComponentBodyReference(fbb, value).Union()};
    }
    case Type::kSceneResource: {
      const auto id = fbb.CreateString(std::get<core::SceneResourceId>(reference.id).value());
      return {link::MotionReference::scene_resource, link::CreateSceneResourceReference(fbb, id).Union()};
    }
    case Type::kRuntimeObject: {
      const auto id = fbb.CreateString(std::get<core::RuntimeObjectId>(reference.id).value());
      return {link::MotionReference::runtime_object, link::CreateRuntimeObjectReference(fbb, id).Union()};
    }
    case Type::kPose: {
      const auto pose = WritePose(fbb, *reference.pose);
      return {link::MotionReference::pose, link::CreatePoseReference(fbb, pose).Union()};
    }
  }
  throw std::logic_error("motion reference type is invalid");
}

// --- [C] events and event-stream writers -------------------------------------

namespace event_writers {

using StringOffset = flatbuffers::Offset<flatbuffers::String>;

StringOffset OptionalString(Fbb &fbb, const std::optional<std::string> &text) {
  return text ? fbb.CreateString(*text) : StringOffset();
}

/// Every check InterruptRuleEventMetadataFields makes, run before a byte is
/// written (a refusal leaves the builder usable).
void RequireCanonical(const bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}

flatbuffers::Offset<link::ComponentFault> ComponentFault(Fbb &fbb, const core::Fault &fault) {
  const auto message = fbb.CreateString(fault.message);
  const auto vendor_code = OptionalString(fbb, fault.vendor_code);
  const auto vendor_text = OptionalString(fbb, fault.vendor_text);
  flatbuffers::Offset<flatbuffers::Vector<StringOffset>> concerns;
  if (!fault.concerns.empty())
    concerns = StringVector(fbb, fault.concerns.size(), [&](const std::size_t i) { return fault.concerns[i]; });
  // json_map: sorted by key, as the std::map holds them.
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ComponentFaultDetail>>> details;
  if (!fault.details.empty()) {
    auto entry = fault.details.begin();
    details = TableVector<link::ComponentFaultDetail>(fbb, fault.details.size(), [&](std::size_t) {
      const auto &[key, value] = *entry++;
      const auto key_offset = fbb.CreateString(key);
      return link::CreateComponentFaultDetail(fbb, key_offset, fbb.CreateString(value));
    });
  }
  link::ComponentFaultBuilder builder(fbb);
  builder.add_clearable(fault.clearable);
  builder.add_code(EnumOf<link::FaultCode>("FaultCode", core::to_string(fault.code)));
  builder.add_message(message);
  builder.add_operator_action(
      EnumOf<link::FaultOperatorAction>("FaultOperatorAction", core::to_string(fault.operator_action)));
  builder.add_since_ns(U64(fault.since_ns));
  builder.add_since_utc_ns(U64(fault.since_utc_ns));
  if (!vendor_code.IsNull())
    builder.add_vendor_code(vendor_code);
  if (!vendor_text.IsNull())
    builder.add_vendor_text(vendor_text);
  if (!concerns.IsNull())
    builder.add_concerns(concerns);
  if (!details.IsNull())
    builder.add_details(details);
  return builder.Finish();
}

flatbuffers::Offset<link::ComponentReason> Reason(Fbb &fbb, const core::ComponentStateReason &reason) {
  const auto code = fbb.CreateString(reason.code);
  return link::CreateComponentReason(fbb, code, fbb.CreateString(reason.message));
}

flatbuffers::Offset<link::ComponentActionError> ActionError(Fbb &fbb, const core::ActionError &error) {
  const auto code = fbb.CreateString(error.code);
  const auto message = fbb.CreateString(error.message);
  const auto vendor_code = OptionalString(fbb, error.vendor_code);
  const auto vendor_text = OptionalString(fbb, error.vendor_text);
  return link::CreateComponentActionError(fbb, code, message, vendor_code, vendor_text);
}

flatbuffers::Offset<link::ComponentActionResult> ActionResult(Fbb &fbb, const core::ActionResult &result) {
  const auto error = result.error ? ActionError(fbb, *result.error) : flatbuffers::Offset<link::ComponentActionError>();
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ComponentActionPhase>>> phases;
  if (!result.phases.empty())
    phases = TableVector<link::ComponentActionPhase>(fbb, result.phases.size(), [&](const std::size_t i) {
      const auto &phase = result.phases[i];
      const auto component = fbb.CreateString(phase.component_id);
      const auto phase_error =
          phase.error ? ActionError(fbb, *phase.error) : flatbuffers::Offset<link::ComponentActionError>();
      return link::CreateComponentActionPhase(
          fbb, component, EnumOf<link::ComponentActionKind>("ComponentActionKind", core::to_string(phase.action)),
          EnumOf<link::ActionOutcome>("ActionOutcome", core::to_string(phase.outcome)), phase_error);
    });
  return link::CreateComponentActionResult(
      fbb, EnumOf<link::ComponentActionKind>("ComponentActionKind", core::to_string(result.action)),
      U64(result.finished_at_ns), EnumOf<link::ActionOutcome>("ActionOutcome", core::to_string(result.outcome)),
      U64(result.started_at_ns), error, phases);
}

flatbuffers::Offset<link::ComponentState> ComponentState(Fbb &fbb, const core::ComponentState &state) {
  link::ComponentCapability *capability_data = nullptr;
  const auto capabilities = fbb.CreateUninitializedVector(state.capabilities.size(), &capability_data);
  for (std::size_t i = 0U; i < state.capabilities.size(); ++i)
    capability_data[i] =
        EnumOf<link::ComponentCapability>("ComponentCapability", core::to_string(state.capabilities[i]));
  const auto component_id = fbb.CreateString(state.component_id);
  const auto streams = TableVector<link::ComponentStream>(fbb, state.streams.size(), [&](const std::size_t i) {
    const auto &stream = state.streams[i];
    const auto stream_id = fbb.CreateString(stream.stream_id);
    return link::CreateComponentStream(
        fbb, EnumOf<link::StreamFreshness>("StreamFreshness", core::to_string(stream.freshness)), stream_id,
        stream.age_ns ? flatbuffers::Optional<std::uint64_t>(U64(*stream.age_ns)) : flatbuffers::nullopt);
  });
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ComponentDetail>>> details;
  if (!state.details.empty())
    details = TableVector<link::ComponentDetail>(fbb, state.details.size(), [&](const std::size_t i) {
      const auto name = fbb.CreateString(state.details[i].name);
      return link::CreateComponentDetail(fbb, name, fbb.CreateString(state.details[i].value));
    });
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ComponentEndpoint>>> endpoints;
  if (!state.endpoints.empty())
    endpoints = TableVector<link::ComponentEndpoint>(fbb, state.endpoints.size(), [&](const std::size_t i) {
      const auto role = fbb.CreateString(state.endpoints[i].role_id);
      return link::CreateComponentEndpoint(fbb, role, fbb.CreateString(state.endpoints[i].url));
    });
  const auto action =
      state.action ? link::CreateComponentRunningAction(
                         fbb, EnumOf<link::ComponentActionKind>("ComponentActionKind", core::to_string(state.action->action)),
                         U64(state.action->started_at_ns))
                   : flatbuffers::Offset<link::ComponentRunningAction>();
  const auto fault = state.fault ? ComponentFault(fbb, *state.fault) : flatbuffers::Offset<link::ComponentFault>();
  const auto stop = state.stop ? WriteComponentStop(fbb, *state.stop) : flatbuffers::Offset<link::ComponentStop>();
  const auto owner_id = OptionalString(fbb, state.owner_id);
  const auto role = OptionalString(fbb, state.role);
  const auto last_action =
      state.last_action ? ActionResult(fbb, *state.last_action) : flatbuffers::Offset<link::ComponentActionResult>();
  const auto reason = state.reason ? Reason(fbb, *state.reason) : flatbuffers::Offset<link::ComponentReason>();
  link::ComponentStateBuilder builder(fbb);
  builder.add_activity(EnumOf<link::ComponentActivity>("ComponentActivity", core::to_string(state.activity)));
  builder.add_capabilities(capabilities);
  builder.add_component_id(component_id);
  builder.add_lifecycle(EnumOf<link::ComponentLifecycle>("ComponentLifecycle", core::to_string(state.lifecycle)));
  builder.add_observed_at_ns(U64(state.observed_at_ns));
  builder.add_streams(streams);
  if (!details.IsNull())
    builder.add_details(details);
  if (!endpoints.IsNull())
    builder.add_endpoints(endpoints);
  if (!action.IsNull())
    builder.add_action(action);
  if (!fault.IsNull())
    builder.add_fault(fault);
  if (!stop.IsNull())
    builder.add_stop(stop);
  if (!owner_id.IsNull())
    builder.add_owner_id(owner_id);
  if (!role.IsNull())
    builder.add_role(role);
  if (!last_action.IsNull())
    builder.add_last_action(last_action);
  if (!reason.IsNull())
    builder.add_reason(reason);
  return builder.Finish();
}

flatbuffers::Offset<link::CellLatch> CellLatch(Fbb &fbb, const core::CellLatch &latch) {
  const auto causes = TableVector<link::CellLatchCause>(fbb, latch.causes.size(), [&](const std::size_t i) {
    const auto &cause = latch.causes[i];
    const auto component = fbb.CreateString(cause.component_id);
    const auto fault = cause.fault ? ComponentFault(fbb, *cause.fault) : flatbuffers::Offset<link::ComponentFault>();
    const auto stop = cause.stop ? WriteComponentStop(fbb, *cause.stop) : flatbuffers::Offset<link::ComponentStop>();
    const auto reason = cause.reason ? Reason(fbb, *cause.reason) : flatbuffers::Offset<link::ComponentReason>();
    return link::CreateCellLatchCause(
        fbb, component, EnumOf<link::CellLatchCauseKind>("CellLatchCauseKind", core::to_string(cause.kind)), fault,
        stop, reason);
  });
  return link::CreateCellLatch(fbb, causes, latch.latched);
}

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::ExecutionError>>>
Errors(Fbb &fbb, const std::vector<core::ErrorDTO> &errors) {
  return TableVector<link::ExecutionError>(fbb, errors.size(),
                                           [&](const std::size_t i) { return WriteExecutionError(fbb, errors[i]); });
}

link::SignalSampleSource SampleSourceOf(const core::IoSignalSampleSource source) {
  switch (source) {
  case core::IoSignalSampleSource::kDevice: return link::SignalSampleSource::device;
  case core::IoSignalSampleSource::kManyforgeWrite: return link::SignalSampleSource::manyforge_write;
  case core::IoSignalSampleSource::kOutside: return link::SignalSampleSource::outside;
  case core::IoSignalSampleSource::kNotReadable: return link::SignalSampleSource::not_readable;
  }
  return link::SignalSampleSource::device;
}

flatbuffers::Offset<link::SignalSample> SignalSample(Fbb &fbb, const SignalSampleRow &row, const bool age) {
  const auto &sample = row.sample;
  const auto signal_id =
      fbb.CreateString(sample.signal_id.controllable_component_id.value() + "/" + sample.signal_id.name);
  flatbuffers::Offset<link::Value> value;
  if (!sample.value)
    value = link::CreateValue(fbb, link::ValueKind::Null);
  else if (const auto *boolean = std::get_if<bool>(&*sample.value))
    value = link::CreateValue(fbb, link::ValueKind::Bool, *boolean);
  else
    value = link::CreateValue(fbb, link::ValueKind::Number, false, std::get<double>(*sample.value));
  link::SignalSampleBuilder builder(fbb);
  builder.add_fresh(sample.fresh);
  builder.add_signal_id(signal_id);
  builder.add_source(SampleSourceOf(sample.source));
  builder.add_value(value);
  if (age)
    builder.add_age_ns(U64(sample.age_ns));
  if (row.output)
    builder.add_controller_owned(row.controller_owned);
  return builder.Finish();
}

flatbuffers::Offset<link::OperationControlAccepted> ControlAccepted(Fbb &fbb,
                                                                    const core::OperationControlAcceptedDTO &value) {
  const auto request_key = fbb.CreateString(core::RequestKeyText(value.request_key));
  return link::CreateOperationControlAccepted(
      fbb, value.accepted_against_revision.value(), std::max<std::int64_t>(value.accepted_at_ns, 0),
      value.control == core::OperationControlKind::kReset ? link::OperationControlKind::reset
                                                          : link::OperationControlKind::acknowledge_completed,
      value.operation_id.value(), value.operation_revision_after_acceptance.value(),
      EnumOf<link::RequestReplayStatus>("RequestReplayStatus", core::to_string(value.replay_status)), request_key);
}

link::OperationTableFactError FactErrorOf(const core::OperationTableFactError error) {
  switch (error) {
  case core::OperationTableFactError::kNone: return link::OperationTableFactError::none;
  case core::OperationTableFactError::kSameAsTerminalError: return link::OperationTableFactError::same;
  case core::OperationTableFactError::kDifferent: return link::OperationTableFactError::different;
  }
  return link::OperationTableFactError::different;
}

flatbuffers::Offset<link::OperationTableEntry> TableEntry(Fbb &fbb, const core::OperationTableEntryDTO &entry) {
  flatbuffers::Offset<link::OperationTableMonitorStop> monitor_stop;
  if (entry.runtime_monitor_stop) {
    const auto &stop = *entry.runtime_monitor_stop;
    const auto reason = fbb.CreateString(stop.reason.view());
    const auto request_key = fbb.CreateString(core::RequestKeyText(stop.request_key));
    monitor_stop = link::CreateOperationTableMonitorStop(fbb, reason, request_key,
                                                         fbb.CreateString(stop.source_label.view()));
  }
  flatbuffers::Offset<link::OperationTableAlarmFacts> alarm;
  if (entry.complete) {
    const auto participants =
        TableVector<link::OperationTableParticipant>(fbb, entry.participants.size(), [&](const std::size_t i) {
          const auto &participant = entry.participants[i];
          flatbuffers::Offset<link::OperationTableParticipantError> error;
          if (participant.terminal_error)
            error = link::CreateOperationTableParticipantError(
                fbb, OptionalString(fbb, participant.terminal_error_reason));
          flatbuffers::Offset<link::OperationTableTerminalFact> fact;
          if (participant.terminal_fact)
            fact = link::CreateOperationTableTerminalFact(
                fbb,
                EnumOf<link::ParticipantEffectKnowledge>("ParticipantEffectKnowledge",
                                                         core::to_string(participant.terminal_fact->effect)),
                FactErrorOf(participant.terminal_fact->error),
                EnumOf<link::ParticipantExecutionFactKind>("ParticipantExecutionFactKind",
                                                           core::to_string(participant.terminal_fact->kind)));
          return link::CreateOperationTableParticipant(fbb, participant.execution_scope,
                                                       StateNameOf(participant.state), error, fact);
        });
    const auto binding = fbb.CreateString(entry.program_binding_id);
    const auto resources = StringVector(fbb, entry.resources.size(),
                                        [&](const std::size_t i) -> const std::string & { return entry.resources[i].value(); });
    flatbuffers::Offset<link::OperationTableError> terminal_error;
    if (entry.terminal_error) {
      const auto &error = *entry.terminal_error;
      const auto code = fbb.CreateString(error.code);
      const auto message = fbb.CreateString(error.message);
      terminal_error = link::CreateOperationTableError(fbb, code, message, error.message_truncated,
                                                       OptionalString(fbb, error.reason));
    }
    alarm = link::CreateOperationTableAlarmFacts(
        fbb, participants, binding,
        entry.program_run_id ? flatbuffers::Optional<std::uint64_t>(entry.program_run_id->value())
                             : flatbuffers::nullopt,
        entry.resource_total, resources, terminal_error);
  }
  link::OperationTableEntryBuilder builder(fbb);
  builder.add_complete(entry.complete);
  builder.add_operation_id(entry.operation_id.value());
  builder.add_operation_revision(entry.operation_revision.value());
  if (entry.pending_control)
    builder.add_pending_control(*entry.pending_control == core::OperationControlKind::kReset
                                    ? link::OperationControlKind::reset
                                    : link::OperationControlKind::acknowledge_completed);
  if (!monitor_stop.IsNull())
    builder.add_runtime_monitor_stop(monitor_stop);
  builder.add_state(StateNameOf(entry.state));
  if (entry.stop_event_id)
    builder.add_stop_event_id(entry.stop_event_id->value());
  if (!alarm.IsNull())
    builder.add_alarm(alarm);
  return builder.Finish();
}

flatbuffers::Offset<link::ResidentOperation> Resident(Fbb &fbb, const core::OperationTableResidentDTO &row) {
  const auto &projection = row.projection;
  const auto last_control = projection.last_control ? ControlAccepted(fbb, *projection.last_control)
                                                    : flatbuffers::Offset<link::OperationControlAccepted>();
  // The 16 KiB bound of one resident operation, read over the bytes it
  // takes in the builder: above it the row's operation is null (a reader
  // then reads that operation) and its bytes stay unreferenced.
  const auto before = fbb.GetSize();
  auto operation = WriteOperationTableState(fbb, projection.operation);
  if (fbb.GetSize() - before > core::kOperationTableMaximumResidentOperationBytes)
    operation = 0;
  flatbuffers::Offset<link::ResidentRecoveryAssessment> assessment;
  if (row.recovery_assessment) {
    const auto reason = fbb.CreateString(row.recovery_assessment->reason_code);
    assessment = link::CreateResidentRecoveryAssessment(
        fbb, row.recovery_assessment->assessment_revision, reason,
        EnumOf<link::RecoveryAssessmentStatus>(
            "RecoveryAssessmentStatus", core::recovery_assessment_status_name(row.recovery_assessment->status)));
  }
  link::ResidentOperationBuilder builder(fbb);
  builder.add_control_pending(projection.control_pending);
  if (!last_control.IsNull())
    builder.add_last_control(last_control);
  if (!operation.IsNull())
    builder.add_operation(operation);
  builder.add_operation_id(projection.operation.operation_id.value());
  if (!assessment.IsNull())
    builder.add_recovery_assessment(assessment);
  return builder.Finish();
}

/// The applied context of the waiting and verified-empty catalogs.
void RequireAppliedContext(const core::IoRuleAppliedContextDTO &context) {
  const auto identity = [](const auto &id) { return !id.empty() && id.value().find('\0') == std::string::npos; };
  RequireCanonical(identity(context.retained_bundle_id) && identity(context.graph_revision) &&
                       context.active_publication_generation.nonzero() &&
                       context.active_publication_generation.value() <= 9'007'199'254'740'991ULL,
                   "rule metadata has no exact successful Applied context");
}

void RequireRules(const std::vector<core::IoActivationRulePolicyBindingDTO> &rules, const bool waiting_only) {
  std::optional<core::InterruptPolicyId> previous;
  for (const auto &rule : rules) {
    RequireCanonical(!rule.policy_id.empty() && rule.policy_id.value().find('\0') == std::string::npos &&
                         (!previous || *previous < rule.policy_id),
                     "rule catalog IDs are not canonical");
    previous = rule.policy_id;
    RequireCanonical(!waiting_only || (!rule.waiting_for_program_keys.empty() && rule.required_signal_sources.empty()),
                     "no-service waiting rule has an actual signal dependency");
    if (rule.waiting_for_program_keys.empty())
      continue;
    RequireCanonical(!rule.condition, "waiting rule has a checked condition");
    std::string previous_key;
    for (const auto &key : rule.waiting_for_program_keys) {
      RequireCanonical(!key.empty() && key.find('\0') == std::string::npos && previous_key < key,
                       "waiting rule keys are not canonical");
      previous_key = key;
    }
  }
}

struct RuleLists {
  flatbuffers::Offset<flatbuffers::Vector<StringOffset>> rule_ids;
  flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::WaitingRule>>> waiting;
};

RuleLists WriteRules(Fbb &fbb, const std::vector<core::IoActivationRulePolicyBindingDTO> &rules) {
  RuleLists lists;
  lists.rule_ids =
      StringVector(fbb, rules.size(), [&](const std::size_t i) -> const std::string & { return rules[i].policy_id.value(); });
  const auto waiting = static_cast<std::size_t>(std::count_if(
      rules.begin(), rules.end(), [](const auto &rule) { return !rule.waiting_for_program_keys.empty(); }));
  if (waiting == 0U)
    return lists;
  auto rule = rules.begin();
  lists.waiting = TableVector<link::WaitingRule>(fbb, waiting, [&](std::size_t) {
    while (rule->waiting_for_program_keys.empty())
      ++rule;
    const auto &keys = rule->waiting_for_program_keys;
    const auto rule_id = fbb.CreateString(rule->policy_id.value());
    const auto key_vector =
        StringVector(fbb, keys.size(), [&](const std::size_t i) -> const std::string & { return keys[i]; });
    ++rule;
    return link::CreateWaitingRule(fbb, rule_id, key_vector);
  });
  return lists;
}

flatbuffers::Offset<link::InterruptRuleCatalog> AppliedCatalog(Fbb &fbb, const core::IoRuleAppliedContextDTO &context,
                                                               const link::InterruptRuleCatalogStatus status,
                                                               const RuleLists &lists) {
  const auto bundle = fbb.CreateString(context.retained_bundle_id.value());
  const auto graph = fbb.CreateString(context.graph_revision.value());
  link::InterruptRuleCatalogBuilder builder(fbb);
  builder.add_status(status);
  builder.add_active_publication_generation(context.active_publication_generation.value());
  builder.add_bundle(bundle);
  builder.add_graph(graph);
  if (!lists.rule_ids.IsNull())
    builder.add_rule_ids(lists.rule_ids);
  if (!lists.waiting.IsNull())
    builder.add_waiting_for_program(lists.waiting);
  return builder.Finish();
}

flatbuffers::Offset<link::InterruptRuleStateBaseline> PendingBaseline(Fbb &fbb) {
  return link::CreateInterruptRuleStateBaseline(fbb, link::InterruptRuleBaselineStatus::projection_pending);
}

flatbuffers::Offset<link::GlobalRuleState> RuleState(Fbb &fbb, const core::IoRuleStateDTO &row) {
  const auto rule_id = fbb.CreateString(row.rule_id.value());
  flatbuffers::Offset<link::RuleTriggeringAcquisition> acquisition;
  if (row.triggering_acquisition) {
    const auto &a = *row.triggering_acquisition;
    const auto source_id = fbb.CreateString(a.source_id.value());
    const auto epoch = fbb.CreateString(a.incarnation.value());
    const auto sequence = fbb.CreateString(std::to_string(a.source_sequence));
    acquisition = link::CreateRuleTriggeringAcquisition(fbb, source_id, epoch, sequence,
                                                        WriteIoSourceCursor(fbb, a.source_cursor));
  }
  const auto unavailable = row.unavailable_reason ? WriteExecutionError(fbb, *row.unavailable_reason)
                                                  : flatbuffers::Offset<link::ExecutionError>();
  return link::CreateGlobalRuleState(
      fbb, rule_id, EnumOf<link::GlobalRuleStateKind>("GlobalRuleStateKind", core::io_global_rule_state_token(row.state)),
      acquisition, unavailable);
}

}  // namespace event_writers

ComponentModelOffsets WriteComponentModel(Fbb &fbb, const ComponentModelFacts &facts) {
  ComponentModelOffsets offsets;
  offsets.cell_latch = event_writers::CellLatch(fbb, facts.cell_latch);
  offsets.component_states = TableVector<link::ComponentState>(
      fbb, facts.component_states.size(),
      [&](const std::size_t i) { return event_writers::ComponentState(fbb, facts.component_states[i]); });
  offsets.rule_holds = event_writers::Errors(fbb, facts.rule_holds);
  offsets.execution_blocks = event_writers::Errors(fbb, facts.execution_blocks);
  offsets.signal_samples = TableVector<link::SignalSample>(fbb, facts.signal_samples.size(), [&](const std::size_t i) {
    return event_writers::SignalSample(fbb, facts.signal_samples[i], facts.control);
  });
  if (facts.control) {
    offsets.required_signal_ids =
        StringVector(fbb, facts.required_signal_ids.size(),
                     [&](const std::size_t i) -> const std::string & { return facts.required_signal_ids[i]; });
    offsets.program_motion_component_ids =
        StringVector(fbb, facts.program_motion_component_ids.size(),
                     [&](const std::size_t i) -> const std::string & { return facts.program_motion_component_ids[i]; });
  }
  return offsets;
}

flatbuffers::Offset<link::RuntimeFaults> WriteRuntimeFaults(Fbb &fbb, const RuntimeFaultFacts &faults) {
  flatbuffers::Offset<link::OperationJournalWriteFault> journal;
  if (faults.operation_journal_write_fault) {
    const auto &fault = *faults.operation_journal_write_fault;
    const auto write_kind = fbb.CreateString(fault.write_kind);
    const auto error = WriteExecutionError(fbb, fault.error);
    const auto request_key =
        fault.request_key ? fbb.CreateString(core::RequestKeyText(*fault.request_key)) : event_writers::StringOffset();
    const auto scope = fault.execution_scope ? WriteNodeAddress(fbb, *fault.execution_scope)
                                             : flatbuffers::Offset<link::NodeAddress>();
    link::OperationJournalWriteFaultBuilder builder(fbb);
    builder.add_write_kind(write_kind);
    builder.add_error(error);
    if (fault.operation_id)
      builder.add_operation_id(fault.operation_id->value());
    if (fault.operation_revision)
      builder.add_operation_revision(fault.operation_revision->value());
    if (!request_key.IsNull())
      builder.add_request_key(request_key);
    if (fault.program_run_id)
      builder.add_program_run_id(fault.program_run_id->value());
    if (!scope.IsNull())
      builder.add_execution_scope(scope);
    // OD-215: the journal queue's "full" level for the Headless disk check.
    builder.add_queue_full(fault.queue_full);
    journal = builder.Finish();
  }
  flatbuffers::Offset<link::ProgramRunnerLoss> runner;
  if (faults.program_runner_loss) {
    const auto &loss = *faults.program_runner_loss;
    if (!core::ValidateProgramRunnerContactLoss(loss).ok())
      throw std::runtime_error("Program Runner loss snapshot is invalid");
    const auto &cycle = loss.established_cycle;
    // As ProgramRunnerLossValue: the settlement reference and the accepted
    // reset are not carried (null).
    link::EstablishedCycleBuilder cycle_builder(fbb);
    cycle_builder.add_cycle_generation(cycle.cycle_generation);
    cycle_builder.add_state(EnumOf<link::ProgramCycleState>("ProgramCycleState", core::to_string(cycle.state)));
    if (cycle.program_run_id)
      cycle_builder.add_program_run_id(cycle.program_run_id->value());
    if (cycle.cycle_claim_generation)
      cycle_builder.add_cycle_claim_generation(cycle.cycle_claim_generation->value());
    const auto established = cycle_builder.Finish();
    const auto start = fbb.CreateString(core::FormatApplicationStartId(faults.application_start_id).data(), 16U);
    const auto predicate = fbb.CreateString(loss.failure_predicate);
    const auto message = fbb.CreateString(loss.message);
    const auto fault_code = event_writers::OptionalString(fbb, loss.fault_code);
    runner = link::CreateProgramRunnerLoss(fbb, start, predicate, message, fault_code, established);
  }
  flatbuffers::Offset<link::KernelInternalFault> internal;
  if (faults.kernel_internal_fault)
    internal = link::CreateKernelInternalFault(fbb, fbb.CreateString(faults.kernel_internal_fault->reason_code),
                                               faults.kernel_internal_fault->later_count);
  return link::CreateRuntimeFaults(fbb, journal, runner, internal);
}

InterruptRuleOffsets WriteInterruptRuleFields(Fbb &fbb,
                                              const std::optional<core::IoRuleStateProjectionDTO> &actual) {
  using event_writers::RequireCanonical;
  if (!actual)
    return {};
  if (actual->waiting_for_program) {
    const auto &waiting = *actual->waiting_for_program;
    RequireCanonical(actual->status == core::IoRuleStateProjectionStatusDTO::kPending && !actual->catalog &&
                         !actual->baseline && !actual->verified_empty && !waiting.rules.empty(),
                     "waiting rule projection has an incompatible state snapshot");
    event_writers::RequireAppliedContext(waiting.context);
    event_writers::RequireRules(waiting.rules, true);
    const auto lists = event_writers::WriteRules(fbb, waiting.rules);
    InterruptRuleOffsets offsets;
    offsets.catalog = event_writers::AppliedCatalog(fbb, waiting.context,
                                                    link::InterruptRuleCatalogStatus::waiting_for_program, lists);
    offsets.baseline = event_writers::PendingBaseline(fbb);
    return offsets;
  }
  if (actual->verified_empty) {
    RequireCanonical(actual->status == core::IoRuleStateProjectionStatusDTO::kReady && !actual->catalog &&
                         !actual->baseline,
                     "verified-empty rule projection has no exact successful Applied context");
    event_writers::RequireAppliedContext(*actual->verified_empty);
    return {event_writers::AppliedCatalog(fbb, *actual->verified_empty,
                                          link::InterruptRuleCatalogStatus::verified_empty, {}),
            {}};
  }
  RequireCanonical(actual->catalog != nullptr, "rule projection has no actual catalog");
  const auto &catalog = *actual->catalog;
  const auto &context = catalog.context;
  RequireCanonical(!core::io_rule_state_context_field_error(context), "rule catalog context is invalid");
  event_writers::RequireRules(catalog.rules, false);
  const bool waiting = std::any_of(catalog.rules.begin(), catalog.rules.end(),
                                   [](const auto &rule) { return !rule.waiting_for_program_keys.empty(); });
  RequireCanonical(!waiting || (!catalog.program_binding_id &&
                                actual->status == core::IoRuleStateProjectionStatusDTO::kPending),
                   "waiting rules have an Applied Program or a fabricated ready cut");
  {
    std::string previous_key;
    for (const auto &key : catalog.referenced_program_blackboard_keys) {
      RequireCanonical(!key.empty() && key.find('\0') == std::string::npos && previous_key < key,
                       "rule catalog key union is not canonical");
      previous_key = key;
    }
  }
  const bool pending = actual->status == core::IoRuleStateProjectionStatusDTO::kPending;
  if (pending) {
    RequireCanonical(!actual->baseline, "pending rule projection has a ready baseline");
  } else {
    RequireCanonical(actual->status == core::IoRuleStateProjectionStatusDTO::kReady && actual->baseline &&
                         actual->baseline->context == context &&
                         !core::io_rule_state_baseline_field_error(*actual->baseline),
                     "ready rule baseline does not match its catalog");
    const auto &states = actual->baseline->states;
    RequireCanonical(states.size() == catalog.rules.size(), "rule baseline omits actual catalog rows");
    for (std::size_t index = 0; index < states.size(); ++index) {
      RequireCanonical(states[index].rule_id == catalog.rules[index].policy_id,
                       "rule baseline relabels catalog membership");
      RequireCanonical(!core::io_rule_state_field_error(context, states[index]), "global rule state is invalid");
    }
  }
  // Checked: written.
  const auto catalog_generation = fbb.CreateString(std::to_string(context.catalog_generation));
  const auto bundle = fbb.CreateString(context.retained_bundle_id.value());
  const auto graph = fbb.CreateString(context.graph_revision.value());
  const auto lists = event_writers::WriteRules(fbb, catalog.rules);
  const auto keys = StringVector(fbb, catalog.referenced_program_blackboard_keys.size(),
                                 [&](const std::size_t i) -> const std::string & {
                                   return catalog.referenced_program_blackboard_keys[i];
                                 });
  link::InterruptRuleCatalogBuilder catalog_builder(fbb);
  catalog_builder.add_catalog_generation(catalog_generation);
  catalog_builder.add_active_publication_generation(context.active_publication_generation.value());
  catalog_builder.add_bundle(bundle);
  catalog_builder.add_graph(graph);
  catalog_builder.add_rule_ids(lists.rule_ids);
  if (!lists.waiting.IsNull())
    catalog_builder.add_waiting_for_program(lists.waiting);
  catalog_builder.add_referenced_program_blackboard_keys(keys);
  InterruptRuleOffsets offsets;
  offsets.catalog = catalog_builder.Finish();
  if (pending) {
    offsets.baseline = event_writers::PendingBaseline(fbb);
    return offsets;
  }
  const auto &states = actual->baseline->states;
  const auto rows = TableVector<link::GlobalRuleState>(
      fbb, states.size(), [&](const std::size_t i) { return event_writers::RuleState(fbb, states[i]); });
  const auto snapshot_generation = fbb.CreateString(std::to_string(context.catalog_generation));
  const auto snapshot_bundle = fbb.CreateString(context.retained_bundle_id.value());
  const auto snapshot_graph = fbb.CreateString(context.graph_revision.value());
  const auto snapshot = link::CreateInterruptRuleSnapshot(fbb, snapshot_generation,
                                                          context.active_publication_generation.value(),
                                                          snapshot_bundle, snapshot_graph, rows);
  offsets.baseline =
      link::CreateInterruptRuleStateBaseline(fbb, link::InterruptRuleBaselineStatus::ready, snapshot);
  return offsets;
}

flatbuffers::Offset<link::OperationTable> WriteOperationTable(Fbb &fbb, const core::OperationTableDTO &table) {
  const auto faulted = TableVector<link::OperationTableEntry>(
      fbb, table.faulted.size(), [&](const std::size_t i) { return event_writers::TableEntry(fbb, table.faulted[i]); });
  // OD-213: every resident operation with the `read` reply's members but
  // `resident` (true for each) and `active_tcp` (the state's own baseline);
  // OD-396: and its published recovery assessment (null before the first).
  const auto resident = TableVector<link::ResidentOperation>(
      fbb, table.resident.size(), [&](const std::size_t i) { return event_writers::Resident(fbb, table.resident[i]); });
  return link::CreateOperationTable(fbb, table.change, faulted, table.faulted_total, resident, table.resident_total);
}

flatbuffers::Offset<link::OperationEvent> WriteOperationEvent(Fbb &fbb, const core::OperationJournalEventDTO &event) {
  static const int table = sj::TableIndex("OperationEvent");
  // The row as stored: its payload is the journal's canonical JSON
  // (identity-digested by payload_digest), read here at the disk edge.
  auto payload = content_identity::parse_canonical_json(event.payload_json);
  if (content_identity::canonical_json(payload) != event.payload_json)
    throw std::runtime_error("durable operation event payload is not canonical JSON");
  CanonicalValue::Object row{
      {"occurred_at_ns", content_identity::nonnegative_int64_value(event.occurred_at_ns)},
      {"occurred_at_wall", CanonicalValue(event.occurred_at_wall)},
      {"operation_id", event.operation_id ? CanonicalValue(static_cast<double>(event.operation_id->value()))
                                          : CanonicalValue(nullptr)},
      {"operation_revision", event.operation_revision
                                 ? CanonicalValue(static_cast<double>(event.operation_revision->value()))
                                 : CanonicalValue(nullptr)},
      {"payload", std::move(payload)},
      {"payload_digest", CanonicalValue(event.payload_digest)},
      {"record_kind", CanonicalValue(event.record_kind)},
      {"request_key",
       event.request_key ? CanonicalValue(core::RequestKeyText(*event.request_key)) : CanonicalValue(nullptr)},
      {"sequence", CanonicalValue(static_cast<double>(event.sequence))},
  };
  return flatbuffers::Offset<link::OperationEvent>(sj::FromCanonicalValue(fbb, table, CanonicalValue(std::move(row))).o);
}

flatbuffers::Offset<link::OperationEventPage> WriteOperationEventPage(Fbb &fbb,
                                                                      const core::OperationJournalEventPageDTO &page) {
  const auto events = TableVector<link::OperationEvent>(
      fbb, page.events.size(), [&](const std::size_t i) { return WriteOperationEvent(fbb, page.events[i]); });
  const auto schema = fbb.CreateString("manyforge.execution_event_page.v3");
  return link::CreateOperationEventPage(fbb, events, page.has_more, page.next_after_sequence, schema);
}

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::OperationProgress>>>
WriteOperationProgress(Fbb &fbb, const std::span<const OperationProgressRow> rows) {
  return TableVector<link::OperationProgress>(fbb, rows.size(), [&](const std::size_t i) {
    return link::CreateOperationProgress(fbb, rows[i].operation_id, rows[i].operation_revision, rows[i].progress);
  });
}

static_assert(static_cast<int>(link::PlanningJobState::accepted) == static_cast<int>(PlanningJobState::kAccepted) &&
              static_cast<int>(link::PlanningJobState::planning) == static_cast<int>(PlanningJobState::kPlanning) &&
              static_cast<int>(link::PlanningJobState::done) == static_cast<int>(PlanningJobState::kDone) &&
              static_cast<int>(link::PlanningJobState::failed) == static_cast<int>(PlanningJobState::kFailed) &&
              static_cast<int>(link::PlanningJobState::cancelled) == static_cast<int>(PlanningJobState::kCancelled));

flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<link::PlanningJobStreamRow>>>
WritePlanningJobStreamRows(Fbb &fbb, const std::span<const PlanningJobStreamRow> rows) {
  return TableVector<link::PlanningJobStreamRow>(fbb, rows.size(), [&](const std::size_t i) {
    const auto &row = rows[i];
    const auto job_id = fbb.CreateString(row.job_id);
    return link::CreatePlanningJobStreamRow(
        fbb, job_id, row.pick ? link::PickPlaceKind::pick : link::PickPlaceKind::place,
        row.program_run_id ? flatbuffers::Optional<std::uint64_t>(row.program_run_id->value()) : flatbuffers::nullopt,
        static_cast<link::PlanningJobState>(row.state));
  });
}

}  // namespace manyforge::roboplan_backend::host_detail::typed_values
