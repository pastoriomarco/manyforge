#include <manyforge_roboplan/execution_host_support.hpp>

#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/host_error_report.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <thread>

#ifdef __linux__
#include <pthread.h>
#endif

namespace manyforge::roboplan_backend {

// --- WallClock ---

core::TimePoint WallClock::now() const {
  auto tp = std::chrono::steady_clock::now();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             tp.time_since_epoch())
      .count();
}

// --- SimpleScheduler ---

namespace {

core::TimePoint steady_now_ns() {
  auto tp = std::chrono::steady_clock::now();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             tp.time_since_epoch())
      .count();
}

// Typed containment reason for a throwing callback on a Stop/safety-path
// lane; empty for the lanes that only log and continue.
std::string_view safety_path_fault_reason(core::SchedulerPriority priority) {
  switch (priority) {
    case core::SchedulerPriority::ControllerCommand:
      return "scheduler_controller_command_callback_exception";
    case core::SchedulerPriority::RuntimeSafety:
      return "scheduler_runtime_safety_callback_exception";
    case core::SchedulerPriority::StopControl:
      return "scheduler_stop_control_callback_exception";
    case core::SchedulerPriority::Lifecycle:
    case core::SchedulerPriority::Monitoring:
    case core::SchedulerPriority::Background:
      return {};
  }
  return "scheduler_unknown_lane_callback_exception";
}

// History's record of a lane's first throw, with the exception whole; one per
// lane, so a repeating throw cannot flood. A contained lane's later throws are
// counted by the Kernel internal fault (`later_count` in the runtime-fault
// status), which carries no exception text.
void report_scheduler_callback_exception(core::SchedulerPriority priority,
                                         std::optional<core::ErrorDTO> thrown) {
  const std::string_view lane = core::scheduler_priority_name(priority);
  link::ErrorDetailsExecutionTimingT details;
  details.element = std::string(lane);
  RecordHostCondition(core::LogText("scheduler_lane:", lane),
                  core::MakeError(core::error_codes::kInternalError, std::move(details)),
                  core::LogSeverity::kError, std::move(thrown));
}

}  // namespace

// --- SimpleScheduler::Wake (OD-499 (51) (h)) ---

class SimpleScheduler::Wake final
    : public core::IScheduledWake,
      public std::enable_shared_from_this<SimpleScheduler::Wake> {
 public:
  Wake(Worker& worker, std::function<void()> callback)
      : worker_(worker), callback_(std::move(callback)) {}

  void post(std::weak_ptr<const void> owner) noexcept override {
    // Posts before the run starts merge into it.
    if (pending_.exchange(true, std::memory_order_acq_rel)) return;
    auto self = weak_from_this().lock();
    {
      std::lock_guard<std::mutex> lock(worker_.mutex);
      if (worker_.wakes_closed || !self) {
        pending_.store(false, std::memory_order_release);
        return;
      }
      queued = std::move(self);
      owner_ = std::move(owner);
      next = nullptr;
      if (worker_.wakes_tail != nullptr)
        worker_.wakes_tail->next = this;
      else
        worker_.wakes_head = this;
      worker_.wakes_tail = this;
      ++worker_.queue_generation;
    }
    worker_.cv.notify_all();
  }

  /// The lane's thread, the wake unlinked: a post from here on makes one
  /// more run; then the callback, if its owner is still there.
  void run() {
    std::weak_ptr<const void> owner;
    {
      std::lock_guard<std::mutex> lock(worker_.mutex);
      owner.swap(owner_);
    }
    pending_.store(false, std::memory_order_release);
    if (const auto held = owner.lock()) callback_();
  }

  /// Guarded by the lane's `mutex`: the next posted wake, and this wake's
  /// hold on itself while linked.
  Wake* next = nullptr;
  std::shared_ptr<Wake> queued;

 private:
  Worker& worker_;
  const std::function<void()> callback_;
  std::atomic<bool> pending_{false};
  /// The posting owner; guarded by the lane's `mutex`.
  std::weak_ptr<const void> owner_;
};

