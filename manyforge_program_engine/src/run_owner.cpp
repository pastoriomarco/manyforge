#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/attempt_inputs.hpp"

#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "link_input.hpp"
#include "operation_intent_in.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/p2_encode.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;
namespace sj = link::schema_json;
using Object = CanonicalValue::Object;

/// An offered recovery action's name as its P2 enum (the action is one the
/// offer listed, so its name is one of the enum's).
[[nodiscard]] link::P2RecoveryOfferAction OfferAction(const std::string_view action) {
  for (const link::P2RecoveryOfferAction value : link::EnumValuesP2RecoveryOfferAction())
    if (link::EnumNameP2RecoveryOfferAction(value) == action)
      return value;
  return link::P2RecoveryOfferAction::retry_runtime_step;  // not reached: an offered action
}

/// An audit event as the JSON status shows it (`runtime_controls.audit`):
/// its P2AuditEvent written by the schema's writer. Cold (the JSON status).
[[nodiscard]] CanonicalValue AuditJson(const AuditEvent &event) {
  static const int table = sj::TableIndex("P2AuditEvent");
  const auto *motion = std::get_if<AuditEvent::MotionFailed>(&event.facts);
  const auto joints = motion && motion->rejected_pose ? motion->rejected_pose->joints.joint_names.size() : 0U;
  link_input::Arena arena(1024U + joints * sizeof(std::string_view));
  link::P2AuditEventIn in;
  in.event_revision = event.event_revision;
  thread_local link::Encoder encoder(link::catalog::kL2FrameAnswerBytes, link::catalog::kL2FrameAnswerOffsets, false);
  encoder.Begin();
  link::LinkErrorIn error;
  const auto *failure = event.error();
  if (failure != nullptr)
    error.built = link::Copy(encoder, *failure);
  in.facts = AuditFactsIn(arena, event, failure != nullptr ? &error : nullptr);
  const auto bytes = encoder.Finish(link::Encode(encoder, in), nullptr);
  if (encoder.failed() || bytes.empty())
    return CanonicalValue();
  const auto *root = flatbuffers::GetRoot<flatbuffers::Table>(bytes.data());
  return sj::ToCanonicalValue(root, table);
}

using sj::FindMember;

/// The runner's reason for an attempt the tree ended (nodes/interruption.py
/// NODE_INTERRUPTED_REASON; S2.8): made once (the first run's opening reads
/// it, RunOwner's constructor), never on the Stop route.
[[nodiscard]] const NodeFailure &ProgramNodeInterrupted() {
  static const NodeFailure reason = TypedError::Make(codes::kProgramNodeInterrupted);
  return reason;
}

