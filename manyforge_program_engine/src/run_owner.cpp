#include "manyforge_program_engine/run_owner.hpp"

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

#include <algorithm>
#include <array>
#include <cmath>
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
  link_input::Arena arena(1024U);
  link::P2AuditEventIn in;
  in.event_revision = event.event_revision;
  in.facts = AuditFactsIn(arena, event);
  thread_local link::Encoder encoder(link::catalog::kL2FrameAnswerBytes, link::catalog::kL2FrameAnswerOffsets, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, in), nullptr);
  if (encoder.failed() || bytes.empty())
    return CanonicalValue();
  const auto *root = flatbuffers::GetRoot<flatbuffers::Table>(bytes.data());
  return sj::ToCanonicalValue(root, table);
}

using sj::FindMember;

/// The runner's reason for an attempt the tree ended (nodes/interruption.py
/// NODE_INTERRUPTED_REASON and its message; S2.8).
[[nodiscard]] const NodeFailure &ProgramNodeInterrupted() {
  static const NodeFailure reason = TypedError::Plain(codes::kProgramNodeInterrupted, "the running attempt was stopped");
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

/// A code without a details shape of its own (the fallback arm): its text
/// members only.
[[nodiscard]] TypedError Plain(const std::string_view code, const std::string_view message,
                               const std::initializer_list<link::ExecutionErrorDetailEntryIn> members = {}) {
  return TypedError::Plain(code, message, {},
                           link::Seq<link::ExecutionErrorDetailEntryIn>{members.begin(), members.size()});
}

/// `program_runtime_control_stale` {expected_run_revision, current_run_revision}.
[[nodiscard]] TypedError RuntimeControlStale(const std::string_view message, const std::uint64_t expected,
                                             const std::uint64_t current) {
  link::HistErrorDetailsProgramRuntimeControlStaleIn details;
  details.expected_run_revision = static_cast<std::int64_t>(expected);
  details.current_run_revision = static_cast<std::int64_t>(current);
  return TypedError::Encode(codes::kProgramRuntimeControlStale, message, details);
}

/// A held node that blocks a selection (program_run_owner.py
/// `_blocked_refusal`): its code is its reason, {node_instance_id}.
[[nodiscard]] TypedError Blocked(const std::string_view code, const std::string_view node) {
  if (code == codes::kSelectedMotionStopSettling) {
    link::HistErrorDetailsSelectedMotionStopSettlingIn details;
    details.node_instance_id = node;
    return TypedError::Encode(code, code, details);
  }
  link::HistErrorDetailsSelectedOwnerRecoveryUnavailableIn details;
  details.node_instance_id = node;
  return TypedError::Encode(code, code, details);
}

/// `manual_handover_cleanup_incomplete` {cleanup_accepted}.
[[nodiscard]] TypedError CleanupIncomplete(const std::string_view message) {
  link::HistErrorDetailsManualHandoverCleanupIncompleteIn details;
  details.cleanup_accepted = true;
  return TypedError::Encode(codes::kManualHandoverCleanupIncomplete, message, details);
}

/// `cycle_recovery_offer_stale` naming the focused offer (`recovery_offer`,
/// when given): a reference, not a copy (OD-511 (d): a cause is one level
/// deep; the whole offer is in the status and History).
[[nodiscard]] TypedError StaleOffer(const std::string_view message, const RecoveryOffer *offer) {
  link::P2RecoveryOfferReferenceIn reference;
  link::HistErrorDetailsCycleRecoveryOfferStaleIn details;
  if (offer != nullptr) {
    reference.offer_id = offer->offer_id;
    reference.offer_revision = offer->offer_revision;
    reference.node_instance_id = offer->node_instance_id;
    reference.node_attempt_id = offer->node_attempt_id;
    details.recovery_offer = &reference;
  }
  return TypedError::Encode(codes::kCycleRecoveryOfferStale, message, details);
}

/// `program_motion_resume_incomplete` {cleanup_accepted} (runtime.py
/// 6417-6426: a Stop landed during the release; its cleanup accepted).
[[nodiscard]] TypedError ResumeIncomplete(const std::string_view message) {
  link::HistErrorDetailsProgramMotionResumeIncompleteIn details;
  details.cleanup_accepted = true;
  return TypedError::Encode(codes::kProgramMotionResumeIncomplete, message, details);
}

[[nodiscard]] std::string_view View(const flatbuffers::String *text) noexcept {
  return text != nullptr ? text->string_view() : std::string_view();
}

/// A refused release's details completed as the runner completed them
/// (runtime.py 6417-6426; 0.4.1 run_owner.cpp:1839-1845), typed (OD-498 (a)
/// A4): `cleanup_accepted` for `program_motion_resume_incomplete` when it
/// lacks it; the reference of the focused offer (`offer`: the release came
/// from an offer's action) when it names none. A release refusal is the
/// Kernel's ErrorDTO (resource_addressed_kernel_operations.cpp
/// release_program_selection: every code without a shape, the fallback arm)
/// or `program_motion_resume_incomplete`; any other arm carries neither
/// member and is returned as it is. Cold path (a refused release).
[[nodiscard]] TypedError CompletedRelease(const TypedError &refusal, const RecoveryOffer *offer) {
  const link::LinkError &error = refusal.error();
  const auto *incomplete = error.details_as_program_motion_resume_incomplete();
  const auto *fallback = error.details_as_fallback();
  const bool add_cleanup = incomplete != nullptr && !incomplete->cleanup_accepted().has_value();
  const bool add_offer = offer != nullptr && ((incomplete != nullptr && incomplete->recovery_offer() == nullptr) ||
                                              (fallback != nullptr && fallback->recovery_offer() == nullptr));
  if (!add_cleanup && !add_offer)
    return refusal;
  thread_local link::Encoder encoder(link::catalog::kL2FrameAnswerBytes, link::catalog::kL2FrameAnswerOffsets, false);
  encoder.Begin();
  link::P2RecoveryOfferReferenceIn reference;
  if (offer != nullptr) {
    reference.offer_id = offer->offer_id;
    reference.offer_revision = offer->offer_revision;
    reference.node_instance_id = offer->node_instance_id;
    reference.node_attempt_id = offer->node_attempt_id;
  }
  link::LinkErrorIn in;
  in.code = View(error.code());
  in.message = View(error.message());
  in.producer = View(error.producer());
  if (error.truncated().has_value())
    in.truncated = *error.truncated();
  // OD-501 (3): the History record that keeps the whole text.
  if (error.history_event_id() != nullptr)
    in.history_event_id = View(error.history_event_id());
  // Each kept member copied as received (the copies precede the tables that
  // refer to them, encoder.hpp `Copy`).
  link::HistErrorDetailsProgramMotionResumeIncompleteIn resume;
  link::P2RecoveryOfferReferenceIn kept_reference;
  link::HistErrorDetailsFallbackIn rest;
  std::array<std::string_view, 2U> keys{};
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  if (incomplete != nullptr) {
    resume.cleanup_accepted = true;
    if (const auto *named = incomplete->recovery_offer()) {
      kept_reference.built = link::Copy(encoder, *named);
      resume.recovery_offer = &kept_reference;
    } else if (offer != nullptr) {
      resume.recovery_offer = &reference;
    }
    in.details = {link::HistErrorDetails::program_motion_resume_incomplete, &resume};
  } else {
    if (fallback->bound().has_value())
      rest.bound = *fallback->bound();
    if (fallback->outstanding().has_value())
      rest.outstanding = *fallback->outstanding();
    if (fallback->hold_revision_type() != link::HistErrorDetailsFallbackHoldRevisionValue::NONE) {
      rest.hold_revision.type = fallback->hold_revision_type();
      rest.hold_revision.built = link::CopyHistErrorDetailsFallbackHoldRevisionValue(
          encoder, fallback->hold_revision_type(), fallback->hold_revision());
    }
    if (fallback->stop_event_id_type() != link::HistErrorDetailsFallbackStopEventIdValue::NONE) {
      rest.stop_event_id.type = fallback->stop_event_id_type();
      rest.stop_event_id.built = link::CopyHistErrorDetailsFallbackStopEventIdValue(
          encoder, fallback->stop_event_id_type(), fallback->stop_event_id());
    }
    if (const auto *names = fallback->keys()) {
      for (flatbuffers::uoffset_t i = 0U; i < names->size() && i < keys.size(); ++i)
        keys[i] = names->Get(i)->string_view();
      rest.keys = link::Seq<std::string_view>{keys.data(), std::min<std::size_t>(names->size(), keys.size())};
    }
    if (const auto *entries = fallback->rest_members()) {
      members.reserve(entries->size());
      for (const auto *entry : *entries)
        members.push_back(link::ExecutionErrorDetailEntryIn{View(entry->key()), View(entry->value())});
      rest.rest_members = link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()};
    }
    rest.recovery_offer = &reference;
    in.details = {link::HistErrorDetails::fallback, &rest};
  }
  const auto bytes = encoder.Finish(link::Encode(encoder, in), nullptr);
  if (encoder.failed() || bytes.empty())
    return refusal;
  return TypedError::Of(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
                        *flatbuffers::GetRoot<link::LinkError>(bytes.data()));
}

