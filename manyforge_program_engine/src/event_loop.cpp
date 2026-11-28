#include "manyforge_program_engine/event_loop.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] std::size_t Slot(const LinkId link) noexcept {
  return static_cast<std::size_t>(link);
}

/// Contract §1: `attribution` stays where today's command table requires
/// it (manyforge_headless/src/gateway_core.cpp, policies caller, internal
/// only and fixed internal). The engine is the internal owner transport, so
/// it is the internal attribution the gateway gave the runner's requests.
[[nodiscard]] bool HostCommandTakesAttribution(const std::string_view command) noexcept {
  static constexpr std::string_view kCommands[] = {
      "submit",
      "stop",
      "reset",
      "acknowledge_completed",
      "plan_pick",
      "plan_place",
      "publish_program_bbkeys",
      "set_mock_io_run_paused",
      "start_mock_io_node_simulation",
      "end_mock_io_node_simulation",
      "register_io_watch",
      "read_io_watch",
      "release_io_watch",
      "start_program_selection",
      "release_program_selection",
      "stop_program_selection",
      "check_program_node_motion_attention",
      "stop_program_run",
      "release_halt",
      "cell_stop",
      "reset_active_tcp",
  };
  for (const std::string_view taken : kCommands)
    if (taken == command)
      return true;
  return false;
}

void AddHostAttribution(const LinkId link, const std::string_view command,
                        CanonicalValue::Object &members) {
  if (link != LinkId::kExecutionHost || !HostCommandTakesAttribution(command))
    return;
  for (const auto &[name, value] : members)
    if (name == "attribution")
      return;
  members.emplace_back(
      "attribution",
      CanonicalValue(CanonicalValue::Object{{"assurance", CanonicalValue(std::string("unverified"))},
                                            {"principal_id", CanonicalValue()},
                                            {"transport", CanonicalValue(std::string("internal"))}}));
}

}  // namespace

EventLoop::EventLoop(const MonotonicClock &clock, EngineInbox &inbox,
                     LogSink &log, const EngineConfig config)
    : clock_(clock), inbox_(inbox), log_(log), config_(config) {}

EventLoop::~EventLoop() = default;

void EventLoop::AttachLink(const LinkId link, RequestSender &sender) {
  senders_[Slot(link)] = &sender;
}

std::variant<Run *, TypedError> EventLoop::OpenRun(RunSetup setup) {
  const RunId id = setup.program_run_id;
  if (runs_.contains(id)) {
    TypedError refused;
    refused.code = std::string(codes::kProgramCaptureResolutionFailed);
    refused.message = "a run with this program_run_id is already open";
    refused.details = {{"problem", CanonicalValue("program_run_id_open")}};
    return refused;
  }
  auto opened = Run::Open(std::move(setup), clock_, *this);
  if (auto *refused = std::get_if<TypedError>(&opened))
    return std::move(*refused);
  auto &run = std::get<std::unique_ptr<Run>>(opened);
  Run *const handle = run.get();
  runs_.emplace(id, RunRecord{std::move(run),
                              LateSeries(id, config_.wake_to_quiescence_budget,
                                         config_.late_lines),
                              false,
                              std::nullopt,
                              {},
                              {}});
  WakeRun(id);  // Its root is ready.
  return handle;
}

void EventLoop::CloseRun(const RunId run) {
  if (ticking_.has_value() && *ticking_ == run) {
    // Closed from its own tick (the observer): after the tick.
    deferred_closes_.push_back(run);
    return;
  }
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  RunRecord &record = found->second;
  Log(record.late.End());
  for (const auto &request : record.requests)
    routes_.erase(request);
  for (const auto &[key, count] : record.watched) {
    static_cast<void>(count);
    const auto watchers = global_watchers_.find(key);
    if (watchers != global_watchers_.end()) {
      watchers->second.erase(run);
      if (watchers->second.empty())
        global_watchers_.erase(watchers);
    }
  }
  runs_.erase(found);
  // A stale entry in the ready line is skipped when it is reached.
}

Run *EventLoop::FindRun(const RunId run) {
  const auto found = runs_.find(run);
  return found == runs_.end() ? nullptr : found->second.run.get();
}

