#include "node_action_base.hpp"

#include "manyforge_program_engine/pose_math.hpp"

#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace manyforge::program_engine {

const CanonicalValue *Find(const Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name)
      return &value;
  return nullptr;
}

std::string TextOf(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? value->as_string() : std::string();
}

std::string_view TextView(const CanonicalValue *value) {
  return value != nullptr && value->is_string() ? std::string_view(value->as_string()) : std::string_view();
}

std::optional<double> NumberOf(const CanonicalValue *value) {
  if (value == nullptr || !value->is_number())
    return std::nullopt;
  return value->as_number();
}

std::optional<bool> BoolOf(const CanonicalValue *value) {
  if (value == nullptr || !value->is_bool())
    return std::nullopt;
  return value->as_bool();
}

NodeFailure Failure(const std::string_view code, const std::string_view message) {
  return TypedError::Plain(code, message);
}

NodeFailure PlainFailure(const std::string_view feedback) { return Failure(codes::kProgramNodeFailed, feedback); }

namespace {

namespace sj = link::schema_json;

[[nodiscard]] int LinkErrorTable() {
  static const int index = sj::TableIndex("LinkError");
  return index;
}

/// A LinkError from its JSON (cold: the failure path only), or nullopt when
/// the code's details shape cannot hold `json`'s details.
[[nodiscard]] std::optional<TypedError> ErrorOfJson(const CanonicalValue &json) {
  flatbuffers::FlatBufferBuilder builder;
  try {
    builder.Finish(flatbuffers::Offset<link::LinkError>(sj::FromCanonicalValue(builder, LinkErrorTable(), json).o));
  } catch (const sj::SchemaJsonError &) {
    return std::nullopt;
  }
  const std::string_view bytes(reinterpret_cast<const char *>(builder.GetBufferPointer()), builder.GetSize());
  return TypedError::Of(bytes, *flatbuffers::GetRoot<link::LinkError>(builder.GetBufferPointer()));
}

/// The cancel row of `element` (its request's element, l1.fbs `<element>_cancel`).
[[nodiscard]] link::L1Request CancelRowOf(const link::L1Request request) noexcept {
  const link::catalog::L1Row *row = link::catalog::L1RowOf(request);
  if (row == nullptr)
    return link::L1Request::NONE;
  for (const auto &candidate : link::catalog::kL1Rows)
    if (candidate.element == row->element && candidate.command == "cancel")
      return candidate.body;
  return link::L1Request::NONE;
}

}  // namespace

Object JsonObjectOf(const void *table, const std::string_view table_name) {
  const CanonicalValue json = sj::ToCanonicalValue(static_cast<const flatbuffers::Table *>(table),
                                                   sj::TableIndex(table_name));
  return json.is_object() ? json.as_object() : Object{};
}

namespace {

/// TerminalFailure's one JSON edge: `json` is the result's typed error (its
/// code, message, producer and details) as its JSON object.
NodeFailure TerminalFailureOfJson(Object json, const std::string_view code, const std::string_view message,
                                  const std::string_view producer) {
  std::erase_if(json, [](const auto &member) { return member.first == "producer"; });
  if (Find(json, "details") == nullptr)
    json.emplace_back("details", CanonicalValue(Object{}));
  json.emplace_back("producer", Str(producer));
  if (auto typed = ErrorOfJson(CanonicalValue(json)))
    return std::move(*typed);
  // A member the code's shape has no field for: every member kept as text in
  // the fallback arm (OD-491: nothing dropped).
  std::vector<std::string> texts;
  if (const CanonicalValue *details = Find(json, "details"); details != nullptr && details->is_object())
    for (const auto &[name, value] : details->as_object()) {
      texts.push_back(name);
      texts.push_back(value.is_string() ? value.as_string() : content_identity::canonical_json(value));
    }
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  members.reserve(texts.size() / 2U);
  for (std::size_t i = 0U; i + 1U < texts.size(); i += 2U)
    members.push_back(link::ExecutionErrorDetailEntryIn{texts[i], texts[i + 1U]});
  return TypedError::Plain(code, message, producer,
                           link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()});
}

