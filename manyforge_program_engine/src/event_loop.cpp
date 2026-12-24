#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_private_stream/urgent_link.hpp>

#include <poll.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] std::size_t Slot(const LinkId link) noexcept {
  return static_cast<std::size_t>(link);
}

/// The epoll events one wait returns at most (the sources are fixed at
/// start; a source not reported is reported at the next wait).
constexpr int kReadyEvents = 16;

/// The loop's turn counter saturates at 2^53 - 1 (P3's JSON-safe integer).
constexpr std::uint64_t kSaturatedTurns = (std::uint64_t{1} << 53U) - 1U;

/// A kept subject's row that says it is gone: an F6 rule an Apply dropped
/// (`installed: false`), after which the receiver pushes it no more.
[[nodiscard]] bool SaysGone(const LinkFrame &frame) noexcept {
  const auto *fact = frame.l1_fact();
  const auto *rule = fact != nullptr ? fact->fact_as_rule_state() : nullptr;
  return rule != nullptr && !rule->value()->installed();
}

/// The value table a kept subject's fact carries, and its union type
/// (system_value's; 0 otherwise).
[[nodiscard]] std::pair<const void *, std::uint8_t> ValueOf(const LinkFrame &frame) noexcept {
  if (const auto *fact = frame.l2_fact())
    return {fact->fact_as_scene_revision()->value(), 0U};
  const auto *fact = frame.l1_fact();
  switch (fact->fact_type()) {
    case link::L1Fact::run_scope:
      return {fact->fact_as_run_scope()->value(), 0U};
    case link::L1Fact::rule_state:
      return {fact->fact_as_rule_state()->value(), 0U};
    case link::L1Fact::system_value: {
      const auto *system = fact->fact_as_system_value();
      return {system->value(), static_cast<std::uint8_t>(system->value_type())};
    }
    case link::L1Fact::cell:
      return {fact->fact_as_cell()->value(), 0U};
    case link::L1Fact::gripper_status:
      return {fact->fact_as_gripper_status()->value(), 0U};
    case link::L1Fact::reset_position_capability:
      return {fact->fact_as_reset_position_capability()->value(), 0U};
    case link::L1Fact::value_source_ready:
      return {fact->fact_as_value_source_ready()->value(), 0U};
    default:
      return {nullptr, 0U};  // not a kept subject's (SubjectOf)
  }
}

/// The request routes a run can hold at once (N5): the requests its leaves
/// wait for (each wait's inline entries, wait.hpp) and one kept past its
/// result per leaf (`facts_follow_result`).
[[nodiscard]] std::size_t RouteRoom(const RunImage &image) noexcept {
  return RunNodeRoutes(image.leaf_count());
}

/// The run's own owner routes: its Stops' and its work's (RunRoom).
[[nodiscard]] std::size_t RunRoom(const RunImage &image) noexcept {
  return RunStopRoutes(image.leaf_count()) + RunWorkRoutes(image.leaf_count());
}

/// The catalog's engine-wide subjects (subject `{}`).
[[nodiscard]] std::vector<SubjectDeclaration> CatalogSubjects() {
  std::vector<SubjectDeclaration> subjects(3U);
  subjects[0].fact = link::L1Fact::cell;
  subjects[1].fact = link::L1Fact::NONE;  // F17 scene_revision (L2)
  subjects[2].fact = link::L1Fact::reset_position_capability;
  return subjects;
}


/// The fact's name (a static text).
[[nodiscard]] std::string_view FactName(const LinkFrame &frame) {
  return frame.l2_fact() != nullptr ? link::EnumNameL2Fact(link::L2Fact::scene_revision)
                                    : link::EnumNameL1Fact(frame.l1_fact_type());
}

/// A wait's count of ready descriptors. EINTR (the stop signal) ends a wait
/// like an arrival: none ready. Any other failure is thrown, the engine's
/// internal error: waiting again would fail at once, without end.
int Answered(const int count, const char *call) {
  if (count >= 0)
    return count;
  if (errno != EINTR)
    throw std::system_error(errno, std::generic_category(), call);
  return 0;
}

}  // namespace

bool LoopProgress::work_pending() const noexcept {
  if (in_turn.load(std::memory_order_acquire))
    return true;
  const int fd = epoll_fd.load(std::memory_order_acquire);
  if (fd < 0)
    return false;
  pollfd ready{fd, POLLIN, 0};
  return ::poll(&ready, 1U, 0) > 0;
}

EventLoop::EventLoop(const MonotonicClock &clock, LogSink &log, const EngineConfig config)
    : clock_(clock),
      log_(log),
      config_(config),
      epoll_(::epoll_create1(EPOLL_CLOEXEC)),
      // The Stops of no open run hold owner routes: at most kOwnerRoutes.
      outside_(0U, kOwnerRoutes) {
  if (epoll_ < 0)
    throw std::runtime_error(std::string("epoll_create1 failed: ") + std::strerror(errno));
  routes_.Reserve(kOwnerRoutes);
  DeclareSubjects({});
}

EventLoop::~EventLoop() {
  runs_.clear();  // Out of every subject's lists first.
  ::close(epoll_);
}

void EventLoop::AttachLink(const LinkId link, RequestSender &sender) {
  senders_[Slot(link)] = &sender;
  // OD-470 (bo): a receiver attached while runs are open (L3 connecting
  // during a run) learns each open run's room before its first request.
  if (link != LinkId::kExecutionHost)
    for (const auto &record : runs_)
      sender.SendRunCapacity(record->id, static_cast<std::uint32_t>(record->route_room), false);
}

void EventLoop::AddSource(LoopSource &source) {
  epoll_event watched{};
  watched.events = EPOLLIN;
  watched.data.ptr = &source;
  if (::epoll_ctl(epoll_, EPOLL_CTL_ADD, source.fd(), &watched) != 0)
    throw std::runtime_error(std::string("epoll_ctl failed: ") + std::strerror(errno));
  ++sources_;
}

void EventLoop::RemoveSource(LoopSource &source) noexcept {
  if (::epoll_ctl(epoll_, EPOLL_CTL_DEL, source.fd(), nullptr) == 0)
    --sources_;
}

void EventLoop::WatchWritable(LoopSource &source, const bool writable) noexcept {
  epoll_event watched{};
  watched.events = EPOLLIN | (writable ? static_cast<std::uint32_t>(EPOLLOUT) : 0U);
  watched.data.ptr = &source;
  // A modification of a member descriptor fails only without memory (ENOMEM).
  static_cast<void>(::epoll_ctl(epoll_, EPOLL_CTL_MOD, source.fd(), &watched));
}

