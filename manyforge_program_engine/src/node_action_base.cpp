#include "node_action_base.hpp"

#include "manyforge_program_engine/pose_math.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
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

NodeFailure Failure(const std::string_view code, std::string message, Object details) {
  return NodeFailure{std::string(code), std::move(message), std::move(details), {}};
}

NodeFailure PlainFailure(std::string feedback) {
  return Failure(codes::kProgramNodeFailed, std::move(feedback));
}

namespace {

/// Python's `repr` of a short text, as describe_owner_failure prints it.
[[nodiscard]] std::string Repr(const std::string &text) {
  const char quote = text.find('\'') != std::string::npos && text.find('"') == std::string::npos ? '"' : '\'';
  std::string out(1U, quote);
  for (const char c : text) {
    if (c == '\\' || c == quote)
      out.push_back('\\');
    out.push_back(c);
  }
  out.push_back(quote);
  return out;
}

[[nodiscard]] std::string Head(const std::string &text, const std::size_t limit) {
  return text.size() > limit ? text.substr(0U, limit) : text;
}

}  // namespace

std::string DescribeOwnerFailure(const std::string &message, const Object &details) {
  // orchestration_ports.py `describe_owner_failure`: the structured cause
  // (`reason`) and a failed reference named once in the human message,
  // bounded as production_ports.py `_owner_failure_message` bounds it.
  std::vector<std::string> notes;
  const std::string reason = TextOf(Find(details, "reason"));
  if (!reason.empty() && message.find(reason) == std::string::npos)
    notes.push_back(Head(reason, 256U));
  const std::string reference_type = TextOf(Find(details, "reference_type"));
  if (!reference_type.empty()) {
    std::string reference = Head(reference_type, 64U);
    if (const std::string id = TextOf(Find(details, "reference_id")); !id.empty())
      reference += " " + Repr(Head(id, 256U));
    if (const CanonicalValue *direct = Find(details, "reference"); direct != nullptr && direct->is_object()) {
      std::vector<std::string> values;
      for (const char *key : {"component_id", "command_target_id", "signal_name", "frame_id", "collision_body_id"}) {
        const std::string value = TextOf(direct->find_object_member(key));
        if (!value.empty() && value.size() <= (std::string_view(key) == "signal_name" ? 512U : 128U))
          values.push_back(std::string(key) + "=" + Repr(value));
      }
      for (std::size_t i = 0U; i < values.size(); ++i)
        reference += (i == 0U ? " " : ", ") + values[i];
    }
    if (const std::string component = TextOf(Find(details, "component_id")); !component.empty())
      reference += " of component " + Repr(Head(component, 256U));
    notes.push_back("reference " + reference);
  }
  std::string described = message;
  if (!notes.empty()) {
    described += " (";
    for (std::size_t i = 0U; i < notes.size(); ++i)
      described += (i == 0U ? "" : "; ") + notes[i];
    described += ")";
  }
  return Head(described, 1024U);
}

NodeFailure RefusalOf(const el::LinkError &error) {
  // A refused request whose input script's START was acknowledged names it
  // (`mock_simulation`): the run owner's History record, not the failure's.
  Object details = error.details;
  std::erase_if(details, [](const auto &member) { return member.first == "mock_simulation"; });
  return NodeFailure{error.code, DescribeOwnerFailure(error.message, details), std::move(details), error.producer};
}

NodeFailure InterruptedReason(const Object *value, std::string message, const Object *assessment_fact) {
  if (value == nullptr)
    return Failure(codes::kNodeRequestInterrupted, std::move(message));
  if (const auto snapshot = OperationSnapshotFromFacts(0U, assessment_fact, value);
      snapshot.has_value() && snapshot->state == OperationState::kInterrupted) {
    Object details = snapshot->details.value_or(Object{});
    if (snapshot->stop_event_id.has_value() && *snapshot->stop_event_id > 0)
      details.emplace_back("stop_event_id", IntegerValue(*snapshot->stop_event_id));
    if (snapshot->authored_failure_policy.has_value())
      details.emplace_back("authored_failure_policy", Str(*snapshot->authored_failure_policy));
    if (snapshot->authored_failure_policy_parameter.has_value())
      details.emplace_back("authored_failure_policy_parameter", Str(*snapshot->authored_failure_policy_parameter));
    return Failure(snapshot->reason_code, snapshot->message, std::move(details));
  }
  if (const CanonicalValue *error = Find(*value, "terminal_error"); error != nullptr && error->is_object()) {
    const std::string code = TextOf(error->find_object_member("code"));
    if (!code.empty()) {
      Object details;
      if (const CanonicalValue *d = error->find_object_member("details"); d != nullptr && d->is_object())
        details = d->as_object();
      return Failure(code, TextOf(error->find_object_member("message")), std::move(details));
    }
  }
  return Failure(codes::kNodeRequestInterrupted, std::move(message));
}