template <class Error>
NodeFailure TerminalFailureOf(const Error *error, const std::string_view table, const std::string_view fallback) {
  if (error == nullptr || View(error->code()).empty())
    return TypedError::Plain(fallback, "the request failed", "owner");
  const std::string_view producer = View(error->producer()).empty() ? "owner" : View(error->producer());
  return TerminalFailureOfJson(JsonObjectOf(error, table), View(error->code()), View(error->message()), producer);
}

}  // namespace

NodeFailure TerminalFailure(const link::ExecutionError *error, const std::string_view fallback) {
  // The result's ExecutionError (OD-502 (67)), its details union
  // discriminated by `code`, read into the code's typed shape.
  return TerminalFailureOf(error, "ExecutionError", fallback);
}

namespace latch_bounds {

std::size_t RefusalFrameBytes(const link::catalog::RuntimeCapacities &capacities) noexcept {
  // A refusal is the result frame of its link with the typed LinkError (OD-405:
  // any of the three links a node's request or cancel uses).
  using engine_link::Link;
  return std::max({engine_link::TypedErrorMaxWireBytes(Link::kL1, capacities),
                   engine_link::TypedErrorMaxWireBytes(Link::kL2, capacities),
                   engine_link::TypedErrorMaxWireBytes(Link::kL3, capacities)});
}

std::size_t FrameResultBytes(const link::catalog::RuntimeCapacities &capacities) noexcept {
  // The host's answer to a published write: its reply in an L1 result frame,
  // or its refusal.
  namespace cat = link::catalog;
  const std::size_t reply = cat::kMinWireBytesL1Frame + cat::kMinWireBytesL1ResultFrame +
                            cat::kPublishProgramBbkeysReplyMaxWireBytes + link::Encoder::kFinishOverhead;
  return std::max(reply, RefusalFrameBytes(capacities));
}

}  // namespace latch_bounds

void KeepError(TypedCopy<link::ExecutionError> &into, const link::ExecutionError *error) {
  if (error == nullptr || !into.Set([error](link::Encoder &encoder) { return link::Copy(encoder, *error); }))
    into.Clear();
}

NodeFailure RefusalOf(const LinkFrame &frame) { return TypedError::Of(frame.message(), *frame.refusal()); }


NodeFailure Recoded(const NodeFailure &cause, const std::string_view code, const Object &extra) {
  CanonicalValue json = sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(&cause.error()),
                                             LinkErrorTable());
  Object error = json.as_object();
  Object details;
  for (auto &[name, value] : error) {
    if (name == "code")
      value = Str(code);
    else if (name == "details" && value.is_object())
      details = value.as_object();
  }
  for (const auto &[name, value] : extra) {
    std::erase_if(details, [&name](const auto &member) { return member.first == name; });
    details.emplace_back(name, value);
  }
  for (auto &[name, value] : error)
    if (name == "details")
      value = CanonicalValue(details);
  if (auto typed = ErrorOfJson(CanonicalValue(std::move(error))))
    return std::move(*typed);
  // A member the new code's shape has no field for: every member kept as
  // text in the fallback arm (OD-491: nothing dropped).
  std::vector<std::string> texts;
  for (const auto &[name, value] : details) {
    texts.push_back(name);
    texts.push_back(value.is_string() ? value.as_string() : content_identity::canonical_json(value));
  }
  std::vector<link::ExecutionErrorDetailEntryIn> members;
  members.reserve(texts.size() / 2U);
  for (std::size_t i = 0U; i + 1U < texts.size(); i += 2U)
    members.push_back(link::ExecutionErrorDetailEntryIn{texts[i], texts[i + 1U]});
  return TypedError::Plain(code, cause.message(), cause.producer(),
                           link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), members.size()});
}

