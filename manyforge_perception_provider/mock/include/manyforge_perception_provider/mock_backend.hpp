// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The Mock perception backend (spec 100 §6.8, OD-464 (3), OD-465 (7)/(9),
// OD-466). ROS-free and Manager-free: the node feeds it the scene facts it
// read and turns its answer into the `EstimateInstances` result.
//
// Truth: the configured Mock bin contents, full at each process start
// (Prepare, Recover); nothing refills it later (a Program Reset does not, as
// a real bin does not; OD-468 (3), (7)). A bin entry is taken when the
// observed object it produced in the previous observation is no longer a
// member of the component's observed set: attached, detached after a place,
// or removed from the scene (a placed part removed at the next run start, or
// the set removed by a Program Reset; Recover then refills the bin). Only
// objects this process produced are checked: at a start nothing is. The
// backend keeps the rows of the two latest observation numbers it answered,
// so a retried number resolves against the same previous observation again.
// A row of an answer whose commit never happened is never checked: the host
// reuses that number, which is resolved against the observation before it.
//
// An entry may take `pose_time_s` to pose (OD-468 (8)): the provider waits
// that long, measured on its Clock, before the entry counts as posed, so a
// best-effort work budget can end the job with the rest unposed. Its
// `score` (OD-468 (10), default 1) orders the detections and meets the
// goal's minimum score.
//
// Not a hot path (model C1): the provider answers a class O request. Every
// table is still sized at configuration (C3): the bin (at most 1,024 rows)
// bounds the detections, the posed rows and the gone marks.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_content_identity/canonical_value.hpp>

namespace manyforge::perception::mock {

inline constexpr std::size_t kMaximumBinEntries = 1024U;
inline constexpr std::size_t kMaximumClassNames = 64U;

struct Pose final {
  std::array<double, 3> position_m{};
  std::array<double, 4> orientation_xyzw{0.0, 0.0, 0.0, 1.0};
};

struct BinEntry final {
  std::uint32_t class_id{};
  Pose pose_in_cell;
  float score{1.0F};
  std::int64_t pose_time_ns{};  ///< 0: posed at once
};

struct Noise final {
  std::uint64_t seed{};
  double position_stddev_m{};
  double miss_probability{};
};

/// The Mock's part of a perception component's runtime configuration
/// (`manyforge.value_schema.runtime.perception.v1`, spec 430 §3.2).
struct Configuration final {
  /// `camera.optical_frame`: the frame the answer is in (OD-471 M), the
  /// referenced (passive Mock) camera's optical frame, compiled in (F5).
  std::string optical_frame;
  std::string model_id;
  std::string model_revision;
  std::vector<std::string> class_names;
  std::vector<BinEntry> bin_contents;
  std::optional<Noise> noise;
};

/// Reads the members the Mock uses from the runtime configuration value
/// (already checked against its closed schema by the Deployment compiler):
/// `camera.optical_frame`, `workpiece_model.{model_id, model_revision,
/// class_names}` and
/// `mock.{bin_contents[{class_name, pose_in_cell, pose_time_s?, score?}],
/// noise?}`. Throws std::invalid_argument when a member
/// is missing or a bin row names a class that is not listed.
[[nodiscard]] Configuration DecodeConfiguration(
    const content_identity::CanonicalValue &runtime_configuration);

/// `transform ∘ pose`: `pose` (in frame A) in frame B, where `transform` is
/// frame A's pose in frame B (B ← A). The Mock answers its cell-frame truth
/// in its camera's optical frame with `optical ← cell` (OD-471 M).
[[nodiscard]] Pose Compose(const Pose &transform, const Pose &pose) noexcept;

struct Goal final {
  std::string_view model_id;
  std::string_view model_revision;
  std::uint64_t observation{};
  std::uint32_t max_instances{};
  std::uint32_t max_posed{};
  std::int64_t work_budget_ns{};  ///< 0: no budget
  float min_detection_score{};
};

/// The scene state of one previously produced observed object.
enum class ObjectState : std::uint8_t {
  kInSet,  ///< still in the component's observed set: still in the bin
  kTaken,  ///< attached, placed or removed from the scene: taken
};

/// kInterrupted: the Clock's wait was ended (cancel or shutdown); no answer.
enum class Outcome : std::uint8_t { kComplete, kValidEmpty, kPartial, kFailed, kInterrupted };
enum class Unposed : std::uint8_t { kPosed, kMaxPosed, kWorkBudget };

/// One returned detection; `row` is its position in the answer, which is
/// also its instance index and, while posed, its observed-object row.
struct Detection final {
  std::uint32_t entry{};  ///< bin row
  std::uint32_t class_id{};
  float score{};
  Pose pose_in_cell;
  Unposed unposed{Unposed::kPosed};
};

struct Answer final {
  Outcome outcome{Outcome::kValidEmpty};
  std::string_view reason;  ///< empty unless kFailed: a provider reason code
  std::uint32_t detections_total{};
  std::span<const Detection> detections;  ///< posed rows first
  std::uint32_t posed{};
};

/// The monotonic time the work budget and the pose times are measured with.
class Clock {
 public:
  virtual ~Clock() = default;
  [[nodiscard]] virtual std::int64_t now_ns() = 0;
  /// Waits until `deadline_ns`; false when the job was interrupted first.
  [[nodiscard]] virtual bool WaitUntil(std::int64_t deadline_ns) = 0;
};

class Backend final {
 public:
  explicit Backend(Configuration configuration);

  /// The bin rows behind the posed rows of observation `observation - 1`,
  /// row `i` at index `i`; empty when this backend did not answer that number.
  /// The caller reads the scene for `<component>.part.<observation-1>.<i>`.
  [[nodiscard]] std::span<const std::uint32_t> RowsToCheck(
      std::uint64_t observation) const noexcept;

  /// `states[i]`: the scene state of the object of row `i` (of
  /// RowsToCheck(observation)). A row whose object is kTaken takes its bin
  /// entry for good; kInSet changes nothing.
  void ApplyScene(std::uint64_t observation, std::span<const ObjectState> states);

  /// Answers one goal from the entries not gone, waiting on `clock` for the
  /// entries' pose times. The answer stays valid until the next call.
  [[nodiscard]] Answer Estimate(const Goal &goal, Clock &clock);

  [[nodiscard]] const Configuration &configuration() const noexcept {
    return configuration_;
  }

 private:
  struct Slot final {
    bool used{false};
    std::uint64_t observation{};
    std::vector<std::uint32_t> rows;
  };
  [[nodiscard]] const Slot *Find(std::uint64_t observation) const noexcept;
  Slot &SlotFor(std::uint64_t observation) noexcept;

  Configuration configuration_;
  std::vector<std::uint8_t> gone_;
  std::vector<Detection> detections_;
  std::array<Slot, 2> slots_{};
};

}  // namespace manyforge::perception::mock