Object Element(const std::string_view kind) { return {{"kind", Str(kind)}}; }

Object TargetElement(const std::string_view kind, const TargetBinding &target) {
  return {{"kind", Str(kind)},
          {"component_id", Str(target.component_id)},
          {"command_target_id", Str(target.command_target_id)}};
}

Object IoElement(const std::string_view component_id) {
  return {{"kind", Str("io")}, {"component_id", Str(component_id)}};
}

std::variant<CanonicalValue, std::string> WirePose(const CanonicalValue &pose) {
  auto parts = StoredPoseParts(pose);
  if (auto *error = std::get_if<std::string>(&parts))
    return *error;
  const auto &[p, q] = std::get<PoseParts>(parts);
  return Obj({{"position_m", Obj({{"x_m", Num(p[0])}, {"y_m", Num(p[1])}, {"z_m", Num(p[2])}})},
              {"orientation",
               Obj({{"x", Num(q[0])}, {"y", Num(q[1])}, {"z", Num(q[2])}, {"w", Num(q[3])}})}});
}

bool HeldBeforeAdmission(const std::string_view code) noexcept {
  return code == codes::kProgramNodeStopFenceActive || code == codes::kProgramRunStopFenceActive ||
         code == codes::kSimulationNotPlaying;
}

NodeFailure HeldRefusal(const el::LinkError &error) {
  NodeFailure failure = RefusalOf(error);
  std::erase_if(failure.details, [](const auto &member) { return member.first == "projection_status"; });
  for (auto &[name, value] : failure.details) {
    if (name != "hold_revision" || !value.is_string())
      continue;
    const std::string &text = value.as_string();
    std::uint64_t revision = 0U;
    if (!text.empty() &&
        std::from_chars(text.data(), text.data() + text.size(), revision).ptr == text.data() + text.size())
      value = Count(revision);
  }
  return failure;
}

// --- ActionBase ---

ActionBase::ActionBase(NodeActionFactory::Shared &shared, const LeafCapture &capture,
                       NodeCarry &carry, const E4Class e4)
    : shared_(shared), capture_(capture), carry_(carry), e4_(e4) {}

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
  auto resolved = ResolveAttemptInputs(store(), *services().rules, capture_.inputs);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return LeafStep::Failed(std::move(*failure));
  inputs_ = std::move(std::get<AttemptInputs>(resolved));
  return Begin(context);
}

LeafStep ActionBase::Resume(LeafContext &context, const RunEvent &event) {
  if (const auto *frame = std::get_if<LinkFrame>(&event)) {
    const auto named = NamedRequestId(frame->frame);
    const auto names = [&](const std::optional<RequestRef> &ref) {
      return ref.has_value() && named.has_value() && ref->link == frame->link &&
             ref->request_id == *named;
    };
    if (names(frame_request_)) {
      if (const auto *result = std::get_if<el::Result>(&frame->frame))
        return OnFrameResult(*result);
      return LeafStep::Running(Wait::ForRequest(*frame_request_));
    }
    if (names(cancel_)) {
      if (const auto *result = std::get_if<el::Result>(&frame->frame)) {
        cancel_.reset();
        if (!result->ok()) {
          // E4: a refused cancellation is a failure (spec 410 §5).
          NodeFailure failure = RefusalOf(std::get<el::LinkError>(result->outcome));
          failure.details.emplace_back("cancel_refusal", Str(failure.code));
          failure.code = std::string(codes::kOwnerCancellationFailed);
          return LeafStep::Failed(std::move(failure));
        }
      }
      return Waiting();
    }
    if (names(request_)) {
      if (const auto *accepted = std::get_if<el::Accepted>(&frame->frame)) {
        accepted_ = accepted->value;
        OnAccepted(context);
        return Waiting();
      }
      if (const auto *fact = std::get_if<el::Fact>(&frame->frame)) {
        facts_[fact->fact] = fact->value;
        return OnRequestFact(context, *fact);
      }
      return OnResult(context, std::get<el::Result>(frame->frame));
    }
    return OnOther(context, event);
  }
  if (const auto *lost = std::get_if<LinkLost>(&event)) {
    // OD-405: the request without its result is `unknown`, never re-sent.
    const std::string code = lost->closed != nullptr ? std::string(lost->closed->code)
                                                     : std::string(LinkConnectionLostCode(lost->link));
    if (frame_request_.has_value() && frame_request_->link == lost->link) {
      std::vector<PublicationFrame> to_send;
      if (ValuePublisher *publisher = store().publisher();
          publisher != nullptr && write_.has_value() && write_->frame.has_value())
        static_cast<void>(publisher->OnUnknown(*write_->frame, code, to_send));
      for (auto &frame : to_send)
        if (services().frames != nullptr && store().publisher() != nullptr)
          services().frames->SendFrame(*store().publisher(), std::move(frame));
    } else if (!(request_.has_value() && request_->link == lost->link)) {
      return OnOther(context, event);
    }
    // The runner's raised request (`a_raised_request_fails_as_before`): the
    // owner request failed, its outcome unknown; the link's code is the
    // reason (typed end to end).
    return LeafStep::Failed(Failure(LostRequestCode(), "the connection closed before the request's result",
                                    {{"outcome", Str("unknown")}, {"reason", Str(code)}}));
  }
  return OnOther(context, event);
}