NodeFailure LostFailure(const std::string_view code, const std::string_view reason, const link::LinkError *cause) {
  static constexpr std::string_view kMessage = "the connection closed before the request's result";
  static constexpr std::string_view kUnknown = "unknown";
  // C18: the peer's typed error (the link's error frame) as the cause.
  std::array<link::ExecutionErrorDetailEntryIn, 4U> members{
      link::ExecutionErrorDetailEntryIn{"outcome", kUnknown}, link::ExecutionErrorDetailEntryIn{"reason", reason}, {}, {}};
  std::size_t count = 2U;
  if (cause != nullptr) {
    members[count++] = link::ExecutionErrorDetailEntryIn{"cause_code", cause->code()->string_view()};
    members[count++] = link::ExecutionErrorDetailEntryIn{"cause_producer", cause->producer()->string_view()};
  }
  const link::Seq<link::ExecutionErrorDetailEntryIn> causes{members.data() + 2U, count - 2U};
  if (code == codes::kSceneProgramRequestFailed) {
    link::HistErrorDetailsSceneProgramRequestFailedIn details;
    details.outcome = link::HistErrorDetailsSceneProgramRequestFailedOutcome::unknown;
    details.reason = reason;
    return TypedError::Encode(code, kMessage, details);
  }
  if (code == codes::kPoseSourceApplyFailed) {
    link::HistErrorDetailsPoseSourceApplyFailedIn details;
    details.outcome = link::HistErrorDetailsSceneProgramRequestFailedOutcome::unknown;
    details.reason = reason;
    return TypedError::Encode(code, kMessage, details);
  }
  if (code == codes::kActiveTcpResetFailed) {
    link::HistErrorDetailsActiveTcpResetFailedIn details;
    details.outcome = kUnknown;
    details.reason = reason;
    if (cause != nullptr)
      details.rest_members = causes;
    return TypedError::Encode(code, kMessage, details);
  }
  if (code == codes::kOwnerRequestFailed) {
    link::HistErrorDetailsOwnerRequestFailedIn details;
    details.outcome = kUnknown;
    details.reason = reason;
    if (cause != nullptr)
      details.rest_members = causes;
    return TypedError::Encode(code, kMessage, details);
  }
  // A kind's own code without a shape: the fallback arm, both members as text.
  return TypedError::Plain(code, kMessage, {}, link::Seq<link::ExecutionErrorDetailEntryIn>{members.data(), count});
}

bool HeldBeforeAdmission(const std::string_view code) noexcept {
  return code == codes::kProgramNodeStopFenceActive || code == codes::kProgramRunStopFenceActive ||
         code == codes::kSimulationNotPlaying;
}


// --- ActionBase ---

ActionBase::ActionBase(NodeActionFactory::Shared &shared, const LeafCapture &capture, NodeCarry &carry,
                       LeafLatches &latches, const E4Class e4)
    : shared_(shared), capture_(capture), carry_(carry), latches_(latches), e4_(e4) {}

ActionBase::~ActionBase() {
  // A result write that never reached its result (the node ended before its
  // request was sent, or its attempt ended): forgotten (S2.2 Abandon).
  if (write_.has_value())
    store().Abandon(*write_);
}

LeafStep ActionBase::Enter(LeafContext &context) {
  attempt_ = context.attempt();
  entered_at_ = context.ProgramNow();
  held_at_entry_ = services().held != nullptr
                       ? services().held->HeldNanoseconds(capture_.hold_scope)
                       : 0;
  // The branch's latches are this attempt's from now (D4 b: one pending
  // leaf per branch).
  latches_.request_refusal.clear();
  latches_.cancel_refusal.clear();
  latches_.frame_result.Clear();
  latches_.result_failure.Clear();
  if (latches_.judged != nullptr)
    latches_.judged->Clear();
  latches_.result_error.Clear();
  latches_.selected_nodes.clear();
  auto resolved = ResolveAttemptInputs(store(), *services().rules, capture_.inputs);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return LeafStep::Failed(std::move(*failure));
  inputs_ = std::move(std::get<AttemptInputs>(resolved));
  return Begin(context);
}

LeafStep ActionBase::OnJudged(LeafContext &, bool) { return Unchanged(); }

std::size_t ActionBase::RequestFactIndex(const link::L1Fact fact) noexcept {
  switch (fact) {
    case link::L1Fact::watch_matched:
      return 0U;
    case link::L1Fact::operation_assessment:
      return 1U;
    default:
      break;
  }
  return 2U;  // job
}

bool ActionBase::Names(const std::optional<RequestRef> &ref, const LinkFrame &frame) const noexcept {
  if (!ref.has_value() || ref->link != frame.link())
    return false;
  const auto named = frame.request_id();
  return named.has_value() && *named == ref->request_id;
}