LateCounts EventLoop::LateCountsOf(const RunId run) const {
  const auto found = runs_.find(run);
  return found == runs_.end() ? LateCounts{} : found->second.late.counts();
}

// ---------------------------------------------------------------------------
// The turn.
// ---------------------------------------------------------------------------

bool EventLoop::Turn() {
  for (auto &item : inbox_.Drain())
    RouteItem(std::move(item));
  WakeDueRuns();
  bool ticked = false;
  while (!ready_line_.empty() && !ticked) {
    const RunId id = ready_line_.front();
    ready_line_.pop_front();
    const auto found = runs_.find(id);
    if (found == runs_.end())
      continue;  // Closed while it waited in the line.
    RunRecord &record = found->second;
    record.in_line = false;
    ticking_ = id;
    record.run->Tick();
    ticking_.reset();
    ticked = true;
    if (record.in_line)
      continue;  // Woken during its tick: it is in the line again.
    if (!record.run->Quiescent()) {
      // D19: a run that is not quiescent goes to the back of the line.
      record.in_line = true;
      ready_line_.push_back(id);
    } else if (record.wake_started.has_value()) {
      const Nanoseconds span = clock_.Now() - *record.wake_started;
      record.wake_started.reset();
      Log(record.late.Record(span));
    }
  }
  std::vector<RunId> closes;
  closes.swap(deferred_closes_);
  for (const RunId run : closes)
    CloseRun(run);
  if (client_ != nullptr)
    client_->OnTurnEnd();
  return ticked;
}

std::optional<Nanoseconds> EventLoop::NextDeadline() const {
  if (!ready_line_.empty())
    return clock_.Now();
  std::optional<Nanoseconds> earliest =
      client_ != nullptr ? client_->Deadline() : std::nullopt;
  for (const auto &[id, record] : runs_) {
    static_cast<void>(id);
    const auto deadline = record.run->EarliestDeadline();
    if (!deadline.has_value())
      continue;
    const auto at = record.run->program_clock().MonotonicAt(*deadline);
    if (at.has_value() && (!earliest.has_value() || *at < *earliest))
      earliest = at;
  }
  return earliest;
}

void EventLoop::RunUntil(const std::atomic<bool> &stop, LoopWaiter &waiter) {
  while (!stop.load(std::memory_order_acquire)) {
    if (Turn())
      continue;
    if (stop.load(std::memory_order_acquire))
      break;
    waiter.Wait(NextDeadline());
  }
}

void EventLoop::WakeDueRuns() {
  const Nanoseconds now = clock_.Now();
  std::vector<std::pair<Nanoseconds, RunId>> due;
  for (const auto &[id, record] : runs_) {
    if (record.in_line)
      continue;
    const auto deadline = record.run->EarliestDeadline();
    if (!deadline.has_value())
      continue;
    const auto at = record.run->program_clock().MonotonicAt(*deadline);
    if (at.has_value() && *at <= now)
      due.emplace_back(*at, id);
  }
  std::sort(due.begin(), due.end());
  for (const auto &[at, id] : due)
    Wake(runs_.at(id), id, at);
}

void EventLoop::Wake(RunRecord &record, const RunId run, const Nanoseconds at) {
  if (!record.wake_started.has_value())
    record.wake_started = at;
  if (!record.in_line) {
    record.in_line = true;
    ready_line_.push_back(run);
  }
}

void EventLoop::Log(std::optional<std::string> line) {
  if (line.has_value())
    log_.Warning(codes::kProgramTicksLate, std::move(*line));
}

// ---------------------------------------------------------------------------
// Routing.
// ---------------------------------------------------------------------------

