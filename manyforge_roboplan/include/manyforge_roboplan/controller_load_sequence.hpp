#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_core/generation_wake.hpp>
#include <manyforge_core/types/error_code.hpp>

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
  /// Launched; its controller manager not yet reached, nothing sent.
  kPending,
  /// Its handle's load (OD-620) has calls in flight.
  kLoading,
  kLoaded,
  /// Failed to start, refused or unknown (a lost reply). This occurrence
  /// cannot load again; `cause` says why.
  kEnded,
};

/// The load state of one launch occurrence, shared by the occurrence and the
/// handle that loads it (OD-620: the handle the launch is installed in loads
/// it once, at its start; Prepare and the xArm Connect only await it).
/// Memory only; no lock. One writer: the loading handle's stepper. Every
/// state change raises `wake` (lock-free), which the awaiting callers read.
class ControllerLoadState final {
public:
  explicit ControllerLoadState(std::string component_id = {})
      : component_id_(std::move(component_id)) {}
  /// The component of the launch occurrence (empty: none named).
  [[nodiscard]] const std::string &component_id() const noexcept { return component_id_; }
  [[nodiscard]] ControllerLoad load() const noexcept {
    return load_.load(std::memory_order_acquire);
  }
  /// Claimed before its first call: kPending to kLoading.
  /// False when the load was not pending (another handle's, or ended).
  bool Begin() noexcept {
    auto expected = ControllerLoad::kPending;
    if (!load_.compare_exchange_strong(expected, ControllerLoad::kLoading,
                                       std::memory_order_acq_rel))
      return false;
    wake_.Notify();
    return true;
  }
  /// The load's end, once: kLoaded, or kEnded with its typed cause (written
  /// before the release store, read after the acquire load of kEnded).
  /// A second end is ignored.
  void Finish(const bool loaded, std::optional<core::ErrorDTO> cause = std::nullopt) {
    if (finished_.exchange(true, std::memory_order_acq_rel)) return;
    if (!loaded) cause_ = std::move(cause);
    load_.store(loaded ? ControllerLoad::kLoaded : ControllerLoad::kEnded,
                std::memory_order_release);
    wake_.Notify();
  }
  /// The typed cause of an ended load (none before it ended, or without one).
  [[nodiscard]] const core::ErrorDTO *cause() const noexcept {
    return load() == ControllerLoad::kEnded && cause_ ? &*cause_ : nullptr;
  }
  /// Raised at every change; a waiter reads its generation before `load()`.
  [[nodiscard]] core::GenerationWake &wake() noexcept { return wake_; }

private:
  const std::string component_id_;
  std::atomic<ControllerLoad> load_{ControllerLoad::kPending};
  std::atomic<bool> finished_{false};
  std::optional<core::ErrorDTO> cause_;
  core::GenerationWake wake_;
};

} // namespace manyforge::roboplan_backend