std::shared_ptr<core::IScheduledWake> SimpleScheduler::make_wake(
    std::function<void()> callback, const core::SchedulerPriority priority) {
  return std::make_shared<Wake>(worker_for(priority), std::move(callback));
}

void SimpleScheduler::Worker::unlink_wakes(std::vector<std::shared_ptr<Wake>>& released) {
  for (Wake* wake = wakes_head; wake != nullptr;) {
    Wake* const next = wake->next;
    wake->next = nullptr;
    released.push_back(std::move(wake->queued));
    wake = next;
  }
  wakes_head = nullptr;
  wakes_tail = nullptr;
}

SimpleScheduler::SimpleScheduler() {
  for (std::size_t i = 0; i < workers_.size(); ++i) {
    workers_[i].owner = this;
    workers_[i].priority = core::scheduler_priority_at(i);
    workers_[i].thread_name = [&]() -> const char* {
      switch (core::scheduler_priority_at(i)) {
        case core::SchedulerPriority::ControllerCommand:
          return "mf_sched_ctrl";
        case core::SchedulerPriority::RuntimeSafety:
          return "mf_sched_safe";
        case core::SchedulerPriority::StopControl:
          return "mf_sched_stop";
        case core::SchedulerPriority::Lifecycle:
          return "mf_sched_life";
        case core::SchedulerPriority::Monitoring:
          return "mf_sched_mon";
        case core::SchedulerPriority::Background:
          return "mf_sched_bg";
      }
      return "mf_sched";
    }();
  }
  // Start every worker now, so `schedule()` never creates a thread or waits
  // for one.
  for (auto& worker : workers_) worker.start(&worker);
}

SimpleScheduler::~SimpleScheduler() {
  for (auto& worker : workers_) {
    if (worker.thread.joinable()) {
      worker.thread.request_stop();
      worker.cv.notify_all();
    }
  }
  // Wakes still linked hold themselves: released once their lanes ended.
  std::vector<std::shared_ptr<Wake>> released;
  for (auto& worker : workers_) {
    if (worker.thread.joinable()) worker.thread.join();
    std::lock_guard<std::mutex> lock(worker.mutex);
    worker.unlink_wakes(released);
  }
}

void SimpleScheduler::Worker::start(Worker* self) {
  {
    std::lock_guard<std::mutex> startup_lock(startup_mutex);
    startup_complete = false;
  }
  thread = std::jthread([self](std::stop_token st) { self->worker_loop(st); });
  std::unique_lock<std::mutex> startup_lock(startup_mutex);
  startup_cv.wait(startup_lock, [this]() { return startup_complete; });
}

SimpleScheduler::Worker& SimpleScheduler::worker_for(
    core::SchedulerPriority priority) {
  return workers_[core::scheduler_priority_index(priority)];
}

core::ScheduleHandle SimpleScheduler::schedule(
    core::TimePoint deadline, std::function<void()> callback,
    core::SchedulerPriority priority) {
  auto handle = next_handle_.fetch_add(1);
  Worker& w = worker_for(priority);
  std::unique_lock<std::mutex> registry_lock(registry_mutex_);
  if (admission_closed_) throw std::runtime_error("scheduler admission is closed");
  handle_to_priority_[handle] = RegisteredTask{priority, deadline};
  try {
    std::lock_guard<std::mutex> lock(w.mutex);
    ++w.queue_generation;
    w.tasks.emplace(TaskKey{deadline, handle}, std::move(callback));
  } catch (...) {
    // Allocation can fail while inserting the task; that must not leave a
    // phantom handle that cancel()/diagnostics still consider live.
    handle_to_priority_.erase(handle);
    throw;
  }
  registry_lock.unlock();
  w.cv.notify_all();
  return handle;
}