void EventLoop::RouteItem(InboxItem item) {
  const Nanoseconds posted = item.posted_ns;
  if (auto *frame = std::get_if<LinkFrame>(&item.item)) {
    RouteFrame(posted, std::move(*frame));
    return;
  }
  if (auto *lost = std::get_if<LinkLost>(&item.item)) {
    // OD-405: the link's requests are unknown and never re-sent; their
    // routes end. Every run learns of the component fault.
    std::vector<std::pair<RequestRef, OwnerAnswerSink *>> owners;
    for (auto route = routes_.begin(); route != routes_.end();) {
      if (route->first.link == lost->link && route->second.sink != nullptr) {
        owners.emplace_back(route->first, route->second.sink);
        route = routes_.erase(route);
      } else if (route->first.link == lost->link) {
        const auto record = runs_.find(route->second.run);
        if (record != runs_.end())
          record->second.requests.erase(route->first);
        route = routes_.erase(route);
      } else {
        ++route;
      }
    }
    std::vector<RunId> ids;
    ids.reserve(runs_.size());
    for (const auto &[id, record] : runs_) {
      static_cast<void>(record);
      ids.push_back(id);
    }
    for (const auto &[request, sink] : owners)
      sink->OnLinkLost(request, *lost);
    for (const RunId id : ids)
      DeliverTo(id, posted, *lost);
    return;
  }
  if (auto *operator_command = std::get_if<OperatorCommand>(&item.item)) {
    if (client_ != nullptr)
      client_->OnOperatorCommand(std::move(*operator_command));
    return;
  }
  auto &command = std::get<Command>(item.item);
  const RunId run = command.program_run_id;
  DeliverTo(run, posted, std::move(command));
}

void EventLoop::RouteFrame(const Nanoseconds posted, LinkFrame frame) {
  const auto request = NamedRequestId(frame.frame);
  if (const auto *fact = std::get_if<engine_link::Fact>(&frame.frame)) {
    if (request.has_value()) {
      const RequestRef ref{frame.link, *request};
      const auto route = routes_.find(ref);
      if (route != routes_.end() && route->second.sink != nullptr)
        route->second.sink->OnAnswer(ref, frame.frame);
      else if (route != routes_.end())
        DeliverTo(route->second.run, posted, std::move(frame));
      return;
    }
    if (const auto run = NamedRunId(*fact)) {
      if (!runs_.contains(*run) && client_ != nullptr)
        client_->OnUnroutedRunFact(*run, *fact);
      DeliverTo(*run, posted, std::move(frame));
      return;
    }
    // Engine-wide: the latest per subject, routed to the runs watching it.
    auto key = MakeFactKey(fact->fact, fact->subject);
    global_facts_[key] = fact->value;
    if (client_ != nullptr)
      client_->OnGlobalFact(*fact);
    const auto watchers = global_watchers_.find(key);
    if (watchers == global_watchers_.end())
      return;
    const std::set<RunId> runs = watchers->second;
    for (const RunId run : runs)
      DeliverTo(run, posted, frame);
    return;
  }
  if (!request.has_value())
    return;
  const RequestRef ref{frame.link, *request};
  const auto route = routes_.find(ref);
  if (route == routes_.end())
    return;  // Its run closed: nothing to change.
  if (OwnerAnswerSink *const sink = route->second.sink) {
    if (std::holds_alternative<engine_link::Result>(frame.frame))
      routes_.erase(route);
    sink->OnAnswer(ref, frame.frame);
    return;
  }
  const RunId run = route->second.run;
  if (std::holds_alternative<engine_link::Result>(frame.frame) &&
      !route->second.facts_follow_result) {
    routes_.erase(route);
    const auto record = runs_.find(run);
    if (record != runs_.end())
      record->second.requests.erase(ref);
  }
  DeliverTo(run, posted, std::move(frame));
}

void EventLoop::DeliverTo(const RunId run, const Nanoseconds posted,
                          RunEvent event) {
  const auto found = runs_.find(run);
  if (found == runs_.end())
    return;
  found->second.run->Deliver(std::move(event));
  Wake(found->second, run, posted);
}

// ---------------------------------------------------------------------------
// RunServices.
// ---------------------------------------------------------------------------

std::variant<RequestRef, NodeFailure> EventLoop::Send(
    const RunId run, const NodeAttempt &attempt, const LinkId link,
    OutgoingRequest request) {
  RequestSender *const sender = senders_[Slot(link)];
  if (sender == nullptr) {
    NodeFailure refused;
    refused.code = std::string(LinkConnectionLostCode(link));
    refused.message = "the engine holds no link to the " +
                      std::string(LinkName(link));
    return refused;
  }
  engine_link::Request frame;
  frame.program_run_id = run;
  frame.node = engine_link::NodeAddress{attempt.node_instance_id,
                                        attempt.node_attempt_id};
  frame.element = std::move(request.element);
  frame.command = std::move(request.command);
  frame.members = std::move(request.members);
  AddHostAttribution(link, frame.command, frame.members);
  auto sent = sender->Send(std::move(frame));
  if (auto *error = std::get_if<engine_link::LinkError>(&sent)) {
    NodeFailure refused;
    refused.code = std::move(error->code);
    refused.message = std::move(error->message);
    refused.details = std::move(error->details);
    refused.producer = std::move(error->producer);
    return refused;
  }
  const RequestRef ref{link, std::get<std::uint64_t>(sent)};
  routes_[ref] = RequestRoute{run, request.facts_follow_result, nullptr};
  const auto record = runs_.find(run);
  if (record != runs_.end())
    record->second.requests.insert(ref);
  return ref;
}

