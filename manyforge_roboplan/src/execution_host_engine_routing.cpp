#include "execution_host_engine_routing.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <set>
#include <thread>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_routing {
namespace {

constexpr std::string_view kInvalidCode = "execution_command_invalid";
constexpr std::string_view kCapacityExceededCode = "engine_link_capacity_exceeded";
constexpr std::string_view kDeviceStalledCode = "io_device_stalled";

using CapacityElement = link::ErrorDetailsSizeLimitElement;

/// The details' element name for a capacity row's kind (today's
/// L1ElementName text, typed).
CapacityElement CapacityElementOf(const ElementKind kind) noexcept {
  switch (kind) {
    case ElementKind::kTarget: return CapacityElement::target;
    case ElementKind::kDataExchange: return CapacityElement::data_exchange;
    case ElementKind::kIo: return CapacityElement::io;
    case ElementKind::kRules: return CapacityElement::rules;
    case ElementKind::kValues: return CapacityElement::values;
    case ElementKind::kFrames: return CapacityElement::frames;
    case ElementKind::kPlanner: return CapacityElement::planner;
    case ElementKind::kPerception: return CapacityElement::perception;
    case ElementKind::kSimulator: return CapacityElement::simulator;
    case ElementKind::kRun: return CapacityElement::run;
    case ElementKind::kCell: break;
  }
  return CapacityElement::cell;
}

/// O10's row: one writing node or trigger on one device, in one run.
struct WriterKey {
  std::optional<std::uint64_t> program_run_id;
  std::string device;
  std::string writer;
  friend auto operator<=>(const WriterKey &, const WriterKey &) = default;
};

/// The capacity row of an element: a target's own row (the capture names
/// targets).
ElementKey CapacityKey(const ElementKey &element) {
  switch (element.kind) {
    case ElementKind::kTarget:
      return element;
    case ElementKind::kIo:
    case ElementKind::kPerception:
      return ElementKey{element.kind, element.component_id, {}};
    default:
      return ElementKey{element.kind, {}, {}};
  }
}

/// The pool's order key: send order per element; a planning job is its own
/// element (the planner keeps no order between jobs, contract §2 "Pool").
ElementKey PoolKey(const RoutedRequest &routed) {
  if (routed.element.kind == ElementKind::kPlanner)
    return ElementKey{ElementKind::kPlanner, {}, std::to_string(routed.request.request_id())};
  return CapacityKey(routed.element);
}

/// `close_run`'s `accepted`, sent on arrival before its line takes it (the
/// empty `{}` of today, l1_values.fbs `CloseRunAccepted`). A cold row: its
/// encoder gets its space as the frame is built (OD-470 (u)).
std::string CloseRunAccepted(const std::uint64_t request_id) {
  link::CloseRunAcceptedIn value;
  link::L1AcceptedFrameIn accepted;
  accepted.request_id = request_id;
  accepted.value = {link::L1Accepted::run_close_run, &value};
  link::L1FrameIn root;
  root.message = {link::L1Message::accepted, &accepted};
  link::Encoder encoder(link::catalog::kL1FrameAnswerBytes, link::catalog::kL1FrameAnswerOffsets, false);
  encoder.Begin();
  const auto bytes = encoder.Finish(link::Encode(encoder, root), link::L1FrameIdentifier());
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

}  // namespace

Refusal Refusal::Invalid(std::string path, const link::ProblemKind problem) {
  Refusal refusal;
  refusal.code_ = kInvalidCode;
  refusal.arm_ = link::ErrorDetails::program_run;
  refusal.text_ = std::move(path);
  refusal.problem_kind_ = problem;
  return refusal;
}

Refusal Refusal::CapacityExceeded(const link::ErrorReason reason, const std::int64_t bound,
                                  const ElementKind element) {
  Refusal refusal;
  refusal.code_ = kCapacityExceededCode;
  refusal.reason_ = reason;
  refusal.arm_ = link::ErrorDetails::size_limit;
  refusal.number_ = bound;
  refusal.element_ = element;
  return refusal;
}

void Refusal::NameTarget(const ElementKey &row) {
  if (row.kind != ElementKind::kTarget) return;
  text_.reserve(row.component_id.size() + 1U + row.command_target_id.size());
  text_ = row.component_id;
  text_ += '/';
  text_ += row.command_target_id;
}

Refusal Refusal::DeviceStalled(std::string component_id, const std::int64_t outstanding) {
  Refusal refusal;
  refusal.code_ = kDeviceStalledCode;
  refusal.arm_ = link::ErrorDetails::io_signal;
  refusal.text_ = std::move(component_id);
  refusal.number_ = outstanding;
  return refusal;
}

const LinkErrorIn &Refusal::in() {
  error_.code = code_;
  error_.reason = reason_;
  error_.producer = engine_link::kExecutionHostReceiver.producer;
  switch (arm_) {
    case link::ErrorDetails::size_limit:
      capacity_.bound = number_;
      capacity_.element = CapacityElementOf(element_);
      if (!text_.empty()) capacity_.key = text_;
      error_.details = {arm_, &capacity_};
      break;
    case link::ErrorDetails::io_signal:
      stalled_.component_id = text_;
      stalled_.outstanding = number_;
      error_.details = {arm_, &stalled_};
      break;
    default:
      problem_.path = text_;
      problem_.problem = problem_kind_;
      invalid_.problem = &problem_;
      error_.details = {link::ErrorDetails::program_run, &invalid_};
      break;
  }
  return error_;
}

std::variant<RoutedRequest, Refusal> ParseRoutedRequest(ReceivedRequest request) {
  const link::L1RequestFrame &frame = *request.l1();
  const auto *row = link::catalog::L1RowOf(frame.body_type());
  if (row == nullptr)
    return Refusal::Invalid("body", link::ProblemKind::unsupported);
  const ElementKind kind = row->element;
  const std::string_view element_name = link::catalog::L1ElementName(kind);
  ElementKey element{kind, {}, {}};
  const bool targeted = kind == ElementKind::kTarget;
  const bool component = targeted || kind == ElementKind::kIo ||
                         kind == ElementKind::kDataExchange || kind == ElementKind::kPerception;
  // A member the kind does not take, or an empty one, is invalid.
  const auto take = [](const flatbuffers::String *value, const bool taken, std::string &into) {
    if (value == nullptr) return true;
    if (!taken || value->size() == 0U) return false;
    into = value->str();
    return true;
  };
  if (!take(frame.element()->component_id(), component, element.component_id) ||
      !take(frame.element()->command_target_id(), targeted, element.command_target_id))
    return Refusal::Invalid(std::string(row->command) + "." + std::string(element_name),
                            link::ProblemKind::invalid_value);
  if ((component && element.component_id.empty()) ||
      (targeted && element.command_target_id.empty()))
    return Refusal::Invalid(std::string(row->command) + "." + std::string(element_name),
                            link::ProblemKind::missing);
  return RoutedRequest{std::move(request), std::move(element), row};
}

RunCapacities SizeRunCapacities(const core::ProgramExecutionTableDTO &table,
                                const CapacityInputs inputs) {
  RunCapacities capacities;
  const bool look_ahead = inputs.look_ahead_motions > 0U;
  capacities.any_node = table.nodes.size() * kOutstandingPerAddressingNode;
  capacities.run_scope = kRunScopeRequests + capacities.any_node;
  std::set<ElementKey> moving_robots;
  for (const auto &node : table.nodes) {
    std::set<ElementKey> named;
    std::set<ElementKey> moved;
    for (const auto &effect : node.target_effects) {
      ElementKey key{ElementKind::kTarget, effect.target.component_id.value(),
                     effect.target.command_target_id.value()};
      if (effect.effectful) moved.insert(key);
      named.insert(std::move(key));
    }
    for (const auto &signal : node.signal_references)
      named.insert(ElementKey{ElementKind::kIo, signal.component_id.value(), {}});
    for (const auto &key : named) capacities.addressed[key] += kOutstandingPerAddressingNode;
    if (!look_ahead) continue;
    for (const auto &key : moved) {
      capacities.addressed[key] += kOutstandingPerPreparedMotion;
      moving_robots.insert(key);
    }
  }
  for (const auto &robot : moving_robots) capacities.addressed[robot] += kOutstandingPerArmedRobot;
  return capacities;
}

std::size_t CapacityOf(const RunCapacities &capacities,
                       const link::catalog::CapacityClass capacity_class,
                       const ElementKey &element) {
  switch (capacity_class) {
    case link::catalog::CapacityClass::kAddressed: {
      const auto row = capacities.addressed.find(CapacityKey(element));
      return row == capacities.addressed.end() ? 0U : row->second;
    }
    case link::catalog::CapacityClass::kRunScope:
      return capacities.run_scope;
    case link::catalog::CapacityClass::kAnyNode:
    case link::catalog::CapacityClass::kUncounted:
      break;
  }
  return capacities.any_node;
}

std::size_t PlannerPoolWorkers() noexcept {
  return std::max<std::size_t>(1U, std::thread::hardware_concurrency());
}

// ---------------------------------------------------------------------------

namespace {

struct LineItem {
  std::uint64_t request_id{};
  std::optional<RoutedRequest> routed;
  std::optional<Reply> reply;
  /// An element's own device write (EnqueueDeviceWrite).
  std::function<void()> write;
  std::optional<WriterKey> writer;
};

struct Line {
  std::deque<LineItem> queue;
  std::condition_variable_any ready;
  std::jthread worker;
};

struct PoolItem {
  std::uint64_t order{};
  PoolClass pool_class{PoolClass::kStart};
  /// A routed request and its reply, or the Kernel's posted Prepare
  /// (`PlanningPool`, OD-418 (1)): exactly one of the two.
  std::optional<RoutedRequest> routed;
  std::optional<Reply> reply;
  std::function<void()> work;
  bool discarded{};
};

}  // namespace

struct RouterState {
  EngineRequestRouter::Sink sink;
  EngineRequestRouter::Handlers handlers;

