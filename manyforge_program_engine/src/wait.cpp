#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/wait.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::program_engine {

// --- run_event.hpp ---

std::optional<LinkFrame> LinkFrame::Of(const LinkId link, const std::string_view verified) noexcept {
  switch (link) {
    case LinkId::kExecutionHost: {
      const auto *root = link::GetL1Frame(verified.data());
      if (const auto *frame = root->message_as_accepted())
        return LinkFrame(link, Kind::kAccepted, frame, verified);
      if (const auto *frame = root->message_as_result())
        return LinkFrame(link, Kind::kResult, frame, verified);
      if (const auto *frame = root->message_as_fact())
        return LinkFrame(link, Kind::kFact, frame, verified);
      return std::nullopt;
    }
    case LinkId::kManager: {
      const auto *root = link::GetL2Frame(verified.data());
      if (const auto *frame = root->message_as_result())
        return LinkFrame(link, Kind::kResult, frame, verified);
      if (const auto *frame = root->message_as_fact())
        return LinkFrame(link, Kind::kFact, frame, verified);
      return std::nullopt;
    }
    case LinkId::kModelReceiver:
      break;
  }
  if (const auto *frame = link::GetL3Frame(verified.data())->message_as_result())
    return LinkFrame(link, Kind::kResult, frame, verified);
  return std::nullopt;
}

const link::L1AcceptedFrame *LinkFrame::l1_accepted() const noexcept {
  return link_ == LinkId::kExecutionHost && kind_ == Kind::kAccepted
             ? static_cast<const link::L1AcceptedFrame *>(frame_)
             : nullptr;
}
const link::L1ResultFrame *LinkFrame::l1_result() const noexcept {
  return link_ == LinkId::kExecutionHost && kind_ == Kind::kResult ? static_cast<const link::L1ResultFrame *>(frame_)
                                                                    : nullptr;
}
const link::L1FactFrame *LinkFrame::l1_fact() const noexcept {
  return link_ == LinkId::kExecutionHost && kind_ == Kind::kFact ? static_cast<const link::L1FactFrame *>(frame_)
                                                                  : nullptr;
}
const link::L2ResultFrame *LinkFrame::l2_result() const noexcept {
  return link_ == LinkId::kManager && kind_ == Kind::kResult ? static_cast<const link::L2ResultFrame *>(frame_)
                                                              : nullptr;
}
const link::L2FactFrame *LinkFrame::l2_fact() const noexcept {
  return link_ == LinkId::kManager && kind_ == Kind::kFact ? static_cast<const link::L2FactFrame *>(frame_) : nullptr;
}
const link::L3ResultFrame *LinkFrame::l3_result() const noexcept {
  return link_ == LinkId::kModelReceiver && kind_ == Kind::kResult
             ? static_cast<const link::L3ResultFrame *>(frame_)
             : nullptr;
}

const link::LinkError *LinkFrame::refusal() const noexcept {
  if (const auto *frame = l1_result())
    return frame->error();
  if (const auto *frame = l2_result())
    return frame->error();
  if (const auto *frame = l3_result())
    return frame->error();
  return nullptr;
}

link::L1Fact LinkFrame::l1_fact_type() const noexcept {
  const auto *frame = l1_fact();
  return frame != nullptr ? frame->fact_type() : link::L1Fact::NONE;
}

std::optional<std::uint64_t> LinkFrame::request_id() const noexcept {
  if (const auto *frame = l1_accepted())
    return frame->request_id();
  if (const auto *frame = l1_result())
    return frame->request_id();
  if (const auto *frame = l2_result())
    return frame->request_id();
  if (const auto *frame = l3_result())
    return frame->request_id();
  if (const auto *frame = l1_fact()) {
    // The facts whose subject is a request (l1_values.fbs RequestSubject).
    if (const auto *fact = frame->fact_as_watch_matched())
      return fact->subject()->request_id();
    if (const auto *fact = frame->fact_as_operation_assessment())
      return fact->subject()->request_id();
    if (const auto *fact = frame->fact_as_blend_status())
      return fact->subject()->request_id();
    if (const auto *fact = frame->fact_as_blend_not_possible())
      return fact->subject()->request_id();
    if (const auto *fact = frame->fact_as_preparation_discarded())
      return fact->subject()->request_id();
    if (const auto *fact = frame->fact_as_job())
      return fact->subject()->request_id();
  }
  return std::nullopt;
}

