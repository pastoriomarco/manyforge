#pragma once

#include <exception>
#include <optional>
#include <type_traits>
#include <utility>

namespace manyforge::roboplan_backend {

/// The one thread that starts the host's children armed with
/// PR_SET_PDEATHSIG (controller launches, planner workers).
///
/// That signal fires when the *thread* that spawned the child ends, not when
/// the process ends. Requests arrive on transient threads (a launch
/// builder, a motion's worker, a replacement's preparation), so a child
/// spawned on one would be signalled when that thread ends. This thread is
/// never destroyed and ends only with the process.
///
/// Each caller keeps its own spawn step (fork+exec, posix_spawn) and its
/// inputs on its own stack; one step runs at a time. No lock is held while a
/// step runs, so a forked child never inherits a held launcher lock, and the
/// thread's signal mask is the one it inherited at its creation.
class ChildSpawnThread final {
public:
  /// Runs `step` on the spawn thread and returns its result; an exception
  /// it throws is rethrown here unchanged (typed errors stay typed).
  template <class Step>
  [[nodiscard]] static std::invoke_result_t<Step &> run(Step &&step) {
    using Result = std::invoke_result_t<Step &>;
    struct Context final {
      Step &step;
      std::optional<Result> result;
      std::exception_ptr error;
    } context{step, std::nullopt, nullptr};
    run_erased(
        [](void *raw) noexcept {
          auto &call = *static_cast<Context *>(raw);
          try {
            call.result.emplace(call.step());
          } catch (...) {
            call.error = std::current_exception();
          }
        },
        &context);
    if (context.error)
      std::rethrow_exception(context.error);
    return std::move(*context.result);
  }

private:
  static void run_erased(void (*step)(void *) noexcept, void *context);
};

} // namespace manyforge::roboplan_backend