std::variant<RequestRef, TypedError> EventLoop::SendOwnerRequest(
    const std::optional<RunId> run, const LinkId link, OutgoingRequest request,
    OwnerAnswerSink &sink) {
  RequestSender *const sender = senders_[Slot(link)];
  if (sender == nullptr) {
    TypedError refused;
    refused.code = std::string(LinkConnectionLostCode(link));
    refused.message = "the engine holds no link to the " +
                      std::string(LinkName(link));
    return refused;
  }
  engine_link::Request frame;
  frame.program_run_id = run;
  frame.element = std::move(request.element);
  frame.command = std::move(request.command);
  frame.members = std::move(request.members);
  // OD-429: a cycle-scoped host request names no run (the answer still
  // reaches the owner that asked).
  if (link == LinkId::kExecutionHost) {
    const auto *kind = [&]() -> const CanonicalValue * {
      for (const auto &[name, value] : frame.element)
        if (name == "kind")
          return &value;
      return nullptr;
    }();
    if (kind != nullptr && kind->is_string() &&
        engine_link::HostRequestIsCycleScoped(kind->as_string(), frame.command))
      frame.program_run_id.reset();
  }
  AddHostAttribution(link, frame.command, frame.members);
  auto sent = sender->Send(std::move(frame));
  if (auto *error = std::get_if<engine_link::LinkError>(&sent)) {
    TypedError refused;
    refused.code = std::move(error->code);
    refused.message = std::move(error->message);
    refused.details = std::move(error->details);
    refused.producer = std::move(error->producer);
    return refused;
  }
  const RequestRef ref{link, std::get<std::uint64_t>(sent)};
  routes_[ref] = RequestRoute{run.value_or(0U), false, &sink};
  return ref;
}

void EventLoop::ForgetOwnerSink(const OwnerAnswerSink &sink) {
  for (auto route = routes_.begin(); route != routes_.end();) {
    if (route->second.sink == &sink)
      route = routes_.erase(route);
    else
      ++route;
  }
}

void EventLoop::ReleaseRequest(const RunId run, const RequestRef request) {
  const auto route = routes_.find(request);
  if (route == routes_.end() || route->second.run != run ||
      route->second.sink != nullptr)
    return;
  routes_.erase(route);
  const auto record = runs_.find(run);
  if (record != runs_.end())
    record->second.requests.erase(request);
}

const CanonicalValue::Object *EventLoop::LatestGlobalFact(
    const FactKey &key) const {
  const auto found = global_facts_.find(key);
  return found == global_facts_.end() ? nullptr : &found->second;
}

void EventLoop::WatchGlobalFact(const RunId run, const FactKey &key) {
  const auto record = runs_.find(run);
  if (record == runs_.end())
    return;
  if (record->second.watched[key]++ == 0U)
    global_watchers_[key].insert(run);
}

void EventLoop::UnwatchGlobalFact(const RunId run, const FactKey &key) {
  const auto record = runs_.find(run);
  if (record == runs_.end())
    return;
  const auto watched = record->second.watched.find(key);
  if (watched == record->second.watched.end())
    return;
  if (--watched->second != 0U)
    return;
  record->second.watched.erase(watched);
  const auto watchers = global_watchers_.find(key);
  if (watchers != global_watchers_.end()) {
    watchers->second.erase(run);
    if (watchers->second.empty())
      global_watchers_.erase(watchers);
  }
}

void EventLoop::WakeRun(const RunId run) {
  const auto found = runs_.find(run);
  if (found != runs_.end())
    Wake(found->second, run, clock_.Now());
}

}  // namespace manyforge::program_engine