EndResult ActionBase::End(LeafContext &context) {
  ending_ = true;
  // A publication frame was sent: it completes by itself (E4, C).
  if (frame_request_.has_value())
    return EndResult::Ending(Wait::ForRequest(*frame_request_));
  return OnEnd(context);
}

LeafStep ActionBase::OnRequestFact(LeafContext &, const el::Fact &) { return Waiting(); }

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

const CanonicalValue *ActionBase::Param(const std::string_view id) const {
  return Find(inputs_.parameters, id);
}

const CanonicalValue *ActionBase::Read(const std::string_view parameter) const {
  const auto found = inputs_.blackboard.find(parameter);
  return found == inputs_.blackboard.end() ? nullptr : &found->second;
}

LeafStep ActionBase::SendAndWait(LeafContext &context, const LinkId link, Object element,
                                 std::string command, Object members,
                                 const bool facts_follow_result) {
  OutgoingRequest outgoing{element, std::move(command), std::move(members), facts_follow_result};
  auto sent = context.Send(link, std::move(outgoing));
  if (auto *failure = std::get_if<NodeFailure>(&sent))
    return LeafStep::Failed(std::move(*failure));
  request_ = std::get<RequestRef>(sent);
  request_element_ = std::move(element);
  accepted_.reset();
  facts_.clear();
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
  // A kind with no request and no deadline waits on its own terms and never
  // calls Waiting; a command wait keeps the leaf addressable.
  return LeafStep::Running(wait.has_value() ? *wait : Wait::ForCommand());
}

void ActionBase::SetDeadline(const Nanoseconds program_time) { deadline_ = program_time; }

bool ActionBase::SendCancel(LeafContext &context) {
  if (!request_.has_value())
    return false;
  auto sent = context.Send(
      request_->link,
      OutgoingRequest{request_element_,
                      "cancel",
                      {{"target_request_id", Count(request_->request_id)}},
                      false});
  if (std::holds_alternative<NodeFailure>(sent))
    return false;
  cancel_ = std::get<RequestRef>(sent);
  return true;
}

bool ActionBase::SendOnElement(LeafContext &context, std::string command, Object members) {
  if (!request_.has_value())
    return false;
  auto sent = context.Send(request_->link,
                           OutgoingRequest{request_element_, std::move(command), std::move(members), false});
  return std::holds_alternative<RequestRef>(sent);
}

void ActionBase::AfterResult(LeafContext &context, const LinkId link, Object element,
                             std::string command, Object members) {
  if (services().after_result == nullptr)
    return;
  services().after_result->AfterResult(
      context.attempt(), link,
      OutgoingRequest{std::move(element), std::move(command), std::move(members), false});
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
  // result are one step once the host answered (D23). Today's members
  // (execution_host_commands.cpp:1395-1407, run_owner.cpp:2320,
  // cell_value_source.cpp:342): the frame is the command's `request`.
  OutgoingRequest frame_request = write_->frame->request;
  frame_request.members = {{"request", CanonicalValue(std::move(frame_request.members))}};
  auto sent = context.Send(LinkId::kExecutionHost, std::move(frame_request));
  if (auto *failure = std::get_if<NodeFailure>(&sent)) {
    store().Abandon(*write_);
    write_.reset();
    return LeafStep::Failed(std::move(*failure));
  }
  frame_request_ = std::get<RequestRef>(sent);
  return LeafStep::Running(Wait::ForRequest(*frame_request_));
}

LeafStep ActionBase::OnFrameResult(const el::Result &result) {
  frame_request_.reset();
  std::vector<PublicationFrame> to_send;
  if (ValuePublisher *publisher = store().publisher(); publisher != nullptr)
    static_cast<void>(publisher->OnResult(*write_->frame, result, to_send));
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

const Object *ActionBase::RequestFact(const std::string_view fact) const {
  const auto found = facts_.find(fact);
  return found == facts_.end() ? nullptr : &found->second;
}

void ActionBase::ForgetRequest() {
  request_.reset();
  cancel_.reset();
  accepted_.reset();
  facts_.clear();
}

std::string ActionBase::NodeKey(const KeyPhase phase, const std::uint8_t part) const {
  return ProgramKey(attempt_.program_run_id, attempt_.node_attempt_id,
                    static_cast<std::uint16_t>(phase), part)
      .value_or(std::string());
}

}  // namespace manyforge::program_engine