bool ActionBase::AnyJudged() const noexcept {
  const auto any = [](const auto &slots) {
    return std::any_of(slots.begin(), slots.end(), [](const auto &slot) { return slot.has_value(); });
  };
  return any(judged_) || any(judged_facts_[0]) || any(judged_facts_[1]) || any(decided_);
}

void ActionBase::ClearJudged() noexcept {
  for (auto &kept : judged_)
    kept.reset();
  for (auto &side : judged_facts_)
    for (auto &kept : side)
      kept.reset();
  for (auto &kept : decided_)
    kept.reset();
}

bool ActionBase::Judge(LeafContext &context, const RunEvent &event) { return Absorb(context, event, nullptr); }

bool ActionBase::JudgeOwned(LeafContext &context, RunEvent &&event) { return Absorb(context, event, &event); }

bool ActionBase::Absorb(LeafContext &context, const RunEvent &event, RunEvent *owned) {
  if (const auto *frame = std::get_if<LinkFrame>(&event))
    return AbsorbFrame(context, *frame, event);
  // An event without views: kept by move when the leaf alone receives it,
  // else by copy (a lost link: its link and a shared pointer).
  const auto keep = [&](std::optional<Kept> &slot) {
    slot.emplace(Kept{++judged_order_, false, link::L1Fact::NONE, FactSlot::kBeforeResult,
                      owned != nullptr ? std::optional<RunEvent>(std::move(*owned)) : std::optional<RunEvent>(event)});
    return true;
  };
  if (const auto *lost = std::get_if<LinkLost>(&event)) {
    if (frame_request_.has_value() && frame_request_->link == lost->link)
      return keep(judged_[kSlotLostFrameLink]);
    if (request_.has_value() && request_->link == lost->link)
      return keep(judged_[kSlotLostRequestLink]);
  }
  const Judgement judgement = JudgeOther(context, event);
  switch (judgement) {
    case Judgement::kNothing:
      return AnyJudged();
    case Judgement::kMark:
    case Judgement::kDecidedMark:
    case Judgement::kDecided: {
      const bool decided = judgement != Judgement::kMark;
      std::optional<Kept> &slot =
          decided ? decided_[decided_[0].has_value() ? 1U : 0U] : judged_[kSlotMark];
      slot.emplace(Kept{++judged_order_, true, link::L1Fact::NONE, FactSlot::kBeforeResult, std::nullopt});
      return true;
    }
    case Judgement::kKeep:
      break;
  }
  if (std::holds_alternative<DeadlineReached>(event))
    return keep(judged_[kSlotDeadline]);
  if (std::holds_alternative<Command>(event))
    return keep(judged_[kSlotCommand]);
  if (std::holds_alternative<ValueMet>(event))
    return keep(judged_[kSlotValue]);
  return keep(judged_[kSlotLostRequestLink]);  // a lost link none of the leaf's requests used: OnOther
}

