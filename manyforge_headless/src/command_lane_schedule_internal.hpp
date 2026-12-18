#pragma once

// The Manager command lane's two schedules (audit R2, OD-497 (20) M5; review
// findings 1 and 3). There is no period: work runs on events and deadlines.
//
// - Runtime reconciliation runs when asked (a journal change, a host notice
//   change, an unreconciled scene commit). A pass that failed, or left the
//   scene admission unreconciled, runs again after the retry wait.
// - Scene-runtime publication runs when a change asks for it or the earliest
//   fresh pose source's expiry passes. It is independent of the runtime
//   pass: a runtime retry never delays a carried-object loss row or a pose
//   expiry. Only a failed scene read waits for its own retry.
//
// Lane-local state (one thread); the clock is passed in.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace manyforge::headless::detail {

class CommandLaneSchedule final {
 public:
  using Clock = std::chrono::steady_clock;

  explicit CommandLaneSchedule(const Clock::duration retry_wait) : retry_wait_(retry_wait) {}

  /// Whether a reconcile pass runs now: asked for, or its retry is due.
  /// Clears the retry it consumes.
  [[nodiscard]] bool TakeRuntimePass(const bool requested, const Clock::time_point now) {
    if (!requested && now < runtime_retry_at_) return false;
    runtime_retry_at_ = kNone;
    return true;
  }
  /// The pass's outcome: a failed or incomplete pass retries after the wait.
  void RuntimePassEnded(const bool complete, const Clock::time_point now) {
    if (!complete) runtime_retry_at_ = now + retry_wait_;
  }

  /// Whether a scene-runtime publication runs now. While a failed scene read
  /// waits for its retry, requests and expiries wait with it (`requested`
  /// stays the caller's to keep); else a request or a passed expiry runs it.
  [[nodiscard]] bool TakeScenePublication(const bool requested, const bool expiry_passed,
                                          const Clock::time_point now) {
    if (scene_retry_at_ != kNone) {
      if (now < scene_retry_at_) return false;
      scene_retry_at_ = kNone;
      return true;
    }
    return requested || expiry_passed;
  }
  [[nodiscard]] bool SceneRetryPending() const { return scene_retry_at_ != kNone; }
  void ScenePublicationEnded(const bool published, const Clock::time_point now) {
    if (!published) scene_retry_at_ = now + retry_wait_;
  }

  /// The poll limit in ms when nothing is pending: the earliest of the
  /// runtime retry, the scene retry (or else the scene's next expiry, in
  /// `scene_expiry_in_ns` from now); -1 (no limit) without any. Rounded up,
  /// at least 1 ms, at most 60 s.
  [[nodiscard]] int WaitMs(const Clock::time_point now,
                           const std::optional<std::int64_t> scene_expiry_in_ns) const {
    std::optional<std::int64_t> wait_ns;
    const auto consider = [&](const std::int64_t ns) {
      wait_ns = wait_ns ? std::min(*wait_ns, ns) : ns;
    };
    const auto until = [&](const Clock::time_point at) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(at - now).count();
    };
    if (runtime_retry_at_ != kNone) consider(until(runtime_retry_at_));
    if (scene_retry_at_ != kNone) consider(until(scene_retry_at_));
    else if (scene_expiry_in_ns) consider(*scene_expiry_in_ns);
    if (!wait_ns) return -1;
    constexpr std::int64_t kNsPerMs = 1'000'000;
    const auto ms = (std::max<std::int64_t>(*wait_ns, 0) + kNsPerMs - 1) / kNsPerMs;
    return static_cast<int>(std::clamp<std::int64_t>(ms, 1, 60'000));
  }

 private:
  /// No retry pending (a time no `now` reaches).
  static constexpr Clock::time_point kNone = Clock::time_point::max();
  Clock::duration retry_wait_;
  Clock::time_point runtime_retry_at_{kNone};
  Clock::time_point scene_retry_at_{kNone};
};

/// One turn of the command lane's due work (audit R2), on `lane`:
/// - `TakeReconcileRequest()`, `Reconcile()` (true when complete) and
///   `ReconcileEnded()` (the scene lane's F17 wake);
/// - `TakeSceneRequest()` / `ClearSceneRequest()` (the request flag; a pass
///   that changed the scene runtime asks through it, never by publishing),
///   `SceneExpiryPassed()` and `PublishScene()` (true when published);
/// - `Now()`.
/// Each outcome is taken before the clock is read, so a retry waits its full
/// period after a slow failure. The runtime pass and the scene publication
/// never fail or delay each other.
template <class Lane>
void RunDueWork(CommandLaneSchedule &schedule, Lane &lane) {
  if (schedule.TakeRuntimePass(lane.TakeReconcileRequest(), lane.Now())) {
    const bool complete = lane.Reconcile();
    schedule.RuntimePassEnded(complete, lane.Now());
    lane.ReconcileEnded();
  }
  // A request waiting behind a failed scene read stays requested.
  const bool scene_requested = !schedule.SceneRetryPending() && lane.TakeSceneRequest();
  if (schedule.TakeScenePublication(scene_requested, lane.SceneExpiryPassed(), lane.Now())) {
    lane.ClearSceneRequest();
    const bool published = lane.PublishScene();
    schedule.ScenePublicationEnded(published, lane.Now());
  }
}

}  // namespace manyforge::headless::detail
