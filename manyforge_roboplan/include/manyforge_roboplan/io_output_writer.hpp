#pragma once

#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

#include <manyforge_core/types/component_state.hpp>

namespace manyforge::roboplan_backend {

/// `SetOutputResult`: `unknown` when the write's effect is
/// unknown (never resent); `error` present unless it succeeded.
struct SetOutputResult final {
  core::ActionOutcome outcome{core::ActionOutcome::kFailed};
  std::optional<core::ActionError> error;

  friend bool operator==(const SetOutputResult &, const SetOutputResult &) = default;
};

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
                           core::ActionError{"execution_component_command_unsupported",
                                             "this I/O device cannot set several outputs in one command",
                                             std::nullopt, std::nullopt}};
  }
};

} // namespace manyforge::roboplan_backend