void SimpleScheduler::close_admission_and_discard() {
  std::array<TaskMap, core::kSchedulerPriorityCount> discarded;
  std::vector<std::shared_ptr<Wake>> released_wakes;
  {
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    admission_closed_ = true;
    for (std::size_t i = 0; i < workers_.size(); ++i) {
      auto& worker = workers_[i];
      std::lock_guard<std::mutex> worker_lock(worker.mutex);
      discarded[i].swap(worker.tasks);
      worker.wakes_closed = true;
      worker.unlink_wakes(released_wakes);
      ++worker.queue_generation;
    }
    handle_to_priority_.clear();
  }
  for (auto& worker : workers_) worker.cv.notify_all();
  // Captured owners are released here, outside all scheduler locks.
}

void SimpleScheduler::cancel(core::ScheduleHandle handle) {
  static_cast<void>(cancel_before_dequeue(handle));
}

bool SimpleScheduler::cancel_before_dequeue(core::ScheduleHandle handle) {
  RegisteredTask registered;
  {
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    auto it = handle_to_priority_.find(handle);
    if (it == handle_to_priority_.end()) {
      return false;  // already fired or never scheduled
    }
    registered = it->second;
    handle_to_priority_.erase(it);
  }
  Worker& w = worker_for(registered.priority);
  decltype(w.tasks)::node_type removed;
  {
    std::lock_guard<std::mutex> lock(w.mutex);
    ++w.queue_generation;
    // Zero when the worker already dequeued it (the registry entry is erased
    // only after the dequeue), so a running callback is never reported removed.
    removed = w.tasks.extract(TaskKey{registered.deadline, handle});
  }
  w.cv.notify_all();
  return !removed.empty();
}

void SimpleScheduler::set_safety_path_fault_sink(
    std::function<void(std::string_view)> sink) {
  std::lock_guard<std::mutex> lock(safety_path_fault_sink_mutex_);
  safety_path_fault_sink_ = std::move(sink);
}

void SimpleScheduler::contain_safety_path_fault(
    std::string_view reason_code) noexcept {
  {
    std::lock_guard<std::mutex> lock(safety_path_fault_sink_mutex_);
    if (safety_path_fault_sink_) {
      safety_path_fault_sink_(reason_code);
      return;
    }
  }
  // No cell runtime holds the sink, so there is no Kernel to Halt: the fault
  // is reported and the lane continues.
  (void)std::fprintf(stderr, "manyforge_fault code=%.*s state=uncontained\n",
                     static_cast<int>(reason_code.size()), reason_code.data());
}

std::shared_ptr<SimpleScheduler> make_runtime_collision_check_scheduler(
    std::shared_ptr<SimpleScheduler> cell_scheduler) {
  auto scheduler = std::make_shared<SimpleScheduler>();
  scheduler->set_safety_path_fault_sink(
      [cell = std::move(cell_scheduler)](std::string_view reason_code) {
        cell->contain_safety_path_fault(reason_code);
      });
  return scheduler;
}

void SimpleScheduler::Worker::drain() {
  std::unique_lock<std::mutex> lock(mutex);
  if (thread.joinable() && std::this_thread::get_id() == thread.get_id()) {
    return;
  }
  drain_cv.wait(lock, [this]() { return callbacks_in_flight == 0; });
}

bool SimpleScheduler::Worker::drain_for(std::chrono::nanoseconds timeout) {
  std::unique_lock<std::mutex> lock(mutex);
  if (thread.joinable() && std::this_thread::get_id() == thread.get_id()) {
    return true;
  }
  return drain_cv.wait_for(
      lock, timeout, [this]() { return callbacks_in_flight == 0; });
}

void SimpleScheduler::drain(core::SchedulerPriority priority) {
  worker_for(priority).drain();
}

bool SimpleScheduler::drain_for(core::SchedulerPriority priority,
                                std::chrono::nanoseconds timeout) {
  return worker_for(priority).drain_for(timeout);
}

void SimpleScheduler::drain_all() {
  for (auto& worker : workers_) {
    worker.drain();
  }
}

