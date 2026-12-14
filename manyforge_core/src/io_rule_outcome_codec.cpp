#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/io_rule_outcome_codec.hpp>
#include <manyforge_core/types/operation_member_id_json.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <set>
#include <stdexcept>
#include <tuple>

namespace manyforge::core {
namespace {
using V = content_identity::CanonicalValue;
constexpr std::uint64_t kSafe = 9'007'199'254'740'991ULL;
// ManyForge's own checks throw the typed problem (OD-516 (3.1)): the member
// path where the check knows it; the row index is added at the boundary.
[[noreturn]] void bad(std::string_view path, ProblemKind kind) {
  throw ProblemError(std::string(path), kind);
}
void require(bool value, std::string_view path, ProblemKind kind) {
  if (!value) bad(path, kind);
}
const V& get(const V& v, std::string_view name) {
  const auto* p = v.find_object_member(name);
  if (!p) bad(name, ProblemKind::missing);
  return *p;
}
void shape(const V& v, std::initializer_list<std::string_view> required,
           std::initializer_list<std::string_view> optional = {}) {
  require(v.is_object(), "", ProblemKind::wrong_type);
  for (auto name : required) (void)get(v, name);
  std::set<std::string_view> seen;
  for (const auto& [name, value] : v.as_object()) {
    (void)value;
    require(seen.insert(name).second, name, ProblemKind::duplicate);
    require(std::find(required.begin(), required.end(), name) != required.end() ||
                std::find(optional.begin(), optional.end(), name) != optional.end(),
            name, ProblemKind::unknown_member);
  }
}
std::string text(const V& v, bool identity = true) {
  require(v.is_string(), "", ProblemKind::wrong_type);
  const auto& s = v.as_string();
  if (identity)
    require(!s.empty() && s.find('\0') == std::string::npos, "", ProblemKind::invalid_identifier);
  return s;
}
template <class T>
T id(const V& v) {
  return T(text(v));
}
template <class T>
V idv(const T& v) {
  return V(text(V(v.value())));
}
std::uint64_t counter(const V& v, bool positive = true) {
  const auto s = text(v);
  std::uint64_t n{};
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
  require(ec == std::errc{} && p == s.data() + s.size() && std::to_string(n) == s &&
              (!positive || n != 0U),
          "", ProblemKind::not_canonical);
  return n;
}
V count(std::uint64_t n, bool positive = true) {
  require(!positive || n != 0U, "", ProblemKind::out_of_range);
  return V(std::to_string(n));
}
std::uint64_t safe(const V& v, bool positive = true) {
  require(
      v.is_number() && std::isfinite(v.as_number()) && v.as_number() >= (positive ? 1.0 : 0.0) &&
          v.as_number() <= static_cast<double>(kSafe) && std::floor(v.as_number()) == v.as_number(),
      "", ProblemKind::out_of_range);
  return static_cast<std::uint64_t>(v.as_number());
}
V number(std::uint64_t n, bool positive = true) {
  require(n <= kSafe && (!positive || n), "", ProblemKind::out_of_range);
  return V(static_cast<double>(n));
}
OperationParticipantId participant_from(const V& v) {
  const auto parsed = ParseOperationParticipantId(v);
  require(parsed.has_value(), "participant_id", ProblemKind::invalid_identifier);
  return *parsed;
}
ControllerGoalId goal_from(const V& v) {
  const auto parsed = ParseControllerGoalId(v);
  require(parsed.has_value(), "controller_goal_id", ProblemKind::invalid_identifier);
  return *parsed;
}
TimePoint stamp(const V& v) {
  const auto n = counter(v, false);
  require(n <= static_cast<std::uint64_t>(INT64_MAX), "", ProblemKind::out_of_range);
  return static_cast<TimePoint>(n);
}
V time(TimePoint n) {
  require(n >= 0, "", ProblemKind::out_of_range);
  return count(static_cast<std::uint64_t>(n), false);
}
bool boolean(const V& v) {
  require(v.is_bool(), "", ProblemKind::wrong_type);
  return v.as_bool();
}
const V::Array& array(const V& v) {
  require(v.is_array(), "", ProblemKind::wrong_type);
  return v.as_array();
}
template <class T, class F>
std::optional<T> optional(const V& v, F f) {
  return v.is_null() ? std::nullopt : std::optional<T>(f(v));
}
template <class T, class F>
V opt(const std::optional<T>& v, F f) {
  return v ? f(*v) : V(nullptr);
}
// OD-511 (a): a rule row's, sample's, evaluation's or source loss's error
// leaves the Kernel as its code and reason only ({code, reason}, the
// ErrorCodeReason form); the whole error stays once in the participant's
// terminal_error / terminal_fact.error.
V error_value(const ErrorDTO& e) {
  require(!e.code.empty(), "error.code", ProblemKind::empty);
  V::Object value{{"code", V(e.code)}};
  if (e.reason) value.emplace_back("reason", V(std::string(link::EnumNameErrorReason(*e.reason))));
  return V(std::move(value));
}
// The reason token's ErrorReason value (the append-only enum's names).
ErrorReason reason_from(const V& v) {
  const auto token = text(v);
  for (const auto reason : link::EnumValuesErrorReason())
    if (token == link::EnumNameErrorReason(reason)) return reason;
  bad("error.reason", ProblemKind::invalid_value);
}
ErrorDTO error_from(const V& v) {
  shape(v, {"code"}, {"reason"});
  auto e = MakeError(text(get(v, "code")));
  if (const auto* reason = v.find_object_member("reason")) e.reason = reason_from(*reason);
  return e;
}
V error(const std::optional<ErrorDTO>& e) {
  return opt(e, error_value);
}
std::optional<ErrorDTO> error(const V& e) {
  return optional<ErrorDTO>(e, error_from);
}
V cursor_value(const IoSourceCursorDTO& c) {
  return V(V::Object{{"catalog_generation", count(c.catalog_generation, false)},
                     {"source_id", idv(c.source_id)},
                     {"record_sequence", count(c.record_sequence, false)}});
}
IoSourceCursorDTO cursor_from(const V& v) {
  shape(v, {"catalog_generation", "source_id", "record_sequence"});
  return {counter(get(v, "catalog_generation"), false), id<InterruptSourceId>(get(v, "source_id")),
          counter(get(v, "record_sequence"), false)};
}
V registration_value(const IoRuleRegistrationDTO& r) {
  const auto* s = std::get_if<IoOperationRuleScopeDTO>(&r.scope);
  if (!s) {
    const auto& activation = std::get<IoActivationRuleScopeDTO>(r.scope);
    return V(
        V::Object{{"catalog_generation", count(r.catalog_generation, false)},
                  {"registration_id", count(r.registration_id)},
                  {"policy_id", idv(r.policy_id)},
                  {"scope", V(V::Object{{"kind", V("activation")},
                                        {"retained_bundle_id", idv(activation.retained_bundle_id)},
                                        {"graph_revision", idv(activation.graph_revision)}})}});
  }
  return V(V::Object{
      {"catalog_generation", count(r.catalog_generation, false)},
      {"registration_id", count(r.registration_id)},
      {"policy_id", idv(r.policy_id)},
      {"scope",
       V(V::Object{{"kind", V("operation")},
                   {"operation_id", number(s->operation_id.value())},
                   {"operation_revision", number(s->operation_revision.value())},
                   {"participant_id", OperationParticipantIdValue(s->participant_id)},
                   {"controllable_component_id", idv(s->controllable_component_id)},
                   {"command_target_id", idv(s->command_target_id)},
                   {"controller_goal_id", ControllerGoalIdValue(s->controller_goal_id)},
                   {"preparation_id", count(s->preparation_id)},
                   {"prepared_contract_digest", idv(s->prepared_contract_digest)},
                   {"motion_interrupt_scope_id", idv(s->motion_interrupt_scope_id)}})}});
}
IoRuleRegistrationDTO registration_from(const V& v) {
  shape(v, {"catalog_generation", "registration_id", "policy_id", "scope"});
  const auto& s = get(v, "scope");
  if (text(get(s, "kind")) == "activation") {
    shape(s, {"kind", "retained_bundle_id", "graph_revision"});
    return {counter(get(v, "catalog_generation"), false), counter(get(v, "registration_id")),
            id<InterruptPolicyId>(get(v, "policy_id")),
            IoActivationRuleScopeDTO{id<RetainedBundleId>(get(s, "retained_bundle_id")),
                                     id<GraphRevision>(get(s, "graph_revision"))}};
  }
  shape(s, {"kind", "operation_id", "operation_revision", "participant_id",
            "controllable_component_id", "command_target_id", "controller_goal_id",
            "preparation_id", "prepared_contract_digest",
            "motion_interrupt_scope_id"});
  require(text(get(s, "kind")) == "operation", "registration.scope.kind", ProblemKind::mismatch);
  return {
      counter(get(v, "catalog_generation"), false),
      counter(get(v, "registration_id")), id<InterruptPolicyId>(get(v, "policy_id")),
      IoOperationRuleScopeDTO{OperationNumber(safe(get(s, "operation_id"))),
                              OperationRevision(safe(get(s, "operation_revision"))),
                              participant_from(get(s, "participant_id")),
                              id<ControllableComponentId>(get(s, "controllable_component_id")),
                              id<CommandTargetId>(get(s, "command_target_id")),
                              goal_from(get(s, "controller_goal_id")),
                              counter(get(s, "preparation_id")),
                              id<ContentDigest>(get(s, "prepared_contract_digest")),
                              id<MotionInterruptScopeId>(get(s, "motion_interrupt_scope_id"))}};
}
V sample_value(const IoSignalSampleDTO& s) {
  const auto& p = s.publication;
  const char* validity = p.validity == IoSampleValidity::kValid         ? "valid"
                         : p.validity == IoSampleValidity::kInvalid     ? "invalid"
                         : p.validity == IoSampleValidity::kUnavailable ? "unavailable"
                                                                        : nullptr;
  require(validity, "sample.validity", ProblemKind::invalid_value);
  require((p.validity == IoSampleValidity::kValid) == p.value.has_value(),
          "sample.value", ProblemKind::mismatch);
  return V(V::Object{{"controllable_component_id", idv(p.signal_id.controllable_component_id)},
                     {"signal_name", V(text(V(p.signal_id.name)))},
                     {"source_id", idv(p.source_id)},
                     {"source_epoch", idv(p.incarnation)},
                     {"source_sequence", count(p.source_sequence)},
                     {"validity", V(validity)},
                     {"value", p.value ? V(*p.value) : V(nullptr)},
                     {"error", error(p.error)},
                     {"received_at_ns", time(s.received_at_ns)}});
}
IoSignalSampleDTO sample_from(const V& v) {
  shape(v, {"controllable_component_id", "signal_name", "source_id", "source_epoch", "source_sequence",
            "validity", "value", "error", "received_at_ns"});
  const auto name = text(get(v, "validity"));
  const auto kind = name == "valid"         ? IoSampleValidity::kValid
                    : name == "invalid"     ? IoSampleValidity::kInvalid
                    : name == "unavailable" ? IoSampleValidity::kUnavailable
                                            : static_cast<IoSampleValidity>(-1);
  IoSignalSampleDTO s{
      {{id<ControllableComponentId>(get(v, "controllable_component_id")), text(get(v, "signal_name"))},
       id<InterruptSourceId>(get(v, "source_id")),
       id<IoSourceIncarnation>(get(v, "source_epoch")),
       counter(get(v, "source_sequence")),
       kind,
       optional<bool>(get(v, "value"), boolean),
       error(get(v, "error"))},
      stamp(get(v, "received_at_ns"))};
  (void)sample_value(s);
  return s;
}
V bb_scope_value(const IoProgramBlackboardScopeDTO& s) {
  require(s.claim_generation.has_value() == s.program_run_id.has_value(), "blackboard.scope.claim_generation", ProblemKind::incomplete);
  return V(V::Object{
      {"program_binding_id", idv(s.program_binding_id)},
      {"active_publication_generation", number(s.active_publication_generation.value())},
      {"cycle_generation", number(s.cycle_generation)},
      {"claim_generation", opt(s.claim_generation, [](auto x) { return number(x.value()); })},
      {"program_run_id", opt(s.program_run_id, [](auto x) { return number(x.value()); })}});
}
IoProgramBlackboardScopeDTO bb_scope_from(const V& v) {
  shape(v, {"program_binding_id",
            "active_publication_generation", "cycle_generation", "claim_generation",
            "program_run_id"});
  IoProgramBlackboardScopeDTO s{
      safe(get(v, "cycle_generation")),
      optional<CellAdmissionClaimGeneration>(
          get(v, "claim_generation"),
          [](const V& x) { return CellAdmissionClaimGeneration(safe(x)); }),
      optional<ProgramRunNumber>(get(v, "program_run_id"),
                             [](const V& x) { return ProgramRunNumber(safe(x)); }),
      id<ProgramBindingId>(get(v, "program_binding_id")),
      ActiveBundlePublicationGeneration(safe(get(v, "active_publication_generation")))};
  (void)bb_scope_value(s);
  return s;
}
V bb_value(const IoBlackboardValueDTO& v) {
  require(v.value.has_value(), "blackboard.values.value", ProblemKind::missing);
  V scalar(nullptr);
  const char* type = nullptr;
  switch (v.value_kind) {
    case IoConditionValueKind::kBoolean:
      require(std::holds_alternative<bool>(*v.value), "blackboard.values.value", ProblemKind::wrong_type);
      type = "bool";
      scalar = V(std::get<bool>(*v.value));
      break;
    case IoConditionValueKind::kInt64:
      require(std::holds_alternative<std::int64_t>(*v.value), "blackboard.values.value", ProblemKind::wrong_type);
      type = "int64";
      scalar = V(std::to_string(std::get<std::int64_t>(*v.value)));
      break;
    case IoConditionValueKind::kFloat64:
      require(std::holds_alternative<double>(*v.value) && std::isfinite(std::get<double>(*v.value)),
              "blackboard.values.value", ProblemKind::wrong_type);
      type = "float64";
      scalar = V(std::get<double>(*v.value));
      break;
    case IoConditionValueKind::kString:
      require(std::holds_alternative<std::string>(*v.value), "blackboard.values.value", ProblemKind::wrong_type);
      type = "string";
      scalar = V(std::get<std::string>(*v.value));
      break;
  }
  require(type, "blackboard.values.value_type", ProblemKind::invalid_value);
  return V(V::Object{
      {"name", V(text(V(v.name)))}, {"value_type", V(type)}, {"value", std::move(scalar)}});
}
IoBlackboardValueDTO bb_value_from(const V& v) {
  shape(v, {"name", "value_type", "value"});
  auto name = text(get(v, "name"));
  const auto type = text(get(v, "value_type"));
  const auto& x = get(v, "value");
  IoBlackboardValueDTO r{std::move(name), IoConditionValueKind::kBoolean, std::nullopt};
  if (type == "bool")
    r.value = boolean(x);
  else if (type == "int64") {
    const auto s = text(x);
    std::int64_t n{};
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    require(ec == std::errc{} && p == s.data() + s.size() && std::to_string(n) == s,
            "blackboard.values.value", ProblemKind::not_canonical);
    r.value_kind = IoConditionValueKind::kInt64;
    r.value = n;
  } else if (type == "float64") {
    require(x.is_number() && std::isfinite(x.as_number()), "blackboard.values.value", ProblemKind::not_finite);
    r.value_kind = IoConditionValueKind::kFloat64;
    r.value = x.as_number();
  } else if (type == "string") {
    r.value_kind = IoConditionValueKind::kString;
    r.value = text(x, false);
  } else
    bad("blackboard.values.value_type", ProblemKind::invalid_value);
  return r;
}
V bb_trip_value(const IoBlackboardTripEvidenceDTO& b) {
  require(!b.values.empty(), "blackboard.values", ProblemKind::empty);
  V::Array values;
  std::string previous;
  for (const auto& v : b.values) {
    require(v && v->name > previous, "blackboard.values", ProblemKind::not_canonical);
    previous = v->name;
    values.push_back(bb_value(*v));
  }
  return V(V::Object{{"scope", bb_scope_value(b.scope)},
                     {"source_id", idv(b.source_id)},
                     {"source_epoch", idv(b.incarnation)},
                     {"message_sequence", count(b.message_sequence)},
                     {"received_at_ns", time(b.trusted_received_at_ns)},
                     {"values", V(std::move(values))}});
}
IoBlackboardTripEvidenceDTO bb_trip_from(const V& v) {
  shape(v, {"scope", "source_id", "source_epoch", "message_sequence", "received_at_ns", "values"});
  IoBlackboardTripEvidenceDTO b{bb_scope_from(get(v, "scope")),
                                id<InterruptSourceId>(get(v, "source_id")),
                                id<IoSourceIncarnation>(get(v, "source_epoch")),
                                counter(get(v, "message_sequence")),
                                stamp(get(v, "received_at_ns")),
                                {}};
  for (const auto& x : array(get(v, "values")))
    b.values.push_back(std::make_shared<const IoBlackboardValueDTO>(bb_value_from(x)));
  (void)bb_trip_value(b);
  return b;
}
V bb_loss_value(const IoBlackboardSourceLossEvidenceDTO& b) {
  return V(V::Object{
      {"scope", bb_scope_value(b.scope)},
      {"source_id", idv(b.source_id)},
      {"source_epoch", idv(b.incarnation)},
      {"last_accepted_message_sequence", count(b.last_accepted_message_sequence, false)},
      {"unavailable_key", opt(b.unavailable_key, [](const auto& x) { return V(text(V(x))); })}});
}
IoBlackboardSourceLossEvidenceDTO bb_loss_from(const V& v) {
  shape(v, {"scope", "source_id", "source_epoch", "last_accepted_message_sequence",
            "unavailable_key"});
  return {bb_scope_from(get(v, "scope")), id<InterruptSourceId>(get(v, "source_id")),
          id<IoSourceIncarnation>(get(v, "source_epoch")),
          counter(get(v, "last_accepted_message_sequence"), false),
          optional<std::string>(get(v, "unavailable_key"), [](const auto& x) { return text(x); })};
}
V barrier_value(const IoIngressLossBarrierDTO& b) {
  require(b.first_received_at_ns <= b.last_received_at_ns, "ingress_barrier.last_received_at_ns", ProblemKind::out_of_range);
  return V(V::Object{
      {"source_id", idv(b.source_id)},
      {"source_epoch", idv(b.incarnation)},
      {"first_received_at_ns", time(b.first_received_at_ns)},
      {"last_received_at_ns", time(b.last_received_at_ns)},
      {"after_ingress_source_sequence", count(b.after_ingress_source_sequence, false)},
      {"middleware_message_lost", V(b.middleware_message_lost)},
      {"host_ingress_rejected", V(b.host_ingress_rejected)},
      {"sequence_exhausted", V(b.sequence_exhausted)},
      {"disconnected", V(b.disconnected)},
      {"coalesced", V(b.coalesced)},
      {"middleware_reported_lost_messages",
       opt(b.middleware_reported_lost_messages, [](auto x) { return count(x, false); })}});
}
IoIngressLossBarrierDTO barrier_from(const V& v) {
  shape(v,
        {"source_id", "source_epoch", "first_received_at_ns", "last_received_at_ns",
         "after_ingress_source_sequence", "middleware_message_lost", "host_ingress_rejected",
         "sequence_exhausted", "disconnected", "coalesced", "middleware_reported_lost_messages"});
  IoIngressLossBarrierDTO b{id<InterruptSourceId>(get(v, "source_id")),
                            id<IoSourceIncarnation>(get(v, "source_epoch")),
                            stamp(get(v, "first_received_at_ns")),
                            stamp(get(v, "last_received_at_ns")),
                            counter(get(v, "after_ingress_source_sequence"), false),
                            boolean(get(v, "middleware_message_lost")),
                            boolean(get(v, "host_ingress_rejected")),
                            boolean(get(v, "sequence_exhausted")),
                            boolean(get(v, "disconnected")),
                            boolean(get(v, "coalesced")),
                            optional<std::uint64_t>(get(v, "middleware_reported_lost_messages"),
                                                    [](const V& x) { return counter(x, false); })};
  (void)barrier_value(b);
  return b;
}
const char* loss_name(IoSourceLossReason k) {
  switch (k) {
    case IoSourceLossReason::kSequenceGap:
      return "sequence_gap";
    case IoSourceLossReason::kDisconnected:
      return "disconnected";
    case IoSourceLossReason::kIncarnationChanged:
      return "incarnation_changed";
    case IoSourceLossReason::kIngressOverflow:
      return "ingress_overflow";
    case IoSourceLossReason::kIngressLoss:
      return "ingress_loss";
    case IoSourceLossReason::kSenderDeclaredLost:
      return "sender_declared_lost";
  }
  bad("source_loss.reason", ProblemKind::invalid_value);
}
V source_loss_value(const IoSourceLossDTO& l) {
  require(l.first_lost_source_sequence.has_value() == l.last_lost_source_sequence.has_value(),
          "source_loss.first_lost_source_sequence", ProblemKind::incomplete);
  if (l.first_lost_source_sequence)
    require(*l.first_lost_source_sequence <= *l.last_lost_source_sequence,
            "source_loss.last_lost_source_sequence", ProblemKind::out_of_range);
  return V(
      V::Object{{"reason", V(loss_name(l.reason))},
                {"last_accepted_source_sequence", count(l.last_accepted_source_sequence, false)},
                {"first_lost_source_sequence",
                 opt(l.first_lost_source_sequence, [](auto n) { return count(n); })},
                {"last_lost_source_sequence",
                 opt(l.last_lost_source_sequence, [](auto n) { return count(n); })},
                {"error", error(l.error)},
                {"ingress_barrier", opt(l.ingress_barrier, barrier_value)}});
}
IoSourceLossDTO source_loss_from(const V& v) {
  shape(v, {"reason", "last_accepted_source_sequence", "first_lost_source_sequence",
            "last_lost_source_sequence", "error", "ingress_barrier"});
  std::optional<IoSourceLossReason> k;
  for (auto x : {IoSourceLossReason::kSequenceGap, IoSourceLossReason::kDisconnected,
                 IoSourceLossReason::kIncarnationChanged, IoSourceLossReason::kIngressOverflow,
                 IoSourceLossReason::kIngressLoss, IoSourceLossReason::kSenderDeclaredLost})
    if (text(get(v, "reason")) == loss_name(x)) k = x;
  require(k.has_value(), "source_loss.reason", ProblemKind::invalid_value);
  IoSourceLossDTO l{*k,
                    counter(get(v, "last_accepted_source_sequence"), false),
                    optional<std::uint64_t>(get(v, "first_lost_source_sequence"),
                                            [](const V& x) { return counter(x); }),
                    optional<std::uint64_t>(get(v, "last_lost_source_sequence"),
                                            [](const V& x) { return counter(x); }),
                    error(get(v, "error")),
                    optional<IoIngressLossBarrierDTO>(get(v, "ingress_barrier"), barrier_from)};
  (void)source_loss_value(l);
  return l;
}
const char* failure_name(IoRuleSourceFailureKind k) {
  switch (k) {
    case IoRuleSourceFailureKind::kContinuityLoss:
      return "continuity_loss";
    case IoRuleSourceFailureKind::kMissing:
      return "missing";
    case IoRuleSourceFailureKind::kStale:
      return "stale";
    case IoRuleSourceFailureKind::kInvalid:
      return "invalid";
    case IoRuleSourceFailureKind::kUnavailable:
      return "unavailable";
  }
  bad("evidence.source_losses.kind", ProblemKind::invalid_value);
}
void cursor_registration(const IoSourceCursorDTO& c, const IoRuleRegistrationDTO& r) {
  require(c.catalog_generation == r.catalog_generation,
          "cursor.catalog_generation", ProblemKind::mismatch);
}
V trip_value(const IoRuleTripEvidenceDTO& t) {
  V::Array samples, cursors;
  std::set<IoSignalId> names;
  std::set<InterruptSourceId> sources;
  for (const auto& s : t.matched_samples) {
    require(s.publication.validity == IoSampleValidity::kValid && s.publication.value &&
                s.received_at_ns <= t.evaluated_at_ns &&
                names.insert(s.publication.signal_id).second,
            "evidence.trip.matched_samples", ProblemKind::invalid_value);
    samples.push_back(sample_value(s));
  }
  for (const auto& c : t.source_cursors) {
    cursor_registration(c, t.registration);
    require(sources.insert(c.source_id).second, "evidence.trip.source_cursors", ProblemKind::duplicate);
    cursors.push_back(cursor_value(c));
  }
  std::map<InterruptSourceId, IoSourceIncarnation> incarnations;
  for (const auto& s : t.matched_samples) {
    require(sources.contains(s.publication.source_id), "evidence.trip.matched_samples", ProblemKind::unknown_reference);
    const auto [found, inserted] =
        incarnations.emplace(s.publication.source_id, s.publication.incarnation);
    require(inserted || found->second == s.publication.incarnation,
            "evidence.trip.matched_samples", ProblemKind::mismatch);
  }
  V acquisition(nullptr);
  if (t.triggering_acquisition) {
    const auto& a = *t.triggering_acquisition;
    cursor_registration(a.source_cursor, t.registration);
    require(a.source_id == a.source_cursor.source_id && sources.contains(a.source_id),
            "evidence.trip.triggering_acquisition.source_id", ProblemKind::mismatch);
    const auto c = std::find(t.source_cursors.begin(), t.source_cursors.end(), a.source_cursor);
    require(c != t.source_cursors.end(), "evidence.trip.triggering_acquisition.source_cursor", ProblemKind::unknown_reference);
    if (const auto found = incarnations.find(a.source_id); found != incarnations.end())
      require(found->second == a.incarnation, "evidence.trip.triggering_acquisition.source_epoch", ProblemKind::mismatch);
    acquisition = V(V::Object{{"source_id", idv(a.source_id)},
                              {"source_epoch", idv(a.incarnation)},
                              {"source_sequence", count(a.source_sequence)},
                              {"source_cursor", cursor_value(a.source_cursor)}});
  }
  V::Object o{{"registration", registration_value(t.registration)},
              {"matched_samples", V(std::move(samples))},
              {"source_cursors", V(std::move(cursors))},
              {"triggering_acquisition", std::move(acquisition)},
              {"evaluated_at_ns", time(t.evaluated_at_ns)}};
  if (t.blackboard) {
    const auto& b = *t.blackboard;
    require(sources.contains(b.source_id) && b.trusted_received_at_ns <= t.evaluated_at_ns,
            "evidence.trip.blackboard", ProblemKind::mismatch);
    if (t.triggering_acquisition && t.triggering_acquisition->source_id == b.source_id)
      require(t.triggering_acquisition->incarnation == b.incarnation &&
                  t.triggering_acquisition->source_sequence == b.message_sequence,
              "evidence.trip.blackboard.message_sequence", ProblemKind::mismatch);
    o.emplace_back("blackboard", bb_trip_value(b));
  }
  return V(std::move(o));
}
IoRuleTripEvidenceDTO trip_from(const V& v) {
  shape(v,
        {"registration", "matched_samples", "source_cursors", "triggering_acquisition",
         "evaluated_at_ns"},
        {"blackboard"});
  IoRuleTripEvidenceDTO t{
      registration_from(get(v, "registration")), {}, {}, stamp(get(v, "evaluated_at_ns"))};
  for (const auto& x : array(get(v, "matched_samples")))
    t.matched_samples.push_back(sample_from(x));
  for (const auto& x : array(get(v, "source_cursors"))) t.source_cursors.push_back(cursor_from(x));
  t.triggering_acquisition =
      optional<IoRuleAcquisitionKeyDTO>(get(v, "triggering_acquisition"), [](const V& x) {
        shape(x, {"source_id", "source_epoch", "source_sequence", "source_cursor"});
        return IoRuleAcquisitionKeyDTO{id<InterruptSourceId>(get(x, "source_id")),
                                       id<IoSourceIncarnation>(get(x, "source_epoch")),
                                       counter(get(x, "source_sequence")),
                                       cursor_from(get(x, "source_cursor"))};
      });
  if (const auto* b = v.find_object_member("blackboard")) t.blackboard = bb_trip_from(*b);
  (void)trip_value(t);
  return t;
}
V loss_value(const IoRuleSourceLossEvidenceDTO& l) {
  cursor_registration(l.cursor, l.registration);
  require(l.cursor.source_id == l.source_id, "evidence.source_losses.cursor.source_id", ProblemKind::mismatch);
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
  V::Object o{{"registration", registration_value(l.registration)},
              {"source_id", idv(l.source_id)},
              {"source_epoch", idv(l.incarnation)},
              {"cursor", cursor_value(l.cursor)},
              {"kind", V(failure_name(l.kind))},
              {"source_loss", opt(l.source_loss, source_loss_value)},
              {"sample", opt(l.sample, sample_value)},
              {"evaluated_at_ns", time(l.evaluated_at_ns)}};
  if (l.blackboard) {
    const auto& b = *l.blackboard;
    require(b.source_id == l.source_id && b.incarnation == l.incarnation,
            "evidence.source_losses.blackboard", ProblemKind::mismatch);
    if (l.source_loss)
      require(b.last_accepted_message_sequence == l.source_loss->last_accepted_source_sequence,
              "evidence.source_losses.blackboard.last_accepted_message_sequence", ProblemKind::mismatch);
    o.emplace_back("blackboard", bb_loss_value(b));
  }
  return V(std::move(o));
}
IoRuleSourceLossEvidenceDTO loss_from(const V& v) {
  shape(v,
        {"registration", "source_id", "source_epoch", "cursor", "kind", "source_loss", "sample",
         "evaluated_at_ns"},
        {"blackboard"});
  std::optional<IoRuleSourceFailureKind> k;
  for (auto x : {IoRuleSourceFailureKind::kContinuityLoss, IoRuleSourceFailureKind::kMissing,
                 IoRuleSourceFailureKind::kStale, IoRuleSourceFailureKind::kInvalid,
                 IoRuleSourceFailureKind::kUnavailable})
    if (text(get(v, "kind")) == failure_name(x)) k = x;
  require(k.has_value(), "evidence.source_losses.kind", ProblemKind::invalid_value);
  IoRuleSourceLossEvidenceDTO l{registration_from(get(v, "registration")),
                                id<InterruptSourceId>(get(v, "source_id")),
                                id<IoSourceIncarnation>(get(v, "source_epoch")),
                                cursor_from(get(v, "cursor")),
                                *k,
                                optional<IoSourceLossDTO>(get(v, "source_loss"), source_loss_from),
                                optional<IoSignalSampleDTO>(get(v, "sample"), sample_from),
                                stamp(get(v, "evaluated_at_ns"))};
  if (const auto* b = v.find_object_member("blackboard")) l.blackboard = bb_loss_from(*b);
  (void)loss_value(l);
  return l;
}
const char* arbitration(IoRuleArbitrationDispositionDTO v) {
  switch (v) {
    case IoRuleArbitrationDispositionDTO::kActive:
      return "active";
    case IoRuleArbitrationDispositionDTO::kQueued:
      return "queued";
    case IoRuleArbitrationDispositionDTO::kSuppressedByActiveMask:
      return "suppressed_by_active_mask";
    case IoRuleArbitrationDispositionDTO::kSuperseded:
      return "superseded";
  }
  bad("arbitration_disposition", ProblemKind::invalid_value);
}
std::string stop_result(StopEventResult v) {
  const auto token = to_string(v);
  if (token.empty()) bad("stop_result", ProblemKind::invalid_value);
  return std::string(token);
}
const char* cause(MotionExecutionTerminalCause v) {
  switch (v) {
    case MotionExecutionTerminalCause::kSignalTrip:
      return "signal_trip";
    case MotionExecutionTerminalCause::kNoSignalTrip:
      return "no_signal_trip";
    case MotionExecutionTerminalCause::kStopped:
      return "stopped";
    case MotionExecutionTerminalCause::kFailed:
      return "failed";
    case MotionExecutionTerminalCause::kInterruptedFault:
      return "interrupted_fault";
    default:
      bad("terminal_cause", ProblemKind::unsupported);
  }
}
V outcome_value(const IoMotionRuleOutcomeDTO& o) {
  require(std::holds_alternative<IoOperationRuleScopeDTO>(o.registration.scope),
          "registration.scope.kind", ProblemKind::mismatch);
  require((!o.stop_event_id || o.stop_event_id->nonzero()) &&
              (!o.stop_result || o.stop_event_id),
          "stop_event_id", ProblemKind::incomplete);
  require(o.evidence.state == IoRuleRegistrationState::kArmed ||
              o.evidence.state == IoRuleRegistrationState::kRetired,
          "evidence.state", ProblemKind::invalid_value);
  if (o.evidence.trip)
    require(o.evidence.trip->registration == o.registration, "evidence.trip.registration", ProblemKind::mismatch);
  V::Array losses;
  std::set<InterruptSourceId> lost;
  for (const auto& l : o.evidence.source_losses) {
    require(l.registration == o.registration && lost.insert(l.source_id).second,
            "evidence.source_losses", ProblemKind::duplicate);
    losses.push_back(loss_value(l));
  }
  V evidence(V::Object{
      {"state", V(o.evidence.state == IoRuleRegistrationState::kArmed ? "armed" : "retired")},
      {"trip", opt(o.evidence.trip, trip_value)},
      {"source_losses", V(std::move(losses))},
      {"evaluation_error", error(o.evidence.evaluation_error)}});
  V::Object row{
      {"registration", registration_value(o.registration)},
      {"evidence", std::move(evidence)},
      {"stop_event_id", opt(o.stop_event_id, [](auto x) { return number(x.value()); })},
      {"stop_result", opt(o.stop_result, [](auto x) { return V(stop_result(x)); })},
      {"terminal_cause", opt(o.terminal_cause, [](auto x) { return V(cause(x)); })},
      {"error", error(o.error)}};
  if (o.arbitration_disposition)
    row.emplace_back("arbitration_disposition", V(arbitration(*o.arbitration_disposition)));
  return V(std::move(row));
}
IoMotionRuleOutcomeDTO outcome_from(const V& v) {
  shape(v,
        {"registration", "evidence", "stop_event_id", "stop_result", "terminal_cause", "error"},
        {"arbitration_disposition"});
  const auto& e = get(v, "evidence");
  shape(e, {"state", "trip", "source_losses", "evaluation_error"});
  const auto state = text(get(e, "state"));
  require(state == "armed" || state == "retired", "evidence.state", ProblemKind::invalid_value);
  IoMotionRuleOutcomeDTO o{
      registration_from(get(v, "registration")),
      {state == "armed" ? IoRuleRegistrationState::kArmed : IoRuleRegistrationState::kRetired,
       optional<IoRuleTripEvidenceDTO>(get(e, "trip"), trip_from),
       {},
       error(get(e, "evaluation_error"))}};
  for (const auto& l : array(get(e, "source_losses")))
    o.evidence.source_losses.push_back(loss_from(l));
  o.stop_event_id = optional<StopEventId>(get(v, "stop_event_id"),
                                          [](const V& x) { return StopEventId(safe(x)); });
  if (!get(v, "stop_result").is_null()) {
    bool found = false;
    for (auto x : {StopEventResult::kPending, StopEventResult::kNoEffect,
                   StopEventResult::kStopped, StopEventResult::kStoppedEscalated,
                   StopEventResult::kSomeFailed})
      if (text(get(v, "stop_result")) == stop_result(x)) {
        o.stop_result = x;
        found = true;
      }
    require(found, "stop_result", ProblemKind::invalid_value);
  }
  if (!get(v, "terminal_cause").is_null()) {
    bool found = false;
    for (auto x :
         {MotionExecutionTerminalCause::kSignalTrip, MotionExecutionTerminalCause::kNoSignalTrip,
          MotionExecutionTerminalCause::kStopped, MotionExecutionTerminalCause::kFailed,
          MotionExecutionTerminalCause::kInterruptedFault})
      if (text(get(v, "terminal_cause")) == cause(x)) {
        o.terminal_cause = x;
        found = true;
      }
    require(found, "terminal_cause", ProblemKind::invalid_value);
  }
  o.error = error(get(v, "error"));
  if (const auto* a = v.find_object_member("arbitration_disposition")) {
    bool found = false;
    for (auto x :
         {IoRuleArbitrationDispositionDTO::kActive, IoRuleArbitrationDispositionDTO::kQueued,
          IoRuleArbitrationDispositionDTO::kSuppressedByActiveMask,
          IoRuleArbitrationDispositionDTO::kSuperseded})
      if (text(*a) == arbitration(x)) {
        o.arbitration_disposition = x;
        found = true;
      }
    require(found, "arbitration_disposition", ProblemKind::invalid_value);
  }
  (void)outcome_value(o);
  return o;
}
ErrorDTO failure(const std::exception& e) {
  return CauseOf(e, "io_rule_outcome_invalid", {});
}
// A row's problem names the row's index (`[i].path`).
template <class F>
auto row(std::size_t index, F&& f) {
  try {
    return f();
  } catch (const ProblemError& problem) {
    throw problem.Within("[" + std::to_string(index) + "]");
  }
}
}  // namespace
Result<std::string> EncodeIoRuleOutcomes(std::span<const IoMotionRuleOutcomeDTO> outcomes) {
  try {
    require(!outcomes.empty(), "", ProblemKind::empty);
    V::Array rows;
    std::set<std::tuple<std::uint64_t, std::uint64_t>> ids;
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
      const auto& o = outcomes[i];
      row(i, [&] {
        require(ids.emplace(o.registration.catalog_generation, o.registration.registration_id)
                    .second,
                "registration", ProblemKind::duplicate);
        rows.push_back(outcome_value(o));
      });
    }
    return Result<std::string>::Ok(content_identity::canonical_json(V(std::move(rows))));
  } catch (const std::exception& e) {
    return Result<std::string>::Err(failure(e));
  }
}
Result<std::vector<IoMotionRuleOutcomeDTO>> DecodeIoRuleOutcomes(std::string_view bytes) {
  try {
    content_identity::CanonicalJsonParseLimits limits;
    auto value = content_identity::parse_canonical_json(bytes, limits);
    std::vector<IoMotionRuleOutcomeDTO> rows;
    const auto& values = array(value);
    for (std::size_t i = 0; i < values.size(); ++i)
      rows.push_back(row(i, [&] { return outcome_from(values[i]); }));
    const auto checked = EncodeIoRuleOutcomes(rows);
    if (!checked.ok()) return Result<std::vector<IoMotionRuleOutcomeDTO>>::Err(checked.error());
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
