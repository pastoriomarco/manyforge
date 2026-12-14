#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

#include <manyforge_core/types/component_state.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {

/// A succeeded write's detail (IO_BANK_DESIGN.md §11.4).
enum class IoWriteDetail : std::uint8_t {
  kNone,
  /// A newer write to the same output replaced this value before it was
  /// sent; the Program got the later value, in order (`superseded`).
  kSuperseded,
  /// The write was sent, but the output has no read-back: whether the
  /// device applied it is not observed (`io_output_effect_not_observed`,
  /// OD-495 (7): a ros2_control GPIO output without a state interface).
  kEffectNotObserved,
};

/// `SetOutputResult`: `unknown` when the write's effect is
/// unknown (never resent); `error` present unless it succeeded.
struct SetOutputResult final {
  core::ActionOutcome outcome{core::ActionOutcome::kFailed};
  std::optional<core::ErrorDTO> error;
  IoWriteDetail detail{IoWriteDetail::kNone};

  friend bool operator==(const SetOutputResult &, const SetOutputResult &) = default;
};

/// A failure or result about one named output: the `io_signal` arm names it.
[[nodiscard]] inline SetOutputResult
IoSignalFailed(const std::string_view code, const std::optional<core::ErrorReason> reason,
               const std::string_view component_id, const std::string_view signal_name,
               const core::ActionOutcome outcome = core::ActionOutcome::kFailed) {
  link::ErrorDetailsIoSignalT arm;
  arm.signal_component_id = std::string(component_id);
  arm.signal_name = std::string(signal_name);
  auto error = core::MakeError(code, std::move(arm));
  error.reason = reason;
  return {outcome, std::move(error)};
}

/// One output of a multi-output write (OD-432).
struct OutputWrite final {
  std::string signal_name;
  std::variant<bool, double> value;

  friend bool operator==(const OutputWrite &, const OutputWrite &) = default;
};

/// The small I/O provider interface a component adapter may
/// also implement (capability `io_manual_write`). The one write path for every
/// output write, manual or Program (`set_io_output`): the host admits the
/// write in the Kernel (`admit_output_write`) and then calls it. ROS-free.
/// The adapter refuses a controller-owned output before sending
/// (`io_output_controller_owned`) and an unknown output (`io_signal_unknown`);
/// it trusts the device and never retries.
class IIoOutputWriter {
public:
  virtual ~IIoOutputWriter() = default;

  /// One write of the output `signal_name` of this component; blocks until
  /// the device or driver answers, or `stop` is requested.
  [[nodiscard]] virtual SetOutputResult SetOutput(std::string_view signal_name,
                                                  std::variant<bool, double> value,
                                                  std::stop_token stop) = 0;

  /// OD-432: several outputs of this component, applied atomically in one
  /// device command (one result for all). A device that cannot apply them
  /// atomically refuses: the write is never split into several calls.
  [[nodiscard]] virtual SetOutputResult SetOutputs(std::span<const OutputWrite> writes,
                                                   std::stop_token stop) {
    static_cast<void>(writes);
    static_cast<void>(stop);
    return SetOutputResult{core::ActionOutcome::kFailed,
                           core::MakeError("execution_component_command_unsupported")};
  }
};

} // namespace manyforge::roboplan_backend
