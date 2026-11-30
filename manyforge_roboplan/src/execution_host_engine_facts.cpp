#include "execution_host_engine_facts.hpp"

#include <pthread.h>

#include <algorithm>
#include <iterator>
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

EngineFactPublisher::EngineFactPublisher(Source source, Sink sink,
                                         core::ExecutionEventChangeSignal &signal)
    : source_(std::move(source)), sink_(std::move(sink)), signal_(signal) {}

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
  // E6: woken by the Kernel's change signal or a hand-off (which raises it);
  // no period, no deadline. The generation is read before the iteration, so
  // a change made during it wakes the next one.
  std::uint64_t seen = signal_.Generation();
  while (!stop.stop_requested()) {
    const bool again = RunOnce();
    if (again) {
      seen = signal_.Generation();
      continue;
    }
    seen = signal_.WaitAfter(seen, stop);
  }
}

// --- Hand-offs --------------------------------------------------------------

void EngineFactPublisher::Push(Entry entry) {
  {
    std::lock_guard lock(mutex_);
    queue_.push_back(std::move(entry));
  }
  // After the unlock: wakes the publisher (and, at the cost of one re-read,
  // the event stream's writers that share the signal).
  signal_.Notify();
}

std::deque<EngineFactPublisher::Entry> EngineFactPublisher::Take() {
  std::deque<Entry> taken;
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
                                          CanonicalValue::Object value, const bool after_cut) {
  Push(ElementFactEntry{std::string(fact), std::move(subject), std::move(value), after_cut});
}

void EngineFactPublisher::PushChange(const std::string_view fact, CanonicalValue::Object subject,
                                     CanonicalValue::Object value) {
  Push(ChangeEntry{std::string(fact), std::move(subject), std::move(value)});
}

void EngineFactPublisher::CloseRun(const std::uint64_t program_run_id) {
  Push(CloseRunEntry{program_run_id});
}

// --- One iteration ----------------------------------------------------------

bool EngineFactPublisher::AfterCut(const Entry &entry) noexcept {
  if (std::holds_alternative<ResultEntry>(entry)) return true;
  if (const auto *fact = std::get_if<ElementFactEntry>(&entry)) return fact->after_cut;
  return false;
}

bool EngineFactPublisher::RunOnce() {
  again_ = false;
  // 1. What was handed over before this iteration, up to its first frame
  //    that must follow the facts (a result, an `after_cut` fact).
  auto before = Take();
  auto rest = std::find_if(before.begin(), before.end(),
                           [](const Entry &entry) { return AfterCut(entry); });
  for (auto entry = before.begin(); entry != rest; ++entry) Process(*entry);
  // 2. One cut, no publisher lock held.
  const auto cut = ReadCut();
  // 3. What was handed over while the cut was read: decided before what the
  //    cut shows, up to its first result, unless an earlier result waits.
  auto during = Take();
  auto during_rest = during.begin();
  if (rest == before.end()) {
    during_rest = std::find_if(during.begin(), during.end(),
                               [](const Entry &entry) { return AfterCut(entry); });
    for (auto entry = during.begin(); entry != during_rest; ++entry) Process(*entry);
  }
  // 4. The cut's changed subjects.
  SendCut(cut);
  // 5. The rest handed over before the cut, in hand-off order.
  for (; rest != before.end(); ++rest) Process(*rest);
  // A result handed over while the cut was read may have been decided after
  // a Kernel change the cut read before it (a Stop's hold after F3 was read):
  // it waits for the next cut, which shows that change (R1, R3), ahead of
  // everything handed over since.
  if (during_rest != during.end()) {
    {
      std::lock_guard lock(mutex_);
      queue_.insert(queue_.begin(), std::make_move_iterator(during_rest),
                    std::make_move_iterator(during.end()));
    }
    again_ = true;
  }
  return again_;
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
          again_ = true;
        } else if constexpr (std::is_same_v<T, BindWatchEntry>) {
          watches_[item.request_id] = std::move(item.read);
          again_ = true;  // R7: a level already met is pushed right after.
        } else if constexpr (std::is_same_v<T, BindJobEntry>) {
          jobs_[item.job_id] = item.request_id;
          again_ = true;
        } else if constexpr (std::is_same_v<T, PendingSourceEntry>) {
          pending_sources_[item.program_run_id] = std::move(item.probe);
          again_ = true;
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

EngineFactPublisher::Cut EngineFactPublisher::ReadCut() {
  Cut cut;
  cut.cell = source_.read_cell();
  cut.run_scope = source_.read_run_scope();
  // F5: every event since the newest pushed (a few Stops between two cuts
  // each get their record), and the open ones again.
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
  if (!operations_.empty()) {
    std::vector<std::uint64_t> ids;
    ids.reserve(operations_.size());
    cut.queried_operations.reserve(operations_.size());
    for (const auto &[request_id, operation_id] : operations_) {
      cut.queried_operations.emplace_back(request_id, operation_id);
      ids.push_back(operation_id);
    }
    cut.operations = source_.read_operations(ids);
  }
  cut.rules = source_.read_rule_states();
  cut.system_values = source_.read_system_values();
  if (!jobs_.empty()) cut.jobs = source_.read_jobs();
  if (source_.read_gripper_statuses) cut.gripper_statuses = source_.read_gripper_statuses();
  if (source_.read_reset_position_capability)
    cut.reset_position_capability = source_.read_reset_position_capability();
  for (auto &[request_id, read] : watches_)
    if (auto met = read()) cut.watches.emplace_back(request_id, std::move(*met));
  for (auto &[run, probe] : pending_sources_)
    if (auto ready = probe()) cut.ready.emplace_back(run, std::move(*ready));
  return cut;
}

void EngineFactPublisher::SendCut(const Cut &cut) {
  // F8.
  if (cut.cell) SendIfChanged(kCell, {}, *cut.cell);
  // F19: the cut's baseline, then on every change (latest per subject).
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
  if (cut.run_scope.last_stop_event_id &&
      (!newest_stop_pushed_ || *cut.run_scope.last_stop_event_id > *newest_stop_pushed_))
    newest_stop_pushed_ = cut.run_scope.last_stop_event_id;
  // F3: the claimed run's scope; a run no longer claimed is forgotten.
  if (scope_run_ && scope_run_ != cut.run_scope.program_run_id)
    Forget(kRunScope, {{"program_run_id", Number(*scope_run_)}});
  scope_run_ = cut.run_scope.program_run_id;
  if (scope_run_)
    SendIfChanged(kRunScope, {{"program_run_id", Number(*scope_run_)}}, cut.run_scope.value);
  // F4, by request id. A bind handed over during this cut needs its own read.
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