  std::mutex mutex;
  struct RunRow {
    RunCapacities capacities;
    std::map<ElementKey, std::size_t> outstanding;
  };
  std::map<std::uint64_t, RunRow> runs;
  std::map<ElementKey, std::size_t> outside_run;
  std::map<WriterKey, std::size_t> writes;
  std::map<std::string, std::size_t> device_writes;
  std::set<std::string> stalled;

  std::map<ElementKey, std::unique_ptr<Line>> lines;

  std::map<ElementKey, std::deque<PoolItem>> pool_queues;
  struct Busy {
    std::uint64_t preparation{};
    std::optional<std::uint64_t> run;
  };
  std::map<ElementKey, Busy> pool_busy;
  std::map<std::uint64_t, std::stop_source> pool_running;
  std::uint64_t next_order{};
  std::condition_variable_any pool_ready;
  std::vector<std::jthread> pool_workers;
  /// Set by the router's destructor: the Kernel's port posts no more.
  bool closed{};

  /// O10 then the capacity row, under `mutex`. Sets `newly_stalled` when
  /// this refusal made the device count as stalled.
  std::optional<Refusal> AdmitLocked(const ReplyTicket &ticket, const std::optional<WriterKey> &writer,
                                     std::optional<std::string> &newly_stalled) {
    if (writer) {
      const auto row = writes.find(*writer);
      if (row != writes.end() && row->second >= kOutstandingWritesPerWriter) {
        if (stalled.insert(writer->device).second) newly_stalled = writer->device;
        return Refusal::DeviceStalled(writer->device, static_cast<std::int64_t>(row->second));
      }
    }
    if (ticket.capacity) {
      std::size_t bound = kOutsideRunOutstanding;
      std::map<ElementKey, std::size_t> *rows = &outside_run;
      if (ticket.program_run_id) {
        const auto run = runs.find(*ticket.program_run_id);
        if (run == runs.end()) {
          return Refusal::CapacityExceeded(link::ErrorReason::run_capacities_not_open, 0,
                                           ticket.capacity->kind);
        }
        bound = CapacityOf(run->second.capacities, ticket.capacity_class, *ticket.capacity);
        rows = &run->second.outstanding;
      }
      const auto row = rows->find(*ticket.capacity);
      const std::size_t outstanding = row == rows->end() ? 0U : row->second;
      if (outstanding >= bound) {
        return Refusal::CapacityExceeded(link::ErrorReason::element_capacity_reached,
                                         static_cast<std::int64_t>(bound), ticket.capacity->kind);
      }
      ++(*rows)[*ticket.capacity];
    }
    if (writer) {
      ++writes[*writer];
      ++device_writes[writer->device];
    }
    return std::nullopt;
  }