void EventLoop::SetWakeFd(const int fd) {
  epoll_event watched{};
  watched.events = EPOLLIN;
  watched.data.ptr = nullptr;
  if (::epoll_ctl(epoll_, EPOLL_CTL_ADD, fd, &watched) != 0)
    throw std::runtime_error(std::string("epoll_ctl failed: ") + std::strerror(errno));
  wake_fd_ = fd;
}

void EventLoop::DeclareSubjects(const std::span<const SubjectDeclaration> declared) {
  std::vector<SubjectDeclaration> all = CatalogSubjects();
  all.insert(all.end(), declared.begin(), declared.end());
  std::vector<Subject> subjects;
  subjects.reserve(all.size());
  DenseMap<FactKey, std::uint32_t, FactKeyHash> index;
  index.Reserve(all.size());
  for (auto &declaration : all) {
    const FactKey key = KeyOf(declaration.view());
    if (index.Find(key) != nullptr)
      continue;  // Declared twice.
    Subject subject;
    subject.key = key;
    // A subject declared before keeps its current value.
    if (const std::uint32_t *kept = subject_index_.Find(key))
      subject.latest = std::move(subjects_[*kept].latest);
    subject.declared = std::move(declaration);
    index.Insert(key, static_cast<std::uint32_t>(subjects.size()));
    subjects.push_back(std::move(subject));
  }
  // No run is open at a declaration; any watch left is detached.
  for (auto &subject : subjects_)
    for (FactWatch *list : {subject.waits, subject.observers})
      for (FactWatch *watch = list; watch != nullptr;) {
        FactWatch *const next = watch->next;
        *watch = FactWatch{watch->run, watch->leaf, kNoSlot, nullptr, nullptr};
        watch = next;
      }
  subjects_ = std::move(subjects);
  subject_index_ = std::move(index);
}

EventLoop::RunRecord *EventLoop::Find(const RunId run) noexcept {
  const auto found = std::lower_bound(runs_.begin(), runs_.end(), run,
                                      [](const auto &record, const RunId id) { return record->id < id; });
  return found != runs_.end() && (*found)->id == run ? found->get() : nullptr;
}

const EventLoop::RunRecord *EventLoop::Find(const RunId run) const noexcept {
  return const_cast<EventLoop *>(this)->Find(run);
}

void EventLoop::ReserveRoutes() {
  // Every open run's room, the owner requests', and the routes kept for
  // results still to come (closed runs, forgotten sinks).
  std::size_t room = routes_.size() + kOwnerRoutes;
  for (const auto &record : runs_)
    room += record->route_room + record->run_room;
  routes_.Reserve(room);
}

std::variant<Run *, TypedError> EventLoop::OpenRun(RunSetup setup) {
  const RunId id = setup.program_run_id;
  if (Find(id) != nullptr) {
    link::ErrorDetailsProgramNodeIn details;
    details.program_run_id = static_cast<std::int64_t>(id);
    return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::program_run_id_open, details);
  }
  auto opened = Run::Open(std::move(setup), clock_, *this);
  if (auto *refused = std::get_if<TypedError>(&opened))
    return std::move(*refused);
  auto &run = std::get<std::unique_ptr<Run>>(opened);
  Run *const handle = run.get();
  auto record = std::make_unique<RunRecord>(RunRecord{
      id, std::move(run), LateSeries(id, config_.wake_to_quiescence_budget, config_.late_lines), false,
      std::nullopt, RouteRoom(handle->image()), RunRoom(handle->image()), 0U});
  const auto at = std::lower_bound(runs_.begin(), runs_.end(), id,
                                   [](const auto &open, const RunId other) { return open->id < other; });
  runs_.insert(at, std::move(record));
  // Run open is configuration (C2): the room this run needs is made now,
  // its urgent producer's FIFO too (OD-541 (2)).
  ReserveRoutes();
  producers_.push_back(std::make_unique<UrgentProducer>(id, RunUrgentStops(handle->image().leaf_count())));
  if (ready_ring_.size() < runs_.size()) {
    std::vector<RunId> ring(runs_.size());
    for (std::size_t i = 0U; i < ready_count_; ++i)
      ring[i] = ready_ring_[(ready_head_ + i) % ready_ring_.size()];
    ready_ring_.swap(ring);
    ready_head_ = 0U;
  }
  due_.reserve(runs_.size());
  recipients_.reserve(runs_.size());
  closing_.reserve(2U * runs_.size() + closing_.size());
  // OD-470 (bo): each held L2/L3 receiver learns the run's room before the
  // run is stepped, so the notice precedes every request of the run on it.
  const auto room = static_cast<std::uint32_t>(RouteRoom(handle->image()));
  for (const LinkId link : {LinkId::kManager, LinkId::kModelReceiver})
    if (RequestSender *const sender = senders_[Slot(link)])
      sender->SendRunCapacity(id, room, false);
  WakeRun(id);  // Its root is ready.
  return handle;
}

void EventLoop::CloseRun(const RunId run) {
  if ((advancing_.has_value() && *advancing_ == run) || routing_) {
    // Closed from its own step or from the routing of an arrival: after it.
    deferred_closes_.push_back(run);
    return;
  }
  RunRecord *record = Find(run);
  if (record == nullptr)
    return;
  Log(record->late.End());
  // Its routes stay until their results (the link's record of what is
  // outstanding, N5); those kept past their result for facts go now.
  const auto routes = routes_.entries();
  for (std::size_t i = routes.size(); i-- > 0U;)
    if (!routes[i].value.owner && routes[i].value.run == run && routes[i].value.resulted)
      routes_.EraseAt(i);
  // OD-470 (bo): each L2/L3 receiver is told the run is closed once its
  // last route there is gone: now, or at that route's erasure.
  const auto routes_room = static_cast<std::uint32_t>(record->route_room);
  for (const LinkId link : {LinkId::kManager, LinkId::kModelReceiver}) {
    RequestSender *const sender = senders_[Slot(link)];
    if (sender == nullptr)
      continue;
    if (const std::size_t remaining = RunRoutesOn(run, link); remaining == 0U)
      sender->SendRunCapacity(run, routes_room, true);
    else
      closing_.push_back(Closing{run, link, remaining, routes_room});  // Within the reserved runs.
  }
  // Out of the ready line, the others keeping their order.
  std::size_t kept = 0U;
  for (std::size_t i = 0U; i < ready_count_; ++i) {
    const RunId waiting = ready_ring_[(ready_head_ + i) % ready_ring_.size()];
    if (waiting != run)
      ready_ring_[(ready_head_ + kept++) % ready_ring_.size()] = waiting;
  }
  ready_count_ = kept;
  // Its urgent producer stays until its Stops were sent and accepted.
  for (auto &producer : producers_)
    if (producer->run == run)
      producer->run_closed = true;
  DropIdleProducers();
  runs_.erase(std::find_if(runs_.begin(), runs_.end(), [run](const auto &open) { return open->id == run; }));
}