/// The `apply_operation_recovery` reply a result carries (null otherwise).
[[nodiscard]] const link::ApplyOperationRecoveryReply *RecoveryReplyOf(const LinkFrame &frame) noexcept {
  const link::L1ResultFrame *result = frame.l1_result();
  if (result == nullptr)
    return nullptr;
  if (const auto *robot = result->value_as_robot_apply_operation_recovery())
    return robot;
  return result->value_as_gripper_apply_operation_recovery();
}

/// An owner's no-effect refusal (`accepted: false` with its ExecutionError,
/// production_ports.py `_send_operation_recovery`) as the engine's typed
/// failure, its details kept (S2b A5, OD-491);
/// `cycle_recovery_action_rejected` / "addressed owner rejected recovery"
/// when it has none.
[[nodiscard]] TypedError OwnerRejected(const link::ExecutionError *error) {
  if (error == nullptr || error->code() == nullptr || error->code()->size() == 0U)
    return TypedError::Plain(codes::kCycleRecoveryActionRejected, "addressed owner rejected recovery");
  return TypedError::OfExecutionError(*error);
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

/// The owner recovery row of a node's own request row (its element's
/// `apply_operation_recovery`): NONE for a request that is no operation.
[[nodiscard]] link::L1Request RecoveryRowOf(const link::L1Request request) noexcept {
  const std::string_view name = link::EnumNameL1Request(request);
  if (name.starts_with("robot_"))
    return link::L1Request::robot_apply_operation_recovery;
  if (name.starts_with("gripper_"))
    return link::L1Request::gripper_apply_operation_recovery;
  return link::L1Request::NONE;
}

/// The acknowledged Mock START a node's answer carries (O4 with spec 260),
/// null when none: an acceptance's, a result's, or a refusal's details.
[[nodiscard]] const link::StartMockIoNodeSimulationReply *MockStartOf(const LinkFrame &frame) noexcept {
  if (const link::L1AcceptedFrame *accepted = frame.l1_accepted()) {
    switch (accepted->value_type()) {
      case link::L1Accepted::robot_submit:
        return accepted->value_as_robot_submit()->mock_simulation();
      case link::L1Accepted::gripper_submit:
        return accepted->value_as_gripper_submit()->mock_simulation();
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
[[nodiscard]] TypedError NodeStopFenceActive(const std::string_view message) {
  const link::HistErrorDetailsProgramNodeStopFenceActiveIn details;
  return TypedError::Encode(codes::kProgramNodeStopFenceActive, message, details);
}

/// A Stop fence's refusal with the hold revision its fence answered in
/// (`hold_revision`, when its details have none yet); any other failure as
/// it is.
[[nodiscard]] TypedError WithHoldRevision(const TypedError &cause, const std::uint64_t hold_revision) {
  if (cause.empty())
    return cause;
  const link::LinkError &error = cause.error();
  link::LinkErrorIn in;
  in.code = cause.code();
  in.message = cause.message();
  in.producer = cause.producer();
  const auto revision = static_cast<std::int64_t>(hold_revision);
  if (const auto *node = error.details_as_program_node_stop_fence_active()) {
    if (node->hold_revision().has_value())
      return cause;
    std::vector<link::ExecutionErrorDetailEntryIn> rest;
    if (node->rest_members() != nullptr)
      for (const auto *entry : *node->rest_members())
        rest.push_back(link::ExecutionErrorDetailEntryIn{entry->key()->string_view(), entry->value()->string_view()});
    link::HistErrorDetailsProgramNodeStopFenceActiveIn details;
    details.hold_revision = revision;
    if (!rest.empty())
      details.rest_members = link::Seq<link::ExecutionErrorDetailEntryIn>{rest.data(), rest.size()};
    in.details = {link::HistErrorDetails::program_node_stop_fence_active, &details};
    return TypedError::Encode(in);
  }
  if (const auto *run = error.details_as_program_run_stop_fence_active()) {
    if (run->hold_revision().has_value())
      return cause;
    link::HistErrorDetailsProgramRunStopFenceActiveIn details;
    details.hold_revision = revision;
    in.details = {link::HistErrorDetails::program_run_stop_fence_active, &details};
    return TypedError::Encode(in);
  }
  return cause;
}

/// A node's own result's `outcome` (a submit's MotionOutcome, a gripper
/// command's GripperCommandOutcome); empty for any other result or none.
[[nodiscard]] std::string_view ResultOutcome(const link::L1Result type, const link::SubmitResult *submit,
                                            const link::GripperCommandResult *command) noexcept {
  switch (type) {
    case link::L1Result::robot_submit:
    case link::L1Result::gripper_submit:
      return submit != nullptr ? link::EnumNameMotionOutcome(submit->outcome()) : std::string_view();
    case link::L1Result::gripper_gripper_command:
      return command != nullptr ? link::EnumNameGripperCommandOutcome(command->outcome()) : std::string_view();
    default:
      return {};
  }
}

/// OD-511: `row` copied into `into` (its reserved storage), or the admission
/// copy of the same frame (`admitted`) swapped in; the admission copy is then
/// spent.
template <class T>
void KeepRow(TypedCopy<T> &into, TypedCopy<T> &admitted, const bool from_admission, const T &row) {
  if (from_admission && admitted.get() != nullptr && into.reserved())
    std::swap(into, admitted);
  else if (!into.SetCopy(row))
    into.Clear();
  admitted.Clear();
}

/// The internal attribution of an owner request body (its row's).
template <class In>
void Attribute(In &body, const link::L1Request row) noexcept {
  body.attribution = AttributionOf(row);
}

[[nodiscard]] const SelectionReleaseRequest &Selection(const RunCommand &command) {
  return std::get<SelectionReleaseRequest>(command.request);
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
  running_since_.assign(leaves, kNotRunning);
  operation_active_.assign(leaves, 0U);
  image_of_slot_.assign(leaves, kNoNode);
  executing_.reserve(leaves);
  look_ahead_table_.resize(leaves);
  // Item 5 (C2): the failure path's storage, reserved at run open and
  // refilled in place at failure time.
  operation_failures_.resize(leaves);
  for (auto &row : operation_failures_)
    row.Reserve();
  failed_row_.Reserve();
  for (NodeRecord *record : records_)
    record->failure_details.Reserve();
  request_views_.reserve(std::max(setup_.groups.size(), leaves));
  group_writes_.reserve(setup_.groups.size() + 1U);  // the named groups and `all`
  reason_details_.Reserve();
  last_failure_details_.Reserve();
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

void RunOwner::OnTickEnd() {
  PauseStop();
  // A composite's status moves inside the tree's steps, after the leaf
  // callbacks that published the change (run.cpp Propagate; M5).
  if (!run_->ChangedNodes().empty())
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
    Refuse(command.row, Plain(codes::kProgramSelectionNotReleasable, "the run is " + std::string(RunStateName(state_))));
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
        return SelectionReason::kTerminalCleanupPending;
    }
  }
  return std::nullopt;
}

void RunOwner::ApplySelection(RunCommand command) {
  const bool start = command.kind == RunCommandKind::kStartMotion;
  const SelectionReleaseRequest &request = Selection(command);
  const std::vector<std::string> &groups = request.group_ids;
  if (groups.empty()) {
    Refuse(command.row, Plain(codes::kProgramSelectionInvalid, "the selection names no motion group"));
    return;
  }
  for (const auto &group : groups)
    if (!setup_.groups.contains(group)) {
      Refuse(command.row, Plain(codes::kProgramSelectionUnknown, "unknown motion group '" + group + "'",
                                 {{"group_id", group}}));
      return;
    }
  const std::optional<std::uint64_t> expected = request.expected_hold_revision;
  if (!expected.has_value() || expected != scope_.hold_revision) {
    // The fallback arm: `hold_revision` its typed member, the expected one a
    // text member (absent when the command named none).
    const std::string expected_text = expected.has_value() ? std::to_string(*expected) : std::string();
    const link::ExecutionErrorDetailEntryIn members[1]{{"expected_hold_revision", expected_text}};
    link::Int64ValueIn current;
    link::HistErrorDetailsFallbackIn details;
    if (scope_.hold_revision.has_value()) {
      current.value = static_cast<std::int64_t>(*scope_.hold_revision);
      details.hold_revision = {link::HistErrorDetailsFallbackHoldRevisionValue::integer_value, &current};
    }
    if (expected.has_value())
      details.rest_members = link::Seq<link::ExecutionErrorDetailEntryIn>{members, 1U};
    Refuse(command.row, TypedError::Encode(codes::kProgramSelectionRevisionStale,
                                           "the hold revision moved since the selection was read", details));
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
        Refuse(command.row, Plain(codes::kProgramSelectionRecoveryRequired,
                                  "a Stop of group '" + group + "' faulted and needs its recovery",
                                  {{"group_id", group}}));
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
      Refuse(command.row,
             Plain(codes::kSelectionNotHeld, "the selected motion group is not held", {{"group_id", groups.front()}}));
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
    if (held.policy_parameter == std::optional<std::string>(kOperatorStopPolicy) && assessment != nullptr &&
        assessment->reason_code() != nullptr && assessment->reason_code()->string_view() == "terminal_cleanup_pending") {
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
    Refuse(command.row, Plain(codes::kProgramSelectionNotReleasable, "Halt is still settling"));
    return;
  }
  if (state_ != RunState::kHalted || frozen_ != "halt") {
    Refuse(command.row, Plain(codes::kProgramSelectionNotReleasable, "Execute requires the exact preserved halted run"));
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
  // The run-revision fence (a missing revision included) is the cycle
  // owner's (F5).
  const auto &request = std::get<ManualHandoverRequest>(command.request);
  if (!request.operation.manual_handover.has_value()) {
    Refuse(command.row, Plain(codes::kManualHandoverContextInvalid, "manual cleanup must name the operation's held Program"));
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
  handovers_.erase(found);
  // This read cannot retire work: a lost or malformed reply is a known
  // no-effect failure.
  const link::ManualHandover *proof = answer != nullptr ? answer->handover() : nullptr;
  if (refusal.has_value() || proof == nullptr) {
    progress_.OnEnded(row, Plain(codes::kManualHandoverQueryUnavailable,
                                 refusal.has_value() ? refusal->message()
                                                     : std::string_view("the Kernel gave no manual handover proof")));
    return;
  }
  const link::ManualHandoverContext *context = proof->context();
  if (context->program_run_id() != handover.context.program_run_id ||
      context->claim_generation() != handover.context.claim_generation ||
      context->hold_revision() != handover.context.hold_revision) {
    progress_.OnEnded(row, Plain(codes::kManualHandoverScopeStale, "Kernel held Program changed before cleanup"));
    return;
  }
  std::vector<std::string> nodes;
  for (const std::uint64_t index : *proof->producer_node_indices()) {
    if (index >= setup_.node_ids.size()) {
      progress_.OnEnded(row, Plain(codes::kManualHandoverEvidenceInvalid,
                                   "manual handover index is outside its captured Program"));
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
    progress_.OnEnded(row, Plain(codes::kProgramSelectionRevisionStale,
                                 "the hold revision moved since the manual handover was read"));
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
  out.request = OperationRecovery(record, *offer.assessment, link::RecoveryAction::close_operation, request_key,
                                  "Program node finished with a failure");
  return out;
}

RunOwner::OwnerRequest RunOwner::OperationRecovery(const NodeRecord &record,
                                                   const link::RecoveryAssessment &assessment,
                                                   const link::RecoveryAction action, const std::string &request_key,
                                                   const std::string_view reason) {
  // production_ports.py `_build_operation_recovery`: the node's operation at
  // the row's revision, fenced on the assessment it was judged with.
  const link::OperationAssessmentValue *row = record.rows.assessment.get();
  OwnerRequest out;
  out.kind = OwnerRequest::Kind::kOperationRecovery;
  out.row = RecoveryRowOf(record.request_type);
  out.component_id = record.component_id;
  out.command_target_id = record.command_target_id;
  out.operation_id = row->operation_id();
  out.expected_operation_revision = row->operation()->operation_revision();
  out.request_key = request_key;
  out.action = action;
  out.expected_assessment_revision = assessment.assessment_revision();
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
  const auto stale = [&](const std::string_view message) {
    const auto focused = FocusedOffer();
    Refuse(command.row, StaleOffer(message, focused.has_value() ? &*focused : nullptr));
  };
  for (const auto &question : QuestionOffers()) {
    if (TextMember(question, "offer_id") != offer_id)
      continue;
    bool offered = false;
    if (const CanonicalValue *options = FindMember(question, "options"); options != nullptr && options->is_array())
      for (const auto &item : options->as_array())
        offered = offered || (item.is_object() && TextMember(item.as_object(), "option_id") == action);
    if (CountMember(question, "offer_revision") != offer_revision || !offered) {
      stale("operator question or chosen option is no longer current");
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
    stale("recovery offer or selected action is no longer current");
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
        Refuse(command.row, Plain(codes::kCycleRecoveryActionRejected, "the held operation has no current eligible closure"));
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
        Refuse(command.row, Plain(allowed ? codes::kProgramRuntimeRetryLimitReached : codes::kProgramRuntimeRetryForbiddenByPolicy, allowed ? "the captured node's retry limit is reached"
                       : "the captured node policy does not allow intervention"));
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
    stale("recovery offer or selected action is no longer current");
    return;
  }
  if (scope_.held_nodes.contains(node) && offer->kind == "operator_stop") {
    Refuse(command.row, Plain(codes::kCycleRecoveryActionRejected, "a selected Stop requires selected-batch Resume"));
    return;
  }
  const link::OperationAssessmentValue *fact = record.rows.assessment.get();
  const std::optional<link::RecoveryAction> owner_action = RecoveryActionOf(action);
  if (offer->assessment == nullptr || fact == nullptr || fact->operation() == nullptr || !record.has_element ||
      RecoveryRowOf(record.request_type) == link::L1Request::NONE || !owner_action.has_value()) {
    Refuse(command.row, Plain(codes::kCycleRecoveryActionRejected, "operation recovery identity is incomplete"));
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
    Refuse(*pending.row, Plain(codes::kCycleRecoveryOfferStale, "held Program attempt is no longer current"));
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
    Refuse(*pending.row, ResumeIncomplete("Program motion was stopped again during the Retry"));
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
    Refuse(command.row, RuntimeControlStale("manual result identifies a stale node attempt",
                                            request.expected_run_revision.value_or(revision_), revision_));
    return;
  }
  if (focused->kind != "failure") {
    Refuse(command.row, Plain(codes::kOperatorStopRequiresOwnerRecovery, "operator Stop must resume through the exact owner action"));
    return;
  }
  // OfferOf always gives a failure offer its `manual_result` {enabled,
  // disabled_reason_code}, with a reason whenever it is disabled
  // (OD-470 (ak): `program_manual_result_forbidden` had no producer).
  const Object &manual = FindMember(focused->wire, "manual_result")->as_object();
  if (!FindMember(manual, "enabled")->as_bool()) {
    Refuse(command.row, Plain(TextMember(manual, "disabled_reason_code"), "manual result is unavailable for the exact held attempt"));
    return;
  }
  // recovery.py `observed_state_refusal` (198-229): press-time freshness and
  // at-rest check on the latest pushed F4 assessment (D17).
  if (const NodeRecord *record = Node(node); record != nullptr) {
    const link::RecoveryAssessment *assessment = OwnerAssessment(*record);
    const bool current_available = assessment != nullptr && assessment->observed_state_available();
    if (record->had_observed_state || current_available) {
      std::string_view refusal_reason;
      if (!current_available) {
        refusal_reason = "observed_state_unavailable";
      } else {
        const auto deadline = static_cast<std::int64_t>(assessment->observed_state_valid_until_ns());
        const Nanoseconds now = setup_.clock != nullptr ? setup_.clock->Now() : 0;
        if (!assessment->observed_state_fresh() || (deadline > 0 && deadline <= now))
          refusal_reason = "observed_state_stale";
        else if (!assessment->observed_state_at_rest())
          refusal_reason = "observed_state_not_at_rest";
      }
      if (!refusal_reason.empty()) {
        Refuse(command.row, Plain(codes::kRecoveryActionRejected, "manual result refused by observed owner state",
                                  {{"action", "manual_result"}, {"reason", refusal_reason}}));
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
    Refuse(*pending.row, Plain(codes::kCycleRecoveryOfferStale, "the failure hold ended meanwhile"));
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
    Refuse(command.row, Plain(codes::kBlackboardWriteFailed, "the write names no key and value"));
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
    Refuse(command.row, Plain(codes::kBlackboardWriteFailed, "the Reset names no key"));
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
  reason_details_.Fill(reason);
  reason_ = std::move(reason);
}

void RunOwner::SetLastFailure(const std::string &node, const NodeFailure &failure) {
  last_failure_details_.Fill(failure);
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
  link::ProgramRunEndIntentIn end;
  link::StopProgramRunCommandIn stop_run;
  std::array<char, 20U> revision{};
  OutgoingRequest::L1 frame;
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
      recovery.expected_assessment_revision = request.expected_assessment_revision;
      recovery.expected_control_command_epoch = request.expected_control_command_epoch;
      recovery.expected_execution_id = request.expected_execution_id;
      recovery.reason = request.reason;
      recovery.fresh_motion_attempt = request.fresh_motion_attempt;
      apply.operation_id = request.operation_id;
      apply.expected_operation_revision = request.expected_operation_revision;
      apply.request = &recovery;
      if (request.component_id.has_value())
        frame.element.component_id = *request.component_id;
      if (request.command_target_id.has_value())
        frame.element.command_target_id = *request.command_target_id;
      frame.body = {request.row, &apply};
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
        static_cast<void>(publisher->OnUnknown(*pending.frame, refused->code(), next));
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
        Refuse(*pending.row, Plain(codes::kCycleRecoveryOfferStale, "the failure hold ended meanwhile"));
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
      const link::ApplyOperationRecoveryReply *reply = refusal.has_value() ? nullptr : RecoveryReplyOf(frame);
      const bool closed = reply != nullptr && reply->result()->accepted();
      if (!closed) {
        TypedError cause = refusal.has_value() ? std::move(*refusal)
                                               : Plain(codes::kCycleRecoveryActionRejected, "the held operation is not eligible to close");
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
          Refuse(*pending.row, ResumeIncomplete("Program motion was stopped again during Continue"));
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
          refusal = CleanupIncomplete(refusal->message());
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
          const auto current = pending.action.empty() ? std::nullopt : FocusedOffer();
          refusal = CompletedRelease(*refusal, current.has_value() ? &*current : nullptr);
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
    FrameAnswered(frame);
    return;
  }
  if (found->second.row.has_value()) {
    TypedError error = Plain(lost.closed != nullptr ? std::string_view(lost.closed->code)
                                                    : LinkConnectionLostCode(lost.link), "the link closed before the answer: the outcome is unknown");
    progress_.OnEnded(*found->second.row, std::move(error));
  }
  pending_.erase(found);
}

// ---------------------------------------------------------------------------
// Events (E12: the facts the Stop is recorded from, in arrival order).
// ---------------------------------------------------------------------------

void RunOwner::ReserveRows(const link::catalog::RuntimeCapacities &capacities) {
  const std::size_t row = operation_rows::AssessmentBytes(capacities);
  const std::size_t submit = operation_rows::SubmitBytes(capacities);
  const std::size_t command = operation_rows::GripperCommandBytes();
  const std::size_t offsets = operation_rows::Offsets(capacities);
  // Per node, not per branch: a held node's rows are read after its branch
  // went on (OfferOf, RecoveryFor, its held attempt's History record at its
  // next attempt or the run's end).
  bool any = false;
  for (auto &[node, record] : nodes_) {
    const auto leaf = setup_.leaves.find(node);
    if (leaf == setup_.leaves.end() || !NodeActionFactory::KeepsOperationRows(leaf->second.node_id))
      continue;
    record.rows.Reserve(capacities);
    any = true;
  }
  if (any) {
    admitted_assessment_.Reserve(row, offsets);
    admitted_submit_.Reserve(submit, offsets);
    admitted_command_.Reserve(command, offsets);
  }
  admitted_frame_.Reserve(latch_bounds::FrameResultBytes(capacities), latch_bounds::kErrorOffsets);
}

RequestRows *RunOwner::RequestRowsOf(const std::string_view node_instance_id) {
  const auto found = nodes_.find(node_instance_id);  // not Node(): reading marks nothing
  return found != nodes_.end() ? &found->second.rows : nullptr;
}

std::optional<std::string> RunOwner::Admit(const LinkFrame &frame) {
  // OD-510 (2): each row is copied once, here, with the bound the run's
  // capacities give it (the same as its node's and its leaf's copies); one
  // that does not fit breaks the link's rule. The copy is the node's
  // (OnFrame swaps it in).
  admitted_message_ = nullptr;
  const auto request = frame.request_id();
  if (!request.has_value())
    return std::nullopt;
  const auto named = request_nodes_.find(RequestRef{frame.link(), *request});
  NodeRecord *record = named != request_nodes_.end() ? Node(named->second) : nullptr;
  const bool rows = record != nullptr && record->rows.assessment.reserved();
  const auto breach = [&](const std::string_view what) {
    return std::optional<std::string>(std::string(what) + " of request " + std::to_string(*request) +
                                      " exceeds the run's declared capacities");
  };
  if (const link::L1ResultFrame *result = frame.l1_result()) {
    if (rows) {
      const auto *submit = result->value_as_robot_submit() != nullptr ? result->value_as_robot_submit()
                                                                       : result->value_as_gripper_submit();
      if (submit != nullptr && !admitted_submit_.SetCopy(*submit))
        return breach("a submit result");
      const auto *command = result->value_as_gripper_gripper_command();
      if (command != nullptr && !admitted_command_.SetCopy(*command))
        return breach("a gripper command result");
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
        return breach("a result");
    }
    return std::nullopt;
  }
  if (const link::L1FactFrame *fact = frame.l1_fact(); fact != nullptr && rows) {
    if (const auto *assessment = fact->fact_as_operation_assessment()) {
      if (!admitted_assessment_.SetCopy(*assessment->value()))
        return breach("an operation_assessment row");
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
    TypedError cause = Plain(lost->closed != nullptr ? std::string_view(lost->closed->code)
                                                     : LinkConnectionLostCode(lost->link), "the " + std::string(LinkName(lost->link)) + " link closed");
    if (!reason_.has_value())
      SetReason(cause);
    EndRun(std::move(cause));
    if (tree_end_.has_value() && !RunStateTerminal(state_))
      FinishRun();
  }
}

void RunOwner::OnFrame(const LinkFrame &frame) {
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
      Record(*node, record, HeldBeforeAdmission(scope_.hold_revision, error->message()->string_view()));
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
    if (const auto *submit = result->value_as_robot_submit() != nullptr ? result->value_as_robot_submit()
                                                                        : result->value_as_gripper_submit())
      KeepRow(record.rows.submit_result, admitted_submit_, admitted, *submit);
    else
      record.rows.submit_result.Clear();
    if (const auto *command = result->value_as_gripper_gripper_command())
      KeepRow(record.rows.command_result, admitted_command_, admitted, *command);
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
      record.request_type == link::L1Request::gripper_gripper_command || (run_ != nullptr && run_->halted());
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
                     "grasp-lost key " + key->second + " could not be written: " + std::string(refused->message()));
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
    KeepRow(record.rows.assessment, admitted_assessment_, admitted, *fact.value());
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
    if (frozen == "program_end") {
      EndRun(std::nullopt);  // a Program Stop: the run ends stopped, no fault
    } else if (frozen == "halt") {
      if (run_ != nullptr)
        run_->SetHalted(true);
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
    SetReason(Plain("program_run_stop_failed", "Kernel Program-run scope is unknown"));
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
  if (row != nullptr && request.kind == OwnerRequest::Kind::kOperationRecovery &&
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

bool RunOwner::InterruptParticipantsStopping(const NodeRecord &record) const {
  // B InterruptMotionTaskAdapter._take_stop_outcome: an interrupt motion
  // records only once its participants' stops ended (the operation's
  // `participants[].state`, the result's, else the F4 row's).
  const RequestFacts facts = FactsOfRecord(record);
  const link::OperationState *operation = facts.result != nullptr ? facts.result->operation() : nullptr;
  if (operation == nullptr && facts.assessment != nullptr)
    operation = facts.assessment->operation();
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

void RunOwner::OnLeafEntered(const NodeAttempt &attempt) {
  NodeRecord *record = Node(attempt);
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
  const Slot slot = record->slot;
  // A fresh record; its fact and failure buffers are kept (C2: reserved at
  // run open, refilled in place).
  NodeRecord fresh;
  fresh.slot = slot;
  fresh.rows = std::move(record->rows);
  fresh.owner_result = std::move(record->owner_result);
  fresh.failure_details = std::move(record->failure_details);
  fresh.rows.ClearRequest();
  fresh.rows.hold_assessment.Clear();
  fresh.owner_result.Clear();
  fresh.failure_details.Clear();
  *record = std::move(fresh);
  CountOperation(*record);  // no request: none active
  record->attempt = attempt.node_attempt_id;
  record->active = true;
  record->status = "running";
  if (had_offer)
    UpdateInterventionState();  // its recorded intervention ended with the hold
  if (setup_.history != nullptr)
    setup_.history->AttemptStarted(attempt);
  // Model §2.4: the walk starts at each branch's executing leaf, whatever
  // its kind (read when the status is built).
  executing_.push_back(slot);
  Changed();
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
  record->request_row = row;
  record->request_type = link::L1Request::NONE;
  record->has_element = false;
  if (const auto *l1 = std::get_if<OutgoingRequest::L1>(&sent.frame)) {
    // The element the request went to (its robot): an owner recovery of its
    // operation is addressed there.
    record->request_type = l1->body.type;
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
  CountOperation(*record);
  request_nodes_[request] = attempt.node_instance_id;
}

void RunOwner::OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end,
                              const bool ended_by_parent, const NodeFailure *failure) {
  NodeRecord *record = Node(attempt);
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
      SetLastFailure(attempt.node_instance_id, *failure);
  }
  std::erase(executing_, record->slot);
  // S2.8 step 1: an attempt a Stop holds is recorded once its hold ends
  // (OnLeafEntered, OnTreeFinished), with the outcome and the time the hold
  // ends in, as the runner's attempt runs through its hold. A Start held
  // before admission likewise: `not_started` with its cause when the hold
  // ends (its next attempt, the run's end), at once when the tree ended it
  // (OD-440).
  if (end == LeafEnd::kNotStarted) {
    NodeFailure cause = failure != nullptr ? *failure : NodeStopFenceActive("held before admission");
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
          leaf.recovery_policy == RecoveryPolicy::kPauseForOperator &&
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
                          (facts.snapshot->assessment == nullptr || AssessmentPending(facts.snapshot->assessment));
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
    return fallback == codes::kProgramNodeStopFenceActive ? NodeStopFenceActive({}) : Plain(fallback, {});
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
      break;
    case LeafEnd::kFailed:
      facts.outcome = link::P4AttemptOutcome::failed;
      facts.error = error(codes::kProgramNodeFailed);
      break;
    case LeafEnd::kInterrupted:
      facts.outcome = link::P4AttemptOutcome::interrupted;
      facts.error = error(codes::kComponentActionInterruptedByStop);
      break;
    case LeafEnd::kStoppedByEarlierFailure: {
      facts.outcome = link::P4AttemptOutcome::stopped_by_earlier_failure;
      // The node's reason names the causing node (node_actions.cpp).
      const auto *details = failure != nullptr && !failure->empty()
                                ? failure->error().details_as_stopped_by_earlier_failure()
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
                       : *ended_by == link::MotionEndedBy::condition ? link::P4AttemptEndedBy::condition
                                                                     : link::P4AttemptEndedBy::end_reached;
    // OD-502 (67): SubmitResult carries no `triggers` (never produced; they
    // return with trigger results, S4.x), so History records none.
  }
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
  setup_.history->AttemptFinished(std::move(facts), leaf.counted_in_history);
}

void RunOwner::EnterFailurePause(const std::string &node, const NodeFailure &failure) {
  NodeRecord &record = *Node(node);
  record.failure_hold = failure;
  record.failure_details.Fill(failure);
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
  row.code.assign(snapshot->reason_code);
  // The message as History and P2 show it, cut to 4,096 bytes.
  const std::string message = DescribedMessage(*snapshot);
  row.message.assign(message, 0U, std::min<std::size_t>(message.size(), 4096U));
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
  // OD-470 (r), C-291: a run a lost link ended failed (a component fault,
  // OD-405), with the link's code as its reason (was: `stopped`, its run end
  // `stopped_by: operator`).
  if (link_lost_)
    SetState(RunState::kFailed);
  else if (state_ == RunState::kStopping || stop_requested_)
    SetState(RunState::kStopped);
  else
    SetState(*tree_end_ == TreeEnd::kSucceeded ? RunState::kSucceeded : RunState::kFailed);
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
    Refuse(row.command.row, Plain(codes::kProgramSelectionNotReleasable, "the run ended"));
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
  static_cast<void>(link);  // the request's frame names its link
  // v2_owner.py `_fail_to_tree`: a node whose own recovery policy holds its
  // failure keeps its failed operation live for the operator: its close
  // waits for Continue.
  if (const auto *l1 = std::get_if<OutgoingRequest::L1>(&request.frame);
      l1 != nullptr && (l1->body.type == link::L1Request::robot_apply_operation_recovery ||
                        l1->body.type == link::L1Request::gripper_apply_operation_recovery)) {
    const auto *body = static_cast<const link::ApplyOperationRecoveryCommandIn *>(l1->body.value);
    const auto leaf = setup_.leaves.find(attempt.node_instance_id);
    if (body != nullptr && body->request != nullptr && body->request->action == link::RecoveryAction::close_operation &&
        leaf != setup_.leaves.end() && leaf->second.recovery_policy == RecoveryPolicy::kPauseForOperator)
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
  // the loss is confirmed (liveness.py `latch_runner_fault`).
  if (!reason_.has_value())
    SetReason(fault);
  if (setup_.fault_latch != nullptr && !latched_faults_.contains(&publisher))
    if (auto reference = setup_.fault_latch->LatchPublicationFault(std::string(fault.message())))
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

void RunOwner::Observed(const NodeAttempt &attempt, Object observation) {
  // v2_pure.py / v2_owner.py `_observe`: kept with the UTC time the read was
  // first seen; the same read again changes nothing.
  if (!setup_.utc)
    return;
  const NodeRecord *record = Node(attempt);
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
  if (operator_stop && assessment != nullptr && TextMember(*assessment, "recovery_class") == "none" &&
      TextMember(*assessment, "status") == "unavailable")
    return std::nullopt;  // a released ordinary Stop's stale row
  if (operator_stop) {
    offer.reason_code = record.hold->outcome.reason_code.value_or("");
    offer.message = record.hold->outcome.message.value_or("");
  } else {
    offer.reason_code = record.failure_hold->code();
    offer.message = record.failure_hold->message();
  }
  const Object policy = RecoveryPolicyOf(node);
  const bool intervention_allowed = True(&policy, "allow_intervention");
  const auto used = retry_counts_.find(node);
  const std::uint64_t retries_used = used != retry_counts_.end() ? used->second : 0U;
  const bool retry_available = RetryPermitted(node);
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
  // revision moves; the last 256 are kept; History gets the same event.
  AuditEvent event{control_revision_, std::move(facts)};
  if (setup_.history != nullptr)
    setup_.history->Audit(setup_.program_run_id, event);
  audit_.push_back(std::move(event));
  while (audit_.size() > 256U)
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
  const bool submit = record.request_type == link::L1Request::robot_submit ||
                      record.request_type == link::L1Request::gripper_submit;
  const bool pneumatic = record.request_type == link::L1Request::gripper_gripper_command;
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

bool RunOwner::StopHeld(const std::string &node) const {
  const auto leaf = setup_.leaves.find(node);
  return leaf != setup_.leaves.end() && leaf->second.stop_policy == StopPolicy::kHold &&
         scope_.held_nodes.contains(node) && !scope_.ready_nodes.contains(node);
}

bool RunOwner::PneumaticHeld(const std::string &node, const NodeRecord &record) const {
  // Contract §5.2 row 3, OD-447, OD-448: a pneumatic command a hold ended
  // (its result `interrupted`, the tree not yet past it: a halted tree
  // takes it at Execute) is held; the tree enters it again after Resume.
  return record.active && record.status == "running" && record.request_type == link::L1Request::gripper_gripper_command && !record.cancelled &&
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
    statuses.emplace(node, StopEnding(node, record)      ? std::string("stopping")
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
    case SelectionReason::kTerminalCleanupPending:
      return "terminal_cleanup_pending";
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
    if (!scope_.held_nodes.contains(node))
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
  std::string_view status = StopEnding(node, record)      ? std::string_view("stopping")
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
    if (shown_[slot] == shown)
      continue;
    running_shown_ -= shown_[slot] == Shown::kRunning ? 1U : 0U;
    running_shown_ += shown == Shown::kRunning ? 1U : 0U;
    shown_[slot] = shown;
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

const std::vector<LookAheadEntry> &RunOwner::LookAheadOf(const Slot slot) const {
  auto &entries = look_ahead_table_[slot];
  if (!entries.has_value())
    entries = LookAheadOfLeaf(*setup_.program, *ids_[slot]);
  return *entries;
}

namespace {

/// A bounded failure's details as today's JSON (StatusObject): null when
/// nothing remains.
[[nodiscard]] CanonicalValue DetailsValue(const BoundedFailureDetails &details) {
  if (details.empty())
    return CanonicalValue();
  Object out;
  for (std::size_t index = 0U; index < BoundedFailureDetails::kKeys.size(); ++index) {
    const std::string key(BoundedFailureDetails::kKeys[index]);
    if (const std::string *text = details.Text(index))
      out.emplace_back(key, CanonicalValue(*text));
    else if (const auto reference = details.Reference(); index == BoundedFailureDetails::kReference && reference)
      out.emplace_back(key, CanonicalValue(Object{{"component_id", Str(reference->component_id)},
                                                  {"signal_name", Str(reference->signal_name)}}));
    else if (const auto retryable = details.Retryable(); index == BoundedFailureDetails::kRetryable && retryable)
      out.emplace_back(key, CanonicalValue(*retryable));
  }
  return CanonicalValue(std::move(out));
}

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
      {"failure", CanonicalValue(Object{{"code", Str(row.code)}, {"message", Str(row.message)}})},
      {"terminal_facts", CanonicalValue(std::move(facts))},
      {"recovery_class", Str(link::EnumNameRecoveryClass(row.recovery_class))},
      {"operator_facing_run_revision", Count(run_revision)}});
}

/// JSON text's canonical length, quotes included (RFC 8785 escapes).
[[nodiscard]] std::size_t QuotedBytes(const std::string_view text) noexcept {
  std::size_t bytes = 2U;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\' || c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t')
      bytes += 2U;
    else if (byte < 0x20U)
      bytes += 6U;
    else
      bytes += 1U;
  }
  return bytes;
}

/// The text of key `key` in a typed details table (`arm`, described by
/// `table`): a text member, an enum member (its JSON name), a one-text
/// table member, or a `json_rest` text entry; empty view and false when none.
[[nodiscard]] bool DetailText(const flatbuffers::Table &arm, const sj::TableDesc &table, const std::string_view key,
                              std::string_view &text) {
  for (std::size_t f = 0U; f < table.count; ++f) {
    const sj::FieldDesc &field = table.fields[f];
    if ((field.flags & sj::kRest) != 0U) {
      const auto *rest =
          arm.GetPointer<const flatbuffers::Vector<flatbuffers::Offset<link::ExecutionErrorDetailEntry>> *>(
              field.voffset);
      if (rest != nullptr)
        for (const auto *entry : *rest)
          if (entry->key()->string_view() == key) {
            text = entry->value()->string_view();
            return true;
          }
      continue;
    }
    if (key != field.json || sj::IsVector(field))
      continue;
    switch (field.kind) {
      case sj::FieldKind::kString:
        if (const auto *value = arm.GetPointer<const flatbuffers::String *>(field.voffset)) {
          text = value->string_view();
          return true;
        }
        return false;
      case sj::FieldKind::kEnum: {
        if (!arm.CheckField(field.voffset) && (field.flags & sj::kOptionalScalar) != 0U)
          return false;
        const sj::EnumDesc &named = sj::EnumAt(field.ref);
        const auto value = static_cast<std::int64_t>(
            arm.GetField<std::uint8_t>(field.voffset, static_cast<std::uint8_t>(field.default_value)));
        for (std::size_t v = 0U; v < named.count; ++v)
          if (named.values[v].value == value) {
            text = named.values[v].json;
            return true;
          }
        return false;
      }
      case sj::FieldKind::kTable: {
        const sj::TableDesc &inner = sj::TableAt(field.ref);
        const auto *nested = arm.GetPointer<const flatbuffers::Table *>(field.voffset);
        if (nested == nullptr || !inner.bare || inner.count != 1U || inner.fields[0].kind != sj::FieldKind::kString)
          return false;
        if (const auto *value = nested->GetPointer<const flatbuffers::String *>(inner.fields[0].voffset)) {
          text = value->string_view();
          return true;
        }
        return false;
      }
      default:
        return false;
    }
  }
  return false;
}

/// The signal a failure's typed details name (the io_input_unavailable and
/// io_signal_* shapes, OD-498 (a) A6); null for every other shape.
[[nodiscard]] const link::SignalReference *SignalOf(const link::LinkError &error) noexcept {
  switch (error.details_type()) {
    case link::HistErrorDetails::io_input_unavailable:
      return error.details_as_io_input_unavailable()->reference();
    case link::HistErrorDetails::io_signal_unbound:
      return error.details_as_io_signal_unbound()->reference();
    case link::HistErrorDetails::io_signal_type_mismatch:
      return error.details_as_io_signal_type_mismatch()->reference();
    case link::HistErrorDetails::io_signal_direction_mismatch:
      return error.details_as_io_signal_direction_mismatch()->reference();
    case link::HistErrorDetails::io_signal_transition_unsupported:
      return error.details_as_io_signal_transition_unsupported()->reference();
    default:
      return nullptr;
  }
}

}  // namespace

void BoundedFailureDetails::Reserve() {
  for (auto &text : texts_)
    text.reserve(kTextBytes);
  signal_name_.reserve(kTextBytes);
}

bool BoundedFailureDetails::empty() const noexcept {
  return std::none_of(present_.begin(), present_.end(), [](const bool present) { return present; });
}

void BoundedFailureDetails::Keep(const std::size_t index, const std::string_view text, std::size_t &bytes) {
  // A text over 256 bytes is left out, never shortened; the whole stays
  // within 2,048 canonical bytes (failure_details.py 44-75).
  if (text.size() > kTextBytes)
    return;
  const std::size_t entry = (bytes > 2U ? 1U : 0U) + QuotedBytes(kKeys[index]) + 1U + QuotedBytes(text);
  if (bytes + entry > kCanonicalBytes)
    return;
  bytes += entry;
  texts_[index].assign(text);
  present_[index] = true;
}

void BoundedFailureDetails::Fill(const TypedError &error) {
  // failure_details.py `bounded_failure_details` (79-133) over the typed
  // details: only the registered keys, in their order; a text key the
  // shape's text (or enum) member; `reference` the shape's typed signal,
  // kept beside `reference_type` "signal" (failure_details.py 113-122);
  // `retryable` the owners' "true"/"false" (execution_error_details.yaml
  // common.retryable) as a bool. Allocates nothing once reserved.
  Clear();
  if (error.empty() || error.details_type() == link::HistErrorDetails::NONE)
    return;
  static const int details_union = sj::EnumIndex("HistErrorDetails");
  const sj::EnumDesc &arms = sj::EnumAt(details_union);
  const auto type = static_cast<std::int64_t>(error.details_type());
  int table = -1;
  for (std::size_t v = 0U; v < arms.count; ++v)
    if (arms.values[v].value == type)
      table = arms.values[v].table;
  const auto *arm = reinterpret_cast<const flatbuffers::Table *>(error.error().details());
  if (table < 0 || arm == nullptr)
    return;
  const sj::TableDesc &desc = sj::TableAt(table);
  std::size_t bytes = 2U;  // {}
  for (std::size_t index = 0U; index < kKeys.size(); ++index) {
    if (index == kReference) {
      std::string_view type;
      const link::SignalReference *signal = SignalOf(error.error());
      if (signal == nullptr || !DetailText(*arm, desc, kKeys[index - 1U], type) || type != "signal")
        continue;
      const std::string_view component = signal->component_id()->string_view();
      const std::string_view name = signal->signal_name()->string_view();
      const std::size_t entry = (bytes > 2U ? 1U : 0U) + QuotedBytes(kKeys[index]) + 1U + 2U +
                                QuotedBytes("component_id") + 1U + QuotedBytes(component) + 1U +
                                QuotedBytes("signal_name") + 1U + QuotedBytes(name);
      if (bytes + entry > kCanonicalBytes)
        continue;
      bytes += entry;
      texts_[index].assign(component);
      signal_name_.assign(name);
      present_[index] = true;
      continue;
    }
    std::string_view text;
    if (!DetailText(*arm, desc, kKeys[index], text))
      continue;
    if (index != kRetryable) {
      Keep(index, text, bytes);
      continue;
    }
    if (text != "true" && text != "false")
      continue;
    const std::size_t entry = (bytes > 2U ? 1U : 0U) + QuotedBytes(kKeys[index]) + 1U + text.size();
    if (bytes + entry > kCanonicalBytes)
      continue;
    bytes += entry;
    retryable_ = text == "true";
    present_[index] = true;
  }
}

void OperationFailureRow::Reserve() {
  // Owed (S0c): the identity capacity for `code` and the runtime
  // participant / resource capacities for the lists (computed at Apply).
  message.reserve(4096U);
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
        if (record == nullptr || record->attempt != seen.first || running_since_[record->slot] == kNotRunning)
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
  CanonicalValue reason_code;
  std::string message;
  CanonicalValue origin;
  CanonicalValue details;
  std::string failed_node;
  if (reason_.has_value() && state_ != RunState::kSucceeded) {
    reason_code = Str(reason_->code());
    message = reason_->message();
    origin = CanonicalValue(Object{{"kind", Str("program_runner")},
                                   {"node_instance_id", CanonicalValue()},
                                   {"owner_api", CanonicalValue()}});
    details = DetailsValue(reason_details_);
  } else {
    const std::pair<std::string, NodeFailure> *shown = nullptr;
    const BoundedFailureDetails *shown_details = nullptr;
    std::pair<std::string, NodeFailure> held;
    if (state_ == RunState::kFailed && last_failure_.has_value()) {
      shown = &*last_failure_;
      shown_details = &last_failure_details_;
    } else if (state_ == RunState::kInterventionRequired) {
      for (const auto &[node, record] : nodes_)
        if (record.failure_hold.has_value()) {
          held = {node, *record.failure_hold};
          shown = &held;
          shown_details = &record.failure_details;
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
      reason_code = Str(shown->second.code());
      message = shown->second.message();
      const auto leaf_it = setup_.leaves.find(shown->first);
      origin = NodeFailureOrigin(shown->first, leaf_it != setup_.leaves.end() ? &leaf_it->second : nullptr,
                                 shown->second);
      details = DetailsValue(*shown_details);
      failed_node = shown->first;
    }
  }
  // S2.7: each executing leaf's look-ahead (its table entry), sorted by
  // robot and branch (look_ahead.hpp WalkLookAhead).
  std::vector<const LookAheadEntry *> look_ahead;
  if (setup_.program != nullptr)
    for (const Slot slot : executing_)
      for (const auto &entry : LookAheadOf(slot))
        look_ahead.push_back(&entry);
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
    const Object error{{"code", reason_code.is_null() ? Str("program_tree_failed") : reason_code},
                       {"message", Str(message)}};
    Object failed{{"error", CanonicalValue(error)}};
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
  return {{"schema_version", Str("manyforge.program_run_status.v8")},
          {"owner_id", Str(kEngineOwnerId)},
          {"run_revision", Count(revision_)},
          {"state", Str(RunStateName(state_))},
          {"capture", CanonicalValue(setup_.capture)},
          {"tree_status", Str(tree)},
          {"node_status_revision", Count(node_status_revision_)},
          // W13, OD-470 (ao): moves with each committed value of the run.
          {"values_revision", Count(setup_.store != nullptr ? setup_.store->revision() : 0U)},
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
          {"look_ahead", CanonicalValue(LookAheadArray(look_ahead))},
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
  // The nodes in exactly one of the two sets, for the held and the ready
  // sets (both ordered by id).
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