bool ActionBase::AbsorbFrame(LeafContext &context, const LinkFrame &frame, const RunEvent &event) {
  const auto order = [&](std::optional<Kept> &slot, const link::L1Fact fact = link::L1Fact::NONE,
                         const FactSlot fact_slot = FactSlot::kBeforeResult) {
    slot.emplace(Kept{++judged_order_, false, fact, fact_slot, std::nullopt});
    return true;
  };
  if (Names(frame_request_, frame)) {
    // Its `accepted` and facts change nothing; its result is read whole by
    // the publisher (OnFrameResult).
    if (!frame.is_result())
      return AnyJudged();
    // OD-510 (2): a result past the run's declared capacities closed the
    // link at its admission (EventLoop::Admit), so an admitted one fits.
    if (const link::L1ResultFrame *result = frame.l1_result(); result == nullptr || !latches_.frame_result.SetCopy(*result))
      latches_.frame_result.Clear();
    return order(judged_[kSlotFrameResult]);
  }
  if (Names(cancel_, frame)) {
    if (!frame.is_result())
      return AnyJudged();
    if (frame.refusal() != nullptr)
      latches_.cancel_refusal.SetOf(frame.message(), *frame.refusal());
    else
      latches_.cancel_refusal.clear();
    return order(judged_[kSlotCancelResult]);
  }
  if (Names(request_, frame)) {
    if (frame.is_accepted()) {
      LatchAccepted(frame);
      return order(judged_[kSlotAccepted]);
    }
    if (frame.is_result()) {
      if (frame.refusal() != nullptr) {
        latches_.request_refusal.SetOf(frame.message(), *frame.refusal());
      } else {
        latches_.request_refusal.clear();
        LatchResult(context, frame);
      }
      return order(judged_[kSlotResult]);
    }
    // A fact naming the request.
    const link::L1Fact fact = frame.l1_fact_type();
    const Judgement judgement = JudgeRequestFact(context, frame);
    switch (judgement) {
      case Judgement::kNothing:
        return AnyJudged();
      case Judgement::kMark:
        return order(judged_[kSlotMark]) && (judged_[kSlotMark]->mark = true);
      case Judgement::kDecidedMark: {
        auto &slot = decided_[decided_[0].has_value() ? 1U : 0U];
        order(slot);
        slot->mark = true;
        return true;
      }
      case Judgement::kDecided: {
        const std::size_t index = decided_[0].has_value() ? 1U : 0U;
        const FactSlot fact_slot = index == 0U ? FactSlot::kDecided0 : FactSlot::kDecided1;
        LatchRequestFact(frame, fact_slot);
        return order(decided_[index], fact, fact_slot);
      }
      case Judgement::kKeep:
        break;
    }
    const std::size_t side = judged_[kSlotResult].has_value() ? 1U : 0U;
    const FactSlot fact_slot = side == 0U ? FactSlot::kBeforeResult : FactSlot::kAfterResult;
    LatchRequestFact(frame, fact_slot);
    return order(judged_facts_[side][RequestFactIndex(fact)], fact, fact_slot);
  }
  // A result or `accepted` of none of the leaf's requests changes nothing;
  // a declared subject's fact is the kind's to judge (its view is never kept).
  if (!frame.is_fact())
    return AnyJudged();
  switch (JudgeOther(context, event)) {
    case Judgement::kMark:
      return order(judged_[kSlotMark]) && (judged_[kSlotMark]->mark = true);
    case Judgement::kDecided:
    case Judgement::kDecidedMark: {
      auto &slot = decided_[decided_[0].has_value() ? 1U : 0U];
      order(slot);
      slot->mark = true;
      return true;
    }
    case Judgement::kKeep:
    case Judgement::kNothing:
      break;
  }
  return AnyJudged();
}

LeafStep ActionBase::Act(LeafContext &context) {
  // What was judged, in the order judged, each as one resume took it; a
  // result ends the attempt and drops the rest (as its routes would).
  std::optional<LeafStep> step;
  for (;;) {
    std::uint64_t earliest = std::numeric_limits<std::uint64_t>::max();
    std::optional<Kept> *next = nullptr;
    std::size_t slot = kSlots;
    bool decided = false;
    const auto consider = [&](std::optional<Kept> &kept, const std::size_t index, const bool is_decided) {
      if (kept.has_value() && kept->order < earliest) {
        earliest = kept->order;
        next = &kept;
        slot = index;
        decided = is_decided;
      }
    };
    for (std::size_t index = 0U; index < judged_.size(); ++index)
      consider(judged_[index], index, false);
    for (auto &side : judged_facts_)
      for (auto &kept : side)
        consider(kept, kSlots, false);
    for (auto &kept : decided_)
      consider(kept, kSlots, true);
    if (next == nullptr)
      break;
    Kept kept = std::move(**next);
    next->reset();
    step = Take(context, slot, kept, decided);
    if (!step->running()) {
      ClearJudged();
      return std::move(*step);
    }
  }
  return step.has_value() ? std::move(*step) : Unchanged();
}