Run *EventLoop::FindRun(const RunId run) {
  RunRecord *record = Find(run);
  return record == nullptr ? nullptr : record->run.get();
}

LateCounts EventLoop::LateCountsOf(const RunId run) const {
  const RunRecord *record = Find(run);
  return record == nullptr ? LateCounts{} : record->late.counts();
}

// ---------------------------------------------------------------------------
// Stepping.
// ---------------------------------------------------------------------------

void EventLoop::PushReady(const RunId run) {
  ready_ring_[(ready_head_ + ready_count_) % ready_ring_.size()] = run;
  ++ready_count_;
}

RunId EventLoop::PopReady() {
  const RunId run = ready_ring_[ready_head_];
  ready_head_ = (ready_head_ + 1U) % ready_ring_.size();
  --ready_count_;
  return run;
}

void EventLoop::Wake(RunRecord &record, const Nanoseconds at) {
  if (advancing_.has_value() && *advancing_ == record.id)
    return;  // It steps until quiescent.
  if (!record.wake_started.has_value())
    record.wake_started = at;
  if (!record.in_line) {
    record.in_line = true;
    PushReady(record.id);
  }
}

bool EventLoop::StepReady() {
  bool stepped = false;
  while (ready_count_ != 0U) {
    const RunId id = PopReady();
    RunRecord *record = Find(id);
    if (record == nullptr)
      continue;  // Closed while it waited in the line.
    record->in_line = false;
    advancing_ = id;
    record->run->Advance();
    advancing_.reset();
    stepped = true;
    if (!record->in_line && record->wake_started.has_value()) {
      const Nanoseconds span = clock_.Now() - *record->wake_started;
      record->wake_started.reset();
      Log(record->late.Record(span));
    }
  }
  for (std::size_t i = 0U; i < deferred_closes_.size(); ++i)
    CloseRun(deferred_closes_[i]);
  deferred_closes_.clear();
  return stepped;
}

void EventLoop::Settled() {
  routing_ = false;
  for (std::size_t i = 0U; i < deferred_closes_.size(); ++i)
    CloseRun(deferred_closes_[i]);
  deferred_closes_.clear();
  // The runs one arrival woke act in run id order (they were all woken by
  // it: the line was empty before).
  if (ready_count_ > 1U) {
    std::vector<RunId> &ring = ready_ring_;
    std::rotate(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(ready_head_), ring.end());
    ready_head_ = 0U;
    std::sort(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(ready_count_));
  }
  StepReady();
  if (client_ != nullptr)
    client_->OnTurnEnd();
}

bool EventLoop::Turn() {
  WakeDueRuns();
  const bool stepped = StepReady();
  if (client_ != nullptr)
    client_->OnTurnEnd();
  return stepped;
}

std::optional<Nanoseconds> EventLoop::NextDeadline() const {
  if (ready_count_ != 0U)
    return clock_.Now();
  std::optional<Nanoseconds> earliest =
      client_ != nullptr ? client_->Deadline() : std::nullopt;
  for (const auto &record : runs_) {
    const auto deadline = record->run->EarliestDeadline();
    if (!deadline.has_value())
      continue;
    const auto at = record->run->program_clock().MonotonicAt(*deadline);
    if (at.has_value() && (!earliest.has_value() || *at < *earliest))
      earliest = at;
  }
  return earliest;
}

void EventLoop::WakeDueRuns() {
  const Nanoseconds now = clock_.Now();
  due_.clear();
  for (const auto &record : runs_) {
    if (record->in_line)
      continue;
    const auto deadline = record->run->EarliestDeadline();
    if (!deadline.has_value())
      continue;
    const auto at = record->run->program_clock().MonotonicAt(*deadline);
    if (at.has_value() && *at <= now)
      due_.emplace_back(*at, record->id);  // Within the reserved runs.
  }
  std::sort(due_.begin(), due_.end());
  for (const auto &[at, id] : due_)
    if (RunRecord *record = Find(id))
      Wake(*record, at);
}

void EventLoop::Serve(LoopSource *source, const std::uint32_t events) {
  if (source != nullptr) {
    // Readable first (also hang-up and error: the read sees the end), then
    // writable (OD-470 (bj) 132): a source that closed finds nothing kept.
    if ((events & ~static_cast<std::uint32_t>(EPOLLOUT)) != 0U)
      source->OnReadable(*this);
    if ((events & static_cast<std::uint32_t>(EPOLLOUT)) != 0U)
      source->OnWritable(*this);
    return;
  }
  std::uint64_t count = 0U;
  [[maybe_unused]] const auto read = ::read(wake_fd_, &count, sizeof(count));
}

void EventLoop::RunUntil(const std::atomic<bool> &stop, LoopProgress &progress,
                         const std::function<void(core::ErrorDTO)> &on_internal_error) {
  progress.epoll_fd.store(epoll_, std::memory_order_release);
  std::array<epoll_event, kReadyEvents> ready{};
  const auto count_turn = [&progress] {
    const std::uint64_t turns = progress.turns.load(std::memory_order_relaxed);
    if (turns < kSaturatedTurns)
      progress.turns.store(turns + 1U, std::memory_order_release);
  };
  bool faulted = false;
  while (!stop.load(std::memory_order_acquire)) {
    if (faulted) {
      // The engine's state is not trusted after an internal error: no more
      // turns, until the application ends (its wake descriptor only).
      pollfd wake{wake_fd_, POLLIN, 0};
      if (::poll(&wake, wake_fd_ >= 0 ? 1U : 0U, -1) > 0)
        Serve(nullptr, EPOLLIN);
      continue;
    }
    progress.in_turn.store(true, std::memory_order_release);
    std::optional<core::ErrorDTO> failure;
    try {
      Turn();
      int count = Answered(::epoll_wait(epoll_, ready.data(), kReadyEvents, 0), "epoll_wait");
      if (count == 0 && !stop.load(std::memory_order_acquire)) {
        // Idle: wait until the earliest deadline (or an arrival).
        progress.in_turn.store(false, std::memory_order_release);
        const auto deadline = NextDeadline();
        timespec timeout{};
        const timespec *limit = nullptr;
        if (deadline.has_value()) {
          const Nanoseconds remaining = std::max<Nanoseconds>(*deadline - clock_.Now(), 0);
          timeout.tv_sec = static_cast<time_t>(remaining / kSecond);
          timeout.tv_nsec = static_cast<long>(remaining % kSecond);
          limit = &timeout;
        }
        // ppoll keeps the deadline's nanoseconds on every supported kernel
        // (epoll_pwait2 needs Linux 5.11); what arrived is read after it.
        pollfd arrival{epoll_, POLLIN, 0};
        if (Answered(::ppoll(&arrival, 1U, limit, nullptr), "ppoll") > 0)
          count = Answered(::epoll_wait(epoll_, ready.data(), kReadyEvents, 0), "epoll_wait");
        progress.in_turn.store(true, std::memory_order_release);
      }
      for (int i = 0; i < count; ++i)
        Serve(static_cast<LoopSource *>(ready[static_cast<std::size_t>(i)].data.ptr),
              ready[static_cast<std::size_t>(i)].events);
    } catch (const std::exception &error) {
      // A ManyForge typed error keeps its code, reason, details and cause
      // (C18); any other exception is outside text on the internal error.
      failure = core::CauseOf(error, kEngineInternalErrorCode, kEngineProducer);
    } catch (...) {
      failure = core::MakeError(kEngineInternalErrorCode);
    }
    progress.in_turn.store(false, std::memory_order_release);
    count_turn();
    if (failure.has_value()) {
      faulted = true;
      on_internal_error(std::move(*failure));
    }
  }
}