bool SimpleScheduler::drain_all_for(std::chrono::nanoseconds timeout) {
  const auto start = std::chrono::steady_clock::now();
  const auto maximum = std::chrono::steady_clock::time_point::max() - start;
  const auto bounded = std::max(std::chrono::nanoseconds::zero(), timeout);
  const auto deadline = bounded >= maximum
                            ? std::chrono::steady_clock::time_point::max()
                            : start + bounded;
  bool drained = true;
  for (auto& worker : workers_) {
    const auto now = std::chrono::steady_clock::now();
    const auto remaining = now < deadline
        ? std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now)
        : std::chrono::nanoseconds::zero();
    drained = worker.drain_for(remaining) && drained;
  }
  return drained;
}

void SimpleScheduler::Worker::worker_loop(std::stop_token st) {
#ifdef __linux__
  if (thread_name != nullptr) {
    (void)pthread_setname_np(pthread_self(), thread_name);
  }
#endif
  {
    std::lock_guard<std::mutex> startup_lock(startup_mutex);
    startup_complete = true;
  }
  startup_cv.notify_all();
  while (!st.stop_requested()) {
    core::ScheduleHandle fired_handle = 0;
    std::function<void()> callback;
    std::shared_ptr<Wake> wake;

    {
      std::unique_lock<std::mutex> lock(mutex);
      if (!cv.wait(lock, st, [this]() { return !tasks.empty() || wakes_head != nullptr; })) {
        return;
      }

      if (wakes_head != nullptr) {
        // A posted wake is due now: it runs before the due tasks.
        Wake* const posted = wakes_head;
        wakes_head = posted->next;
        if (wakes_head == nullptr) wakes_tail = nullptr;
        posted->next = nullptr;
        wake = std::move(posted->queued);
        ++callbacks_in_flight;
      } else {
        // Same lock section as the check for posted wakes: one posted in
        // between would wait for the next timed task.
        const auto next_it = tasks.begin();
        const auto deadline = next_it->first.first;

        const auto now = steady_now_ns();
        if (deadline > now) {
          const auto observed_generation = queue_generation;
          (void)cv.wait_for(
              lock,
              st,
              std::chrono::nanoseconds(deadline - now),
              [this, observed_generation]() {
                return queue_generation != observed_generation;
              });
          continue;
        }

        callback = std::move(next_it->second);
        fired_handle = next_it->first.second;
        tasks.erase(next_it);
        ++callbacks_in_flight;
      }
    }

    if (owner != nullptr && fired_handle != 0) {
      std::lock_guard<std::mutex> registry_lock(owner->registry_mutex_);
      owner->handle_to_priority_.erase(fired_handle);
    }

    const auto finish_callback = [this]() {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (callbacks_in_flight > 0) {
          --callbacks_in_flight;
        }
      }
      drain_cv.notify_all();
    };

    if (callback || wake) {
      // A throw on a Stop/safety-path lane is contained by the host (motion
      // admission closed, Halt requested); the lane keeps running.
      // finish_callback() runs before the containment on purpose: draining
      // while holding the Kernel lock must not wait on this worker. So
      // "drained" means the callback returned, not that this worker is idle;
      // nothing may rely on drain() to order after the containment.
      try {
        if (wake)
          wake->run();
        else
          callback();
      } catch (const std::exception& e) {
        finish_callback();
        const auto fault = safety_path_fault_reason(priority);
        if (callback_exceptions++ == 0U)
          report_scheduler_callback_exception(
              priority,
              core::CauseOf(e, core::error_codes::kInvariantViolation, "kernel"));
        if (!fault.empty()) {
          owner->contain_safety_path_fault(fault);
        }
        continue;
      } catch (...) {
        finish_callback();
        const auto fault = safety_path_fault_reason(priority);
        if (callback_exceptions++ == 0U)
          report_scheduler_callback_exception(priority, std::nullopt);
        if (!fault.empty()) {
          owner->contain_safety_path_fault(fault);
        }
        continue;
      }
    }

    finish_callback();
  }
}

}  // namespace manyforge::roboplan_backend
