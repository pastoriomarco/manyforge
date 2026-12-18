// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0

#include <manyforge_ros2_control_execution/graph_watcher.hpp>

#include <rcl/error_handling.h>
#include <rcl/wait.h>
#include <rclcpp/exceptions.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>

namespace manyforge::ros2_control_execution {

// `mutex` is a per-registration leaf lock: the watcher holds it across one
// post (a non-waiting flag set and guard trigger) and takes nothing else under
// it; close() takes it only to drop the post. It also orders `generation`
// with `changed` for a blocking wait_until.
struct GraphWatcher::Entry {
  std::mutex mutex;
  std::function<void()> post;      // under `mutex`; empty once closed
  std::uint64_t generation = 0;    // under `mutex`
  std::condition_variable changed;
  std::atomic<bool> recheck{false};
  std::atomic<bool> closed{false};
  // Set before the failure fan-out: the watcher failed (ros_graph_watch_failed).
  std::atomic<bool> failed{false};
};

// The rclcpp sub-context: one slot per rclcpp::Context. It holds the watcher
// strongly; the watcher holds no rclcpp::Context reference (no cycle), and is
// destroyed when rclcpp clears its sub-contexts after shutdown.
struct GraphWatcher::Slot {
  std::atomic<std::shared_ptr<GraphWatcher>> watcher;
};

namespace {
// Watcher starts in this process (tests: one start per elected watcher).
std::atomic<unsigned> g_watcher_starts{0};
}  // namespace

std::shared_ptr<GraphWatcher> GraphWatcher::for_context(
    const std::shared_ptr<rclcpp::Context> &context) {
  if (!context) throw std::invalid_argument("the graph watcher needs a context");
  const auto slot = context->get_sub_context<Slot>();
  if (auto existing = slot->watcher.load(std::memory_order_acquire)) {
    // A failed watcher is not replaced: what registers now faults as well.
    if (existing->failed_.load(std::memory_order_acquire)) ThrowFailed();
    return existing;
  }
  // Elect first: a contender is only an empty object (no node, guard, wait
  // or thread), so a losing contender can never consume a graph trigger.
  std::shared_ptr<GraphWatcher> created(new GraphWatcher(context));
  std::shared_ptr<GraphWatcher> expected;
  if (!slot->watcher.compare_exchange_strong(expected, created, std::memory_order_acq_rel))
    return expected;
  // Only the winner starts. Others may already hold it: registrations and
  // blocking waits work before the start (a guard trigger stays latched until
  // the first wait); nobody waits for the start.
  created->start(context);
  return created;
}

GraphWatcher::GraphWatcher(const std::shared_ptr<rclcpp::Context> &context)
    : rcl_context_(context->get_rcl_context()), context_(context),
      node_(rcl_get_zero_initialized_node()),
      wake_(rcl_get_zero_initialized_guard_condition()) {}

// The elected watcher's one start, on its creator's thread. Any failure is the
// watcher's failure (typed, logged, every registration woken failed) and is
// thrown to the creator. Keep first use inside a live owner's lifetime: a
// hook installed while another thread is already inside Context::shutdown,
// between its pre-shutdown callbacks and rcl_shutdown, misses both the
// callback and the validity check below.
void GraphWatcher::start(const std::shared_ptr<rclcpp::Context> &context) {
  g_watcher_starts.fetch_add(1, std::memory_order_relaxed);
  // Hidden (leading underscore) and unique per watcher in this process.
  static std::atomic<unsigned> sequence{0};
  const std::string name = "_manyforge_graph_watch_" + std::to_string(::getpid()) + "_" +
                           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
  rcl_node_options_t options = rcl_node_get_default_options();
  options.enable_rosout = false;
  rcl_ret_t ret = rcl_node_init(&node_, name.c_str(), "/", rcl_context_.get(), &options);
  if (rcl_node_options_fini(&options) != RCL_RET_OK) rcl_reset_error();
  if (ret != RCL_RET_OK) {
    fail("node init");
    ThrowFailed();
  }
  node_ready_ = true;
  ret = rcl_guard_condition_init(&wake_, rcl_context_.get(),
                                 rcl_guard_condition_get_default_options());
  if (ret != RCL_RET_OK) {
    fail("guard init");
    ThrowFailed();
  }
  wake_ready_.store(true, std::memory_order_release);
  try {
    thread_ = std::thread([this] { run(); });
  } catch (const std::exception &error) {
    RCL_SET_ERROR_MSG(error.what());
    fail("thread start");
    ThrowFailed();
  }
  const std::weak_ptr<GraphWatcher> weak = weak_from_this();
  pre_shutdown_ = context->add_pre_shutdown_callback([weak] {
    if (const auto watcher = weak.lock()) watcher->stop();
  });
  pre_shutdown_installed_ = true;
  // A shutdown that completed before the hook was installed: stop now.
  if (!context->is_valid()) stop();
}

GraphWatcher::~GraphWatcher() {
  stop();
  if (pre_shutdown_installed_)
    if (const auto context = context_.lock())
      try { (void)context->remove_pre_shutdown_callback(pre_shutdown_); } catch (...) {}
  if (wake_ready_.load(std::memory_order_acquire) && rcl_guard_condition_fini(&wake_) != RCL_RET_OK)
    rcl_reset_error();
  if (node_ready_ && rcl_node_fini(&node_) != RCL_RET_OK) rcl_reset_error();
}

void GraphWatcher::wake() noexcept {
  // Before the start nothing waits: the thread reads `armed_` when it starts.
  if (!wake_ready_.load(std::memory_order_acquire)) return;
  if (rcl_trigger_guard_condition(&wake_) != RCL_RET_OK) rcl_reset_error();
}

// Runs from the context's pre-shutdown hook (before rcl shuts down) and from
// the destructor. The watcher thread waits only in rcl_wait, which `wake_`
// ends, and in posts, which never wait: the join is bounded.
void GraphWatcher::stop() noexcept {
  stopping_.store(true, std::memory_order_release);
  wake();
  if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
  // Blocking waits end at once with their last readiness.
  std::vector<std::shared_ptr<Entry>> entries;
  {
    const std::lock_guard lock(registry_mutex_);
    entries = entries_;
  }
  for (const auto &entry : entries) {
    const std::lock_guard lock(entry->mutex);
    entry->changed.notify_all();
  }
}

void GraphWatcher::notify(Entry &entry) noexcept {
  const std::lock_guard lock(entry.mutex);
  ++entry.generation;
  if (entry.post) {
    try { entry.post(); } catch (...) {}
  }
  entry.changed.notify_all();
}

void GraphWatcher::ThrowFailed() {
  throw core::TypedError(core::MakeError(core::error_codes::kRosGraphWatchFailed));
}

// An unexplained internal failure (rcl refused a wait on two guard
// conditions): never silent. The fault line is logged, then every
// registration is woken with `failed` set: each observer's executor throws
// ros_graph_watch_failed from its waitable, which is that owner's existing
// executor-fault path (component fault); each blocking wait throws it.
void GraphWatcher::fail(const char *step) noexcept {
  (void)std::fprintf(stderr, "manyforge_fault code=ros_graph_watch_failed step=%s rcl=%s\n", step,
                     rcl_get_error_string().str);
  rcl_reset_error();
  std::vector<std::shared_ptr<Entry>> entries;
  {
    // Under the registry lock: a registration is either refused (it sees
    // `failed_`) or in this snapshot, never neither.
    const std::lock_guard lock(registry_mutex_);
    failed_.store(true, std::memory_order_release);
    entries = entries_;
  }
  for (const auto &entry : entries) {
    entry->failed.store(true, std::memory_order_release);
    notify(*entry);
  }
}

void GraphWatcher::run() noexcept {
  (void)pthread_setname_np(pthread_self(), "mf_graph_watch");
  rcl_wait_set_t wait_set = rcl_get_zero_initialized_wait_set();
  if (rcl_wait_set_init(&wait_set, 0, 2, 0, 0, 0, 0, rcl_context_.get(),
                        rcl_get_default_allocator()) != RCL_RET_OK) {
    fail("wait set init");
    return;
  }
  const rcl_guard_condition_t *const graph = rcl_node_get_graph_guard_condition(&node_);
  std::vector<std::shared_ptr<Entry>> snapshot;
  while (!stopping_.load(std::memory_order_acquire)) {
    std::size_t graph_index = 0;
    if (rcl_wait_set_clear(&wait_set) != RCL_RET_OK ||
        rcl_wait_set_add_guard_condition(&wait_set, &wake_, nullptr) != RCL_RET_OK ||
        rcl_wait_set_add_guard_condition(&wait_set, graph, &graph_index) != RCL_RET_OK) {
      fail("wait set fill");
      break;
    }
    // Infinite unless an OD-644 match re-check is armed.
    const auto timeout = armed_.load(std::memory_order_acquire) > 0
        ? std::chrono::duration_cast<std::chrono::nanoseconds>(kMatchRecheck).count()
        : -1;
    const rcl_ret_t ret = rcl_wait(&wait_set, timeout);
    if (ret != RCL_RET_OK && ret != RCL_RET_TIMEOUT) {
      fail("wait");
      break;
    }
    if (stopping_.load(std::memory_order_acquire)) break;
    const bool graph_changed = ret == RCL_RET_OK && wait_set.guard_conditions[graph_index] != nullptr;
    const bool recheck_due = ret == RCL_RET_TIMEOUT;
    if (!graph_changed && !recheck_due) continue;  // own wake: re-read the armed count
    if (graph_changed) graph_changes_.fetch_add(1, std::memory_order_acq_rel);
    {
      const std::lock_guard lock(registry_mutex_);
      snapshot.assign(entries_.begin(), entries_.end());
    }
    for (const auto &entry : snapshot)
      if (graph_changed || entry->recheck.load(std::memory_order_acquire)) notify(*entry);
    snapshot.clear();
  }
  if (rcl_wait_set_fini(&wait_set) != RCL_RET_OK) rcl_reset_error();
}

std::unique_ptr<GraphWatcher::Registration> GraphWatcher::register_post(
    std::function<void()> post) {
  auto entry = std::make_shared<Entry>();
  entry->post = std::move(post);
  bool refused = false;
  {
    const std::lock_guard lock(registry_mutex_);
    refused = failed_.load(std::memory_order_acquire);
    if (!refused) entries_.push_back(entry);
  }
  if (refused) ThrowFailed();  // outside the lock
  // Registrations hold the watcher weakly: the context's slot owns it.
  return std::make_unique<Registration>(weak_from_this(), std::move(entry));
}

void GraphWatcher::arm(const bool armed) noexcept {
  if (armed) {
    if (armed_.fetch_add(1, std::memory_order_acq_rel) == 0) wake();
  } else {
    armed_.fetch_sub(1, std::memory_order_acq_rel);
  }
}

void GraphWatcher::unregister(const std::shared_ptr<Entry> &entry) noexcept {
  const std::lock_guard lock(registry_mutex_);
  std::erase(entries_, entry);
}

void GraphWatcher::Registration::set_recheck(const bool armed) noexcept {
  if (entry_->closed.load(std::memory_order_acquire)) return;
  if (entry_->recheck.exchange(armed, std::memory_order_acq_rel) == armed) return;
  const auto watcher = watcher_.lock();
  if (!watcher) return;
  watcher->arm(armed);
  // A close() that raced this arm: whichever clears the flag disarms once.
  if (armed && entry_->closed.load(std::memory_order_acquire) &&
      entry_->recheck.exchange(false, std::memory_order_acq_rel))
    watcher->arm(false);
}

bool GraphWatcher::Registration::failed() const noexcept {
  return entry_->failed.load(std::memory_order_acquire);
}

void GraphWatcher::Registration::close() noexcept {
  if (entry_->closed.exchange(true, std::memory_order_acq_rel)) return;
  {
    // Waits at most for one post in progress; the post never waits.
    const std::lock_guard lock(entry_->mutex);
    entry_->post = nullptr;
  }
  const auto watcher = watcher_.lock();
  if (entry_->recheck.exchange(false, std::memory_order_acq_rel) && watcher) watcher->arm(false);
  if (watcher) watcher->unregister(entry_);
}

bool GraphWatcher::wait_until(const std::function<bool()> &ready,
                              const std::function<bool()> &listed,
                              const std::chrono::steady_clock::time_point deadline) {
  const auto registration = register_post({});
  Entry &entry = *registration->entry_;
  while (true) {
    std::uint64_t seen;
    {
      const std::lock_guard lock(entry.mutex);
      seen = entry.generation;
    }
    if (entry.failed.load(std::memory_order_acquire) || failed_.load(std::memory_order_acquire))
      ThrowFailed();
    if (ready()) return true;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline || stopping_.load(std::memory_order_acquire)) return false;
    // OD-644: a listed but unmatched service raises no event when it matches.
    const auto until = listed() ? std::min(deadline, now + kMatchRecheck) : deadline;
    std::unique_lock lock(entry.mutex);
    entry.changed.wait_until(lock, until, [&] {
      return entry.generation != seen || stopping_.load(std::memory_order_acquire) ||
             failed_.load(std::memory_order_acquire);
    });
  }
}

unsigned GraphWatcher::starts_for_tests() noexcept {
  return g_watcher_starts.load(std::memory_order_relaxed);
}

}  // namespace manyforge::ros2_control_execution