  /// One write ended; the device's name when its stall cleared.
  std::optional<std::string> ReleaseWriteLocked(const WriterKey &writer) {
    if (const auto row = writes.find(writer); row != writes.end() && --row->second == 0U)
      writes.erase(row);
    const auto device = device_writes.find(writer.device);
    if (device == device_writes.end() || --device->second != 0U) return std::nullopt;
    device_writes.erase(device);
    if (stalled.erase(writer.device) == 0U) return std::nullopt;
    return writer.device;
  }

  // Cancel the speculative work before a Start waits behind it. Queued
  // requests still receive their own result, without entering the planner.
  std::stop_source DiscardLocked(const ElementKey &key, std::uint64_t id = 0,
                                 std::optional<std::uint64_t> run = {}) {
    if (const auto queue = pool_queues.find(key); queue != pool_queues.end()) {
      for (auto &item : queue->second) {
        if (item.pool_class == PoolClass::kPreparation &&
            (!id || (item.routed->request.request_id() == id &&
                     item.routed->request.program_run_id() == run)))
          item.discarded = true;
      }
    }
    const auto busy = pool_busy.find(key);
    if (busy != pool_busy.end() && busy->second.preparation &&
        (!id || (id == busy->second.preparation && run == busy->second.run)))
      return pool_running.at(busy->second.preparation);
    return std::stop_source(std::nostopstate);
  }

