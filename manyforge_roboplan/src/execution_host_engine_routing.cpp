#include "execution_host_engine_routing.hpp"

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

LinkError HostError(const std::string_view code, std::string message,
                    CanonicalValue::Object details) {
  return LinkError{std::string(code), std::move(message), std::move(details),
                   std::string(engine_link::kExecutionHostReceiver.producer)};
}

LinkError Invalid(std::string message, CanonicalValue::Object details = {}) {
  return HostError(kInvalidCode, std::move(message), std::move(details));
}

/// O10's row: one writing node or trigger on one device, in one run.
struct WriterKey {
  std::optional<std::uint64_t> program_run_id;
  std::string device;
  std::string writer;
  friend auto operator<=>(const WriterKey &, const WriterKey &) = default;
};

/// The capacity row of an element: a gripper shares its target's row (the
/// capture names targets, not element kinds).
ElementKey CapacityKey(const ElementKey &element) {
  switch (element.kind) {
    case ElementKind::kRobot:
    case ElementKind::kGripper:
      return ElementKey{ElementKind::kRobot, element.component_id, element.command_target_id};
    case ElementKind::kIo:
      return ElementKey{ElementKind::kIo, element.component_id, {}};
    default:
      return ElementKey{element.kind, {}, {}};
  }
}

/// The pool's order key: send order per element; a planning job is its own
/// element (the planner keeps no order between jobs, contract §2 "Pool").
ElementKey PoolKey(const RoutedRequest &routed) {
  if (routed.element.kind == ElementKind::kPlanner)
    return ElementKey{ElementKind::kPlanner, {}, std::to_string(routed.request.request_id)};
  return CapacityKey(routed.element);
}

}  // namespace

std::string_view ElementKindName(const ElementKind kind) noexcept {
  switch (kind) {
    case ElementKind::kRobot: return "robot";
    case ElementKind::kGripper: return "gripper";
    case ElementKind::kIo: return "io";
    case ElementKind::kRules: return "rules";
    case ElementKind::kValues: return "values";
    case ElementKind::kFrames: return "frames";
    case ElementKind::kPlanner: return "planner";
    case ElementKind::kSimulator: return "simulator";
    case ElementKind::kRun: return "run";
    case ElementKind::kCell: return "cell";
  }
  return {};
}

std::optional<ElementKind> ParseElementKind(const std::string_view name) noexcept {
  for (const auto kind : {ElementKind::kRobot, ElementKind::kGripper, ElementKind::kIo,
                          ElementKind::kRules, ElementKind::kValues, ElementKind::kFrames,
                          ElementKind::kPlanner, ElementKind::kSimulator, ElementKind::kRun,
                          ElementKind::kCell}) {
    if (ElementKindName(kind) == name) return kind;
  }
  return std::nullopt;
}