LeafStep ActionBase::Take(LeafContext &context, const std::size_t slot, Kept &kept, const bool decided) {
  if (kept.mark)
    return OnJudged(context, decided);
  if (kept.fact != link::L1Fact::NONE)
    return OnRequestFact(context, kept.fact, kept.slot);
  switch (slot) {
    case kSlotFrameResult:
      return OnFrameResult();
    case kSlotCancelResult: {
      cancel_.reset();
      if (!latches_.cancel_refusal.empty()) {
        // E4: a refused cancellation is a failure (spec 410 §5): the
        // refusal's details kept, its code as `cancel_refusal`.
        return LeafStep::Failed(Recoded(RefusalOf(latches_.cancel_refusal), codes::kOwnerCancellationFailed,
                                        {{"cancel_refusal", Str(latches_.cancel_refusal.code())}}));
      }
      return Waiting();
    }
    case kSlotAccepted:
      accepted_ = true;
      OnAccepted(context);
      return Waiting();
    case kSlotResult:
      return OnResult(context);
    default:
      break;
  }
  const RunEvent &event = *kept.event;
  if (const auto *lost = std::get_if<LinkLost>(&event))
    return OnLost(context, *lost);
  return OnOther(context, event);
}

LeafStep ActionBase::OnLost(LeafContext &context, const LinkLost &lost) {
  // OD-405: the request without its result is `unknown`, never re-sent.
  const std::string code = lost.closed != nullptr ? std::string(lost.closed->code)
                                                  : std::string(LinkConnectionLostCode(lost.link));
  if (frame_request_.has_value() && frame_request_->link == lost.link) {
    std::vector<PublicationFrame> to_send;
    if (ValuePublisher *publisher = store().publisher();
        publisher != nullptr && write_.has_value() && write_->frame.has_value())
      static_cast<void>(publisher->OnUnknown(*write_->frame, code, to_send));
    for (auto &frame : to_send)
      if (services().frames != nullptr && store().publisher() != nullptr)
        services().frames->SendFrame(*store().publisher(), std::move(frame));
  } else if (!(request_.has_value() && request_->link == lost.link)) {
    return OnOther(context, RunEvent(lost));
  }
  // The runner's raised request (`a_raised_request_fails_as_before`): the
  // owner request failed, its outcome unknown; the link's code is the
  // reason (typed end to end).
  return LeafStep::Failed(LostFailure(LostRequestCode(), code, lost.error()));
}

EndResult ActionBase::End(LeafContext &context) {
  ending_ = true;
  // A publication frame was sent: it completes by itself (E4, C).
  if (frame_request_.has_value())
    return EndResult::Ending(Wait::ForRequest(*frame_request_));
  return OnEnd(context);
}

LeafStep ActionBase::OnRequestFact(LeafContext &, link::L1Fact, FactSlot) { return Waiting(); }

LeafStep ActionBase::OnOther(LeafContext &, const RunEvent &) {
  // An event for nothing this kind waits on: keep waiting as declared.
  return Waiting();
}

EndResult ActionBase::OnEnd(LeafContext &context) {
  if (!request_.has_value())
    return EndResult::Ended();
  switch (e4_) {
    case E4Class::kEngineLocal:
      return EndResult::Ended();
    case E4Class::kCompletesByItself:
      // Sent: it completes, and its real result and keys are recorded.
      ClearDeadline();
      return EndResult::Ending(Wait::ForRequest(*request_));
    case E4Class::kOpensSomething:
      break;
  }
  ClearDeadline();
  if (!SendCancel(context))
    return EndResult::Ending(Wait::ForRequest(*request_));
  return EndResult::Ending(Wait::ForRequest(*request_).Or(Wait::ForRequest(*cancel_)));
}

std::optional<PendingEffect> ActionBase::Pending() const {
  if (!AnyJudged())
    return std::nullopt;
  // The base's own: a refused cancel, a refusal of the request, a lost link
  // of one of its requests (each the node's failure, or a held Start).
  if (judged_[kSlotCancelResult].has_value() && !latches_.cancel_refusal.empty()) {
    PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
    effect.code = codes::kOwnerCancellationFailed;
    return effect;
  }
  if (judged_[kSlotResult].has_value())
    if (const link::LinkError *error = refused()) {
      const std::string_view code = View(error->code());
      PendingEffect effect = HeldBeforeAdmission(code)
                                 ? Effect(PendingEffectKind::kResultReady, PendingOutcome::kNotStarted)
                                 : Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
      effect.code = code;
      return effect;
    }
  if (judged_[kSlotLostRequestLink].has_value() || judged_[kSlotLostFrameLink].has_value()) {
    PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
    effect.code = LostRequestCode();
    return effect;
  }
  return PendingOfKind();
}