  /// The best pool item to start: the lowest class, then the earliest,
  /// among elements with nothing running. Bounded by the elements queued.
  std::map<ElementKey, std::deque<PoolItem>>::iterator BestPoolLocked() {
    auto best = pool_queues.end();
    for (auto it = pool_queues.begin(); it != pool_queues.end(); ++it) {
      if (pool_busy.contains(it->first)) continue;
      const auto &head = it->second.front();
      if (best == pool_queues.end() ||
          std::pair(head.pool_class, head.order) <
              std::pair(best->second.front().pool_class, best->second.front().order))
        best = it;
    }
    return best;
  }
};

namespace {

std::optional<WriterKey> WriterOf(const RoutedRequest &routed) {
  if (!routed.row->device_line) return std::nullopt;
  const auto *node = routed.frame().node();
  return WriterKey{routed.request.program_run_id(), routed.element.component_id,
                   node != nullptr ? node->node_instance_id()->str() : std::string{}};
}

void RunLine(RouterState *state, Line *line, const std::stop_token stop) {
  std::unique_lock lock(state->mutex);
  while (true) {
    line->ready.wait(lock, stop, [line] { return !line->queue.empty(); });
    if (stop.stop_requested()) return;
    LineItem item = std::move(line->queue.front());
    line->queue.pop_front();
    lock.unlock();
    std::optional<std::string> settled;
    if (item.write) {
      item.write();
      lock.lock();
      settled = state->ReleaseWriteLocked(*item.writer);
      lock.unlock();
    } else {
      state->handlers.line(std::move(*item.routed), std::move(*item.reply), stop);
    }
    if (settled) state->sink.device_settled(*settled);
    lock.lock();
  }
}

void RunPoolWorker(RouterState *state, const std::stop_token stop) {
  std::unique_lock lock(state->mutex);
  while (true) {
    state->pool_ready.wait(lock, stop,
                           [state] { return state->BestPoolLocked() != state->pool_queues.end(); });
    if (stop.stop_requested()) return;
    const auto best = state->BestPoolLocked();
    const ElementKey key = best->first;
    PoolItem item = std::move(best->second.front());
    best->second.pop_front();
    if (best->second.empty()) state->pool_queues.erase(best);
    auto &busy = state->pool_busy[key];
    if (item.work) {
      // The Kernel's Prepare: no request id, nothing to stop (a Stop of its
      // operation goes to the Kernel, which the Prepare checks first).
      lock.unlock();
      item.work();
      lock.lock();
      state->pool_busy.erase(key);
      state->pool_ready.notify_all();
      continue;
    }
    const std::uint64_t request_id = item.routed->request.request_id();
    const auto running = state->pool_running.emplace(request_id, std::stop_source{}).first;
    if (item.pool_class == PoolClass::kPreparation)
      busy = {request_id, item.routed->request.program_run_id()};
    // There are no callbacks on this fresh source.
    if (item.discarded) running->second.request_stop();
    const std::stop_token item_stop = running->second.get_token();
    lock.unlock();
    state->handlers.pool(std::move(*item.routed), std::move(*item.reply), item_stop);
    lock.lock();
    state->pool_busy.erase(key);
    state->pool_running.erase(request_id);
    // The element's next item, or another waiting for this worker.
    state->pool_ready.notify_all();
  }
}

}  // namespace

// ---------------------------------------------------------------------------

bool Reply::Accepted(std::string frame) const { return state_->sink.frame(std::move(frame)); }

bool Reply::Accepted(const engine_link::SelectionAnswer &selection) const {
  return state_->sink.selection(selection);
}

Reply EngineRequestRouter::UrgentStopReply(const std::uint64_t request_id, const std::uint64_t program_run_id) {
  return Reply(state_, request_id,
               ReplyTicket{program_run_id, std::nullopt, link::catalog::CapacityClass::kUncounted,
                           std::nullopt, {}});
}

bool Reply::Result(std::string frame) {
  if (finished_) return false;
  finished_ = true;
  Release();
  return state_->sink.frame(std::move(frame));
}

bool Reply::Refuse(const LinkErrorIn &error) {
  if (finished_) return false;
  finished_ = true;
  Release();
  return state_->sink.refusal(request_id_, error);
}

void Reply::Release() {
  if (!counted_) return;
  counted_ = false;
  std::optional<std::string> settled;
  {
    std::lock_guard lock(state_->mutex);
    if (ticket_.capacity) {
      auto *rows = &state_->outside_run;
      if (ticket_.program_run_id) {
        const auto run = state_->runs.find(*ticket_.program_run_id);
        rows = run == state_->runs.end() ? nullptr : &run->second.outstanding;
      }
      if (rows != nullptr) {
        if (const auto row = rows->find(*ticket_.capacity); row != rows->end() && --row->second == 0U)
          rows->erase(row);
      }
    }
    if (ticket_.device) {
      settled = state_->ReleaseWriteLocked(
          WriterKey{ticket_.program_run_id, ticket_.device->component_id, ticket_.writer});
    }
  }
  if (settled) state_->sink.device_settled(*settled);
}

EngineRequestRouter::EngineRequestRouter(Sink sink, Handlers handlers,
                                         const std::size_t pool_workers)
    : state_(std::make_shared<RouterState>()) {
  state_->sink = std::move(sink);
  state_->handlers = std::move(handlers);
  state_->pool_workers.reserve(pool_workers);
  for (std::size_t index = 0U; index < pool_workers; ++index) {
    state_->pool_workers.emplace_back([state = state_.get()](const std::stop_token stop) {
      ::pthread_setname_np(::pthread_self(), "mf_plan_pool");
      RunPoolWorker(state, stop);
    });
  }
}

EngineRequestRouter::~EngineRequestRouter() {
  std::vector<std::jthread> workers;
  std::map<ElementKey, std::unique_ptr<Line>> lines;
  std::map<ElementKey, std::deque<PoolItem>> pool_queues;
  {
    std::lock_guard lock(state_->mutex);
    state_->closed = true;
    workers = std::move(state_->pool_workers);
    for (auto &[key, line] : state_->lines) workers.push_back(std::move(line->worker));
  }
  for (auto &worker : workers) worker.request_stop();
  workers.clear();  // joins; no worker runs any more
  {
    std::lock_guard lock(state_->mutex);
    lines = std::move(state_->lines);
    pool_queues = std::move(state_->pool_queues);
  }
  // The dropped items' Replies are destroyed here, outside the lock.
}

void EngineRequestRouter::Route(ReceivedRequest request) {
  const std::uint64_t request_id = request.request_id();
  auto parsed = ParseRoutedRequest(std::move(request));
  if (auto *error = std::get_if<Refusal>(&parsed)) {
    state_->sink.refusal(request_id, error->in());
    return;
  }
  auto routed = std::move(std::get<RoutedRequest>(parsed));
  // `open_run` is the run's first frame: it is counted nowhere (catalog
  // capacity class `uncounted`).
  const auto capacity_class = routed.row->capacity_class;
  const bool counted = capacity_class != link::catalog::CapacityClass::kUncounted;
  const auto writer = WriterOf(routed);
  Reply reply(state_, request_id,
              ReplyTicket{routed.request.program_run_id(),
                            counted ? std::optional(CapacityKey(routed.element)) : std::nullopt,
                            capacity_class,
                            writer ? std::optional(ElementKey{ElementKind::kIo,
                                                              writer->device, {}})
                                   : std::nullopt,
                            writer ? writer->writer : std::string{}});
  Disposition disposition = routed.row->disposition;
  const bool accepts_before_queue = routed.row->body == link::L1Request::run_close_run &&
                                    routed.request.program_run_id().has_value();
  std::optional<Refusal> refusal;
  std::optional<std::string> newly_stalled;
  std::stop_source discarded(std::nostopstate);
  Line *started_line = nullptr;
  {
    std::unique_lock lock(state_->mutex);
    refusal = state_->AdmitLocked(reply.ticket_, writer, newly_stalled);
    if (!refusal && disposition == Disposition::kAtOnceInOrder) {
      // Behind the element's queued or running pool work, else at once (the
      // link thread routes the next request only after this one, so nothing
      // of the element can start in between).
      const ElementKey key = PoolKey(routed);
      disposition = state_->pool_busy.contains(key) || state_->pool_queues.contains(key)
                        ? Disposition::kPool
                        : Disposition::kAtOnce;
    }
    if (!refusal) {
      reply.counted_ = true;
      if (disposition == Disposition::kLine) {
        if (accepts_before_queue) {
          // Close can wait for Kernel retirement on its line. Announce it on
          // arrival, before that line can take it, and outside the router lock.
          lock.unlock();
          static_cast<void>(reply.Accepted(CloseRunAccepted(request_id)));
          lock.lock();
        }
        auto &slot = state_->lines[CapacityKey(routed.element)];
        if (!slot) {
          slot = std::make_unique<Line>();
          started_line = slot.get();
        }
        slot->queue.push_back(LineItem{request_id, std::move(routed), std::move(reply), {}, {}});
        slot->ready.notify_one();
      } else if (disposition == Disposition::kPool) {
        const auto pool_class = routed.row->pool_class;
        const ElementKey key = PoolKey(routed);
        if (key.kind == ElementKind::kTarget && pool_class == PoolClass::kStart)
          discarded = state_->DiscardLocked(key);
        state_->pool_queues[key].push_back(
            PoolItem{state_->next_order++, pool_class, std::move(routed), std::move(reply), {}});
        state_->pool_ready.notify_all();
      }
    }
  }
  if (discarded.stop_possible()) discarded.request_stop();
  if (started_line != nullptr) {
    // Started outside the lock; its first wait sees the queued item.
    started_line->worker = std::jthread([state = state_.get(), started_line](const std::stop_token stop) {
      ::pthread_setname_np(::pthread_self(), "mf_element_line");
      RunLine(state, started_line, stop);
    });
  }
  if (newly_stalled) state_->sink.device_stalled(*newly_stalled);
  if (refusal) {
    // The capacity row's identity, formatted outside the router lock.
    if (reply.ticket_.capacity) refusal->NameTarget(*reply.ticket_.capacity);
    reply.Refuse(refusal->in());
    return;
  }
  if (disposition == Disposition::kAtOnce)
    state_->handlers.at_once(std::move(routed), std::move(reply));
}

void EngineRequestRouter::OpenRun(const std::uint64_t program_run_id, RunCapacities capacities) {
  std::lock_guard lock(state_->mutex);
  state_->runs[program_run_id].capacities = std::move(capacities);
}

void EngineRequestRouter::CloseRun(const std::uint64_t program_run_id) {
  decltype(state_->runs)::node_type closed;  // destroyed after the lock
  {
    std::lock_guard lock(state_->mutex);
    closed = state_->runs.extract(program_run_id);
  }
}

std::optional<std::pair<RoutedRequest, Reply>> EngineRequestRouter::Withdraw(
    const std::uint64_t request_id) {
  std::lock_guard lock(state_->mutex);
  for (auto &[key, line] : state_->lines) {
    for (auto item = line->queue.begin(); item != line->queue.end(); ++item) {
      if (item->request_id != request_id || !item->routed) continue;
      std::pair<RoutedRequest, Reply> withdrawn(std::move(*item->routed), std::move(*item->reply));
      line->queue.erase(item);
      return std::make_optional(std::move(withdrawn));
    }
  }
  for (auto queue = state_->pool_queues.begin(); queue != state_->pool_queues.end(); ++queue) {
    for (auto item = queue->second.begin(); item != queue->second.end(); ++item) {
      if (!item->routed || item->routed->request.request_id() != request_id) continue;
      std::pair<RoutedRequest, Reply> withdrawn(std::move(*item->routed), std::move(*item->reply));
      queue->second.erase(item);
      if (queue->second.empty()) state_->pool_queues.erase(queue);
      return std::make_optional(std::move(withdrawn));
    }
  }
  return std::nullopt;
}

void EngineRequestRouter::CancelPreparation(const ElementKey &element, const std::uint64_t request_id,
                                            const std::uint64_t run) {
  if (!request_id) return;
  std::stop_source discarded(std::nostopstate);
  {
    std::lock_guard lock(state_->mutex);
    discarded = state_->DiscardLocked(element, request_id, run);
  }
  discarded.request_stop();
}

bool EngineRequestRouter::StopInFlight(const std::uint64_t request_id) {
  std::stop_source source;
  {
    std::lock_guard lock(state_->mutex);
    const auto running = state_->pool_running.find(request_id);
    if (running == state_->pool_running.end()) return false;
    source = running->second;
  }
  // Outside the lock: the stop callbacks run here.
  return source.request_stop();
}

bool EngineRequestRouter::PoolRunningForTest(const std::uint64_t request_id) const {
  std::lock_guard lock(state_->mutex);
  return state_->pool_running.contains(request_id);
}

namespace {

/// The Kernel's port onto the pool. Memory only under the router lock.
class RouterPlanningPool final : public core::IPlanningPool {
 public:
  explicit RouterPlanningPool(std::shared_ptr<RouterState> state) : state_(std::move(state)) {}