void EventLoop::Log(std::optional<std::string> line) {
  if (line.has_value())
    log_.Warning(codes::kProgramTicksLate, std::move(*line));
}

// ---------------------------------------------------------------------------
// Arrivals.
// ---------------------------------------------------------------------------

std::optional<LinkBreach> EventLoop::Admit(const LinkFrame &frame) {
  using link::ProblemKind;
  const LinkId link = frame.link();
  if (frame.is_accepted()) {
    const std::uint64_t id = *frame.request_id();
    RequestRoute *route = routes_.Find(RequestRef{link, id});
    if (route == nullptr || route->resulted)
      return LinkBreach{"accepted", ProblemKind::unknown_reference};
    if (route->accepted)
      return LinkBreach{"accepted", ProblemKind::duplicate};
    route->accepted = true;
    return std::nullopt;
  }
  if (frame.is_result()) {
    const std::uint64_t id = *frame.request_id();
    const RequestRoute *route = routes_.Find(RequestRef{link, id});
    if (route == nullptr || route->resulted)
      return LinkBreach{"result", ProblemKind::unknown_reference};
    return AdmitToRun(route, frame);
  }
  // A fact (L2's F17 names no request).
  const link::L1Fact kind = frame.l1_fact_type();
  if (kind == link::L1Fact::NONE)
    return std::nullopt;
  const auto rule = engine_link::FactRequestRuleOf(kind);
  if (rule == engine_link::FactRequestRule::kNone)
    return std::nullopt;
  // The schema makes the subject's request id present (RequestSubject).
  const std::uint64_t id = *frame.request_id();
  const RequestRoute *route = routes_.Find(RequestRef{link, id});
  if (rule == engine_link::FactRequestRule::kWhileOpen) {
    if (route == nullptr || route->resulted)
      return LinkBreach{FactName(frame), ProblemKind::stale};  // its request not outstanding
    if (!route->accepted)
      return LinkBreach{FactName(frame), ProblemKind::not_allowed};  // before its request's accepted
  } else if (id > last_sent_[Slot(link)]) {
    return LinkBreach{FactName(frame), ProblemKind::unknown_reference};
  } else if (route != nullptr && !route->resulted && !route->accepted &&
             kind == link::L1Fact::operation_assessment) {
    return LinkBreach{FactName(frame), ProblemKind::not_allowed};  // before its request's accepted
  }
  return AdmitToRun(route, frame);
}

std::optional<LinkBreach> EventLoop::AdmitToRun(const RequestRoute *route, const LinkFrame &frame) {
  // OD-510 (2): what the run keeps of a frame its request routes to it must
  // be within the run's declared capacities; an owner's answer and a frame
  // routed nowhere (Route) are not kept.
  if (route == nullptr || route->owner)
    return std::nullopt;
  RunRecord *record = Find(route->run);
  return record != nullptr ? record->run->Admit(frame) : std::nullopt;
}

void EventLoop::Arrive(const LinkFrame &frame) {
  routing_ = true;
  Route(frame);
  Settled();
}

void EventLoop::Route(const LinkFrame &frame) {
  const auto request = frame.request_id();
  if (frame.is_fact() && !request.has_value()) {
    if (const auto run = frame.run_id()) {
      if (RunRecord *record = Find(*run)) {
        record->run->Arrive(RunEvent(frame));
        Wake(*record, clock_.Now());
      } else if (client_ != nullptr) {
        client_->OnUnroutedRunFact(*run, frame);
      }
      return;
    }
    RouteGlobalFact(frame);
    return;
  }
  if (!request.has_value())
    return;
  const RequestRef ref{frame.link(), *request};
  RequestRoute *route = routes_.Find(ref);
  if (route == nullptr)
    return;  // A fact after its request's release: nothing waits for it.
  route->reserved = false;  // the element sent it
  const bool is_result = frame.is_result();
  if (route->urgent == UrgentState::kLost) {
    // OD-541 (5): its outcome was settled `unknown` at the urgent link's
    // end; a late answer changes nothing.
    if (is_result) {
      const RequestRoute erased = *route;
      routes_.Erase(ref);
      if (erased.owner)
        OwnerRouteErased(erased);
      else
        RouteErased(ref, erased);
    }
    return;
  }
  // A Stop's result frees its producer's slot (L1's frames for it are held
  // until its acceptance, HoldForUrgent; at the urgent link's end a held
  // result is its outcome).
  if (is_result && route->urgent == UrgentState::kAwaiting)
    UrgentRouteEnded(ref.request_id);
  if (route->owner) {
    OwnerAnswerSink *const sink = route->sink;
    if (is_result) {
      if (route->facts_follow_result) {
        route->resulted = true;
      } else {
        const RequestRoute erased = *route;
        routes_.Erase(ref);
        OwnerRouteErased(erased);
      }
    }
    if (sink != nullptr)
      sink->OnAnswer(ref, frame);
    return;
  }
  const RunId run = route->run;
  if (is_result) {
    if (route->facts_follow_result) {
      route->resulted = true;
    } else {
      const RequestRoute erased = *route;
      routes_.Erase(ref);
      RouteErased(ref, erased);
    }
  }
  if (RunRecord *record = Find(run)) {
    record->run->Arrive(RunEvent(frame));
    Wake(*record, clock_.Now());
  }
  // Else its run closed: a late answer changes nothing (E3).
}

