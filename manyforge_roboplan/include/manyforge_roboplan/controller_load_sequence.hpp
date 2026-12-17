#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {

/// The joint state broadcaster of every generated controllers file. A vendor
/// driver that deactivates all controllers while its robot is not ready
/// deactivates it too; ManyForge never does. `SwitchArmHardware`
/// switches it back on with the hardware when the driver's reactivation did
/// not.
inline constexpr std::string_view kJointStateBroadcasterControllerName =
    "joint_state_broadcaster";

/// One controller of a ros2_control launch as the execution host loads it
/// (OD-488): loaded, configured, then activated or left inactive.
struct ControllerLoadEntry final {
  std::string name;
  bool activate{false};
  friend bool operator==(const ControllerLoadEntry &, const ControllerLoadEntry &) = default;
};

/// The controller-manager service a load step calls.
enum class ControllerLoadCallKind { kLoad, kConfigure, kActivate };

struct ControllerLoadCall final {
  ControllerLoadCallKind kind{};
  /// kLoad, kConfigure: the one controller. kActivate: every entry to
  /// activate, in one strict switch.
  std::vector<std::string> controllers;
  friend bool operator==(const ControllerLoadCall &, const ControllerLoadCall &) = default;
};

/// The order of one launch's load: per entry its load, then its configure,
/// in entry order; then one switch that activates the entries to activate
/// (none: no switch). Each call is sent once and ends with its reply only
/// (OD-488 (5, 29)): a refusal ends the sequence; a lost reply ends it at
/// the sender. Nothing is re-sent. ROS-free: the handle sends the calls.
class ControllerLoadSequence final {
public:
  explicit ControllerLoadSequence(std::vector<ControllerLoadEntry> entries)
      : entries_(std::move(entries)) {
    for (const auto &entry : entries_)
      if (entry.activate) activate_.push_back(entry.name);
  }

  /// The next call; none once complete or refused.
  [[nodiscard]] std::optional<ControllerLoadCall> Next() const {
    if (refused_) return std::nullopt;
    const auto steps = 2U * entries_.size();
    if (step_ < steps)
      return ControllerLoadCall{step_ % 2U == 0U ? ControllerLoadCallKind::kLoad
                                                 : ControllerLoadCallKind::kConfigure,
                                {entries_[step_ / 2U].name}};
    if (step_ == steps && !activate_.empty())
      return ControllerLoadCall{ControllerLoadCallKind::kActivate, activate_};
    return std::nullopt;
  }

  /// The reply to the call `Next` returned: `ok` advances, a refusal ends.
  void Answered(const bool ok) {
    if (!Next()) return;
    if (ok)
      ++step_;
    else
      refused_ = true;
  }

  /// Every call answered ok.
  [[nodiscard]] bool complete() const { return !refused_ && !Next(); }
  [[nodiscard]] bool refused() const noexcept { return refused_; }

private:
  std::vector<ControllerLoadEntry> entries_;
  std::vector<std::string> activate_;
  std::size_t step_{0U};
  bool refused_{false};
};

/// Where one launch occurrence's load stands. A kept launch stays loaded
/// across Apply; a restarted launch is a new occurrence with its own state.
enum class ControllerLoad : std::uint8_t {
  /// Launched; nobody has started its load.
  kPending,
  /// One Prepare is sending its calls.
  kLoading,
  kLoaded,
  /// Failed to start, refused or unknown (a lost reply). This occurrence
  /// cannot load again.
  kEnded,
};

/// The load state of one launch occurrence, shared by the occurrence and the
/// handle whose Prepare loads it. Memory only; no lock.
class ControllerLoadState final {
public:
  [[nodiscard]] ControllerLoad load() const noexcept {
    return load_.load(std::memory_order_acquire);
  }
  /// kPending to kLoading: true for the one caller that then sends the calls.
  [[nodiscard]] bool Claim() noexcept {
    auto expected = ControllerLoad::kPending;
    return load_.compare_exchange_strong(expected, ControllerLoad::kLoading,
                                         std::memory_order_acq_rel);
  }
  /// Stop interrupted the claimer before its first send.
  void ReleaseUnsentClaim() noexcept {
    load_.store(ControllerLoad::kPending, std::memory_order_release);
  }
  /// The claimer's end: kLoaded, or kEnded.
  void Finish(const bool loaded) noexcept {
    load_.store(loaded ? ControllerLoad::kLoaded : ControllerLoad::kEnded,
                std::memory_order_release);
  }

private:
  std::atomic<ControllerLoad> load_{ControllerLoad::kPending};
};

} // namespace manyforge::roboplan_backend
