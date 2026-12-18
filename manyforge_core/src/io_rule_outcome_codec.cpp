#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/flatbuffer_table_vector.hpp>
#include <manyforge_core/io_rule_outcome_codec.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace manyforge::core {
namespace {
using Fbb = flatbuffers::FlatBufferBuilder;
constexpr std::uint64_t kSafe = 9'007'199'254'740'991ULL;

// ManyForge's own checks throw the typed problem (OD-516 (3.1)): the member
// path where the check knows it; the row index is added at the boundary.
[[noreturn]] void bad(std::string_view path, ProblemKind kind) {
  throw ProblemError(std::string(path), kind);
}
void require(bool value, std::string_view path, ProblemKind kind) {
  if (!value) bad(path, kind);
}

// --- domain checks (hand-written: no schema expresses them) ------------------
//     The same checks, problem kinds and paths as the JSON codec they come
//     from (OD-497 (23)).

void identity(const std::string& s) {
  require(!s.empty() && s.find('\0') == std::string::npos, "", ProblemKind::invalid_identifier);
}
template <class T>
void identity_of(const T& id) {
  identity(id.value());
}
void count(std::uint64_t n, bool positive = true) {
  require(!positive || n != 0U, "", ProblemKind::out_of_range);
}
void number(std::uint64_t n, bool positive = true) {
  require(n <= kSafe && (!positive || n), "", ProblemKind::out_of_range);
}
void time(TimePoint n) { require(n >= 0, "", ProblemKind::out_of_range); }
// OD-511 (a): a rule row's, sample's, evaluation's or source loss's error
// leaves the Kernel as its code and reason only ({code, reason}, the
// ErrorCodeReason form); the whole error stays once in the participant's
// terminal_error / terminal_fact.error.
void check_error(const std::optional<ErrorDTO>& e) {
  if (e) require(!e->code.empty(), "error.code", ProblemKind::empty);
}
void check_cursor(const IoSourceCursorDTO& c) { identity_of(c.source_id); }
void check_registration(const IoRuleRegistrationDTO& r) {
  count(r.registration_id);
  identity_of(r.policy_id);
  const auto* s = std::get_if<IoOperationRuleScopeDTO>(&r.scope);
  // Outcome rows are operation-scoped (checked first by check_outcome).
  require(s != nullptr, "registration.scope.kind", ProblemKind::mismatch);
  number(s->operation_id.value());
  number(s->operation_revision.value());
  identity_of(s->controllable_component_id);
  identity_of(s->command_target_id);
  count(s->preparation_id);
  identity_of(s->prepared_contract_digest);
  identity_of(s->motion_interrupt_scope_id);
}
void check_sample(const IoSignalSampleDTO& s) {
  const auto& p = s.publication;
  require(p.validity == IoSampleValidity::kValid || p.validity == IoSampleValidity::kInvalid ||
              p.validity == IoSampleValidity::kUnavailable,
          "sample.validity", ProblemKind::invalid_value);
  require((p.validity == IoSampleValidity::kValid) == p.value.has_value(),
          "sample.value", ProblemKind::mismatch);
  identity_of(p.signal_id.controllable_component_id);
  identity(p.signal_id.name);
  identity_of(p.source_id);
  identity_of(p.incarnation);
  count(p.source_sequence);
  check_error(p.error);
  time(s.received_at_ns);
}
void check_bb_scope(const IoProgramBlackboardScopeDTO& s) {
  require(s.claim_generation.has_value() == s.program_run_id.has_value(),
          "blackboard.scope.claim_generation", ProblemKind::incomplete);
  identity_of(s.program_binding_id);
  number(s.active_publication_generation.value());
  number(s.cycle_generation);
  if (s.claim_generation) number(s.claim_generation->value());
  if (s.program_run_id) number(s.program_run_id->value());
}
void check_bb_value(const IoBlackboardValueDTO& v) {
  require(v.value.has_value(), "blackboard.values.value", ProblemKind::missing);
  bool kind = false;
  switch (v.value_kind) {
    case IoConditionValueKind::kBoolean:
      require(std::holds_alternative<bool>(*v.value), "blackboard.values.value", ProblemKind::wrong_type);
      kind = true;
      break;
    case IoConditionValueKind::kInt64:
      require(std::holds_alternative<std::int64_t>(*v.value), "blackboard.values.value", ProblemKind::wrong_type);
      kind = true;
      break;
    case IoConditionValueKind::kFloat64:
      require(std::holds_alternative<double>(*v.value) && std::isfinite(std::get<double>(*v.value)),
              "blackboard.values.value", ProblemKind::wrong_type);
      kind = true;
      break;
    case IoConditionValueKind::kString:
      require(std::holds_alternative<std::string>(*v.value), "blackboard.values.value", ProblemKind::wrong_type);
      kind = true;
      break;
  }
  require(kind, "blackboard.values.value_type", ProblemKind::invalid_value);
  identity(v.name);
}
void check_bb_trip(const IoBlackboardTripEvidenceDTO& b) {
  require(!b.values.empty(), "blackboard.values", ProblemKind::empty);
  std::string previous;
  for (const auto& v : b.values) {
    require(v && v->name > previous, "blackboard.values", ProblemKind::not_canonical);
    previous = v->name;
    check_bb_value(*v);
  }
  check_bb_scope(b.scope);
  identity_of(b.source_id);
  identity_of(b.incarnation);
  count(b.message_sequence);
  time(b.trusted_received_at_ns);
}
void check_bb_loss(const IoBlackboardSourceLossEvidenceDTO& b) {
  check_bb_scope(b.scope);
  identity_of(b.source_id);
  identity_of(b.incarnation);
  if (b.unavailable_key) identity(*b.unavailable_key);
}
void check_barrier(const IoIngressLossBarrierDTO& b) {
  require(b.first_received_at_ns <= b.last_received_at_ns, "ingress_barrier.last_received_at_ns",
          ProblemKind::out_of_range);
  identity_of(b.source_id);
  identity_of(b.incarnation);
  time(b.first_received_at_ns);
  time(b.last_received_at_ns);
}
bool known(IoSourceLossReason k) {
  switch (k) {
    case IoSourceLossReason::kSequenceGap:
    case IoSourceLossReason::kDisconnected:
    case IoSourceLossReason::kIncarnationChanged:
    case IoSourceLossReason::kIngressOverflow:
    case IoSourceLossReason::kIngressLoss:
    case IoSourceLossReason::kSenderDeclaredLost:
      return true;
  }
  return false;
}
void check_source_loss(const IoSourceLossDTO& l) {
  require(l.first_lost_source_sequence.has_value() == l.last_lost_source_sequence.has_value(),
          "source_loss.first_lost_source_sequence", ProblemKind::incomplete);
  if (l.first_lost_source_sequence)
    require(*l.first_lost_source_sequence <= *l.last_lost_source_sequence,
            "source_loss.last_lost_source_sequence", ProblemKind::out_of_range);
  require(known(l.reason), "source_loss.reason", ProblemKind::invalid_value);
  if (l.first_lost_source_sequence) count(*l.first_lost_source_sequence);
  if (l.last_lost_source_sequence) count(*l.last_lost_source_sequence);
  check_error(l.error);
  if (l.ingress_barrier) check_barrier(*l.ingress_barrier);
}
bool known(IoRuleSourceFailureKind k) {
  switch (k) {
    case IoRuleSourceFailureKind::kContinuityLoss:
    case IoRuleSourceFailureKind::kMissing:
    case IoRuleSourceFailureKind::kStale:
    case IoRuleSourceFailureKind::kInvalid:
    case IoRuleSourceFailureKind::kUnavailable:
      return true;
  }
  return false;
}
void cursor_registration(const IoSourceCursorDTO& c, const IoRuleRegistrationDTO& r) {
  require(c.catalog_generation == r.catalog_generation,
          "cursor.catalog_generation", ProblemKind::mismatch);
}
void check_trip(const IoRuleTripEvidenceDTO& t) {
  std::set<IoSignalId> names;
  std::set<InterruptSourceId> sources;
  for (const auto& s : t.matched_samples) {
    require(s.publication.validity == IoSampleValidity::kValid && s.publication.value &&
                s.received_at_ns <= t.evaluated_at_ns &&
                names.insert(s.publication.signal_id).second,
            "evidence.trip.matched_samples", ProblemKind::invalid_value);
    check_sample(s);
  }
  for (const auto& c : t.source_cursors) {
    cursor_registration(c, t.registration);
    require(sources.insert(c.source_id).second, "evidence.trip.source_cursors", ProblemKind::duplicate);
    check_cursor(c);
  }
  std::map<InterruptSourceId, IoSourceIncarnation> incarnations;
  for (const auto& s : t.matched_samples) {
    require(sources.contains(s.publication.source_id), "evidence.trip.matched_samples",
            ProblemKind::unknown_reference);
    const auto [found, inserted] =
        incarnations.emplace(s.publication.source_id, s.publication.incarnation);
    require(inserted || found->second == s.publication.incarnation,
            "evidence.trip.matched_samples", ProblemKind::mismatch);
  }
  if (t.triggering_acquisition) {
    const auto& a = *t.triggering_acquisition;
    cursor_registration(a.source_cursor, t.registration);
    require(a.source_id == a.source_cursor.source_id && sources.contains(a.source_id),
            "evidence.trip.triggering_acquisition.source_id", ProblemKind::mismatch);
    const auto c = std::find(t.source_cursors.begin(), t.source_cursors.end(), a.source_cursor);
    require(c != t.source_cursors.end(), "evidence.trip.triggering_acquisition.source_cursor",
            ProblemKind::unknown_reference);
    if (const auto found = incarnations.find(a.source_id); found != incarnations.end())
      require(found->second == a.incarnation, "evidence.trip.triggering_acquisition.source_epoch",
              ProblemKind::mismatch);
    identity_of(a.source_id);
    identity_of(a.incarnation);
    count(a.source_sequence);
    check_cursor(a.source_cursor);
  }
  check_registration(t.registration);
  time(t.evaluated_at_ns);
  if (t.blackboard) {
    const auto& b = *t.blackboard;
    require(sources.contains(b.source_id) && b.trusted_received_at_ns <= t.evaluated_at_ns,
            "evidence.trip.blackboard", ProblemKind::mismatch);
    if (t.triggering_acquisition && t.triggering_acquisition->source_id == b.source_id)
      require(t.triggering_acquisition->incarnation == b.incarnation &&
                  t.triggering_acquisition->source_sequence == b.message_sequence,
              "evidence.trip.blackboard.message_sequence", ProblemKind::mismatch);
    check_bb_trip(b);
  }
}
void check_loss(const IoRuleSourceLossEvidenceDTO& l) {
  cursor_registration(l.cursor, l.registration);
  require(l.cursor.source_id == l.source_id, "evidence.source_losses.cursor.source_id",
          ProblemKind::mismatch);
  if (l.sample)
    require(l.sample->publication.source_id == l.source_id &&
                l.sample->publication.incarnation == l.incarnation &&
                l.sample->received_at_ns <= l.evaluated_at_ns,
            "evidence.source_losses.sample", ProblemKind::mismatch);
  require((l.kind == IoRuleSourceFailureKind::kContinuityLoss) == l.source_loss.has_value(),
          "evidence.source_losses.source_loss", ProblemKind::mismatch);
  if (l.source_loss && l.source_loss->ingress_barrier)
    require(l.source_loss->ingress_barrier->source_id == l.source_id &&
                l.source_loss->ingress_barrier->incarnation == l.incarnation,
            "evidence.source_losses.source_loss.ingress_barrier", ProblemKind::mismatch);
  check_registration(l.registration);
  identity_of(l.source_id);
  identity_of(l.incarnation);
  check_cursor(l.cursor);
  require(known(l.kind), "evidence.source_losses.kind", ProblemKind::invalid_value);
  if (l.source_loss) check_source_loss(*l.source_loss);
  if (l.sample) check_sample(*l.sample);
  time(l.evaluated_at_ns);
  if (l.blackboard) {
    const auto& b = *l.blackboard;
    require(b.source_id == l.source_id && b.incarnation == l.incarnation,
            "evidence.source_losses.blackboard", ProblemKind::mismatch);
    if (l.source_loss)
      require(b.last_accepted_message_sequence == l.source_loss->last_accepted_source_sequence,
              "evidence.source_losses.blackboard.last_accepted_message_sequence",
              ProblemKind::mismatch);
    check_bb_loss(b);
  }
}
void check_outcome(const IoMotionRuleOutcomeDTO& o) {
  require(std::holds_alternative<IoOperationRuleScopeDTO>(o.registration.scope),
          "registration.scope.kind", ProblemKind::mismatch);
  require((!o.stop_event_id || o.stop_event_id->nonzero()) && (!o.stop_result || o.stop_event_id),
          "stop_event_id", ProblemKind::incomplete);
  require(o.evidence.state == IoRuleRegistrationState::kArmed ||
              o.evidence.state == IoRuleRegistrationState::kRetired,
          "evidence.state", ProblemKind::invalid_value);
  if (o.evidence.trip)
    require(o.evidence.trip->registration == o.registration, "evidence.trip.registration",
            ProblemKind::mismatch);
  std::set<InterruptSourceId> lost;
  for (const auto& l : o.evidence.source_losses) {
    require(l.registration == o.registration && lost.insert(l.source_id).second,
            "evidence.source_losses", ProblemKind::duplicate);
    check_loss(l);
  }
  if (o.evidence.trip) check_trip(*o.evidence.trip);
  check_error(o.evidence.evaluation_error);
  check_registration(o.registration);
  if (o.stop_event_id) number(o.stop_event_id->value());
  if (o.stop_result) require(!to_string(*o.stop_result).empty(), "stop_result", ProblemKind::invalid_value);
  if (o.terminal_cause) {
    const auto c = *o.terminal_cause;
    require(c == MotionExecutionTerminalCause::kSignalTrip || c == MotionExecutionTerminalCause::kNoSignalTrip ||
                c == MotionExecutionTerminalCause::kStopped || c == MotionExecutionTerminalCause::kFailed ||
                c == MotionExecutionTerminalCause::kInterruptedFault,
            "terminal_cause", ProblemKind::unsupported);
  }
  check_error(o.error);
  if (o.arbitration_disposition) {
    const auto a = *o.arbitration_disposition;
    require(a == IoRuleArbitrationDispositionDTO::kActive || a == IoRuleArbitrationDispositionDTO::kQueued ||
                a == IoRuleArbitrationDispositionDTO::kSuppressedByActiveMask ||
                a == IoRuleArbitrationDispositionDTO::kSuperseded,
            "arbitration_disposition", ProblemKind::invalid_value);
  }
}

// --- DTO -> table (the one mapping; the host's replies use it too) -----------

flatbuffers::Offset<flatbuffers::String> Decimal(Fbb& fbb, const std::uint64_t value) {
  return fbb.CreateString(std::to_string(value));
}

/// A Kernel time as decimal text (never negative: validate).
flatbuffers::Offset<flatbuffers::String> TimeText(Fbb& fbb, const TimePoint value) {
  return Decimal(fbb, static_cast<std::uint64_t>(value));
}

flatbuffers::Offset<link::ErrorCodeReason> WriteErrorCodeReason(Fbb& fbb, const ErrorDTO& error) {
  const auto code = fbb.CreateString(error.code);
  return link::CreateErrorCodeReason(fbb, code, error.reason);
}

flatbuffers::Offset<link::ErrorCodeReason> WriteError(Fbb& fbb, const std::optional<ErrorDTO>& error) {
  return error ? WriteErrorCodeReason(fbb, *error) : flatbuffers::Offset<link::ErrorCodeReason>();
}

/// Outcome rows are operation-scoped (validate).
flatbuffers::Offset<link::IoRuleRegistration> WriteIoRuleRegistration(Fbb& fbb,
                                                                       const IoRuleRegistrationDTO& registration) {
  const auto* operation = std::get_if<IoOperationRuleScopeDTO>(&registration.scope);
  require(operation != nullptr, "registration.scope.kind", ProblemKind::mismatch);
  const auto& scope = *operation;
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

link::IoSignalSampleValidity ValidityOf(const IoSampleValidity validity) {
  switch (validity) {
    case IoSampleValidity::kValid: return link::IoSignalSampleValidity::valid;
    case IoSampleValidity::kInvalid: return link::IoSignalSampleValidity::invalid;
    case IoSampleValidity::kUnavailable: return link::IoSignalSampleValidity::unavailable;
  }
  bad("sample.validity", ProblemKind::invalid_value);
}

flatbuffers::Offset<link::IoSignalSample> WriteIoSignalSample(Fbb& fbb, const IoSignalSampleDTO& sample) {
  const auto& publication = sample.publication;
  const auto component = fbb.CreateString(publication.signal_id.controllable_component_id.value());
  const auto error = WriteError(fbb, publication.error);
  const auto received = TimeText(fbb, sample.received_at_ns);
  const auto name = fbb.CreateString(publication.signal_id.name);
  const auto epoch = fbb.CreateString(publication.incarnation.value());
  const auto source = fbb.CreateString(publication.source_id.value());
  const auto sequence = Decimal(fbb, publication.source_sequence);
  link::IoSignalSampleBuilder builder(fbb);
  builder.add_controllable_component_id(component);
  if (!error.IsNull()) builder.add_error(error);
  builder.add_received_at_ns(received);
  builder.add_signal_name(name);
  builder.add_source_epoch(epoch);
  builder.add_source_id(source);
  builder.add_source_sequence(sequence);
  builder.add_validity(ValidityOf(publication.validity));
  if (publication.value) builder.add_value(*publication.value);
  return builder.Finish();
}

flatbuffers::Offset<link::IoBlackboardScope> WriteIoBlackboardScope(Fbb& fbb,
                                                                    const IoProgramBlackboardScopeDTO& scope) {
  const auto binding = fbb.CreateString(scope.program_binding_id.value());
  link::IoBlackboardScopeBuilder builder(fbb);
  builder.add_active_publication_generation(static_cast<std::int64_t>(scope.active_publication_generation.value()));
  if (scope.claim_generation)
    builder.add_claim_generation(static_cast<std::int64_t>(scope.claim_generation->value()));
  builder.add_cycle_generation(static_cast<std::int64_t>(scope.cycle_generation));
  builder.add_program_binding_id(binding);
  if (scope.program_run_id) builder.add_program_run_id(static_cast<std::int64_t>(scope.program_run_id->value()));
  return builder.Finish();
}

/// A matched key always holds a value (validate).
flatbuffers::Offset<link::IoRuleTripBlackboard> WriteIoRuleTripBlackboard(
    Fbb& fbb, const IoBlackboardTripEvidenceDTO& blackboard) {
  const auto values = TableVector<link::IoRuleTripBlackboardValuesItem>(
      fbb, blackboard.values.size(), [&](const std::size_t i) {
        const IoBlackboardValueDTO& value = *blackboard.values[i];
        require(value.value.has_value(), "blackboard.values.value", ProblemKind::missing);
        const auto name = fbb.CreateString(value.name);
        using Arm = link::IoRuleTripBlackboardValuesItemValue;
        using Type = link::IoRuleTripBlackboardValuesItemValueType;
        Arm arm = Arm::NONE;
        Type type = Type::v_bool;
        flatbuffers::Offset<void> written;
        std::visit(
            [&](const auto& scalar) {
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

flatbuffers::Offset<link::IoRuleTrip> WriteIoRuleTrip(Fbb& fbb, const IoRuleTripEvidenceDTO& trip) {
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
    const auto& key = *trip.triggering_acquisition;
    const auto source = fbb.CreateString(key.source_id.value());
    const auto epoch = fbb.CreateString(key.incarnation.value());
    const auto sequence = Decimal(fbb, key.source_sequence);
    const auto cursor = WriteIoSourceCursor(fbb, key.source_cursor);
    acquisition = link::CreateRuleTriggeringAcquisition(fbb, source, epoch, sequence, cursor);
  }
  link::IoRuleTripBuilder builder(fbb);
  if (!blackboard.IsNull()) builder.add_blackboard(blackboard);
  builder.add_evaluated_at_ns(evaluated);
  builder.add_matched_samples(samples);
  builder.add_registration(registration);
  builder.add_source_cursors(cursors);
  if (!acquisition.IsNull()) builder.add_triggering_acquisition(acquisition);
  return builder.Finish();
}

link::IoRuleSourceLossKind LossKindOf(const IoRuleSourceFailureKind kind) {
  switch (kind) {
    case IoRuleSourceFailureKind::kContinuityLoss: return link::IoRuleSourceLossKind::continuity_loss;
    case IoRuleSourceFailureKind::kMissing: return link::IoRuleSourceLossKind::missing;
    case IoRuleSourceFailureKind::kStale: return link::IoRuleSourceLossKind::stale;
    case IoRuleSourceFailureKind::kInvalid: return link::IoRuleSourceLossKind::invalid;
    case IoRuleSourceFailureKind::kUnavailable: return link::IoRuleSourceLossKind::unavailable;
  }
  bad("evidence.source_losses.kind", ProblemKind::invalid_value);
}

link::IoRuleSourceLossSourceLossReason LossReasonOf(const IoSourceLossReason reason) {
  using R = link::IoRuleSourceLossSourceLossReason;
  switch (reason) {
    case IoSourceLossReason::kSequenceGap: return R::sequence_gap;
    case IoSourceLossReason::kDisconnected: return R::disconnected;
    case IoSourceLossReason::kIncarnationChanged: return R::incarnation_changed;
    case IoSourceLossReason::kIngressOverflow: return R::ingress_overflow;
    case IoSourceLossReason::kIngressLoss: return R::ingress_loss;
    case IoSourceLossReason::kSenderDeclaredLost: return R::sender_declared_lost;
  }
  bad("source_loss.reason", ProblemKind::invalid_value);
}

flatbuffers::Offset<link::IoRuleSourceLossSourceLoss> WriteIoSourceLoss(Fbb& fbb, const IoSourceLossDTO& loss) {
  const auto error = WriteError(fbb, loss.error);
  const auto first = loss.first_lost_source_sequence ? Decimal(fbb, *loss.first_lost_source_sequence)
                                                     : flatbuffers::Offset<flatbuffers::String>();
  flatbuffers::Offset<link::IoRuleSourceLossSourceLossIngressBarrier> barrier;
  if (loss.ingress_barrier) {
    const auto& b = *loss.ingress_barrier;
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
    if (!reported.IsNull()) builder.add_middleware_reported_lost_messages(reported);
    builder.add_sequence_exhausted(b.sequence_exhausted);
    builder.add_source_epoch(epoch);
    builder.add_source_id(source);
    barrier = builder.Finish();
  }
  const auto last_accepted = Decimal(fbb, loss.last_accepted_source_sequence);
  const auto last = loss.last_lost_source_sequence ? Decimal(fbb, *loss.last_lost_source_sequence)
                                                   : flatbuffers::Offset<flatbuffers::String>();
  link::IoRuleSourceLossSourceLossBuilder builder(fbb);
  if (!error.IsNull()) builder.add_error(error);
  if (!first.IsNull()) builder.add_first_lost_source_sequence(first);
  if (!barrier.IsNull()) builder.add_ingress_barrier(barrier);
  builder.add_last_accepted_source_sequence(last_accepted);
  if (!last.IsNull()) builder.add_last_lost_source_sequence(last);
  builder.add_reason(LossReasonOf(loss.reason));
  return builder.Finish();
}

flatbuffers::Offset<link::IoRuleSourceLoss> WriteIoRuleSourceLoss(Fbb& fbb, const IoRuleSourceLossEvidenceDTO& loss) {
  flatbuffers::Offset<link::IoRuleSourceLossBlackboard> blackboard;
  if (loss.blackboard) {
    const auto& b = *loss.blackboard;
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
    if (!key.IsNull()) builder.add_unavailable_key(key);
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
  if (!blackboard.IsNull()) builder.add_blackboard(blackboard);
  builder.add_cursor(cursor);
  builder.add_evaluated_at_ns(evaluated);
  builder.add_kind(LossKindOf(loss.kind));
  builder.add_registration(registration);
  if (!sample.IsNull()) builder.add_sample(sample);
  builder.add_source_epoch(epoch);
  builder.add_source_id(source);
  if (!source_loss.IsNull()) builder.add_source_loss(source_loss);
  return builder.Finish();
}

link::IoRuleOutcomeTerminalCause TerminalCauseOf(const MotionExecutionTerminalCause cause) {
  using C = link::IoRuleOutcomeTerminalCause;
  switch (cause) {
    case MotionExecutionTerminalCause::kSignalTrip: return C::signal_trip;
    case MotionExecutionTerminalCause::kNoSignalTrip: return C::no_signal_trip;
    case MotionExecutionTerminalCause::kStopped: return C::stopped;
    case MotionExecutionTerminalCause::kFailed: return C::failed;
    case MotionExecutionTerminalCause::kInterruptedFault: return C::interrupted_fault;
    default: break;
  }
  bad("terminal_cause", ProblemKind::unsupported);
}

link::IoRuleOutcomeArbitrationDisposition DispositionOf(const IoRuleArbitrationDispositionDTO disposition) {
  using D = link::IoRuleOutcomeArbitrationDisposition;
  switch (disposition) {
    case IoRuleArbitrationDispositionDTO::kActive: return D::active;
    case IoRuleArbitrationDispositionDTO::kQueued: return D::queued;
    case IoRuleArbitrationDispositionDTO::kSuppressedByActiveMask: return D::suppressed_by_active_mask;
    case IoRuleArbitrationDispositionDTO::kSuperseded: return D::superseded;
  }
  bad("arbitration_disposition", ProblemKind::invalid_value);
}

link::StopEventResult StopResultOf(const StopEventResult result) {
  using R = link::StopEventResult;
  switch (result) {
    case StopEventResult::kPending: return R::pending;
    case StopEventResult::kNoEffect: return R::no_effect;
    case StopEventResult::kStopped: return R::stopped;
    case StopEventResult::kStoppedEscalated: return R::stopped_escalated;
    case StopEventResult::kSomeFailed: return R::some_failed;
  }
  bad("stop_result", ProblemKind::invalid_value);
}

// --- table -> DTO --------------------------------------------------------------

/// Canonical decimal text (as the JSON codec's `counter`): no sign, no
/// leading zero, nonzero when `positive`.
std::uint64_t counter(const flatbuffers::String* s, bool positive = true) {
  const std::string_view text = s->string_view();
  std::uint64_t n{};
  auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
  require(ec == std::errc{} && p == text.data() + text.size() && std::to_string(n) == text &&
              (!positive || n != 0U),
          "", ProblemKind::not_canonical);
  return n;
}
TimePoint stamp(const flatbuffers::String* s) {
  const auto n = counter(s, false);
  require(n <= static_cast<std::uint64_t>(INT64_MAX), "", ProblemKind::out_of_range);
  return static_cast<TimePoint>(n);
}
/// A JSON-integer member as the JSON codec's `safe`: within 1..2^53 - 1.
std::uint64_t safe(std::int64_t n) {
  require(n >= 1 && static_cast<std::uint64_t>(n) <= kSafe, "", ProblemKind::out_of_range);
  return static_cast<std::uint64_t>(n);
}
std::string str(const flatbuffers::String* s) { return s->str(); }
template <class T>
T id(const flatbuffers::String* s) {
  return T(s->str());
}
OperationParticipantId participant_from(const link::OperationParticipantId& p) {
  require(p.operation_id() >= 1U && p.operation_id() <= kSafe && p.ordinal() >= 1U &&
              p.ordinal() <= std::numeric_limits<std::uint32_t>::max(),
          "participant_id", ProblemKind::invalid_identifier);
  return {OperationNumber(p.operation_id()), static_cast<std::uint32_t>(p.ordinal())};
}
ControllerGoalId goal_from(const link::ControllerGoalId& g) {
  require(g.operation_id() >= 1U && g.operation_id() <= kSafe && g.ordinal() >= 1U &&
              g.ordinal() <= std::numeric_limits<std::uint32_t>::max() && g.generation() >= 1U &&
              g.generation() <= std::numeric_limits<std::uint32_t>::max(),
          "controller_goal_id", ProblemKind::invalid_identifier);
  return {OperationNumber(g.operation_id()), static_cast<std::uint32_t>(g.ordinal()),
          static_cast<std::uint32_t>(g.generation())};
}
std::optional<ErrorDTO> error_from(const link::ErrorCodeReason* e) {
  if (e == nullptr) return std::nullopt;
  auto error = MakeError(e->code()->string_view());
  identity(error.code);
  if (const auto reason = e->reason()) error.reason = *reason;
  return error;
}
IoSourceCursorDTO cursor_from(const link::IoSourceCursor& c) {
  return {counter(c.catalog_generation(), false), id<InterruptSourceId>(c.source_id()),
          counter(c.record_sequence(), false)};
}
IoRuleRegistrationDTO registration_from(const link::IoRuleRegistration& r) {
  const auto& s = *r.scope();
  return {counter(r.catalog_generation(), false), counter(r.registration_id()),
          id<InterruptPolicyId>(r.policy_id()),
          IoOperationRuleScopeDTO{OperationNumber(safe(s.operation_id())),
                                  OperationRevision(safe(s.operation_revision())),
                                  participant_from(*s.participant_id()),
                                  id<ControllableComponentId>(s.controllable_component_id()),
                                  id<CommandTargetId>(s.command_target_id()),
                                  goal_from(*s.controller_goal_id()),
                                  counter(s.preparation_id()),
                                  id<ContentDigest>(s.prepared_contract_digest()),
                                  id<MotionInterruptScopeId>(s.motion_interrupt_scope_id())}};
}
IoSampleValidity validity_from(const link::IoSignalSampleValidity v) {
  switch (v) {
    case link::IoSignalSampleValidity::valid: return IoSampleValidity::kValid;
    case link::IoSignalSampleValidity::invalid: return IoSampleValidity::kInvalid;
    case link::IoSignalSampleValidity::unavailable: return IoSampleValidity::kUnavailable;
  }
  bad("sample.validity", ProblemKind::invalid_value);
}
IoSignalSampleDTO sample_from(const link::IoSignalSample& s) {
  std::optional<bool> value;
  if (const auto v = s.value()) value = *v;
  return {{{id<ControllableComponentId>(s.controllable_component_id()), str(s.signal_name())},
           id<InterruptSourceId>(s.source_id()),
           id<IoSourceIncarnation>(s.source_epoch()),
           counter(s.source_sequence()),
           validity_from(s.validity()),
           value,
           error_from(s.error())},
          stamp(s.received_at_ns())};
}
IoProgramBlackboardScopeDTO bb_scope_from(const link::IoBlackboardScope& s) {
  IoProgramBlackboardScopeDTO scope{safe(s.cycle_generation()), std::nullopt, std::nullopt,
                                    id<ProgramBindingId>(s.program_binding_id()),
                                    ActiveBundlePublicationGeneration(safe(s.active_publication_generation()))};
  if (const auto claim = s.claim_generation()) scope.claim_generation = CellAdmissionClaimGeneration(safe(*claim));
  if (const auto run = s.program_run_id()) scope.program_run_id = ProgramRunNumber(safe(*run));
  return scope;
}
IoBlackboardValueDTO bb_value_from(const link::IoRuleTripBlackboardValuesItem& item) {
  using Arm = link::IoRuleTripBlackboardValuesItemValue;
  IoBlackboardValueDTO r{str(item.name()), IoConditionValueKind::kBoolean, std::nullopt};
  switch (item.value_value_type()) {
    case Arm::v_bool:
      r.value = item.value_value_as_v_bool()->value();
      break;
    case Arm::int64: {
      const auto text = item.value_value_as_int64()->value()->string_view();
      std::int64_t n{};
      auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
      require(ec == std::errc{} && p == text.data() + text.size() && std::to_string(n) == text,
              "blackboard.values.value", ProblemKind::not_canonical);
      r.value_kind = IoConditionValueKind::kInt64;
      r.value = n;
      break;
    }
    case Arm::float64:
      r.value_kind = IoConditionValueKind::kFloat64;
      r.value = item.value_value_as_float64()->value();
      break;
    case Arm::v_string:
      r.value_kind = IoConditionValueKind::kString;
      r.value = str(item.value_value_as_v_string()->value());
      break;
    default:
      bad("blackboard.values.value_type", ProblemKind::invalid_value);
  }
  return r;
}
IoBlackboardTripEvidenceDTO bb_trip_from(const link::IoRuleTripBlackboard& b) {
  IoBlackboardTripEvidenceDTO out{bb_scope_from(*b.scope()),
                                  id<InterruptSourceId>(b.source_id()),
                                  id<IoSourceIncarnation>(b.source_epoch()),
                                  counter(b.message_sequence()),
                                  stamp(b.received_at_ns()),
                                  {}};
  for (const auto* item : *b.values())
    out.values.push_back(std::make_shared<const IoBlackboardValueDTO>(bb_value_from(*item)));
  return out;
}
IoBlackboardSourceLossEvidenceDTO bb_loss_from(const link::IoRuleSourceLossBlackboard& b) {
  std::optional<std::string> key;
  if (b.unavailable_key() != nullptr) key = str(b.unavailable_key());
  return {bb_scope_from(*b.scope()), id<InterruptSourceId>(b.source_id()),
          id<IoSourceIncarnation>(b.source_epoch()), counter(b.last_accepted_message_sequence(), false),
          std::move(key)};
}
IoIngressLossBarrierDTO barrier_from(const link::IoRuleSourceLossSourceLossIngressBarrier& b) {
  std::optional<std::uint64_t> reported;
  if (b.middleware_reported_lost_messages() != nullptr)
    reported = counter(b.middleware_reported_lost_messages(), false);
  return {id<InterruptSourceId>(b.source_id()),
          id<IoSourceIncarnation>(b.source_epoch()),
          stamp(b.first_received_at_ns()),
          stamp(b.last_received_at_ns()),
          counter(b.after_ingress_source_sequence(), false),
          b.middleware_message_lost(),
          b.host_ingress_rejected(),
          b.sequence_exhausted(),
          b.disconnected(),
          b.coalesced(),
          reported};
}
IoSourceLossReason loss_reason_from(const link::IoRuleSourceLossSourceLossReason r) {
  using R = link::IoRuleSourceLossSourceLossReason;
  switch (r) {
    case R::sequence_gap: return IoSourceLossReason::kSequenceGap;
    case R::disconnected: return IoSourceLossReason::kDisconnected;
    case R::incarnation_changed: return IoSourceLossReason::kIncarnationChanged;
    case R::ingress_overflow: return IoSourceLossReason::kIngressOverflow;
    case R::ingress_loss: return IoSourceLossReason::kIngressLoss;
    case R::sender_declared_lost: return IoSourceLossReason::kSenderDeclaredLost;
  }
  bad("source_loss.reason", ProblemKind::invalid_value);
}
IoSourceLossDTO source_loss_from(const link::IoRuleSourceLossSourceLoss& l) {
  IoSourceLossDTO out{loss_reason_from(l.reason()),
                      counter(l.last_accepted_source_sequence(), false),
                      std::nullopt,
                      std::nullopt,
                      error_from(l.error()),
                      std::nullopt};
  if (l.first_lost_source_sequence() != nullptr) out.first_lost_source_sequence = counter(l.first_lost_source_sequence());
  if (l.last_lost_source_sequence() != nullptr) out.last_lost_source_sequence = counter(l.last_lost_source_sequence());
  if (l.ingress_barrier() != nullptr) out.ingress_barrier = barrier_from(*l.ingress_barrier());
  return out;
}
IoRuleSourceFailureKind failure_from(const link::IoRuleSourceLossKind k) {
  switch (k) {
    case link::IoRuleSourceLossKind::continuity_loss: return IoRuleSourceFailureKind::kContinuityLoss;
    case link::IoRuleSourceLossKind::missing: return IoRuleSourceFailureKind::kMissing;
    case link::IoRuleSourceLossKind::stale: return IoRuleSourceFailureKind::kStale;
    case link::IoRuleSourceLossKind::invalid: return IoRuleSourceFailureKind::kInvalid;
    case link::IoRuleSourceLossKind::unavailable: return IoRuleSourceFailureKind::kUnavailable;
  }
  bad("evidence.source_losses.kind", ProblemKind::invalid_value);
}
IoRuleTripEvidenceDTO trip_from(const link::IoRuleTrip& t) {
  IoRuleTripEvidenceDTO out{registration_from(*t.registration()), {}, {}, stamp(t.evaluated_at_ns())};
  for (const auto* s : *t.matched_samples()) out.matched_samples.push_back(sample_from(*s));
  for (const auto* c : *t.source_cursors()) out.source_cursors.push_back(cursor_from(*c));
  if (const auto* a = t.triggering_acquisition())
    out.triggering_acquisition = IoRuleAcquisitionKeyDTO{id<InterruptSourceId>(a->source_id()),
                                                         id<IoSourceIncarnation>(a->source_epoch()),
                                                         counter(a->source_sequence()),
                                                         cursor_from(*a->source_cursor())};
  if (const auto* b = t.blackboard()) out.blackboard = bb_trip_from(*b);
  return out;
}
IoRuleSourceLossEvidenceDTO loss_from(const link::IoRuleSourceLoss& l) {
  IoRuleSourceLossEvidenceDTO out{registration_from(*l.registration()),
                                  id<InterruptSourceId>(l.source_id()),
                                  id<IoSourceIncarnation>(l.source_epoch()),
                                  cursor_from(*l.cursor()),
                                  failure_from(l.kind()),
                                  std::nullopt,
                                  std::nullopt,
                                  stamp(l.evaluated_at_ns())};
  if (const auto* s = l.source_loss()) out.source_loss = source_loss_from(*s);
  if (const auto* s = l.sample()) out.sample = sample_from(*s);
  if (const auto* b = l.blackboard()) out.blackboard = bb_loss_from(*b);
  return out;
}

ErrorDTO failure(const std::exception& e) { return CauseOf(e, "io_rule_outcome_invalid", {}); }

/// A schema refusal as the typed problem at its member path (without the
/// reader's leading `.`).
ProblemError schema_problem(const link::schema_json::SchemaJsonError& e) {
  std::string path = e.path();
  if (!path.empty() && path.front() == '.') path.erase(0, 1);
  return ProblemError(std::move(path), e.kind());
}

// A row's problem names the row's index (`[i].path`).
template <class F>
auto row(std::size_t index, F&& f) {
  try {
    return f();
  } catch (const ProblemError& problem) {
    throw problem.Within("[" + std::to_string(index) + "]");
  } catch (const link::schema_json::SchemaJsonError& schema) {
    throw schema_problem(schema).Within("[" + std::to_string(index) + "]");
  }
}

int OutcomeTable() {
  static const int index = link::schema_json::TableIndex("IoRuleOutcome");
  return index;
}

void validate(std::span<const IoMotionRuleOutcomeDTO> outcomes) {
  require(!outcomes.empty(), "", ProblemKind::empty);
  std::set<std::tuple<std::uint64_t, std::uint64_t>> ids;
  for (std::size_t i = 0; i < outcomes.size(); ++i) {
    const auto& o = outcomes[i];
    row(i, [&] {
      require(ids.emplace(o.registration.catalog_generation, o.registration.registration_id).second,
              "registration", ProblemKind::duplicate);
      check_outcome(o);
    });
  }
}
}  // namespace

flatbuffers::Offset<link::IoSourceCursor> WriteIoSourceCursor(Fbb& fbb, const IoSourceCursorDTO& cursor) {
  const auto catalog = fbb.CreateString(std::to_string(cursor.catalog_generation));
  const auto source = fbb.CreateString(cursor.source_id.value());
  const auto record = fbb.CreateString(std::to_string(cursor.record_sequence));
  return link::CreateIoSourceCursor(fbb, catalog, source, record);
}

flatbuffers::Offset<link::IoRuleOutcome> WriteIoRuleOutcome(Fbb& fbb, const IoMotionRuleOutcomeDTO& outcome) {
  const auto& evidence = outcome.evidence;
  const auto evaluation_error = WriteError(fbb, evidence.evaluation_error);
  const auto losses = TableVector<link::IoRuleSourceLoss>(
      fbb, evidence.source_losses.size(),
      [&](const std::size_t i) { return WriteIoRuleSourceLoss(fbb, evidence.source_losses[i]); });
  const auto trip = evidence.trip ? WriteIoRuleTrip(fbb, *evidence.trip) : flatbuffers::Offset<link::IoRuleTrip>();
  link::IoRuleOutcomeEvidenceBuilder evidence_builder(fbb);
  if (!evaluation_error.IsNull()) evidence_builder.add_evaluation_error(evaluation_error);
  evidence_builder.add_source_losses(losses);
  evidence_builder.add_state(evidence.state == IoRuleRegistrationState::kArmed
                                 ? link::IoRuleOutcomeEvidenceState::armed
                                 : link::IoRuleOutcomeEvidenceState::retired);
  if (!trip.IsNull()) evidence_builder.add_trip(trip);
  const auto evidence_offset = evidence_builder.Finish();
  const auto error = WriteError(fbb, outcome.error);
  const auto registration = WriteIoRuleRegistration(fbb, outcome.registration);
  link::IoRuleOutcomeBuilder builder(fbb);
  if (outcome.arbitration_disposition)
    builder.add_arbitration_disposition(DispositionOf(*outcome.arbitration_disposition));
  if (!error.IsNull()) builder.add_error(error);
  builder.add_evidence(evidence_offset);
  builder.add_registration(registration);
  if (outcome.stop_event_id) builder.add_stop_event_id(static_cast<std::int64_t>(outcome.stop_event_id->value()));
  if (outcome.stop_result) builder.add_stop_result(StopResultOf(*outcome.stop_result));
  if (outcome.terminal_cause) builder.add_terminal_cause(TerminalCauseOf(*outcome.terminal_cause));
  return builder.Finish();
}

namespace {
/// The row read back from its table: decimal texts must be canonical, ids in
/// their ranges (ProblemError otherwise). validate() runs after.
IoMotionRuleOutcomeDTO ReadIoRuleOutcome(const link::IoRuleOutcome& r) {
  const auto& e = *r.evidence();
  IoMotionRuleOutcomeDTO o{
      registration_from(*r.registration()),
      {e.state() == link::IoRuleOutcomeEvidenceState::armed ? IoRuleRegistrationState::kArmed
                                                             : IoRuleRegistrationState::kRetired,
       std::nullopt,
       {},
       error_from(e.evaluation_error())}};
  if (const auto* trip = e.trip()) o.evidence.trip = trip_from(*trip);
  for (const auto* loss : *e.source_losses()) o.evidence.source_losses.push_back(loss_from(*loss));
  if (const auto id = r.stop_event_id()) o.stop_event_id = StopEventId(safe(*id));
  if (const auto result = r.stop_result()) {
    using R = link::StopEventResult;
    switch (*result) {
      case R::pending: o.stop_result = StopEventResult::kPending; break;
      case R::no_effect: o.stop_result = StopEventResult::kNoEffect; break;
      case R::stopped: o.stop_result = StopEventResult::kStopped; break;
      case R::stopped_escalated: o.stop_result = StopEventResult::kStoppedEscalated; break;
      case R::some_failed: o.stop_result = StopEventResult::kSomeFailed; break;
    }
  }
  if (const auto cause = r.terminal_cause()) {
    using C = link::IoRuleOutcomeTerminalCause;
    switch (*cause) {
      case C::signal_trip: o.terminal_cause = MotionExecutionTerminalCause::kSignalTrip; break;
      case C::no_signal_trip: o.terminal_cause = MotionExecutionTerminalCause::kNoSignalTrip; break;
      case C::stopped: o.terminal_cause = MotionExecutionTerminalCause::kStopped; break;
      case C::failed: o.terminal_cause = MotionExecutionTerminalCause::kFailed; break;
      case C::interrupted_fault: o.terminal_cause = MotionExecutionTerminalCause::kInterruptedFault; break;
    }
  }
  o.error = error_from(r.error());
  if (const auto a = r.arbitration_disposition()) {
    using D = link::IoRuleOutcomeArbitrationDisposition;
    switch (*a) {
      case D::active: o.arbitration_disposition = IoRuleArbitrationDispositionDTO::kActive; break;
      case D::queued: o.arbitration_disposition = IoRuleArbitrationDispositionDTO::kQueued; break;
      case D::suppressed_by_active_mask:
        o.arbitration_disposition = IoRuleArbitrationDispositionDTO::kSuppressedByActiveMask;
        break;
      case D::superseded: o.arbitration_disposition = IoRuleArbitrationDispositionDTO::kSuperseded; break;
    }
  }
  return o;
}
}  // namespace

Result<std::string> EncodeIoRuleOutcomes(std::span<const IoMotionRuleOutcomeDTO> outcomes) {
  try {
    validate(outcomes);
    content_identity::CanonicalValue::Array rows;
    rows.reserve(outcomes.size());
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
      row(i, [&] {
        Fbb fbb;
        fbb.Finish(WriteIoRuleOutcome(fbb, outcomes[i]));
        rows.push_back(link::schema_json::ToCanonicalValue(
            flatbuffers::GetRoot<flatbuffers::Table>(fbb.GetBufferPointer()), OutcomeTable()));
      });
    }
    return Result<std::string>::Ok(
        content_identity::canonical_json(content_identity::CanonicalValue(std::move(rows))));
  } catch (const std::exception& e) {
    return Result<std::string>::Err(failure(e));
  }
}

Result<std::vector<IoMotionRuleOutcomeDTO>> DecodeIoRuleOutcomes(std::string_view bytes) {
  try {
    content_identity::CanonicalJsonParseLimits limits;
    const auto value = content_identity::parse_canonical_json(bytes, limits);
    require(value.is_array(), "", ProblemKind::wrong_type);
    const auto& values = value.as_array();
    std::vector<IoMotionRuleOutcomeDTO> rows;
    rows.reserve(values.size());
    for (std::size_t i = 0; i < values.size(); ++i)
      rows.push_back(row(i, [&] {
        Fbb fbb;
        fbb.Finish(flatbuffers::Offset<link::IoRuleOutcome>(
            link::schema_json::FromCanonicalValue(fbb, OutcomeTable(), values[i]).o));
        return ReadIoRuleOutcome(*flatbuffers::GetRoot<link::IoRuleOutcome>(fbb.GetBufferPointer()));
      }));
    validate(rows);
    return Result<std::vector<IoMotionRuleOutcomeDTO>>::Ok(std::move(rows));
  } catch (const std::exception& e) {
    return Result<std::vector<IoMotionRuleOutcomeDTO>>::Err(failure(e));
  }
}

Result<void> ValidateIoRuleOutcomeParticipant(
    const OperationNumber& operation, OperationRevision revision,
    const OperationParticipantId& participant, const ControllableComponentId& component,
    const CommandTargetId& target, const ControllerGoalId& goal,
    std::span<const IoMotionRuleOutcomeDTO> outcomes) {
  try {
    for (const auto& o : outcomes) {
      const auto* s = std::get_if<IoOperationRuleScopeDTO>(&o.registration.scope);
      // Control ACKs advance the observation without relabeling execution history.
      // Live admission still checks the exact prepared execution revision.
      require(s && s->operation_id == operation && s->operation_revision.nonzero() &&
                  s->operation_revision <= revision &&
                  s->participant_id == participant &&
                  s->controllable_component_id == component &&
                  s->command_target_id == target &&
                  s->controller_goal_id == goal,
              "registration.scope", ProblemKind::mismatch);
    }
    return Result<void>::Ok();
  } catch (const std::exception& e) {
    return Result<void>::Err(failure(e));
  }
}
Result<void> ValidateIoRuleOutcomeParticipant(const OperationNumber& operation,
                                              OperationRevision revision,
                                              const OperationParticipantStateDTO& p) {
  return ValidateIoRuleOutcomeParticipant(
      operation, revision, p.participant_id, p.controllable_component_id, p.command_target_id,
      p.command_id, p.io_rule_outcomes);
}
}  // namespace manyforge::core