std::optional<RunId> LinkFrame::run_id() const noexcept {
  const auto *frame = l1_fact();
  if (frame == nullptr)
    return std::nullopt;
  if (const auto *fact = frame->fact_as_run_scope())
    return fact->subject()->program_run_id();
  if (const auto *fact = frame->fact_as_value_source_ready()) {
    const auto run = fact->subject()->program_run_id();
    if (run.has_value())
      return *run;
  }
  return std::nullopt;
}

void KeptFact::Keep(const std::string_view message, const void *value, const std::uint8_t type) {
  // The value's place in its message is kept; the copy keeps the message's
  // alignment (FlatBuffers offsets are relative to the buffer's start).
  offset_ = static_cast<std::size_t>(static_cast<const char *>(value) - message.data());
  bytes_.assign(message.begin(), message.end());
  type_ = type;
  present_ = true;
}

// --- wait.hpp ---

namespace {

[[nodiscard]] constexpr std::uint64_t Mix(std::uint64_t value) noexcept {
  value ^= value >> 30U;
  value *= 0xbf58476d1ce4e5b9ULL;
  value ^= value >> 27U;
  value *= 0x94d049bb133111ebULL;
  value ^= value >> 31U;
  return value;
}

[[nodiscard]] std::uint64_t TextHash(const std::string_view text, std::uint64_t hash) noexcept {
  // FNV-1a.
  for (const char byte : text) {
    hash ^= static_cast<unsigned char>(byte);
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

}  // namespace

FactKey KeyOf(const SubjectView &subject) noexcept {
  constexpr std::uint64_t kBasis = 0xcbf29ce484222325ULL;
  std::uint64_t hash = Mix((static_cast<std::uint64_t>(subject.fact) << 8U) |
                           static_cast<std::uint64_t>(subject.system));
  hash = Mix(hash ^ TextHash(subject.first, kBasis));
  hash = Mix(hash ^ TextHash(subject.second, kBasis ^ 1U));
  if (subject.run.has_value())
    hash = Mix(hash ^ Mix(*subject.run ^ 0x5bd1e995ULL));
  FactKey key;
  key.hash_ = hash;
  return key;
}

std::optional<SubjectView> SubjectOf(const LinkFrame &arrived) noexcept {
  if (arrived.l2_fact() != nullptr)
    return SubjectView{};  // F17 scene_revision, subject {}
  const auto *frame = arrived.l1_fact();
  if (frame == nullptr)
    return std::nullopt;
  SubjectView subject;
  subject.fact = frame->fact_type();
  switch (subject.fact) {
    case link::L1Fact::run_scope:
      subject.run = frame->fact_as_run_scope()->subject()->program_run_id();
      return subject;
    case link::L1Fact::rule_state:
      subject.first = frame->fact_as_rule_state()->subject()->rule_id()->string_view();
      return subject;
    case link::L1Fact::system_value: {
      const auto *fact = frame->fact_as_system_value();
      subject.system = fact->subject_type();
      if (const auto *tcp = fact->subject_as_active_tcp()) {
        subject.first = tcp->target()->component_id()->string_view();
      } else if (const auto *lost = fact->subject_as_grasp_lost()) {
        subject.first = lost->target()->component_id()->string_view();
        subject.second = lost->target()->command_target_id()->string_view();
      } else if (const auto *anomaly = fact->subject_as_io_anomaly()) {
        subject.first = anomaly->target()->component_id()->string_view();
      }
      return subject;
    }
    case link::L1Fact::cell:
    case link::L1Fact::reset_position_capability:
      return subject;
    case link::L1Fact::gripper_status: {
      const auto *target = frame->fact_as_gripper_status()->subject();
      subject.first = target->component_id()->string_view();
      subject.second = target->command_target_id()->string_view();
      return subject;
    }
    case link::L1Fact::value_source_ready: {
      const auto run = frame->fact_as_value_source_ready()->subject()->program_run_id();
      if (run.has_value())
        subject.run = *run;
      return subject;
    }
    default:
      return std::nullopt;  // a request's fact, or stop_record
  }
}

namespace {

[[nodiscard]] FactKey Key(const link::L1Fact fact, const link::SystemValueSubject system = link::SystemValueSubject::NONE,
                          const std::string_view first = {}, const std::string_view second = {},
                          const std::optional<RunId> run = std::nullopt) noexcept {
  SubjectView subject;
  subject.fact = fact;
  subject.system = system;
  subject.first = first;
  subject.second = second;
  subject.run = run;
  return KeyOf(subject);
}

}  // namespace

FactKey CellFactKey() noexcept { return Key(link::L1Fact::cell); }
FactKey ResetPositionCapabilityFactKey() noexcept { return Key(link::L1Fact::reset_position_capability); }
FactKey SceneRevisionFactKey() noexcept { return Key(link::L1Fact::NONE); }
FactKey RunScopeFactKey(const RunId run) noexcept {
  return Key(link::L1Fact::run_scope, link::SystemValueSubject::NONE, {}, {}, run);
}
FactKey ValueSourceReadyFactKey(const std::optional<RunId> run) noexcept {
  return Key(link::L1Fact::value_source_ready, link::SystemValueSubject::NONE, {}, {}, run);
}
FactKey RuleStateFactKey(const std::string_view rule_id) noexcept {
  return Key(link::L1Fact::rule_state, link::SystemValueSubject::NONE, rule_id);
}
FactKey ActiveTcpFactKey(const std::string_view component_id) noexcept {
  return Key(link::L1Fact::system_value, link::SystemValueSubject::active_tcp, component_id);
}
FactKey IoAnomalyFactKey(const std::string_view component_id) noexcept {
  return Key(link::L1Fact::system_value, link::SystemValueSubject::io_anomaly, component_id);
}
FactKey GraspLostFactKey(const std::string_view component_id, const std::string_view command_target_id) noexcept {
  return Key(link::L1Fact::system_value, link::SystemValueSubject::grasp_lost, component_id, command_target_id);
}
FactKey GripperStatusFactKey(const std::string_view component_id, const std::string_view command_target_id) noexcept {
  return Key(link::L1Fact::gripper_status, link::SystemValueSubject::NONE, component_id, command_target_id);
}

Wait Wait::ForRequest(const RequestRef request) {
  Wait wait;
  wait.requests_.Add(request);
  return wait;
}

Wait Wait::ForFact(FactKey key) {
  Wait wait;
  wait.facts_.Add(key);
  return wait;
}

Wait Wait::ForCommand() {
  Wait wait;
  wait.command_ = true;
  return wait;
}

Wait Wait::Until(const Nanoseconds program_time) {
  Wait wait;
  wait.deadline_ = program_time;
  return wait;
}

Wait Wait::ForValue(const std::uint64_t watch_id) {
  Wait wait;
  wait.values_.Add(watch_id);
  return wait;
}

Wait Wait::Or(const Wait &other) const {
  Wait both = *this;
  for (const auto &request : other.requests_)
    both.requests_.Add(request);
  for (const auto &fact : other.facts_)
    both.facts_.Add(fact);
  for (const auto watch : other.values_)
    both.values_.Add(watch);
  both.command_ = both.command_ || other.command_;
  if (other.deadline_.has_value())
    both.deadline_ = both.deadline_.has_value()
                         ? std::min(*both.deadline_, *other.deadline_)
                         : other.deadline_;
  return both;
}

// --- leaf.hpp ---

const link::RequestAttributionIn *AttributionOf(const link::L1Request body) noexcept {
  // The engine is the internal owner transport: the internal attribution the
  // gateway gives the runner's requests (contract §1).
  static const link::RequestAttributionIn kInternal{link::AttributionAssurance::unverified, std::nullopt,
                                                    link::AttributionTransport::internal, std::nullopt};
  const auto *row = link::catalog::L1RowOf(body);
  return row != nullptr && row->attribution == link::catalog::Attribution::kInternal ? &kInternal : nullptr;
}

LeafStep LeafStep::Failed(NodeFailure failure) {
  LeafStep step(Kind::kFailed);
  step.failure_ = std::move(failure);
  return step;
}

LeafStep LeafStep::WithReason(const Kind kind, NodeFailure reason) {
  LeafStep step(kind);
  step.failure_ = std::move(reason);
  return step;
}

LeafStep LeafStep::NotStarted(NodeFailure reason) {
  return WithReason(Kind::kNotStarted, std::move(reason));
}

LeafStep LeafStep::Interrupted(NodeFailure reason) {
  return WithReason(Kind::kInterrupted, std::move(reason));
}

LeafStep LeafStep::StoppedByEarlierFailure(NodeFailure reason) {
  return WithReason(Kind::kStoppedByEarlierFailure, std::move(reason));
}

LeafStep LeafStep::Running(Wait wait) {
  LeafStep step(Kind::kRunning);
  step.wait_ = std::move(wait);
  return step;
}

}  // namespace manyforge::program_engine
