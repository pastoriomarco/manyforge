#include "execution_host_engine_facts.hpp"

#include <pthread.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <type_traits>

namespace manyforge::roboplan_backend::host_detail::engine_facts {
namespace {

[[nodiscard]] CanonicalValue Number(const std::uint64_t value) {
  return CanonicalValue(static_cast<double>(value));
}

/// F4's value names an operation the Kernel retired (`resident: false`).
[[nodiscard]] bool Retired(const CanonicalValue::Object &value) {
  for (const auto &[name, member] : value)
    if (name == "resident")
      return member.is_bool() && !member.as_bool();
  return false;
}

/// The kinds, in the order one read sends them (F8, F19, F5, F3, F4, F6, F7
/// and F18 baselines, F9, F1, O20): within one Kernel section's mark the
/// Stop record precedes the scope that names it (contract §4, R3).
constexpr std::array<std::uint32_t, 10U> kKinds{
    core::kFactMarkCell,       core::kFactMarkResetCapability, core::kFactMarkStopRecords,
    core::kFactMarkRunScope,   core::kFactMarkOperations,      core::kFactMarkRuleStates,
    core::kFactMarkBaselines,  core::kFactMarkJobs,            core::kFactMarkWatches,
    core::kFactMarkValueSources};

[[nodiscard]] std::string Key(std::string_view fact, const CanonicalValue::Object &subject) {
  std::string key(fact);
  key.push_back('\n');
  key += content_identity::canonical_json(CanonicalValue(subject));
  return key;
}

}  // namespace

CanonicalValue::Object RequestSubject(const std::uint64_t request_id) {
  return {{"request_id", Number(request_id)}};
}

CanonicalValue::Object RequestIndexSubject(const std::uint64_t request_id,
                                           const std::uint32_t index) {
  return {{"index", CanonicalValue(static_cast<double>(index))},
          {"request_id", Number(request_id)}};
}

EngineFactPublisher::EngineFactPublisher(Source source, Sink sink)
    : source_(std::move(source)), sink_(std::move(sink)) {
  marks_.reserve(core::ExecutionFactMarks::kCapacity);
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

void EngineFactPublisher::Accepted(const std::uint64_t request_id, CanonicalValue::Object value) {
  Push(AcceptedEntry{request_id, std::move(value)});
}

void EngineFactPublisher::Result(const std::uint64_t request_id, CanonicalValue::Object value) {
  Push(ResultEntry{request_id, std::move(value)});
}

void EngineFactPublisher::Refusal(const std::uint64_t request_id, engine_link::LinkError error) {
  Push(ResultEntry{request_id, std::move(error)});
}

void EngineFactPublisher::BindOperation(const std::uint64_t request_id,
                                        const std::uint64_t operation_id) {
  Push(BindOperationEntry{request_id, operation_id});
}

void EngineFactPublisher::BindWatch(const std::uint64_t request_id, WatchRead read) {
  Push(BindWatchEntry{request_id, std::move(read)});
}

void EngineFactPublisher::BindPlanningJob(const std::uint64_t request_id, std::string job_id) {
  Push(BindJobEntry{request_id, std::move(job_id)});
}

void EngineFactPublisher::NoteValueSourcePending(const std::uint64_t program_run_id,
                                                 ReadyProbe probe) {
  Push(PendingSourceEntry{program_run_id, std::move(probe)});
}

void EngineFactPublisher::PushElementFact(const std::string_view fact,
                                          CanonicalValue::Object subject,
                                          CanonicalValue::Object value) {
  Push(ElementFactEntry{std::string(fact), std::move(subject), std::move(value)});
}

void EngineFactPublisher::PushChange(const std::string_view fact, CanonicalValue::Object subject,
                                     CanonicalValue::Object value) {
  Push(ChangeEntry{std::string(fact), std::move(subject), std::move(value)});
}

void EngineFactPublisher::CloseRun(const std::uint64_t program_run_id) {
  Push(CloseRunEntry{program_run_id});
}

void EngineFactPublisher::Resync() { Push(ResyncEntry{}); }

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
  // The latest mark of a kind wins its position: a kind is read and sent
  // once, where its last mark (or bind) of this batch stands, never ahead of
  // a frame handed over before that mark.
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
}

void EngineFactPublisher::Publish(const std::uint32_t kinds, const bool last) {
  if (kinds == 0U) return;
  const auto cut = ReadCut(kinds);
  // Handed over while the read ran (the iteration's last step only, so
  // nothing overtakes a frame handed over before): what comes before the
  // first result or bind was decided before what the read shows and goes
  // first (a commit decided before a Stop precedes the Stop's facts, R4); a
  // result may have been decided after a change the read showed and a bind
  // needs its own read: they and everything after them wait for the next
  // iteration, ahead of everything handed over since (R1, R3).
  auto during = last ? Take() : std::deque<Sequenced>{};
  const auto rest = std::find_if(during.begin(), during.end(), [](const Sequenced &item) {
    return std::holds_alternative<ResultEntry>(item.entry) || KindsOf(item.entry) != 0U;
  });
  for (auto item = during.begin(); item != rest; ++item) Process(item->entry);
  SendCut(cut);
  if (rest != during.end()) {
    {
      std::lock_guard lock(mutex_);
      queue_.insert(queue_.begin(), std::make_move_iterator(rest),
                    std::make_move_iterator(during.end()));
    }
    core::execution_fact_marks().Wake();
  }
}

void EngineFactPublisher::Process(Entry &entry) {
  std::visit(
      [this](auto &item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, AcceptedEntry>) {
          static_cast<void>(sink_.accepted(item.request_id, std::move(item.value)));
        } else if constexpr (std::is_same_v<T, ResultEntry>) {
          // R1, R7: the request's own facts first, read now; none after.
          RefreshRequest(item.request_id);
          if (auto *value = std::get_if<CanonicalValue::Object>(&item.outcome))
            static_cast<void>(sink_.result(item.request_id, std::move(*value)));
          else
            static_cast<void>(sink_.refusal(
                item.request_id, std::move(std::get<engine_link::LinkError>(item.outcome))));
          const auto subject = RequestSubject(item.request_id);
          watches_.erase(item.request_id);
          Forget(kWatchMatched, subject);
          for (auto job = jobs_.begin(); job != jobs_.end();) {
            if (job->second == item.request_id) {
              job = jobs_.erase(job);
            } else {
              ++job;
            }
          }
          Forget(kJob, subject);
          // F4 stays bound until the operation retires (OD-396).
        } else if constexpr (std::is_same_v<T, BindOperationEntry>) {
          operations_[item.request_id] = item.operation_id;
        } else if constexpr (std::is_same_v<T, BindWatchEntry>) {
          watches_[item.request_id] = std::move(item.read);  // R7: read at its position
        } else if constexpr (std::is_same_v<T, BindJobEntry>) {
          jobs_[item.job_id] = item.request_id;
        } else if constexpr (std::is_same_v<T, PendingSourceEntry>) {
          pending_sources_[item.program_run_id] = std::move(item.probe);
        } else if constexpr (std::is_same_v<T, ElementFactEntry>) {
          // An element's event, sent as it is: each one is its own state
          // change (no coalescing across two commits).
          static_cast<void>(
              sink_.fact(std::move(item.fact), std::move(item.subject), std::move(item.value)));
        } else if constexpr (std::is_same_v<T, ChangeEntry>) {
          // OD-422 (2): every change, in its order; the subject's last sent
          // value follows it, so the cut never repeats it.
          if (NewerRevision(Key(item.fact, item.subject), item.value))
            SendIfChanged(item.fact, std::move(item.subject), std::move(item.value));
        } else if constexpr (std::is_same_v<T, CloseRunEntry>) {
          pending_sources_.erase(item.program_run_id);
          Forget(kRunScope, {{"program_run_id", Number(item.program_run_id)}});
          if (scope_run_ == item.program_run_id) scope_run_.reset();
        } else if constexpr (std::is_same_v<T, ResyncEntry>) {
          // The engine link is (again) held: every subject is sent anew at
          // this position (a full read, KindsOf).
          last_sent_.clear();
          last_revision_.clear();
          newest_stop_pushed_.reset();
          open_stops_.clear();
        }
      },
      entry);
}