/// An engine-wide fact: the client sees every one; a declared subject's
/// observers and waits see it (each run in id order), then its value
/// becomes the subject's current value.
void EventLoop::RouteGlobalFact(const LinkFrame &frame) {
  if (client_ != nullptr)
    client_->OnGlobalFact(frame);
  const auto subject_of = SubjectOf(frame);
  if (!subject_of.has_value())
    return;  // stop_record: not kept.
  const std::uint32_t *slot = subject_index_.Find(KeyOf(*subject_of));
  if (slot == nullptr)
    return;  // Not declared: not kept (B4).
  Subject &subject = subjects_[*slot];
  if (subject.declared.view() != *subject_of)
    return;
  const RunEvent event(frame);
  const Nanoseconds now = clock_.Now();
  // The observers first (they may end their run's tree, which unlinks its
  // waits); judging changes no list.
  for (FactWatch *watch = subject.observers; watch != nullptr;) {
    FactWatch *const next = watch->next;
    if (RunRecord *record = Find(watch->run)) {
      record->run->Observe(event);
      Wake(*record, now);
    }
    watch = next;
  }
  RunRecord *record = nullptr;
  for (FactWatch *watch = subject.waits; watch != nullptr; watch = watch->next) {
    if (record == nullptr || record->id != watch->run)
      record = Find(watch->run);
    if (record == nullptr)
      continue;
    record->run->JudgeWatched(watch->leaf, event);
    Wake(*record, now);
  }
  if (SaysGone(frame)) {
    subject.latest.Clear();
  } else {
    const auto [value, type] = ValueOf(frame);
    subject.latest.Keep(frame.message(), value, type);
  }
}

void EventLoop::ApplyCurrentFacts(const std::string_view message, const link::CurrentFactsResult &result) {
  for (const auto *row : *result.values()) {
    SubjectView subject;
    const void *value = nullptr;
    std::uint8_t type = 0U;
    if (const auto *system = row->current_as_system_value()) {
      subject.fact = link::L1Fact::system_value;
      subject.system = system->subject_type();
      if (const auto *tcp = system->subject_as_active_tcp()) {
        subject.first = tcp->target()->component_id()->string_view();
      } else if (const auto *lost = system->subject_as_grasp_lost()) {
        subject.first = lost->target()->component_id()->string_view();
        subject.second = lost->target()->command_target_id()->string_view();
      } else if (const auto *anomaly = system->subject_as_io_anomaly()) {
        subject.first = anomaly->target()->component_id()->string_view();
      }
      value = system->value();
      type = static_cast<std::uint8_t>(system->value_type());
    } else if (const auto *gripper = row->current_as_gripper_status()) {
      subject.fact = link::L1Fact::gripper_status;
      subject.first = gripper->subject()->component_id()->string_view();
      subject.second = gripper->subject()->command_target_id()->string_view();
      value = gripper->value();
    } else if (const auto *rule = row->current_as_rule_state()) {
      subject.fact = link::L1Fact::rule_state;
      subject.first = rule->subject()->rule_id()->string_view();
      value = rule->value();
    } else {
      continue;
    }
    const std::uint32_t *slot = subject_index_.Find(KeyOf(subject));
    if (slot == nullptr || subjects_[*slot].declared.view() != subject)
      continue;
    // Null: the host holds no value for the subject.
    if (value == nullptr)
      subjects_[*slot].latest.Clear();
    else
      subjects_[*slot].latest.Keep(message, value, type);
  }
}