std::optional<Route> RouteOf(const ElementKind kind, const std::string_view command) noexcept {
  const auto any_of = [command](std::initializer_list<std::string_view> names) {
    return std::find(names.begin(), names.end(), command) != names.end();
  };
  constexpr Route at_once{Disposition::kAtOnce, PoolClass::kStart, false};
  constexpr Route line{Disposition::kLine, PoolClass::kStart, false};
  constexpr Route start{Disposition::kPool, PoolClass::kStart, false};
  switch (kind) {
    case ElementKind::kRobot:
      // Contract §2: admission, cancel, Stop, arm and disarm at once;
      // planning on the pool.
      if (any_of({"stop", "cancel", "arm", "disarm", "discard_preparation", "watch_value"}))
        return at_once;
      if (any_of({"submit", "reset", "apply_operation_recovery"}))
        return start;
      if (command == "prepare") return Route{Disposition::kPool, PoolClass::kPreparation, false};
      return std::nullopt;
    case ElementKind::kGripper:
      // Servo: as a robot without Prepare and Arm. Pneumatic: one request on
      // the gripper's line; its valves enter the device lines (S1.7).
      if (any_of({"stop", "cancel", "query_target", "watch_gripper_status", "follow",
                  "unfollow"}))
        return at_once;
      if (any_of({"submit", "reset", "apply_operation_recovery"})) return start;
      if (command == "gripper_command") return line;
      return std::nullopt;
    case ElementKind::kIo:
      // One line per device for writes; reads and watches never wait
      // behind a write.
      if (command == "set_io_output" || command == "set_io_outputs")
        return Route{Disposition::kLine, PoolClass::kStart, true};
      if (any_of({"query_target", "register_io_watch", "release_io_watch", "follow",
                  "unfollow", "clear_outside_change", "cancel"}))
        return at_once;
      return std::nullopt;
    case ElementKind::kRules:
      if (any_of({"set_rule_active", "reset_rule_activation", "watch_value", "follow",
                  "unfollow", "cancel"}))
        return at_once;
      return std::nullopt;
    case ElementKind::kValues:
      // Sequence order per run (`program_bbkey_publication.v2`).
      if (command == "publish_program_bbkeys") return line;
      if (any_of({"watch_value", "follow", "unfollow", "cancel"})) return at_once;
      return std::nullopt;
    case ElementKind::kFrames:
      if (command == "query_target") return at_once;
      return std::nullopt;
    case ElementKind::kPlanner:
      if (any_of({"plan_pick", "plan_place"}))
        return Route{Disposition::kPool, PoolClass::kBackground, false};
      if (any_of({"cancel", "release_planning_job"})) return at_once;
      return std::nullopt;
    case ElementKind::kSimulator:
      if (any_of({"simulation_reset", "simulation_set_state", "simulation_step",
                  "simulation_set_entity_pose"}))
        return line;
      if (command == "cancel") return at_once;
      return std::nullopt;
    case ElementKind::kRun:
      if (command == "close_run") return line;
      if (command == "read_manual_handover") return at_once;  // a read: never waits
      if (any_of({"open_run", "start_program_selection",
                  "release_program_selection", "release_halt", "stop_program_run",
                  "stop_program_selection", "set_mock_io_run_paused",
                  "check_program_node_motion_attention", "reset", "cell_admission_acquire",
                  "cell_admission_release", "reset_active_tcp", "targets"}))
        return at_once;
      // Moves the robots: the planning pool, never the reader (OD-119).
      if (command == "reset_robot_position") return start;
      return std::nullopt;
    case ElementKind::kCell:
      if (command == "cell_stop") return at_once;
      return std::nullopt;
  }
  return std::nullopt;
}

