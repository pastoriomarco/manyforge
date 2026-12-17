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

/// The three I/O anomalies (docs/reference/IO_ARCHITECTURE.md, "Anomalies").
enum class IoAnomaly : std::uint8_t {
  kOutputOverwritten,
  kWrongIoSeqNumber,
  kOutputExternallySet,
};

/// What an anomaly does beyond its counter and History record (§11.6).
enum class IoAnomalyReaction : std::uint8_t { kRecord, kAlarm, kFailNode };

/// One reaction per anomaly (the device's `anomaly_reactions`, or a write
/// node's override). `wrong_io_seq_number` is `record` or `alarm` only.
struct IoAnomalyReactions final {
  IoAnomalyReaction output_overwritten{IoAnomalyReaction::kRecord};
  IoAnomalyReaction wrong_io_seq_number{IoAnomalyReaction::kRecord};
  IoAnomalyReaction output_externally_set{IoAnomalyReaction::kRecord};

  [[nodiscard]] IoAnomalyReaction Of(IoAnomaly anomaly) const noexcept;
  friend bool operator==(const IoAnomalyReactions &, const IoAnomalyReactions &) = default;
};

/// A write node's `anomaly_reactions`, per anomaly: an anomaly the node
/// leaves out takes the device's setting (§11.6).
struct IoAnomalyOverrides final {
  std::optional<IoAnomalyReaction> output_overwritten;
  std::optional<IoAnomalyReaction> wrong_io_seq_number;
  std::optional<IoAnomalyReaction> output_externally_set;

  [[nodiscard]] std::optional<IoAnomalyReaction> Of(IoAnomaly anomaly) const noexcept;
  friend bool operator==(const IoAnomalyOverrides &, const IoAnomalyOverrides &) = default;
};

/// A Program write's options on the one write path: `automatic_retries`
/// (0..10, only `io_output_not_applied` is retried) and the node's
/// `anomaly_reactions`.
struct IoWriteOptions final {
  std::uint8_t automatic_retries{};
  IoAnomalyOverrides reactions;
};

/// Flags for a succeeded write's details (docs/reference/IO_ARCHITECTURE.md, "What a write's result means").
enum class IoWriteDetail : std::uint8_t {
  kNone = 0U,
  /// A newer write to the same output replaced this value before it was
  /// sent; the Program got the later value, in order (`superseded`).
  kSuperseded = 1U,
  /// The write was sent, but the output has no read-back: whether the
  /// device applied it is not observed (`effect_not_observed`,
  /// OD-495 (7): a ros2_control GPIO output without a state interface).
  kEffectNotObserved = 2U,
};

[[nodiscard]] constexpr IoWriteDetail operator|(const IoWriteDetail left,
                                                const IoWriteDetail right) noexcept {
  return static_cast<IoWriteDetail>(static_cast<std::uint8_t>(left) | static_cast<std::uint8_t>(right));
}

[[nodiscard]] constexpr bool HasDetail(const IoWriteDetail details, const IoWriteDetail detail) noexcept {
  return (static_cast<std::uint8_t>(details) & static_cast<std::uint8_t>(detail)) != 0U;
}

/// The anomaly counters of one component's devices since the run opened
/// (`io_anomaly.<component_id>.*`), summed over its write models.
struct IoAnomalyCountersRead final {
  std::int64_t output_overwritten{};
  std::int64_t wrong_io_seq_number{};
  std::int64_t output_externally_set{};
  friend bool operator==(const IoAnomalyCountersRead &, const IoAnomalyCountersRead &) = default;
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
/// it trusts the device and resends only as `options.automatic_retries` says.
class IIoOutputWriter {
public:
  virtual ~IIoOutputWriter() = default;

  /// One write of the output `signal_name` of this component; blocks until
  /// the device or driver answers, or `stop` is requested.
  [[nodiscard]] virtual SetOutputResult SetOutput(std::string_view signal_name,
                                                  std::variant<bool, double> value,
                                                  std::stop_token stop,
                                                  const IoWriteOptions &options = {}) = 0;

  /// OD-432: several outputs of this component, applied atomically in one
  /// device command (one result for all). A device that cannot apply them
  /// atomically refuses: the write is never split into several calls.
  /// Run start: the anomaly counters of this component's devices start at
  /// zero (`io_anomaly.<component_id>.*`). Memory only.
  virtual void ResetAnomalyCounters() {}
  /// OD-579 (10): ends the component's anomaly records: those still open in
  /// their merge window are posted now, then the record sink is detached and
  /// nothing posts after this returns. Called once, at host shutdown, after
  /// the component's background work has ended (the scheduler is drained), so
  /// from one thread, outside any lock.
  virtual void DetachAnomalyRecords() {}
  /// The component's anomaly counters now; none for a writer without a write
  /// model. Memory only.
  [[nodiscard]] virtual std::optional<IoAnomalyCountersRead> AnomalyCounters() const { return std::nullopt; }

  [[nodiscard]] virtual SetOutputResult SetOutputs(std::span<const OutputWrite> writes,
                                                   std::stop_token stop,
                                                   const IoWriteOptions &options = {}) {
    static_cast<void>(writes);
    static_cast<void>(stop);
    static_cast<void>(options);
    return SetOutputResult{core::ActionOutcome::kFailed,
                           core::MakeError("execution_component_command_unsupported")};
  }
};

} // namespace manyforge::roboplan_backend