void EventLoop::LinkClosed(const LinkId link, engine_link::LinkClosed closed) {
  routing_ = true;
  const LinkLost lost{link, std::make_shared<const engine_link::LinkClosed>(std::move(closed))};
  // OD-405: the link's requests are unknown and never re-sent; their routes
  // end. The owner sinks first, in request-id order; then every run.
  lost_owners_.clear();
  const auto routes = routes_.entries();
  for (std::size_t i = routes.size(); i-- > 0U;) {
    if (routes[i].key.link != link)
      continue;
    if (routes[i].value.owner) {
      OwnerRouteErased(routes[i].value);
      if (routes[i].value.sink != nullptr)
        lost_owners_.emplace_back(routes[i].key, routes[i].value.sink);
    }
    routes_.EraseAt(i);
  }
  // OD-541: the queued Stops' routes are gone with L1 (their outcome is
  // the link's); a Stop awaiting acceptance keeps its slot until its
  // acceptance arrives.
  if (link == LinkId::kExecutionHost) {
    outside_.head = outside_.count = 0U;
    for (auto &producer : producers_)
      producer->head = producer->count = 0U;
  }
  // The link is gone: no closing notice is owed on it.
  closing_.erase(std::remove_if(closing_.begin(), closing_.end(),
                                [link](const Closing &closing) { return closing.link == link; }),
                 closing_.end());
  std::sort(lost_owners_.begin(), lost_owners_.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  for (const auto &[request, sink] : lost_owners_)
    sink->OnLinkLost(request, lost);
  recipients_.clear();
  for (const auto &record : runs_)
    recipients_.push_back(record->id);
  const Nanoseconds now = clock_.Now();
  for (std::size_t i = 0U; i < recipients_.size(); ++i)
    if (RunRecord *record = Find(recipients_[i])) {
      record->run->Arrive(RunEvent(lost));
      Wake(*record, now);
    }
  if (client_ != nullptr)
    client_->OnLinkClosed(lost);
  Settled();
}

void EventLoop::OperatorCommandArrived(OperatorCommand command) {
  if (client_ != nullptr)
    client_->OnOperatorCommand(std::move(command));
  Settled();
}

// ---------------------------------------------------------------------------
// RunServices.
// ---------------------------------------------------------------------------

void EventLoop::AddRoute(const RequestRef ref, const RequestRoute route) {
  *routes_.Insert(ref, route).first = route;
  last_sent_[Slot(ref.link)] = std::max(last_sent_[Slot(ref.link)], ref.request_id);
}

void EventLoop::RouteErased(const RequestRef ref, const RequestRoute &route) {
  if (route.owner || ref.link == LinkId::kExecutionHost)
    return;
  for (std::size_t i = 0U; i < closing_.size(); ++i) {
    Closing &closing = closing_[i];
    if (closing.run != route.run || closing.link != ref.link)
      continue;
    if (--closing.remaining == 0U) {
      if (RequestSender *const sender = senders_[Slot(ref.link)])
        sender->SendRunCapacity(closing.run, closing.routes, true);
      closing_.erase(closing_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    return;
  }
}

std::size_t EventLoop::RunRoutesOn(const RunId run, const LinkId link) const {
  std::size_t count = 0U;
  for (const auto &entry : routes_.entries())
    if (!entry.value.owner && entry.value.run == run && entry.key.link == link)
      ++count;
  return count;
}

std::variant<RequestRef, NodeFailure> EventLoop::Send(const RunId run, const NodeAttempt &attempt,
                                                      const OutgoingRequest &request) {
  const LinkId link = request.link();
  RequestSender *const sender = senders_[Slot(link)];
  if (sender == nullptr) {
    return TypedError::Make(LinkConnectionLostCode(link), ErrorReason::no_link_held);
  }
  if (routes_.full()) {
    // C3: the routes are sized from the open runs' images (N5); a run never
    // holds more by construction. Full: a typed refusal, nothing sent.
    return TypedError::Make(codes::kEngineLinkCapacityExceeded, ErrorReason::engine_routes_full);
  }
  RequestRoute route;
  route.run = run;
  route.facts_follow_result = request.facts_follow_result;
  if (IsUrgentStop(request)) {
    // OD-541: a leaf's Stop (`kernel.cell_stop`, `motion.stop_groups`) goes
    // on the urgent link; its answers come on its L1 route as today.
    auto sent = SendUrgent(run, request, route);
    if (auto *error = std::get_if<TypedError>(&sent))
      return std::move(*error);
    return std::get<RequestRef>(sent);
  }
  const link::NodeAddressIn node{attempt.node_attempt_id, attempt.node_instance_id};
  auto sent = sender->Send(request, run, &node);
  if (auto *error = std::get_if<TypedError>(&sent))
    return std::move(*error);
  const RequestRef ref{link, std::get<std::uint64_t>(sent)};
  AddRoute(ref, route);
  return ref;
}

std::variant<RequestRef, TypedError> EventLoop::SendOwnerRequest(std::optional<RunId> run,
                                                                 const OutgoingRequest &request,
                                                                 OwnerAnswerSink &sink) {
  const LinkId link = request.link();
  RequestSender *const sender = senders_[Slot(link)];
  if (sender == nullptr) {
    return TypedError::Make(LinkConnectionLostCode(link), ErrorReason::no_link_held);
  }
  // OD-429: a cycle-scoped host request names no run (the answer still
  // reaches the owner that asked, on an owner route); the catalog column
  // says which.
  if (const auto *l1 = std::get_if<OutgoingRequest::L1>(&request.frame)) {
    const auto *row = link::catalog::L1RowOf(l1->body.type);
    if (row != nullptr && row->cycle_scoped)
      run.reset();
  }
  // OD-495 (8) rule 2, OD-497 (29a): a run's Stops and Program-dependent
  // work take one of its own routes (sized at its open, RunRoom), never a
  // shared owner route.
  RunRecord *const own_run = request.run_work && run.has_value() ? Find(*run) : nullptr;
  if (own_run != nullptr && own_run->run_routes == own_run->run_room) {
    // C3: unreachable while every source keeps its count (RunRoom).
    return TypedError::Make(codes::kEngineLinkCapacityExceeded, ErrorReason::run_routes_full);
  }
  if (own_run == nullptr && owner_routes_ == kOwnerRoutes) {
    // OD-470 (bo): every receiver sized its frame slots from the hello's
    // `owner_routes`; the engine never holds more (C3).
    return TypedError::Make(codes::kEngineLinkCapacityExceeded, ErrorReason::owner_routes_full);
  }
  RequestRoute route;
  route.run = run.value_or(0U);
  route.sink = &sink;
  route.owner = true;
  route.facts_follow_result = request.facts_follow_result;
  route.run_route = own_run != nullptr;
  RequestRef ref{link, 0U};
  if (IsUrgentStop(request)) {
    // OD-541: the run's Stops go on the urgent link, their L1 route added
    // before the send (SendUrgent).
    auto sent = SendUrgent(run, request, route);
    if (auto *error = std::get_if<TypedError>(&sent))
      return std::move(*error);
    ref = std::get<RequestRef>(sent);
  } else {
    auto sent = sender->Send(request, run, nullptr);
    if (auto *error = std::get_if<TypedError>(&sent))
      return std::move(*error);
    ref.request_id = std::get<std::uint64_t>(sent);
    AddRoute(ref, route);
  }
  if (own_run != nullptr)
    ++own_run->run_routes;
  else
    ++owner_routes_;
  return ref;
}

void EventLoop::OwnerRouteErased(const RequestRoute &route) {
  if (!route.run_route) {
    --owner_routes_;
    return;
  }
  // A closed run's own routes are counted in the routes kept (ReserveRoutes).
  if (RunRecord *record = Find(route.run))
    --record->run_routes;
}

void EventLoop::ForgetOwnerSink(const OwnerAnswerSink &sink) {
  // An outstanding request still has one answer; a resulted request was
  // kept only for this sink's facts.
  const auto entries = routes_.entries();
  for (std::size_t i = entries.size(); i-- > 0U;) {
    auto &route = entries[i].value;
    if (route.sink != &sink) continue;
    if (route.resulted) {
      const auto erased = route;
      routes_.EraseAt(i);
      OwnerRouteErased(erased);
    } else {
      route.sink = nullptr;
      route.facts_follow_result = false;
    }
  }
}

std::variant<RequestRef, NodeFailure> EventLoop::Reserve(const RunId run, const bool facts_follow_result) {
  // S5.1 (contract §3.4): a gap effect's id, from L1's own counter (the
  // urgent sender reserves on the L1 port), routed to its run like a sent
  // request; nothing is sent.
  if (urgent_ == nullptr)
    return TypedError::Make(LinkConnectionLostCode(LinkId::kExecutionHost), ErrorReason::no_link_held);
  if (routes_.full())
    return TypedError::Make(codes::kEngineLinkCapacityExceeded, ErrorReason::engine_routes_full);
  auto reserved = urgent_->ReserveL1RequestId();
  if (auto *refused = std::get_if<TypedError>(&reserved))
    return std::move(*refused);
  RequestRoute route;
  route.run = run;
  route.facts_follow_result = facts_follow_result;
  route.reserved = true;
  const RequestRef ref{LinkId::kExecutionHost, std::get<std::uint64_t>(reserved)};
  AddRoute(ref, route);
  return ref;
}

void EventLoop::ReleaseRequest(const RunId run, const RequestRef request) {
  RequestRoute *route = routes_.Find(request);
  if (route == nullptr || route->run != run)
    return;
  if (route->resulted || route->reserved) {
    const RequestRoute erased = *route;
    routes_.Erase(request);
    if (erased.owner)
      OwnerRouteErased(erased);
    else
      RouteErased(request, erased);
  } else {
    route->facts_follow_result = false;  // Its result ends it.
  }
}

const KeptFact *EventLoop::LatestGlobalFact(const FactKey &key) const {
  const std::uint32_t *slot = subject_index_.Find(key);
  if (slot == nullptr || !subjects_[*slot].latest.present())
    return nullptr;
  return &subjects_[*slot].latest;
}

void EventLoop::LinkFact(FactWatch &watch, const FactKey &key, const bool observer) {
  const std::uint32_t *slot = subject_index_.Find(key);
  if (slot == nullptr) {
    watch.slot = kNoSlot;  // Not declared: nothing to watch (B4).
    return;
  }
  Subject &subject = subjects_[*slot];
  FactWatch *&head = observer ? subject.observers : subject.waits;
  // In (run, leaf) order: a walk when the wait starts, never on arrival.
  FactWatch *before = nullptr;
  FactWatch *after = head;
  while (after != nullptr &&
         (after->run < watch.run || (after->run == watch.run && after->leaf < watch.leaf))) {
    before = after;
    after = after->next;
  }
  watch.slot = *slot;
  watch.prev = before;
  watch.next = after;
  if (before == nullptr)
    head = &watch;
  else
    before->next = &watch;
  if (after != nullptr)
    after->prev = &watch;
}

void EventLoop::UnlinkFact(FactWatch &watch) noexcept {
  if (watch.slot == kNoSlot || watch.slot >= subjects_.size())
    return;
  Subject &subject = subjects_[watch.slot];
  FactWatch *&head = watch.leaf == kNoSlot ? subject.observers : subject.waits;
  if (watch.prev == nullptr)
    head = watch.next;
  else
    watch.prev->next = watch.next;
  if (watch.next != nullptr)
    watch.next->prev = watch.prev;
  watch.prev = nullptr;
  watch.next = nullptr;
  watch.slot = kNoSlot;
}

void EventLoop::WakeRun(const RunId run) {
  if (RunRecord *record = Find(run))
    Wake(*record, clock_.Now());
}

// ---------------------------------------------------------------------------
// The urgent link (OD-541, the Engine cross-link).
// ---------------------------------------------------------------------------

bool IsUrgentStop(const OutgoingRequest &request) noexcept {
  const auto *l1 = std::get_if<OutgoingRequest::L1>(&request.frame);
  if (l1 == nullptr)
    return false;
  switch (l1->body.type) {
    case link::L1Request::run_stop_program_run:
    case link::L1Request::run_stop_program_selection:
    case link::L1Request::cell_cell_stop:
      return true;
    default:
      return false;
  }
}

EventLoop::UrgentProducer::UrgentProducer(const RunId producer_run, const std::size_t capacity)
    : run(producer_run), queued(capacity), bytes(capacity * urgent_link::kMaxUrgentCommandBytes) {}

std::span<const std::uint8_t> EventLoop::UrgentProducer::Command(const std::size_t at) const noexcept {
  const std::size_t slot = (head + at) % queued.size();
  return {bytes.data() + slot * urgent_link::kMaxUrgentCommandBytes, queued[slot].size};
}

void EventLoop::UrgentProducer::Push(const std::uint64_t l1_request_id, const RunId stop_run,
                                     const std::span<const std::uint8_t> command) noexcept {
  // The command fits its slot: the sender's command encoder is bounded by
  // kMaxUrgentCommandBytes (UrgentStopPort).
  const std::size_t slot = (head + count) % queued.size();
  queued[slot] = Queued{l1_request_id, stop_run, command.size()};
  std::copy(command.begin(), command.end(), bytes.begin() + static_cast<std::ptrdiff_t>(
                                                                 slot * urgent_link::kMaxUrgentCommandBytes));
  ++count;
}

void EventLoop::UrgentProducer::Pop() noexcept {
  head = (head + 1U) % queued.size();
  --count;
}

EventLoop::UrgentProducer &EventLoop::ProducerOf(const std::optional<RunId> run) noexcept {
  if (run.has_value())
    for (auto &producer : producers_)
      if (producer->run == *run)
        return *producer;
  return outside_;
}

EventLoop::UrgentProducer *EventLoop::AwaitingSeq(const std::uint64_t request_seq) noexcept {
  if (outside_.awaiting.has_value() && outside_.awaiting_seq == request_seq)
    return &outside_;
  for (auto &producer : producers_)
    if (producer->awaiting.has_value() && producer->awaiting_seq == request_seq)
      return producer.get();
  return nullptr;
}

std::variant<RequestRef, TypedError> EventLoop::SendUrgent(const std::optional<RunId> run,
                                                           const OutgoingRequest &request, RequestRoute route) {
  if (urgent_ == nullptr)
    return TypedError::Make(LinkConnectionLostCode(LinkId::kExecutionHost), ErrorReason::no_link_held);
  // The logical L1 route first (the Engine cross-link): its request id is
  // L1's, the host answers `accepted` and `result` on L1 under it.
  auto reserved = urgent_->ReserveL1RequestId();
  if (auto *refused = std::get_if<TypedError>(&reserved))
    return std::move(*refused);
  const RequestRef ref{LinkId::kExecutionHost, std::get<std::uint64_t>(reserved)};
  auto encoded = urgent_->EncodeStop(request, ref.request_id, run);
  if (auto *refused = std::get_if<TypedError>(&encoded))
    return std::move(*refused);
  const std::span<const std::uint8_t> command = std::get<std::span<const std::uint8_t>>(encoded);
  UrgentProducer &producer = ProducerOf(run);
  const RunId correlated = run.value_or(0U);
  if (producer.idle()) {
    route.urgent = UrgentState::kAwaiting;
    AddRoute(ref, route);
    auto sent = urgent_->SendStop(command, ref.request_id, correlated);
    if (auto *refused = std::get_if<TypedError>(&sent)) {
      routes_.Erase(ref);  // Not sent: no answer will come.
      return std::move(*refused);
    }
    producer.awaiting = ref.request_id;
    producer.awaiting_seq = std::get<std::uint64_t>(sent);
    return ref;
  }
  // One Stop of the producer awaits its acceptance: this one waits behind
  // it and the others (FIFO, OD-541 (2)), in the room sized at run open.
  if (producer.count == producer.queued.size()) {
    // C3: unreachable while every source keeps its count (RunUrgentStops).
    return TypedError::Make(codes::kEngineLinkCapacityExceeded, ErrorReason::run_routes_full);
  }
  route.urgent = UrgentState::kQueued;
  AddRoute(ref, route);
  producer.Push(ref.request_id, correlated, command);
  return ref;
}

void EventLoop::SendQueuedUrgent(UrgentProducer &producer) {
  while (!producer.awaiting.has_value() && producer.count != 0U) {
    const UrgentProducer::Queued &next = producer.queued[producer.head];
    RequestRoute *route = routes_.Find(RequestRef{LinkId::kExecutionHost, next.l1_request_id});
    auto sent = urgent_->SendStop(producer.Command(0U), next.l1_request_id, next.run);
    if (std::holds_alternative<TypedError>(sent))
      return;  // The urgent link is closing: its end settles the rest.
    route->urgent = UrgentState::kAwaiting;
    producer.awaiting = next.l1_request_id;
    producer.awaiting_seq = std::get<std::uint64_t>(sent);
    producer.Pop();
  }
}

void EventLoop::UrgentRouteEnded(const std::uint64_t l1_request_id) {
  UrgentProducer *ended = outside_.awaiting == l1_request_id ? &outside_ : nullptr;
  for (std::size_t i = 0U; ended == nullptr && i < producers_.size(); ++i)
    if (producers_[i]->awaiting == l1_request_id)
      ended = producers_[i].get();
  if (ended == nullptr)
    return;
  ended->awaiting.reset();
  SendQueuedUrgent(*ended);
  DropIdleProducers();
}

void EventLoop::DropIdleProducers() noexcept {
  producers_.erase(std::remove_if(producers_.begin(), producers_.end(),
                                  [](const auto &producer) { return producer->run_closed && producer->idle(); }),
                   producers_.end());
}

bool EventLoop::HoldForUrgent(const LinkFrame &frame, LoopSource &source) {
  if (frame.link() != LinkId::kExecutionHost)
    return false;
  const auto request = frame.request_id();
  if (!request.has_value())
    return false;
  const RequestRef ref{LinkId::kExecutionHost, *request};
  const RequestRoute *route = routes_.Find(ref);
  if (route == nullptr || route->urgent != UrgentState::kAwaiting)
    return false;
  // The host answered on L1 before its acceptance reached the engine (two
  // sockets): L1 waits, in order, until the acceptance is read.
  held_ = Held{ref, &source};
  RemoveSource(source);
  return true;
}

void EventLoop::ReleaseHeld(const RequestRef &request) {
  if (!held_.has_value() || held_->request != request)
    return;
  LoopSource *const source = held_->source;
  held_.reset();
  source->OnHeldReleased(*this);
}

bool EventLoop::UrgentAccepted(const std::uint64_t request_seq) {
  UrgentProducer *producer = AwaitingSeq(request_seq);
  if (producer == nullptr)
    return false;
  routing_ = true;
  const RequestRef ref{LinkId::kExecutionHost, *producer->awaiting};
  producer->awaiting.reset();
  // A Stop whose run's L1 link was lost has no route left.
  if (RequestRoute *route = routes_.Find(ref); route != nullptr && route->urgent == UrgentState::kAwaiting)
    route->urgent = UrgentState::kAccepted;
  // The producer's next Stop leaves before anything this acceptance lets on.
  SendQueuedUrgent(*producer);
  DropIdleProducers();
  Settled();
  ReleaseHeld(ref);
  return true;
}

bool EventLoop::UrgentRefused(const std::uint64_t request_seq, const link::LinkError &error) {
  UrgentProducer *producer = AwaitingSeq(request_seq);
  if (producer == nullptr)
    return false;
  const RequestRef ref{LinkId::kExecutionHost, *producer->awaiting};
  producer->awaiting.reset();
  SendQueuedUrgent(*producer);
  DropIdleProducers();
  RequestRoute *route = routes_.Find(ref);
  if (route == nullptr) {
    routing_ = true;
    Settled();
    return true;
  }
  // The refusal is the Stop's L1 result (the host keeps no reservation for
  // it): the route ends as a refused L1 request's, its waiter judges it
  // (C18: the host's typed error whole). A cold path: the frame is built.
  route->urgent = UrgentState::kAccepted;
  std::optional<std::string> refusal = engine_link::EncodeRefusal(engine_link::Link::kL1, ref.request_id, error);
  if (!refusal.has_value())
    // A member over its schema capacity: the host's defect (as a receiver
    // frame over its bound).
    refusal = engine_link::EncodeRefusal(
        engine_link::Link::kL1, ref.request_id,
        engine_link::CodeError(engine_link::kExecutionHostLink.frame_oversized_code, ErrorReason::member_over_capacity,
                               engine_link::kExecutionHostLink.producer));
  const auto frame = LinkFrame::Of(LinkId::kExecutionHost, *refusal);
  Arrive(*frame);
  return true;
}

void EventLoop::SettleUnknown(const RequestRef &ref, RequestRoute &route, const LinkLost &lost) {
  if (route.owner) {
    if (route.sink != nullptr)
      lost_owners_.emplace_back(ref, route.sink);
    route.sink = nullptr;
    return;
  }
  if (RunRecord *record = Find(route.run)) {
    record->run->RequestLost(ref, lost);
    Wake(*record, clock_.Now());
  }
}

void EventLoop::UrgentLinkClosed(engine_link::LinkClosed closed) {
  routing_ = true;
  const LinkLost lost{LinkId::kExecutionHost, std::make_shared<const engine_link::LinkClosed>(std::move(closed))};
  lost_owners_.clear();
  std::optional<RequestRef> consumed;
  const auto settle = [&](UrgentProducer &producer) {
    if (producer.awaiting.has_value()) {
      const RequestRef ref{LinkId::kExecutionHost, *producer.awaiting};
      if (held_.has_value() && held_->request == ref) {
        // Its L1 answer is already here: it is the Stop's outcome (OD-541
        // (5)); the urgent acceptance never comes, so the route counts as
        // accepted (a held `accepted` notice leaves the result to arrive).
        consumed = ref;
        producer.awaiting.reset();
        if (RequestRoute *route = routes_.Find(ref))
          route->urgent = UrgentState::kAccepted;
      } else {
        producer.awaiting.reset();
        if (RequestRoute *route = routes_.Find(ref)) {
          // Sent, its acceptance unseen: `unknown`, never re-sent; L1's late
          // answer for it is dropped (kLost).
          route->urgent = UrgentState::kLost;
          SettleUnknown(ref, *route, lost);
        }
      }
    }
    for (; producer.count != 0U; producer.Pop()) {
      // Never sent: `unknown` as well, its route ends now (no answer comes).
      const RequestRef ref{LinkId::kExecutionHost, producer.queued[producer.head].l1_request_id};
      RequestRoute *route = routes_.Find(ref);
      if (route == nullptr)
        continue;
      RequestRoute erased = *route;
      routes_.Erase(ref);
      if (erased.owner)
        OwnerRouteErased(erased);
      else
        RouteErased(ref, erased);
      SettleUnknown(ref, erased, lost);
    }
  };
  settle(outside_);
  for (auto &producer : producers_)
    settle(*producer);
  DropIdleProducers();
  std::sort(lost_owners_.begin(), lost_owners_.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  for (const auto &[request, sink] : lost_owners_)
    sink->OnLinkLost(request, lost);
  // A component fault (OD-541 (5)): latched as the execution owner's link.
  if (client_ != nullptr)
    client_->OnLinkClosed(lost);
  Settled();
  if (consumed.has_value())
    ReleaseHeld(*consumed);
}

}  // namespace manyforge::program_engine