PendingEffect ActionBase::Effect(const PendingEffectKind kind, const PendingOutcome outcome) const {
  PendingEffect effect;
  effect.node_attempt_id = attempt_.node_attempt_id;
  effect.kind = kind;
  effect.outcome = outcome;
  return effect;
}

const CanonicalValue *ActionBase::Read(const std::string_view parameter) const {
  const auto found = inputs_.blackboard.find(parameter);
  return found == inputs_.blackboard.end() ? nullptr : &found->second;
}

LeafStep ActionBase::SendAndWait(LeafContext &context, const OutgoingRequest &request) {
  auto sent = context.Send(request);
  if (auto *failure = std::get_if<NodeFailure>(&sent))
    return LeafStep::Failed(std::move(*failure));
  request_ = std::get<RequestRef>(sent);
  // Its element, for its cancel and its release (copied: the request's
  // storage is the sender's).
  request_type_ = link::L1Request::NONE;
  request_component_.clear();
  request_target_.clear();
  if (const auto *l1 = std::get_if<OutgoingRequest::L1>(&request.frame)) {
    request_type_ = l1->body.type;
    request_component_.assign(l1->element.component_id.value_or(std::string_view()));
    request_target_.assign(l1->element.command_target_id.value_or(std::string_view()));
  }
  accepted_ = false;
  return Waiting();
}

LeafStep ActionBase::Waiting() const {
  if (frame_request_.has_value())
    return LeafStep::Running(Wait::ForRequest(*frame_request_));
  std::optional<Wait> wait;
  if (request_.has_value())
    wait = Wait::ForRequest(*request_);
  if (cancel_.has_value())
    wait = wait.has_value() ? wait->Or(Wait::ForRequest(*cancel_)) : Wait::ForRequest(*cancel_);
  if (deadline_.has_value())
    wait = wait.has_value() ? wait->Or(Wait::Until(*deadline_)) : Wait::Until(*deadline_);
  if (also_fact_.has_value() && request_.has_value())
    wait = wait->Or(Wait::ForFact(*also_fact_));
  // A kind with no request and no deadline waits on its own terms and never
  // calls Waiting; a command wait keeps the leaf addressable.
  return LeafStep::Running(wait.has_value() ? *wait : Wait::ForCommand());
}

void ActionBase::SetDeadline(const Nanoseconds program_time) { deadline_ = program_time; }

bool ActionBase::SendCancel(LeafContext &context) {
  if (!request_.has_value())
    return false;
  link::CancelMembersIn members;
  members.target_request_id = request_->request_id;
  OutgoingRequest cancel;
  if (request_->link == LinkId::kModelReceiver) {
    link::ModelCancelCommandIn model;
    model.target_request_id = request_->request_id;
    cancel.frame = OutgoingRequest::L3{link::L3ElementIn{}, {link::L3Request::model_cancel, &model}};
    auto sent = context.Send(cancel);
    if (std::holds_alternative<NodeFailure>(sent))
      return false;
    cancel_ = std::get<RequestRef>(sent);
    return true;
  }
  const link::L1Request row = CancelRowOf(request_type_);
  if (row == link::L1Request::NONE)
    return false;
  link::ElementIn element;
  if (!request_component_.empty())
    element.component_id = request_component_;
  if (!request_target_.empty())
    element.command_target_id = request_target_;
  cancel.frame = OutgoingRequest::L1{element, {row, &members}};
  auto sent = context.Send(cancel);
  if (std::holds_alternative<NodeFailure>(sent))
    return false;
  cancel_ = std::get<RequestRef>(sent);
  return true;
}

bool ActionBase::SendOnElement(LeafContext &context, const OutgoingRequest &request) {
  if (!request_.has_value())
    return false;
  return std::holds_alternative<RequestRef>(context.Send(request));
}

void ActionBase::AfterResult(LeafContext &context, const OutgoingRequest &request) {
  if (services().after_result == nullptr)
    return;
  services().after_result->AfterResult(context.attempt(), request.link(), request);
}

