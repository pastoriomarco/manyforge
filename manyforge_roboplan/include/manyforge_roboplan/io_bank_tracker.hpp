// Copyright 2026 Marco Pastorio
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {

/// One signal of an I/O device: its name in its component, its direction and
/// its bit in the device's words (0..63).
struct IoBankSignal final {
  std::string name;
  core::IoSignalDirection direction{core::IoSignalDirection::kInput};
  int index{};
};

/// The read-back of one I/O device that reports the whole bank per sample,
/// shared by every I/O adapter through the I/O write model (`IoWriteModel`,
/// docs/reference/IO_ARCHITECTURE.md, "How inputs arrive"). ROS-free, no clock, no lock: the model
/// holds its mutex around every call.
///
/// - Inputs: each sample's value (source `device`).
/// - Outputs: while a write of ours is sent and not ended on an output
///   (`Hold`), its samples are not reported; the write's end (`Resolve`)
///   sets the reported value. Without a write pending, a change in the raw
///   samples is reported as an outside change (source `outside`) and flagged
///   in `SampleResult::outside_changes`, once per change (OD-489: the raw
///   observation, not a latched flag).
class IoBankTracker final {
public:
  /// What one sample changed.
  struct SampleResult final {
    /// Every signal's update, in signal order: the tracker's own storage,
    /// sized at construction and written in place (no allocation,
    /// OD-499 (51) (i)); valid until the next `OnSample`.
    std::span<const core::IoSignalUpdateDTO> updates;
    /// Bit `i`: output index `i` changed in the raw samples while no write of
    /// ours was pending on it.
    std::uint64_t outside_changes{};
  };

  IoBankTracker(std::string component_id, std::vector<IoBankSignal> signals)
      : component_id_(std::move(component_id)), signals_(std::move(signals)),
        tracks_(signals_.size()) {
    updates_.reserve(signals_.size());
    for (std::size_t position = 0U; position < signals_.size(); ++position) {
      const auto &signal = signals_[position];
      updates_.push_back({Id(signal), core::IoSampleValidity::kValid, std::nullopt, std::nullopt,
                          core::IoSignalSampleSource::kDevice});
      if (signal.index < 0 || signal.index > 63)
        throw core::ProblemError("signals[" + signal.name + "].index",
                                 core::ProblemKind::out_of_range);
      if (signal.direction == core::IoSignalDirection::kOutput) {
        if (output_at_[static_cast<std::size_t>(signal.index)] >= 0)
          throw core::ProblemError("signals[" + signal.name + "].index",
                                   core::ProblemKind::duplicate);
        output_at_[static_cast<std::size_t>(signal.index)] = static_cast<int>(position);
      }
    }
  }

  /// One device sample: bit `i` of each word is the signal with index `i`.
  [[nodiscard]] SampleResult OnSample(const std::uint64_t inputs, const std::uint64_t outputs) {
    using Source = core::IoSignalSampleSource;
    SampleResult result;
    for (std::size_t position = 0U; position < signals_.size(); ++position) {
      const auto &signal = signals_[position];
      auto &track = tracks_[position];
      const bool output = signal.direction == core::IoSignalDirection::kOutput;
      const bool value = (((output ? outputs : inputs) >> signal.index) & 1U) != 0U;
      if (!output) {
        track.reported = value;
        track.source = Source::kDevice;
      } else if (track.pending > 0U) {
        // A write of ours is sent and not ended: its end sets the value.
      } else if (track.unknown) {
        // A later matching observation cannot identify the writer (B6).
        if (value == *track.unknown && value != track.last_stream)
          result.outside_changes |= std::uint64_t{1} << signal.index;
        track.reported = value;
        track.source = Source::kDevice;
        track.unknown.reset();
      } else if (!track.reported || !track.last_stream) {
        track.reported = value;
        track.source = Source::kDevice;
      } else if (value != *track.last_stream) {
        track.reported = value;
        track.source = Source::kOutside;
        result.outside_changes |= std::uint64_t{1} << signal.index;
      }
      if (output) track.last_stream = value;
      auto &update = updates_[position];
      update.value = track.reported;
      update.source = track.source;
    }
    result.updates = updates_;
    return result;
  }

  /// The latest sample's updates (`SampleResult::updates`), as the host's
  /// I/O sink takes them.
  [[nodiscard]] const std::vector<core::IoSignalUpdateDTO> &updates() const noexcept {
    return updates_;
  }

  /// A write of ours sent on the output at `position`.
  void Hold(const std::size_t position) { ++tracks_.at(position).pending; }

  /// How a sent write ended, for the reported value.
  enum class End : std::uint8_t {
    /// Applied and read back as written.
    kWritten,
    /// Applied, read back with another value (an outside change).
    kOutside,
    /// Not applied or refused: the device's read-back stands.
    kDevice,
    /// Its effect is unknown: the next sample reports the value.
    kUnknown,
  };

  /// The end of one sent write (`Hold`) of `written` on the output at
  /// `position`. The last pending write's end sets the reported value.
  void Resolve(const std::size_t position, const End end, const bool written) {
    using Source = core::IoSignalSampleSource;
    auto &track = tracks_.at(position);
    if (track.pending > 0U) --track.pending;
    if (track.pending > 0U) return;
    track.unknown.reset();
    switch (end) {
    case End::kWritten:
      track.reported = written;
      track.source = Source::kManyforgeWrite;
      break;
    case End::kOutside:
      track.reported = track.last_stream;
      track.source = Source::kOutside;
      break;
    case End::kDevice:
      if (track.last_stream) track.reported = track.last_stream;
      track.source = Source::kDevice;
      break;
    case End::kUnknown:
      track.unknown = written;
      break;
    }
  }

  /// The device restarted: every value is reported afresh from the device.
  void NewEpoch() { tracks_.assign(signals_.size(), Track{}); }

  [[nodiscard]] bool AnyUnknown() const {
    return std::any_of(tracks_.begin(), tracks_.end(),
                       [](const Track &track) { return track.unknown.has_value(); });
  }
  /// The position of the signal named `name` in the signals, or none.
  [[nodiscard]] std::optional<std::size_t> Find(const std::string_view name) const {
    const auto found = std::find_if(signals_.begin(), signals_.end(),
                                    [&](const auto &signal) { return signal.name == name; });
    if (found == signals_.end()) return std::nullopt;
    return static_cast<std::size_t>(found - signals_.begin());
  }
  /// The position of the output with device index `index`, or none.
  [[nodiscard]] std::optional<std::size_t> OutputAt(const int index) const {
    if (index < 0 || index > 63 || output_at_[static_cast<std::size_t>(index)] < 0)
      return std::nullopt;
    return static_cast<std::size_t>(output_at_[static_cast<std::size_t>(index)]);
  }
  [[nodiscard]] core::IoSignalId Id(const IoBankSignal &signal) const {
    return {core::ControllableComponentId(component_id_), signal.name};
  }

private:
  struct Track final {
    std::optional<bool> reported;
    core::IoSignalSampleSource source{core::IoSignalSampleSource::kDevice};
    /// The latest raw sample of an output.
    std::optional<bool> last_stream;
    /// The value of a write whose effect is unknown, until a sample reports.
    std::optional<bool> unknown;
    /// Writes of ours sent on this output and not ended.
    std::uint32_t pending{};
  };

  std::string component_id_;
  std::vector<IoBankSignal> signals_;
  std::vector<Track> tracks_;
  /// One update per signal, its id made once (OD-499 (51) (i)).
  std::vector<core::IoSignalUpdateDTO> updates_;
  std::array<int, 64> output_at_ = [] {
    std::array<int, 64> none{};
    none.fill(-1);
    return none;
  }();
};

} // namespace manyforge::roboplan_backend
