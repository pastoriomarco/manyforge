#pragma once

// Basic types of the Program engine (engine-receiver contract §1). ROS-free,
// no I/O.

#include <manyforge_content_identity/canonical_value.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

using content_identity::CanonicalValue;

/// Exact nonnegative int64 nanoseconds (ADR-0004): monotonic time, Program
/// time and durations. Never a floating-point intermediate.
using Nanoseconds = std::int64_t;

inline constexpr Nanoseconds kMillisecond = 1'000'000;
inline constexpr Nanoseconds kSecond = 1'000'000'000;

/// `a + b` when both are nonnegative and the sum fits int64; nullopt
/// otherwise (ADR-0004: check addition before adding).
[[nodiscard]] std::optional<Nanoseconds> CheckedAdd(Nanoseconds a,
                                                    Nanoseconds b) noexcept;

/// A Program run (`program_run_id`, from the Manager's run start).
using RunId = std::uint64_t;

/// The engine's kept links (contract §1): L1 to the execution host, L2 to the
/// Manager, L3 to the model receiver (its process and socket: O21, S2.6).
enum class LinkId : std::uint8_t {
  kExecutionHost = 0,
  kManager = 1,
  kModelReceiver = 2,
};
inline constexpr std::size_t kLinkCount = 3U;

[[nodiscard]] std::string_view LinkName(LinkId link) noexcept;
/// The component-fault code of a closed link (OD-405): every request of it
/// without a result is recorded `unknown` with this code.
[[nodiscard]] std::string_view LinkConnectionLostCode(LinkId link) noexcept;

/// A typed failure: a catalog code (manyforge_core/resources/error_catalog.tsv),
/// its message and bounded details. Text is for display only; code is the
/// identity (core rule "Typed errors end to end").
struct TypedError {
  std::string code;
  std::string message;
  CanonicalValue::Object details;
  /// Who refused (a receiver's `producer`, contract §1); empty for the
  /// engine's own.
  std::string producer;
  friend bool operator==(const TypedError &, const TypedError &) = default;
};

/// A node's typed failure reason.
using NodeFailure = TypedError;

/// One node attempt's identity: the run, the captured node and the attempt
/// number, one counter per run from 1 (RB-09; test_repeat_retry
/// `attempt_numbers_count_from_one_per_run_without_identity_history`).
struct NodeAttempt {
  RunId program_run_id{};
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  friend bool operator==(const NodeAttempt &, const NodeAttempt &) = default;
};

}  // namespace manyforge::program_engine