LeafStep ActionBase::Finish(LeafContext &context, LeafStep step, std::vector<KeyWrite> writes) {
  if (writes.empty())
    return step;
  WriteOrigin origin;
  origin.value_source = "program_node";
  origin.program_run_id = attempt_.program_run_id;
  origin.node_instance_id = attempt_.node_instance_id;
  origin.node_attempt_id = attempt_.node_attempt_id;
  origin.node_id = std::string(node_id());
  auto prepared = store().PrepareResultWrite(std::move(writes), std::move(origin));
  if (auto *failure = std::get_if<NodeFailure>(&prepared))
    return LeafStep::Failed(std::move(*failure));
  write_ = std::move(std::get<PreparedWrite>(prepared));
  after_write_ = std::move(step);
  if (!write_->frame.has_value())
    return CommitWrite();
  // A host rule reads a key: published first; the store write and the
  // result are one step once the host answered (D23).
  auto sent = context.Send(shared_.publication.Build(*write_->frame));
  if (auto *failure = std::get_if<NodeFailure>(&sent)) {
    store().Abandon(*write_);
    write_.reset();
    return LeafStep::Failed(std::move(*failure));
  }
  frame_request_ = std::get<RequestRef>(sent);
  return LeafStep::Running(Wait::ForRequest(*frame_request_));
}

LeafStep ActionBase::OnFrameResult() {
  frame_request_.reset();
  std::vector<PublicationFrame> to_send;
  if (ValuePublisher *publisher = store().publisher(); publisher != nullptr)
    if (const link::L1ResultFrame *result = latches_.frame_result.get(); result != nullptr)
      static_cast<void>(publisher->OnResult(*write_->frame, *result, to_send));
  latches_.frame_result.Clear();
  for (auto &frame : to_send)
    if (services().frames != nullptr && store().publisher() != nullptr)
      services().frames->SendFrame(*store().publisher(), std::move(frame));
  // A refused or superseded frame still commits; the source's loss is the
  // publisher's fault (S2.2 §6, point 5).
  return CommitWrite();
}

LeafStep ActionBase::CommitWrite() {
  PreparedWrite write = std::move(*write_);
  write_.reset();
  if (auto failure = store().CommitAtResult(std::move(write)))
    return LeafStep::Failed(std::move(*failure));
  LeafStep step = std::move(*after_write_);
  after_write_.reset();
  return step;
}

Nanoseconds ActionBase::Elapsed(const LeafContext &context, const bool exclude_held) const {
  Nanoseconds elapsed = context.ProgramNow() - entered_at_;
  if (exclude_held && services().held != nullptr)
    elapsed -= services().held->HeldNanoseconds(capture_.hold_scope) - held_at_entry_;
  return std::max<Nanoseconds>(elapsed, 0);
}

bool ActionBase::TimeLimitReached(LeafContext &context, const Nanoseconds limit,
                                  const bool exclude_held) {
  const Nanoseconds elapsed = Elapsed(context, exclude_held);
  if (elapsed >= limit) {
    ClearDeadline();
    return true;
  }
  // Held time pushed the limit back: wait for the remainder.
  SetDeadline(context.ProgramNow() + (limit - elapsed));
  return false;
}

void ActionBase::DropWatchReports() {
  // OD-423 (0.4.1 run.cpp DropHaltReports): every fact and met value watch
  // judged and not acted on yet, and the kind's marks (each judged from
  // one); `accepted` frames, results, lost links, deadlines and commands
  // stay.
  const auto report = [](const std::optional<Kept> &kept) {
    if (!kept.has_value())
      return false;
    return kept->mark || kept->fact != link::L1Fact::NONE ||
           (kept->event.has_value() && std::holds_alternative<ValueMet>(*kept->event));
  };
  for (auto &kept : judged_)
    if (report(kept))
      kept.reset();
  for (auto &side : judged_facts_)
    for (auto &kept : side)
      kept.reset();
  for (auto &kept : decided_)
    if (report(kept))
      kept.reset();
}

void ActionBase::ForgetRequest() {
  request_.reset();
  cancel_.reset();
  accepted_ = false;
  request_type_ = link::L1Request::NONE;
}

std::string ActionBase::NodeKey(const KeyPhase phase, const std::uint8_t part) const {
  return ProgramKey(attempt_.program_run_id, attempt_.node_attempt_id,
                    static_cast<std::uint16_t>(phase), part)
      .value_or(std::string());
}

}  // namespace manyforge::program_engine