  bool Post(const core::PlanningPoolElement &element,
            std::function<void()> work) noexcept override {
    const ElementKey key{ElementKind::kTarget, element.controllable_component_id.value(),
                         element.command_target_id.value()};
    std::unique_lock lock(state_->mutex);
    if (state_->closed) return false;
    auto discarded = state_->DiscardLocked(key);
    state_->pool_queues[key].push_back(PoolItem{state_->next_order++, PoolClass::kStart,
                                                std::nullopt, std::nullopt, std::move(work)});
    state_->pool_ready.notify_all();
    lock.unlock();
    discarded.request_stop();
    return true;
  }

 private:
  std::shared_ptr<RouterState> state_;
};

}  // namespace

std::shared_ptr<core::IPlanningPool> EngineRequestRouter::PlanningPool() const {
  return std::make_shared<RouterPlanningPool>(state_);
}

std::optional<Refusal> EngineRequestRouter::EnqueueDeviceWrite(
    const std::string &device_component_id, const std::optional<std::uint64_t> program_run_id,
    std::string writer, std::function<void()> write) {
  const WriterKey key{program_run_id, device_component_id, std::move(writer)};
  std::optional<Refusal> refusal;
  std::optional<std::string> newly_stalled;
  Line *started_line = nullptr;
  {
    std::lock_guard lock(state_->mutex);
    refusal = state_->AdmitLocked(
        ReplyTicket{program_run_id, std::nullopt, link::catalog::CapacityClass::kUncounted,
                    std::nullopt, {}},
        key, newly_stalled);
    if (!refusal) {
      auto &slot = state_->lines[ElementKey{ElementKind::kIo, device_component_id, {}}];
      if (!slot) {
        slot = std::make_unique<Line>();
        started_line = slot.get();
      }
      slot->queue.push_back(LineItem{0U, std::nullopt, std::nullopt, std::move(write), key});
      slot->ready.notify_one();
    }
  }
  if (started_line != nullptr) {
    started_line->worker = std::jthread([state = state_.get(), started_line](const std::stop_token stop) {
      ::pthread_setname_np(::pthread_self(), "mf_element_line");
      RunLine(state, started_line, stop);
    });
  }
  if (newly_stalled) state_->sink.device_stalled(*newly_stalled);
  return refusal;
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_routing