std::variant<RoutedRequest, LinkError> ParseRoutedRequest(Request request) {
  const auto *kind_value = [&]() -> const CanonicalValue * {
    for (const auto &[name, value] : request.element)
      if (name == "kind") return &value;
    return nullptr;
  }();
  if (kind_value == nullptr || !kind_value->is_string())
    return Invalid("the engine-link request names no element kind");
  const auto kind = ParseElementKind(kind_value->as_string());
  CanonicalValue::Object details{{"command", CanonicalValue(request.command)},
                                 {"element", CanonicalValue(kind_value->as_string())}};
  if (!kind)
    return Invalid("the execution host serves no element of this kind", std::move(details));
  ElementKey element{*kind, {}, {}};
  const bool targeted = *kind == ElementKind::kRobot || *kind == ElementKind::kGripper;
  const bool component = targeted || *kind == ElementKind::kIo;
  for (const auto &[name, value] : request.element) {
    if (name == "kind") continue;
    const bool known = (component && name == "component_id") ||
                       (targeted && name == "command_target_id");
    if (!known || !value.is_string() || value.as_string().empty())
      return Invalid("the engine-link request's element has an invalid member",
                     std::move(details));
    (name == "component_id" ? element.component_id : element.command_target_id) =
        value.as_string();
  }
  if ((component && element.component_id.empty()) ||
      (targeted && element.command_target_id.empty()))
    return Invalid("the engine-link request's element misses a member", std::move(details));
  const auto route = RouteOf(*kind, request.command);
  if (!route)
    return Invalid("the element serves no such engine-link command", std::move(details));
  return RoutedRequest{std::move(request), std::move(element), *route};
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
      ElementKey key{ElementKind::kRobot, effect.target.component_id.value(),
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

std::size_t CapacityOf(const RunCapacities &capacities, const ElementKey &element) {
  switch (element.kind) {
    case ElementKind::kRobot:
    case ElementKind::kGripper:
    case ElementKind::kIo: {
      const auto row = capacities.addressed.find(CapacityKey(element));
      return row == capacities.addressed.end() ? 0U : row->second;
    }
    case ElementKind::kRun:
      return capacities.run_scope;
    default:
      return capacities.any_node;
  }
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
  std::set<ElementKey> pool_busy;
  std::map<std::uint64_t, std::stop_source> pool_running;
  std::uint64_t next_order{};
  std::condition_variable_any pool_ready;
  std::vector<std::jthread> pool_workers;
  /// Set by the router's destructor: the Kernel's port posts no more.
  bool closed{};

  /// O10 then the capacity row, under `mutex`. Sets `newly_stalled` when
  /// this refusal made the device count as stalled.
  std::optional<LinkError> AdmitLocked(const ReplyTicket &ticket, const std::optional<WriterKey> &writer,
                                       std::optional<std::string> &newly_stalled) {
    if (writer) {
      const auto row = writes.find(*writer);
      if (row != writes.end() && row->second >= kOutstandingWritesPerWriter) {
        if (stalled.insert(writer->device).second) newly_stalled = writer->device;
        return HostError(kDeviceStalledCode,
                         "the I/O device has two writes of this node outstanding; it counts "
                         "as stalled",
                         {{"component_id", CanonicalValue(writer->device)},
                          {"outstanding", CanonicalValue(static_cast<double>(row->second))}});
      }
    }
    if (ticket.capacity) {
      std::size_t bound = kOutsideRunOutstanding;
      std::map<ElementKey, std::size_t> *rows = &outside_run;
      if (ticket.program_run_id) {
        const auto run = runs.find(*ticket.program_run_id);
        if (run == runs.end()) {
          return HostError(kCapacityExceededCode, "the run has no open capacities on this host",
                           {{"bound", CanonicalValue(0.0)},
                            {"element", CanonicalValue(std::string(
                                            ElementKindName(ticket.capacity->kind)))}});
        }
        bound = CapacityOf(run->second.capacities, *ticket.capacity);
        rows = &run->second.outstanding;
      }
      const auto row = rows->find(*ticket.capacity);
      const std::size_t outstanding = row == rows->end() ? 0U : row->second;
      if (outstanding >= bound) {
        return HostError(kCapacityExceededCode,
                         "the request is beyond its element's capacity for this run",
                         {{"bound", CanonicalValue(static_cast<double>(bound))},
                          {"element", CanonicalValue(std::string(
                                          ElementKindName(ticket.capacity->kind)))}});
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
  if (!routed.route.device_write) return std::nullopt;
  return WriterKey{routed.request.program_run_id, routed.element.component_id,
                   routed.request.node ? routed.request.node->node_instance_id : std::string{}};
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
    state->pool_busy.insert(key);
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
    const std::uint64_t request_id = item.routed->request.request_id;
    const auto running = state->pool_running.emplace(request_id, std::stop_source{}).first;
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

bool Reply::Accepted(CanonicalValue::Object value) const {
  for (auto &member : first_answer_) value.push_back(std::move(member));
  first_answer_.clear();
  return state_->sink.accepted(request_id_, std::move(value));
}

bool Reply::Result(CanonicalValue::Object value) {
  if (finished_) return false;
  finished_ = true;
  for (auto &member : first_answer_) value.push_back(std::move(member));
  first_answer_.clear();
  Release();
  return state_->sink.result(request_id_, std::move(value));
}

bool Reply::Refuse(LinkError error) {
  if (finished_) return false;
  finished_ = true;
  // A request refused after the element did something for it (an
  // acknowledged Mock START) names that in the refusal's details.
  for (auto &member : first_answer_) error.details.push_back(std::move(member));
  first_answer_.clear();
  Release();
  return state_->sink.refusal(request_id_, std::move(error));
}

void Reply::AddToFirstAnswer(CanonicalValue::Object members) {
  for (auto &member : members) first_answer_.push_back(std::move(member));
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

void EngineRequestRouter::Route(Request request) {
  const std::uint64_t request_id = request.request_id;
  auto parsed = ParseRoutedRequest(std::move(request));
  if (auto *error = std::get_if<LinkError>(&parsed)) {
    state_->sink.refusal(request_id, std::move(*error));
    return;
  }
  auto routed = std::move(std::get<RoutedRequest>(parsed));
  // `open_run` is the run's first frame: it is counted nowhere.
  const bool counted = routed.request.command != "open_run";
  const auto writer = WriterOf(routed);
  Reply reply(state_, request_id,
              ReplyTicket{routed.request.program_run_id,
                            counted ? std::optional(CapacityKey(routed.element)) : std::nullopt,
                            writer ? std::optional(ElementKey{ElementKind::kIo,
                                                              writer->device, {}})
                                   : std::nullopt,
                            writer ? writer->writer : std::string{}});
  const Disposition disposition = routed.route.disposition;
  const bool accepts_before_queue =
      routed.request.command == "close_run" && routed.request.program_run_id.has_value();
  std::optional<LinkError> refusal;
  std::optional<std::string> newly_stalled;
  Line *started_line = nullptr;
  {
    std::unique_lock lock(state_->mutex);
    refusal = state_->AdmitLocked(reply.ticket_, writer, newly_stalled);
    if (!refusal) {
      reply.counted_ = true;
      if (disposition == Disposition::kLine) {
        if (accepts_before_queue) {
          // Close can wait for Kernel retirement on its line. Announce it on
          // arrival, before that line can take it, and outside the router lock.
          lock.unlock();
          static_cast<void>(reply.Accepted({}));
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
        const auto pool_class = routed.route.pool_class;
        const ElementKey key = PoolKey(routed);
        state_->pool_queues[key].push_back(
            PoolItem{state_->next_order++, pool_class, std::move(routed), std::move(reply), {}});
        state_->pool_ready.notify_all();
      }
    }
  }
  if (started_line != nullptr) {
    // Started outside the lock; its first wait sees the queued item.
    started_line->worker = std::jthread([state = state_.get(), started_line](const std::stop_token stop) {
      ::pthread_setname_np(::pthread_self(), "mf_element_line");
      RunLine(state, started_line, stop);
    });
  }
  if (newly_stalled) state_->sink.device_stalled(*newly_stalled);
  if (refusal) {
    reply.Refuse(std::move(*refusal));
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
      if (!item->routed || item->routed->request.request_id != request_id) continue;
      std::pair<RoutedRequest, Reply> withdrawn(std::move(*item->routed), std::move(*item->reply));
      queue->second.erase(item);
      if (queue->second.empty()) state_->pool_queues.erase(queue);
      return std::make_optional(std::move(withdrawn));
    }
  }
  return std::nullopt;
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
    const ElementKey key{ElementKind::kRobot, element.controllable_component_id.value(),
                         element.command_target_id.value()};
    std::lock_guard lock(state_->mutex);
    if (state_->closed) return false;
    state_->pool_queues[key].push_back(PoolItem{state_->next_order++, PoolClass::kStart,
                                                std::nullopt, std::nullopt, std::move(work)});
    state_->pool_ready.notify_all();
    return true;
  }

 private:
  std::shared_ptr<RouterState> state_;
};

}  // namespace

std::shared_ptr<core::IPlanningPool> EngineRequestRouter::PlanningPool() const {
  return std::make_shared<RouterPlanningPool>(state_);
}

std::optional<LinkError> EngineRequestRouter::EnqueueDeviceWrite(
    const std::string &device_component_id, const std::optional<std::uint64_t> program_run_id,
    std::string writer, std::function<void()> write) {
  const WriterKey key{program_run_id, device_component_id, std::move(writer)};
  std::optional<LinkError> refusal;
  std::optional<std::string> newly_stalled;
  Line *started_line = nullptr;
  {
    std::lock_guard lock(state_->mutex);
    refusal = state_->AdmitLocked(ReplyTicket{program_run_id, std::nullopt, std::nullopt, {}},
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
