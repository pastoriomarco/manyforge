#pragma once

// The output triggers of one motion: a motion node's list of outputs, each set
// at a point along the motion's own trajectory.
//
// - A pool worker makes the object with the motion's Start or its blend arm and
//   reserves every write on its device's line, so nothing is refused later.
// - The Kernel's planning worker turns the points into path time once the
//   trajectory is known (ResolveTriggers), before the motion can be sent.
// - The participant finds a trigger due on a controller report (OnTriggerDue):
//   it marks the trigger fired and wakes the ends thread, without a lock.
// - The ends thread sends the reserved write into its device's line (SendDue).
// - The device's worker writes the output and leaves the answer here.
// - The ends thread alone reports: the fired facts and the failures before the
//   motion's result, the result's list, and the answers that come after it.
//   Another thread may send that result; until it is queued nothing is told.
//
// `mutex_` is a leaf: only copies are made under it, and never on the sample
// path.

#include "execution_host_engine_elements.hpp"

#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_link_schema/l1_values_generated.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {

/// A point as the Program gives it: a distance along the TCP path, or a time.
struct MotionTriggerPoint {
  bool from_end{};
  bool is_distance{};
  double value{};
};

struct MotionTriggerRow {
  PneumaticValve output;
  /// The output's declared lag.
  double lag_s{};
  /// Fired by an earlier Start of the same node execution.
  bool fired_before{};
  MotionTriggerPoint point;
  std::optional<MotionTriggerPoint> if_not_blended_in;
  std::optional<MotionTriggerPoint> if_blending_out;
};

/// The request's trigger list, without the outputs' lags.
[[nodiscard]] std::vector<MotionTriggerRow> MotionTriggerRowsOf(
    const flatbuffers::Vector<flatbuffers::Offset<link::TriggerRequest>> &requests);

class MotionTriggers final {
 public:
  /// Whose triggers they are: a failure's subject and cause.
  struct Owner {
    std::uint64_t program_run_id{};
    std::uint64_t request_id{};
    /// Its motion's `Opened::blend_chain`.
    std::uint64_t blend_chain{};
    NodeKey node;
  };
  struct Travelled {
    double distance_m{};
    double time_s{};
  };
  using Answer = ValveWriteResult;
  /// One trigger as the motion's result lists it.
  struct Entry {
    /// Set once it fired.
    std::optional<core::ExecutionTriggerDue> due;
    std::optional<Answer> answer;
  };
  /// One failed write: the trigger's index and its error.
  using Failure = std::pair<std::uint8_t, core::ErrorDTO>;

  /// `travelled`: by the earlier Starts of this node execution.
  MotionTriggers(Owner owner, std::vector<MotionTriggerRow> rows, Travelled travelled);

  /// Before the motion is handed to the Kernel: the write of trigger `index`.
  void Reserve(std::size_t index, std::shared_ptr<engine_routing::Reservation> write);
  [[nodiscard]] const Owner &owner() const noexcept { return owner_; }
  [[nodiscard]] const std::vector<MotionTriggerRow> &rows() const noexcept { return rows_; }

  // The Kernel's side, through MotionEffects.
  [[nodiscard]] core::ExecutionTriggerSchedule ResolveTriggers(core::ExecutionTriggerPath path);
  void OnTriggerDue(const core::ExecutionTriggerDue &due) noexcept;
  void OnMotionEnded(double path_s) noexcept;

  /// The ends thread only: the writes of the triggers that fired enter their
  /// devices' lines, in the order in which they fired.
  void SendDue();

  /// The device's worker.
  void Answered(std::size_t index, Answer answer);

  /// The ends thread only: hands over the facts that are due, fired before the
  /// result and answers after it. A failed write is told before the result too,
  /// while the motion can still be stopped for it. Returns the writes that
  /// failed since the last call, each one's answer handed over before.
  [[nodiscard]] std::vector<Failure> Report(const FactHooks &facts);
  /// The ends thread only, once the motion has ended: the last fired facts,
  /// then every trigger is noted for the motion's result (`Listed`). `Report`
  /// tells nothing more until `ResultQueued`.
  void List(const FactHooks &facts);
  /// What `List` noted, for the thread that writes the result.
  [[nodiscard]] const std::vector<Entry> &Listed() const noexcept { return entries_; }
  void ResultQueued() noexcept { result_queued_.store(true, std::memory_order_release); }
  /// The motion fires nothing any more: the writes of the triggers that did
  /// not fire give up their place on their lines.
  void ReleaseUnsent();
  /// How far the motion went on its own path.
  [[nodiscard]] Travelled TravelledSoFar() const;
  /// The ends thread only: the result is queued and nothing is owed any more.
  [[nodiscard]] bool Settled() const;

 private:
  /// What was told of a trigger.
  struct Reported {
    bool fired{false};
    bool answer{false};
  };
  /// The triggers that fired, in that order.
  [[nodiscard]] std::span<const core::ExecutionTriggerDue> Fired() const noexcept {
    return {due_.data(), fired_.load(std::memory_order_acquire)};
  }
  void ReportFired(const FactHooks &facts);

  const Owner owner_;
  const std::vector<MotionTriggerRow> rows_;
  const Travelled travelled_before_;
  /// Fixed before the motion is handed to the Kernel.
  std::array<std::shared_ptr<engine_routing::Reservation>, core::kExecutionMaxMotionTriggers> writes_;

  // The ends thread's.
  bool listed_{false};
  std::array<Reported, core::kExecutionMaxMotionTriggers> reported_;
  /// How many of `Fired()` had their write sent.
  std::size_t sent_{0U};
  /// Written once, before the result's thread gets the motion's end.
  std::vector<Entry> entries_;
  std::atomic<bool> result_queued_{false};

  /// The participant's marks, in the order in which it fired them; `fired_`
  /// counts them and is stored after the mark.
  std::array<core::ExecutionTriggerDue, core::kExecutionMaxMotionTriggers> due_{};
  std::atomic<std::size_t> fired_{0U};
  /// NaN: not ended.
  std::atomic<double> ended_s_{std::numeric_limits<double>::quiet_NaN()};

  mutable std::mutex mutex_;
  std::array<std::optional<Answer>, core::kExecutionMaxMotionTriggers> answers_;
  core::ExecutionTriggerPath path_;
};

[[nodiscard]] link::TriggerOutcome TriggerOutcomeOf(const MotionTriggers::Answer &answer);
/// A trigger's failed write as the motion's error, its cause the write's own.
[[nodiscard]] core::ErrorDTO MotionTriggerWriteError(const MotionTriggers::Answer &answer);

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