void EngineFactPublisher::RefreshRequest(const std::uint64_t request_id) {
  const auto subject = RequestSubject(request_id);
  if (const auto operation = operations_.find(request_id); operation != operations_.end()) {
    auto rows = source_.read_operations({operation->second});
    if (rows.empty()) {
      operations_.erase(operation);
      Forget(kOperationAssessment, subject);
    } else {
      const bool retired = Retired(rows.front().second);
      SendIfChanged(kOperationAssessment, subject, std::move(rows.front().second));
      if (retired) {  // its last F4 (`resident: false`)
        operations_.erase(operation);
        Forget(kOperationAssessment, subject);
      }
    }
  }
  if (const auto watch = watches_.find(request_id); watch != watches_.end()) {
    if (auto met = watch->second()) {
      SendIfChanged(kWatchMatched, subject, std::move(*met));
      watches_.erase(watch);
    }
  }
  if (!jobs_.empty()) {
    for (auto &[job_id, value] : source_.read_jobs()) {
      const auto bound = jobs_.find(job_id);
      if (bound != jobs_.end() && bound->second == request_id)
        SendIfChanged(kJob, subject, std::move(value));
    }
  }
}

EngineFactPublisher::Cut EngineFactPublisher::ReadCut(const std::uint32_t kinds) {
  Cut cut;
  cut.kinds = kinds;
  const auto read = [kinds](const std::uint32_t kind) { return (kinds & kind) != 0U; };
  if (read(core::kFactMarkCell)) cut.cell = source_.read_cell();
  if (read(core::kFactMarkRunScope | core::kFactMarkStopRecords))
    cut.run_scope = source_.read_run_scope();
  // F5: every event since the newest pushed (a few Stops between two reads
  // each get their record), and the open ones again.
  if (read(core::kFactMarkStopRecords))
    if (const auto newest = cut.run_scope.last_stop_event_id) {
      std::uint64_t from = newest_stop_pushed_ ? *newest_stop_pushed_ + 1U : *newest;
      if (*newest >= from && *newest - from >= kMaximumStopRecordsPerCut)
        from = *newest - kMaximumStopRecordsPerCut + 1U;
      std::set<std::uint64_t> ids = open_stops_;
      for (auto id = from; id <= *newest; ++id) ids.insert(id);
      for (const auto id : ids)
        if (auto record = source_.read_stop(id)) cut.stops.emplace_back(id, std::move(*record));
        else open_stops_.erase(id);  // Left the ring.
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
      if (auto ready = probe()) cut.ready.emplace_back(run, std::move(*ready));
  return cut;
}

void EngineFactPublisher::SendCut(const Cut &cut) {
  // F8.
  if (cut.cell) SendIfChanged(kCell, {}, *cut.cell);
  // F19: the baseline, then on every change (latest per subject).
  if (cut.reset_position_capability)
    SendIfChanged(kResetPositionCapability, {}, *cut.reset_position_capability);
  // F5, by event id.
  for (const auto &[id, record] : cut.stops) {
    SendIfChanged(kStopRecord, {{"event_id", Number(id)}}, record);
    // StopEventStatusValue encodes completion as the state token.
    const auto state = std::find_if(record.begin(), record.end(), [](const auto &member) {
      return member.first == "state";
    });
    if (state != record.end() && state->second.is_string() && state->second.as_string() == "complete") {
      // Complete: no later change; not read again.
      open_stops_.erase(id);
      Forget(kStopRecord, {{"event_id", Number(id)}});
    } else {
      open_stops_.insert(id);
    }
    if (!newest_stop_pushed_ || id > *newest_stop_pushed_) newest_stop_pushed_ = id;
  }
  if ((cut.kinds & core::kFactMarkStopRecords) != 0U && cut.run_scope.last_stop_event_id &&
      (!newest_stop_pushed_ || *cut.run_scope.last_stop_event_id > *newest_stop_pushed_))
    newest_stop_pushed_ = cut.run_scope.last_stop_event_id;
  // F3: the claimed run's scope; a run no longer claimed is forgotten.
  if ((cut.kinds & core::kFactMarkRunScope) != 0U) {
    if (scope_run_ && scope_run_ != cut.run_scope.program_run_id)
      Forget(kRunScope, {{"program_run_id", Number(*scope_run_)}});
    scope_run_ = cut.run_scope.program_run_id;
    if (scope_run_)
      SendIfChanged(kRunScope, {{"program_run_id", Number(*scope_run_)}}, cut.run_scope.value);
  }
  // F4, by request id.
  for (const auto &[request_id, operation_id] : cut.queried_operations) {
    const auto bound = operations_.find(request_id);
    if (bound == operations_.end() || bound->second != operation_id) continue;
    const auto found = std::find_if(cut.operations.begin(), cut.operations.end(),
                                    [&](const auto &row) { return row.first == operation_id; });
    const auto subject = RequestSubject(request_id);
    if (found == cut.operations.end()) {
      Forget(kOperationAssessment, subject);
      operations_.erase(bound);
      continue;
    }
    const bool retired = Retired(found->second);
    SendIfChanged(kOperationAssessment, subject, found->second);
    if (retired) {  // its last F4 (`resident: false`): no longer pushed
      Forget(kOperationAssessment, subject);
      operations_.erase(bound);
    }
  }
  // F6. A rule an Apply dropped gets one last row, `installed: false` (the
  // F4 `resident: false` pattern), and is not pushed again.
  if ((cut.kinds & core::kFactMarkRuleStates) != 0U) {
    std::set<std::string> installed;
    for (const auto &[rule_id, value] : cut.rules) {
      SendIfChanged(kRuleState, {{"rule_id", CanonicalValue(rule_id)}}, value);
      installed.insert(rule_id);
    }
    for (const auto &rule_id : rules_)
      if (!installed.contains(rule_id)) {
        const CanonicalValue::Object subject{{"rule_id", CanonicalValue(rule_id)}};
        SendIfChanged(kRuleState, subject, {{"installed", CanonicalValue(false)}});
        Forget(kRuleState, subject);
      }
    rules_ = std::move(installed);
  }
  // F7.
  if (cut.system_values)
    for (const auto &row : *cut.system_values) SendIfNew(kSystemValue, row.subject, row.value);
  // F18: the baseline only; its changes are pushed (OD-422 (1)).
  if (cut.gripper_statuses)
    for (const auto &row : *cut.gripper_statuses) SendIfNew(kGripperStatus, row.subject, row.value);
  // F9: only jobs a request of the engine opened.
  for (const auto &[job_id, value] : cut.jobs)
    if (const auto bound = jobs_.find(job_id); bound != jobs_.end())
      SendIfChanged(kJob, RequestSubject(bound->second), value);
  // F1: once per watch (a met watch stays met at its source).
  for (const auto &[request_id, value] : cut.watches) {
    if (watches_.erase(request_id) == 0U) continue;  // Ended meanwhile.
    SendIfChanged(kWatchMatched, RequestSubject(request_id), value);
  }
  // O20: once per pending source.
  for (const auto &[run, value] : cut.ready) {
    if (pending_sources_.erase(run) == 0U) continue;
    // The run-less source between runs is named by a null run.
    static_cast<void>(sink_.fact(std::string(kValueSourceReady),
                                 {{"program_run_id", run == 0U ? CanonicalValue() : Number(run)}}, value));
  }
}

void EngineFactPublisher::SendIfChanged(const std::string_view fact,
                                        CanonicalValue::Object subject,
                                        CanonicalValue::Object value) {
  auto encoded = content_identity::canonical_json(CanonicalValue(value));
  auto [row, inserted] = last_sent_.try_emplace(Key(fact, subject));
  if (!inserted && row->second == encoded) return;
  row->second = std::move(encoded);
  static_cast<void>(sink_.fact(std::string(fact), std::move(subject), std::move(value)));
}

bool EngineFactPublisher::NewerRevision(const std::string &key,
                                        const CanonicalValue::Object &value) {
  for (const auto &[name, member] : value) {
    if (name != "revision" || !member.is_number()) continue;
    const auto [row, inserted] = last_revision_.try_emplace(key, member.as_number());
    if (inserted) return true;
    if (row->second >= member.as_number()) return false;
    row->second = member.as_number();
    return true;
  }
  return true;
}

void EngineFactPublisher::SendIfNew(const std::string_view fact, CanonicalValue::Object subject,
                                    CanonicalValue::Object value) {
  const auto key = Key(fact, subject);
  // A subject with a `revision` (F18): the cut's value is sent when it is
  // newer than what was sent, so it never replaces a newer change and is not
  // lost behind an older one handed over while the cut was read. Otherwise
  // only as the subject's first value.
  const bool revisioned = std::any_of(value.begin(), value.end(), [](const auto &member) {
    return member.first == "revision" && member.second.is_number();
  });
  if (revisioned ? !NewerRevision(key, value) : last_sent_.contains(key)) return;
  auto [row, inserted] = last_sent_.try_emplace(key);
  row->second = content_identity::canonical_json(CanonicalValue(value));
  static_cast<void>(sink_.fact(std::string(fact), std::move(subject), std::move(value)));
}

void EngineFactPublisher::Forget(const std::string_view fact,
                                 const CanonicalValue::Object &subject) {
  last_sent_.erase(Key(fact, subject));
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_facts
