#include "execution_host_engine_facts.hpp"

#include "execution_host_typed_values.hpp"

#include <manyforge_core/tcp_selector_codec.hpp>

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l1_values_encode.generated.hpp>

#include <pthread.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <limits>
#include <type_traits>

namespace manyforge::roboplan_backend::host_detail::engine_facts {
namespace {

namespace cat = link::catalog;
namespace tv = typed_values;
using flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;

/// The publisher's builder starts at this size and keeps the largest it grew
/// to (FlatBufferBuilder::Clear keeps its buffer).
constexpr std::size_t kInitialFrameBytes = 64U * 1024U;

/// The kinds, in the order one read publishes them (F8, F19, F5, F3, F4, F6,
/// F7 and F18 baselines, F9, F1, O20): within one Kernel section's mark the
/// Stop record precedes the scope that names it (contract §4, R3).
constexpr std::array<std::uint32_t, 10U> kKinds{
    core::kFactMarkCell,       core::kFactMarkResetCapability, core::kFactMarkStopRecords,
    core::kFactMarkRunScope,   core::kFactMarkOperations,      core::kFactMarkRuleStates,
    core::kFactMarkBaselines,  core::kFactMarkJobs,            core::kFactMarkWatches,
    core::kFactMarkValueSources};

/// F7's subject kinds in the subject key.
constexpr std::uint8_t kActiveTcpKind = static_cast<std::uint8_t>(link::SystemValueSubject::active_tcp);
constexpr std::uint8_t kGraspLostKind = static_cast<std::uint8_t>(link::SystemValueSubject::grasp_lost);
constexpr std::uint8_t kIoAnomalyKind = static_cast<std::uint8_t>(link::SystemValueSubject::io_anomaly);

/// A current_facts answer the publisher hands to its reply (Reply::Result,
/// back through the router's Sink into Answer) is sent at once: it is
/// already at its position. Set only around that call, on the publisher
/// thread; any other result is sequenced (R1, R3, R4).
thread_local bool t_answering_read = false;

struct AnsweringRead {
  AnsweringRead() noexcept : previous(std::exchange(t_answering_read, true)) {}
  ~AnsweringRead() { t_answering_read = previous; }
  bool previous;
};

[[nodiscard]] bool Ordered(const L1Fact type) noexcept {
  return cat::FactFormOf(type) == cat::FactForm::kOrdered;
}
[[nodiscard]] bool HasSubjectSlot(const L1Fact type) noexcept {
  const auto form = cat::FactFormOf(type);
  return form == cat::FactForm::kOrdered || form == cat::FactForm::kLatest;
}

[[nodiscard]] link::RuleState RuleStateOf(const core::IoGlobalRuleState state) noexcept {
  switch (state) {
    case core::IoGlobalRuleState::kInactive: return link::RuleState::inactive;
    case core::IoGlobalRuleState::kClear: return link::RuleState::clear;
    case core::IoGlobalRuleState::kTripped: return link::RuleState::tripped;
    case core::IoGlobalRuleState::kUnknown: break;
  }
  return link::RuleState::unknown;
}

[[nodiscard]] std::uint64_t NonNegative(const std::int64_t value) noexcept {
  return value < 0 ? 0U : static_cast<std::uint64_t>(value);
}

[[nodiscard]] Offset<link::TargetReference> WriteTarget(FlatBufferBuilder &fbb, const std::string_view component,
                                                        const std::string_view target) {
  const auto component_id = fbb.CreateString(component);
  const auto command_target_id = fbb.CreateString(target);
  return link::CreateTargetReference(fbb, component_id, command_target_id);
}

/// F1's `io` arm value (IoWatchMatch): the matched sample and observation,
/// each null when the Kernel has none.
[[nodiscard]] Offset<link::IoWatchMatch> WriteIoWatchMatch(FlatBufferBuilder &fbb,
                                                          const core::IoWatchResultDTO &met) {
  const auto sample = met.matched_sample ? tv::WriteIoMatchedSample(fbb, *met.matched_sample)
                                         : Offset<link::IoMatchedSample>{};
  const auto observation = met.observation ? tv::WriteIoSignalObservation(fbb, *met.observation)
                                           : Offset<link::IoSignalObservation>{};
  return link::CreateIoWatchMatch(fbb, sample, observation);
}

[[nodiscard]] std::string_view FrameBytes(const FlatBufferBuilder &fbb) noexcept {
  return {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()};
}

}  // namespace

// ---------------------------------------------------------------------------
// Shared writers

Offset<link::RunScopeValue> WriteRunScopeValue(FlatBufferBuilder &fbb, const RunScopeRead &read) {
  const auto scope = tv::WriteProgramExecutionScope(fbb, read.scope);
  const auto hold = read.stop_facts.program_run_hold
                        ? tv::WriteProgramRunHold(fbb, *read.stop_facts.program_run_hold)
                        : Offset<link::ProgramRunHold>{};
  const auto last = read.stop_facts.last_stop_event_id
                        ? flatbuffers::Optional<std::uint64_t>(read.stop_facts.last_stop_event_id->value())
                        : flatbuffers::Optional<std::uint64_t>();
  return link::CreateRunScopeValue(fbb, scope, hold, last, read.stop_facts.stop_progress_sequence);
}

Offset<link::RuleWatchMatch> WriteRuleWatchMatch(FlatBufferBuilder &fbb, const core::IoRuleStateFactDTO &match) {
  const auto rule_id = fbb.CreateString(match.rule_id.value());
  const auto state = link::CreateRuleWatchMatchState(fbb, NonNegative(match.changed_at_ns), rule_id,
                                                     match.sequence, RuleStateOf(match.state));
  return link::CreateRuleWatchMatch(fbb, state);
}

// ---------------------------------------------------------------------------
// The publisher

EngineFactPublisher::EngineFactPublisher(Source source, Sink sink, const Capacities capacities)
    : source_(std::move(source)), sink_(std::move(sink)), fbb_(kInitialFrameBytes) {
  marks_.reserve(core::ExecutionFactMarks::kCapacity);
  key_.reserve(256U);
  // Configuration: the singleton subjects, and F5's frames (a "queued"
  // fact: FactEdgeCapacity(stop_record) frames per Stop-ring record).
  Key(L1Fact::cell, 0U);
  static_cast<void>(Subject(L1Fact::cell, 0U));
  Key(L1Fact::reset_position_capability, 0U);
  static_cast<void>(Subject(L1Fact::reset_position_capability, 0U));
  Key(L1Fact::value_source_ready, 0U);
  static_cast<void>(Subject(L1Fact::value_source_ready, 0U));
  sink_.add_frame_slots(std::size_t{cat::FactEdgeCapacity(L1Fact::stop_record, 0U)} *
                        capacities.stop_ring_records);
}

EngineFactPublisher::~EngineFactPublisher() { Stop(); }

void EngineFactPublisher::Start() {
  thread_ = std::jthread([this](const std::stop_token stop) {
    ::pthread_setname_np(::pthread_self(), "mf_engine_facts");
    Run(stop);
  });
}

void EngineFactPublisher::Stop() noexcept {
  if (!thread_.joinable()) return;
  thread_.request_stop();
  thread_.join();
}

void EngineFactPublisher::Run(const std::stop_token stop) {
  // E6, OD-456: woken by a fact mark or a hand-off; no period, no deadline.
  // A mark or hand-off made during an iteration wakes the next one.
  while (!stop.stop_requested()) {
    RunOnce();
    core::execution_fact_marks().Wait(stop);
  }
}

// --- Hand-offs --------------------------------------------------------------

void EngineFactPublisher::Push(Entry entry) {
  auto &marks = core::execution_fact_marks();
  {
    std::lock_guard lock(mutex_);
    queue_.push_back(Sequenced{marks.NextSequence(), std::move(entry)});
  }
  // After the unlock (no second lock under ours).
  marks.Wake();
}

std::deque<EngineFactPublisher::Sequenced> EngineFactPublisher::Take() {
  std::deque<Sequenced> taken;
  std::lock_guard lock(mutex_);
  taken.swap(queue_);
  return taken;
}

bool EngineFactPublisher::Answer(std::string frame) {
  const auto *root = link::GetL1Frame(frame.data());
  const auto *result = root->message_as_result();
  // `accepted`: its producer's order is the link's (R2); nothing of the
  // request is published before it is accepted (F1, F9 are bound after it).
  if (result == nullptr) return sink_.send(std::move(frame));
  const std::uint64_t request_id = result->request_id();
  if (t_answering_read) {
    SendResult(request_id, std::move(frame));
    return true;
  }
  Push(ResultEntry{request_id, std::move(frame)});
  return true;
}

bool EngineFactPublisher::Refuse(const std::uint64_t request_id, const LinkErrorIn &error) {
  // Cold path: encoded here (the view lives for this call only) by the
  // receivers' one refusal encoder (its fallback for a producer defect
  // included, OD-506 (83) L3), then ordered with the results.
  auto frame = engine_link::EncodeReceiverRefusal(engine_link::kExecutionHostReceiver, request_id, error);
  if (t_answering_read) {
    SendResult(request_id, std::move(frame));
    return true;
  }
  Push(ResultEntry{request_id, std::move(frame)});
  return true;
}

void EngineFactPublisher::BindOperation(const std::uint64_t request_id, const std::uint64_t operation_id) {
  Push(BindOperationEntry{request_id, operation_id});
}

void EngineFactPublisher::BindWatch(const std::uint64_t request_id, WatchRead read) {
  Push(BindWatchEntry{request_id, std::move(read)});
}

void EngineFactPublisher::BindPlanningJob(const std::uint64_t request_id, std::string job_id) {
  Push(BindJobEntry{request_id, std::move(job_id)});
}

void EngineFactPublisher::PreparationDiscarded(const std::uint64_t request_id,
                                                const link::PreparationDiscardReason reason) {
  Push(PreparationDiscardedEntry{request_id, reason});
}

void EngineFactPublisher::BlendStatus(const std::uint64_t request_id,
                                      const link::P2BlendStatus status,
                                      std::optional<BlendReason> reason) {
  Push(BlendStatusEntry{request_id, status, std::move(reason)});
}

void EngineFactPublisher::BlendNotPossible(const std::uint64_t request_id,
                                           const link::P2BlendReasonCode reason,
                                           std::string node_instance_id,
                                           const std::optional<link::ErrorReason> error_reason) {
  Push(BlendNotPossibleEntry{request_id, reason, std::move(node_instance_id), error_reason});
}

void EngineFactPublisher::TriggerFired(const std::uint64_t request_id, const core::ExecutionTriggerDue &due,
                                       const double lag_s) {
  Push(TriggerFiredEntry{request_id, due, lag_s});
}

void EngineFactPublisher::TriggerResult(const std::uint64_t request_id, const std::uint8_t index,
                                        const link::TriggerOutcome outcome, std::optional<core::ErrorDTO> error) {
  Push(TriggerResultEntry{request_id, index, outcome, std::move(error)});
}

void EngineFactPublisher::LateFailure(const std::uint64_t request_id, const std::optional<std::uint8_t> index,
                                      core::ErrorDTO error, const std::uint64_t stopped_request_id) {
  Push(LateFailureEntry{request_id, index, std::move(error), stopped_request_id});
}

void EngineFactPublisher::NoteValueSourcePending(const std::uint64_t program_run_id, ReadyProbe probe) {
  Push(PendingSourceEntry{program_run_id, std::move(probe)});
}

void EngineFactPublisher::OpenRun(const std::uint64_t program_run_id, const std::uint32_t nodes) {
  Push(OpenRunEntry{program_run_id, nodes});
}

void EngineFactPublisher::CloseRun(const std::uint64_t program_run_id) { Push(CloseRunEntry{program_run_id}); }

void EngineFactPublisher::ReleaseFrameSlots(const std::size_t frames) { Push(ReleaseSlotsEntry{frames}); }

void EngineFactPublisher::PushActiveTcp(ActiveTcpRead change) { Push(ChangeEntry{std::move(change)}); }

void EngineFactPublisher::PushGraspLost(GraspLostRead loss) { Push(ChangeEntry{std::move(loss)}); }

void EngineFactPublisher::PushIoAnomaly(IoAnomalyRead change) { Push(ChangeEntry{std::move(change)}); }

void EngineFactPublisher::PushGripperStatus(GripperStatusRead change) { Push(ChangeEntry{std::move(change)}); }

void EngineFactPublisher::Resync() { Push(ResyncEntry{}); }

void EngineFactPublisher::CurrentFacts(const std::uint64_t request_id, const link::CurrentFactsMembers &members,
                                       std::function<bool(std::string)> answer) {
  std::vector<SubjectKey> subjects;
  subjects.reserve(members.subjects()->size());
  for (const auto *row : *members.subjects()) {
    if (const auto *system = row->subject_as_system_value()) {
      if (const auto *tcp = system->subject_as_active_tcp())
        subjects.push_back({L1Fact::system_value, static_cast<std::uint8_t>(link::SystemValueSubject::active_tcp),
                            tcp->target()->component_id()->str(), {}});
      else if (const auto *lost = system->subject_as_grasp_lost())
        subjects.push_back({L1Fact::system_value, static_cast<std::uint8_t>(link::SystemValueSubject::grasp_lost),
                            lost->target()->component_id()->str(), lost->target()->command_target_id()->str()});
      else if (const auto *anomaly = system->subject_as_io_anomaly())
        subjects.push_back({L1Fact::system_value, static_cast<std::uint8_t>(link::SystemValueSubject::io_anomaly),
                            anomaly->target()->component_id()->str(), {}});
    } else if (const auto *gripper = row->subject_as_gripper_status()) {
      subjects.push_back(
          {L1Fact::gripper_status, 0U, gripper->component_id()->str(), gripper->command_target_id()->str()});
    } else if (const auto *rule = row->subject_as_rule_state()) {
      subjects.push_back({L1Fact::rule_state, 0U, rule->rule_id()->str(), {}});
    }
  }
  Push(CurrentFactsEntry{request_id, std::move(subjects), std::move(answer)});
}

std::uint32_t EngineFactPublisher::KindOfFact(const L1Fact fact) noexcept {
  switch (fact) {
    case L1Fact::cell: return core::kFactMarkCell;
    case L1Fact::reset_position_capability: return core::kFactMarkResetCapability;
    case L1Fact::stop_record: return core::kFactMarkStopRecords;
    case L1Fact::run_scope: return core::kFactMarkRunScope;
    case L1Fact::operation_assessment: return core::kFactMarkOperations;
    case L1Fact::rule_state: return core::kFactMarkRuleStates;
    case L1Fact::system_value:
    case L1Fact::gripper_status: return core::kFactMarkBaselines;
    case L1Fact::job: return core::kFactMarkJobs;
    case L1Fact::watch_matched: return core::kFactMarkWatches;
    case L1Fact::value_source_ready: return core::kFactMarkValueSources;
    case L1Fact::preparation_discarded:
    case L1Fact::blend_status:
    case L1Fact::blend_not_possible:
    case L1Fact::trigger_fired:
    case L1Fact::trigger_result:
    case L1Fact::late_failure:
    case L1Fact::NONE: break;
  }
  return 0U;
}

// --- One iteration ----------------------------------------------------------

std::uint32_t EngineFactPublisher::KindsOf(const Entry &entry) noexcept {
  if (std::holds_alternative<BindOperationEntry>(entry)) return core::kFactMarkOperations;
  if (std::holds_alternative<BindWatchEntry>(entry)) return core::kFactMarkWatches;
  if (std::holds_alternative<BindJobEntry>(entry)) return core::kFactMarkJobs;
  if (std::holds_alternative<PendingSourceEntry>(entry)) return core::kFactMarkValueSources;
  if (std::holds_alternative<ResyncEntry>(entry)) return core::kFactMarkAll;
  return 0U;
}

void EngineFactPublisher::RunOnce() {
  // OD-456: the marks and the hand-offs since the last iteration, merged by
  // the one sequence they were given when they were made visible.
  const bool overflow = core::execution_fact_marks().Take(marks_);
  auto entries = Take();
  // The latest mark of a kind wins its position: a kind is read and
  // published once, where its last mark (or bind) of this batch stands,
  // never ahead of a result handed over before that mark.
  std::array<std::uint64_t, kKinds.size()> last{};
  const auto note = [&](const std::uint64_t sequence, const std::uint32_t kinds) {
    for (std::size_t k = 0U; k < kKinds.size(); ++k)
      if ((kinds & kKinds[k]) != 0U) last[k] = std::max(last[k], sequence);
  };
  for (const auto &mark : marks_) note(mark.sequence, mark.kinds);
  for (const auto &entry : entries) note(entry.sequence, KindsOf(entry.entry));
  // The first iteration (the baseline) and dropped marks read every kind,
  // once, after everything handed over in this iteration.
  const bool full = std::exchange(baseline_due_, false) || overflow;
  if (full) note(std::numeric_limits<std::uint64_t>::max(), core::kFactMarkAll);
  const auto at = [&](const std::uint64_t sequence, const std::uint32_t kinds) {
    std::uint32_t due = 0U;
    for (std::size_t k = 0U; k < kKinds.size(); ++k)
      if ((kinds & kKinds[k]) != 0U && last[k] == sequence) due |= kKinds[k];
    return due;
  };
  auto mark = marks_.begin();
  auto entry = entries.begin();
  while (mark != marks_.end() || entry != entries.end()) {
    std::uint32_t due = 0U;
    if (entry == entries.end() || (mark != marks_.end() && mark->sequence < entry->sequence)) {
      due = at(mark->sequence, mark->kinds);
      ++mark;
    } else {
      Process(entry->entry);
      due = at(entry->sequence, KindsOf(entry->entry));
      ++entry;
    }
    Publish(due, !full && mark == marks_.end() && entry == entries.end());
  }
  if (full) Publish(core::kFactMarkAll, true);
  AnswerHeldReads();
}

bool EngineFactPublisher::Publish(const std::uint32_t kinds, const bool last) {
  if (kinds == 0U) return true;
  const auto cut = ReadCut(kinds);
  // Handed over while the read ran (the iteration's last step only, so
  // nothing overtakes a frame handed over before): what comes before the
  // first result or bind was decided before what the read shows and goes
  // first (R4); a result may have been decided after a change the read
  // showed and a bind needs its own read: they and everything after them
  // wait for the next iteration, ahead of everything handed over since (R1,
  // R3).
  auto during = last ? Take() : std::deque<Sequenced>{};
  const auto rest = std::find_if(during.begin(), during.end(), [](const Sequenced &item) {
    return std::holds_alternative<ResultEntry>(item.entry) || KindsOf(item.entry) != 0U;
  });
  for (auto item = during.begin(); item != rest; ++item) Process(item->entry);
  SendCut(cut);
  if (rest != during.end()) {
    {
      std::lock_guard lock(mutex_);
      queue_.insert(queue_.begin(), std::make_move_iterator(rest), std::make_move_iterator(during.end()));
    }
    core::execution_fact_marks().Wake();
  }
  return !cut.busy;
}

void EngineFactPublisher::SendResult(const std::uint64_t request_id, std::string frame) {
  // R1, R7: the request's own facts first, read now; none after.
  RefreshRequest(request_id);
  static_cast<void>(sink_.send(std::move(frame)));
  watches_.erase(request_id);
  Key(L1Fact::watch_matched, request_id);
  Forget();
  for (auto job = jobs_.begin(); job != jobs_.end();) {
    if (job->second == request_id)
      job = jobs_.erase(job);
    else
      ++job;
  }
  Key(L1Fact::job, request_id);
  Forget();
  // F4 stays bound until the operation retires (OD-396).
}

void EngineFactPublisher::AnswerCurrentFacts(CurrentFactsEntry &read) {
  // Cold (once per between-runs follow): its own encoder, copying the held
  // values (the frames last published) as the generated Copy writes them.
  link::Encoder encoder(cat::kL1FrameAnswerBytes, cat::kL1FrameAnswerOffsets, false);
  encoder.Begin();
  auto &fbb = encoder.builder();
  std::vector<link::CurrentFactValueRowIn> rows(read.subjects.size());
  for (std::size_t i = 0U; i < read.subjects.size(); ++i) {
    const auto &key = read.subjects[i];
    const bool system = key.fact == L1Fact::system_value;
    Key(key.fact, system ? key.kind : 0U, key.first, key.second);
    const auto held = held_.find(key_);
    // Null: the host holds no value for the subject (every kind the read
    // needs was read completely, so this is never a value it could not read).
    const link::L1FactFrame *fact = nullptr;
    if (held != held_.end() && !held->second.frame.empty())
      fact = link::GetL1Frame(held->second.frame.data())->message_as_fact();
    auto &row = rows[i].current;
    switch (key.fact) {
      case L1Fact::gripper_status: {
        const auto *value = fact != nullptr ? fact->fact_as_gripper_status() : nullptr;
        const auto copied = value != nullptr ? link::Copy(encoder, *value->value()) : Offset<link::GripperStatusValue>{};
        const auto subject = link::CreateGripperStatusSubject(fbb, fbb.CreateString(key.second),
                                                              fbb.CreateString(key.first));
        row.type = link::CurrentFactValue::gripper_status;
        row.built = link::CreateGripperStatusCurrent(fbb, subject, copied).Union();
        break;
      }
      case L1Fact::rule_state: {
        const auto *value = fact != nullptr ? fact->fact_as_rule_state() : nullptr;
        const auto copied = value != nullptr ? link::Copy(encoder, *value->value()) : Offset<link::RuleStateValue>{};
        const auto subject = link::CreateRuleStateSubject(fbb, fbb.CreateString(key.first));
        row.type = link::CurrentFactValue::rule_state;
        row.built = link::CreateRuleStateCurrent(fbb, subject, copied).Union();
        break;
      }
      case L1Fact::system_value: {
        const auto *value = fact != nullptr ? fact->fact_as_system_value() : nullptr;
        const auto copied = value != nullptr ? link::CopySystemValueValue(encoder, value->value_type(), value->value())
                                             : Offset<void>{};
        const auto kind = static_cast<link::SystemValueSubject>(key.kind);
        Offset<void> subject;
        if (kind == link::SystemValueSubject::active_tcp)
          subject = link::CreateActiveTcpSubject(fbb, link::CreateComponentReference(fbb, fbb.CreateString(key.first)))
                        .Union();
        else if (kind == link::SystemValueSubject::io_anomaly)
          subject = link::CreateIoAnomalySubject(fbb, link::CreateComponentReference(fbb, fbb.CreateString(key.first)))
                        .Union();
        else
          subject = link::CreateGraspLostSubject(fbb, WriteTarget(fbb, key.first, key.second)).Union();
        row.type = link::CurrentFactValue::system_value;
        row.built = link::CreateSystemValueCurrent(fbb, kind, subject,
                                                   value != nullptr ? value->value_type() : link::SystemValueValue::NONE,
                                                   copied)
                        .Union();
        break;
      }
      default:
        // CurrentFactSubject declares only the three arms above.
        break;
    }
  }
  link::CurrentFactsResultIn values;
  values.values = {rows.data(), rows.size()};
  const auto value = link::Encode(encoder, values);
  link::L1ResultFrameIn result;
  result.request_id = read.request_id;
  result.value.type = link::L1Result::run_current_facts;
  result.value.built = value.Union();
  link::L1FrameIn root;
  root.message = {link::L1Message::result, &result};
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
  if (bytes.empty()) {
    // Over the link's bound or a subject over its schema capacity: the
    // read's typed refusal, the profile's frame-too-large code (its result
    // refused by its encoder, engine_link.hpp ReceiverProfile).
    const auto &profile = engine_link::kExecutionHostReceiver;
    const AnsweringRead answering;
    static_cast<void>(read.answer(engine_link::EncodeReceiverRefusal(
        profile, read.request_id,
        engine_link::CodeError(profile.frame_too_large_code, std::nullopt, profile.producer))));
    return;
  }
  const AnsweringRead answering;
  static_cast<void>(read.answer(std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
}

void EngineFactPublisher::AnswerHeldReads() {
  if (held_reads_.empty()) return;
  std::uint32_t kinds = 0U;
  for (const auto &read : held_reads_)
    for (const auto &key : read.subjects) kinds |= KindOfFact(key.fact);
  if (!Publish(kinds, false)) return;  // Still busy: held until the next wake.
  for (auto &read : held_reads_) AnswerCurrentFacts(read);
  held_reads_.clear();
}

void EngineFactPublisher::Process(Entry &entry) {
  std::visit(
      [this](auto &item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, ResultEntry>) {
          SendResult(item.request_id, std::move(item.frame));
        } else if constexpr (std::is_same_v<T, BindOperationEntry>) {
          operations_[item.request_id] = item.operation_id;
        } else if constexpr (std::is_same_v<T, BindWatchEntry>) {
          watches_[item.request_id] = std::move(item.read);  // R7: read at its position
        } else if constexpr (std::is_same_v<T, BindJobEntry>) {
          jobs_[item.job_id] = item.request_id;
        } else if constexpr (std::is_same_v<T, PreparationDiscardedEntry>) {
          fbb_.Clear();
          const auto subject = link::CreateRequestSubject(fbb_, item.request_id);
          const auto value = link::CreatePreparationDiscardedValue(fbb_, item.reason);
          FinishFact(L1Fact::preparation_discarded,
                     link::CreatePreparationDiscardedFact(fbb_, subject, value).Union(), 0U);
          // F10 is an edge owned by the preparation, with no current value
          // to deduplicate or replay on a link resync.
          static_cast<void>(sink_.publish(0U, std::string(FrameBytes(fbb_))));
        } else if constexpr (std::is_same_v<T, BlendStatusEntry>) {
          fbb_.Clear();
          const auto subject = link::CreateRequestSubject(fbb_, item.request_id);
          Offset<link::P2BlendReason> reason;
          if (item.reason) {
            Offset<flatbuffers::String> node;
            if (!item.reason->node_instance_id.empty())
              node = fbb_.CreateString(item.reason->node_instance_id);
            reason = link::CreateP2BlendReason(fbb_, item.reason->code, node);
          }
          const auto value = link::CreateBlendStatusValue(fbb_, item.status, reason);
          FinishFact(L1Fact::blend_status,
                     link::CreateBlendStatusFact(fbb_, subject, value).Union(), 0U);
          static_cast<void>(sink_.publish(0U, std::string(FrameBytes(fbb_))));
        } else if constexpr (std::is_same_v<T, BlendNotPossibleEntry>) {
          fbb_.Clear();
          const auto subject = link::CreateRequestSubject(fbb_, item.request_id);
          const auto node = fbb_.CreateString(item.node_instance_id);
          const auto value = link::CreateBlendNotPossibleValue(
              fbb_, item.reason, node,
              item.error_reason ? flatbuffers::Optional<link::ErrorReason>(*item.error_reason)
                                : flatbuffers::nullopt);
          FinishFact(L1Fact::blend_not_possible,
                     link::CreateBlendNotPossibleFact(fbb_, subject, value).Union(), 0U);
          static_cast<void>(sink_.publish(0U, std::string(FrameBytes(fbb_))));
        } else if constexpr (std::is_same_v<T, TriggerFiredEntry>) {
          fbb_.Clear();
          const auto subject = link::CreateTriggerSubject(fbb_, item.request_id, item.due.index);
          const auto value = link::CreateTriggerFiredValue(
              fbb_, static_cast<std::uint64_t>(item.due.decided_local_ns), TriggerPointUsedOf(item.due.used),
              item.lag_s, item.due.fired_at_start_by_lag);
          FinishFact(L1Fact::trigger_fired, link::CreateTriggerFiredFact(fbb_, subject, value).Union(), 0U);
          static_cast<void>(sink_.publish(0U, std::string(FrameBytes(fbb_))));
        } else if constexpr (std::is_same_v<T, TriggerResultEntry>) {
          fbb_.Clear();
          const auto subject = link::CreateTriggerSubject(fbb_, item.request_id, item.index);
          const auto error =
              item.error ? typed_values::WriteLinkError(fbb_, *item.error) : Offset<link::LinkError>{};
          const auto value = link::CreateTriggerResultValue(fbb_, item.outcome, error);
          FinishFact(L1Fact::trigger_result, link::CreateTriggerResultFact(fbb_, subject, value).Union(), 0U);
          static_cast<void>(sink_.publish(0U, std::string(FrameBytes(fbb_))));
        } else if constexpr (std::is_same_v<T, LateFailureEntry>) {
          fbb_.Clear();
          const auto subject = link::CreateLateFailureSubject(
              fbb_, item.request_id,
              item.index ? flatbuffers::Optional<std::uint64_t>(*item.index) : flatbuffers::nullopt);
          const auto error = typed_values::WriteLinkError(fbb_, item.error,
                                                          engine_link::kExecutionHostReceiver.producer);
          const auto value = link::CreateLateFailureValue(fbb_, error, item.stopped_request_id);
          FinishFact(L1Fact::late_failure, link::CreateLateFailureFact(fbb_, subject, value).Union(), 0U);
          static_cast<void>(sink_.publish(0U, std::string(FrameBytes(fbb_))));
        } else if constexpr (std::is_same_v<T, PendingSourceEntry>) {
          pending_sources_[item.program_run_id] = std::move(item.probe);
        } else if constexpr (std::is_same_v<T, OpenRunEntry>) {
          // Configuration of the run (before its first fact): F3, ordered,
          // with FactEdgeCapacity(run_scope, captured nodes) entries; its
          // value source, latest.
          runs_[item.program_run_id] = item.nodes;
          Key(L1Fact::run_scope, item.program_run_id);
          static_cast<void>(Subject(L1Fact::run_scope, cat::FactEdgeCapacity(L1Fact::run_scope, item.nodes)));
          Key(L1Fact::value_source_ready, item.program_run_id);
          static_cast<void>(Subject(L1Fact::value_source_ready, 0U));
        } else if constexpr (std::is_same_v<T, CloseRunEntry>) {
          pending_sources_.erase(item.program_run_id);
          runs_.erase(item.program_run_id);
          Key(L1Fact::run_scope, item.program_run_id);
          Forget();
          Key(L1Fact::value_source_ready, item.program_run_id);
          Forget();
          if (scope_run_ == item.program_run_id) scope_run_.reset();
        } else if constexpr (std::is_same_v<T, ReleaseSlotsEntry>) {
          // After the results handed over before it are on the link.
          sink_.remove_frame_slots(item.frames);
        } else if constexpr (std::is_same_v<T, ChangeEntry>) {
          // OD-422: each change in its order; the link keeps the latest (F7)
          // or the latest with its edges (F18).
          std::visit(
              [this](const auto &change) {
                using C = std::decay_t<decltype(change)>;
                if constexpr (std::is_same_v<C, ActiveTcpRead>)
                  PublishActiveTcp(change);
                else if constexpr (std::is_same_v<C, GraspLostRead>)
                  PublishGraspLost(change, false);
                else if constexpr (std::is_same_v<C, IoAnomalyRead>)
                  PublishIoAnomaly(change, false);
                else
                  PublishGripperStatus(change, false);
              },
              item);
        } else if constexpr (std::is_same_v<T, CurrentFactsEntry>) {
          // OD-470 (bg): the current value of each declared subject. The
          // kinds they belong to are read at this position and their changes
          // published first, so the answer is the state the link stands at
          // and the changes that follow it are exactly the later ones. A
          // kind read by try_lock while an Apply holds the composition is
          // incomplete: the read is held, never answered "absent" for a
          // value it could not read, and answered at the first later wake
          // whose read is complete (the Apply's install marks every kind).
          std::uint32_t kinds = 0U;
          for (const auto &key : item.subjects) kinds |= KindOfFact(key.fact);
          if (held_reads_.empty() && Publish(kinds, false))
            AnswerCurrentFacts(item);
          else
            held_reads_.push_back(std::move(item));  // In arrival order.
        } else if constexpr (std::is_same_v<T, ResyncEntry>) {
          // The engine link is (again) held: every subject is published anew
          // at this position (a full read, KindsOf). Declared subjects stay
          // declared (the link's table is the receiver's, for its lifetime).
          for (auto &[key, held] : held_) held.frame.clear();
          newest_stop_published_.reset();
          open_stops_.clear();
        }
      },
      entry);
}

void EngineFactPublisher::RefreshRequest(const std::uint64_t request_id) {
  if (const auto operation = operations_.find(request_id); operation != operations_.end()) {
    const auto rows = source_.read_operations({operation->second});
    if (rows.empty()) {
      operations_.erase(operation);
      Key(L1Fact::operation_assessment, request_id);
      Forget();
    } else {
      PublishOperation(request_id, rows.front());
      if (!rows.front().resident) operations_.erase(operation);  // its last F4
    }
  }
  if (const auto watch = watches_.find(request_id); watch != watches_.end()) {
    if (const auto met = watch->second()) {
      PublishWatch(request_id, *met);
      watches_.erase(watch);
    }
  }
  if (!jobs_.empty())
    for (const auto &job : source_.read_jobs()) {
      const auto bound = jobs_.find(job.job_id);
      if (bound != jobs_.end() && bound->second == request_id) PublishJob(request_id, job.state);
    }
}

EngineFactPublisher::Cut EngineFactPublisher::ReadCut(const std::uint32_t kinds) {
  Cut cut;
  cut.kinds = kinds;
  const auto read = [kinds](const std::uint32_t kind) { return (kinds & kind) != 0U; };
  if (read(core::kFactMarkCell)) {
    // F8 is written by its source at its read; its frame is kept until the
    // cut is published (the builder serves the facts in between).
    fbb_.Clear();
    if (const auto value = source_.write_cell ? source_.write_cell(fbb_) : std::nullopt) {
      const auto subject = link::CreateCellSubject(fbb_);
      FinishFact(L1Fact::cell, link::CreateCellFact(fbb_, subject, *value).Union(), 0U);
      cell_frame_.assign(FrameBytes(fbb_));
      cut.cell = true;
    }
  }
  if (read(core::kFactMarkRunScope | core::kFactMarkStopRecords)) cut.run_scope = source_.read_run_scope();
  // F5: every event since the newest published (a few Stops between two
  // reads each get their record), and the open ones again.
  if (read(core::kFactMarkStopRecords))
    if (const auto &newest_id = cut.run_scope.stop_facts.last_stop_event_id) {
      const std::uint64_t newest = newest_id->value();
      std::uint64_t from = newest_stop_published_ ? *newest_stop_published_ + 1U : newest;
      if (newest >= from && newest - from >= kMaximumStopRecordsPerCut) from = newest - kMaximumStopRecordsPerCut + 1U;
      std::set<std::uint64_t> ids = open_stops_;
      for (auto id = from; id <= newest; ++id) ids.insert(id);
      for (const auto id : ids)
        if (auto record = source_.read_stop(id))
          cut.stops.push_back(std::move(*record));
        else
          open_stops_.erase(id);  // Left the ring.
    }
  if (read(core::kFactMarkOperations) && !operations_.empty()) {
    std::vector<std::uint64_t> ids;
    ids.reserve(operations_.size());
    cut.queried_operations.reserve(operations_.size());
    for (const auto &[request_id, operation_id] : operations_) {
      cut.queried_operations.emplace_back(request_id, operation_id);
      ids.push_back(operation_id);
    }
    cut.operations = source_.read_operations(ids);
  }
  if (read(core::kFactMarkRuleStates)) cut.rules = source_.read_rule_states();
  if (read(core::kFactMarkBaselines)) {
    cut.system_values = source_.read_system_values();
    if (source_.read_gripper_statuses) cut.gripper_statuses = source_.read_gripper_statuses();
  }
  if (read(core::kFactMarkJobs) && !jobs_.empty()) cut.jobs = source_.read_jobs();
  if (read(core::kFactMarkResetCapability) && source_.read_reset_position_capability)
    cut.reset_position_capability = source_.read_reset_position_capability();
  if (read(core::kFactMarkWatches))
    for (auto &[request_id, watch] : watches_)
      if (auto met = watch()) cut.watches.emplace_back(request_id, std::move(*met));
  if (read(core::kFactMarkValueSources))
    for (auto &[run, probe] : pending_sources_)
      if (probe()) cut.ready.push_back(run);
  // A source read by try_lock answers nullopt while the composition is held
  // (an Apply): the cut did not see its current value. Only those: F7, F18
  // and F19 answer nullopt for a failed try_lock alone. F8's none means no
  // cell (no Kernel installed): a value that does not exist, never held.
  cut.busy = (read(core::kFactMarkBaselines) &&
              (!cut.system_values || (source_.read_gripper_statuses && !cut.gripper_statuses))) ||
             (read(core::kFactMarkResetCapability) && source_.read_reset_position_capability &&
              !cut.reset_position_capability);
  return cut;
}

void EngineFactPublisher::SendCut(const Cut &cut) {
  // F8.
  if (cut.cell) {
    Key(L1Fact::cell, 0U);
    auto &held = Subject(L1Fact::cell, 0U);
    if (held.frame != cell_frame_) {
      held.frame.assign(cell_frame_);
      static_cast<void>(sink_.publish(held.subject, cell_frame_));
    }
  }
  // F19.
  if (cut.reset_position_capability) PublishResetCapability(*cut.reset_position_capability);
  // F5, by event id.
  for (const auto &record : cut.stops) {
    const std::uint64_t id = record.event_id.value();
    PublishStop(record);
    if (record.complete) {
      // Complete: no later change; not read again.
      open_stops_.erase(id);
      Key(L1Fact::stop_record, id);
      Forget();
    } else {
      open_stops_.insert(id);
    }
    if (!newest_stop_published_ || id > *newest_stop_published_) newest_stop_published_ = id;
  }
  const auto &last_stop = cut.run_scope.stop_facts.last_stop_event_id;
  if ((cut.kinds & core::kFactMarkStopRecords) != 0U && last_stop &&
      (!newest_stop_published_ || last_stop->value() > *newest_stop_published_))
    newest_stop_published_ = last_stop->value();
  // F3: the claimed run's scope; a run no longer claimed is forgotten.
  if ((cut.kinds & core::kFactMarkRunScope) != 0U) {
    if (scope_run_ && scope_run_ != cut.run_scope.program_run_id) {
      // Its subject stays declared until close_run; its value is published
      // anew if the run is claimed again.
      Key(L1Fact::run_scope, *scope_run_);
      if (const auto held = held_.find(key_); held != held_.end()) held->second.frame.clear();
    }
    scope_run_ = cut.run_scope.program_run_id;
    if (scope_run_) PublishRunScope(*scope_run_, cut.run_scope);
  }
  // F4, by request id.
  for (const auto &[request_id, operation_id] : cut.queried_operations) {
    const auto bound = operations_.find(request_id);
    if (bound == operations_.end() || bound->second != operation_id) continue;
    const auto found = std::find_if(cut.operations.begin(), cut.operations.end(),
                                    [&](const OperationRead &row) { return row.operation_id == operation_id; });
    if (found == cut.operations.end()) {
      Key(L1Fact::operation_assessment, request_id);
      Forget();
      operations_.erase(bound);
      continue;
    }
    PublishOperation(request_id, *found);
    if (!found->resident) operations_.erase(bound);  // its last F4: no longer published
  }
  // F6. A rule an Apply dropped gets one last row, `installed: false` (the
  // F4 `resident: false` pattern), and is not published again.
  if ((cut.kinds & core::kFactMarkRuleStates) != 0U) {
    std::set<std::string, std::less<>> installed;
    for (const auto &rule : cut.rules) {
      PublishRule(rule);
      installed.insert(rule.rule_id.value());
    }
    for (const auto &rule_id : rules_)
      if (!installed.contains(rule_id)) PublishRuleDropped(rule_id);
    rules_ = std::move(installed);
  }
  // F7: the baseline only (its changes are pushed, OD-422 (2)); an Active TCP
  // when newer than what was published.
  if (cut.system_values) {
    for (const auto &row : cut.system_values->active_tcp) PublishActiveTcp(row);
    for (const auto &row : cut.system_values->grasp_lost) PublishGraspLost(row, true);
    for (const auto &row : cut.system_values->io_anomaly) PublishIoAnomaly(row, true);
  }
  // F18: the baseline when newer than what was published (OD-422 (1)).
  if (cut.gripper_statuses)
    for (const auto &row : *cut.gripper_statuses) PublishGripperStatus(row, true);
  // F9: only jobs a request of the engine opened.
  for (const auto &job : cut.jobs)
    if (const auto bound = jobs_.find(job.job_id); bound != jobs_.end()) PublishJob(bound->second, job.state);
  // F1: once per watch (a met watch stays met at its source).
  for (const auto &[request_id, met] : cut.watches) {
    if (!watches_.contains(request_id)) continue;  // Ended meanwhile.
    PublishWatch(request_id, met);
    watches_.erase(request_id);
  }
  // O20: once per pending source.
  for (const auto run : cut.ready) {
    if (pending_sources_.erase(run) == 0U) continue;
    PublishReady(run);
  }
}

// --- Subjects and encoding --------------------------------------------------

const std::string &EngineFactPublisher::Key(const L1Fact fact, const std::uint64_t number,
                                            const std::string_view first, const std::string_view second) {
  key_.clear();
  key_.push_back(static_cast<char>(fact));
  char bytes[sizeof(number)];
  std::memcpy(bytes, &number, sizeof(number));
  key_.append(bytes, sizeof(bytes));
  key_.append(first);
  key_.push_back('\0');
  key_.append(second);
  return key_;
}

EngineFactPublisher::Held &EngineFactPublisher::Subject(const L1Fact fact, const std::uint32_t edge_capacity) {
  auto found = held_.find(key_);
  if (found == held_.end()) found = held_.emplace(key_, Held{}).first;
  Held &held = found->second;
  if (!HasSubjectSlot(fact)) return held;
  if (held.subject == kNoSubject) {
    // A free index whose last fact the link already sent, else a new one.
    const auto reusable =
        std::find_if(free_subjects_.begin(), free_subjects_.end(), [this](const std::uint32_t index) {
          return !sink_.pending(index);
        });
    if (reusable != free_subjects_.end()) {
      held.subject = *reusable;
      free_subjects_.erase(reusable);
    } else {
      held.subject = next_subject_++;
    }
    held.edge_capacity = edge_capacity;
    sink_.declare(held.subject, edge_capacity);
  } else if (held.edge_capacity < edge_capacity) {
    held.edge_capacity = edge_capacity;
    sink_.declare(held.subject, edge_capacity);
  }
  if (placeholders_.size() < held.edge_capacity)
    placeholders_.resize(held.edge_capacity, link::FactEdge(~0U, 0xFFU, ~0U, ~0U));
  return held;
}

void EngineFactPublisher::Forget() {
  const auto found = held_.find(key_);
  if (found == held_.end()) return;
  if (found->second.subject != kNoSubject) free_subjects_.push_back(found->second.subject);
  held_.erase(found);
}

void EngineFactPublisher::FinishFact(const L1Fact type, const Offset<void> fact, const std::uint32_t edge_capacity) {
  // 145 A: an "ordered" fact carries its placeholders (every field ~0) and
  // edge_count ~0; the link's writer fills them in place.
  const std::uint32_t count = Ordered(type) ? edge_capacity : 0U;
  const auto edges = fbb_.CreateVectorOfStructs(placeholders_.data(), count);
  const auto frame = link::CreateL1FactFrame(fbb_, type, fact, edges, count == 0U ? 0U : ~std::uint32_t{0U});
  fbb_.Finish(link::CreateL1Frame(fbb_, link::L1Message::fact, frame.Union()), link::L1FrameIdentifier());
}

bool EngineFactPublisher::EmitIf(const L1Fact type, const std::uint32_t edge_capacity, const bool only_first) {
  Held &held = Subject(type, edge_capacity);
  const auto bytes = FrameBytes(fbb_);
  if (only_first && !held.frame.empty()) return false;
  if (held.frame == bytes) return false;
  held.frame.assign(bytes);
  // "queued"/"pending": a frame slot (subject unused); else the subject's.
  static_cast<void>(sink_.publish(held.subject == kNoSubject ? 0U : held.subject, std::string(bytes)));
  return true;
}

void EngineFactPublisher::Emit(const L1Fact type, const std::uint32_t edge_capacity) {
  static_cast<void>(EmitIf(type, edge_capacity, false));
}

void EngineFactPublisher::PublishRunScope(const std::uint64_t run, const RunScopeRead &read) {
  const auto nodes = runs_.find(run);
  // A run's F3 is declared at its OpenRun (before its open_run answer,
  // which precedes its F3, OD-429): a run the publisher was not told of has
  // no subject to publish into.
  if (nodes == runs_.end()) return;
  const auto capacity = cat::FactEdgeCapacity(L1Fact::run_scope, nodes->second);
  Key(L1Fact::run_scope, run);
  static_cast<void>(Subject(L1Fact::run_scope, capacity));
  fbb_.Clear();
  const auto subject = link::CreateRunScopeSubject(fbb_, run);
  const auto value = WriteRunScopeValue(fbb_, read);
  FinishFact(L1Fact::run_scope, link::CreateRunScopeFact(fbb_, subject, value).Union(), capacity);
  Emit(L1Fact::run_scope, capacity);
}

void EngineFactPublisher::PublishStop(const core::StopEventStatusDTO &stop) {
  Key(L1Fact::stop_record, stop.event_id.value());
  fbb_.Clear();
  const auto subject = link::CreateStopRecordSubject(fbb_, stop.event_id.value());
  const auto value = tv::WriteStopStatus(fbb_, stop);
  FinishFact(L1Fact::stop_record, link::CreateStopRecordFact(fbb_, subject, value).Union(), 0U);
  Emit(L1Fact::stop_record, 0U);
}

void EngineFactPublisher::PublishOperation(const std::uint64_t request_id, const OperationRead &read) {
  Key(L1Fact::operation_assessment, request_id);
  fbb_.Clear();
  const auto subject = link::CreateRequestSubject(fbb_, request_id);
  const auto operation = tv::WriteOperationTableState(fbb_, read.operation);
  Offset<link::RecoveryAssessment> assessment;
  Offset<flatbuffers::Vector<Offset<link::RecoveryParticipant>>> participants;
  if (read.recovery) {
    assessment = tv::WriteRecoveryAssessment(fbb_, read.recovery->assessment);
    participants = tv::WriteRecoveryParticipants(fbb_, read.recovery->participants);
  } else {
    participants = fbb_.CreateVector(std::vector<Offset<link::RecoveryParticipant>>{});
  }
  const auto value =
      link::CreateOperationAssessmentValue(fbb_, operation, read.operation_id, assessment, participants, read.resident);
  FinishFact(L1Fact::operation_assessment, link::CreateOperationAssessmentFact(fbb_, subject, value).Union(), 0U);
  Emit(L1Fact::operation_assessment, 0U);
  // Its last row (`resident: false`): the subject is forgotten.
  if (!read.resident) Forget();
}

void EngineFactPublisher::PublishRule(const core::IoRuleStateFactDTO &rule) {
  const auto capacity = cat::FactEdgeCapacity(L1Fact::rule_state, 0U);
  Key(L1Fact::rule_state, 0U, rule.rule_id.value());
  static_cast<void>(Subject(L1Fact::rule_state, capacity));
  fbb_.Clear();
  const auto subject = link::CreateRuleStateSubject(fbb_, fbb_.CreateString(rule.rule_id.value()));
  std::vector<Offset<flatbuffers::String>> keys;
  keys.reserve(rule.read_keys.size());
  for (const auto &key : rule.read_keys) keys.push_back(fbb_.CreateString(key));
  const auto read_keys = fbb_.CreateVector(keys);
  const auto value = link::CreateRuleStateValue(fbb_, NonNegative(rule.changed_at_ns), true, read_keys, rule.sequence,
                                                RuleStateOf(rule.state));
  FinishFact(L1Fact::rule_state, link::CreateRuleStateFact(fbb_, subject, value).Union(), capacity);
  Emit(L1Fact::rule_state, capacity);
}

void EngineFactPublisher::PublishRuleDropped(const std::string &rule_id) {
  const auto capacity = cat::FactEdgeCapacity(L1Fact::rule_state, 0U);
  Key(L1Fact::rule_state, 0U, rule_id);
  static_cast<void>(Subject(L1Fact::rule_state, capacity));
  fbb_.Clear();
  const auto subject = link::CreateRuleStateSubject(fbb_, fbb_.CreateString(rule_id));
  const auto value = link::CreateRuleStateValue(fbb_, flatbuffers::nullopt, false);
  FinishFact(L1Fact::rule_state, link::CreateRuleStateFact(fbb_, subject, value).Union(), capacity);
  Emit(L1Fact::rule_state, capacity);
  Forget();
}

void EngineFactPublisher::PublishActiveTcp(const ActiveTcpRead &read) {
  Key(L1Fact::system_value, kActiveTcpKind, read.component_id);
  // Baseline or change: published only when newer than the one published for
  // its robot. A robot that a Load or Apply replaced starts at its End-effector
  // TCP under a greater registration, with no change event; an older read never
  // replaces a newer change.
  const Held &held = Subject(L1Fact::system_value, 0U);
  if (!held.frame.empty()) {
    const auto *published =
        link::GetL1Frame(held.frame.data())->message_as_fact()->fact_as_system_value()->value_as_active_tcp();
    if (std::pair(published->registration_generation(), published->sequence()) >=
        std::pair(read.registration_generation, read.sequence))
      return;
  }
  fbb_.Clear();
  const auto target = link::CreateComponentReference(fbb_, fbb_.CreateString(read.component_id));
  const auto subject = link::CreateActiveTcpSubject(fbb_, target);
  const auto entry = read.entry ? core::WriteTcpEntryReference(fbb_, *read.entry) : Offset<link::TcpEntryReference>{};
  const auto value = link::CreateActiveTcpValue(fbb_, entry, read.registration_generation, read.sequence);
  FinishFact(L1Fact::system_value,
             link::CreateSystemValueFact(fbb_, link::SystemValueSubject::active_tcp, subject.Union(),
                                         link::SystemValueValue::active_tcp, value.Union())
                 .Union(),
             0U);
  Emit(L1Fact::system_value, 0U);
}

void EngineFactPublisher::PublishGraspLost(const GraspLostRead &read, const bool baseline) {
  Key(L1Fact::system_value, kGraspLostKind, read.component_id, read.command_target_id);
  fbb_.Clear();
  const auto subject = link::CreateGraspLostSubject(fbb_, WriteTarget(fbb_, read.component_id, read.command_target_id));
  const auto object = fbb_.CreateString(read.object);
  const auto sequence = fbb_.CreateString(read.sequence);
  const auto value = link::CreateGraspLostValue(fbb_, object, sequence);
  FinishFact(L1Fact::system_value,
             link::CreateSystemValueFact(fbb_, link::SystemValueSubject::grasp_lost, subject.Union(),
                                         link::SystemValueValue::grasp_lost, value.Union())
                 .Union(),
             0U);
  static_cast<void>(EmitIf(L1Fact::system_value, 0U, baseline));
}

void EngineFactPublisher::PublishIoAnomaly(const IoAnomalyRead &read, const bool baseline) {
  Key(L1Fact::system_value, kIoAnomalyKind, read.component_id);
  fbb_.Clear();
  const auto target = link::CreateComponentReference(fbb_, fbb_.CreateString(read.component_id));
  const auto subject = link::CreateIoAnomalySubject(fbb_, target);
  const auto value = link::CreateIoAnomalyValue(fbb_, read.output_overwritten, read.wrong_io_seq_number,
                                                read.output_externally_set);
  FinishFact(L1Fact::system_value,
             link::CreateSystemValueFact(fbb_, link::SystemValueSubject::io_anomaly, subject.Union(),
                                         link::SystemValueValue::io_anomaly, value.Union())
                 .Union(),
             0U);
  // A baseline only as the subject's first value; a change when it differs.
  static_cast<void>(EmitIf(L1Fact::system_value, 0U, baseline));
}

void EngineFactPublisher::PublishGripperStatus(const GripperStatusRead &read, const bool baseline) {
  const auto capacity = cat::FactEdgeCapacity(L1Fact::gripper_status, 0U);
  Key(L1Fact::gripper_status, 0U, read.component_id, read.command_target_id);
  // A status (baseline or change) is published only when newer than the one
  // published for its subject, so a baseline never replaces a newer change
  // and is not lost behind an older one handed over while it was read.
  Held &held = Subject(L1Fact::gripper_status, capacity);
  if (!held.frame.empty()) {
    const auto *published = link::GetL1Frame(held.frame.data())->message_as_fact()->fact_as_gripper_status();
    if (published != nullptr && published->value()->revision() >= read.revision) return;
  }
  static_cast<void>(baseline);
  fbb_.Clear();
  const auto subject = link::CreateGripperStatusSubject(fbb_, fbb_.CreateString(read.command_target_id),
                                                        fbb_.CreateString(read.component_id));
  const auto configuration_id = fbb_.CreateString(read.active_control_configuration_id);
  const auto source_epoch = fbb_.CreateString(read.source_epoch);
  const auto source_id = fbb_.CreateString(read.source_id);
  const auto source_revision = fbb_.CreateString(read.source_revision);
  const auto value = link::CreateGripperStatusValue(
      fbb_, read.active_control_configuration_generation, configuration_id, read.command_id, read.generation,
      read.grasp_confirmed ? flatbuffers::Optional<bool>(*read.grasp_confirmed) : flatbuffers::Optional<bool>(),
      read.revision, source_epoch, source_id, source_revision, read.state);
  FinishFact(L1Fact::gripper_status, link::CreateGripperStatusFact(fbb_, subject, value).Union(), capacity);
  Emit(L1Fact::gripper_status, capacity);
}

void EngineFactPublisher::PublishResetCapability(const ResetCapabilityRead &read) {
  Key(L1Fact::reset_position_capability, 0U);
  fbb_.Clear();
  const auto subject = link::CreateResetPositionCapabilitySubject(fbb_);
  Offset<link::DeploymentIdentity> identity;
  if (const auto &expected = read.expected_deployment_identity) {
    const auto start = fbb_.CreateString(expected->application_start_id);
    const auto graph = fbb_.CreateString(expected->graph_revision);
    const auto bundle = fbb_.CreateString(expected->retained_bundle_id);
    identity = link::CreateDeploymentIdentity(fbb_, expected->active_publication_generation, start, graph, bundle);
  }
  const auto reason = read.reason ? fbb_.CreateString(*read.reason) : Offset<flatbuffers::String>{};
  const auto value = link::CreateResetPositionCapabilityValue(fbb_, read.available, identity, reason);
  FinishFact(L1Fact::reset_position_capability,
             link::CreateResetPositionCapabilityFact(fbb_, subject, value).Union(), 0U);
  Emit(L1Fact::reset_position_capability, 0U);
}

void EngineFactPublisher::PublishJob(const std::uint64_t request_id, const link::PlanningJobState state) {
  Key(L1Fact::job, request_id);
  fbb_.Clear();
  const auto subject = link::CreateRequestSubject(fbb_, request_id);
  const auto value = link::CreateJobValue(fbb_, state);
  FinishFact(L1Fact::job, link::CreateJobFact(fbb_, subject, value).Union(), 0U);
  Emit(L1Fact::job, 0U);
}

void EngineFactPublisher::PublishWatch(const std::uint64_t request_id, const WatchMet &met) {
  Key(L1Fact::watch_matched, request_id);
  fbb_.Clear();
  const auto subject = link::CreateRequestSubject(fbb_, request_id);
  Offset<void> value;
  link::WatchMatch type = link::WatchMatch::NONE;
  if (const auto *io = std::get_if<core::IoWatchResultDTO>(&met)) {
    type = link::WatchMatch::io;
    value = WriteIoWatchMatch(fbb_, *io).Union();
  } else {
    type = link::WatchMatch::rule;
    value = WriteRuleWatchMatch(fbb_, std::get<core::IoRuleStateFactDTO>(met)).Union();
  }
  FinishFact(L1Fact::watch_matched, link::CreateWatchMatchedFact(fbb_, subject, type, value).Union(), 0U);
  Emit(L1Fact::watch_matched, 0U);
}

void EngineFactPublisher::PublishReady(const std::uint64_t run) {
  // The run-less source between runs is named by a null run (subject 0).
  Key(L1Fact::value_source_ready, run);
  fbb_.Clear();
  const auto subject = link::CreateValueSourceReadySubject(
      fbb_, run == 0U ? flatbuffers::Optional<std::uint64_t>() : flatbuffers::Optional<std::uint64_t>(run));
  const auto value = link::CreateValueSourceReadyValue(fbb_, run);
  FinishFact(L1Fact::value_source_ready, link::CreateValueSourceReadyFact(fbb_, subject, value).Union(), 0U);
  // Published once per pending source (each note its own readiness), so not
  // deduplicated against an earlier readiness of the same run.
  Held &held = Subject(L1Fact::value_source_ready, 0U);
  held.frame.assign(FrameBytes(fbb_));
  static_cast<void>(sink_.publish(held.subject, std::string(FrameBytes(fbb_))));
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_facts
