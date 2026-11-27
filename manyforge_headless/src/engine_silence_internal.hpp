#pragma once

// A silent Program engine (OD-418 (3), O22; G.15, MR-12, OD-121 (3)): the
// Manager flags an engine that is alive but hung from the progress counter
// its liveness answers carry (`engine_progress`, liveness v3).
//
// - Measured as the engine's progress, never as time alone (OD-240): the
//   engine is silent only when every answer since some moment reported work
//   pending and the same counter, for at least kEngineSilenceBound. An engine
//   that moves its counter, however slowly the machine runs, never trips
//   it; with no work pending nothing is measured. It is judged at each
//   liveness answer the runner lane already receives: no timer of its own.
// - While silent, every new run command relayed on M1 is refused with
//   `program_engine_silent`; reads are relayed as before. Running motions
//   continue under the host and Stop never passes here (OD-416 D2).
// - After the engine answers with progress again the latch stays until the
//   operator clears it with a Reset (`reset_cycle`, the one command that
//   then passes; OD-121 (3), (17)); the Reset's acceptance by the engine
//   clears it. Nothing restarts anything.
// Threads: Observe on the runner lane, Refusal and Relayed on M1 workers.
// One leaf lock for the few fields; no I/O under it.

#include "manyforge_headless/program_link.hpp"

#include <manyforge_content_identity/canonical_value.hpp>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace manyforge::headless::detail {

inline constexpr std::chrono::seconds kEngineSilenceBound{5};
inline constexpr std::string_view kEngineSilentCode = "program_engine_silent";

/// What an M1 relay asks of the engine's state before and after a request.
class RelayGate {
 public:
  virtual ~RelayGate() = default;
  /// The refusal reply for `command`, or nullopt to relay it.
  [[nodiscard]] virtual std::optional<std::string> Refusal(std::string_view command) const = 0;
  /// `command` was relayed and the engine answered it (`accepted`: ok).
  virtual void Relayed(std::string_view command, bool accepted) = 0;
};

class EngineSilence final : public RelayGate {
 public:
  using Clock = std::chrono::steady_clock;
  enum class Change { kNone, kSilent, kAnswering, kCleared };

  /// One liveness answer's progress, received at `now`. The change it made.
  Change Observe(const std::uint64_t counter, const bool work_pending,
                 const Clock::time_point now) {
    const std::lock_guard lock(mutex_);
    const bool moved = !counter_.has_value() || *counter_ != counter;
    counter_ = counter;
    if (!work_pending || moved) {
      pending_since_ = work_pending ? std::optional<Clock::time_point>(now) : std::nullopt;
      if (silent_) {
        silent_ = false;
        return Change::kAnswering;
      }
      return Change::kNone;
    }
    if (!pending_since_.has_value()) pending_since_ = now;
    if (!silent_ && now - *pending_since_ >= kEngineSilenceBound) {
      silent_ = true;
      latched_ = true;
      return Change::kSilent;
    }
    return Change::kNone;
  }

  [[nodiscard]] bool silent() const {
    const std::lock_guard lock(mutex_);
    return silent_;
  }
  [[nodiscard]] bool latched() const {
    const std::lock_guard lock(mutex_);
    return latched_;
  }

  std::optional<std::string> Refusal(const std::string_view command) const override {
    if (IsRead(command)) return std::nullopt;
    bool silent = false;
    {
      const std::lock_guard lock(mutex_);
      if (!latched_) return std::nullopt;
      silent = silent_;
    }
    if (!silent && command == "reset_cycle") return std::nullopt;
    using Value = content_identity::CanonicalValue;
    return content_identity::canonical_json(Value(Value::Object{
        {"api_version", Value(std::string(gateway::kProgramCommandResponseApiVersion))},
        {"error",
         Value(Value::Object{
             {"code", Value(std::string(kEngineSilentCode))},
             {"details", Value(Value::Object{{"engine_answering", Value(!silent)}})},
             {"message",
              Value(std::string(silent ? "the Program engine has work waiting but has made no "
                                         "progress for 5 s"
                                       : "the Program engine was not answering; a Reset "
                                         "clears this"))},
             {"producer", Value(std::string("manager"))}})},
        {"ok", Value(false)}}));
  }

  void Relayed(const std::string_view command, const bool accepted) override {
    if (command != "reset_cycle" || !accepted) return;
    const std::lock_guard lock(mutex_);
    if (latched_ && !silent_) {
      latched_ = false;
      cleared_ = true;
    }
  }

  /// True once after a Reset cleared the latch (for its log line).
  [[nodiscard]] bool TakeCleared() {
    const std::lock_guard lock(mutex_);
    const bool cleared = cleared_;
    cleared_ = false;
    return cleared;
  }

 private:
  /// P1's reads (app.py routes of kind `read`): always relayed.
  [[nodiscard]] static bool IsRead(const std::string_view command) {
    static const std::set<std::string_view> kReads{
        "health", "diagnostic_health", "node_availability", "runs", "read_run",
        "preview_node_correction", "read_runtime_controls", "read_runtime_blackboard",
        "read_persistent_values", "cycle_status"};
    return kReads.contains(command);
  }

  mutable std::mutex mutex_;
  std::optional<std::uint64_t> counter_;
  std::optional<Clock::time_point> pending_since_;
  bool silent_{false};
  bool latched_{false};
  bool cleared_{false};
};

}  // namespace manyforge::headless::detail
