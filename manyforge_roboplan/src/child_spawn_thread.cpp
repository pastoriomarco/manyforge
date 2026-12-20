#include "child_spawn_thread.hpp"

#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <thread>

namespace manyforge::roboplan_backend {
namespace {

class SpawnThread final {
public:
  [[nodiscard]] static SpawnThread &instance() {
    // Never destroyed: its thread ends only with the process.
    static SpawnThread *const thread = new SpawnThread();
    return *thread;
  }

  void run(void (*step)(void *) noexcept, void *context) {
    Job job{step, context};
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return pending_ == nullptr; });
    pending_ = &job;
    changed_.notify_all();
    changed_.wait(lock, [&job] { return job.done; });
  }

private:
  struct Job final {
    void (*step)(void *) noexcept;
    void *context;
    bool done{false};
  };

  SpawnThread() { std::thread([this] { serve(); }).detach(); }

  [[noreturn]] void serve() {
    static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_child_spawn"));
    std::unique_lock lock(mutex_);
    for (;;) {
      changed_.wait(lock, [this] { return pending_ != nullptr; });
      Job &job = *pending_;
      // The step forks: it runs without this thread's lock.
      lock.unlock();
      job.step(job.context);
      lock.lock();
      job.done = true;
      pending_ = nullptr;
      changed_.notify_all();
    }
  }

  std::mutex mutex_;
  std::condition_variable changed_;
  // Set from a caller's stack until its step is done; one step at a time.
  Job *pending_{nullptr};
};

} // namespace

void ChildSpawnThread::run_erased(void (*step)(void *) noexcept,
                                  void *context) {
  SpawnThread::instance().run(step, context);
}

} // namespace manyforge::roboplan_backend