[[nodiscard]] std::string TextMember(const Object &object, const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

[[nodiscard]] std::optional<std::uint64_t> CountMember(const Object &object,
                                                       const std::string_view name) {
  const CanonicalValue *value = FindMember(object, name);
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

/// A key of the run's own bookkeeping that no operator command carries:
/// the class 2 key of (run, attempt, phase) with its part
/// (request_keys.py; parts as `Part`: 5 a hold release, 8 a Stop).
[[nodiscard]] std::string OwnKey(const std::uint64_t run, const std::uint64_t attempt,
                                 const KeyPhase phase, const std::uint8_t part) {
  return ProgramKey(run, attempt == 0U ? 1U : attempt, static_cast<std::uint16_t>(phase), part)
      .value_or(std::string());
}

/// The first block of the arena a manual handover's typed operation is made
/// in (it grows as needed; cold path), as the P1 port's.
constexpr std::size_t kHandoverArenaBytes = link::Encoder::kColdInitialBytes;

/// `program_runtime_control_stale` {expected_run_revision, current_run_revision}.
[[nodiscard]] TypedError RuntimeControlStale(const ErrorReason reason, const std::uint64_t expected,
                                             const std::uint64_t current) {
  link::ErrorDetailsProgramRunIn details;
  details.expected_run_revision = static_cast<std::int64_t>(expected);
  details.current_run_revision = static_cast<std::int64_t>(current);
  return TypedError::Encode(codes::kProgramRuntimeControlStale, reason, details);
}

/// A held node that blocks a selection (program_run_owner.py
/// `_blocked_refusal`): its code is its reason, {node_instance_id}.
[[nodiscard]] TypedError Blocked(const std::string_view code, const std::string_view node) {
  if (code == codes::kSelectedMotionStopSettling) {
    link::ErrorDetailsPreemptionIn details;
    details.node_instance_id = node;
    return TypedError::Encode(code, details);
  }
  link::HistNullableStringIdentityIn node_instance_id;
  node_instance_id.value = node;
  link::ErrorDetailsProgramNodeIn details;
  details.node_instance_id = &node_instance_id;
  return TypedError::Encode(code, details);
}

/// `manual_handover_cleanup_incomplete` {cleanup_accepted}: the owner's
/// refusal of the rest of the cleanup is its cause (C18).
[[nodiscard]] TypedError CleanupIncomplete(const TypedError &refusal) {
  link::ErrorDetailsRecoveryIn details;
  details.cleanup_accepted = true;
  return TypedError::Encode(codes::kManualHandoverCleanupIncomplete, details, {.cause = &refusal.error()});
}

/// `cycle_recovery_offer_stale` naming the focused offer (`recovery_offer`,
/// when given): a reference, not a copy (OD-511 (d): a cause is one level
/// deep; the whole offer is in the status and History).
[[nodiscard]] TypedError StaleOffer(const ErrorReason reason, const RecoveryOffer *offer) {
  link::P2RecoveryOfferReferenceIn reference;
  link::ErrorDetailsRecoveryIn details;
  if (offer != nullptr) {
    reference.offer_id = offer->offer_id;
    reference.offer_revision = offer->offer_revision;
    reference.node_instance_id = offer->node_instance_id;
    reference.node_attempt_id = offer->node_attempt_id;
    details.recovery_offer = &reference;
  }
  return TypedError::Encode(codes::kCycleRecoveryOfferStale, reason, details);
}

/// `program_motion_resume_incomplete` {cleanup_accepted} (runtime.py
/// 6417-6426: a Stop landed during the release; its cleanup accepted).
[[nodiscard]] TypedError ResumeIncomplete(const ErrorReason reason) {
  link::ErrorDetailsRecoveryIn details;
  details.cleanup_accepted = true;
  return TypedError::Encode(codes::kProgramMotionResumeIncomplete, reason, details);
}

/// A refused release's details completed as the runner completed them
/// (runtime.py 6417-6426; 0.4.1 run_owner.cpp:1839-1845), typed (OD-498 (a)
/// A4): `cleanup_accepted` for `program_motion_resume_incomplete` when it
/// lacks it. The focused offer's reference is not attached (OD-521, D-E6):
/// a refusal carries only the members its producer gave. Cold path (a
/// refused release).
[[nodiscard]] TypedError CompletedRelease(const TypedError &refusal) {
  const link::LinkError &error = refusal.error();
  const auto *recovery = error.details_as_recovery();
  if (recovery == nullptr)
    return refusal;
  if (refusal.code() != codes::kProgramMotionResumeIncomplete || recovery->cleanup_accepted().has_value())
    return refusal;
  // The refusal's own members as received, the missing ones added; the
  // code, reason, producer, cause and external text kept (CopyOf's parts).
  link::ErrorDetailsRecoveryIn details;
  const auto text = [](const flatbuffers::String *value) {
    return value != nullptr ? std::optional<std::string_view>(value->string_view()) : std::nullopt;
  };
  const auto kept = [](const auto value) {
    return value.has_value() ? std::optional(*value) : std::nullopt;
  };
  details.action = text(recovery->action());
  details.assessment_reason = kept(recovery->assessment_reason());
  details.assessment_status = kept(recovery->assessment_status());
  details.cleanup_accepted = true;
  details.current_assessment_revision = kept(recovery->current_assessment_revision());
  details.execution_id = kept(recovery->execution_id());
  details.execution_state = text(recovery->execution_state());
  details.expected_assessment_revision = kept(recovery->expected_assessment_revision());
  details.preemption_result = kept(recovery->preemption_result());
  details.principal_id = text(recovery->principal_id());
  details.recovery_class = kept(recovery->recovery_class());
  details.request_key = text(recovery->request_key());
  details.required_preemption_result = kept(recovery->required_preemption_result());
  details.retryable = kept(recovery->retryable());
  details.stop_event_id = kept(recovery->stop_event_id());
  link::P2RecoveryOfferReferenceIn reference;
  if (const auto *named = recovery->recovery_offer(); named != nullptr) {
    reference.offer_id = named->offer_id()->string_view();
    reference.offer_revision = named->offer_revision();
    reference.node_instance_id = named->node_instance_id()->string_view();
    reference.node_attempt_id = named->node_attempt_id();
    details.recovery_offer = &reference;
  }
  link::LinkErrorIn in = TypedError::In(refusal.code(), refusal.reason(), details);
  in.producer = refusal.producer();
  ErrorParts parts;
  if (const link::ErrorCause *cause = refusal.cause(); cause != nullptr)
    parts.cause = cause;
  link::ExternalTextIn external_in;
  if (const link::ExternalText *external = refusal.external_text(); external != nullptr) {
    external_in.text = external->text()->string_view();
    external_in.cut = external->cut();
    in.external_text = &external_in;
  }
  // The peer's own record of this refusal stays the reference (OD-547 (1)).
  link::ErrorReferenceIn peer_reference;
  if (const link::ErrorReference *given = refusal.error().reference(); given != nullptr) {
    peer_reference.writer_epoch = given->writer_epoch();
    peer_reference.sequence = given->sequence();
    in.reference = &peer_reference;
  }
  return TypedError::Encode(in, parts);
}

/// The `apply_operation_recovery` reply a result carries (null otherwise).
[[nodiscard]] const link::ApplyOperationRecoveryReply *RecoveryReplyOf(const LinkFrame &frame) noexcept {
  const link::L1ResultFrame *result = frame.l1_result();
  if (result == nullptr)
    return nullptr;
  return result->value_as_target_apply_operation_recovery();
}

/// An owner's no-effect refusal (`accepted: false` with its typed error,
/// production_ports.py `_send_operation_recovery`) as the engine's typed
/// failure, kept whole (S2b A5, OD-491); `cycle_recovery_action_rejected`
/// reason `owner_rejected` when it has none.
[[nodiscard]] TypedError OwnerRejected(const link::LinkError *error) {
  if (error == nullptr || error->code() == nullptr || error->code()->size() == 0U)
    return TypedError::Make(codes::kCycleRecoveryActionRejected, ErrorReason::owner_rejected);
  return TypedError::CopyOf(*error);
}

/// The RecoveryAction of an offer's action id (null for an action that is
/// not one: the runner's own `retry_runtime_step`, `continue_with_failure`,
/// `reset_cycle`).
[[nodiscard]] std::optional<link::RecoveryAction> RecoveryActionOf(const std::string_view id) noexcept {
  for (const link::RecoveryAction action : link::EnumValuesRecoveryAction())
    if (link::EnumNameRecoveryAction(action) == id)
      return action;
  return std::nullopt;
}

static_assert(kMaxAttemptTriggers == kMaxMotionTriggers, "a record lists every trigger of its motion");

template <class T>
[[nodiscard]] std::optional<T> OptionalOf(const flatbuffers::Optional<T> &value) {
  return value.has_value() ? std::optional<T>(*value) : std::nullopt;
}

/// D24, O4: the context of a `decide_ahead` node's value taken ahead,
/// outside the tree, under the attempt the run owner reserved for it: its
/// read is sent as the run's (routed to the run owner, HandlePreparationAnswer).
class AheadContext final : public LeafContext {
 public:
  AheadContext(Run &run, NodeAttempt attempt) : run_(run), attempt_(std::move(attempt)) {}
  [[nodiscard]] const NodeAttempt &attempt() const override { return attempt_; }
  [[nodiscard]] const NodeSpec &spec() const override { return run_.image().spec(attempt_.node_index); }
  [[nodiscard]] Nanoseconds ProgramNow() const override { return run_.program_clock().Now(); }
  [[nodiscard]] std::variant<RequestRef, NodeFailure> Send(const OutgoingRequest &request) override {
    return run_.SendReserved(attempt_, request);
  }
  [[nodiscard]] const KeptFact *LatestFact(const FactKey &key) const override { return run_.LatestFact(key); }
  void ReleaseRequest(const RequestRef request) override { run_.ReleaseRequest(request); }

 private:
  Run &run_;
  NodeAttempt attempt_;
};

/// The `effects[]` arm of a gap node's request row (contract §3.4: outputs,
/// gripper actions, publications of keys a host rule reads, Kernel calls, a
/// servo gripper's submit); nullopt for a row an arm cannot carry. Each
/// arm's table is its row's.
[[nodiscard]] std::optional<link::ArmEffectBody> ArmBodyOf(const link::L1Request row) noexcept {
  switch (row) {
    case link::L1Request::io_set_io_output:
      return link::ArmEffectBody::io_set_io_output;
    case link::L1Request::io_set_io_outputs:
      return link::ArmEffectBody::io_set_io_outputs;
    case link::L1Request::target_gripper_command:
      return link::ArmEffectBody::target_gripper_command;
    case link::L1Request::values_publish_program_bbkeys:
      return link::ArmEffectBody::values_publish_program_bbkeys;
    case link::L1Request::rules_set_rule_active:
      return link::ArmEffectBody::rules_set_rule_active;
    case link::L1Request::io_clear_outside_change:
      return link::ArmEffectBody::io_clear_outside_change;
    case link::L1Request::target_submit:
      return link::ArmEffectBody::target_submit;  // a servo gripper's only (GapMemberOf)
    default:
      return std::nullopt;
  }
}

/// A confirmed read's prepared value (shared.fbs ProgramValue): the scalar
/// kinds a rule evaluator compares (contract §3.4: only conditions the host's
/// rule evaluator handles, O7; never a scene or pose read, O8). NONE for any
/// other kind: the arm is then refused by its encoder (a required member).
[[nodiscard]] link::UnionIn<link::ProgramValue> ScalarValueIn(link_input::Arena &arena, const CanonicalValue &value) {
  if (value.is_bool()) {
    auto *in = arena.Make<link::BoolValueIn>(1U);
    in->value = value.as_bool();
    return {link::ProgramValue::bool_value, in};
  }
  if (value.is_number()) {
    const double number = value.as_number();
    if (std::trunc(number) == number) {
      auto *in = arena.Make<link::Int64ValueIn>(1U);
      in->value = static_cast<std::int64_t>(number);
      return {link::ProgramValue::int64_value, in};
    }
    auto *in = arena.Make<link::Float64ValueIn>(1U);
    in->value = number;
    return {link::ProgramValue::float64_value, in};
  }
  if (value.is_string()) {
    auto *in = arena.Make<link::TextValueIn>(1U);
    in->value = value.as_string();
    return {link::ProgramValue::text_value, in};
  }
  return {};
}

/// What one `confirm[]` item expects (contract §3.4; D39, OD-651): the
/// check's result (decision, wait), or the prepared scalar value, compared
/// exactly (O7, O8: no pose or joint read is confirmable).
[[nodiscard]] link::UnionIn<link::ArmConfirmExpected> ExpectedIn(link_input::Arena &arena,
                                                                 const ConfirmExpectation &expectation) {
  if (const bool *result = std::get_if<bool>(&expectation.expected)) {
    auto *in = arena.Make<link::ArmConfirmDecisionIn>(1U);
    in->result = *result;
    return {link::ArmConfirmExpected::decision, in};
  }
  const auto &read = std::get<ConfirmExpectation::Read>(expectation.expected);
  auto *in = arena.Make<link::ArmConfirmReadingIn>(1U);
  in->value = ScalarValueIn(arena, read.prepared);
  return {link::ArmConfirmExpected::reading, in};
}

/// A confirmed check's result or scalar value (as ScalarValueIn): what one
/// confirm item compared when B was sent (A's commit result, `confirmed`).
[[nodiscard]] std::optional<std::variant<bool, CanonicalValue>> ConfirmedValue(
    const link::ConfirmationEvidence &evidence) {
  using Confirmed = std::variant<bool, CanonicalValue>;
  if (const auto result = evidence.result(); result.has_value())
    return Confirmed(std::in_place_index<0>, *result);
  switch (evidence.value_type()) {
    case link::BoundedProgramValue::bool_value:
      return Confirmed(std::in_place_index<1>, CanonicalValue(evidence.value_as_bool_value()->value()));
    case link::BoundedProgramValue::int64_value:
      return Confirmed(std::in_place_index<1>,
                       CanonicalValue(static_cast<double>(evidence.value_as_int64_value()->value())));
    case link::BoundedProgramValue::float64_value:
      return Confirmed(std::in_place_index<1>, CanonicalValue(evidence.value_as_float64_value()->value()));
    case link::BoundedProgramValue::text_value:
      return Confirmed(std::in_place_index<1>, CanonicalValue(evidence.value_as_text_value()->value()->str()));
    default:
      return std::nullopt;
  }
}

/// The same node attempt (a NodeAddress of the wire against a reserved one).
[[nodiscard]] bool SameAddress(const link::NodeAddress *address, const NodeAttempt &attempt) noexcept {
  return address != nullptr && address->node_attempt_id() == attempt.node_attempt_id &&
         address->node_instance_id() != nullptr &&
         address->node_instance_id()->string_view() == attempt.node_instance_id;
}

}  // namespace

/// The owner recovery row of a node's own request row: the target's
/// `apply_operation_recovery` for a request that opens an operation (a
/// submit or a gripper command), NONE for any other request.
link::L1Request RecoveryRowOf(const link::L1Request request) noexcept {
  switch (request) {
    case link::L1Request::target_submit:
    case link::L1Request::target_gripper_command:
      return link::L1Request::target_apply_operation_recovery;
    default:
      return link::L1Request::NONE;
  }
}

namespace {

/// The acknowledged Mock START a node's answer carries (O4 with spec 260),
/// null when none: an acceptance's, a result's, or a refusal's details.
[[nodiscard]] const link::StartMockIoNodeSimulationReply *MockStartOf(const LinkFrame &frame) noexcept {
  if (const link::L1AcceptedFrame *accepted = frame.l1_accepted()) {
    switch (accepted->value_type()) {
      case link::L1Accepted::target_submit:
        return accepted->value_as_target_submit()->mock_simulation();
      case link::L1Accepted::target_arm:
        return accepted->value_as_target_arm()->mock_simulation();
      case link::L1Accepted::io_register_io_watch:
        return accepted->value_as_io_register_io_watch()->mock_simulation();
      default:
        return nullptr;
    }
  }
  if (const link::L1ResultFrame *result = frame.l1_result()) {
    // BATCH-050-ROWS-2 B1 (OD-499 (59)): a refusal after the element's
    // START carries it once on the result frame, whatever its code.
    if (result->error() != nullptr) return result->mock_simulation();
    if (result->value_type() == link::L1Result::io_query_target)
      return result->value_as_io_query_target()->mock_simulation();
  }
  return nullptr;
}

/// Each fact edge of an "ordered" fact's arrival (its decisive states since
/// the last delivery, first-seen order).
template <class Edge>
void ForEachEdge(const link::L1FactFrame &frame, Edge &&edge) {
  const auto *edges = frame.edges();
  if (edges == nullptr)
    return;
  const std::uint32_t count = std::min<std::uint32_t>(frame.edge_count(), edges->size());
  for (std::uint32_t i = 0U; i < count; ++i)
    edge(*edges->Get(i));
}

/// Two scopes' `program_held_nodes` are equal (node and stopper each).
[[nodiscard]] bool SameHeldNodes(
    const flatbuffers::Vector<flatbuffers::Offset<link::ProgramHeldNode>> *a,
    const flatbuffers::Vector<flatbuffers::Offset<link::ProgramHeldNode>> *b) noexcept {
  const std::size_t size_a = a != nullptr ? a->size() : 0U;
  const std::size_t size_b = b != nullptr ? b->size() : 0U;
  if (size_a != size_b)
    return false;
  for (std::size_t i = 0U; i < size_a; ++i)
    if (a->Get(static_cast<flatbuffers::uoffset_t>(i))->node_index() !=
            b->Get(static_cast<flatbuffers::uoffset_t>(i))->node_index() ||
        a->Get(static_cast<flatbuffers::uoffset_t>(i))->stopped_by_node_index() !=
            b->Get(static_cast<flatbuffers::uoffset_t>(i))->stopped_by_node_index())
      return false;
  return true;
}

/// A request frame's link (0 L1, 1 L2, 2 L3) and its row's name.
[[nodiscard]] constexpr unsigned LinkIndex(const OutgoingRequest::L1 &) noexcept { return 0U; }
[[nodiscard]] constexpr unsigned LinkIndex(const OutgoingRequest::L2 &) noexcept { return 1U; }
[[nodiscard]] constexpr unsigned LinkIndex(const OutgoingRequest::L3 &) noexcept { return 2U; }
[[nodiscard]] std::string_view RowName(const link::L1Request type) noexcept { return link::EnumNameL1Request(type); }
[[nodiscard]] std::string_view RowName(const link::L2Request type) noexcept { return link::EnumNameL2Request(type); }
[[nodiscard]] std::string_view RowName(const link::L3Request type) noexcept { return link::EnumNameL3Request(type); }

/// Keeps an optional text in place (its buffer reused).
void AssignOptional(std::optional<std::string> &kept, const std::optional<std::string_view> text) {
  if (!text.has_value()) {
    kept.reset();
    return;
  }
  if (!kept.has_value())
    kept.emplace();
  kept->assign(*text);
}

/// `program_node_stop_fence_active` with no hold revision yet.
[[nodiscard]] TypedError NodeStopFenceActive(const std::optional<ErrorReason> reason) {
  return TypedError::Make(codes::kProgramNodeStopFenceActive, reason);
}

/// A Stop fence's refusal with the hold revision its fence answered in
/// (`hold_revision`, when its details have none yet); any other failure as
/// it is. Both fences' codes have the preemption arm.
[[nodiscard]] TypedError WithHoldRevision(const TypedError &cause, const std::uint64_t hold_revision) {
  if (cause.empty() || (cause.code() != codes::kProgramNodeStopFenceActive &&
                        cause.code() != codes::kProgramRunStopFenceActive))
    return cause;
  const link::ErrorDetailsPreemption *fence = cause.error().details_as_preemption();
  if (fence != nullptr && fence->hold_revision().has_value())
    return cause;
  link::ErrorDetailsPreemptionIn details;
  details.hold_revision = static_cast<std::int64_t>(hold_revision);
  if (fence != nullptr) {
    if (fence->node_instance_id() != nullptr)
      details.node_instance_id = fence->node_instance_id()->string_view();
    if (fence->running_node_instance_id() != nullptr)
      details.running_node_instance_id = fence->running_node_instance_id()->string_view();
    if (fence->running_operation_id().has_value())
      details.running_operation_id = *fence->running_operation_id();
  }
  link::OperationPreemptionActorIn by;
  if (fence != nullptr && fence->by() != nullptr) {
    by.operation_id = fence->by()->operation_id();
    by.node_instance_id = fence->by()->node_instance_id()->string_view();
    by.node_attempt_id = fence->by()->node_attempt_id();
    details.by = &by;
  }
  link::LinkErrorIn in = TypedError::In(cause.code(), cause.reason(), details);
  in.producer = cause.producer();
  ErrorParts parts;
  if (const link::ErrorCause *kept = cause.cause(); kept != nullptr)
    parts.cause = kept;
  return TypedError::Encode(in, parts);
}

/// A node's own result's `outcome` (a submit's MotionOutcome, a gripper
/// command's GripperCommandOutcome); empty for any other result or none.
[[nodiscard]] std::string_view ResultOutcome(const link::L1Result type, const link::SubmitResult *submit,
                                            const link::GripperCommandResult *command) noexcept {
  switch (type) {
    case link::L1Result::target_submit:
    case link::L1Result::target_arm:
      return submit != nullptr ? link::EnumNameMotionOutcome(submit->outcome()) : std::string_view();
    case link::L1Result::target_gripper_command:
      return command != nullptr ? link::EnumNameGripperCommandOutcome(command->outcome()) : std::string_view();
    default:
      return {};
  }
}

/// OD-511: `row` copied into `into` (its reserved storage), or its frame's
/// admission copy (`admitted`; null when the frame was not admitted with
/// one) swapped in. The admission copy is its node's set's, reserved as
/// `into` (RunOwner::AdmissionRows), so the swap leaves the set's reservation
/// as it was; the copy is then spent.
template <class T>
void KeepRow(TypedCopy<T> &into, TypedCopy<T> *admitted, const T &row) {
  if (admitted != nullptr && admitted->get() != nullptr) {
    std::swap(into, *admitted);
    admitted->Clear();
  } else if (!into.SetCopy(row)) {
    into.Clear();
  }
}

/// The internal attribution of an owner request body (its row's).
template <class In>
void Attribute(In &body, const link::L1Request row) noexcept {
  body.attribution = AttributionOf(row);
}

[[nodiscard]] intent::SceneRevision ReadSceneRevision(const link::SceneRevision &scene) {
  return {scene.content_hash()->str(), scene.revision_id(), scene.scene_id()->str()};
}

[[nodiscard]] bool SameSceneRevision(const link::SceneRevision *scene,
                                     const intent::SceneRevision &expected) {
  return scene != nullptr && scene->revision_id() == expected.revision_id &&
         scene->content_hash()->string_view() == expected.content_hash &&
         scene->scene_id()->string_view() == expected.scene_id;
}

[[nodiscard]] const SelectionReleaseRequest &Selection(const RunCommand &command) {
  return std::get<SelectionReleaseRequest>(command.request);
}

/// OD-510 (2), C19: the link rule an admission copy's refusal names (the
/// generated Copy's EncodeError): an error whose reason or details its code
/// does not allow is a mismatch, an absent required member is missing, and a
/// row past its node's bound (bytes, a fixed capacity, the offset stack) is
/// too large.
[[nodiscard]] link::ProblemKind AdmissionProblem(const link::EncodeError error) noexcept {
  switch (error) {
    case link::EncodeError::kErrorShapeRefused:
      return link::ProblemKind::mismatch;
    case link::EncodeError::kMissingRequired:
      return link::ProblemKind::missing;
    case link::EncodeError::kNone:
    case link::EncodeError::kCapacityExceeded:
    case link::EncodeError::kOversized:
      break;
  }
  return link::ProblemKind::too_large;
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

RunOwner::RunOwner(RunOwnerSetup setup, OwnerRequests &requests, RunnerKeyMinter &keys,
                   CommandProgress &progress, RunStateSink &state_sink)
    : setup_(std::move(setup)), requests_(requests), keys_(keys), progress_(progress),
      state_sink_(state_sink) {
  for (const auto &[node, leaf] : setup_.leaves) {
    static_cast<void>(leaf);
    nodes_.emplace(node, NodeRecord{});
  }
  // OD-470 (m): the marks and the per-node state, sized once.
  const std::size_t leaves = nodes_.size();
  records_.reserve(leaves);
  ids_.reserve(leaves);
  for (auto &[node, record] : nodes_) {
    record.slot = static_cast<Slot>(records_.size());
    records_.push_back(&record);
    ids_.push_back(&node);
  }
  marks_.assign(leaves, 0U);
  changed_.reserve(leaves);
  stop_marked_.reserve(leaves);
  member_marked_.reserve(leaves);
  stop_visit_.reserve(2U * leaves);
  offer_members_.reserve(leaves);
  stop_candidates_.reserve(leaves);
  shown_.assign(leaves, Shown::kUnseen);
  shown_io_write_details_.assign(leaves, 0U);
  running_since_.assign(leaves, kNotRunning);
  operation_active_.assign(leaves, 0U);
  image_of_slot_.assign(leaves, kNoNode);
  executing_.reserve(leaves);
  if (setup_.program != nullptr) {
    active_writers_.resize(setup_.program->writer_slots.size());
    // OD-626: every route each leaf's walk can take, walked now; at run
    // time a route is only selected (SelectRoute: nothing walked or made).
    routed_.reserve(leaves);
    for (const auto *id : ids_)
      routed_.push_back(RoutedLookAheadOfLeaf(*setup_.program, *id, kRouteVariants));
    confirm_result_.assign(setup_.program->nodes.size(), -1);
    walked_result_.assign(setup_.program->nodes.size(), -1);
    selected_.assign(leaves, 0U);
    route_due_.assign(leaves, 0U);
    for (Slot slot = 0U; slot < leaves; ++slot)
      selected_[slot] = SelectRoute(slot, false);  // nothing known: the assumed route
    for (const auto *id : ids_) {
      const auto *node = setup_.program->Node(*id);
      if (setup_.program->look_ahead_motions > 0 && node != nullptr && node->motion &&
          !node->robot_component_id.empty())
        preparations_.try_emplace(node->robot_component_id);
    }
  }
  // Item 5 (C2): the failure path's storage, reserved at run open and
  // refilled in place at failure time.
  operation_failures_.resize(leaves);
  for (auto &row : operation_failures_)
    row.Reserve();
  failed_row_.Reserve();
  static_cast<void>(ProgramNodeInterrupted());  // made here, not on the Stop route
  request_views_.reserve(std::max(setup_.groups.size(), leaves));
  group_writes_.reserve(setup_.groups.size() + 1U);  // the named groups and `all`
  MarkAllLeaves();
}

RunOwner::~RunOwner() {
  // A newer source supersedes this run's (runtime.py `clear_runner_fault`).
  if (setup_.fault_latch != nullptr)
    for (const auto &[publisher, reference] : latched_faults_)
      setup_.fault_latch->ClearPublicationFault(reference);
}

void RunOwner::StartFromActiveTcp(const std::function<const KeptFact *(const FactKey &)> &latest) {
  if (setup_.store == nullptr)
    return;
  for (const auto &component : setup_.active_tcp_components) {
    const KeptFact *value = latest(ActiveTcpFactKey(component));
    if (value == nullptr || !value->present() || value->type() != static_cast<std::uint8_t>(link::SystemValueValue::active_tcp))
      continue;
    WriteActiveTcp(component, value->as<link::ActiveTcpValue>()->entry());
  }
}

void RunOwner::StartFromIoAnomaly(const std::function<const KeptFact *(const FactKey &)> &latest) {
  for (const auto &component : IoAnomalyComponents()) {
    const KeptFact *value = latest(IoAnomalyFactKey(component));
    if (value == nullptr || !value->present() ||
        value->type() != static_cast<std::uint8_t>(link::SystemValueValue::io_anomaly))
      continue;
    WriteIoAnomaly(component, *value->as<link::IoAnomalyValue>());
  }
}

std::vector<std::string> RunOwner::IoAnomalyComponents() const {
  std::set<std::string> components;
  if (setup_.store != nullptr)
    for (const auto &[key, declaration] : setup_.store->program().keys()) {
      static_cast<void>(declaration);
      if (const auto component = IoAnomalyKeyComponent(key))
        components.insert(std::string(*component));
    }
  return {components.begin(), components.end()};
}

void RunOwner::WriteIoAnomaly(const std::string_view component, const link::IoAnomalyValue &value) {
  if (setup_.store == nullptr)
    return;
  bool declared = false;
  static_cast<void>(setup_.store->WriteIoAnomaly(component, value.output_overwritten(), value.wrong_io_seq_number(),
                                                 value.output_externally_set(), declared));
}

void RunOwner::WriteActiveTcp(const std::string_view component, const link::TcpEntryReference *entry) {
  // runtime.py `_write_store_active_tcp` (3848-3853): the robot's entry (or
  // null) under each of its Binding command targets.
  if (const auto roles = setup_.active_tcp_roles.find(component); roles != setup_.active_tcp_roles.end())
    for (const auto &command_target : roles->second) {
      bool declared = false;
      static_cast<void>(setup_.store->WriteActiveTcp(component, command_target, entry, declared));
    }
}

void RunOwner::Attach(Run &run) {
  run_ = &run;
  // OD-470 (m): the tree's nodes by index; every composite is shown at the
  // next change (M5 reports later moves).
  const RunImage &image = run.image();
  slot_of_image_.assign(image.size(), kNoSlot);
  composite_shown_.assign(image.size(), Shown::kUnseen);
  for (NodeIndex node = 0U; node < image.size(); ++node) {
    if (image.kind(node) != NodeKind::kLeaf)
      continue;
    if (const auto found = nodes_.find(image.spec(node).node_instance_id); found != nodes_.end()) {
      slot_of_image_[node] = found->second.slot;
      image_of_slot_[found->second.slot] = node;
    }
  }
  composites_unseen_ = true;
  halted_seen_ = run.halted();
  // D35: the answers that complete records after the tree went on, at most
  // two per leaf at once (the host's bound per writer), the late failures
  // waiting for their stopped motion, and the committed gap's attempts.
  late_answers_.clear();
  late_answers_.reserve(2U * nodes_.size());
  late_failures_.clear();
  late_failures_.reserve(nodes_.size());
  committed_gap_.clear();
  committed_gap_.reserve(nodes_.size());
  committed_gap_fails_.clear();
  committed_gap_fails_.reserve(nodes_.size());
  // OD-455, OD-673: the run's counts, last recorded outcomes and flight
  // recorder, reserved for every leaf (any leaf's attempt can complete in
  // the step it started).
  if (setup_.history != nullptr) {
    auto graph = TextMember(setup_.capture, "graph_revision");
    auto bundle = TextMember(setup_.capture, "retained_bundle_id");
    if (!graph.empty() && !bundle.empty())
      applied_model_ = std::make_shared<const AppliedModelFacts>(
          AppliedModelFacts{std::move(graph), std::move(bundle)});
    std::vector<HistoryRecorder::RunLeaf> leaves;
    leaves.reserve(setup_.leaves.size());
    for (const auto &[node, leaf] : setup_.leaves)
      leaves.push_back({node, leaf.node_id});
    setup_.history->OpenRun(setup_.program_run_id, std::move(leaves));
  }
  if (!preparations_.empty())
    run.WatchFact(SceneRevisionFactKey());
  // F7 is engine-wide: the run watches the subjects its keys mirror.
  for (const auto &component : setup_.active_tcp_components)
    run.WatchFact(ActiveTcpFactKey(component));
  for (const auto &[target, key] : setup_.grasp_lost_keys) {
    static_cast<void>(key);
    const auto slash = target.find('/');
    if (slash == std::string::npos)
      continue;
    const std::string_view text(target);
    run.WatchFact(GraspLostFactKey(text.substr(0U, slash), text.substr(slash + 1U)));
  }
  // F7 `io_anomaly` is engine-wide too: the devices whose counters the
  // Program declares keys for.
  for (const auto &component : IoAnomalyComponents())
    run.WatchFact(IoAnomalyFactKey(component));
  // F6 is engine-wide too: the rules whose `interrupt_state.<rule>` the
  // Program declares.
  if (setup_.store != nullptr) {
    const std::string prefix = std::string(kInterruptStateNamespace) + ".";
    for (const auto &[key, declaration] : setup_.store->program().keys()) {
      static_cast<void>(declaration);
      if (key.size() > prefix.size() && key.compare(0U, prefix.size(), prefix) == 0)
        run.WatchFact(RuleStateFactKey(std::string_view(key).substr(prefix.size())));
    }
  }
}

void RunOwner::SendMockPause() {
  // As the runner's port (production_ports.py 5260): only once a Mock START
  // established the run's pause state (the Mock lane's).
  if (!setup_.mock_lane || !mock_started_)
    return;
  if (mock_pause_in_flight_) {
    // OD-497 (29c): one in flight; the latest snapshot goes at its answer.
    mock_pause_due_ = true;
    return;
  }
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
  Pending pending;
  pending.kind = Pending::For::kStopGroups;
  pending.request.kind = OwnerRequest::Kind::kMockPause;
  pending.request.ids = std::move(held);
  pending.request.paused = paused;
  pending.request.run_revision = mock_pause_revision_;
  mock_pause_in_flight_ = true;
  Send(std::move(pending));
}

void RunOwner::OnRuleState(const std::string_view rule_id, const KeptFact *latest) {
  const link::RuleStateValue *value = latest != nullptr ? latest->as<link::RuleStateValue>() : nullptr;
  WriteRuleState(rule_id, value != nullptr ? value->state() : flatbuffers::nullopt);
}

void RunOwner::WriteRuleState(const std::string_view rule_id, const flatbuffers::Optional<link::RuleState> state) {
  if (setup_.store == nullptr)
    return;
  // interrupt_state_mirror.py: a state the mirror does not know (`unknown`,
  // uninstalled) makes the key unavailable, never `clear`.
  std::optional<std::string> text;
  if (state.has_value() && *state != link::RuleState::unknown)
    text = std::string(link::EnumNameRuleState(*state));
  bool declared = false;
  static_cast<void>(setup_.store->WriteInterruptState(rule_id, text, declared));
}

// ---------------------------------------------------------------------------
// Commands.
// ---------------------------------------------------------------------------

void RunOwner::Post(RunCommand command) {
  // Applied at arrival, on the loop, in arrival order (OD-470 (aw) B6; was
  // RB-02's next tick start). A run whose tree ended takes and answers it
  // with the run's refusal (runtime.py: commands for a run not being ticked
  // are still answered).
  Apply(std::move(command));
}

void RunOwner::OnParallelBranch(const NodeIndex root, const bool entered) {
  if (!entered && !preparations_.empty()) {
    const auto &branch = run_->image().spec(root).node_instance_id;
    for (auto &[robot, prep] : preparations_)
      if (prep.entry != nullptr && prep.entry->branch == branch)
        DiscardMotionPreparation(prep);
  }
  if (active_writers_.empty()) return;
  for (const auto slot : setup_.program->slots_by_branch[root]) {
    if (entered)
      ++active_writers_[slot];
    else
      --active_writers_[slot];
    writer_activity_changed_ = true;
  }
}

void RunOwner::OnTickEnd() {
  PauseStop();
  PrepareImmediateMotions();
  for (auto &[robot, prep] : preparations_)
    if (prep.joined_path_ready && !prep.arm && !prep.committed)
      ArmMotion(prep);
  // OD-626: an arm found the values changed since its route was selected
  // (a check's result now differs): the route is selected again and B
  // prepared on it.
  if (routes_due_)
    PrepareImmediateMotions();
  // A composite's status moves inside the tree's steps, after the leaf
  // callbacks that published the change (run.cpp Propagate; M5).
  if (!run_->ChangedNodes().empty())
    Changed();
  else if (writer_activity_changed_)
    state_sink_.OnRunChanged(setup_.program_run_id);
  writer_activity_changed_ = false;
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
  // OD-502 (61): a failure held while the pause stands joins it; its Stop
  // names only the groups the pause's earlier Stops did not cover (`all`
  // covers every group).
  std::vector<std::string> stopped;
  if (!pause_stopped_groups_.contains("all")) {
    if (all)
      stopped.emplace_back("all");
    else
      for (const auto &group : groups)
        if (!pause_stopped_groups_.contains(group))
          stopped.push_back(group);
  }
  pause_stopped_groups_.insert(stopped.begin(), stopped.end());
  // One Stop over the union of the round's holds, naming no node (the
  // runner's failure-pause Stop); `first` keys it.
  const std::string first = pause_stops_.front();
  pause_stops_.clear();
  if (stopped.empty())
    return;  // every group is already stopped by this pause
  StopGroups(stopped, "failure_pause", first);
  // The Stop sent makes the pauses' offers `containment_pending` (its
  // answer ends it, Pending::For::kStopGroups): the run status is published.
  Changed();
}

void RunOwner::Apply(RunCommand command) {
  if (RunEnding()) {
    link::ErrorDetailsProgramSelectionIn details;
    details.run_state = RunStateName(state_);
    Refuse(command.row, TypedError::Encode(codes::kProgramSelectionNotReleasable, ErrorReason::run_state, details));
    return;
  }
  // F5: dispatched by the command's tag; the run-revision fence is the
  // cycle owner's, before its acceptance (runtime.py `_control_effect`
  // 5163-5175).
  switch (command.kind) {
    case RunCommandKind::kResumeMotion:
    case RunCommandKind::kStartMotion:
      ApplySelection(std::move(command));
      return;
    case RunCommandKind::kResumeHalt:
      ApplyResumeHalt(command);
      return;
    case RunCommandKind::kApplyRecoveryAction:
      ApplyRecoveryAction(command);
      return;
    case RunCommandKind::kManualResult:
      ApplyManualResult(command);
      return;
    case RunCommandKind::kWriteRuntimeBlackboard:
      ApplyWrite(command);
      return;
    case RunCommandKind::kResetRuntimeBlackboard:
      ApplyResetValue(command);
      return;
    case RunCommandKind::kPrepareManualHandover:
      ApplyManualHandover(command);
      return;
  }
}

std::optional<RunOwner::SelectionReason> RunOwner::GroupSettling(const std::string &group) const {
  const auto found = setup_.groups.find(group);
  if (found == setup_.groups.end())
    return std::nullopt;
  return NodesSettling(found->second);
}

std::optional<RunOwner::SelectionReason> RunOwner::NodesSettling(const std::vector<std::string> &nodes) const {
  for (const auto &node : nodes) {
    if (!scope_.held_nodes.contains(node))
      continue;
    const NodeRecord *record = Node(node);
    // OD-447: the Kernel's Stop still running, or the engine's node still
    // stopping (its stopped operation not reported yet).
    if (scope_.stopping_nodes.contains(node) || (record != nullptr && StopEnding(node, *record)))
      return SelectionReason::kSelectedMotionIsStopping;
    if (record != nullptr) {
      const auto snapshot = FactsOf(node, *record).snapshot;
      if (snapshot.has_value() && snapshot->state == OperationState::kInterrupted &&
          snapshot->resident != std::optional<bool>(false) &&
          (!snapshot->assessment || AssessmentPending(&*snapshot->assessment)))
        return SelectionReason::kAssessmentPending;
    }
  }
  return std::nullopt;
}

void RunOwner::ApplySelection(RunCommand command) {
  const bool start = command.kind == RunCommandKind::kStartMotion;
  const SelectionReleaseRequest &request = Selection(command);
  const std::vector<std::string> &groups = request.group_ids;
  if (groups.empty()) {
    Refuse(command.row, TypedError::Make(codes::kProgramSelectionInvalid, ErrorReason::no_motion_group));
    return;
  }
  for (const auto &group : groups)
    if (!setup_.groups.contains(group)) {
      link::ErrorDetailsProgramSelectionIn details;
      details.group_id = group;
      Refuse(command.row, TypedError::Encode(codes::kProgramSelectionUnknown, details));
      return;
    }
  const std::optional<std::uint64_t> expected = request.expected_hold_revision;
  if (!expected.has_value() || expected != scope_.hold_revision) {
    Refuse(command.row, TypedError::Make(codes::kProgramSelectionRevisionStale, ErrorReason::selection_read));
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
        link::ErrorDetailsProgramSelectionIn details;
        details.group_id = group;
        Refuse(command.row, TypedError::Encode(codes::kProgramSelectionRecoveryRequired, details));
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
      link::ErrorDetailsSceneSelectionIn details;
      details.group_id = groups.front();
      Refuse(command.row, TypedError::Encode(codes::kSelectionNotHeld, details));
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
  Pending pending;
  pending.kind = start ? Pending::For::kStart : Pending::For::kRelease;
  pending.row = command.row;
  if (request.recovery.has_value()) {
    pending.offer_id = request.recovery->offer_id;
    pending.action = request.recovery->action;
    pending.node = request.recovery->node;
    pending.attempt = request.recovery->attempt;
  }
  const std::string &command_key = request.request_key;
  pending.request.kind = start ? OwnerRequest::Kind::kStartSelection : OwnerRequest::Kind::kReleaseSelection;
  pending.request.ids = release;
  pending.request.request_key = command_key;
  pending.request.expected_hold_revision = *scope_.hold_revision;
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
    const std::string reason_text = request.reason.value_or(std::string());
    for (const auto &group : release)
      for (const auto &node : setup_.groups.at(group)) {
        if (!seen.insert(node).second || !scope_.held_nodes.contains(node) || scope_.ready_nodes.contains(node))
          continue;
        auto found = RecoveryFor(node, command.row, reason_text);
        if (!found.blocked.empty()) {
          Refuse(command.row, Blocked(found.blocked, node));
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
      check.request.kind = OwnerRequest::Kind::kAttention;
      check.request.node = node;
      check.request.request_key = command_key;
      Send(std::move(check));
    }
    return;
  }
  RecoverThenRelease(command.row, std::move(recoveries), std::move(pending));
}

RunOwner::NodeRecovery RunOwner::RecoveryFor(const std::string &node, const std::uint64_t row,
                                             const std::string &reason_text) const {
  // program_run_owner.py `_recovery_candidates` for one held node: an
  // operator-Stop hold whose assessment offers `replan_from_stopped_state`
  // is recovered; a held task otherwise blocks (`_blocked_refusal`).
  NodeRecovery out;
  const NodeRecord *record = Node(node);
  if (record == nullptr || !record->request.has_value() || record->cancelled)
    return out;  // a node the tree ended has nothing to recover (D4)
  if (!record->active && StoppedForLateFailure(*record))
    return out;  // it closed its operation as it ended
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
    const link::RecoveryAssessment *latest = OwnerAssessment(*record);
    const link::RecoveryAssessment *assessment = latest != nullptr ? latest : HeldAssessment(*record);
    bool offers_replan = false;
    if (assessment != nullptr && assessment->allowed_actions() != nullptr)
      for (const link::RecoveryAction action : *assessment->allowed_actions())
        offers_replan = offers_replan || action == link::RecoveryAction::replan_from_stopped_state;
    const link::OperationAssessmentValue *fact = record->rows.assessment.get();
    const link::OperationState *operation = fact != nullptr ? fact->operation() : nullptr;
    if (held.policy_parameter == std::optional<std::string>(kOperatorStopPolicy) && AssessmentPending(assessment)) {
      blocked = "selected_motion_stop_settling";
    } else if (held.policy_parameter != std::optional<std::string>(kOperatorStopPolicy) || !offers_replan ||
               operation == nullptr || !record->has_element ||
               RecoveryRowOf(record->request_type) == link::L1Request::NONE) {
      blocked = "selected_owner_recovery_unavailable";
    } else {
      // OD-495 (13): each recovery its own fresh key from the engine's
      // minter (the runner's `RUNNER_KEYS.next_key()` per recovery before
      // 0.4.0): unbounded, and never the key of an earlier refused try.
      Pending recovery;
      recovery.kind = Pending::For::kSelectionRecovery;
      recovery.row = row;
      recovery.node = node;
      recovery.attempt = record->attempt;
      recovery.request = OperationRecovery(*record, *assessment, link::RecoveryAction::replan_from_stopped_state,
                                           keys_.Next(), reason_text);
      out.recovery = std::move(recovery);
    }
  }
  return out;
}

void RunOwner::RecoverThenRelease(const std::uint64_t row, std::vector<Pending> recoveries, Pending release) {
  if (recoveries.empty()) {
    progress_.OnStep(row, "releasing");
    Send(std::move(release));
    return;
  }
  progress_.OnStep(row, "recovering");
  resume_recovery_[row] = ResumeAfterAttention{recoveries.size(), std::move(release), {}, false, 0U};
  for (auto &recovery : recoveries)
    Send(std::move(recovery));
}

void RunOwner::ApplyResumeHalt(const RunCommand &command) {
  // The run-revision fence is the cycle owner's (F5).
  const auto &request = std::get<ResumeHaltRequest>(command.request);
  // The reason's bound is checked at P1 intake (OD-498 (d),
  // program_command_port.cpp DecodeOperatorCommand).
  const std::optional<std::string> &reason = request.reason;
  if (state_ == RunState::kHalting) {
    Refuse(command.row,
           TypedError::Make(codes::kProgramSelectionNotReleasable, ErrorReason::halt_settling));
    return;
  }
  if (state_ != RunState::kHalted || frozen_ != "halt") {
    Refuse(command.row,
           TypedError::Make(codes::kProgramSelectionNotReleasable, ErrorReason::halted_run_not_exact));
    return;
  }
  // The run event names its run itself: a fact `program_run_id` would
  // repeat that member and History would drop the record
  // (`activity_record_invalid`).
  Audit(AuditEvent::HaltResumed{reason});
  Pending pending;
  pending.kind = Pending::For::kReleaseHalt;
  pending.row = command.row;
  pending.request.kind = OwnerRequest::Kind::kReleaseHalt;
  // A halted run has F3's hold revision (the Halt moved it).
  pending.request.expected_hold_revision = scope_.hold_revision.value_or(0U);
  progress_.OnStep(command.row, "releasing_halt");
  Send(std::move(pending));
}

void RunOwner::ApplyManualHandover(const RunCommand &command) {
  // runtime.py `prepare_manual_handover` (6511-6568): the Kernel's proof of
  // the held Program first; its producers' stopped attempts are then retired
  // without releasing any hold (program_run_owner.py 2692-2735). No motion.
  const auto &request = std::get<ManualHandoverRequest>(command.request);
  // The run-revision fence (a missing revision included) is the cycle
  // owner's (F5).
  if (!request.operation.manual_handover.has_value()) {
    Refuse(command.row, TypedError::Make(codes::kManualHandoverContextInvalid));
    return;
  }
  // Sent at once: the typed operation's input views live for this call.
  link_input::Arena arena(kHandoverArenaBytes);
  link::ReadManualHandoverCommandIn body;
  Attribute(body, link::L1Request::run_read_manual_handover);
  body.operation = &OperationIntentInOf(arena, request.operation);
  OutgoingRequest sent;
  sent.frame = OutgoingRequest::L1{{}, {link::L1Request::run_read_manual_handover, &body}};
  sent.run_work = true;  // OD-497 (29a): a command row's own request
  auto result = requests_.Send(setup_.program_run_id, sent, *this);
  if (auto *refused = std::get_if<TypedError>(&result)) {
    progress_.OnEnded(command.row, std::move(*refused));
    return;
  }
  handovers_[command.row] = Handover{*request.operation.manual_handover, request.request_key,
                                     request.reason.value_or(std::string())};
  Pending read;
  read.kind = Pending::For::kHandoverRead;
  read.row = command.row;
  pending_.emplace(std::get<RequestRef>(result), std::move(read));
}

void RunOwner::HandoverProof(const std::uint64_t row, const link::ReadManualHandoverReply *answer,
                             std::optional<TypedError> refusal) {
  const auto found = handovers_.find(row);
  if (found == handovers_.end())
    return;
  const Handover handover = std::move(found->second);
  const link::ManualHandover *proof = answer != nullptr ? answer->handover() : nullptr;
  handovers_.erase(found);
  // This read cannot retire work: a lost or malformed reply is a known
  // no-effect failure.
  if (refusal.has_value() || proof == nullptr) {
    // The Kernel's refusal whole as the cause (C18); a proof-less answer is
    // this code alone.
    progress_.OnEnded(row, refusal.has_value()
                               ? TypedError::Make(codes::kManualHandoverQueryUnavailable, std::nullopt,
                                                  {.cause = &refusal->error()})
                               : TypedError::Make(codes::kManualHandoverQueryUnavailable));
    return;
  }
  const link::ManualHandoverContext *context = proof->context();
  if (context->program_run_id() != handover.context.program_run_id ||
      context->claim_generation() != handover.context.claim_generation ||
      context->hold_revision() != handover.context.hold_revision) {
    progress_.OnEnded(row, TypedError::Make(codes::kManualHandoverScopeStale));
    return;
  }
  std::vector<std::string> nodes;
  for (const std::uint64_t index : *proof->producer_node_indices()) {
    if (index >= setup_.node_ids.size()) {
      progress_.OnEnded(row, TypedError::Make(codes::kManualHandoverEvidenceInvalid));
      return;
    }
    nodes.push_back(setup_.node_ids[static_cast<std::size_t>(index)]);
  }
  if (nodes.empty()) {
    progress_.OnEnded(row, std::nullopt);
    return;
  }
  // `_recover_motion_selection` fenced on the proof's hold revision.
  if (!scope_.hold_revision.has_value() || context->hold_revision() != *scope_.hold_revision) {
    progress_.OnEnded(row, TypedError::Make(codes::kProgramSelectionRevisionStale, ErrorReason::manual_handover_read));
    return;
  }
  std::vector<Pending> recoveries;
  for (const auto &node : nodes) {
    if (!scope_.held_nodes.contains(node))
      continue;
    auto recovery = RecoveryFor(node, row, handover.reason);
    if (!recovery.blocked.empty()) {
      progress_.OnEnded(row, Blocked(recovery.blocked, node));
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
  for (auto &recovery : recoveries)
    Send(std::move(recovery));
}

RunOwner::FailureClose RunOwner::FailureCloseRequest(const RecoveryOffer &offer, const NodeRecord &record,
                                                     const std::string &request_key) const {
  FailureClose out;
  const CanonicalValue *id = FindMember(offer.wire, "operation_id");
  if (id == nullptr || !id->is_number())
    return out;
  out.names_operation = true;
  const link::OperationAssessmentValue *row = record.rows.assessment.get();
  if (row == nullptr || row->operation() == nullptr || !record.has_element ||
      RecoveryRowOf(record.request_type) == link::L1Request::NONE || offer.assessment == nullptr ||
      !offer.assessment->eligible_close())
    return out;
  out.request = OperationRequest(record, *offer.assessment, OwnerRequest::Kind::kOperationClose,
                                 link::L1Request::target_close_operation, request_key,
                                 "Program node finished with a failure");
  if (row->operation()->state() == link::OperationStateName::intervention_required ||
      offer.assessment->execution_state() == link::ExecutionState::InterventionRequired)
    out.request->expected_assessment_revision = offer.assessment->assessment_revision();
  return out;
}

RunOwner::OwnerRequest RunOwner::OperationRecovery(const NodeRecord &record,
                                                   const link::RecoveryAssessment &assessment,
                                                   const link::RecoveryAction action, const std::string &request_key,
                                                   const std::string_view reason) {
  OwnerRequest out = OperationRequest(record, assessment, OwnerRequest::Kind::kOperationRecovery,
                                      RecoveryRowOf(record.request_type), request_key, reason);
  out.action = action;
  out.expected_assessment_revision = assessment.assessment_revision();
  return out;
}

RunOwner::OwnerRequest RunOwner::OperationRequest(const NodeRecord &record,
                                                  const link::RecoveryAssessment &assessment,
                                                  const OwnerRequest::Kind kind, const link::L1Request request_row,
                                                  const std::string &request_key, const std::string_view reason) {
  const link::OperationAssessmentValue *row = record.rows.assessment.get();
  OwnerRequest out;
  out.kind = kind;
  out.row = request_row;
  out.component_id = record.component_id;
  out.command_target_id = record.command_target_id;
  out.operation_id = row->operation_id();
  out.expected_operation_revision = row->operation()->operation_revision();
  out.request_key = request_key;
  out.expected_control_command_epoch = assessment.control_command_epoch();
  out.expected_execution_id = assessment.execution_id();
  out.reason = std::string(reason);
  return out;
}

void RunOwner::ApplyRecoveryAction(const RunCommand &command) {
  // runtime.py `apply_recovery_action`: the offer id names an operator
  // question or one held node's offer; its revision and the action (or the
  // question's option) must be current, else `cycle_recovery_offer_stale`
  // (with the focused offer as it is now). No expiry (R11).
  const auto &request = std::get<RecoveryActionRequest>(command.request);
  const std::string &offer_id = request.offer_id;
  const std::optional<std::uint64_t> offer_revision = request.offer_revision;
  const std::string &action = request.action_id;
  const auto stale = [&](const ErrorReason reason) {
    const auto focused = FocusedOffer();
    Refuse(command.row, StaleOffer(reason, focused.has_value() ? &*focused : nullptr));
  };
  for (const auto &question : QuestionOffers()) {
    if (TextMember(question, "offer_id") != offer_id)
      continue;
    bool offered = false;
    if (const CanonicalValue *options = FindMember(question, "options"); options != nullptr && options->is_array())
      for (const auto &item : options->as_array())
        offered = offered || (item.is_object() && TextMember(item.as_object(), "option_id") == action);
    if (CountMember(question, "offer_revision") != offer_revision || !offered) {
      stale(ErrorReason::attempt_not_current);
      return;
    }
    ApplyAnswer(command.row, request, question, action);
    return;
  }
  std::optional<RecoveryOffer> offer;
  for (auto &candidate : Offers())
    if (candidate.offer_id == offer_id)
      offer = std::move(candidate);
  const CanonicalValue *row = nullptr;
  if (offer.has_value())
    if (const CanonicalValue *actions = FindMember(offer->wire, "actions"); actions != nullptr && actions->is_array())
      for (const auto &item : actions->as_array())
        if (item.is_object() && TextMember(item.as_object(), "action_id") == action)
          row = &item;
  if (!offer.has_value() || offer->offer_revision != offer_revision || row == nullptr ||
      FindMember(row->as_object(), "enabled") == nullptr || !FindMember(row->as_object(), "enabled")->as_bool()) {
    stale(ErrorReason::attempt_not_current);
    return;
  }
  const std::string node = offer->node_instance_id;
  NodeRecord &record = *Node(node);
  const auto applied = [&](const bool resumed) {
    Audit(AuditEvent::RecoveryActionApplied{offer_id, OfferAction(action), node, offer->node_attempt_id, resumed});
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
      FailureClose closing = FailureCloseRequest(*offer, record, request.request_key);
      if (closing.names_operation && !closing.request.has_value()) {
        Refuse(command.row, TypedError::Make(codes::kCycleRecoveryActionRejected, ErrorReason::no_eligible_closure));
        return;
      }
      if (closing.request.has_value()) {
        close.request = std::move(*closing.request);
        progress_.OnStep(command.row, "recovering");
        Send(std::move(close));
      } else {
        AdvanceContinue(std::move(close));
      }
      return;
    }
    if (retry) {
      // The captured policy's Retry predicate, revalidated at the command
      // (runtime_controls.py `require_retry_capacity`).
      if (!RetryPermitted(node)) {
        const CanonicalValue *allow = FindMember(RecoveryPolicyOf(node), "allow_intervention");
        const bool allowed = allow != nullptr && allow->is_bool() && allow->as_bool();
        Refuse(command.row, TypedError::Make(allowed ? codes::kProgramRuntimeRetryLimitReached
                                                     : codes::kProgramRuntimeRetryForbiddenByPolicy));
        return;
      }
      // Counted and audited once the hold is released (after the O5 check
      // of a motion), as runtime.py `note_retry` after its effect.
      retry_audits_[command.row] =
          AuditEvent::RecoveryActionApplied{offer_id, OfferAction(action), node, offer->node_attempt_id, true};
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
    SelectionReleaseRequest resume;
    resume.request_key = request.request_key;
    if (!own.empty())
      resume.group_ids = own;
    else if (setup_.groups.contains("all"))
      resume.group_ids.emplace_back("all");  // the runner's own `all` selection
    else
      for (const auto &[group, nodes] : setup_.groups) {
        static_cast<void>(nodes);
        resume.group_ids.push_back(group);  // `all` names every group (`_SCOPE_GROUPS`)
      }
    resume.expected_hold_revision = scope_.hold_revision;
    resume.recovery = RecoveryResume{offer->offer_id, action, node, offer->node_attempt_id};
    ApplySelection(RunCommand{command.row, RunCommandKind::kResumeMotion, std::move(resume)});
    return;
  }
  // runtime.py 6286-6366 (the last branch): the owner's own recovery of the
  // held operation (`apply_owner_recovery` -> production_ports.py
  // `_build_operation_recovery`, `_send_operation_recovery` -> the Kernel's
  // `apply_operation_recovery`). program_run_owner.py 2018: a node the
  // selection Stop holds resumes only through the selection's Resume.
  // (`reset_cycle` is the cycle owner's: an enabled one never reaches here.)
  if (action == "reset_cycle") {
    stale(ErrorReason::attempt_not_current);
    return;
  }
  if (scope_.held_nodes.contains(node) && offer->kind == "operator_stop") {
    Refuse(command.row,
           TypedError::Make(codes::kCycleRecoveryActionRejected, ErrorReason::selected_batch_resume_required));
    return;
  }
  const link::OperationAssessmentValue *fact = record.rows.assessment.get();
  const std::optional<link::RecoveryAction> owner_action = RecoveryActionOf(action);
  if (offer->assessment == nullptr || fact == nullptr || fact->operation() == nullptr || !record.has_element ||
      RecoveryRowOf(record.request_type) == link::L1Request::NONE || !owner_action.has_value()) {
    Refuse(command.row,
           TypedError::Make(codes::kCycleRecoveryActionRejected, ErrorReason::recovery_identity_incomplete));
    return;
  }
  Pending pending;
  pending.kind = Pending::For::kOwnerRecovery;
  pending.row = command.row;
  pending.node = node;
  pending.attempt = offer->node_attempt_id;
  pending.action = action;
  pending.offer_id = offer_id;
  pending.hold_revision = scope_.hold_revision;
  pending.request = OperationRecovery(record, *offer->assessment, *owner_action, request.request_key,
                                      request.reason.value_or(std::string()));
  if (attention_first) {
    // Sent once the check is accepted (kAttention); a refusal ends the row
    // before any owner effect.
    owner_after_attention_[command.row] = std::move(pending);
    SendRetryAfterAttention(command.row, node);
    return;
  }
  progress_.OnStep(command.row, "recovering");
  Send(std::move(pending));
}

void RunOwner::OwnerRecoveryAnswered(const Pending &pending, const link::ApplyOperationRecoveryReply *reply,
                                     const std::string_view message, std::optional<TypedError> refusal) {
  // execution_host_surface.cpp: the Kernel's outcome is nested under `result`
  // (kernel_client.py `recover` unwraps it). production_ports.py
  // `_send_operation_recovery`: a no-effect refusal comes back as
  // `accepted: false` with its error; runtime.py 6304-6352 refuses the
  // action with it.
  const link::RecoveryActionResult *result = reply != nullptr ? reply->result() : nullptr;
  if (!refusal.has_value() && (result == nullptr || !result->accepted()))
    refusal = OwnerRejected(result != nullptr ? result->error() : nullptr);
  if (refusal.has_value()) {
    retry_audits_.erase(*pending.row);
    progress_.OnEnded(*pending.row, std::move(refusal));
    return;
  }
  NodeRecord *record = Node(pending.node);
  if (record == nullptr || record->attempt != pending.attempt) {
    Refuse(*pending.row, StaleOffer(ErrorReason::attempt_not_current, nullptr));
    return;
  }
  // The resulting assessment becomes the hold's (program_run_owner.py
  // `refresh_owner_assessment`), with production_ports.py's additions: the
  // row's operation revision and recovery participants stay the F4 row's
  // (OwnerAssessment), `acknowledged_non_moving` beside it. Kept until the
  // next F4 row replaces the row.
  if (record->rows.assessment.get() != nullptr) {
    record->owner_result.Keep(message, result);
    record->acknowledged_non_moving = pending.action == "acknowledge_and_continue";
  }
  // program_run_owner.py `_release_failure_hold`: the release is fenced on
  // the hold revision captured before the recovery; a Stop that landed
  // meanwhile wins: nothing is released, the motion stays held
  // (runtime.py 6417-6426: `program_motion_resume_incomplete`, its cleanup
  // accepted).
  if (pending.action != "acknowledge_and_continue" && record->failure_hold.has_value() &&
      scope_.hold_revision != pending.hold_revision) {
    retry_audits_.erase(*pending.row);
    Refuse(*pending.row, ResumeIncomplete(ErrorReason::stopped_during_retry));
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
  Audit(AuditEvent::RecoveryActionApplied{pending.offer_id, OfferAction(pending.action), pending.node,
                                          pending.attempt, resumed});
  progress_.OnEnded(*pending.row, std::nullopt);
}

void RunOwner::ApplyManualResult(const RunCommand &command) {
  // The run-revision fence is the cycle owner's (F5).
  const auto &request = std::get<ManualResultRequest>(command.request);
  // runtime.py `stage_manual_result`: the focused hold's exact attempt; an
  // operator Stop resumes only through its owner action; the captured policy
  // and the owner's acknowledgement decide (`manual_result_availability`,
  // on the latest pushed assessment, D17).
  const std::string &node = request.node_instance_id;
  const std::uint64_t attempt = request.node_attempt_id;
  const bool succeeded = request.outcome == ManualOutcome::kSucceeded;
  const auto focused = FocusedOffer();
  if (!focused.has_value() || focused->node_instance_id != node || focused->node_attempt_id != attempt) {
    // The code's shape requires both revisions (0.4.1 gave none here).
    Refuse(command.row, RuntimeControlStale(ErrorReason::manual_result_attempt_stale,
                                            request.expected_run_revision.value_or(revision_), revision_));
    return;
  }
  if (focused->kind != "failure") {
    Refuse(command.row, TypedError::Make(codes::kOperatorStopRequiresOwnerRecovery));
    return;
  }
  const Object &manual = FindMember(focused->wire, "manual_result")->as_object();
  // OfferOf always gives a failure offer its `manual_result` {enabled,
  // disabled_reason_code}, with a reason whenever it is disabled
  // (OD-470 (ak): `program_manual_result_forbidden` had no producer).
  if (!FindMember(manual, "enabled")->as_bool()) {
    // The offer's disabled reason (P2ManualResultDisabledReason). Only the
    // operator-stop value has its own code; the policy and acknowledgement
    // values name the same refusal of the recovery action, as the observed
    // state refusal below does.
    const std::string disabled_reason = TextMember(manual, "disabled_reason_code");
    if (disabled_reason == "operator_stop_requires_owner_recovery") {
      Refuse(command.row, TypedError::Make(codes::kOperatorStopRequiresOwnerRecovery));
      return;
    }
    const ErrorReason reason = disabled_reason == "manual_result_forbidden_by_captured_policy"
                                   ? ErrorReason::manual_result_forbidden_by_captured_policy
                                   : ErrorReason::manual_result_owner_not_acknowledged;
    link::ErrorDetailsRecoveryIn details;
    details.action = "manual_result";
    Refuse(command.row, TypedError::Encode(codes::kRecoveryActionRejected, reason, details));
    return;
  }
  // recovery.py `observed_state_refusal` (198-229): press-time freshness and
  // at-rest check on the latest pushed F4 assessment (D17).
  if (const NodeRecord *record = Node(node); record != nullptr) {
    const link::RecoveryAssessment *assessment = OwnerAssessment(*record);
    const bool current_available = assessment != nullptr && assessment->observed_state_available();
    if (record->had_observed_state || current_available) {
      std::optional<ErrorReason> refusal;
      if (!current_available) {
        refusal = ErrorReason::observed_state_unavailable;
      } else {
        const auto deadline = static_cast<std::int64_t>(assessment->observed_state_valid_until_ns());
        const Nanoseconds now = setup_.clock != nullptr ? setup_.clock->Now() : 0;
        if (!assessment->observed_state_fresh() || (deadline > 0 && deadline <= now))
          refusal = ErrorReason::observed_state_stale;
        else if (!assessment->observed_state_at_rest())
          refusal = ErrorReason::observed_state_not_at_rest;
      }
      if (refusal.has_value()) {
        link::ErrorDetailsRecoveryIn details;
        details.action = "manual_result";
        Refuse(command.row, TypedError::Encode(codes::kRecoveryActionRejected, *refusal, details));
        return;
      }
    }
  }
  progress_.OnStep(command.row, "applying");
  // runtime.py:5929, v2_owner.py:1188-1201: a succeeded manual result carries
  // `output` into the node's written key; a failed result has no output.
  const std::optional<link::params::ProgramValue> &output = request.output;
  ParkedOutcome parked = succeeded ? ParkedOutcome::kSucceeded : ParkedOutcome::kFailed;
  if (succeeded && output.has_value() && setup_.store != nullptr) {
    if (const auto leaf = setup_.leaves.find(node);
        leaf != setup_.leaves.end() && !leaf->second.written_key.empty()) {
      WriteOrigin origin;
      origin.value_source = "program_node";
      origin.program_run_id = setup_.program_run_id;
      origin.node_instance_id = node;
      origin.node_attempt_id = attempt;
      origin.node_id = leaf->second.node_id;
      auto written = setup_.store->WriteInput(leaf->second.written_key, ProgramValueJson(*output), origin);
      if (std::holds_alternative<TypedError>(written))
        parked = ParkedOutcome::kFailed;
    }
  }
  // OD-445 (4): a failed manual result is the latest failure, as Continue's:
  // if it ends the tree, it is the run's reason.
  if (const NodeRecord *held = Node(node); parked == ParkedOutcome::kFailed && held != nullptr &&
                                           held->failure_hold.has_value())
    SetLastFailure(node, *held->failure_hold);
  ReleaseFailureHold(node, parked, command.row);
  Audit(AuditEvent::ManualResultStaged{
      node, attempt, succeeded ? link::P2ManualResultOutcome::succeeded : link::P2ManualResultOutcome::failed,
      succeeded ? output : std::nullopt});
  progress_.OnEnded(command.row, std::nullopt);
}

void RunOwner::SendRetryAfterAttention(const std::uint64_t row, const std::string &node) {
  // O5: run-scope bookkeeping before a motion's Retry; never a node result.
  Pending pending;
  pending.kind = Pending::For::kAttention;
  pending.row = row;
  pending.node = node;
  pending.attempt = Node(node)->attempt;
  pending.request.kind = OwnerRequest::Kind::kAttention;
  pending.request.node = node;
  pending.request.request_key = OwnKey(setup_.program_run_id, pending.attempt, KeyPhase::kProgramControl, 6U);
  progress_.OnStep(row, "checking_motion_attention");
  Send(std::move(pending));
}

void RunOwner::ReleaseFailureHold(const std::string &node, const ParkedOutcome outcome, const std::uint64_t row) {
  // OD-622: an operator Retry is the same execution (its fired triggers and
  // travelled distance are kept, D30 b); a held failure the parent now
  // receives ends the execution, so a loop or a Retry decorator entering the
  // node again starts afresh (the leaf resets on every other end).
  if (outcome != ParkedOutcome::kEnterAgain && preparation_factory_ != nullptr)
    if (NodeCarry *carry = preparation_factory_->CarryOf(node))
      carry->triggers.Reset();
  auto releases = FailureReleaseRequests(node, Node(node)->attempt, FailureHoldRelease(node));
  for (auto &request : releases) {
    Pending pending;
    pending.kind = Pending::For::kRelease;
    pending.request = std::move(request);
    Send(std::move(pending));
  }
  ResolveFailureHold(node, outcome, row);
}

bool RunOwner::ClearFailureHold(const std::string &node, NodeRecord &record) {
  record.failure_hold.reset();
  record.offer_id = 0U;
  static_cast<void>(node);
  const bool had_row = operation_failures_[record.slot].present;
  operation_failures_[record.slot].present = false;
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
  pause_stopped_groups_.clear();  // OD-502 (61): a later failure starts a new pause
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

std::vector<RunOwner::OwnerRequest> RunOwner::FailureReleaseRequests(
    const std::string &node, const std::uint64_t attempt,
    const std::optional<std::vector<std::string>> &release) const {
  std::vector<OwnerRequest> requests;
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
    OwnerRequest &request = requests.emplace_back();
    request.kind = OwnerRequest::Kind::kReleaseSelection;
    if (release.has_value())
      request.ids = *release;
    else
      request.ids.emplace_back("all");
    request.request_key = OwnKey(setup_.program_run_id, attempt, KeyPhase::kProgramControl, 5U);
    request.expected_hold_revision = revision;
    ++revision;
  }
  if (node_release) {
    OwnerRequest &request = requests.emplace_back();
    request.kind = OwnerRequest::Kind::kReleaseSelection;
    request.request_key = OwnKey(setup_.program_run_id, attempt, KeyPhase::kProgramControl, 7U);
    request.node = node;
    request.expected_hold_revision = revision;
  }
  return requests;
}

void RunOwner::AdvanceContinue(Pending pending) {
  // OD-445 (2): a hold its branch's ending resolved has no command row; its
  // hold already ended (OnHeldResultEnded), only its releases follow.
  const bool ended = !pending.row.has_value();
  const NodeRecord *record = Node(pending.node);
  if (!ended && (record == nullptr || record->attempt != pending.attempt || !record->failure_hold)) {
    Refuse(*pending.row, StaleOffer(ErrorReason::failure_hold_ended, nullptr));
    return;
  }
  if (!pending.continue_releases.empty()) {
    pending.kind = Pending::For::kContinueRelease;
    pending.request = std::move(pending.continue_releases.front());
    pending.continue_releases.erase(pending.continue_releases.begin());
    if (!ended)
      progress_.OnStep(*pending.row, "releasing");
    Send(std::move(pending));
    return;
  }
  if (ended)
    return;
  // OD-442: the continued failure is the latest one: if it ends the tree,
  // it is the run's reason.
  SetLastFailure(pending.node, *record->failure_hold);
  ResolveFailureHold(pending.node, ParkedOutcome::kFailed, *pending.row);
  Audit(AuditEvent::RecoveryActionApplied{pending.offer_id, link::P2RecoveryOfferAction::continue_with_failure,
                                          pending.node, pending.attempt, true});
  progress_.OnEnded(*pending.row, std::nullopt);
}

void RunOwner::ApplyAnswer(const std::uint64_t row, const RecoveryActionRequest &request, const Object &question,
                           const std::string &option) {
  // runtime.py `_answer_operator_question`: no Kernel effect, no motion; the
  // run hands the answer to the node, which ends on its next tick.
  const std::string node = TextMember(question, "node_instance_id");
  const auto attempt = CountMember(question, "node_attempt_id");
  Object chosen;
  if (const CanonicalValue *options = FindMember(question, "options"); options != nullptr && options->is_array())
    for (const auto &item : options->as_array())
      if (item.is_object() && TextMember(item.as_object(), "option_id") == option)
        chosen = item.as_object();
  progress_.OnStep(row, "recovering");
  if (run_ != nullptr && attempt.has_value())
    run_->DeliverLocal(Command{setup_.program_run_id, NodeAddress{node, *attempt},
                               "answer_operator_question", {{"option_id", Str(option)}}});
  // The chosen option is an offered one, whose label and result the catalog
  // requires (p2.fbs P2AuditOperatorChoiceAnswered).
  Audit(AuditEvent::OperatorChoiceAnswered{
      node, attempt, option, TextMember(chosen, "label"),
      TextMember(chosen, "result") == "failure" ? link::P2OperatorChoiceResult::failure
                                                : link::P2OperatorChoiceResult::success,
      request.request_key, request.source_label});
  progress_.OnEnded(row, std::nullopt);
}

void RunOwner::ApplyWrite(const RunCommand &command) {
  // The run-revision fence is the cycle owner's (F5).
  const auto &request = std::get<BlackboardWriteRequest>(command.request);
  const std::string &key = request.key;
  if (setup_.store == nullptr || key.empty()) {
    Refuse(command.row, TypedError::Make(codes::kBlackboardWriteFailed, ErrorReason::write_incomplete));
    return;
  }
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = setup_.program_run_id;
  // A persistent-value edit names its request and source (the register's
  // audit, S2.5).
  if (!request.request_key.empty())
    origin.request_key = request.request_key;
  // The edit made through the live run is the run's runtime control's: its
  // audit names `runtime_control` (persistent_values.py
  // `a_live_run_owns_the_values_and_serializes_operator_edits`), not the
  // caller's label.
  auto written = setup_.store->WriteInput(key, request.value, origin);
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
  const auto &request = std::get<ValueResetRequest>(command.request);
  const std::string &key = request.key;
  if (setup_.store == nullptr || key.empty()) {
    Refuse(command.row, TypedError::Make(codes::kBlackboardWriteFailed, ErrorReason::reset_key_missing));
    return;
  }
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = setup_.program_run_id;
  if (!request.request_key.empty())
    origin.request_key = request.request_key;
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

void RunOwner::SetReason(TypedError reason) {
  reason_ = std::move(reason);
}

void RunOwner::SetLastFailure(const std::string &node, const NodeFailure &failure) {
  last_failure_ = std::pair<std::string, NodeFailure>{node, failure};
  RefreshFailedRow();
}

void RunOwner::RefreshFailedRow() {
  // The failed run's own row follows its node's latest facts (0.4.1 read
  // them when the status was built).
  const NodeRecord *failed = last_failure_.has_value() ? Node(last_failure_->first) : nullptr;
  if (failed != nullptr)
    FillOperationFailureRow(*failed, failed_row_);
  else
    failed_row_.present = false;
}

void RunOwner::EndRun(std::optional<TypedError> reason) {
  if (RunEnding())
    return;
  if (reason.has_value() && !reason_.has_value())
    SetReason(std::move(*reason));
  stop_requested_ = true;
  SetState(RunState::kStopping);
  DiscardAhead();  // D24
  // E4, OD-438: a Start held before admission (an earlier Stop's or Halt's)
  // shows not started once the run ends.
  MarkAllLeaves();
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

void RunOwner::Refuse(const std::uint64_t row, TypedError error) { progress_.OnEnded(row, std::move(error)); }

std::variant<RequestRef, TypedError> RunOwner::SendRequest(const OwnerRequest &request) {
  // The typed input views of `request` (ruling 10), alive for this call:
  // Send encodes them before it returns.
  using Kind = OwnerRequest::Kind;
  const std::uint64_t run = setup_.program_run_id;
  request_views_.clear();
  for (const auto &id : request.ids)
    request_views_.emplace_back(id);
  const link::Seq<std::string_view> ids{request_views_.data(), request_views_.size()};
  link::RequestContextIn context;
  context.request_key = request.request_key;
  link::ProgramExecutionSelectionRequestIn selection;
  selection.schema_version = link::ProgramExecutionSelectionSchema::v3;
  selection.request_context = &context;
  selection.program_run_id = run;
  selection.group_ids = ids;
  link::StartProgramSelectionCommandIn start;
  link::ReleaseProgramSelectionCommandIn release;
  link::StopProgramSelectionCommandIn stop;
  link::ReleaseHaltCommandIn release_halt;
  link::MockIoRunPauseRequestIn pause;
  link::SetMockIoRunPausedCommandIn set_paused;
  link::ProgramNodeMotionAttentionCheckIn check;
  link::CheckProgramNodeMotionAttentionCommandIn attention;
  link::OperationRecoveryRequestIn recovery;
  link::ApplyOperationRecoveryCommandIn apply;
  link::CloseOperationCommandIn close;
  link::ProgramRunEndIntentIn end;
  link::StopProgramRunCommandIn stop_run;
  std::array<char, 20U> revision{};
  OutgoingRequest::L1 frame;
  if (request.component_id.has_value())
    frame.element.component_id = *request.component_id;
  if (request.command_target_id.has_value())
    frame.element.command_target_id = *request.command_target_id;
  switch (request.kind) {
    case Kind::kStartSelection:
    case Kind::kReleaseSelection:
      // Today's selection request (program_runtime.py
      // `execution_selection_request`); a release by node names its node.
      context.source_label = "program_selection_control";
      if (request.node.has_value())
        selection.node_instance_id = *request.node;
      if (request.kind == Kind::kStartSelection) {
        Attribute(start, link::L1Request::run_start_program_selection);
        start.request = &selection;
        start.expected_hold_revision = request.expected_hold_revision;
        frame.body = {link::L1Request::run_start_program_selection, &start};
      } else {
        Attribute(release, link::L1Request::run_release_program_selection);
        release.request = &selection;
        release.expected_hold_revision = request.expected_hold_revision;
        frame.body = {link::L1Request::run_release_program_selection, &release};
      }
      break;
    case Kind::kStopSelection:
      context.source_label = "program_selection_control";
      if (request.node.has_value())
        selection.stopped_by_node_instance_id = *request.node;
      Attribute(stop, link::L1Request::run_stop_program_selection);
      stop.request = &selection;
      frame.body = {link::L1Request::run_stop_program_selection, &stop};
      break;
    case Kind::kReleaseHalt:
      Attribute(release_halt, link::L1Request::run_release_halt);
      release_halt.program_run_id = run;
      release_halt.expected_hold_revision = request.expected_hold_revision;
      frame.body = {link::L1Request::run_release_halt, &release_halt};
      break;
    case Kind::kMockPause: {
      const CanonicalValue *binding = FindMember(setup_.capture, "program_binding_id");
      pause.schema_version = link::MockIoRunPauseSchema::v2;
      pause.program_binding_id =
          binding != nullptr && binding->is_string() ? std::string_view(binding->as_string()) : std::string_view();
      pause.claim_generation = setup_.claim_generation;
      pause.program_run_id = run;
      const auto written = std::to_chars(revision.data(), revision.data() + revision.size(), request.run_revision);
      pause.run_revision = std::string_view(revision.data(), static_cast<std::size_t>(written.ptr - revision.data()));
      pause.paused = request.paused;
      pause.held_node_instance_ids = ids;
      Attribute(set_paused, link::L1Request::run_set_mock_io_run_paused);
      set_paused.request = &pause;
      frame.body = {link::L1Request::run_set_mock_io_run_paused, &set_paused};
      break;
    }
    case Kind::kAttention:
      // Today's attention check (program_runtime.py
      // `node_motion_attention_request`).
      context.source_label = "program_recovery_control";
      check.schema_version = link::ProgramNodeMotionAttentionCheckSchema::v2;
      check.request_context = &context;
      check.program_run_id = run;
      check.node_instance_id = request.node.has_value() ? std::string_view(*request.node) : std::string_view();
      Attribute(attention, link::L1Request::run_check_program_node_motion_attention);
      attention.request = &check;
      frame.body = {link::L1Request::run_check_program_node_motion_attention, &attention};
      break;
    case Kind::kOperationRecovery:
      recovery.request_key = request.request_key;
      recovery.action = request.action;
      recovery.principal_id = "program_runner";
      recovery.expected_assessment_revision = *request.expected_assessment_revision;
      recovery.expected_control_command_epoch = request.expected_control_command_epoch;
      recovery.expected_execution_id = request.expected_execution_id;
      recovery.reason = request.reason;
      recovery.fresh_motion_attempt = request.fresh_motion_attempt;
      apply.operation_id = request.operation_id;
      apply.expected_operation_revision = request.expected_operation_revision;
      apply.request = &recovery;
      frame.body = {request.row, &apply};
      break;
    case Kind::kOperationClose:
      close.operation_id = request.operation_id;
      close.expected_operation_revision = request.expected_operation_revision;
      close.request_key = request.request_key;
      close.principal_id = "program_runner";
      close.expected_assessment_revision = request.expected_assessment_revision;
      close.expected_control_command_epoch = request.expected_control_command_epoch;
      close.expected_execution_id = request.expected_execution_id;
      close.reason = request.reason;
      frame.body = {request.row, &close};
      break;
    case Kind::kStopRun:
      // Today's members (production_ports.py 3857-3865): {request_context,
      // program_run_id}; the reason stays local.
      context.source_label = "manyforge_behavior";
      end.request_context = &context;
      end.program_run_id = run;
      Attribute(stop_run, link::L1Request::run_stop_program_run);
      stop_run.request = &end;
      frame.body = {link::L1Request::run_stop_program_run, &stop_run};
      break;
    case Kind::kNone:
      break;
  }
  OutgoingRequest out;
  out.frame = frame;
  out.run_work = true;  // the run's own routes: its Stops and its work (OD-497 (29a))
  return requests_.Send(run, out, *this);
}

void RunOwner::Send(Pending pending) {
  std::variant<RequestRef, TypedError> sent;
  if (pending.kind == Pending::For::kFrame && pending.frame.has_value()) {
    // The run's frames go on its own routes (OD-497 (29a), OD-510 (9)).
    OutgoingRequest out = publication_request_.Build(*pending.frame);
    out.run_work = true;
    sent = requests_.Send(setup_.program_run_id, out, *this);
  } else {
    sent = SendRequest(pending.request);
  }
  Track(std::move(pending), std::move(sent));
}

void RunOwner::Track(Pending pending, std::variant<RequestRef, TypedError> sent) {
  if (auto *refused = std::get_if<TypedError>(&sent)) {
    if (pending.kind == Pending::For::kFrame && pending.frame.has_value() && setup_.store != nullptr) {
      // Not sent: the frame's outcome is source loss (S2.2 `OnUnknown`).
      if (ValuePublisher *publisher = setup_.store->publisher()) {
        std::vector<PublicationFrame> next;
        static_cast<void>(publisher->OnUnknown(*pending.frame, refused->error(), next));
        for (auto &frame : next)
          SendFrame(*publisher, std::move(frame));
      }
      FrameAnswered(*pending.frame);
      return;
    }
    if (pending.kind == Pending::For::kStopGroups && pending.request.kind == OwnerRequest::Kind::kMockPause)
      mock_pause_in_flight_ = mock_pause_due_ = false;  // not sent: none in flight (29c)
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

void RunOwner::OnAnswer(const RequestRef request, const LinkFrame &frame) {
  if (HandlePreparationAnswer(request, &frame)) return;
  if (!frame.is_result())
    return;  // accepted, facts: the result follows (R1)
  const auto found = pending_.find(request);
  if (found == pending_.end())
    return;
  Pending pending = std::move(found->second);
  pending_.erase(found);
  std::optional<TypedError> refusal;
  if (const link::LinkError *error = frame.refusal())
    refusal = TypedError::Of(frame.message(), *error);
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
        Refuse(*pending.row, TypedError::Make(codes::kCycleRecoveryOfferStale, ErrorReason::failure_hold_ended));
        return;
      }
      if (const auto owner = owner_after_attention_.find(*pending.row); owner != owner_after_attention_.end()) {
        // An owner retry: the failed step's owner recovery now.
        Pending recovery = std::move(owner->second);
        owner_after_attention_.erase(owner);
        recovery.hold_revision = scope_.hold_revision;  // captured as it is sent
        progress_.OnStep(*pending.row, "recovering");
        Send(std::move(recovery));
        return;
      }
      ReleaseFailureHold(pending.node, ParkedOutcome::kEnterAgain, *pending.row);
      NoteRetry(*pending.row, pending.node);
      progress_.OnEnded(*pending.row, std::nullopt);
      return;
    case Pending::For::kContinueClose: {
      // production_ports.py `_close_task`: closed only when the Kernel
      // accepted it (the outcome is nested under `result`).
      const link::CloseOperationReply *reply =
          refusal.has_value() || frame.l1_result() == nullptr ? nullptr
                                                              : frame.l1_result()->value_as_target_close_operation();
      const bool closed = reply != nullptr && reply->result()->accepted();
      if (!closed) {
        TypedError cause = refusal.has_value() ? std::move(*refusal)
                                               : TypedError::Make(codes::kCycleRecoveryActionRejected,
                                                                  ErrorReason::not_eligible_to_close);
        if (pending.row.has_value())
          progress_.OnEnded(*pending.row, std::move(cause));
        else  // OD-445 (2): the resolution without a command is never silent
          Audit(AuditEvent::HeldFailureResolutionRefused{pending.node, std::string(cause.code())});
        return;
      }
      if (NodeRecord *record = Node(pending.node); record != nullptr && record->attempt == pending.attempt) {
        NoteRecoveryRetirement(*record, pending.request);
        Changed();  // OD-467 (h): the offer and the status follow the retirement
      }
      if (scope_.hold_revision != pending.hold_revision) {
        // A newer Stop meanwhile: nothing is released (its own Resume does).
        if (pending.row.has_value())
          Refuse(*pending.row, ResumeIncomplete(ErrorReason::stopped_during_continue));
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
          Audit(AuditEvent::HeldFailureResolutionRefused{pending.node, std::string(refusal->code())});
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
          if (const link::L1ResultFrame *result = frame.l1_result())
            static_cast<void>(publisher->OnResult(*pending.frame, *result, next));
          for (auto &frame : next)
            SendFrame(*publisher, std::move(frame));
        }
        FrameAnswered(*pending.frame);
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
      if (!refusal.has_value()) {
        // The Kernel's outcome is nested under `result` (kernel_client.py `recover`).
        const link::ApplyOperationRecoveryReply *reply = RecoveryReplyOf(frame);
        const link::RecoveryActionResult *outcome = reply != nullptr ? reply->result() : nullptr;
        if (outcome == nullptr || !outcome->accepted())
          refusal = OwnerRejected(outcome != nullptr ? outcome->error() : nullptr);
      }
      if (refusal.has_value()) {
        // A handover whose cleanup was partly accepted says so
        // (runtime.py `manual_handover_cleanup_incomplete`).
        if (waiting->second.handover && waiting->second.outstanding < waiting->second.total)
          refusal = CleanupIncomplete(*refusal);
        resume_recovery_.erase(waiting);
        progress_.OnEnded(*pending.row, std::move(refusal));
        return;
      }
      // program_run_owner.py `_recover_stopped_item` (2778-2782): an accepted
      // recovery resolves the node's intervention before the release, so a
      // refused release is retried later without recovering it again.
      if (NodeRecord *record = Node(pending.node); record != nullptr && record->attempt == pending.attempt) {
        NoteRecoveryRetirement(*record, pending.request);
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
      Send(std::move(release));
      return;
    }
    case Pending::For::kHandoverRead: {
      const link::L1ResultFrame *result = refusal.has_value() ? nullptr : frame.l1_result();
      HandoverProof(*pending.row, result != nullptr ? result->value_as_run_read_manual_handover() : nullptr,
                    std::move(refusal));
      return;
    }
    case Pending::For::kOwnerRecovery:
      OwnerRecoveryAnswered(pending, refusal.has_value() ? nullptr : RecoveryReplyOf(frame), frame.message(),
                            std::move(refusal));
      return;
    case Pending::For::kStopGroups:
      // OD-470 (bd) H16: a refused Mock pause or resume is not sent again
      // (the snapshot stays recorded as sent); the run fails with the host's
      // typed refusal.
      if (pending.request.kind == OwnerRequest::Kind::kMockPause) {
        mock_pause_in_flight_ = false;
        if (refusal.has_value()) {
          mock_pause_due_ = false;
          EndRun(std::move(*refusal));
          Changed();
          return;
        }
        if (std::exchange(mock_pause_due_, false))
          SendMockPause();  // OD-497 (29c): the latest snapshot, if it changed
      }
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
            Audit(AuditEvent::RecoveryActionApplied{pending.offer_id, OfferAction(pending.action), pending.node,
                                                    pending.attempt, true});
        } else {
          refusal = CompletedRelease(*refusal);
        }
      }
      if (pending.row.has_value())
        progress_.OnEnded(*pending.row, std::move(refusal));
      return;
  }
}

void RunOwner::OnLinkLost(const RequestRef request, const LinkLost &lost) {
  if (HandlePreparationAnswer(request, nullptr)) return;
  const auto found = pending_.find(request);
  if (found == pending_.end())
    return;
  if (found->second.kind == Pending::For::kFrame && found->second.frame.has_value()) {
    const PublicationFrame frame = *found->second.frame;
    pending_.erase(found);
    if (setup_.store != nullptr)
      if (ValuePublisher *publisher = setup_.store->publisher()) {
        std::vector<PublicationFrame> next;
        const TypedError failure = LinkClosedError(lost);
        static_cast<void>(publisher->OnUnknown(frame, failure.error(), next));
      }
    FrameAnswered(frame);
    return;
  }
  if (found->second.row.has_value()) {
    progress_.OnEnded(*found->second.row, LinkClosedError(lost));
  }
  pending_.erase(found);
}

// ---------------------------------------------------------------------------
// Events (E12: the facts the Stop is recorded from, in arrival order).
// ---------------------------------------------------------------------------

std::size_t RunOwner::ArmedBound(const Slot slot) const {
  // A's commit result lists the gap of the arm sent after A (ArmMotion): at
  // most its effects (`sent`) and its confirm items, the gap's confirmed
  // members and guards (`confirmed`). That gap is an entry of A's own
  // look-ahead (LookAheadOf, Visible); every route's every entry and
  // alternative is counted, so whichever is selected at the arm is covered.
  std::size_t most = 0U;
  const auto count = [&](const auto &self, const LookAheadEntry &entry) -> void {
    most = std::max(most, entry.gap.size() + entry.gap_guards.size());
    for (const LookAheadEntry &alternative : entry.alternatives)
      self(self, alternative);
  };
  if (slot < routed_.size())
    for (const RoutedLookAhead::Variant &variant : routed_[slot].variants)
      for (const LookAheadEntry &entry : variant.entries)
        count(count, entry);
  return most;
}

std::size_t RunOwner::ArmedItems() const {
  std::size_t most = 0U;
  for (Slot slot = 0U; slot < routed_.size(); ++slot)
    most = std::max(most, ArmedBound(slot));
  return most;
}

operation_rows::RowBound RunOwner::RowBoundOf(const std::string_view node_instance_id) const {
  operation_rows::RowBound bound;
  if (const auto leaf = setup_.leaves.find(node_instance_id); leaf != setup_.leaves.end()) {
    // As the host counts a rule (host_rule_capacities.hpp CountRule): one
    // input per signal and per rule-state or I/O-anomaly key, one for the
    // Program-values source of its keys; every key counted as read, its
    // value at most a Program value text (OD-642).
    const OwnedLeaf &own = leaf->second;
    bound.rule_read_keys = own.rule_keys.size();
    bound.rule_inputs = own.rule_signals + (own.rule_keys.empty() ? 0U : 1U);
    for (const std::string &key : own.rule_keys)
      if (IsInterruptStateKey(key) || IsIoAnomalyKey(key))
        ++bound.rule_inputs;
  }
  if (const auto record = nodes_.find(node_instance_id); record != nodes_.end())
    bound.armed = ArmedBound(record->second.slot);
  return bound;
}

void RunOwner::ReserveRows(const link::catalog::RuntimeCapacities &capacities) {
  // Per node, not per branch: a held node's rows are read after its branch
  // went on (OfferOf, RecoveryFor, its held attempt's History record at its
  // next attempt or the run's end). Each at its node's own bound; the
  // admission copies once per distinct bound.
  admitted_rows_.clear();
  std::map<operation_rows::RowBound, std::uint32_t> sets;
  for (auto &[node, record] : nodes_) {
    const auto leaf = setup_.leaves.find(node);
    if (leaf == setup_.leaves.end() || !NodeActionFactory::KeepsOperationRows(leaf->second.node_id))
      continue;
    const operation_rows::RowBound bound = RowBoundOf(node);
    record.rows.Reserve(capacities, bound);
    const auto [found, added] = sets.try_emplace(bound, static_cast<std::uint32_t>(admitted_rows_.size()));
    if (added) {
      AdmissionRows &copies = admitted_rows_.emplace_back();
      const std::size_t offsets = operation_rows::Offsets(capacities, bound);
      copies.assessment.Reserve(operation_rows::AssessmentBytes(capacities, bound), offsets);
      copies.submit.Reserve(operation_rows::SubmitBytes(capacities, bound),
                            operation_rows::SubmitOffsets(capacities, bound));
      copies.command.Reserve(operation_rows::GripperCommandBytes(), offsets);
    }
    record.admission = found->second;
  }
  admitted_frame_.Reserve(latch_bounds::FrameResultBytes(), latch_bounds::kErrorOffsets);
  // The operation failure rows' typed failures (C2): a terminal cause copied
  // whole is at most a LinkError (a constant, OD-547).
  error_bytes_ = link::catalog::kLinkErrorMaxWireBytes;
  const std::size_t failure = latch_bounds::ResultErrorBytes();
  for (auto &failure_row : operation_failures_)
    failure_row.failure.Reserve(failure);
  failed_row_.failure.Reserve(failure);
}

RequestRows *RunOwner::RequestRowsOf(const std::string_view node_instance_id) {
  const auto found = nodes_.find(node_instance_id);  // not Node(): reading marks nothing
  return found != nodes_.end() ? &found->second.rows : nullptr;
}

std::optional<LinkBreach> RunOwner::Admit(const LinkFrame &frame) {
  // OD-510 (2): each row is copied once, here, with the bound its node's
  // rows have (the run's capacities at the node's own bound, ReserveRows; the
  // same as its node's and its leaf's copies); one that does not fit breaks
  // the link's rule. The copy is the node's (OnFrame swaps it in).
  admitted_message_ = nullptr;
  const auto request = frame.request_id();
  if (!request.has_value())
    return std::nullopt;
  const RequestRef ref{frame.link(), *request};
  for (const auto &[robot, prep] : preparations_) {
    // E12 (OD-603): A's commit sends every armed gap effect with B; a commit
    // result that does not list one breaks the peer's contract.
    if (prep.arm && !prep.committed && prep.attempted_after == ref)
      if (const auto *result = frame.l1_result(); result != nullptr && frame.refusal() == nullptr) {
        const auto *prior = result->value_as_target_submit() != nullptr ? result->value_as_target_submit()
                                                                       : result->value_as_target_arm();
        if (prior != nullptr && prior->outcome() == link::MotionOutcome::succeeded &&
            prior->ended_by() == link::MotionEndedBy::commit)
          for (const GapMember &member : prep.arm->gap.members) {
            if (member.kind != GapMemberKind::kEffect)
              continue;
            bool sent = false;
            if (const auto *effects = prior->sent())
              for (const link::SentEffect *effect : *effects)
                sent = sent || (effect->request_id() == member.request->request_id &&
                                SameAddress(effect->node(), member.attempt));
            if (!sent)
              return LinkBreach{"result.submit.sent", link::ProblemKind::not_allowed};
          }
      }
    if (!prep.arm || prep.arm->request != ref || prep.committed) continue;
    if (frame.l1_fact_type() == link::L1Fact::operation_assessment)
      return LinkBreach{"fact.operation_assessment", link::ProblemKind::not_allowed};
    if (const auto *result = frame.l1_result(); result != nullptr && frame.refusal() == nullptr) {
      const auto *arm_result = result->value_as_target_arm();
      if (arm_result == nullptr || arm_result->outcome() != link::MotionOutcome::not_started)
        return LinkBreach{"result.arm", link::ProblemKind::not_allowed};
    }
    break;
  }
  const auto named = request_nodes_.find(ref);
  NodeRecord *record = named != request_nodes_.end() ? Node(named->second) : nullptr;
  AdmissionRows *copies =
      record != nullptr && record->rows.assessment.reserved() ? &admitted_rows_[record->admission] : nullptr;
  // The copy's own refusal (AdmissionProblem): over the run's declared
  // capacities, or a row the schema's rules refuse.
  const auto breach = [](const std::string_view what, const link::EncodeError error) {
    return std::optional<LinkBreach>(LinkBreach{what, AdmissionProblem(error)});
  };
  if (const link::L1ResultFrame *result = frame.l1_result()) {
    if (copies != nullptr) {
      const auto *submit = result->value_type() == link::L1Result::target_arm
          ? result->value_as_target_arm() : result->value_as_target_submit();
      if (submit != nullptr && !copies->submit.SetCopy(*submit))
        return breach("result.submit", copies->submit.error());
      const auto *command = result->value_as_target_gripper_command();
      if (command != nullptr && !copies->command.SetCopy(*command))
        return breach("result.gripper_command", copies->command.error());
      if (submit != nullptr || command != nullptr)
        admitted_message_ = frame.message().data();
    }
    // A publication's result or a refusal: a leaf keeps the frame whole
    // (its frame_result and refusal latches); measured by the same copy.
    if (admitted_frame_.reserved() &&
        (result->error() != nullptr || result->value_type() == link::L1Result::values_publish_program_bbkeys)) {
      const bool fits = admitted_frame_.SetCopy(*result);
      admitted_frame_.Clear();
      if (!fits)
        return breach("result", admitted_frame_.error());
    }
    return std::nullopt;
  }
  if (const link::L1FactFrame *fact = frame.l1_fact(); fact != nullptr && copies != nullptr) {
    if (const auto *assessment = fact->fact_as_operation_assessment()) {
      if (!copies->assessment.SetCopy(*assessment->value()))
        return breach("fact.operation_assessment", copies->assessment.error());
      admitted_message_ = frame.message().data();
    }
  }
  return std::nullopt;
}

void RunOwner::OnEvent(const RunEvent &event) {
  if (const auto *frame = std::get_if<LinkFrame>(&event)) {
    OnFrame(*frame);
    admitted_message_ = nullptr;  // an admission copy is its own frame's only
    return;
  }
  if (const auto *lost = std::get_if<LinkLost>(&event)) {
    // OD-405: a component fault; every run ends, failed with the link's code
    // (OD-470 (r), C-291; also when a Stop was already ending it). F3 may not
    // come again: an end that waits for it ends now.
    if (RunStateTerminal(state_))
      return;
    // OD-470 (bi) (decision 125, E12): a Program Stop whose outcome the
    // controller already reported (no node still stopping) keeps its end:
    // the run ends `stopped`. The engine's link fault is latched either way
    // (CycleOwner::OnLinkClosed).
    if (state_ == RunState::kStopping && frozen_ == "program_end" && scope_.stopping_nodes.empty()) {
      if (tree_end_.has_value())
        FinishRun();
      return;
    }
    link_lost_ = true;
    TypedError cause = LinkClosedError(*lost);
    if (!reason_.has_value())
      SetReason(cause);
    EndRun(std::move(cause));
    if (tree_end_.has_value() && !RunStateTerminal(state_))
      FinishRun();
  }
}

void RunOwner::OnFrame(const LinkFrame &frame) {
  if (OnBlendFrame(frame)) return;
  if (OnLateAnswerFrame(frame)) return;
  if (const link::L1FactFrame *fact = frame.l1_fact()) {
    switch (fact->fact_type()) {
      case link::L1Fact::run_scope:
        // The previous value stays beside the new one (their buffers swapped).
        previous_scope_.Keep(frame.message(), fact->fact_as_run_scope()->value());
        std::swap(previous_scope_, run_scope_);
        OnRunScope(fact);
        return;
      case link::L1Fact::rule_state: {
        // F6 is "ordered" (item 6): each state seen since the last delivery,
        // in first-seen order, then the latest.
        const link::RuleStateFact *rule = fact->fact_as_rule_state();
        const std::string_view rule_id = rule->subject()->rule_id()->string_view();
        ForEachEdge(*fact, [&](const link::FactEdge &edge) {
          if (edge.member() == 0U)
            WriteRuleState(rule_id, static_cast<link::RuleState>(edge.value()));
        });
        WriteRuleState(rule_id, rule->value() != nullptr ? rule->value()->state() : flatbuffers::nullopt);
        return;
      }
      case link::L1Fact::value_source_ready:
        // O20: the host's ready fact for this run's pending source: a new
        // baseline from the values now (the store ignores it unless pending).
        if (setup_.store != nullptr)
          setup_.store->SourceReady();
        return;
      case link::L1Fact::system_value:
        if (setup_.store != nullptr)
          OnSystemValue(*fact->fact_as_system_value());
        return;
      case link::L1Fact::operation_assessment:
        OnAssessment(frame, *fact->fact_as_operation_assessment());
        return;
      default:
        return;
    }
  }
  const auto request = frame.request_id();
  if (!request.has_value())
    return;
  const RequestRef ref{frame.link(), *request};
  // D24, O4: a read taken ahead, or B's I/O confirm read (OD-651), is sent
  // as the run's (AheadContext); its answer is the run owner's until the
  // tree enters its node.
  if (OnConfirmReadAnswer(ref, &frame) || OnAheadAnswer(ref, &frame))
    return;
  const auto node = NodeOfRequest(ref);
  if (!node.has_value())
    return;
  NodeRecord &record = *Node(*node);
  // O4 with spec 260: the request's first answer (its acceptance, its
  // refusal's details, or a result without an acceptance) carries its input
  // script's acknowledged START.
  if (const link::StartMockIoNodeSimulationReply *start = MockStartOf(frame))
    RecordMockStart(*node, record, *start);
  if (frame.is_accepted()) {
    record.phase = RequestPhase::kAnswered;
    CountOperation(record);
    if (record.request_type == link::L1Request::target_submit) WithdrawBlendFor(*node, record);
    return;
  }
  if (const link::LinkError *error = frame.refusal()) {
    // The Stop's fence held the Start before admission (B's held
    // preparation): held before admission while the Stop holds the node.
    // An ending run (a Program Stop, Reset) records nothing for it: not
    // started, as if it never ran (E4, OD-438).
    const std::string_view code = error->code()->string_view();
    if ((code == codes::kProgramNodeStopFenceActive || code == codes::kProgramRunStopFenceActive) &&
        scope_.held_nodes.contains(*node) && !record.recorded_without_event && !RunEnding()) {
      record.recorded_without_event = true;
      Record(*node, record, HeldBeforeAdmission(scope_.hold_revision, error));
      WakeWaiting();  // OD-447: the node is no longer stopping
    }
    return;
  }
  if (const link::L1ResultFrame *result = frame.l1_result()) {
    // A Start the element withdrew before admission while the Stop holds the
    // node (`not_started`, B's held preparation): held before admission, as
    // the refusal above (OD-440, OD-447; OD-498 (a) A1).
    if (result->value_type() == link::L1Result::withdrawn && scope_.held_nodes.contains(*node) &&
        !record.recorded_without_event && !RunEnding()) {
      record.recorded_without_event = true;
      Record(*node, record, HeldBeforeAdmission(scope_.hold_revision));
      WakeWaiting();  // OD-447: the node is no longer stopping
      return;
    }
    // OD-511: a submit's or a pneumatic command's value is kept (its
    // admission copy, OD-510 (2)); any result's type.
    const bool admitted = admitted_message_ == frame.message().data();
    admitted_message_ = nullptr;
    record.rows.result_type = result->value_type();
    const link::IoOutputWriteResult *write = nullptr;
    if (const auto *single = result->value_as_io_set_io_output())
      write = single->result();
    else if (const auto *multiple = result->value_as_io_set_io_outputs())
      write = multiple->result();
    if (write != nullptr && write->outcome() == link::ActionOutcome::succeeded && write->details() != nullptr)
      for (const auto detail : *write->details())
        record.io_write_details |= IoWriteDetailBit(static_cast<link::IoOutputWriteDetail>(detail));
    const auto *submit = result->value_type() == link::L1Result::target_arm
        ? result->value_as_target_arm() : result->value_as_target_submit();
    if (submit != nullptr) {
      if (record.active) RecordUnarmedBlendEnd(record, *submit);
      KeepRow(record.rows.submit_result, admitted ? &admitted_rows_[record.admission].submit : nullptr, *submit);
      KeepTriggerAnswers(record, *submit);
    } else
      record.rows.submit_result.Clear();
    if (const auto *command = result->value_as_target_gripper_command())
      KeepRow(record.rows.command_result, admitted ? &admitted_rows_[record.admission].command : nullptr, *command);
    else
      record.rows.command_result.Clear();
    record.rows.result_message = frame.message().data();  // kept: its leaf reads it (OD-513 (14))
    record.phase = RequestPhase::kAnswered;
    CountOperation(record);
    if (last_failure_.has_value() && last_failure_->first == *node)
      RefreshFailedRow();
  }
  // A pneumatic command's result ends its `stopping` (no Kernel facts
  // follow it); a halted tree takes a result only at Execute, so it is shown
  // now (SucceededWhileHalted).
  const bool shown =
      record.request_type == link::L1Request::target_gripper_command || (run_ != nullptr && run_->halted());
  RecordStops();
  WakeWaiting();  // OD-447: a stop recorded from the result ends `stopping`
  if (shown)
    Changed();
}

void RunOwner::OnSystemValue(const link::SystemValueFact &fact) {
  // OD-422 (2): every F7 and every loss, once each, in arrival order.
  if (const auto *subject = fact.subject_as_active_tcp()) {
    // S1.6 F7: the key is the entry's target (active_tcp_mirror.py); a null
    // entry makes the robot's last written key unavailable.
    const auto *value = fact.value_as_active_tcp();
    WriteActiveTcp(subject->target()->component_id()->string_view(), value != nullptr ? value->entry() : nullptr);
    return;
  }
  if (const auto *subject = fact.subject_as_io_anomaly()) {
    // Every change, in arrival order: the counters are a level, the latest wins.
    if (const auto *value = fact.value_as_io_anomaly(); value != nullptr)
      WriteIoAnomaly(subject->target()->component_id()->string_view(), *value);
    return;
  }
  const auto *subject = fact.subject_as_grasp_lost();
  const auto *value = fact.value_as_grasp_lost();
  if (subject == nullptr || value == nullptr)
    return;
  // S1.6 F7: the Program key comes from the captured binding (D38; the host
  // no longer carries the runner's `set_key`); each loss once (OD-422 (2)).
  const std::string target = std::string(subject->target()->component_id()->string_view()) + "/" +
                             std::string(subject->target()->command_target_id()->string_view());
  const auto key = setup_.grasp_lost_keys.find(target);
  if (key == setup_.grasp_lost_keys.end() ||
      !mirrored_.insert(target + "#" + std::string(value->sequence()->string_view())).second)
    return;
  WriteOrigin origin;
  origin.value_source = "grasp_lost";
  origin.program_run_id = setup_.program_run_id;
  const auto wrote = setup_.store->WriteInput(key->second, CanonicalValue(true), origin);
  if (const auto *refused = std::get_if<TypedError>(&wrote); refused != nullptr && setup_.log != nullptr)
    setup_.log->Line(core::LogSeverity::kWarning, std::string(refused->code()),
                     "grasp-lost key " + key->second + " could not be written: " + ErrorJson(*refused));
}

void RunOwner::OnAssessment(const LinkFrame &frame, const link::OperationAssessmentFact &fact) {
  const auto node = NodeOfRequest(RequestRef{frame.link(), fact.subject()->request_id()});
  if (node.has_value()) {
    NodeRecord &record = *Node(*node);
    // F4 is "pending" (decision 157): every row arrives. The row replaces
    // the last one; the owner's resulting assessment and a retirement noted
    // on the last row end with it.
    const bool admitted = admitted_message_ == frame.message().data();
    admitted_message_ = nullptr;
    KeepRow(record.rows.assessment, admitted ? &admitted_rows_[record.admission].assessment : nullptr, *fact.value());
    record.owner_result.Clear();
    record.acknowledged_non_moving = false;
    record.retired = false;
    if (const link::RecoveryAssessment *assessment = fact.value()->recovery_assessment();
        assessment != nullptr && assessment->observed_state_available())
      record.had_observed_state = true;
    if (record.phase == RequestPhase::kSent)
      record.phase = RequestPhase::kAnswered;
    CountOperation(record);
    if (last_failure_.has_value() && last_failure_->first == *node)
      RefreshFailedRow();
    // OD-499 (60) P2: a held failure's own row follows its node's latest
    // facts as well; the F4 may follow the result (`facts_follow_result`), so
    // the row the hold filled may still be empty. The run revision the
    // operator saw at the hold stays (FillOperationFailureRow keeps it).
    if (record.failure_hold.has_value())
      FillOperationFailureRow(record, operation_failures_[record.slot]);
  }
  RecordStops();
  WakeWaiting();
  Changed();
}

void RunOwner::StartFromScope(const KeptFact &value) {
  previous_scope_ = value;
  std::swap(previous_scope_, run_scope_);
  OnRunScope(nullptr);
}

void RunOwner::OnRunScope(const link::L1FactFrame *const frame) {
  const link::RunScopeValue *value = run_scope_.as<link::RunScopeValue>();
  if (value == nullptr || value->scope() == nullptr)
    return;
  const link::RunScopeValue *before = previous_scope_.as<link::RunScopeValue>();
  const link::ProgramExecutionScope *fact = value->scope();
  const link::ProgramExecutionScope *fact_before = before != nullptr ? before->scope() : nullptr;
  const StopScope scope = StopScopeFromFact(*value, setup_.node_ids);
  // The Halt's cause (kind, source label) before this fact (S2.8).
  const auto halt_cause = [](const link::RunScopeValue *of) {
    const link::ProgramRunHold *hold = of != nullptr ? of->program_run_hold() : nullptr;
    return hold != nullptr
               ? std::pair{hold->frozen_kind(), hold->frozen_source_label() != nullptr
                                                    ? hold->frozen_source_label()->string_view()
                                                    : std::string_view()}
               : std::pair{flatbuffers::Optional<link::StopKind>(), std::string_view()};
  };
  const link::ProgramRunHold *hold = value->program_run_hold();
  const std::string_view frozen =
      hold != nullptr ? link::EnumNameRunFrozenLevel(hold->frozen()) : std::string_view("none");
  // Item 7: F3 is "ordered": the faulted (member 0), stopping (1) and held
  // (2) states seen since the last delivery count as the latest's would;
  // one that differs from the scope before or after moved the holds, and a
  // node faulted on the way faulted the Stop (the frozen level, member 3,
  // likewise).
  bool faulted_seen = false;
  bool moved_seen = false;
  bool stop_frozen_seen = false;
  if (frame != nullptr)
    ForEachEdge(*frame, [&](const link::FactEdge &edge) {
      if (edge.member() == 3U) {
        const auto level = static_cast<link::RunFrozenLevel>(edge.value());
        stop_frozen_seen = stop_frozen_seen || level == link::RunFrozenLevel::halt ||
                           level == link::RunFrozenLevel::program_end;
        return;
      }
      if (edge.element() >= setup_.node_ids.size() || edge.member() > 2U)
        return;
      const std::string &node = setup_.node_ids[edge.element()];
      const auto &before_set = edge.member() == 0U   ? scope_.faulted_nodes
                               : edge.member() == 1U ? scope_.stopping_nodes
                                                     : scope_.held_nodes;
      const auto &after_set = edge.member() == 0U   ? scope.faulted_nodes
                              : edge.member() == 1U ? scope.stopping_nodes
                                                    : scope.held_nodes;
      faulted_seen = faulted_seen || edge.member() == 0U;
      moved_seen = moved_seen || !before_set.contains(node) || !after_set.contains(node);
    });
  for (auto &[robot, prep] : preparations_) {
    if (prep.candidate == nullptr) continue;
    if (frozen != "none" || stop_frozen_seen || scope.held_nodes.contains(*prep.candidate) ||
        scope.stopping_nodes.contains(*prep.candidate) || scope.faulted_nodes.contains(*prep.candidate) ||
        scope.held_nodes.contains(*prep.predecessor) || scope.stopping_nodes.contains(*prep.predecessor) ||
        scope.faulted_nodes.contains(*prep.predecessor))
      DiscardMotionPreparation(prep);
  }
  const bool holds_moved = scope != scope_;
  const auto hold_revision_before = scope_.hold_revision;
  if (!has_initial_scope_) {
    initial_ready_nodes_ = scope.ready_nodes;
    has_initial_scope_ = true;
    groups_dirty_ = true;
    ++selection_revision_;
  }
  if (holds_moved) {
    // M1: the scope's one assignment; what reads it is marked.
    MarkScopeChange(scope);
    groups_dirty_ = true;
    ++selection_revision_;
    offers_dirty_ = true;
    stops_dirty_ = true;
  }
  scope_ = scope;
  if (holds_moved && !scope_.held_nodes.empty())
    DiscardAhead();  // D24: a Stop holds the run's nodes
  // OD-455: a Stop or Halt that touches the run (a new freeze, or a hold of
  // its nodes moved, also on the way: item 7) saves the flight recorder,
  // once per Stop event (F3's `last_stop_event_id`), before the run reacts
  // (a Program Stop may end it in this fact).
  if (const auto stop_event = value->last_stop_event_id();
      setup_.history != nullptr && !RunStateTerminal(state_) && stop_event.has_value() && *stop_event >= 1U &&
      std::optional<std::uint64_t>(*stop_event) != flight_recorder_stop_event_ &&
      ((frozen != frozen_ && frozen != "none") ||
       ((holds_moved || moved_seen) && (frozen != "none" || !scope_.held_nodes.empty())))) {
    flight_recorder_stop_event_ = *stop_event;
    setup_.history->SaveFlightRecorder(
        setup_.program_run_id,
        FlightRecorderTrigger{frozen == "halt" ? "halt" : "stop", std::nullopt, std::nullopt,
                              static_cast<std::uint64_t>(*stop_event), std::nullopt});
  }
  // The selections read two of the scope's members.
  if (fact_before == nullptr || fact_before->selection_release_block_reason() != fact->selection_release_block_reason() ||
      !SameHeldNodes(fact_before->program_held_nodes(), fact->program_held_nodes()))
    ++selection_revision_;
  UpdateHeldClock();
  // Once the run is ending (a Program Stop, its cleanup, ended), a freeze fact
  // changes nothing (test_program_run_owner.py
  // `facts_change_nothing_while_the_run_is_ending`; S2.8).
  const bool ending = RunEnding();
  if (frozen != frozen_ && !ending) {
    const std::string was = frozen_;
    frozen_ = frozen;
    offers_dirty_ = true;  // a freeze or its release changes what the offers can do
    if (frozen == "program_end") {
      EndRun(std::nullopt);  // a Program Stop: the run ends stopped, no fault
    } else if (frozen == "halt") {
      if (run_ != nullptr)
        run_->SetHalted(true);
      for (auto &record : records_)  // OD-673: a Halt held each active attempt
        if (record != nullptr && record->active)
          record->paused = true;
      SetState(scope_.stopping_nodes.empty() ? RunState::kHalted : RunState::kHalting);
      SendMockPause();
    } else if (was == "halt") {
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
        (halt_cause(value) != halt_cause(before) || scope_.hold_revision != hold_revision_before))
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
  // reason code, test_program_run_owner.py 1733, 7638); a node faulted on
  // the way counts (item 7).
  if ((!scope_.faulted_nodes.empty() || faulted_seen) && !reason_.has_value() &&
      (frozen_ == "halt" || frozen_ == "program_end" || stop_frozen_seen || state_ == RunState::kStopping))
    SetReason(TypedError::Make("program_run_stop_failed", ErrorReason::kernel_run_scope_unknown));
  UpdateInterventionState();
  // program_run_owner.py `_advance_once`: a changed Stop observation (held,
  // stopping, settled, faulted) of a running run moves its revision once;
  // the same fact again changes nothing.
  if (holds_moved && (state_ == RunState::kRunning || state_ == RunState::kInterventionRequired))
    ++revision_;
  // A Program Stop's end waits while F3 still shows a node stopping.
  if (tree_end_.has_value() && !RunStateTerminal(state_) && !EndWaitsForStop() && !EndWaitsForAnswers())
    FinishRun();
  Changed();
}

void RunOwner::UpdateInterventionState() {
  if (RunEnding() || frozen_ == "halt")
    return;
  // A failure hold or a recorded intervention (its offer); a node the scope
  // merely holds (ready, or completed while held) is none. M3: only the
  // nodes with an offer or a question are looked at.
  SyncMembers();
  const bool intervention = failure_paused_ || std::any_of(offer_members_.begin(), offer_members_.end(),
                                                           [this](const Slot slot) {
                                                             return records_[slot]->offer_id != 0U;
                                                           });
  SetState(intervention ? RunState::kInterventionRequired : RunState::kRunning);
}

RequestFacts RunOwner::FactsOfRecord(const NodeRecord &record) noexcept {
  RequestFacts facts;
  facts.assessment = record.rows.assessment.get();
  facts.result = record.rows.submit_result.get();
  facts.retired = record.retired;
  if (const auto *owner = record.owner_result.as<link::RecoveryActionResult>())
    facts.recovery = owner->resulting_assessment();
  return facts;
}

const link::RecoveryAssessment *RunOwner::OwnerAssessment(const NodeRecord &record) noexcept {
  return FactsOfRecord(record).recovery_assessment();
}

const link::RecoveryAssessment *RunOwner::HeldAssessment(const NodeRecord &record) noexcept {
  if (!record.hold.has_value() || !record.hold->outcome.has_assessment)
    return nullptr;
  const auto *row = record.rows.hold_assessment.get();
  return row != nullptr ? row->recovery_assessment() : nullptr;
}

void RunOwner::NoteRecoveryRetirement(NodeRecord &record, const OwnerRequest &request) noexcept {
  // An accepted close or replan retires the exact operation; a refused
  // release can be tried again without recovering the operation a second
  // time (its row's `resident` reads false until the next row).
  const auto *row = record.rows.assessment.get();
  if (row != nullptr &&
      (request.kind == OwnerRequest::Kind::kOperationRecovery ||
       request.kind == OwnerRequest::Kind::kOperationClose) &&
      row->operation_id() == request.operation_id)
    record.retired = true;
}

NodeStopFacts RunOwner::FactsOf(const std::string &node, const NodeRecord &record) const {
  NodeStopFacts facts;
  facts.node_instance_id = node;
  facts.request_phase = record.phase;
  if (record.request.has_value())
    facts.snapshot = OperationSnapshotFromFacts(record.request->request_id, FactsOfRecord(record));
  return facts;
}

void RunOwner::CountOperation(const NodeRecord &record) {
  // StatusObject's settlement sample of one leaf: a motion leaf whose
  // request's operation is active (its F4 or result state), or sent with no
  // operation state yet. Called after every write of the request, its phase,
  // its F4 fact or its result.
  bool active = false;
  if (record.request.has_value())
    if (const auto leaf = setup_.leaves.find(*ids_[record.slot]); leaf != setup_.leaves.end() && leaf->second.motion) {
      // The snapshot's state alone (OperationStateOf: no copy, C2).
      const auto state = OperationStateOf(FactsOfRecord(record));
      active = state.has_value() ? *state == OperationState::kActive : record.phase == RequestPhase::kSent;
    }
  std::uint8_t &counted = operation_active_[record.slot];
  if (active == (counted != 0U))
    return;
  counted = active ? 1U : 0U;
  active_operations_ = active ? active_operations_ + 1U : active_operations_ - 1U;
}

bool RunOwner::InterruptParticipantsStopping(const link::OperationState *operation) const {
  // B InterruptMotionTaskAdapter._take_stop_outcome: an interrupt motion
  // records only once its participants' stops ended (the operation's
  // `participants[].state` on the selected operation).
  if (operation == nullptr)
    return true;
  if (operation->participants() == nullptr)
    return false;
  for (const auto *participant : *operation->participants())
    switch (participant->state()) {
      case link::OperationStateName::queued:
      case link::OperationStateName::planning:
      case link::OperationStateName::dispatching:
      case link::OperationStateName::executing:
      case link::OperationStateName::stopping:
        return true;
      default:
        break;
    }
  return false;
}

bool RunOwner::EndsByItsResult(const NodeRecord &record) {
  // A Stop that is not the operator's also ends a motion by its own condition
  // or for another motion. Only the motion's result tells these from a failed
  // one: until it arrives the node is undecided, not failed.
  const link::SubmitResult *result = record.rows.submit_result.get();
  if (result == nullptr)
    return record.active;
  if (const auto ended = result->ended_by();
      ended.has_value() && (*ended == link::MotionEndedBy::condition || *ended == link::MotionEndedBy::end_reached))
    return true;
  return result->outcome() == link::MotionOutcome::preempted || result->outcome() == link::MotionOutcome::superseded;
}

bool RunOwner::StoppedForLateFailure(const NodeRecord &record) const {
  const link::SubmitResult *result = record.rows.submit_result.get();
  return (result != nullptr && result->outcome() == link::MotionOutcome::stopped_by_earlier_failure) ||
         std::any_of(late_failures_.begin(), late_failures_.end(), [&](const LateFailure &entry) {
           return entry.stopped_request_id == record.request->request_id;
         });
}

void RunOwner::RecordStops() {
  // M6: a node's outcome follows its record, the scope and RunEnding(): the
  // nodes marked since the last visit, and every Stop candidate when the
  // scope or the run's end moved; in id order, as a visit of every node.
  SyncMembers();
  const bool ending = RunEnding();
  const bool every_candidate = stops_dirty_ || ending != run_ending_seen_;
  stops_dirty_ = false;
  run_ending_seen_ = ending;
  stop_visit_.clear();
  for (const Slot slot : stop_marked_) {
    marks_[slot] = static_cast<std::uint8_t>(marks_[slot] & ~kMarkStop);
    stop_visit_.push_back(slot);
  }
  stop_marked_.clear();
  if (every_candidate)
    stop_visit_.insert(stop_visit_.end(), stop_candidates_.begin(), stop_candidates_.end());
  std::sort(stop_visit_.begin(), stop_visit_.end());
  stop_visit_.erase(std::unique(stop_visit_.begin(), stop_visit_.end()), stop_visit_.end());
  // Record() publishes (Changed) and marks again: the list is this visit's.
  for (std::size_t at = 0U; at < stop_visit_.size(); ++at) {
    const std::string &node = *ids_[stop_visit_[at]];
    NodeRecord &record = *records_[stop_visit_[at]];
    if (!record.request.has_value() || record.cancelled)
      continue;  // D4/E4: a node the tree ended shows only its result
    if (StoppedForLateFailure(record))
      continue;  // the causing node fails in its place: nothing to resume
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
                          facts.snapshot->pause_for_operator_stop);
    if (!held && !stopped)
      continue;  // Not held, and not ended by a Stop: the node's own path.
    // B `_settle` (test_motion_automatic_retry.py `a_failure_arriving_
    // before_its_assessment_settles_waits_read_only`): an interrupted
    // operation is judged once its recovery assessment (F4) is known; its
    // arrival runs this again.
    if (facts.snapshot.has_value() && facts.snapshot->state == OperationState::kInterrupted &&
        facts.snapshot->resident != std::optional<bool>(false) &&
        facts.snapshot->assessment == nullptr)
      continue;
    StopOutcome outcome = ClassifyStopOutcome(facts, scope_);
    if (outcome.kind == StopOutcomeKind::kNone)
      continue;
    if (outcome.kind == StopOutcomeKind::kHoldAdmission && RunEnding())
      continue;  // E4, OD-438: not started, as if it never ran
    if (setup_.leaves.at(node).interrupt_motion &&
        InterruptParticipantsStopping(facts.snapshot->operation))
      continue;  // undecided until its participants' stops ended
    if (outcome.kind == StopOutcomeKind::kFail && record.request_type == link::L1Request::target_submit &&
        EndsByItsResult(record))
      continue;
    // The Kernel classes the host's Stop for an earlier failure as an
    // operator's. Without a Stop holding the node, its result tells them
    // apart; its arrival runs this again.
    if (outcome.kind == StopOutcomeKind::kHoldIntervention && !held && record.active &&
        record.request_type == link::L1Request::target_submit && record.rows.submit_result.get() == nullptr)
      continue;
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
  Mark(record.slot);
  RecordedStop recorded;
  recorded.node_instance_id = node;
  recorded.node_attempt_id = record.attempt;
  recorded.stop_event_id = outcome.stop_event_id;
  // OD-491 option iii: the deciding row is the outcome's payload; the
  // recorder keeps its own copy (its buffer kept across holds).
  if (!outcome.has_assessment || record.rows.assessment.get() == nullptr ||
      !record.rows.hold_assessment.SetCopy(*record.rows.assessment.get()))
    record.rows.hold_assessment.Clear();
  recorded.outcome = std::move(outcome);
  const StopOutcomeKind kind = recorded.outcome.kind;
  if (kind == StopOutcomeKind::kFail) {
    record.fail_recorded = true;
    record.status = "failed";
  } else {
    record.hold = std::move(recorded);
    record.status = "held";
    if (kind == StopOutcomeKind::kHoldIntervention) {
      record.offer_id = next_offer_++;
      record.offer_revision = 1U;
    }
  }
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
      for (const auto &group : Selection(row.command).group_ids)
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

void RunOwner::OnLeafWaiting(const NodeAttempt &attempt) {
  // Bookkeeping only: the node's view does not change (no M1 mark).
  const Slot slot = attempt.node_index < slot_of_image_.size() ? slot_of_image_[attempt.node_index] : kNoSlot;
  if (slot != kNoSlot && records_[slot]->attempt == attempt.node_attempt_id)
    records_[slot]->waited = true;
}

void RunOwner::OnLeafHistoryFacts(const NodeAttempt &attempt, const LeafHistoryFacts &facts) {
  // Bookkeeping only, as OnLeafWaiting.
  const Slot slot = attempt.node_index < slot_of_image_.size() ? slot_of_image_[attempt.node_index] : kNoSlot;
  if (slot != kNoSlot && records_[slot]->attempt == attempt.node_attempt_id)
    records_[slot]->history_facts = facts;
}

void RunOwner::OnLeafEntered(const NodeAttempt &attempt) {
  NodeRecord *record = Node(attempt);
  if (record == nullptr)
    return;
  if (!preparations_.empty()) {
    const std::string branch = LookAheadBranch(*setup_.program, attempt.node_instance_id);
    for (auto &[robot, prep] : preparations_) {
      if (prep.entry == nullptr || prep.entry->branch != branch ||
          *prep.candidate == attempt.node_instance_id)
        continue;
      const auto &entries = LookAheadOf(record->slot);
      const auto next = std::find_if(entries.begin(), entries.end(), [&](const LookAheadEntry &entry) {
        return entry.component_id == robot;
      });
      if (next == entries.end() || next->Visible(active_writers_).window.empty() ||
          next->Visible(active_writers_).window.front() != *prep.candidate)
        DiscardMotionPreparation(prep);
    }
  }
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
  // A committed gap node is entered with its reserved attempt (run.cpp
  // EnterLeaf); its CommitPass is its leaf's from here.
  const bool gap_member = std::erase(committed_gap_, attempt) != 0U;
  const bool had_offer = record->offer_id != 0U;
  const Slot slot = record->slot;
  // A fresh record; its fact and failure buffers are kept (C2: reserved at
  // run open, refilled in place).
  NodeRecord fresh;
  fresh.slot = slot;
  fresh.admission = record->admission;  // the node's admission set, sized at run open
  fresh.rows = std::move(record->rows);
  fresh.owner_result = std::move(record->owner_result);
  fresh.rows.ClearRequest();
  fresh.rows.hold_assessment.Clear();
  fresh.owner_result.Clear();
  *record = std::move(fresh);
  CountOperation(*record);  // no request: none active
  record->attempt = attempt.node_attempt_id;
  record->active = true;
  // OD-673: a committed gap's node is decided at its motion's commit; it is
  // recorded as an attempt that took time.
  record->waited = gap_member;
  record->status = "running";
  if (had_offer)
    UpdateInterventionState();  // its recorded intervention ended with the hold
  if (const auto *committed = CommittedMotionFor(attempt.node_instance_id)) {
    link::SubmitMembersIn start;
    const bool blend_requested = committed->motion.blend_zone_m.value_or(0.0) > 0.0;
    if (blend_requested && AllowMotionBlend(attempt)) {
      start.blend_zone_m = committed->motion.blend_zone_m;
      if (committed->motion.blend_recheck_goal) start.blend_recheck_goal = true;  // OD-671
    }
    OutgoingRequest::L1 out;
    out.element.component_id = committed->motion.target.component_id;
    out.element.command_target_id = committed->motion.target.command_target_id;
    // From commit onward the arm is a robot motion for Stop, recovery and
    // look-ahead; its wire request id stays the original arm id.
    out.body = {link::L1Request::target_submit, &start};
    OnRequestSent(attempt, committed->request, OutgoingRequest{out, true, false, blend_requested});
  }
  if (setup_.history != nullptr) setup_.history->AttemptStarted(attempt);
  // Model §2.4: the walk starts at each branch's executing leaf, whatever
  // its kind (read when the status is built).
  executing_.push_back(slot);
  // D24: the node now entered reads its own value taken ahead (its leaf, at
  // Enter); the values this leaf's start reaches are taken now.
  const auto entered = [&](const NodeAttempt &taken) { return taken.node_instance_id == attempt.node_instance_id; };
  std::erase_if(ahead_taken_, entered);
  std::erase_if(ahead_reads_, [&](const AheadRead &read) { return entered(read.attempt); });
  // OD-626: the entered node decides for itself now; the route from this
  // leaf is selected by the answers known now (nothing walked or made), its
  // values taken ahead, and selected again with the values evaluated by
  // the next preparation pass. M1: what no route reaches any more goes.
  if (const CapturedNode *entered_node = setup_.program != nullptr ? setup_.program->Node(attempt.node_instance_id) : nullptr;
      entered_node != nullptr && entered_node->order < confirm_result_.size()) {
    confirm_result_[entered_node->order] = -1;
    walked_result_[entered_node->order] = -1;
  }
  if (slot < routed_.size()) {
    selected_[slot] = SelectRoute(slot, false);
    route_due_[slot] = 1U;
    routes_due_ = true;
    ReleaseUnreachedAhead();
    TakeAheadFrom(slot);
  }
  Changed();
}

void RunOwner::TakeAheadFrom(const Slot slot) {
  // D24 (model §2.4 "Decide ahead, exactly"): each decide_ahead leaf the
  // walk from the started leaf reaches is taken once, under an attempt
  // reserved for it now (the tree enters the node with it, AheadAttempt;
  // its read carries it, O4); a read's answer is taken by OnAheadAnswer.
  // Not while the run ends or the node is held: a Stop discards and Resume
  // takes again.
  if (preparation_factory_ == nullptr || slot >= routed_.size() || RunEnding())
    return;
  bool decided = false;
  for (const std::string &node : routed_[slot].variants[selected_[slot]].decide_ahead) {
    if (scope_.held_nodes.contains(node) || AheadAttempt(node) != nullptr)
      continue;  // held, or already taken (not read again)
    AheadContext context(*run_, run_->ReserveAttempt(node));
    auto taken = preparation_factory_->TakeAhead(context);
    if (std::holds_alternative<NodeFailure>(taken))
      continue;  // nothing held: evaluated at its entry, with a fresh attempt
    if (const auto *read = std::get_if<RequestRef>(&taken))
      ahead_reads_.push_back(AheadRead{*read, context.attempt()});
    else
      decided = true;  // decided at once, or a refused read held (OD-627)
    ahead_taken_.push_back(context.attempt());
  }
  // OD-626: a value known now can change the route.
  if (decided)
    MarkRoutesDue();
}

void RunOwner::ReleaseUnreachedAhead() {
  // M1 (D24): a value held or being read for a node no executing leaf's
  // selected route reaches (and no committed gap holds) is released: the
  // route left it; it is taken again if a route reaches it later.
  const auto reached = [&](const std::string_view node) {
    if (CommittedGapAttempt(node) != nullptr)
      return true;
    for (const Slot slot : executing_) {
      const auto &ahead = routed_[slot].variants[selected_[slot]].decide_ahead;
      if (std::find(ahead.begin(), ahead.end(), node) != ahead.end())
        return true;
    }
    return false;
  };
  for (std::size_t i = ahead_taken_.size(); i-- > 0U;) {
    const NodeAttempt &attempt = ahead_taken_[i];
    if (reached(attempt.node_instance_id))
      continue;
    if (NodeCarry *carry = preparation_factory_ != nullptr ? preparation_factory_->CarryOf(attempt.node_instance_id) : nullptr)
      carry->ahead.reset();
    std::erase_if(ahead_reads_, [&](const AheadRead &read) { return read.attempt == attempt; });
    ahead_taken_.erase(ahead_taken_.begin() + static_cast<std::ptrdiff_t>(i));
  }
}

void RunOwner::MarkRoutesDue() {
  if (routed_.empty())
    return;
  for (const Slot slot : executing_)
    route_due_[slot] = 1U;
  routes_due_ = routes_due_ || !executing_.empty();
}

std::uint32_t RunOwner::SelectRoute(const Slot slot, const bool evaluate) {
  // OD-626: down the slot's decision tree (RoutedLookAheadOfLeaf), one
  // answer per question met: bounded by the questions on one path.
  const RoutedLookAhead &routed = routed_[slot];
  std::int32_t at = routed.root;
  while (at >= 0) {
    const RoutedLookAhead::Question &question = routed.questions[static_cast<std::size_t>(at)];
    at = question.next[RouteAnswer(question, evaluate)];
  }
  return static_cast<std::uint32_t>(-(at + 1));
}

std::uint8_t RunOwner::RouteAnswer(const RoutedLookAhead::Question &question, const bool evaluate) {
  // 0 not known (the assumed route), 1 succeeds or enters again, 2 not.
  const auto answer = [](const std::optional<bool> known) -> std::uint8_t {
    return static_cast<std::uint8_t>(!known.has_value() ? 0U : *known ? 1U : 2U);
  };
  const CapturedNode &node = *question.node;
  if (run_ == nullptr || preparation_factory_ == nullptr)
    return 0U;
  if (question.retry)
    return answer(run_->FailureReenters(run_->image().Find(node.instance_id)));
  if (node.timing == "decide_ahead") {
    // A decision taken ahead gives its result; a read taken ahead succeeds
    // once answered (held as failed, OD-627: its step).
    if (AheadAttempt(node.instance_id) == nullptr)
      return 0U;
    const NodeCarry *carry = preparation_factory_->CarryOf(node.instance_id);
    if (carry == nullptr || !carry->ahead.has_value())
      return 0U;
    if (carry->ahead->step.has_value())
      return carry->ahead->step->succeeded() ? 1U : 2U;
    return carry->ahead->answer.empty() ? 0U : 1U;
  }
  // A confirm-at-blend check. L5: one fed by a writer whose value is not
  // fixed is not known. Fed by fixed writers: decided on their values (the
  // preparation pass). Else the result its read at B's preparation gave
  // (an I/O check, OD-651), else the one the values held now give (the
  // preparation pass). Between passes the
  // result last selected stands.
  const std::size_t order = node.order;
  std::optional<bool> result;
  if (question.fed) {
    if (question.fed_fixed && evaluate)
      result = DecideFed(question);
    else if (question.fed_fixed && walked_result_[order] >= 0)
      result = walked_result_[order] == 1;
  } else if (confirm_result_[order] >= 0) {
    result = confirm_result_[order] == 1;
  } else if (evaluate) {
    AheadContext probe(*run_, NodeAttempt{setup_.program_run_id, node.instance_id, 0U, run_->image().Find(node.instance_id)});
    result = preparation_factory_->DecideNow(probe);
  } else if (walked_result_[order] >= 0) {
    result = walked_result_[order] == 1;
  }
  if (evaluate || result.has_value())
    walked_result_[order] = result.has_value() ? static_cast<std::int8_t>(*result) : std::int8_t{-1};
  return answer(result);
}

std::optional<bool> RunOwner::DecideFed(const RoutedLookAhead::Question &question) {
  // OD-631 on the route: the fixed writers met before the check, in walk
  // order, give the values it reads (a value write computed from its
  // inputs, a read taken ahead its answer's values).
  route_overlay_.clear();
  for (const CapturedNode *writer : question.fed_by) {
    if (writer->timing == "decide_ahead") {
      const NodeCarry *carry = AheadAttempt(writer->instance_id) != nullptr ? preparation_factory_->CarryOf(writer->instance_id) : nullptr;
      if (carry == nullptr || !carry->ahead.has_value() || carry->ahead->answer.empty())
        continue;  // not answered: its keys keep their values
      for (const auto &[key, value] : carry->ahead->writes)
        route_overlay_.insert_or_assign(key, value);
      continue;
    }
    const NodeAttempt probe{setup_.program_run_id, writer->instance_id, 0U, run_->image().Find(writer->instance_id)};
    auto written = preparation_factory_->GapWriteOf(probe, route_overlay_.empty() ? nullptr : &route_overlay_);
    if (auto *values = std::get_if<ValueWrites>(&written))
      for (auto &[key, value] : *values)
        route_overlay_.insert_or_assign(std::move(key), std::move(value));
  }
  return preparation_factory_->DecideWith(question.node->instance_id, route_overlay_);
}

namespace {

/// M2: what B's preparation and arm rest on: B, whether it blends, its gap
/// and how the arm resolves it, and the confirmed reads feeding it.
[[nodiscard]] bool SameBlend(const LookAheadEntry &a, const LookAheadEntry &b) {
  const auto front = [](const LookAheadEntry &entry) {
    return entry.window.empty() ? std::string_view() : std::string_view(entry.window.front());
  };
  return front(a) == front(b) && a.immediate_blend_successor == b.immediate_blend_successor && a.gap == b.gap &&
         a.gap_not_there_yet == b.gap_not_there_yet && a.gap_computed == b.gap_computed &&
         a.gap_evaluated == b.gap_evaluated && a.gap_guards == b.gap_guards && a.follows == b.follows;
}

}  // namespace

void RunOwner::ChangeRoute(const Slot slot, const std::uint32_t variant) {
  // M2: a preparation made after this leaf is discarded (an arm disarmed
  // first) only when what it rests on differs on the new route; otherwise
  // it is kept, on the new route's entry (the status changes only).
  const auto &entries = routed_[slot].variants[variant].entries;
  for (auto &[robot, prep] : preparations_) {
    if (prep.predecessor == nullptr || *prep.predecessor != *ids_[slot] || prep.committed || prep.entry == nullptr)
      continue;
    const LookAheadEntry *next = nullptr;
    for (const LookAheadEntry &entry : entries)
      if (entry.component_id == prep.entry->component_id && entry.command_target_id == prep.entry->command_target_id)
        next = &entry;
    if (next != nullptr && SameBlend(prep.entry->Visible(active_writers_), next->Visible(active_writers_))) {
      prep.entry = next;
      continue;
    }
    DiscardMotionPreparation(prep);
    prep.attempted_after.reset();
  }
  selected_[slot] = variant;
  ReleaseUnreachedAhead();  // M1
  TakeAheadFrom(slot);      // the new route may reach other decide-ahead leaves
  Changed();
}

void RunOwner::RefreshRoutes() {
  // OD-626: the due slots selected again, with the values evaluated now.
  // A new route may take values ahead decided at once, which mark the
  // routes due again: each value is taken once (D24), so this ends.
  while (routes_due_ && !RunEnding()) {
    routes_due_ = false;
    for (std::size_t i = 0U; i < executing_.size(); ++i) {
      const Slot slot = executing_[i];
      if (route_due_[slot] == 0U)
        continue;
      route_due_[slot] = 0U;
      const std::uint32_t variant = SelectRoute(slot, true);
      if (variant != selected_[slot])
        ChangeRoute(slot, variant);
    }
  }
}

const NodeAttempt *RunOwner::AheadAttempt(const std::string_view node) const {
  for (const NodeAttempt &attempt : ahead_taken_)
    if (attempt.node_instance_id == node)
      return &attempt;
  // OD-651: an I/O confirm read still in flight is the node's own read (O4):
  // the tree enters with the attempt it was sent under and the leaf takes it
  // over (SendOrReplay), so its result, cancel and trace are that attempt's.
  // A read its preparation ended (EndConfirmReads) is no longer listed.
  if (preparation_factory_ == nullptr)
    return nullptr;
  for (const auto &[robot, prep] : preparations_)
    for (const ConfirmRead &read : prep.confirm_reads)
      if (read.attempt.node_instance_id == node && read.request.has_value()) {
        const NodeCarry *carry = preparation_factory_->CarryOf(node);
        if (carry != nullptr && carry->ahead.has_value() && carry->ahead->read == read.request)
          return &read.attempt;
      }
  return nullptr;
}

bool RunOwner::OnAheadAnswer(const RequestRef request, const LinkFrame *frame) {
  const auto read = std::find_if(ahead_reads_.begin(), ahead_reads_.end(),
                                 [&](const AheadRead &entry) { return entry.request == request; });
  if (read == ahead_reads_.end())
    return false;
  if (frame != nullptr && !frame->is_result() && frame->refusal() == nullptr)
    return true;  // accepted, or a fact before the result: the result follows (R1)
  const NodeAttempt attempt = std::move(read->attempt);
  ahead_reads_.erase(read);
  NodeCarry *carry = preparation_factory_->CarryOf(attempt.node_instance_id);
  if (frame != nullptr) {
    AheadContext context(*run_, attempt);
    preparation_factory_->AheadAnswerOf(context, request, *frame);
  } else if (carry != nullptr) {
    // The read's link was lost, which ends the run (link_lost_): nothing is
    // held and the node is not entered again.
    carry->ahead.reset();
  }
  if (carry == nullptr || !carry->ahead.has_value())
    std::erase(ahead_taken_, attempt);
  MarkRoutesDue();  // OD-626: a decision decided, or a read held as failed (OD-627)
  return true;
}

void RunOwner::DiscardAhead() {
  // D24: a Stop before the tree passes the node discards its value; it is
  // taken again when a leaf that reaches it starts (Resume).
  if (preparation_factory_ != nullptr)
    for (const NodeAttempt &attempt : ahead_taken_)
      if (NodeCarry *carry = preparation_factory_->CarryOf(attempt.node_instance_id))
        carry->ahead.reset();
  ahead_taken_.clear();
  ahead_reads_.clear();  // their answers are taken by nothing
  // OD-626: the routes those values gave go with them (a Stop discards the
  // preparations; Resume selects again), and the I/O confirm results read (M3).
  std::fill(confirm_result_.begin(), confirm_result_.end(), std::int8_t{-1});
  std::fill(walked_result_.begin(), walked_result_.end(), std::int8_t{-1});
  if (!routed_.empty())
    for (const Slot slot : executing_)
      selected_[slot] = SelectRoute(slot, false);
}

void RunOwner::OnRequestSent(const NodeAttempt &attempt, const RequestRef request, const OutgoingRequest &sent) {
  NodeRecord *record = Node(attempt);
  if (record == nullptr || record->attempt != attempt.node_attempt_id)
    return;
  // The request's row (its link and type) and its name.
  const auto [row, name] = std::visit(
      [](const auto &frame) {
        return std::pair{static_cast<std::uint16_t>(static_cast<unsigned>(frame.body.type) |
                                                    (static_cast<unsigned>(LinkIndex(frame)) << 8U)),
                         RowName(frame.body.type)};
      },
      sent.frame);
  if (name.ends_with("_cancel")) {
    record->cancelled = true;
    return;
  }
  // The node's own request (its first, or a fresh one of the same row: an
  // automatic retry, a watch registered again after a Halt); a cancel or a
  // release is not.
  if (record->phase != RequestPhase::kNone && row != record->request_row)
    return;
  if (record->request.has_value()) {
    request_nodes_.erase(*record->request);
    ReleaseRouteIfDone(attempt.node_instance_id, *record->request);
  }
  record->request = request;
  record->late_triggers = 0U;
  record->request_row = row;
  record->request_type = link::L1Request::NONE;
  record->has_element = false;
  record->blend_zone_m.reset();
  record->blend_recheck_goal = false;
  record->blend_blocked_by_publication = false;
  record->blend_look_ahead_stop.reset();
  record->blend_arm_sent = false;
  record->blend_stopped = false;
  record->blend_reported = false;
  record->blend_withdrawn.reset();
  record->blend_preparation_error = TypedError();
  record->blend_joined_into.reset();
  if (const auto *l1 = std::get_if<OutgoingRequest::L1>(&sent.frame)) {
    // The element the request went to (its robot): an owner recovery of its
    // operation is addressed there.
    record->request_type = l1->body.type;
    if (l1->body.type == link::L1Request::target_submit) {
      const auto *submit = static_cast<const link::SubmitMembersIn *>(l1->body.value);
      record->blend_zone_m = submit->blend_zone_m;
      record->blend_recheck_goal = submit->blend_recheck_goal.value_or(false);
      record->blend_blocked_by_publication = sent.motion_blend_requested && !record->blend_zone_m &&
          PublishesMotionOutcome(attempt.node_instance_id) && HasImmediateBlendSuccessor(*record);
      // A zone the look-ahead cannot use is no silent exact stop: where the
      // walk stopped is recorded as the miss at A's end (look_ahead_stopped).
      // Without a look-ahead (look_ahead_motions 0) it names no node.
      if (sent.motion_blend_requested && !record->blend_zone_m && !record->blend_blocked_by_publication &&
          preparation_factory_ != nullptr && !HasImmediateBlendSuccessor(*record))
        record->blend_look_ahead_stop =
            BlendLookAheadStop(*record, l1->element.component_id.value_or(std::string_view()),
                               l1->element.command_target_id.value_or(std::string_view()));
    }
    record->has_element = true;
    AssignOptional(record->component_id, l1->element.component_id);
    AssignOptional(record->command_target_id, l1->element.command_target_id);
  }
  if (const auto leaf = setup_.leaves.find(attempt.node_instance_id);
      leaf != setup_.leaves.end() && leaf->second.mock_script)
    mock_started_ = true;
  record->phase = RequestPhase::kSent;
  record->cancelled = false;
  record->rows.ClearRequest();
  record->owner_result.Clear();
  record->acknowledged_non_moving = false;
  record->retired = false;
  record->io_write_details = 0U;
  CountOperation(*record);
  request_nodes_[request] = attempt.node_instance_id;
}

void RunOwner::OnAutomaticRetry(const NodeAttempt &attempt, const NodeFailure &failure,
                                const std::uint64_t number, const std::uint64_t limit,
                                const link::RejectedPose *pose) {
  Audit(AuditEvent::MotionFailed{attempt.node_instance_id, attempt.node_attempt_id, std::nullopt,
                                 failure, number, limit, pose ? KeepRejectedPose(*pose) : nullptr});
}

void RunOwner::OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end,
                              const bool ended_by_parent, const NodeFailure *failure, AttemptInputs *inputs) {
  NodeRecord *record = Node(attempt);
  if (record == nullptr || record->attempt != attempt.node_attempt_id)
    return;
  const OwnedLeaf &leaf = setup_.leaves.at(attempt.node_instance_id);
  bool pause_for_failure = leaf.recovery_policy == RecoveryPolicy::kPauseForOperator;
  if (end == LeafEnd::kFailed && failure != nullptr && inputs != nullptr &&
      (failure->code() == codes::kSelectionCandidatesUnavailable ||
       failure->code() == codes::kSelectionObjectPoseUnavailable ||
       failure->code() == codes::kSelectionSceneUnavailable)) {
    if (const auto *selection =
            std::get_if<link::params::AssistantBuildSceneSelectionParameters>(&inputs->parameters)) {
      pause_for_failure = selection->unavailable_policy.value_or(
          link::ConditionFailurePolicy::pause_for_operator) ==
          link::ConditionFailurePolicy::pause_for_operator;
    }
  }
  // Capture the resolved selection before transferring the inputs to History.
  // A fallback may replace the selection in this same tree step.
  if (end == LeafEnd::kFailed && !ended_by_parent && !record->cancelled && state_ != RunState::kStopping &&
      failure != nullptr && !failure->empty() && failure->code() != codes::kMotionPreempted &&
      failure->code() != codes::kMotionSuperseded && failure->code() != codes::kRefusedByPriority &&
      (leaf.motion || leaf.node_id == "planning.plan_pick_sequence" ||
       leaf.node_id == "planning.plan_place_sequence" || leaf.node_id == "gripper.command_position")) {
    std::optional<std::string> object;
    if (inputs != nullptr) {
      if (const auto *pick = std::get_if<link::params::PlanningPlanPickSequenceParameters>(&inputs->parameters))
        object = pick->selected_object_id;
      else if (const auto *place = std::get_if<link::params::PlanningPlanPlaceSequenceParameters>(&inputs->parameters))
        object = place->selected_object_id;
    }
    Audit(AuditEvent::MotionFailed{attempt.node_instance_id, attempt.node_attempt_id, std::move(object),
                                   *failure, std::nullopt, std::nullopt, record->history_facts.rejected_pose});
  }
  // OD-673: an attempt that completed in the step it started (it never
  // waited and sent no request of its own; or its only wait was an I/O watch
  // the host found met when it armed it, or a Timer's whole duration), that
  // no Halt or Stop hold held (a paused attempt is never counted), changed no
  // stored value and succeeded or failed on its own: History records it only
  // when its outcome or inputs changed.
  const LeafHistoryFacts &own = record->history_facts;
  const bool own_step = (!record->waited && !record->request.has_value()) || own.matched_when_armed ||
                        own.timed_wait_completed;
  const bool instant = !ended_by_parent && !record->paused && own_step && !own.changed_values &&
                       !record->cancelled && (end == LeafEnd::kSucceeded || end == LeafEnd::kFailed);
  // A held attempt may outlive its action. Transfer the final successful
  // resolution now, without reading the store again or projecting JSON; an
  // instant attempt's inputs are handed over only when it is recorded.
  if (inputs != nullptr && setup_.history != nullptr && !instant)
    record->resolved_inputs = std::make_shared<AttemptInputs>(std::move(*inputs));
  // Contract §5.2 row 3: a pneumatic command (no Kernel operation, so no
  // recorded hold) that a hold of its node ended is held like a recorded
  // hold: `held`, its attempt `stopped` when it runs again (OD-448).
  const bool pneumatic_held = !ended_by_parent && end == LeafEnd::kInterrupted &&
                              PneumaticHeld(attempt.node_instance_id, *record);
  if (record->trigger_count != 0U) {
    // The tree verdict decides, not the submit outcome (preempted_result
    // can mean success). A stopped motion held for Resume hasn't failed
    // its parent. A failed trigger must supersede that Resume.
    NodeSpec spec;
    spec.node_instance_id = attempt.node_instance_id;
    const bool eligible = !ended_by_parent &&
        (end == LeafEnd::kSucceeded || (end == LeafEnd::kInterrupted && Held(spec)));
    if (!eligible) record->trigger_failure.reset();
    for (LateAnswer &late : late_answers_)
      if (!late.effect && late.attempt == attempt)
        late.passed = eligible && !record->trigger_failure.has_value();
  }
  record->active = false;
  if (end != LeafEnd::kSucceeded || ended_by_parent)
    for (auto &[robot, prep] : preparations_)
      if (prep.predecessor != nullptr && *prep.predecessor == attempt.node_instance_id)
        DiscardMotionPreparation(prep);
  // D33 (S5.1, run.cpp FinishLeaf): a motion a late failure stopped is
  // recorded `stopped_by_earlier_failure` with `caused_by`, at once and
  // whatever holds it; the causing node fails in its place (its failure the
  // late failure's error, F16), the tree taking that failure next.
  if (end == LeafEnd::kStoppedByEarlierFailure && !ended_by_parent && failure != nullptr)
    if (const auto cause = LateCauseOf(attempt, *failure); cause.has_value()) {
      std::erase(executing_, record->slot);
      RecordAttempt(attempt, end, failure, *record);
      record->status = "stopped";
      NodeFailure reason = *failure;
      if (record->request.has_value()) {
        const auto late = std::find_if(late_failures_.begin(), late_failures_.end(), [&](const LateFailure &entry) {
          return entry.stopped_request_id == record->request->request_id;
        });
        if (late != late_failures_.end()) {
          reason = std::move(late->failure);
          late_failures_.erase(late);
        }
      }
      FailInPlace(*cause, reason);
      if (record->request.has_value() && !record->hold.has_value())
        ReleaseRouteIfDone(attempt.node_instance_id, *record->request);
      WakeWaiting();
      Changed();
      return;
    }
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
      SetLastFailure(attempt.node_instance_id, *failure);
    // A held Stop does not fail the move. A late failure belongs solely
    // to its causing attempt, handled in FailInPlace above.
    if (unheld_interruption && end == LeafEnd::kInterrupted && !ended_by_parent &&
        !record->cancelled && state_ != RunState::kStopping && leaf.motion &&
        failure != nullptr && !failure->empty())
      Audit(AuditEvent::MotionFailed{attempt.node_instance_id, attempt.node_attempt_id, std::nullopt,
                                     *failure, std::nullopt, std::nullopt});
  }
  std::erase(executing_, record->slot);
  // S2.8 step 1: an attempt a Stop holds is recorded once its hold ends
  // (OnLeafEntered, OnTreeFinished), with the outcome and the time the hold
  // ends in, as the runner's attempt runs through its hold. A Start held
  // before admission likewise: `not_started` with its cause when the hold
  // ends (its next attempt, the run's end), at once when the tree ended it
  // (OD-440).
  if (end == LeafEnd::kNotStarted) {
    NodeFailure cause = failure != nullptr ? *failure : NodeStopFenceActive(ErrorReason::held_before_admission);
    // The Stop that held it: the hold revision its fence answered in.
    const std::optional<std::uint64_t> hold_revision =
        record->hold.has_value() && record->hold->outcome.kind == StopOutcomeKind::kHoldAdmission
            ? record->hold->outcome.hold_revision
            : scope_.hold_revision;
    if (hold_revision.has_value())
      cause = WithHoldRevision(cause, *hold_revision);
    if (ended_by_parent || RunEnding())
      RecordAttempt(attempt, end, &cause, *record);
    else
      record->held_attempt = NodeRecord::HeldAttempt{attempt, std::move(cause)};
  } else if (!ended_by_parent && (record->hold.has_value() || pneumatic_held) &&
             (end == LeafEnd::kInterrupted || end == LeafEnd::kStoppedByEarlierFailure)) {
    record->held_attempt = NodeRecord::HeldAttempt{attempt, std::nullopt};
  } else if (LateAnswer *late = GapEffectOf(attempt); late != nullptr && !ended_by_parent && end == LeafEnd::kSucceeded) {
    // D35: a gap effect passed as sent; recorded once its answer arrived.
    late->passed = true;
    late->inputs = std::move(record->resolved_inputs);
    if (late->answer.has_value())
      RecordGapEffect(*late);
  } else if (ended_by_parent && (end == LeafEnd::kInterrupted || end == LeafEnd::kEnded)) {
    // Ended by the tree (a Program Stop, a Reset, its parent): the runner's
    // `terminate` records the one reason for every such interruption
    // (nodes/interruption.py `_record_interruption`, NODE_INTERRUPTED_REASON),
    // for every node kind: one ended in place (a timer, a dwell, a value
    // wait, a question; nothing sent or nothing to cancel) too (OD-448).
    RecordAttempt(attempt, LeafEnd::kInterrupted, &ProgramNodeInterrupted(), *record);
  } else {
    RecordAttempt(attempt, end, failure, *record, instant, instant ? inputs : nullptr);
  }
  // An interruption that is no hold is the node's failure (S2.3, run.cpp
  // FinishLeaf): it takes the failure pause like any failure (R4).
  NodeSpec spec;
  spec.node_instance_id = attempt.node_instance_id;
  const bool interrupted = end == LeafEnd::kInterrupted || end == LeafEnd::kStoppedByEarlierFailure;
  if (interrupted && !ended_by_parent && !Held(spec) && failure != nullptr &&
      leaf.recovery_policy == RecoveryPolicy::kPauseForOperator && state_ != RunState::kStopping) {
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
          pause_for_failure &&
          failure->code() != codes::kMotionPreempted && failure->code() != codes::kMotionSuperseded &&
          failure->code() != codes::kRefusedByPriority && state_ != RunState::kStopping) {
        EnterFailurePause(attempt.node_instance_id, *failure);
      }
      break;
    case LeafEnd::kNotStarted:
      // E4, OD-438: an ending run shows it not started; otherwise it waits
      // for its groups' release (R21).
      record->status = RunEnding() ? "idle" : "waiting";
      if (failure != nullptr && failure->code() == codes::kSimulationNotPlaying) {
        // R21: an operator Stop of the node's groups, not a failure.
        StopGroups(leaf.groups, "simulation_not_playing", attempt.node_instance_id);
      } else if (failure != nullptr && failure->code() == codes::kPerceptionCameraUnavailable) {
        // An ungrouped Observe belongs to the all selection. Never retry
        // a refused observation just because the provider became ready.
        StopGroups(leaf.groups.empty() ? leaf.intervention_stop_scope : leaf.groups,
                   "perception_camera_unavailable", attempt.node_instance_id);
      }
      break;
    case LeafEnd::kInterrupted:
    case LeafEnd::kStoppedByEarlierFailure:
      record->status = record->hold.has_value() || pneumatic_held ? "held"
                       : record->fail_recorded                    ? "failed"
                                                                  : "stopped";
      // OD-622: an interruption no hold keeps is the node's failure, which
      // its parent receives: the execution ends (a held one resumes it).
      if (!ended_by_parent && !Held(spec) && preparation_factory_ != nullptr)
        if (NodeCarry *carry = preparation_factory_->CarryOf(attempt.node_instance_id))
          carry->triggers.Reset();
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
                          (facts.snapshot->assessment == nullptr || AssessmentPending(facts.snapshot->assessment));
  }
  if (record->request.has_value() && !record->hold.has_value() && !record->failure_hold.has_value() &&
      !awaiting_assessment)
    ReleaseRouteIfDone(attempt.node_instance_id, *record->request);
  WakeWaiting();  // OD-447: an ended node is no longer stopping
  Changed();
}

void RunOwner::RecordAttempt(const NodeAttempt &attempt, const LeafEnd end,
                             const NodeFailure *failure, NodeRecord &record, const bool instant,
                             AttemptInputs *instant_inputs) {
  // runtime.py `_attempt_result` and `_NodeAttemptHistory._close`, with v3's
  // members (contract §7): one entry per attempt, at its end.
  // Every submit of an automatic retry shares this record. Completed
  // answers are already merged; outstanding ones follow it as F15.
  if (record.trigger_count != 0U)
    for (LateAnswer &late : late_answers_)
      if (!late.effect && late.attempt == attempt)
        late.recorded = true;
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
  facts.resolved_inputs = std::move(record.resolved_inputs);
  facts.blend_joined_into = record.blend_joined_into;
  const auto error = [failure](const std::string_view fallback) {
    if (failure != nullptr)
      return *failure;
    return fallback == codes::kProgramNodeStopFenceActive ? NodeStopFenceActive(std::nullopt) : TypedError::Make(fallback);
  };
  const RequestFacts kept = FactsOfRecord(record);
  const link::SubmitResult *result = kept.result;
  // program_runtime.py `_attempt_result` (310-312): a preempted attempt
  // (preempted, superseded, refused by priority) is `preempted` whatever
  // literal result its `preempted_result` gave the tree; checked first.
  const auto preemption = [](const std::string_view what) {
    return what == "preempted" || what == "superseded" || what == "refused_by_priority" ||
           what == codes::kMotionPreempted || what == codes::kMotionSuperseded || what == codes::kRefusedByPriority;
  };
  const bool preempted =
      (end == LeafEnd::kSucceeded || end == LeafEnd::kFailed) &&
      ((result != nullptr && preemption(link::EnumNameMotionOutcome(result->outcome()))) ||
       (failure != nullptr && preemption(failure->code())));
  switch (preempted ? LeafEnd::kSucceeded : end) {
    case LeafEnd::kSucceeded:
      facts.outcome = preempted ? link::P4AttemptOutcome::preempted : link::P4AttemptOutcome::succeeded;
      if (!preempted && (record.io_write_details & kIoEffectNotObserved) != 0U)
        facts.detail = link::P4AttemptDetail::effect_not_observed;
      break;
    case LeafEnd::kFailed:
      facts.outcome = link::P4AttemptOutcome::failed;
      facts.error = error(codes::kProgramNodeFailed);
      facts.rejected_pose = record.history_facts.rejected_pose;
      if (facts.rejected_pose) facts.applied_model = applied_model_;
      facts.pick_evidence = record.history_facts.pick_evidence;
      break;
    case LeafEnd::kInterrupted:
      facts.outcome = link::P4AttemptOutcome::interrupted;
      facts.error = error(codes::kComponentActionInterruptedByStop);
      break;
    case LeafEnd::kStoppedByEarlierFailure: {
      facts.outcome = link::P4AttemptOutcome::stopped_by_earlier_failure;
      // The node's reason names the causing node (node_actions.cpp).
      const auto *details = failure != nullptr && !failure->empty()
                                ? failure->error().details_as_execution_abort()
                                : nullptr;
      const link::NodeAddress *caused = details != nullptr ? details->caused_by() : nullptr;
      NodeAttempt cause;
      cause.program_run_id = attempt.program_run_id;
      if (caused != nullptr) {
        cause.node_instance_id = std::string(caused->node_instance_id()->string_view());
        if (caused->node_attempt_id() >= 1U)
          cause.node_attempt_id = caused->node_attempt_id();
      }
      facts.caused_by = std::move(cause);
      break;
    }
    case LeafEnd::kNotStarted:
      // OD-440: held before admission, with its cause.
      facts.outcome = link::P4AttemptOutcome::not_started;
      facts.error = error(codes::kProgramNodeStopFenceActive);
      break;
    case LeafEnd::kEnded:
      facts.outcome = link::P4AttemptOutcome::stopped;
      break;
  }
  if (result != nullptr) {
    if (const auto ended_by = result->ended_by();
        ended_by.has_value() && *ended_by != link::MotionEndedBy::rule_failed)
      facts.ended_by = *ended_by == link::MotionEndedBy::target      ? link::P4AttemptEndedBy::target
                       : *ended_by == link::MotionEndedBy::commit    ? link::P4AttemptEndedBy::commit
                       : *ended_by == link::MotionEndedBy::condition ? link::P4AttemptEndedBy::condition
                                                                     : link::P4AttemptEndedBy::end_reached;
  }
  facts.trigger_count = record.trigger_count;
  for (std::size_t i = 0U; i < facts.trigger_count; ++i)
    facts.triggers[i] = std::move(record.triggers[i]);
  if (const auto operation = kSceneOperations.find(leaf.node_id); operation != kSceneOperations.end())
    facts.scene_operation = operation->second;
  // OD-505 (71): the deciding F4, typed: the row a recorded Stop's hold was
  // decided on (E12, OD-491 option iii), else the request's last row, the
  // one the attempt ended on (each request starts without one,
  // OnRequestSent). History keeps it whole; the node's own latch keeps only
  // what it decides on (OD-502 (b)).
  const TypedCopy<link::OperationAssessmentValue> &deciding =
      record.rows.hold_assessment.get() != nullptr ? record.rows.hold_assessment : record.rows.assessment;
  if (deciding.get() != nullptr)
    facts.assessment.Keep(std::string_view(reinterpret_cast<const char *>(deciding.bytes().data()), deciding.bytes().size()),
                          deciding.get());
  setup_.history->AttemptFinished(std::move(facts), instant, instant_inputs);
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
    setup_.history->SaveFlightRecorder(
        setup_.program_run_id,
        FlightRecorderTrigger{"failure_pause", node, record.attempt, std::nullopt,
                              failure.code().empty() ? std::nullopt : std::optional(std::string(failure.code()))});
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
  OperationFailureRow &row = operation_failures_[record.slot];
  FillOperationFailureRow(record, row);
  row.operator_facing_run_revision = revision_;
}

void RunOwner::FillOperationFailureRow(const NodeRecord &record, OperationFailureRow &row) const {
  // program_runtime.py `operation_failure` with v2_owner.py
  // `_note_operation_failure`: the node's operation's own failure facts and
  // the assessment's recovery class; none when the Kernel facts are
  // incomplete or no operation failed. Refilled in place (C2).
  row.present = false;
  if (!record.request.has_value())
    return;
  const auto snapshot = OperationSnapshotFromFacts(record.request->request_id, FactsOfRecord(record));
  if (!snapshot.has_value() || !OperationFailureComplete(*snapshot) || snapshot->assessment == nullptr)
    return;
  const link::OperationState &operation = *snapshot->operation;
  if (operation.operation_id() == 0U)
    return;
  row.node_attempt_id = record.attempt;
  row.operation_id = operation.operation_id();
  row.operation_revision = operation.operation_revision();
  // The failed operation's participants' resources, distinct and sorted.
  row.resource_ids.clear();
  for (const auto *participant : *operation.participants())
    if (participant->resources() != nullptr)
      for (const auto *resource : *participant->resources())
        if (resource->size() > 0U) {
          const std::string_view id = resource->string_view();
          const auto at = std::lower_bound(row.resource_ids.begin(), row.resource_ids.end(), id);
          if (at == row.resource_ids.end() || *at != id)
            row.resource_ids.emplace(at, id);
        }
  if (snapshot->cause != nullptr) {
    row.failure.SetCopy(*snapshot->cause);
  } else if (engine_link::ArmOf(snapshot->reason_code) == link::ErrorDetails::operation_stop) {
    link::ErrorDetailsOperationStopIn stop;
    stop.stop_event_id = snapshot->stop_event_id.has_value()
                             ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*snapshot->stop_event_id))
                             : std::nullopt;
    row.failure.SetEncoded(TypedError::In(snapshot->reason_code, std::nullopt, stop), {.producer = kEngineProducer});
  } else {
    // The operation's state alone, no error of its own: the engine names it
    // (OD-520, as ReplyRefusal).
    row.failure.SetMade(snapshot->reason_code, std::nullopt, {.producer = kEngineProducer});
  }
  row.terminal_facts.clear();
  ForEachTerminalFact(operation, [&row](const TerminalFact &fact) { row.terminal_facts.push_back(fact); });
  row.recovery_class = snapshot->assessment->recovery_class();
  row.present = true;
}

void RunOwner::StopGroups(const std::vector<std::string> &groups, const std::string_view reason,
                          const std::string &node) {
  if (groups.empty())
    return;
  Pending pending;
  pending.kind = Pending::For::kStopGroups;
  pending.node = node;
  // The reason stays local (the Kernel's record names the kind). A node's
  // own Stop of its groups names that node as `stopped_by`
  // (program_run_owner.py `stop_selection`); the failure pause's Stop names
  // none, as the runner's `stop_motion` over `_failure_pause_stop_groups`.
  const NodeRecord *record = Node(node);
  pending.request.kind = OwnerRequest::Kind::kStopSelection;
  pending.request.ids = groups;
  pending.request.request_key =
      OwnKey(setup_.program_run_id, record != nullptr ? record->attempt : 1U, KeyPhase::kProgramControl, 8U);
  if (reason != "failure_pause")
    pending.request.node = node;
  Send(std::move(pending));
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
  Send(std::move(close));
}

void RunOwner::OnTreeFinished(const TreeEnd end) {
  tree_end_ = end;
  // program_run_owner.py `reconcile_stop`: a Program Stop's run stays
  // `stopping` while F3 still shows a node stopping (a pushed fact, no read;
  // OnRunScope ends it).
  // OD-621 (3): the run ends once its own owed answers arrived (no timer:
  // each request gets its one result, R1; a lost peer ends it as a fault).
  if (EndWaitsForStop() || EndWaitsForAnswers()) {
    Changed();
    return;
  }
  FinishRun();
}

bool RunOwner::EndWaitsForAnswers() const {
  return !late_answers_.empty() && !link_lost_;
}

bool RunOwner::EndWaitsForStop() const {
  return state_ == RunState::kStopping && frozen_ == "program_end" && !scope_.stopping_nodes.empty() && !link_lost_;
}

void RunOwner::FinishRun() {
  for (auto &[robot, prep] : preparations_)
    DiscardMotionPreparation(prep, !link_lost_);
  // OD-470 (r), C-291: a run a lost link ended failed (a component fault,
  // OD-405), with the link's code as its reason (was: `stopped`, its run end
  // `stopped_by: operator`).
  if (link_lost_ || engine_fault_)  // OD-638, OD-650 (4a): the engine's own fault ends the run failed
    SetState(RunState::kFailed);
  else if (state_ == RunState::kStopping || stop_requested_)
    SetState(RunState::kStopped);
  else
    SetState(*tree_end_ == TreeEnd::kSucceeded && !late_failed_at_end_ ? RunState::kSucceeded
                                                                       : RunState::kFailed);
  MarkAllLeaves();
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
        trigger.code = std::string(reason_->code());
      } else if (last_failure_.has_value()) {
        trigger.node_instance_id = last_failure_->first;
        trigger.code = std::string(last_failure_->second.code());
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
    Refuse(row.command.row, TypedError::Make(codes::kProgramSelectionNotReleasable, ErrorReason::run_ended));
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
  bool began = false;
  for (const auto &held : held_scopes)
    began = held_since_.try_emplace(held, now).second || began;
  if (!began)
    return;
  // OD-673: a hold began: each active attempt of a scope held since now was
  // held (one pass over the records).
  for (auto &[node, record] : nodes_) {
    if (!record.active || record.paused)
      continue;
    const auto leaf = setup_.leaves.find(node);
    if (leaf == setup_.leaves.end() || leaf->second.hold_scope.empty())
      continue;
    if (const auto since = held_since_.find(leaf->second.hold_scope); since != held_since_.end() && since->second == now)
      record.paused = true;
  }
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
  static_cast<void>(link);  // the request's frame names its link
  // v2_owner.py `_fail_to_tree`: a node whose own recovery policy holds its
  // failure keeps its failed operation live for the operator: its close
  // waits for Continue.
  if (const auto *l1 = std::get_if<OutgoingRequest::L1>(&request.frame);
      l1 != nullptr && l1->body.type == link::L1Request::target_close_operation) {
    const auto leaf = setup_.leaves.find(attempt.node_instance_id);
    if (leaf != setup_.leaves.end() && leaf->second.recovery_policy == RecoveryPolicy::kPauseForOperator)
      return;
  }
  Pending pending;
  pending.kind = Pending::For::kAfterResult;
  pending.node = attempt.node_instance_id;
  pending.attempt = attempt.node_attempt_id;
  if (const NodeRecord *record = Node(attempt);
      record != nullptr && record->attempt == attempt.node_attempt_id && record->request.has_value())
    pending.keeps_route = record->request;
  // Sent at once: the request's views are the caller's, for this call; on
  // the run's own routes (OD-497 (29a)).
  request.run_work = true;
  auto sent = requests_.Send(setup_.program_run_id, request, *this);
  Track(std::move(pending), std::move(sent));
}

void RunOwner::SendFrame(const ValuePublisher &publisher, PublicationFrame frame) {
  static_cast<void>(publisher);  // one source per run: the store's publisher
  // The frame's `publish_program_bbkeys` request is built when it is sent
  // (Send: publication_request_).
  Pending pending;
  pending.kind = Pending::For::kFrame;
  pending.frame = std::move(frame);
  Send(std::move(pending));
}

void RunOwner::OnPublicationFault(const ValuePublisher &publisher, const TypedError &fault) {
  // Hand-over only (no call back into the store): the run's Forced Program
  // End, as the runner's publication fault latch (RP-17c); the host's
  // `program_end` then ends the tree. The fault fences every command until
  // the loss is confirmed (liveness.py `latch_runner_fault`). The engine
  // ends this run itself: it ends failed with the fault as its reason
  // (OD-650 (4a)), not `stopped` by an operator. The first cause wins: a run
  // a Stop already ends keeps that end; the fault is its History end's error
  // when that end is not written yet (RecordRunFinished), and is latched
  // either way.
  if (RunEnding()) {
    if (!fault_after_end_.has_value())
      fault_after_end_ = fault;
  } else {
    if (!reason_.has_value())
      SetReason(fault);
    engine_fault_ = true;
  }
  // The whole fault, its cause included: the P3 fault the Manager reads
  // keeps one level (OD-511 (d)), which drops the refusal or row behind it.
  if (setup_.log != nullptr)
    setup_.log->Line(core::LogSeverity::kError, std::string(fault.code()),
                     "Program value publication fault: " + ErrorJson(fault));
  if (setup_.fault_latch != nullptr && !latched_faults_.contains(&publisher))
    if (auto reference = setup_.fault_latch->LatchPublicationFault(fault))
      latched_faults_[&publisher] = std::move(*reference);
  Pending pending;
  pending.kind = Pending::For::kStopGroups;
  // Today's members (production_ports.py 3857-3865): {request_context,
  // program_run_id}; the reason stays local.
  pending.request.kind = OwnerRequest::Kind::kStopRun;
  pending.request.request_key = OwnKey(setup_.program_run_id, 1U, KeyPhase::kProgramClose, 8U);
  Send(std::move(pending));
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

void RunOwner::FrameAnswered(const PublicationFrame &frame) {
  const std::uint64_t sequence = frame.sequence;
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
  if (frame.level && setup_.store != nullptr)
    setup_.store->LevelAnswered();
}

bool RunOwner::BookkeepingPending(const RequestRef request) const {
  // D35: answers (F15) or a late failure (F16) still to come on it.
  for (const LateAnswer &late : late_answers_)
    if (late.request == request)
      return true;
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
  if (NodeRecord *record = Node(attempt);
      record != nullptr && record->attempt == attempt.node_attempt_id) {
    record->question = std::move(question);
    record->status = "waiting";
    Changed();
  }
}

void RunOwner::Close(const NodeAttempt &attempt) {
  if (NodeRecord *record = Node(attempt);
      record != nullptr && record->attempt == attempt.node_attempt_id) {
    record->question.reset();
    Changed();
  }
}

void RunOwner::Observed(const NodeAttempt &attempt, WaitObservation observation) {
  // v2_pure.py / v2_owner.py `_observe`: kept with the UTC time the read was
  // first seen; the same read again changes nothing.
  if (!setup_.utc)
    return;
  const NodeRecord *record = Node(attempt);
  if (record == nullptr || record->attempt != attempt.node_attempt_id)
    return;
  const auto seen = wait_seen_.find(attempt.node_instance_id);
  if (seen != wait_seen_.end() && seen->second.attempt == attempt.node_attempt_id &&
      seen->second.observation == observation)
    return;
  wait_seen_[attempt.node_instance_id] = {attempt.node_attempt_id, std::move(observation), setup_.utc()};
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

/// A recovery assessment as today's JSON with kernel_client.py's
/// projection: `operation_revision` and `participants` from its F4 row,
/// `acknowledged_non_moving` when the owner's recovery set it.
[[nodiscard]] Object AssessmentObject(const link::RecoveryAssessment &assessment,
                                      const link::OperationAssessmentValue *row,
                                      const std::optional<bool> acknowledged_non_moving) {
  static const int assessment_table = sj::TableIndex("RecoveryAssessment");
  static const int participant_table = sj::TableIndex("RecoveryParticipant");
  CanonicalValue json =
      sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&assessment), assessment_table);
  Object out = json.is_object() ? json.as_object() : Object{};
  std::erase_if(out, [](const auto &member) {
    return member.first == "operation_revision" || member.first == "participants" ||
           member.first == "acknowledged_non_moving";
  });
  const link::OperationState *operation = row != nullptr ? row->operation() : nullptr;
  out.emplace_back("operation_revision",
                   operation != nullptr ? IntegerValue(static_cast<std::int64_t>(operation->operation_revision()))
                                        : CanonicalValue());
  CanonicalValue::Array participants;
  if (row != nullptr && row->recovery_participants() != nullptr)
    for (const auto *participant : *row->recovery_participants())
      participants.push_back(
          sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(participant), participant_table));
  out.emplace_back("participants", CanonicalValue(std::move(participants)));
  if (acknowledged_non_moving.has_value())
    out.emplace_back("acknowledged_non_moving", CanonicalValue(*acknowledged_non_moving));
  return out;
}

[[nodiscard]] bool True(const Object *object, const std::string_view name) {
  const CanonicalValue *value = object != nullptr ? FindMember(*object, name) : nullptr;
  return value != nullptr && value->is_bool() && value->as_bool();
}

[[nodiscard]] CanonicalValue MemberOr(const Object *object, const std::string_view name, CanonicalValue fallback) {
  const CanonicalValue *value = object != nullptr ? FindMember(*object, name) : nullptr;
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
  const bool owner = !failure.producer().empty() && failure.producer() != "program_runner" &&
                     failure.producer() != "program_engine";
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
  if (const CanonicalValue *owners = FindMember(setup_.capture, "owner_identities");
      owners != nullptr && owners->is_array())
    for (const auto &owner : owners->as_array())
      if (owner.is_object() && TextMember(owner.as_object(), "role") == "program_runner")
        return TextMember(owner.as_object(), "application_start_id");
  return {};
}

Object RunOwner::Fences() const {
  const RunOwnerSetup::RecoveryFences &f = setup_.recovery_fences;
  return Object{{"program_generation", Count(f.program_generation)},
                {"deployment_generation", Count(f.deployment_generation)},
                {"scene_admission_epoch", Count(f.scene_admission_epoch)},
                {"pose_source_apply_generation", Count(f.pose_source_apply_generation)}};
}

Object RunOwner::RecoveryPolicyOf(const std::string &node) const {
  // The capture omits nodes whose policy is the canonical default
  // (runtime.py `_offer_for`); program.py CANONICAL_DEFAULT_RECOVERY_POLICY.
  if (const CanonicalValue *policies = FindMember(setup_.capture, "node_policies");
      policies != nullptr && policies->is_array()) {
    for (const auto &policy : policies->as_array())
      if (policy.is_object() && TextMember(policy.as_object(), "instance_id") == node)
        if (const CanonicalValue *recovery = FindMember(policy.as_object(), "recovery_policy");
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
  // The owner's assessment as today's JSON (kernel_client.py's recovery
  // projection: the row's operation revision and recovery participants, the
  // owner's `acknowledged_non_moving`): the offer's material and wire are
  // today's JSON (presentation).
  std::optional<Object> owner;
  const link::RecoveryAssessment *typed = OwnerAssessment(record);
  bool acknowledged = false;
  CanonicalValue operation_id;
  bool owner_task = false;
  if (const auto *row = record.rows.assessment.get()) {
    acknowledged = record.owner_result.present() && record.acknowledged_non_moving;
    if (typed != nullptr)
      owner = AssessmentObject(*typed, row, record.owner_result.present() ? std::optional<bool>(acknowledged)
                                                                          : std::nullopt);
    // production_ports.py `_close_task`: an operation the Kernel already
    // retired (its last F4, `resident: false`) leaves nothing to close.
    if (!record.retired && row->resident()) {
      owner_task = true;
      operation_id = Count(row->operation_id());
    }
  }
  if (!owner.has_value() && operator_stop) {
    typed = HeldAssessment(record);
    if (typed != nullptr)
      owner = AssessmentObject(*typed, record.rows.hold_assessment.get(), std::nullopt);
  }
  const Object *assessment = owner.has_value() ? &*owner : nullptr;
  const bool pending_assessment = AssessmentPending(typed);
  if (operator_stop && assessment != nullptr && TextMember(*assessment, "recovery_class") == "none" &&
      TextMember(*assessment, "status") == "unavailable")
    return std::nullopt;  // a released ordinary Stop's stale row
  if (operator_stop) {
    offer.reason_code = record.hold->outcome.reason_code.value_or("");
    offer.reason = record.hold->outcome.cause.reason();
  } else {
    offer.reason_code = record.failure_hold->code();
    offer.reason = record.failure_hold->reason();
  }
  const Object policy = RecoveryPolicyOf(node);
  const bool intervention_allowed = True(&policy, "allow_intervention");
  const auto used = retry_counts_.find(node);
  const std::uint64_t retries_used = used != retry_counts_.end() ? used->second : 0U;
  const bool retry_available = !pending_assessment && RetryPermitted(node);
  std::vector<Object> rows;
  if (const CanonicalValue *allowed = assessment != nullptr ? FindMember(*assessment, "allowed_actions") : nullptr;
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
    const bool enabled = intervention_allowed && !pending_assessment && closable;
    rows.push_back(Action("continue_with_failure", true, false, enabled,
                                !intervention_allowed ? "recovery_action_forbidden_by_captured_policy"
                                                      : "recovery_close_not_eligible"));
  }
  bool settled = false;
  if (assessment != nullptr) {
    const auto stop_event = CountMember(*assessment, "stop_event_id");
    const std::string status = TextMember(*assessment, "status");
    bool reset_offered = false;
    if (const CanonicalValue *allowed = FindMember(*assessment, "allowed_actions"); allowed != nullptr && allowed->is_array())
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
  // A frozen run (Halt, internal fault, planned stop; the run owner's `frozen_`
  // is not "none") refuses the selection release a held operator-Stop node's
  // `replan_from_stopped_state` / `retry_runtime_step` goes through (Kernel
  // `program_release_blocker_locked`: `program_halt_active`) until Execute.
  // A failure hold's Retry and Continue are accepted by the Kernel's owner
  // recovery, but the next motion is refused while frozen (L9): the same reason.
  const bool release_frozen =
      frozen_ != "none" && (!operator_stop || scope_.held_nodes.contains(node));
  CanonicalValue::Array actions;
  for (auto &row : rows) {
    const std::string action_id = TextMember(row, "action_id");
    const bool release_refused =
        release_frozen && (action_id == "replan_from_stopped_state" || action_id == "retry_runtime_step" ||
                           (!operator_stop && (action_id == "retry_motion_from_current_state" ||
                                               action_id == "retry_after_scene_repair" ||
                                               action_id == "continue_with_failure")));
    if ((containment_pending && !NonMovingRecovery(action_id)) || release_refused)
      for (auto &[name, value] : row) {
        if (name == "enabled")
          value = CanonicalValue(false);
        else if (name == "disabled_reason_code")
          value = Str(release_refused ? "program_halt_active" : "failure_pause_containment_unconfirmed");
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
      // The offer's wire is today's JSON (presentation): the failure's
      // details as History shows them.
      if (Object presented = PresentedDetails(*record.failure_hold); !presented.empty())
        details = CanonicalValue(std::move(presented));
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
    // The offer's typed reason: the held failure's, else the Stop's cause's.
    const CanonicalValue reason =
        offer.reason.has_value()
            ? CanonicalValue(std::string(link::EnumNameErrorReason(*offer.reason)))
            : CanonicalValue();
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
                    {"details", details},
                    {"origin", origin}};
    // `reason` is omittable (p2.fbs P2RecoveryOffer, C20): absent when none.
    if (!reason.is_null())
      material.emplace_back("reason", reason);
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
        if (!pending_assessment && True(assessment, "acknowledged_non_moving"))
          status = "retry_ready";
        else if (status.empty())
          status = "action_required";
        const std::string recovery_class =
            assessment != nullptr && !TextMember(*assessment, "recovery_class").empty()
                ? TextMember(*assessment, "recovery_class")
                : std::string("unknown_fault");
        Object wire{{"schema_version", Str("manyforge.cycle_recovery_offer.v7")},
                    {"offer_id", Str(DomainDigestOfBytes("manyforge.cycle_recovery_offer.v7", bytes))},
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
                     {"details", details},
                     {"origin", origin},
                     {"evidence_refs", MemberOr(assessment, "evidence_refs", CanonicalValue(CanonicalValue::Array{}))},
                     {"policy", CanonicalValue(policy)},
                     {"retries_used", Count(retries_used)}});
        if (!reason.is_null())
          wire.emplace_back("reason", reason);
        memo = {std::move(material), std::move(wire)};
      }
    }
    offer.wire = memo.second;
  }
  offer.offer_id = TextMember(offer.wire, "offer_id");
  offer.offer_revision = CountMember(offer.wire, "offer_revision").value_or(0U);
  offer.status = TextMember(offer.wire, "status");
  offer.assessment = typed;
  offer.acknowledged_non_moving = acknowledged;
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

bool RunOwner::StopGroupsPending() const {
  return std::any_of(pending_.begin(), pending_.end(),
                     [](const auto &entry) { return entry.second.kind == Pending::For::kStopGroups; });
}

void RunOwner::RefreshOffers() {
  // OD-467 (h): in the order the frame reads them (Offers(), then the
  // questions), so the revisions advance as a frame built now would show.
  // M3: only the nodes with an offer or a question; of those, the marked
  // ones, or every one when an input they all read moved (the scope, a
  // failure pause's Stop in flight). An offer whose inputs did not move has
  // the same material: refreshing it changes nothing.
  SyncMembers();
  const bool stop_pending = StopGroupsPending();
  const bool every = offers_dirty_ || stop_pending != stop_groups_pending_seen_;
  offers_dirty_ = false;
  stop_groups_pending_seen_ = stop_pending;
  bool asked = false;
  for (const Slot slot : offer_members_) {
    if (!every && (marks_[slot] & kMarkChanged) == 0U)
      continue;
    const NodeRecord &record = *records_[slot];
    if (record.offer_id != 0U)
      static_cast<void>(OfferOf(*ids_[slot], record, &offer_memo_[*ids_[slot]], &offer_revision_));
    asked = asked || record.question.has_value();
  }
  if (asked)  // no question: nothing to refresh (no fences, no second walk)
    RefreshQuestions();
}

void RunOwner::RefreshQuestions() {
  // runtime_controls.py `operator_question_offer`, one per asking node: a
  // question reads only its node's record (M3: the marked ones).
  const Object fences = Fences();
  for (const Slot slot : offer_members_) {
    const std::string &node = *ids_[slot];
    const NodeRecord &record = *records_[slot];
    if (!record.question.has_value() || (marks_[slot] & kMarkChanged) == 0U)
      continue;
    CanonicalValue::Array options;
    if (const CanonicalValue *given = FindMember(*record.question, "options"); given != nullptr && given->is_array())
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

void RunOwner::Audit(AuditEvent::Facts facts) {
  // runtime_controls.py `_event`: {event_revision, kind, ...facts}; the
  // revision moves; the newest up to the p2.fbs `audit` capacity are kept
  // (generated, C16). The failed operation or node attempt already carries
  // its error in History, including operations closed for automatic retry.
  AuditEvent event{control_revision_, std::move(facts)};
  if (setup_.history != nullptr && event.kind() != link::P2AuditFacts::program_motion_failed)
    setup_.history->Audit(setup_.program_run_id, event);
  audit_.push_back(std::move(event));
  while (audit_.size() > link::catalog::kCapacityP2RuntimeControlsAudit)
    audit_.pop_front();
  ++control_revision_;
  Changed();
}

void RunOwner::RecordMockStart(const std::string &node, const NodeRecord &record,
                               const link::StartMockIoNodeSimulationReply &start) {
  // v2_owner.py `_mock_simulation_start`: one record per acknowledged START
  // (the host sends it on the request's first answer only), its rows split
  // by the host's status.
  AuditEvent::MockSimulation facts{node, record.attempt, std::string(start.node_start_index()->string_view()),
                                   std::string(start.started_at_ns()->string_view()), {}, {}};
  for (const auto *row : *start.signals())
    (row->status() == link::MockSimulationSignalStatus::applied ? facts.applied : facts.inactive)
        .push_back(link::params::SignalReference{row->signal()->component_id()->str(),
                                                 row->signal()->signal_name()->str()});
  Audit(std::move(facts));
}

void RunOwner::MarkReset(const std::string &request_key, const CanonicalValue &source_label) {
  if (!audit_.empty() && audit_.back().kind() == link::P2AuditFacts::program_runtime_controls_reset)
    return;  // the same Reset continued (runtime_controls.py `mark_reset`)
  Audit(AuditEvent::RuntimeControlsReset{
      request_key, source_label.is_string() ? std::optional<std::string>(source_label.as_string()) : std::nullopt,
      link::P2RecoveryOfferAction::reset_cycle});
}

void RunOwner::NoteRetry(const std::uint64_t row, const std::string &node) {
  static_cast<void>(Node(node));  // M1: its offer reads the count
  const std::uint64_t count = ++retry_counts_[node];
  Audit(AuditEvent::NodeRetry{node, count});
  if (const auto stashed = retry_audits_.find(row); stashed != retry_audits_.end()) {
    Audit(std::move(stashed->second));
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
  const bool submit = record.request_type == link::L1Request::target_submit;
  const bool pneumatic = record.request_type == link::L1Request::target_gripper_command;
  if (!submit && (!pneumatic || record.rows.result_type != link::L1Result::NONE))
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

bool RunOwner::ShownHeld(const std::string &node) const {
  return scope_.held_nodes.contains(node) && !scope_.ending_nodes.contains(node);
}

bool RunOwner::ShownStopping(const std::string &node, const NodeRecord &record) const {
  return ShownHeld(node) && StopEnding(node, record);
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
  return record.active && record.status == "running" && record.request_type == link::L1Request::target_gripper_command && !record.cancelled &&
         ResultOutcome(record.rows.result_type, record.rows.submit_result.get(), record.rows.command_result.get()) == "interrupted" &&
         StopHeld(node);
}

bool RunOwner::SucceededWhileHalted(const NodeRecord &record) const {
  // OD-439: a Halt freezes what the Program does next, not its bookkeeping:
  // a node whose own request reported success while the tree is halted (an
  // operation that completed by itself, a pneumatic command whose valves
  // were written) shows its real result; the tree takes it at Execute.
  return run_ != nullptr && run_->halted() && record.active && record.status == "running" && !record.cancelled &&
         ResultOutcome(record.rows.result_type, record.rows.submit_result.get(), record.rows.command_result.get()) == "succeeded";
}

namespace {

/// A composite's status names (CompositeStatus order).
constexpr std::array<std::string_view, 4> kCompositeNames{"idle", "running", "succeeded", "failed"};

}  // namespace

const RecordedStop *RunOwner::HoldOf(const std::string_view node_instance_id) const {
  const auto found = nodes_.find(node_instance_id);
  return found != nodes_.end() && found->second.hold.has_value() ? &*found->second.hold : nullptr;
}

std::map<std::string, std::string, std::less<>> RunOwner::NodeStatuses() const {
  std::map<std::string, std::string, std::less<>> statuses;
  for (const auto &[node, record] : nodes_)
    statuses.emplace(node, ShownStopping(node, record)   ? std::string("stopping")
                           : PneumaticHeld(node, record) ? std::string("held")
                           : SucceededWhileHalted(record) ? std::string("succeeded")
                                                          : record.status);
  if (run_ != nullptr) {
    // OD-458: a node not reached yet in its enclosing composites' current
    // pass shows idle, as 0.3.1 (py_trees resets a re-entered composite's
    // children). Display only; a leaf that is running, waiting, held or
    // stopping keeps its status.
    const RunImage &image = run_->image();
    for (NodeIndex node = 0U; node < image.size(); ++node) {
      const NodeView view = run_->View(node);
      const std::string &id = image.spec(node).node_instance_id;
      if (image.kind(node) != NodeKind::kLeaf) {
        statuses.emplace(id, view.not_reached ? "idle" : kCompositeNames[static_cast<std::size_t>(view.status)]);
        continue;
      }
      const auto shown = statuses.find(id);
      if (view.not_reached && shown != statuses.end() &&
          (shown->second == "succeeded" || shown->second == "failed" || shown->second == "stopped"))
        shown->second = "idle";
    }
  }
  return statuses;
}

std::string_view RunOwner::SelectionStateName(const SelectionState state) noexcept {
  switch (state) {
    case SelectionState::kRunning:
      return "running";
    case SelectionState::kReady:
      return "ready";
    case SelectionState::kMixed:
      return "mixed";
    case SelectionState::kHeld:
      return "held";
    case SelectionState::kStopping:
      return "stopping";
    case SelectionState::kFaulted:
      return "faulted";
    case SelectionState::kUnavailable:
      break;
  }
  return "unavailable";
}

std::string_view RunOwner::SelectionReasonName(const SelectionReason reason) noexcept {
  switch (reason) {
    case SelectionReason::kSelectedStopFaultRequiresRecovery:
      return "selected_stop_fault_requires_recovery";
    case SelectionReason::kSelectedMotionIsStopping:
      return "selected_motion_is_stopping";
    case SelectionReason::kSelectionNotHeld:
      return "selection_not_held";
    case SelectionReason::kAssessmentPending:
      return "assessment_pending";
    case SelectionReason::kProgramRunNotRunning:
      break;
  }
  return "program_run_not_running";
}

RunOwner::SelectionRow RunOwner::GroupStateOf(const std::vector<std::string> &nodes) const {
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
    if (!ShownHeld(node))
      continue;
    ++held;
    ordinary += scope_.ready_nodes.contains(node) ? 0U : 1U;
    faulted = faulted || scope_.faulted_nodes.contains(node);
    const NodeRecord *record = Node(node);
    stopping = stopping || scope_.stopping_nodes.contains(node) || (record != nullptr && StopEnding(node, *record));
  }
  if (faulted)
    return {SelectionState::kFaulted, SelectionReason::kSelectedStopFaultRequiresRecovery};
  if (halted)
    return {state_ == RunState::kHalting ? SelectionState::kStopping : SelectionState::kHeld, std::nullopt};
  if (stopping)
    return {SelectionState::kStopping, SelectionReason::kSelectedMotionIsStopping};
  if (ready > 0U)
    // Every initially-Ready node held and ready and none held only because it
    // was stopped (program_run_owner.py:352, 365-371).
    return {ready == initial_ready && ordinary == 0U ? SelectionState::kReady : SelectionState::kMixed,
            NodesSettling(nodes)};
  if (held == 0U)
    return {SelectionState::kRunning, SelectionReason::kSelectionNotHeld};
  return {ordinary == nodes.size() ? SelectionState::kHeld : SelectionState::kMixed, NodesSettling(nodes)};
}

std::map<std::string, RunOwner::GroupState, std::less<>> RunOwner::Groups() const {
  std::map<std::string, GroupState, std::less<>> groups;
  for (const auto &[group, nodes] : setup_.groups)
    groups.emplace(group, Named(GroupStateOf(nodes)));
  return groups;
}

RunOwner::GroupState RunOwner::Named(const SelectionRow &row) {
  return {std::string(SelectionStateName(row.state)),
          row.reason.has_value() ? std::optional<std::string>(SelectionReasonName(*row.reason)) : std::nullopt};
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

}  // namespace

RunOwner::Shown RunOwner::ShownLeaf(const Slot slot) const {
  // As NodeStatuses() for one leaf, in run status v6's names.
  const std::string &node = *ids_[slot];
  const NodeRecord &record = *records_[slot];
  std::string_view status = ShownStopping(node, record)   ? std::string_view("stopping")
                            : PneumaticHeld(node, record) ? std::string_view("held")
                            : SucceededWhileHalted(record) ? std::string_view("succeeded")
                                                           : std::string_view(record.status);
  if (run_ != nullptr && image_of_slot_[slot] != kNoNode && run_->View(image_of_slot_[slot]).not_reached &&
      (status == "succeeded" || status == "failed" || status == "stopped"))
    status = "idle";
  const std::string_view shown = V6NodeStatus(status, scope_.held_nodes.contains(node));
  if (shown == "running")
    return Shown::kRunning;
  if (shown == "stopping")
    return Shown::kStopping;
  if (shown == "held")
    return Shown::kHeld;
  if (shown == "success")
    return Shown::kSuccess;
  if (shown == "failure")
    return Shown::kFailure;
  if (shown == "interrupted")
    return Shown::kInterrupted;
  return Shown::kIdle;
}

RunOwner::Shown RunOwner::ShownComposite(const NodeIndex node) const {
  const NodeView view = run_->View(node);
  if (view.not_reached)
    return Shown::kIdle;
  switch (view.status) {
    case CompositeStatus::kRunning:
      return Shown::kRunning;
    case CompositeStatus::kSucceeded:
      return Shown::kSuccess;
    case CompositeStatus::kFailed:
      return Shown::kFailure;
    case CompositeStatus::kIdle:
      break;
  }
  return Shown::kIdle;
}

namespace {

[[nodiscard]] std::string_view ShownName(const std::uint8_t shown) {
  // RunOwner::Shown's order, kUnseen first.
  static constexpr std::array<std::string_view, 8> kNames{"idle",    "idle",    "running",  "stopping",
                                                          "held",    "success", "failure",  "interrupted"};
  return kNames[shown];
}

}  // namespace

std::uint8_t RunOwner::IoWriteDetailBit(const link::IoOutputWriteDetail detail) noexcept {
  switch (detail) {
    case link::IoOutputWriteDetail::superseded: return kIoSuperseded;
    case link::IoOutputWriteDetail::effect_not_observed: return kIoEffectNotObserved;
  }
  return 0U;
}

std::span<const link::IoOutputWriteDetail> RunOwner::IoWriteDetails(const std::uint8_t bits) noexcept {
  using Detail = link::IoOutputWriteDetail;
  static constexpr std::array<Detail, 2> kDetails{Detail::superseded, Detail::effect_not_observed};
  if ((bits & kIoSuperseded) != 0U)
    return {kDetails.data(), (bits & kIoEffectNotObserved) != 0U ? 2U : 1U};
  if ((bits & kIoEffectNotObserved) != 0U)
    return {kDetails.data() + 1U, 1U};
  return {};
}

void RunOwner::UpdateShownStatuses() {
  bool moved = false;
  if (run_ != nullptr) {
    // A Halt's toggle moves SucceededWhileHalted: the executing leaves.
    if (run_->halted() != halted_seen_) {
      halted_seen_ = run_->halted();
      for (const Slot slot : executing_)
        Mark(slot);
    }
    const RunImage &image = run_->image();
    const auto composite = [&](const NodeIndex node) {
      const Shown shown = ShownComposite(node);
      if (composite_shown_[node] != shown) {
        composite_shown_[node] = shown;
        moved = true;
      }
    };
    if (composites_unseen_) {  // once, after Attach
      composites_unseen_ = false;
      for (NodeIndex node = 0U; node < image.size(); ++node)
        if (image.kind(node) != NodeKind::kLeaf)
          composite(node);
    }
    // M5: what the tree's steps changed.
    for (const NodeIndex node : run_->ChangedNodes()) {
      if (image.kind(node) != NodeKind::kLeaf)
        composite(node);
      else if (slot_of_image_[node] != kNoSlot)
        Mark(slot_of_image_[node]);
    }
    run_->ClearChangedNodes();
  }
  // In id order: the stamps are taken in the order a full walk takes them.
  std::sort(changed_.begin(), changed_.end());
  for (const Slot slot : changed_) {
    marks_[slot] = static_cast<std::uint8_t>(marks_[slot] & ~kMarkChanged);
    const Shown shown = ShownLeaf(slot);
    const std::uint8_t details = shown == Shown::kSuccess ? records_[slot]->io_write_details : 0U;
    if (shown_[slot] == shown && shown_io_write_details_[slot] == details)
      continue;
    running_shown_ -= shown_[slot] == Shown::kRunning ? 1U : 0U;
    running_shown_ += shown == Shown::kRunning ? 1U : 0U;
    shown_[slot] = shown;
    shown_io_write_details_[slot] = details;
    moved = true;
  }
  if (moved) {
    ++node_status_revision_;
    // runtime.py `_stamp_running_nodes`: the UTC time a leaf is first seen
    // running, kept while it runs; at most 64, the first by id.
    if (setup_.utc) {
      if (running_capped_ || running_shown_ > 64U) {
        RestampRunning();
      } else {
        for (const Slot slot : changed_) {
          if (shown_[slot] != Shown::kRunning)
            running_since_[slot] = kNotRunning;
          else if (running_since_[slot] == kNotRunning)
            running_since_[slot] = setup_.utc();
        }
      }
    }
  }
  changed_.clear();
}

void RunOwner::RestampRunning() {
  std::size_t kept = 0U;
  for (Slot slot = 0U; slot < shown_.size(); ++slot) {
    if (shown_[slot] != Shown::kRunning || kept == 64U) {
      running_since_[slot] = kNotRunning;
      continue;
    }
    if (running_since_[slot] == kNotRunning)
      running_since_[slot] = setup_.utc();
    ++kept;
  }
  running_capped_ = running_shown_ > 64U;
}

void RunOwner::ArmMotion(MotionPreparation &prep) {
  if (PreparationHeld(prep)) return;
  // P5 open (S5.0, not built): the timing gates that decide whether the arm
  // may go now go here, before the gap is resolved.
  const auto *source = Node(*prep.predecessor);
  const auto *assessment = source->rows.assessment.get();
  if (!source->active || source->request != prep.attempted_after ||
      source->rows.result_type != link::L1Result::NONE || assessment == nullptr ||
      !assessment->resident() || assessment->operation()->state() != link::OperationStateName::executing)
    return;
  // OD-651: the arm expects what B's I/O confirm reads gave; not before they
  // answered (the next tick arms).
  if (std::any_of(prep.confirm_reads.begin(), prep.confirm_reads.end(),
                  [](const ConfirmRead &read) { return read.request.has_value(); }))
    return;
  // S5.1 (D35): the gap's nodes, their attempts and effects' request ids
  // resolved now; a gap that cannot be armed arms nothing.
  ArmedGap gap;
  std::vector<NodeActionFactory::GapMemberRequest> gap_requests;
  if (!ArmGap(prep, gap, gap_requests))
    return;
  const auto attempt = run_->ReserveAttempt(*prep.candidate);
  const auto operation = preparation_factory_->MotionArmIntent(attempt, *prep.motion);
  link_input::Arena arena(link::Encoder::kColdInitialBytes);
  link::SubmitCommandIn submit;
  Attribute(submit, link::L1Request::target_arm);
  submit.operation = &OperationIntentInOf(arena, operation);
  link::ArmMembersIn members;
  members.submit = &submit;
  members.after_request_id = source->request->request_id;
  members.preparation_id = prep.prepare->request_id;
  // Contract §3.3, §3.4: B's triggers, fixed at its Start (the arm), and
  // the gap's `effects[]` and `confirm[]` in tree order.
  members.triggers = preparation_factory_->MotionTriggers(*prep.candidate, prep.motion->inputs, arena);
  members.mock_simulation = preparation_factory_->MotionMockScript(*prep.candidate, attempt, prep.motion->inputs, arena);
  std::size_t effect_count = 0U;
  std::size_t confirm_count = 0U;
  for (const GapMember &member : gap.members) {
    effect_count += member.kind == GapMemberKind::kEffect ? 1U : 0U;
    confirm_count += member.kind == GapMemberKind::kConfirmed ? 1U : 0U;
  }
  confirm_count += gap.guards.size();
  static const ConfirmExpectation kGuardHolds{true};  // the guard's `key == value` holds
  std::size_t guard_at = 0U;
  auto *effects = effect_count != 0U ? arena.Make<link::ArmEffectIn>(effect_count) : nullptr;
  auto *confirms = confirm_count != 0U ? arena.Make<link::ArmConfirmIn>(confirm_count) : nullptr;
  std::size_t effect_at = 0U;
  std::size_t confirm_at = 0U;
  for (std::size_t i = 0U; i < gap.members.size(); ++i) {
    const GapMember &member = gap.members[i];
    auto *node = arena.Make<link::NodeAddressIn>(1U);
    node->node_attempt_id = member.attempt.node_attempt_id;
    node->node_instance_id = member.attempt.node_instance_id;
    if (member.kind == GapMemberKind::kEffect) {
      const auto &l1 = std::get<OutgoingRequest::L1>(gap_requests[i].effect->frame);
      link::ArmEffectIn &effect = effects[effect_at++];
      effect.request_id = member.request->request_id;
      effect.node = node;
      effect.element = &l1.element;
      effect.body = {*ArmBodyOf(l1.body.type), l1.body.value};
    } else if (member.kind == GapMemberKind::kConfirmed) {
      // OD-651: the item carries its source; the element reads it at B's send.
      link::ArmConfirmIn &confirm = confirms[confirm_at++];
      confirm.node = node;
      confirm.source = gap_requests[i].source;
      confirm.expected = ExpectedIn(arena, *member.confirm);
    }
    // H2: the member's guards, after it (tree order).
    for (; guard_at < gap.guards.size() && gap.guards[guard_at].member == i; ++guard_at) {
      link::ArmConfirmIn &confirm = confirms[confirm_at++];
      confirm.node = node;
      confirm.source = NodeActionFactory::GuardSourceIn(gap.guards[guard_at], arena);
      confirm.expected = ExpectedIn(arena, kGuardHolds);
    }
  }
  if (effect_count != 0U)
    members.effects = link::Seq<link::ArmEffectIn>{effects, effect_count};
  if (confirm_count != 0U)
    members.confirm = link::Seq<link::ArmConfirmIn>{confirms, confirm_count};
  OutgoingRequest::L1 out;
  out.element.component_id = prep.motion->target.component_id;
  out.element.command_target_id = prep.motion->target.command_target_id;
  out.body = {link::L1Request::target_arm, &members};
  auto sent = run_->SendReserved(attempt, OutgoingRequest{out, true, false});
  if (const auto *request = std::get_if<RequestRef>(&sent)) {
    prep.arm.emplace();
    prep.arm->gap = std::move(gap);
    prep.arm->attempt = attempt;
    prep.arm->request = *request;
    prep.arm->predecessor_operation_id = assessment->operation_id();
    prep.arm->predecessor = NodeAttempt{setup_.program_run_id, *prep.predecessor, source->attempt,
                                        run_->image().Find(*prep.predecessor)};
    Node(*prep.predecessor)->blend_arm_sent = true;
  } else {
    ReleaseGap(gap);
    DiscardMotionPreparation(prep);
  }
}

bool RunOwner::ArmGap(MotionPreparation &prep, ArmedGap &gap,
                      std::vector<NodeActionFactory::GapMemberRequest> &requests) {
  const LookAheadEntry &visible = prep.entry->Visible(active_writers_);
  const std::vector<std::string> &nodes = visible.gap;
  // Model §2.5: a gap node whose input an earlier gap node writes is not
  // there before the commit: B's blend misses, naming it.
  if (visible.gap_not_there_yet.has_value()) {
    prep.joined_path_ready = false;
    prep.join_miss = link::P2BlendReasonCode::tree_not_there_yet;
    prep.join_miss_node = nodes.at(*visible.gap_not_there_yet);
    return false;
  }
  gap.members.reserve(nodes.size());
  gap.guards.reserve(visible.gap_guards.size());
  requests.reserve(nodes.size());
  // OD-631: the values of the gap's writes a later effect reads, computed
  // now (their inputs cannot change before the commit); read in their place.
  KeyValues overlay;
  std::size_t computed = 0U;
  for (std::size_t index = 0U; index < nodes.size(); ++index) {
    const std::string &node = nodes[index];
    // A value taken ahead keeps the attempt it was taken under (D24, O4),
    // as an I/O confirm read does (OD-651); it confirms the value B was
    // prepared with (D39).
    const NodeAttempt *ahead = AheadAttempt(node);
    const auto read = std::find_if(prep.confirm_reads.begin(), prep.confirm_reads.end(),
                                   [&](const ConfirmRead &entry) { return entry.attempt.node_instance_id == node; });
    const bool confirm_read = read != prep.confirm_reads.end();
    const NodeAttempt attempt = ahead != nullptr ? *ahead : confirm_read ? read->attempt : run_->ReserveAttempt(node);
    std::optional<std::variant<bool, CanonicalValue>> prepared;
    if (confirm_read)
      prepared = read->value;
    // OD-626: a confirm-at-blend check expects the result its route was
    // selected with. If the values held now give another, the route has
    // changed since: nothing is armed and the route is selected again.
    const CapturedNode *captured = setup_.program->Node(node);
    const bool confirm = captured != nullptr && captured->timing == "confirm_at_blend";
    const std::int8_t walked = confirm ? walked_result_[captured->order] : std::int8_t{-1};
    const bool evaluated =
        std::find(visible.gap_evaluated.begin(), visible.gap_evaluated.end(), index) != visible.gap_evaluated.end();
    bool rerouted = false;
    if (walked >= 0) {
      std::optional<bool> now;
      if (evaluated) {
        now = preparation_factory_->DecideWith(node, overlay);
      } else if (!prepared.has_value() && confirm_result_[captured->order] < 0) {
        AheadContext probe(*run_, attempt);
        now = preparation_factory_->DecideNow(probe);
      }
      rerouted = now.has_value() && *now != (walked == 1);
      if (!prepared.has_value())
        prepared = walked == 1;
    }
    std::variant<NodeActionFactory::GapMemberRequest, NodeFailure> answer;
    if (evaluated) {
      // OD-631: its inputs are fixed (the gap's computed values): it runs
      // engine-local at the commit and gives the result evaluated now.
      NodeActionFactory::GapMemberRequest local;
      local.member.attempt = attempt;
      local.member.kind = GapMemberKind::kEngineLocal;
      answer = std::move(local);
    } else {
      answer = preparation_factory_->GapMemberOf(attempt, prepared, overlay.empty() ? nullptr : &overlay);
    }
    if (computed < visible.gap_computed.size() && visible.gap_computed[computed] == index) {
      ++computed;
      auto written = preparation_factory_->GapWriteOf(attempt, overlay.empty() ? nullptr : &overlay);
      if (auto *values = std::get_if<ValueWrites>(&written))
        for (auto &[key, value] : *values)
          overlay.insert_or_assign(std::move(key), std::move(value));
      else
        answer = std::get<NodeFailure>(std::move(written));  // not armable: B's miss names it
    }
    if (rerouted) {
      const Slot slot = Node(*prep.predecessor)->slot;
      route_due_[slot] = 1U;
      routes_due_ = true;
    }
    auto *request = std::get_if<NodeActionFactory::GapMemberRequest>(&answer);
    bool armable = request != nullptr && !rerouted;
    // H2 (D32): each store key what is computed or evaluated here reads is
    // confirmed at B's send, expecting its value at B's preparation (the
    // same now: an edit prepares B again; OD-651: `key == value` read by the
    // element at the send); a key with no host comparison for its type
    // keeps the gap unarmable.
    const std::size_t guards_before = gap.guards.size();
    for (const LookAheadEntry::Guard &guard : visible.gap_guards) {
      if (!armable || guard.reader != index)
        continue;
      const auto held = std::find_if(prep.guards.begin(), prep.guards.end(), [&](const GuardValue &value) {
        return value.reader == node && value.key == guard.key;
      });
      if (held == prep.guards.end())
        armable = false;
      else
        gap.guards.push_back(ArmedGap::Guard{gap.members.size(), held->key, held->type, held->value});
    }
    if (!armable)
      gap.guards.erase(gap.guards.begin() + static_cast<std::ptrdiff_t>(guards_before), gap.guards.end());
    if (armable && request->member.kind == GapMemberKind::kEffect) {
      // Contract §3.4: an effect the arm carries is an L1 output, gripper
      // action or publication; its request id is the engine's, its answer
      // routed to this run (facts may follow it: F16, R5).
      const auto *l1 = request->effect.has_value() ? std::get_if<OutgoingRequest::L1>(&request->effect->frame) : nullptr;
      armable = l1 != nullptr && ArmBodyOf(l1->body.type).has_value();
      if (armable) {
        auto reserved = run_->ReserveRequest(true);
        if (auto *refused = std::get_if<NodeFailure>(&reserved)) {
          // Routes are sized from the captured Program: a failed reservation
          // is a defect, not a miss (model §2.5): the run ends with it.
          ReleaseGap(gap);
          EndRun(std::move(*refused));
          return false;
        }
        request->member.request = std::get<RequestRef>(reserved);
      }
    } else if (armable && request->member.kind == GapMemberKind::kConfirmed) {
      armable = request->source.value != nullptr && request->member.confirm.has_value();
    }
    if (!armable) {
      // Model §2.5: a node of the gap that cannot run at the commit instant
      // is B's blend miss `tree_not_there_yet`, naming that node; B starts
      // as usual.
      ReleaseGap(gap);
      gap.members.clear();
      gap.guards.clear();
      requests.clear();
      prep.joined_path_ready = false;
      prep.join_miss = link::P2BlendReasonCode::tree_not_there_yet;
      prep.join_miss_node = node;
      return false;
    }
    request->member.attempt = attempt;
    gap.members.push_back(request->member);
    requests.push_back(std::move(*request));
  }
  return true;
}

void RunOwner::ReleaseGap(const ArmedGap &gap) {
  if (run_ == nullptr)
    return;
  for (const GapMember &member : gap.members)
    if (member.request.has_value())
      run_->ReleaseRequest(*member.request);
}

void RunOwner::PassGap(const ArmedGap &gap, const link::SubmitResult &commit) {
  committed_gap_fails_.clear();  // the last gap's nodes have all been passed
  for (const GapMember &member : gap.members) {
    // D33: what the route B was committed on expects of the node: a decision
    // taken ahead its result, a confirmed check the result it was confirmed
    // with, an evaluated check the result selected; anything else succeeds.
    bool fails = false;
    const CapturedNode *captured = setup_.program->Node(member.attempt.node_instance_id);
    if (member.kind == GapMemberKind::kDecidedAhead) {
      const NodeCarry *carry = preparation_factory_->CarryOf(member.attempt.node_instance_id);
      fails = carry != nullptr && carry->ahead.has_value() && carry->ahead->step.has_value() &&
              !carry->ahead->step->succeeded();
    } else if (member.kind == GapMemberKind::kConfirmed) {
      const bool *expected = member.confirm.has_value() ? std::get_if<bool>(&member.confirm->expected) : nullptr;
      fails = expected != nullptr && !*expected;
    } else if (captured != nullptr && captured->timing == "confirm_at_blend") {
      fails = walked_result_[captured->order] == 0;
    }
    if (fails)
      committed_gap_fails_.push_back(member.attempt);
    CommitPass pass;
    pass.kind = member.kind;
    if (member.kind == GapMemberKind::kEffect) {
      // D35: passed as sent (Admit checked `sent`); its record completes on
      // the answer.
      pass.sent = member.request;
      late_answers_.push_back(LateAnswer{.request = *member.request, .attempt = member.attempt, .effect = true});
    } else if (member.kind == GapMemberKind::kConfirmed) {
      if (const auto *confirmed = commit.confirmed())
        for (const link::ConfirmationEvidence *evidence : *confirmed)
          if (SameAddress(evidence->node(), member.attempt))
            pass.confirmed = ConfirmedValue(*evidence);
    }
    if (NodeCarry *carry = preparation_factory_->CarryOf(member.attempt.node_instance_id))
      carry->commit_pass = std::move(pass);
    committed_gap_.push_back(member.attempt);
  }
}

void RunOwner::CommittedGapDisagrees(const NodeAttempt &attempt) {
  // OD-638: the node was taken ahead (or confirmed, or evaluated) as failing
  // and B committed on that route, but at the commit it succeeded: the host
  // and the engine disagree about the same value. A defect: the engine's
  // component fault (its internal error, latched once, never cleared; it
  // fences commands and the host stops the cell), its details naming the node
  // and both results; the run ends with it (History: the run's reason; the
  // node's attempt record keeps its real result). Never another branch.
  const std::string path = "node[" + attempt.node_instance_id + "].attempt[" +
                           std::to_string(attempt.node_attempt_id) + "].result";
  link::ExpectedTokenIn expected;
  expected.token = "failed";  // the route B was committed on
  link::ActualTextIn actual;
  actual.value = "succeeded";  // the node's result at the commit
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = link::ProblemKind::mismatch;
  finding.expected = {link::ProblemExpectedForm::token, &expected};
  finding.actual = {link::ProblemActualForm::text, &actual};
  // OD-661: the fault's own details name the node and both results (they
  // reach History); its cause stays lean (OD-547 (3)): code and reason.
  link::HistNullableStringIdentityIn node_instance_id;
  node_instance_id.value = attempt.node_instance_id;
  link::ErrorDetailsProgramNodeIn details;
  details.node_instance_id = &node_instance_id;
  details.problem = &finding;
  const TypedError disagreement = TypedError::Make(codes::kProgramNodeFailed, ErrorReason::value_mismatch);
  TypedError fault = TypedError::Encode(codes::kProgramEngineInternalError, details, {.cause = &disagreement.error()});
  if (setup_.fault_latch != nullptr)
    setup_.fault_latch->LatchInternalError(fault);
  // The run's reason, kept now. Precedence as the engine's fault latch
  // (EngineLiveness::LatchInternalError): the first internal fault stays;
  // an internal fault replaces any other reason (a lost link's fault, a
  // Stop's reason): the run fails with the defect.
  if (!reason_.has_value() || reason_->code() != codes::kProgramEngineInternalError)
    SetReason(std::move(fault));
  engine_fault_ = true;
}

void RunOwner::CommittedGapDisagreementPassed() {
  // OD-638: B's bookkeeping is done (Run::Arrive): the run ends now, through
  // the one ending path (EndRun: ends the tree, also while halted; a Stop
  // already ending the run keeps its end). FinishRun classifies it failed.
  if (!RunEnding()) {
    EndRun(std::nullopt);
    return;
  }
  // A Stop already ends the run (EndRun returns at once): its tree end is
  // made sure of here, also while halted (EndTree ends nothing twice).
  if (run_ != nullptr && !RunStateTerminal(state_)) {
    run_->SetHalted(false);
    run_->SetTreeScheduled(true);
    run_->EndTree();
  }
}

bool RunOwner::CommittedGapFails(const NodeAttempt &attempt) const {
  return std::find(committed_gap_fails_.begin(), committed_gap_fails_.end(), attempt) != committed_gap_fails_.end();
}

const NodeAttempt *RunOwner::CommittedGapAttempt(const std::string_view node) const {
  for (const NodeAttempt &attempt : committed_gap_)
    if (attempt.node_instance_id == node)
      return &attempt;
  return nullptr;
}

RunOwner::LateAnswer *RunOwner::GapEffectOf(const NodeAttempt &attempt) {
  for (LateAnswer &late : late_answers_)
    if (late.effect && late.attempt == attempt)
      return &late;
  return nullptr;
}

RunOwner::LateAnswer *RunOwner::LateAnswerOf(const RequestRef request) {
  for (LateAnswer &late : late_answers_)
    if (late.request == request)
      return &late;
  return nullptr;
}

bool RunOwner::OnLateAnswerFrame(const LinkFrame &frame) {
  if (const link::L1FactFrame *fact = frame.l1_fact()) {
    if (const auto *answer = fact->fact_as_trigger_result()) {
      OnTriggerResult(*answer);
      return true;
    }
    if (const auto *late = fact->fact_as_late_failure()) {
      OnLateFailure(*late);
      return true;
    }
    return false;
  }
  const auto id = frame.request_id();
  if (!id.has_value() || late_answers_.empty())
    return false;
  LateAnswer *late = LateAnswerOf(RequestRef{frame.link(), *id});
  if (late == nullptr || !late->effect)
    return false;
  if (frame.is_accepted())
    return true;
  if (!frame.is_result() && frame.refusal() == nullptr)
    return true;  // a fact on the effect's request: none is the run owner's
  // D35: the answer completes the node's record; E2 judges it as the
  // node's leaf judges its own request's answer.
  late->answer = preparation_factory_->GapAnswerOf(late->attempt, frame);
  late->failure_follows = late->answer->has_value();
  if (const link::L1ResultFrame *result = frame.l1_result()) {
    const link::IoOutputWriteResult *write = nullptr;
    if (const auto *single = result->value_as_io_set_io_output())
      write = single->result();
    else if (const auto *multiple = result->value_as_io_set_io_outputs())
      write = multiple->result();
    if (write != nullptr && write->outcome() == link::ActionOutcome::succeeded && write->details() != nullptr)
      for (const auto detail : *write->details())
        late->effect_not_observed = late->effect_not_observed ||
            static_cast<link::IoOutputWriteDetail>(detail) == link::IoOutputWriteDetail::effect_not_observed;
  }
  if (late->passed)
    RecordGapEffect(*late);
  return true;
}

void RunOwner::KeepTriggerAnswers(NodeRecord &record, const link::SubmitResult &result) {
  const auto *triggers = result.triggers();
  if (triggers == nullptr || !record.request.has_value())
    return;
  std::uint8_t pending = 0U;
  std::uint8_t failure_follows = 0U;
  for (const link::TriggerEntry *entry : *triggers) {
    const auto index = entry->index();
    if (index >= kMaxMotionTriggers) continue;
    // The list is indexed by the authored trigger. Re-submission can
    // extend it with newly fired rows, never erase a previous answer.
    const auto first = record.triggers.begin();
    const auto last = first + record.trigger_count;
    auto row = std::find_if(first, last, [&](const TriggerRecord &item) { return item.index == index; });
    if (row == last) {
      ++record.trigger_count;
      row->index = index;
    }
    if (!entry->fired() || row->fired) continue;
    row->fired = true;
    row->fired_at_ns = OptionalOf(entry->fired_at_ns());
    row->point_used = OptionalOf(entry->point_used());
    row->lag_s = OptionalOf(entry->lag_s());
    row->fired_at_start_by_lag = OptionalOf(entry->fired_at_start_by_lag());
    const auto bit = static_cast<std::uint8_t>(1U << index);
    if (const auto outcome = entry->outcome(); outcome.has_value()) {
      row->answer = TriggerAnswer{*outcome, std::nullopt};
      if (entry->error() != nullptr)
        row->answer->error = TypedError::CopyOf(*entry->error());
      if (*outcome != link::TriggerOutcome::succeeded && (record.late_triggers & bit) == 0U)
        failure_follows |= bit;
    } else {
      pending |= bit;
    }
  }
  if (pending == 0U && !failure_follows)
    return;
  // D35: the answers follow the result (F15); the route stays until they
  // and any late failure (F16, R5) arrived (BookkeepingPending).
  LateAnswer late;
  late.request = *record.request;
  late.attempt = NodeAttempt{setup_.program_run_id, *ids_[record.slot], record.attempt, image_of_slot_[record.slot]};
  late.pending = pending;
  late.failure_follows = failure_follows;
  late_answers_.push_back(std::move(late));
}

void RunOwner::OnTriggerResult(const link::TriggerResultFact &fact) {
  LateAnswer *late = LateAnswerOf(RequestRef{LinkId::kExecutionHost, fact.subject()->request_id()});
  const std::uint64_t index = fact.subject()->index();
  // Before the result, the result's own entry carries the answer.
  if (late == nullptr || late->effect || index >= kMaxMotionTriggers || (late->pending & (1U << index)) == 0U)
    return;
  late->pending = static_cast<std::uint8_t>(late->pending & ~(1U << index));
  TriggerAnswer answer{fact.value()->outcome(), std::nullopt};
  if (const link::LinkError *error = fact.value()->error())
    answer.error = TypedError::CopyOf(*error);
  // R5: a write that did not succeed is a late failure; F16 follows.
  if (answer.outcome != link::TriggerOutcome::succeeded)
    late->failure_follows |= static_cast<std::uint8_t>(1U << index);
  if (!late->recorded) {
    NodeRecord &record = *Node(late->attempt);
    for (std::size_t i = 0U; i < record.trigger_count; ++i)
      if (record.triggers[i].index == index) {
        record.triggers[i].answer = std::move(answer);
        break;
      }
  } else if (setup_.history != nullptr)
    setup_.history->TriggerAnswered(late->attempt, index, std::move(answer));
  SettleLateAnswer(*late);
}

void RunOwner::OnLateFailure(const link::LateFailureFact &fact) {
  NodeFailure failure = TypedError::CopyOf(*fact.value()->error());
  const RequestRef subject{LinkId::kExecutionHost, fact.subject()->request_id()};
  const RequestRef stopped{LinkId::kExecutionHost, fact.value()->stopped_request_id()};
  // Apply the failure once per attempt, even if several of its writes fail. Keep
  // every request routed for its remaining answers and failures.
  LateAnswer *source = LateAnswerOf(subject);
  const bool apply = source != nullptr && (source->effect || source->passed);
  if (source != nullptr && !source->effect) {
    const auto index = fact.subject()->index();
    if (!index.has_value() || *index >= kMaxMotionTriggers) return;
    source->failure_follows &= static_cast<std::uint8_t>(~(1U << *index));
    if (source->passed)
      for (LateAnswer &other : late_answers_)
        if (!other.effect && other.attempt == source->attempt)
          other.passed = false;
  }
  const auto running = request_nodes_.find(stopped);
  const NodeRecord *holder = running != request_nodes_.end() ? std::as_const(*this).Node(running->second) : nullptr;
  if (holder != nullptr && holder->active && holder->request == std::optional<RequestRef>(stopped)) {
    if (const auto index = fact.subject()->index(); subject == stopped && index.has_value() && *index < kMaxMotionTriggers) {
      auto &own = Node(running->second)->late_triggers;
      own = static_cast<std::uint8_t>(own | (1U << *index));
    }
    // D33: kept until the stopped motion's result, which names the cause:
    // the first one, when several failed.
    if (std::none_of(late_failures_.begin(), late_failures_.end(),
                     [&](const LateFailure &entry) { return entry.stopped_request_id == stopped.request_id; }))
      late_failures_.push_back(LateFailure{stopped.request_id, std::move(failure)});
    if (holder->hold.has_value()) {
      // An operator Stop landed on the motion the failure had stopped: it is
      // not resumed, the causing node fails in its place.
      NodeRecord &record = *Node(running->second);
      record.hold.reset();
      record.offer_id = 0U;
      record.status = "running";
      run_->HoldsChanged();
      UpdateInterventionState();
      Changed();
    }
  } else if (apply) {
    // OD-621 (1): no motion was stopped for it (its motion had stopped
    // exactly, or none runs). The cause fails in its place at once: the run
    // ends what its branch runs (Run::FailLate). After the tree's end (the
    // run waits for its owed answers, OD-621 (3)) it fails the run.
    const NodeAttempt cause = source->attempt;
    FailInPlace(cause, failure);
    if (tree_end_.has_value())
      late_failed_at_end_ = true;
    else
      run_->FailLate(cause.node_instance_id, cause.node_attempt_id);
  } else if (source != nullptr) {
    // The result may already be on the link while its leaf still has to
    // decide (including automatic retries). Keep the first cause until
    // then. A failure already taken by the parent only completes History.
    NodeRecord &record = *Node(source->attempt);
    if (record.active && record.attempt == source->attempt.node_attempt_id && !record.trigger_failure)
      record.trigger_failure = std::move(failure);
  }
  if (LateAnswer *late = LateAnswerOf(subject)) {
    if (late->effect) late->failure_follows = 0U;
    SettleLateAnswer(*late);
  }
}

bool RunOwner::TakeTriggerFailure(const NodeAttempt &attempt) {
  const NodeRecord *record = std::as_const(*this).Node(attempt);
  if (record == nullptr || !record->trigger_failure || record->attempt != attempt.node_attempt_id)
    return false;
  auto &pending = Node(attempt)->trigger_failure;
  NodeFailure failure = std::move(*pending);
  pending.reset();
  FailInPlace(attempt, failure);
  return true;
}

void RunOwner::RecordGapEffect(LateAnswer &late) {
  NodeRecord scratch;
  scratch.resolved_inputs = std::move(late.inputs);
  if (late.effect_not_observed)
    scratch.io_write_details = kIoEffectNotObserved;
  const NodeFailure *failure = late.answer->has_value() ? &**late.answer : nullptr;
  RecordAttempt(late.attempt, failure != nullptr ? LeafEnd::kFailed : LeafEnd::kSucceeded, failure, scratch);
  late.recorded = true;
  SettleLateAnswer(late);
}

void RunOwner::SettleLateAnswer(LateAnswer &late) {
  const bool done = late.effect ? late.recorded && late.answer.has_value() && !late.failure_follows
                                : late.pending == 0U && !late.failure_follows;
  if (!done)
    return;
  const RequestRef request = late.request;
  std::erase_if(late_answers_, [&](const LateAnswer &entry) { return entry.request == request; });
  // A motion's route may still be its node's (running, or kept by a hold
  // for its assessment): that node's own release ends it then.
  const auto node = request_nodes_.find(request);
  const NodeRecord *holder = node != request_nodes_.end() ? std::as_const(*this).Node(node->second) : nullptr;
  const bool held = holder != nullptr && holder->request == std::optional<RequestRef>(request) &&
                    (holder->active || holder->hold.has_value() || holder->failure_hold.has_value());
  if (run_ != nullptr && !held && !BookkeepingPending(request))
    run_->ReleaseRequest(request);
  // OD-621 (3): the last owed answer of an ended tree ends the run.
  if (late_answers_.empty() && tree_end_.has_value() && !RunStateTerminal(state_) && !EndWaitsForStop())
    FinishRun();
}

std::optional<NodeAttempt> RunOwner::LateCauseOf(const NodeAttempt &stopped, const NodeFailure &reason) const {
  const auto *details = reason.empty() ? nullptr : reason.error().details_as_execution_abort();
  const link::NodeAddress *by = details != nullptr ? details->caused_by() : nullptr;
  if (by == nullptr || by->node_instance_id() == nullptr)
    return std::nullopt;
  std::string cause = by->node_instance_id()->str();
  // run.cpp CauseInBranch: under the stopped motion's branch root (a
  // Parallel's child or the tree's root), also inside a Parallel that has
  // joined since (OD-621 (2)).
  const RunImage &image = run_->image();
  const NodeIndex found = image.Find(cause);
  NodeIndex root = image.Find(stopped.node_instance_id);
  if (found == kNoNode || root == kNoNode || !setup_.leaves.contains(cause))
    return std::nullopt;
  for (NodeIndex parent = image.parent(root); parent != kNoNode && image.kind(parent) != NodeKind::kParallel;
       parent = image.parent(root))
    root = parent;
  for (NodeIndex at = found; at != kNoNode; at = image.parent(at))
    if (at == root)
      return NodeAttempt{stopped.program_run_id, std::move(cause), by->node_attempt_id()};
  return std::nullopt;
}

void RunOwner::FailInPlace(const NodeAttempt &attempt, const NodeFailure &failure) {
  // D33: the causing node fails as if it had been blocking: its failure is
  // the run's latest, it shows failed, and its recovery policy applies.
  // Inside a Parallel that has joined since, that Parallel fails, not the
  // cause: its policy does not pause (OD-621 (2); run.cpp FailInPlace); nor
  // once the tree has ended (OD-621 (3)).
  const auto &cause = attempt.node_instance_id;
  NodeRecord *record = Node(cause);
  const bool held_cause = record->held_attempt && record->held_attempt->attempt == attempt;
  if (held_cause) {
    // The trigger failed while its motion was held. End the interrupted
    // attempt now, retaining the Stop assessment for RecoveryFor. Resume
    // must retire the stopped operation even though the tree moved on.
    RecordAttempt(attempt, LeafEnd::kInterrupted, &ProgramNodeInterrupted(), *record);
    record->held_attempt.reset();
  }
  if (setup_.leaves.at(cause).motion && state_ != RunState::kStopping)
    Audit(AuditEvent::MotionFailed{cause, attempt.node_attempt_id, std::nullopt, failure,
                                   std::nullopt, std::nullopt});
  SetLastFailure(cause, failure);
  record->status = "failed";
  if (setup_.leaves.at(cause).recovery_policy == RecoveryPolicy::kPauseForOperator &&
      state_ != RunState::kStopping && !tree_end_.has_value() && run_->CauseFailsItself(cause))
    EnterFailurePause(cause, failure);
  else if (held_cause && preparation_factory_ != nullptr) {
    // The parent takes the held motion's failure now. A Retry
    // decorator starts afresh. An operator Retry above keeps progress.
    if (NodeCarry *carry = preparation_factory_->CarryOf(cause))
      carry->triggers.Reset();
  }
  Changed();
}

CommittedMotion *RunOwner::CommittedMotionFor(const std::string_view node) {
  for (auto &[robot, prep] : preparations_)
    if (prep.committed && prep.committed->attempt.node_instance_id == node)
      return &*prep.committed;
  return nullptr;
}

std::optional<std::uint32_t> RunOwner::CommittedSuccessor(const NodeAttempt &attempt) const {
  const auto *source = Node(attempt);
  for (const auto &[robot, prep] : preparations_)
    if (prep.committed && source != nullptr && source->request == prep.attempted_after &&
        *prep.predecessor == attempt.node_instance_id)
      return prep.committed->attempt.node_index;
  return std::nullopt;
}

void RunOwner::CommittedMotionEntered(const NodeAttempt &attempt) {
  for (auto &[robot, prep] : preparations_) {
    if (!prep.committed || prep.committed->attempt != attempt) continue;
    // The ordinary node now owns the arm's request through terminal result.
    EndConfirmReads(prep);
    prep.committed.reset();
    prep.arm.reset();
    DiscardMotionPreparation(prep, false);
    return;
  }
}

bool RunOwner::OnBlendFrame(const LinkFrame &frame) {
  const auto id = frame.request_id();
  if (!id || frame.link() != LinkId::kExecutionHost) return false;
  const RequestRef ref{frame.link(), *id};
  const auto *result = frame.l1_result();
  const auto *prior = result != nullptr ? result->value_as_target_submit() : nullptr;
  if (prior == nullptr && result != nullptr) prior = result->value_as_target_arm();
  for (auto &[robot, prep] : preparations_) {
    if (!prep.arm || prep.committed) continue;
    BlendArm &arm = *prep.arm;
    if (prep.attempted_after == ref && prior != nullptr &&
        prior->outcome() == link::MotionOutcome::succeeded &&
        prior->ended_by() == link::MotionEndedBy::commit) {
      prep.motion->payload.move_id = ProgramKey(arm.attempt.program_run_id, arm.attempt.node_attempt_id,
          static_cast<std::uint16_t>(KeyPhase::kMove)).value_or(std::string());
      PassGap(arm.gap, *prior);
      RecordBlendJoin(arm.predecessor, arm.attempt);
      prep.committed = CommittedMotion{arm.attempt, arm.request, std::move(*prep.motion), arm.operation_id};
      return false;  // A's own ordinary result still has to reach A.
    }
    if (arm.request != ref) continue;
    if (const auto *accepted = frame.l1_accepted()) {
      if (const auto *value = accepted->value_as_target_arm(); value != nullptr && value->operation_id() != 0U)
        arm.operation_id = value->operation_id();
      return true;  // admission is never a commit
    }
    if (const auto *fact = frame.l1_fact()) {
      if (const auto *status = fact->fact_as_blend_status()) {
        arm.status = status->value()->status();
        const auto *reason = status->value()->reason();
        arm.reason = reason != nullptr ? std::optional(reason->code()) : std::nullopt;
        arm.reason_node = reason != nullptr && reason->node_instance_id() != nullptr
            ? std::optional(reason->node_instance_id()->str()) : std::nullopt;
        state_sink_.OnRunChanged(setup_.program_run_id);
      } else if (const auto *miss = fact->fact_as_blend_not_possible()) {
        const auto reason = miss->value()->reason();
        arm.controller_rejected = reason == link::P2BlendReasonCode::controller_rejected;
        const auto *source = std::as_const(*this).Node(arm.predecessor.node_instance_id);
        const bool same_attempt = source != nullptr && source->attempt == arm.predecessor.node_attempt_id;
        // One blend, one record: A's exact end may have recorded it first.
        if (same_attempt && source->blend_reported) return true;
        const auto *assessment = same_attempt ? source->rows.assessment.get() : nullptr;
        std::optional<std::uint64_t> stop_id;
        if (assessment != nullptr && assessment->operation()->stop_event_id().has_value())
          stop_id = *assessment->operation()->stop_event_id();
        // An admitted arm: B was prepared, whatever refused it at its send.
        // A stays the record's owner; the node the reason names (A, or the
        // confirm item that missed) and the original refusal travel with it.
        RecordBlendMiss(arm.predecessor, reason,
            assessment != nullptr ? std::optional(assessment->operation_id()) : arm.predecessor_operation_id,
            stop_id, true, std::nullopt, miss->value()->node_instance_id()->str(),
            miss->value()->error_reason().has_value()
                ? std::optional(*miss->value()->error_reason()) : std::nullopt);
      }
      return true;
    }
    if (frame.is_result()) {
      const auto *terminal = result != nullptr ? result->value_as_target_arm() : nullptr;
      if (terminal != nullptr && terminal->outcome() == link::MotionOutcome::not_started &&
          arm.controller_rejected && !arm.disarming && !PreparationHeld(prep)) {
        run_->ReleaseRequest(arm.request);
        ReleaseGap(arm.gap);
        prep.arm.reset();
        prep.joined_path_ready = false;
        state_sink_.OnRunChanged(setup_.program_run_id);
        return true;
      }
      if (const auto *refusal = frame.refusal(); refusal != nullptr && !arm.operation_id &&
          !arm.disarming && !PreparationHeld(prep)) {
        NodeRecord *source = Node(arm.predecessor);
        const auto code = refusal->code()->string_view();
        if (source != nullptr && source->active && source->request == prep.attempted_after &&
            source->rows.result_type == link::L1Result::NONE && !source->cancelled &&
            !source->blend_stopped && code != codes::kProgramNodeStopFenceActive &&
            code != codes::kProgramRunStopFenceActive) {
          // Let A's exact-end result classify the miss. A Stop can still win after the refusal.
          source->blend_arm_sent = false;
        }
      }
      // The arm's answer settles an exact end of A that came first: a
      // confirmed Disarm or a refusal before admission (no commit or miss came
      // first) is recorded now, before B's preparation is discarded. An
      // admitted arm's miss is the host's (F13).
      arm.answered = true;
      if (arm.disarming || !arm.operation_id)
        if (const auto *source = std::as_const(*this).Node(arm.predecessor);
            source != nullptr && source->attempt == arm.predecessor.node_attempt_id &&
            source->request == prep.attempted_after && source->rows.submit_result.get() != nullptr)
          RecordUnarmedBlendEnd(*source, *source->rows.submit_result.get());
      DiscardMotionPreparation(prep, false);
      return true;
    }
  }
  return false;
}

void RunOwner::RecordBlendMiss(const NodeAttempt &attempt, const link::P2BlendReasonCode reason,
                               const std::optional<std::uint64_t> operation_id,
                               const std::optional<std::uint64_t> stop_id,
                               const bool prepared,
                               const std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure,
                               const std::optional<std::string> &reason_node,
                               std::optional<link::ErrorReason> error_reason,
                               const TypedError &join_error) {
  // A joined path's refusal names the check that refused it: the specific
  // refusal behind it (its cause) is the miss's original refusal, and its
  // details the failing check's numbers.
  BlendCheckFacts check;
  if (!join_error.empty()) {
    const auto &error = join_error.error();
    if (!error_reason)
      error_reason = error.cause() != nullptr && error.cause()->reason().has_value()
          ? std::optional(*error.cause()->reason())
          : error.reason().has_value() ? std::optional(*error.reason()) : std::nullopt;
    if (const auto *details = error.details_as_planning_failure()) {
      check.part = details->join_part().has_value() ? std::optional(*details->join_part()) : std::nullopt;
      if (details->join_check().has_value()) {
        check.check = *details->join_check();
        check.measured = details->join_measured().has_value() ? std::optional(*details->join_measured())
                                                              : std::nullopt;
        check.allowed = details->join_allowed().has_value() ? std::optional(*details->join_allowed())
                                                            : std::nullopt;
      }
    }
  }
  if (auto *source = Node(attempt.node_instance_id);
      source != nullptr && source->attempt == attempt.node_attempt_id) {
    source->blend_reported = true;
    auto &result = blend_results_[attempt.node_instance_id];
    result.joined = false;
    result.code = reason;
    result.node = reason_node.value_or(attempt.node_instance_id);
    result.prepared = prepared;
    result.error_reason = error_reason;
    result.error = join_error;
    ++result.misses;
  }
  // OD-652: every miss is one History record (a join is none), with the node
  // its reason names, the original refusal and the failing check.
  if (setup_.history != nullptr)
    setup_.history->BlendNotPossible(attempt, reason, operation_id, stop_id, join_failure, reason_node,
                                     error_reason, check,
                                     join_error.empty() ? std::nullopt : std::optional(join_error));
  state_sink_.OnRunChanged(setup_.program_run_id);
}

void RunOwner::RecordBlendJoin(const NodeAttempt &attempt, const NodeAttempt &joined) {
  if (auto *source = Node(attempt); source != nullptr) {
    source->blend_reported = true;
    source->blend_joined_into = joined.node_instance_id;
  }
  auto &result = blend_results_[attempt.node_instance_id];
  result.joined = true;
  result.node.clear();
  result.prepared = true;
  result.error_reason.reset();
  result.error = TypedError();
  state_sink_.OnRunChanged(setup_.program_run_id);
}

void RunOwner::RecordUnarmedBlendEnd(const NodeRecord &record, const link::SubmitResult &result) {
  if ((record.blend_zone_m.value_or(0.0) <= 0.0 && !record.blend_blocked_by_publication &&
       !record.blend_look_ahead_stop) ||
      record.blend_reported || record.blend_stopped || record.cancelled || RunEnding() || run_ == nullptr ||
      run_->halted() || result.outcome() != link::MotionOutcome::succeeded ||
      (result.ended_by() != link::MotionEndedBy::target &&
       result.ended_by() != link::MotionEndedBy::end_reached) ||
      !record.component_id)
    return;
  const auto &node = *ids_[record.slot];
  if (scope_.held_nodes.contains(node) || scope_.stopping_nodes.contains(node) ||
      scope_.faulted_nodes.contains(node))
    return;
  const auto *assessment = record.rows.assessment.get();
  const auto *operation = result.operation() != nullptr ? result.operation()
      : assessment != nullptr ? assessment->operation() : nullptr;
  // A Stop of A is its own record; a blend it fenced is no miss.
  if (operation != nullptr && operation->stop_event_id().has_value()) return;
  const auto prep = preparations_.find(*record.component_id);
  const bool same_predecessor = prep != preparations_.end() && prep->second.attempted_after == record.request;
  // An unanswered arm's disposition is unknown: an admitted one is the
  // host's to answer (B's commit or a miss, F13), one not yet admitted may
  // still be, and a Disarm may not have beaten the host's miss. Its terminal
  // answer settles it (OnBlendFrame) and records locally only then.
  const BlendArm *arm = same_predecessor && prep->second.arm ? &*prep->second.arm : nullptr;
  if (arm != nullptr && !arm->answered) return;
  const NodeAttempt attempt{setup_.program_run_id, node, record.attempt, image_of_slot_[record.slot]};
  std::optional<std::uint64_t> operation_id;
  if (operation != nullptr && operation->operation_id() != 0U)
    operation_id = operation->operation_id();
  const auto look_ahead_miss = [&](const std::string &stop) {
    RecordBlendMiss(attempt, link::P2BlendReasonCode::look_ahead_stopped, operation_id, std::nullopt, false,
                    std::nullopt, stop.empty() ? std::nullopt : std::optional(stop));
  };
  if (record.blend_look_ahead_stop) {
    // The zone could not take effect: no motion of this robot to blend into.
    look_ahead_miss(*record.blend_look_ahead_stop);
    return;
  }
  const bool eligible = record.blend_blocked_by_publication ? HasImmediateBlendSuccessor(record)
                                                            : AllowMotionBlend(attempt);
  if (!eligible) {
    // OD-652, no silent exact end: the next motion was blendable at A's Start
    // but is not at its end (the walk now stops short of it). A next motion
    // still blendable but held, stopping or faulted is the Stop's record.
    if (const auto stop = BlendLookAheadStop(record, *record.component_id, record.command_target_id.value_or("")))
      look_ahead_miss(*stop);
    return;
  }
  auto reason = record.blend_blocked_by_publication ? link::P2BlendReasonCode::tree_not_there_yet
                                                    : link::P2BlendReasonCode::not_prepared_in_time;
  std::optional<link::ErrorDetailsPlanningFailureJoinFailure> join_failure;
  const TypedError *join_error = nullptr;
  std::optional<std::string> reason_node;
  if (record.blend_arm_sent && (arm == nullptr || (arm->disarming && record.blend_withdrawn))) {
    // The arm was answered without a commit or a miss: the run owner withdrew
    // it (Disarm: a scene or B's motion changed), so its reason is recorded here.
    if (record.blend_withdrawn) RecordBlendMiss(attempt, *record.blend_withdrawn, operation_id, std::nullopt, true);
    return;
  }
  // The arm answered now with neither a commit nor a miss, after A's exact
  // end: refused before admission, or disarmed by B's own Start.
  const bool arm_pending = arm != nullptr;
  const bool prepared = same_predecessor && prep->second.ready;
  // B's preparation never started after this request: its inputs did not
  // resolve, no scene revision was known, A was never seen executing, or the
  // robot's preparation slot was busy.
  const bool started = prep != preparations_.end() && prep->second.started_after == record.request;
  if (!record.blend_blocked_by_publication && !started && !record.blend_withdrawn)
    reason = link::P2BlendReasonCode::preparation_not_started;
  if (!record.blend_blocked_by_publication && arm_pending && prep->second.ready) {
    // OD-652: B was prepared and its arm sent; A ended exactly before the arm
    // was admitted, so B's send window passed. A pending admission is no
    // evidence of a preparation timeout.
    reason = link::P2BlendReasonCode::send_window_missed;
  } else if (!record.blend_blocked_by_publication && !prepared && record.blend_withdrawn) {
    // B's preparation was withdrawn (a scene or B's motion changed) or failed,
    // and none was ready again by A's end: that is the reason.
    reason = *record.blend_withdrawn;
    if (reason == link::P2BlendReasonCode::preparation_failed) join_error = &record.blend_preparation_error;
  }
  if (!record.blend_blocked_by_publication && !arm_pending && prepared) {
    // Keep the preparation for Start even when the element supplied a miss.
    if (prep->second.join_miss) {
      reason = *prep->second.join_miss;
      reason_node = prep->second.join_miss_node;
      join_error = &prep->second.join_error;
      if (reason == link::P2BlendReasonCode::joined_path_unavailable) join_failure = prep->second.join_failure;
    } else if (prep->second.joined_path_ready) {
      // OD-652, no silent exact end: B's joined path was ready but its arm
      // was not sent before A ended (an I/O confirm read or the gap still
      // pending): B's send window passed.
      reason = link::P2BlendReasonCode::send_window_missed;
    } else {
      // B is ready standalone; the element found no joined path and named
      // no check (OD-652: still a miss, never a silent exact end).
      reason = link::P2BlendReasonCode::joined_path_unavailable;
    }
  }
  RecordBlendMiss(attempt, reason, operation_id, std::nullopt, prepared, join_failure, reason_node, std::nullopt,
                  join_error != nullptr ? *join_error : TypedError());
}

std::optional<std::string> RunOwner::BlendLookAheadStop(const NodeRecord &record, const std::string_view component,
                                                        const std::string_view target) const {
  const auto &entries = LookAheadOf(record.slot);
  const auto own = std::find_if(entries.begin(), entries.end(), [&](const LookAheadEntry &entry) {
    return entry.component_id == component && entry.command_target_id == target;
  });
  if (own == entries.end()) return std::string();
  const auto &visible = own->Visible(active_writers_);
  if (visible.immediate_blend_successor) return std::nullopt;
  return visible.stops_at;
}

void RunOwner::NoteBlendWithdrawn(const MotionPreparation &prep, const link::P2BlendReasonCode reason) {
  if (prep.predecessor == nullptr) return;
  if (auto *source = Node(*prep.predecessor); source != nullptr && source->request == prep.attempted_after)
    source->blend_withdrawn = reason;
}

bool RunOwner::PreparationHeld(const MotionPreparation &prep) const {
  return RunEnding() || run_->halted() ||
         scope_.held_nodes.contains(*prep.predecessor) ||
         scope_.held_nodes.contains(*prep.candidate) ||
         scope_.stopping_nodes.contains(*prep.predecessor) ||
         scope_.stopping_nodes.contains(*prep.candidate);
}

void RunOwner::DiscardMotionPreparation(MotionPreparation &prep, const bool notify_host) {
  if (prep.candidate == nullptr || prep.committed) return;
  if (prep.arm && notify_host) {
    if (!prep.arm->disarming) {
      link::DisarmMembersIn members;
      members.request_id = prep.arm->request.request_id;
      OutgoingRequest::L1 out;
      out.element.component_id = prep.motion->target.component_id;
      out.element.command_target_id = prep.motion->target.command_target_id;
      out.body = {link::L1Request::target_disarm, &members};
      const auto sent = requests_.Send(setup_.program_run_id, OutgoingRequest{out, false, true}, *this);
      if (const auto *request = std::get_if<RequestRef>(&sent))
        prep.discard = *request;
      prep.arm->disarming = true;
    }
    return;  // A commit that beat Disarm still hands the same B into the tree.
  }
  if (notify_host) {
    link::DiscardPreparationMembersIn members;
    members.preparation_id = prep.prepare->request_id;
    OutgoingRequest::L1 out;
    out.element.component_id = prep.motion->target.component_id;
    out.element.command_target_id = prep.motion->target.command_target_id;
    out.body = {link::L1Request::target_discard_preparation, &members};
    auto sent = requests_.Send(setup_.program_run_id, OutgoingRequest{out, false, true}, *this);
    if (const auto *request = std::get_if<RequestRef>(&sent))
      prep.discard = *request;
  }
  if (run_ != nullptr) {
    run_->ReleaseRequest(*prep.prepare);
    if (prep.arm) {
      run_->ReleaseRequest(prep.arm->request);
      ReleaseGap(prep.arm->gap);
    }
  }
  prep.arm.reset();
  EndConfirmReads(prep);
  if (!prep.awaiting_result) prep.prepare.reset();
  const bool was_ready = prep.ready;
  prep.entry = nullptr;
  prep.candidate = nullptr;
  prep.predecessor = nullptr;
  prep.motion.reset();
  prep.ready = false;
  prep.joined_path_ready = false;
  prep.join_miss.reset();
  prep.join_miss_node.reset();
  prep.join_failure.reset();
  prep.join_error = TypedError();
  if (was_ready) state_sink_.OnRunChanged(setup_.program_run_id);
}

bool RunOwner::HandlePreparationAnswer(const RequestRef request, const LinkFrame *frame) {
  if (OnConfirmReadAnswer(request, frame) || OnAheadAnswer(request, frame))
    return true;
  for (auto &[robot, prep] : preparations_) {
    if (prep.discard == request) {
      if (frame == nullptr || frame->is_result()) {
        prep.discard.reset();
        if (frame != nullptr && run_ != nullptr) run_->RequestStep();
      }
      return true;
    }
    if (prep.prepare != request) continue;
    if (frame != nullptr && frame->l1_fact_type() == link::L1Fact::preparation_discarded) {
      const auto *discard = frame->l1_fact()->fact_as_preparation_discarded();
      if (discard->value()->reason() == link::PreparationDiscardReason::stopped && prep.predecessor != nullptr)
        if (auto *source = Node(*prep.predecessor); source != nullptr && source->request == prep.attempted_after)
          source->blend_stopped = true;
      DiscardMotionPreparation(prep, prep.arm.has_value());
      return true;
    }
    if (frame != nullptr && !frame->is_result()) return true;
    prep.awaiting_result = false;
    const auto *l1 = frame != nullptr ? frame->l1_result() : nullptr;
    const auto *result = l1 != nullptr ? l1->value_as_target_prepare() : nullptr;
    if (prep.candidate == nullptr) {
      prep.prepare.reset();
      if (frame != nullptr && run_ != nullptr) run_->RequestStep();
    } else if (result != nullptr && result->preparation_id() == request.request_id &&
               result->status() == link::PreparationStatus::ready && !PreparationHeld(prep)) {
      prep.ready = true;
      if (auto *source = Node(*prep.predecessor);
          source != nullptr && source->blend_withdrawn == link::P2BlendReasonCode::preparation_failed) {
        source->blend_withdrawn.reset();
        source->blend_preparation_error = TypedError();
      }
      prep.joined_path_ready = result->joined_path_ready();
      if (!prep.joined_path_ready) {
        if (const auto reason = result->join_miss(); reason.has_value()) {
          prep.join_miss = *reason;
          prep.join_miss_node.reset();
          if (const auto *refusal = result->error(); refusal != nullptr)
            prep.join_error = TypedError::CopyOf(*refusal);
          if (*reason == link::P2BlendReasonCode::joined_path_unavailable)
            if (const auto failure = result->join_failure(); failure.has_value())
              prep.join_failure = *failure;
        }
      }
      if (prep.joined_path_ready) run_->RequestStep();
      state_sink_.OnRunChanged(setup_.program_run_id);
    } else {
      // B could not be planned: its error says why A ends without a blend.
      const link::LinkError *failure = frame != nullptr ? frame->refusal() : nullptr;
      if (result != nullptr && result->status() == link::PreparationStatus::failed) failure = result->error();
      if (failure != nullptr && !PreparationHeld(prep))
        if (auto *source = Node(*prep.predecessor); source != nullptr && source->request == prep.attempted_after) {
          source->blend_withdrawn = link::P2BlendReasonCode::preparation_failed;
          source->blend_preparation_error = TypedError::CopyOf(*failure);
        }
      DiscardMotionPreparation(prep, result != nullptr && result->status() == link::PreparationStatus::ready);
    }
    return true;
  }
  return false;
}

bool RunOwner::AllowMotionBlend(const NodeAttempt &attempt) const {
  const auto *record = Node(attempt);
  // D23 keeps A's leaf active until the host acknowledges its published outcome.
  // B can report progress or finish during that wait, before B has a tree route.
  return record != nullptr && !PublishesMotionOutcome(attempt.node_instance_id) &&
      HasImmediateBlendSuccessor(*record);
}

bool RunOwner::PublishesMotionOutcome(const std::string_view node) const {
  return setup_.store != nullptr && setup_.store->PublishesResultOf(NodeOutcomeKey(node));
}

bool RunOwner::HasImmediateBlendSuccessor(const NodeRecord &record) const {
  if (preparation_factory_ == nullptr || preparations_.empty()) return false;
  const auto &entries = LookAheadOf(record.slot);
  return std::any_of(entries.begin(), entries.end(),
      [&](const LookAheadEntry &entry) {
        const auto &visible = entry.Visible(active_writers_);
        if (!visible.immediate_blend_successor) return false;
        const auto &next = visible.window.front();
        return !scope_.held_nodes.contains(next) && !scope_.stopping_nodes.contains(next) &&
               !scope_.faulted_nodes.contains(next);
      });
}

std::optional<std::uint64_t> RunOwner::ConsumeMotionPreparation(
    const NodeAttempt &attempt, const TargetBinding &target, const intent::MotionPayload &payload,
    const bool allow_consume) {
  const auto found = preparations_.find(target.component_id);
  if (found == preparations_.end() || found->second.candidate == nullptr)
    return std::nullopt;
  MotionPreparation &prep = found->second;
  // Another branch's motion competes by priority. Refused, it leaves the
  // running motion's blend untouched; accepted, it withdraws it
  // (WithdrawBlendFor).
  if (*prep.candidate != attempt.node_instance_id && *prep.predecessor != attempt.node_instance_id)
    return std::nullopt;
  bool compatible = allow_consume && prep.ready && !prep.arm && !PreparationHeld(prep) &&
                    *prep.candidate == attempt.node_instance_id &&
                    prep.motion->target.command_target_id == target.command_target_id;
  if (compatible) {
    // The speculative intent and the real Start carry different move ids.
    // The retained payload is consumed below regardless of this comparison.
    prep.motion->payload.move_id = payload.move_id;
    compatible = prep.motion->payload == payload;
  }
  const auto id = compatible ? std::optional(prep.prepare->request_id) : std::nullopt;
  // Discard before a fresh Start; consume the matching result once.
  DiscardMotionPreparation(prep, !compatible);
  return id;
}

void RunOwner::WithdrawBlendFor(const std::string &accepted, const NodeRecord &record) {
  const auto found = preparations_.find(record.component_id);
  if (found == preparations_.end() || found->second.candidate == nullptr) return;
  MotionPreparation &prep = found->second;
  if (*prep.candidate != accepted && *prep.predecessor != accepted)
    DiscardMotionPreparation(prep);
}

void RunOwner::PrepareImmediateMotions() {
  if (preparation_factory_ == nullptr) return;
  // OD-626: a value written since the last selection can change a
  // confirm-at-blend answer; values taken ahead stay as taken (D24).
  if (const std::uint64_t now = setup_.store != nullptr ? setup_.store->revision() : 0U;
      now != routed_inputs_revision_) {
    routed_inputs_revision_ = now;
    MarkRoutesDue();
  }
  RefreshRoutes();
  if (preparations_.empty()) return;
  const auto *fact = run_->LatestFact(SceneRevisionFactKey());
  const auto *revision = fact != nullptr ? fact->as<link::SceneRevisionValue>() : nullptr;
  const auto *projection = revision != nullptr ? revision->projection_revision() : nullptr;
  const auto *scene = projection != nullptr ? projection->scene_revision() : nullptr;
  const std::uint64_t inputs_revision = setup_.store != nullptr ? setup_.store->revision() : 0U;
  for (auto &[robot, prep] : preparations_) {
    if (prep.candidate == nullptr || prep.committed) continue;
    // OD-670: a Scene change withdraws no preparation; the runtime collision
    // check follows the latest Scene.
    if (PreparationHeld(prep)) {
      DiscardMotionPreparation(prep);
      continue;
    }
    if (prep.inputs_revision != inputs_revision) {
      auto current = preparation_factory_->ResolveMotionPreparation(*prep.candidate);
      // H2: a guarded key changed since B's preparation (an operator's or
      // the system's write): its guard expects the old value; prepared again.
      const bool guard_moved = std::any_of(prep.guards.begin(), prep.guards.end(), [&](const GuardValue &guard) {
        if (setup_.store == nullptr)
          return false;
        const auto now = setup_.store->Read(guard.key);
        const auto *value = std::get_if<CanonicalValue>(&now);
        return value == nullptr || *value != guard.value;
      });
      if (!current || current->target.component_id != prep.motion->target.component_id ||
          current->target.command_target_id != prep.motion->target.command_target_id ||
          current->payload != prep.motion->payload || guard_moved) {
        NoteBlendWithdrawn(prep, link::P2BlendReasonCode::motion_changed_before_send);
        DiscardMotionPreparation(prep);
      }
      else {
        prep.inputs_revision = inputs_revision;
        prep.attempted_inputs_revision = inputs_revision;
      }
    }
  }
  if (RunEnding() || run_->halted() || scene == nullptr) return;

  for (const Slot slot : executing_) {
    const auto &source = *records_[slot];
    if (source.request_type != link::L1Request::target_submit || !source.request ||
        source.phase != RequestPhase::kAnswered || source.rows.result_type != link::L1Result::NONE)
      continue;
    // Acceptance reserves A's operation; it does not prove that the Kernel
    // has dispatched A. The preparation binds to its executing trajectory.
    const auto *assessment = source.rows.assessment.get();
    if (assessment == nullptr || !assessment->resident() ||
        assessment->operation()->state() != link::OperationStateName::executing)
      continue;
    for (const auto &entry : LookAheadOf(slot)) {
      if (entry.component_id != source.component_id || scope_.held_nodes.contains(*ids_[slot]))
        continue;
      const auto &visible = entry.Visible(active_writers_);
      MotionPreparation &prep = preparations_.at(entry.component_id);
      if (prep.candidate != nullptr && prep.predecessor == ids_[slot] &&
          (visible.window.empty() || visible.window.front() != *prep.candidate))
        DiscardMotionPreparation(prep);
      const bool already_attempted = prep.attempted_after == source.request &&
          prep.attempted_scene && SameSceneRevision(scene, *prep.attempted_scene) &&
          prep.attempted_inputs_revision == inputs_revision;
      if (visible.window.empty() || prep.prepare || prep.discard || already_attempted ||
          scope_.held_nodes.contains(visible.window.front()))
        continue;
      // An interrupt move starts from a preparation only when it is blended
      // into (OD-659): its exact Start plans afresh (ConsumeMotionPreparation).
      const bool blending = visible.immediate_blend_successor && source.blend_zone_m.has_value();
      if (!blending && setup_.program->Node(visible.window.front())->interrupt_motion)
        continue;
      prep.attempted_after = source.request;
      prep.attempted_scene = ReadSceneRevision(*scene);
      prep.attempted_inputs_revision = inputs_revision;
      auto resolved = preparation_factory_->ResolveMotionPreparation(visible.window.front());
      if (!resolved || resolved->target.component_id != source.component_id ||
          resolved->target.command_target_id != source.command_target_id)
        continue;
      auto operation = preparation_factory_->MotionPreparationIntent(setup_.program_run_id, *resolved, keys_.Next());
      operation.expected_scene_revision = prep.attempted_scene;
      link_input::Arena arena(link::Encoder::kColdInitialBytes);
      link::SceneRevisionIn scene_in;
      scene_in.content_hash = scene->content_hash()->string_view();
      scene_in.revision_id = scene->revision_id();
      scene_in.scene_id = scene->scene_id()->string_view();
      link::PreparationBlendIn blend;
      link::PrepareMembersIn members;
      if (blending) {
        blend.blend_zone_m = *source.blend_zone_m;
        blend.blend_recheck_goal = source.blend_recheck_goal;  // OD-671
        members.blend = &blend;
      }
      Attribute(members, link::L1Request::target_prepare);
      members.motion = &OperationIntentInOf(arena, operation);
      members.after = source.request->request_id;
      members.scene_revision = &scene_in;
      members.node_instance_id = visible.window.front();
      OutgoingRequest::L1 out;
      out.element.component_id = resolved->target.component_id;
      out.element.command_target_id = resolved->target.command_target_id;
      out.body = {link::L1Request::target_prepare, &members};
      auto sent = requests_.Send(setup_.program_run_id, OutgoingRequest{out, true, true}, *this);
      if (const auto *request = std::get_if<RequestRef>(&sent)) {
        prep.started_after = source.request;
        prep.prepare = *request;
        prep.awaiting_result = true;
        prep.candidate = &visible.window.front();
        prep.predecessor = ids_[slot];
        prep.entry = &entry;
        prep.motion = std::move(resolved);
        prep.inputs_revision = inputs_revision;
        ReadConfirmValues(prep, visible);
      }
    }
  }
}

void RunOwner::ReadConfirmValues(MotionPreparation &prep, const LookAheadEntry &visible) {
  // OD-651 (model §2.4): each `confirm_at_blend` I/O check or read feeding
  // the prepared motion is read once now, with the node's own read under an
  // attempt reserved for it (its Mock input script with it, O4); its value
  // selects B's route (OD-626) and is what the arm expects. The element
  // reads it again once, when it sends B. A wait expects `true` and a
  // Program value is the run's own (its store revision re-prepares): no
  // read.
  const CapturedNode *motion = setup_.program->Node(*prep.candidate);
  for (const LookAheadEntry::Follow &follow : visible.follows) {
    if (motion == nullptr || follow.motion != motion->order)
      continue;
    const auto reader = std::find_if(setup_.program->nodes.begin(), setup_.program->nodes.end(),
                                     [&](const CapturedNode &node) { return node.order == follow.reader; });
    if (reader == setup_.program->nodes.end() ||
        (reader->node_id != "io.check_input" && reader->node_id != "io.get_input"))
      continue;
    AheadContext context(*run_, run_->ReserveAttempt(reader->instance_id));
    auto taken = preparation_factory_->TakeAhead(context);
    ConfirmRead read{context.attempt(), std::nullopt, std::nullopt};
    if (const auto *request = std::get_if<RequestRef>(&taken))
      read.request = *request;
    else if (NodeCarry *carry = preparation_factory_->CarryOf(reader->instance_id))
      carry->ahead.reset();  // refused at its send: no value (the arm cannot confirm it)
    prep.confirm_reads.push_back(std::move(read));
  }
  // H2 (D32): each store key what the arm computes or evaluates reads
  // (LookAheadEntry::gap_guards), with its value now; the arm confirms it
  // still holds at B's send. A key whose type has no host comparison gets
  // none (ArmGap: unarmable).
  if (!visible.immediate_blend_successor || visible.gap_not_there_yet.has_value())
    return;
  for (const LookAheadEntry::Guard &guard : visible.gap_guards)
    if (auto held = preparation_factory_->GuardValueOf(guard.key))
      prep.guards.push_back(GuardValue{visible.gap[guard.reader], guard.key, std::move(held->first),
                                       std::move(held->second)});
}

void RunOwner::EndConfirmReads(MotionPreparation &prep) {
  // A read still in flight is no longer the node's (its answer is dropped);
  // M3: the result it gave ends with its preparation.
  for (const ConfirmRead &read : prep.confirm_reads) {
    NodeCarry *carry = preparation_factory_ != nullptr ? preparation_factory_->CarryOf(read.attempt.node_instance_id) : nullptr;
    if (carry != nullptr && read.request.has_value() && carry->ahead.has_value() && carry->ahead->read == read.request)
      carry->ahead.reset();
    if (const CapturedNode *reader = setup_.program->Node(read.attempt.node_instance_id))
      confirm_result_[reader->order] = -1;
  }
  prep.confirm_reads.clear();
  prep.guards.clear();
}

bool RunOwner::OnConfirmReadAnswer(const RequestRef request, const LinkFrame *frame) {
  for (auto &[robot, prep] : preparations_) {
    const auto read = std::find_if(prep.confirm_reads.begin(), prep.confirm_reads.end(),
                                   [&](const ConfirmRead &entry) { return entry.request == request; });
    if (read == prep.confirm_reads.end())
      continue;
    NodeCarry *carry = preparation_factory_->CarryOf(read->attempt.node_instance_id);
    if (carry == nullptr || !carry->ahead.has_value() || carry->ahead->read != request) {
      read->request.reset();
      return false;  // the node took its own read over (entered meanwhile): its answers are its leaf's
    }
    if (frame != nullptr && !frame->is_result() && frame->refusal() == nullptr)
      return true;  // accepted, or a fact before the result: the result follows (R1)
    read->request.reset();
    // Judged as a value taken ahead is (AheadAnswerOf), then given back: the
    // node is not decided ahead; it reads again at its entry when B does not
    // commit. A refused or lost read gives no value.
    if (frame != nullptr && frame->refusal() == nullptr) {
      AheadContext context(*run_, read->attempt);
      preparation_factory_->AheadAnswerOf(context, request, *frame);
    }
    const CapturedNode *reader = setup_.program->Node(read->attempt.node_instance_id);
    const bool check = reader != nullptr && reader->node_id == "io.check_input";
    if (carry->ahead.has_value()) {
      if (check && carry->ahead->step.has_value())
        read->value = carry->ahead->step->succeeded();
      else if (!check && !carry->ahead->step.has_value() && !carry->ahead->writes.empty())
        read->value = std::variant<bool, CanonicalValue>(std::in_place_index<1>, carry->ahead->writes.front().second);
    }
    carry->ahead.reset();
    // A read's value: a boolean input is confirmed as a check's result.
    if (read->value.has_value())
      if (const auto *value = std::get_if<CanonicalValue>(&*read->value); value != nullptr && value->is_bool())
        read->value = value->as_bool();
    // OD-626: the check's result selects the route B is prepared on (the
    // run switches when it differs from the result the selected route took).
    const bool *result = read->value.has_value() ? std::get_if<bool>(&*read->value) : nullptr;
    if (check && reader != nullptr && result != nullptr) {
      confirm_result_[reader->order] = static_cast<std::int8_t>(*result);
      if (walked_result_[reader->order] != confirm_result_[reader->order])
        MarkRoutesDue();
    }
    return true;
  }
  return false;
}

const std::vector<LookAheadEntry> &RunOwner::LookAheadOf(const Slot slot) const {
  return routed_[slot].variants[selected_[slot]].entries;  // OD-626: the route selected now
}

namespace {

/// An operation failure row as today's JSON (StatusObject).
[[nodiscard]] CanonicalValue FailureRowValue(const std::string &node, const OperationFailureRow &row,
                                             const std::uint64_t run_revision) {
  CanonicalValue::Array resources;
  for (const auto &id : row.resource_ids)
    resources.emplace_back(id);
  CanonicalValue::Array facts;
  for (const TerminalFact &fact : row.terminal_facts)
    facts.emplace_back(Object{{"kind", Str(link::EnumNameParticipantExecutionFactKind(fact.kind))},
                              {"effect", Str(link::EnumNameParticipantEffectKnowledge(fact.effect))}});
  return CanonicalValue(Object{
      {"node_instance_id", Str(node)},
      {"node_attempt_id", Count(row.node_attempt_id)},
      {"operation", CanonicalValue(Object{{"operation_id", row.operation_id.has_value() ? Count(*row.operation_id)
                                                                                         : CanonicalValue()},
                                          {"operation_revision", Count(row.operation_revision)}})},
      {"resource_ids", CanonicalValue(std::move(resources))},
      {"failure", ErrorValue(row.failure)},
      {"terminal_facts", CanonicalValue(std::move(facts))},
      {"recovery_class", Str(link::EnumNameRecoveryClass(row.recovery_class))},
      {"operator_facing_run_revision", Count(run_revision)}});
}

}  // namespace

void OperationFailureRow::Reserve() {
  // Owed (S0c): the runtime participant / resource capacities for the lists
  // (computed at Apply). `failure`: RunOwner::ReserveRows.
}

Object RunOwner::StatusObject() const {
  CanonicalValue::Array failures;
  for (Slot slot = 0U; slot < operation_failures_.size(); ++slot)
    if (operation_failures_[slot].present)
      failures.push_back(
          FailureRowValue(*ids_[slot], operation_failures_[slot], operation_failures_[slot].operator_facing_run_revision));
  // program_run_owner.py 4403: the failed run's own operation failure (the
  // failed tip's), until Reset.
  if (state_ == RunState::kFailed && last_failure_.has_value() && failed_row_.present)
    failures.push_back(FailureRowValue(last_failure_->first, failed_row_, revision_));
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
    for (Slot slot = 0U; slot < running_since_.size(); ++slot)
      if (running_since_[slot] != kNotRunning)
        since.emplace_back(*ids_[slot], content_identity::nonnegative_int64_value(running_since_[slot]));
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
        if (record == nullptr || record->attempt != seen.attempt || running_since_[record->slot] == kNotRunning)
          continue;
        const WaitObservation &read = seen.observation;
        Object shown;
        if (read.kind == WaitObservation::Kind::kKey) {
          shown.emplace_back("kind", Str("key"));
          shown.emplace_back("key", Str(cut(read.key)));
          if (read.value.has_value()) {
            const CanonicalValue &value = *read.value;
            if (value.is_string())
              shown.emplace_back("value", Str(cut(value.as_string())));
            else if (value.is_array() || value.is_object())
              shown.emplace_back("value", Str(cut(content_identity::canonical_json(value))));
            else
              shown.emplace_back("value", value);
          }
        } else if (read.kind == WaitObservation::Kind::kDataExchange) {
          shown.emplace_back("kind", Str("data_exchange"));
          shown.emplace_back("component_id", Str(*read.component_id));
          shown.emplace_back("operation", Str(read.operation));
        } else {
          shown.emplace_back("kind", Str("gripper"));
          shown.emplace_back("state", Str(link::EnumNameGripperCommandState(read.state)));
          if (read.component_id.has_value())
            shown.emplace_back("component_id", Str(cut(*read.component_id)));
        }
        shown.emplace_back("observed_at_utc_ns", content_identity::nonnegative_int64_value(seen.observed_at_utc_ns));
        waits.emplace_back(node, CanonicalValue(std::move(shown)));
        if (waits.size() == link::catalog::kCapacityP2RunStatusNodeWaitValues)  // p2.fbs (C16)
          break;
      }
  }
  // Every node's status now, in id order: the leaves (nodes_) merged with
  // the tree's composites (by their rank).
  Object statuses;
  statuses.reserve(run_ != nullptr ? run_->image().size() : nodes_.size());
  {
    const RunImage *image = run_ != nullptr ? &run_->image() : nullptr;
    std::uint32_t rank = 0U;
    const auto next_composite = [&]() -> NodeIndex {
      while (image != nullptr && rank < image->size() && image->kind(image->by_rank(rank)) == NodeKind::kLeaf)
        ++rank;
      return image != nullptr && rank < image->size() ? image->by_rank(rank) : kNoNode;
    };
    NodeIndex composite = next_composite();
    for (Slot slot = 0U; slot <= ids_.size(); ++slot) {
      while (composite != kNoNode &&
             (slot == ids_.size() || image->spec(composite).node_instance_id < *ids_[slot])) {
        statuses.emplace_back(image->spec(composite).node_instance_id,
                              Str(ShownName(static_cast<std::uint8_t>(ShownComposite(composite)))));
        ++rank;
        composite = next_composite();
      }
      if (slot < ids_.size())
        statuses.emplace_back(*ids_[slot], Str(ShownName(static_cast<std::uint8_t>(ShownLeaf(slot)))));
    }
  }
  // B's `tree_status`: the root's status (invalid before the run's tree and
  // once it was ended).
  std::string_view tree = run_ != nullptr ? "running" : "invalid";
  if (tree_end_.has_value())
    tree = *tree_end_ == TreeEnd::kSucceeded ? "success" : *tree_end_ == TreeEnd::kFailed ? "failure" : "invalid";
  // The run's reason (program_run_owner.py `_set_reason`): the owner's own
  // (a Forced Program End, a publication fault: origin the runner); else a
  // failed tree's terminal failure, or a failure pause's held failure (the
  // node's failure with its origin). A succeeded run carries none.
  // OD-520 (4): the typed error whole, else its code alone (an operator
  // Stop's intervention decided on no cause).
  const TypedError *error = nullptr;
  CanonicalValue reason_code;
  CanonicalValue origin;
  std::string failed_node;
  std::pair<std::string, NodeFailure> held;  // `error` may point into it
  if (reason_.has_value() && state_ != RunState::kSucceeded) {
    error = &*reason_;
    origin = CanonicalValue(Object{{"kind", Str("program_runner")},
                                   {"node_instance_id", CanonicalValue()},
                                   {"owner_api", CanonicalValue()}});
  } else {
    const std::pair<std::string, NodeFailure> *shown = nullptr;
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
      // intervention, its reason (no origin): the Stop's cause whole (its
      // code is the reason's), else the code.
      if (shown == nullptr)
        for (const auto &[node, record] : nodes_)
          if (record.hold.has_value() && record.offer_id != 0U && record.hold->outcome.reason_code.has_value()) {
            if (!record.hold->outcome.cause.empty())
              error = &record.hold->outcome.cause;
            else
              reason_code = Str(*record.hold->outcome.reason_code);
            break;
          }
    }
    if (shown != nullptr) {
      error = &shown->second;
      const auto leaf_it = setup_.leaves.find(shown->first);
      origin = NodeFailureOrigin(shown->first, leaf_it != setup_.leaves.end() ? &leaf_it->second : nullptr,
                                 shown->second);
      failed_node = shown->first;
    }
  }
  const CanonicalValue error_value = error != nullptr ? ErrorValue(*error) : CanonicalValue();
  std::map<std::string_view, Object, std::less<>> marks;
  const auto mark = [&](const std::string_view node) -> Object & {
    return marks.try_emplace(node, Object{{"prepared", CanonicalValue(false)},
        {"blend", CanonicalValue()}, {"last_blend", CanonicalValue()}}).first->second;
  };
  const auto blend_reason = [](const link::P2BlendReasonCode code,
                               const std::string_view node) {
    return CanonicalValue(Object{
        {"code", Str(link::EnumNameP2BlendReasonCode(code))},
        {"node_instance_id", node.empty() ? CanonicalValue() : Str(node)}});
  };
  for (const auto &[robot, prep] : preparations_) {
    if (prep.ready)
      mark(*prep.candidate)[0].second = CanonicalValue(true);
    if (prep.arm && prep.arm->status && !prep.committed) {
      const auto &arm = *prep.arm;
      mark(arm.predecessor.node_instance_id)[1].second = CanonicalValue(Object{
          {"status", Str(link::EnumNameP2BlendStatus(*arm.status))},
          {"reason", arm.reason ? blend_reason(*arm.reason, arm.reason_node.value_or(std::string()))
                                : CanonicalValue()}});
    }
  }
  for (const auto &[node, result] : blend_results_)
    mark(node)[2].second = CanonicalValue(Object{
        {"joined", CanonicalValue(result.joined)},
        {"reason", result.joined ? CanonicalValue() : blend_reason(result.code, result.node)},
        {"prepared", CanonicalValue(result.prepared)},
        {"misses", Count(result.misses)},
        {"error_reason", result.error_reason ? Str(link::EnumNameErrorReason(*result.error_reason))
                                             : CanonicalValue()},
        {"error", ErrorValue(result.error)}});
  Object motion_marks;
  motion_marks.reserve(marks.size());
  for (auto &[node, value] : marks)
    motion_marks.emplace_back(node, CanonicalValue(std::move(value)));
  // S2.7: each executing leaf's look-ahead (its table entry), sorted by
  // robot and branch (look_ahead.hpp WalkLookAhead).
  std::vector<const LookAheadEntry *> look_ahead;
  if (setup_.program != nullptr)
    for (const Slot slot : executing_)
      for (const auto &entry : LookAheadOf(slot))
        look_ahead.push_back(&entry.Visible(active_writers_));
  SortLookAhead(look_ahead);
  // F3's Halt cause while the run is halting or halted (B `halt_cause`).
  CanonicalValue halt;
  const link::RunScopeValue *run_scope = run_scope_.as<link::RunScopeValue>();
  const link::ProgramRunHold *run_hold = run_scope != nullptr ? run_scope->program_run_hold() : nullptr;
  if ((state_ == RunState::kHalting || state_ == RunState::kHalted) && run_hold != nullptr &&
      run_hold->frozen_kind().has_value())
    halt = CanonicalValue(Object{{"kind", Str(link::EnumNameStopKind(*run_hold->frozen_kind()))},
                                 {"source_label", run_hold->frozen_source_label() != nullptr
                                                      ? Str(run_hold->frozen_source_label()->string_view())
                                                      : CanonicalValue()}});
  // B `program_run_end` (null while the run goes on).
  CanonicalValue run_end;
  if (cell_fault_component_.has_value() && (state_ == RunState::kFailed || state_ == RunState::kStopped)) {
    run_end = CanonicalValue(Object{{"end_reason", Str("cell_fault")},
                                    {"details", CanonicalValue(Object{{"component_id", Str(*cell_fault_component_)}})}});
  } else if (state_ == RunState::kSucceeded) {
    run_end = CanonicalValue(Object{{"end_reason", Str("completed")}, {"details", CanonicalValue(Object{})}});
  } else if (state_ == RunState::kFailed) {
    // `program_run_end`: the error, and the node its origin names.
    Object failed{{"error", error != nullptr ? error_value : ErrorValue(TypedError::Make("program_tree_failed"))}};
    if (!failed_node.empty())
      failed.emplace_back("node_instance_id", Str(failed_node));
    run_end = CanonicalValue(Object{{"end_reason", Str("failed")}, {"details", CanonicalValue(std::move(failed))}});
  } else if (state_ == RunState::kStopped) {
    const std::string rule = run_hold != nullptr && run_hold->held_by_rule() != nullptr
                                 ? std::string(run_hold->held_by_rule()->string_view())
                                 : std::string();
    run_end = CanonicalValue(Object{
        {"end_reason", Str("stopped")},
        {"details", rule.empty() ? CanonicalValue(Object{{"stopped_by", Str("operator")}})
                                 : CanonicalValue(Object{{"stopped_by", Str("rule")}, {"rule_id", Str(rule)}})}});
  }
  Object io_write_details;
  for (Slot slot = 0U; slot < ids_.size(); ++slot) {
    const auto details = IoWriteDetails(shown_io_write_details_[slot]);
    if (details.empty())
      continue;
    CanonicalValue::Array names;
    for (const auto detail : details)
      names.emplace_back(Str(link::EnumNameIoOutputWriteDetail(detail)));
    io_write_details.emplace_back(*ids_[slot], CanonicalValue(std::move(names)));
  }
  return {{"schema_version", Str("manyforge.program_run_status.v11")},
          {"owner_id", Str(kEngineOwnerId)},
          {"run_revision", Count(revision_)},
          {"state", Str(RunStateName(state_))},
          {"capture", CanonicalValue(setup_.capture)},
          {"tree_status", Str(tree)},
          {"node_status_revision", Count(node_status_revision_)},
          // W13, OD-470 (ao): moves with each committed value of the run.
          {"values_revision", Count(setup_.store != nullptr ? setup_.store->revision() : 0U)},
          {"node_statuses", CanonicalValue(std::move(statuses))},
          {"node_io_write_details", CanonicalValue(std::move(io_write_details))},
          {"active_operation_count", std::move(active_operations)},
          {"reason_code", reason_code},
          {"error", error_value},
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
          // The tree window and the robot's one prepared candidate.
          {"look_ahead", CanonicalValue(LookAheadArray(look_ahead))},
          {"motion_marks", CanonicalValue(std::move(motion_marks))},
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
  const link::RunScopeValue *run_scope = run_scope_.as<link::RunScopeValue>();
  if (const link::ProgramExecutionScope *scope = run_scope != nullptr ? run_scope->scope() : nullptr) {
    if (const auto block = scope->selection_release_block_reason(); block.has_value())
      release_block = link::EnumNameProgramSelectionReleaseBlockReason(*block);
    if (const auto *rows = scope->group_release_block_reasons())
      for (const auto *row : *rows)
        group_blocks.emplace(std::string(row->group_id()->string_view()),
                             row->reason().has_value()
                                 ? std::string(link::EnumNameProgramSelectionReleaseBlockReason(*row->reason()))
                                 : std::string());
    if (const auto *pairs = scope->program_held_nodes())
      for (const auto *pair : *pairs)
        if (pair->node_index() < setup_.node_ids.size() && pair->stopped_by_node_index() < setup_.node_ids.size())
          program_holds.emplace(setup_.node_ids[pair->node_index()], setup_.node_ids[pair->stopped_by_node_index()]);
  }
  // No Program motion is active and none can start until a release: every
  // effectful node (of any selection) is held and settled (B `motion_held`).
  bool effectful = false;
  bool motion_settled = true;
  CanonicalValue::Array groups;
  const auto select = [&](const std::string &group, const std::vector<std::string> &nodes) {
    GroupState row = Named(GroupStateOf(nodes));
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
      const bool node_held = ShownHeld(node);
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
      if (setup_.target_bindings != nullptr)
        for (const link::ProgramTargetBinding *binding : *setup_.target_bindings)
          if (binding->target()->component_id()->string_view() == component &&
              binding->target()->command_target_id()->string_view() == target)
            ++matches;
      if (matches != 1U)
        scale_reason = "captured_motion_target_binding_unavailable";
      ordered.emplace_back(Object{{"component_id", Str(component)}, {"command_target_id", Str(target)}});
    }
    if (scale_reason.empty()) {
      Object chosen{{"program_binding_id", FindMember(setup_.capture, "program_binding_id") != nullptr
                                               ? *FindMember(setup_.capture, "program_binding_id")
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
    if (setup_.target_bindings != nullptr)
      for (const link::ProgramTargetBinding *binding : *setup_.target_bindings) {
        if (!effects.contains({binding->target()->component_id()->str(), binding->target()->command_target_id()->str()}))
          continue;
        for (const link::ProgramResourceRoleBinding *role : *binding->resource_role_bindings())
          for (const flatbuffers::String *id : *role->resource_ids())
            resources.insert(id->str());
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
    audit.push_back(AuditJson(event));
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
  groups_dirty_ = true;
  ++selection_revision_;
}

void RunOwner::PublishMotionGroupStates() {
  // program_run_owner.py `_publish_motion_group_states` (2528-2551, OD-339):
  // each motion group's state, as the runtime controls show it, into its
  // `motion_group_state.<group>` key; the store writes only changed values.
  // M1: the rows read the run state, the scope and the held nodes' records
  // (StopEnding, NodesSettling); with none of them moved every write would
  // be the value already there (the store writes only changes). The same
  // inputs are the selections': P2 rebuilds them when the revision moved.
  if (!groups_dirty_ && std::none_of(changed_.begin(), changed_.end(), [this](const Slot slot) {
        return scope_.held_nodes.contains(*ids_[slot]);
      }))
    return;
  ++selection_revision_;
  if (setup_.store == nullptr)
    return;  // the groups stay marked until the store is attached
  groups_dirty_ = false;
  const bool eligible = state_ == RunState::kRunning || state_ == RunState::kInterventionRequired;
  const bool halted = state_ == RunState::kHalting || state_ == RunState::kHalted;
  // OD-510 (9): every group of the step in one write, published as a level.
  group_writes_.clear();
  const auto publish = [&](const std::string_view group, const std::vector<std::string> &nodes) {
    SelectionState state = GroupStateOf(nodes).state;
    if (!eligible && state != SelectionState::kFaulted && !halted)
      state = SelectionState::kUnavailable;
    group_writes_.push_back(MotionGroupWrite{group, SelectionStateName(state)});
  };
  for (const auto &[group, nodes] : setup_.groups)
    publish(group, nodes);
  if (!setup_.groups.contains("all"))
    publish("all", setup_.node_ids);
  static_cast<void>(setup_.store->WriteMotionGroupStates(group_writes_));
}

void RunOwner::Changed() {
  writer_activity_changed_ = false;
  // OD-467 (h): the offers and `offer_revision` follow the run's state here;
  // building the status only reads them. OD-470 (m): each step re-evaluates
  // only what was marked since the last Changed().
  RefreshOffers();
  PublishMotionGroupStates();
  // The status's `node_status_revision` moves with the shown statuses.
  UpdateShownStatuses();
  state_sink_.OnRunChanged(setup_.program_run_id);
}

void RunOwner::Mark(const Slot slot) {
  const std::uint8_t marks = marks_[slot];
  if ((marks & kMarkChanged) == 0U)
    changed_.push_back(slot);
  if ((marks & kMarkStop) == 0U)
    stop_marked_.push_back(slot);
  if ((marks & kMarkMember) == 0U)
    member_marked_.push_back(slot);
  marks_[slot] = kMarkChanged | kMarkStop | kMarkMember;
}

void RunOwner::MarkAllLeaves() {
  for (Slot slot = 0U; slot < records_.size(); ++slot)
    Mark(slot);
}

void RunOwner::MarkScopeChange(const StopScope &next) {
  // The nodes in exactly one of the two sets, for the held, the ready and
  // the ending sets (each ordered by id).
  const auto mark_difference = [this](const std::set<std::string, std::less<>> &before,
                                      const std::set<std::string, std::less<>> &after) {
    auto left = before.begin();
    auto right = after.begin();
    const auto mark = [this](const std::string &node) {
      if (const auto found = nodes_.find(node); found != nodes_.end())
        Mark(found->second.slot);
    };
    while (left != before.end() || right != after.end()) {
      if (right == after.end() || (left != before.end() && *left < *right)) {
        mark(*left++);
      } else if (left == before.end() || *right < *left) {
        mark(*right++);
      } else {
        ++left;
        ++right;
      }
    }
  };
  mark_difference(scope_.held_nodes, next.held_nodes);
  mark_difference(scope_.ready_nodes, next.ready_nodes);
  mark_difference(scope_.ending_nodes, next.ending_nodes);
}

bool RunOwner::StopCandidate(const Slot slot) const {
  const NodeRecord &record = *records_[slot];
  if (!record.request.has_value() || record.cancelled)
    return false;
  if (record.active)
    return true;
  if (record.hold.has_value() || record.fail_recorded)
    return false;
  const auto snapshot = FactsOf(*ids_[slot], record).snapshot;
  return snapshot.has_value() && snapshot->state == OperationState::kInterrupted;
}

void RunOwner::SyncMembers() {
  // Each set in id order: a sorted insert or erase (their room is reserved
  // for every leaf).
  const auto place = [](std::vector<Slot> &set, const Slot slot, const bool member) {
    const auto at = std::lower_bound(set.begin(), set.end(), slot);
    const bool present = at != set.end() && *at == slot;
    if (member && !present)
      set.insert(at, slot);
    else if (!member && present)
      set.erase(at);
  };
  for (const Slot slot : member_marked_) {
    marks_[slot] = static_cast<std::uint8_t>(marks_[slot] & ~kMarkMember);
    const NodeRecord &record = *records_[slot];
    place(offer_members_, slot, record.offer_id != 0U || record.question.has_value());
    place(stop_candidates_, slot, StopCandidate(slot));
  }
  member_marked_.clear();
}

RunOwner::NodeRecord *RunOwner::Node(const std::string_view node) {
  const auto found = nodes_.find(node);
  if (found == nodes_.end())
    return nullptr;
  Mark(found->second.slot);  // M1: the caller may write it
  return &found->second;
}

const RunOwner::NodeRecord *RunOwner::Node(const std::string_view node) const {
  const auto found = nodes_.find(node);
  return found == nodes_.end() ? nullptr : &found->second;
}

RunOwner::NodeRecord *RunOwner::Node(const NodeAttempt &attempt) {
  const Slot slot = attempt.node_index < slot_of_image_.size() ? slot_of_image_[attempt.node_index] : kNoSlot;
  if (slot == kNoSlot)
    return nullptr;
  Mark(slot);  // M1: the caller may write it
  return records_[slot];
}

const RunOwner::NodeRecord *RunOwner::Node(const NodeAttempt &attempt) const {
  const Slot slot = attempt.node_index < slot_of_image_.size() ? slot_of_image_[attempt.node_index] : kNoSlot;
  return slot == kNoSlot ? nullptr : records_[slot];
}

std::optional<std::string> RunOwner::NodeOfRequest(const RequestRef request) const {
  const auto found = request_nodes_.find(request);
  if (found == request_nodes_.end())
    return std::nullopt;
  return found->second;
}

}  // namespace manyforge::program_engine
