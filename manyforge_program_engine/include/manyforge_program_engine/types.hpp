#pragma once

// Basic types of the Program engine (engine-receiver contract §1). ROS-free,
// no I/O.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/error_details_encode.generated.hpp>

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

/// A typed failure (decision 8; S2-HANDBACK-W2 ruling item 8): one verified
/// `LinkError` (error_details.fbs: catalog code, message, the code's closed
/// `HistErrorDetails` shape, producer) in its own buffer, read zero-copy
/// through `error()`. Text is for display only; `code()` is the identity
/// (core rule "Typed errors end to end"). No CanonicalValue on the failure
/// path: History and P2 encode the details from the union.
///
/// One form for every source: a receiver's refusal or error frame (`Of`, the
/// one LinkError -> TypedError helper, shared by the leaves' RefusalOf and
/// the run owner), and the engine's own failures (`Encode` from the
/// generated input view: the code's own details shape, or `Plain` for a code
/// without one). A receiver's error keeps its `producer`; the engine's own
/// has none (empty): `PresentedMessage` describes a receiver's message.
///
/// Storage: the copied verified message and the error's offset inside it;
/// copying copies the bytes. Assigning (copy or move) into a TypedError
/// whose buffer holds the bytes, and the in-place `Set*` forms, reuse that
/// buffer: a holder reserved at run open (`Reserve`, from the shapes'
/// k<Shape>MaxWireBytes) allocates nothing for a kept failure (C2). The
/// factories allocate their result (cold failure path).
class TypedError {
  template <class Offset>
  struct OffsetTable;
  template <class T>
  struct OffsetTable<flatbuffers::Offset<T>> {
    using type = T;
  };

 public:
  /// Empty: no error (`empty()`); its accessors return empty views.
  TypedError() = default;

  /// A verified error read from a verified message (a result's `error()`, an
  /// error frame's error): keeps a copy of `message` and the error's offset.
  /// `error` lies inside `verified_message`.
  [[nodiscard]] static TypedError Of(std::string_view verified_message, const link::LinkError &error);
  /// An owner's no-effect refusal (`accepted: false` with its
  /// ExecutionError, S2b A5): its code, message, producer and every details
  /// member, typed when the code's LinkError arm reads them, else as text in
  /// the fallback arm (OD-491). Cold path; allocates.
  [[nodiscard]] static TypedError OfExecutionError(const link::ExecutionError &error);
  /// The engine's own failure: encodes `error` (its views are read within
  /// the call). The details must be the code's own shape (or the fallback
  /// arm for a code without one: `Plain`). An input the encoder refuses (a
  /// required member left out: a defect) never loses the failure (OD-491):
  /// it is kept as the fallback arm with its code, message and producer and
  /// `truncated` set, so the cut shows.
  [[nodiscard]] static TypedError Encode(const link::LinkErrorIn &error);
  /// The same from the code's own details shape (`link::HistErrorDetails<Shape>In`,
  /// or HistErrorDetailsFallbackIn): its union arm follows from its type.
  template <class ShapeIn>
  [[nodiscard]] static TypedError Encode(std::string_view code, std::string_view message,
                                         const ShapeIn &details) {
    using Table = typename OffsetTable<decltype(ShapeIn::built)>::type;
    static_assert(link::HistErrorDetailsTraits<Table>::enum_value != link::HistErrorDetails::NONE,
                  "not a HistErrorDetails shape");
    link::LinkErrorIn in;
    in.code = code;
    in.message = message;
    in.details = {link::HistErrorDetailsTraits<Table>::enum_value, &details};
    return Encode(in);
  }
  /// A code without a details shape of its own (the fallback arm, its text
  /// `members` only): engine_link::PlainError(code, message, producer, members).
  [[nodiscard]] static TypedError Plain(std::string_view code, std::string_view message,
                                        std::string_view producer = {},
                                        link::Seq<link::ExecutionErrorDetailEntryIn> members = {});

  /// The same in place, into this object's buffer.
  void SetOf(std::string_view verified_message, const link::LinkError &error);
  void SetEncoded(const link::LinkErrorIn &error);

  TypedError(const TypedError &other) = default;
  TypedError &operator=(const TypedError &other);
  TypedError(TypedError &&) noexcept = default;
  TypedError &operator=(TypedError &&other) noexcept;

  /// Reserves the buffer for an error of up to `bytes` (run open: the
  /// largest k<Shape>MaxWireBytes the holder can keep).
  void Reserve(std::size_t bytes) { bytes_.reserve(bytes); }
  /// The same error with no producer (a History record that names none,
  /// runtime.py `_record_run_finished`). Cold path: re-encodes the error.
  void ClearProducer();
  /// Empties it (keeps the buffer).
  void clear() noexcept { bytes_.clear(); offset_ = 0U; }

  [[nodiscard]] bool empty() const noexcept { return bytes_.empty(); }
  /// The verified error; valid while this object is unchanged. Must not be
  /// called on an empty TypedError.
  [[nodiscard]] const link::LinkError &error() const noexcept;
  [[nodiscard]] std::string_view code() const noexcept;
  [[nodiscard]] std::string_view message() const noexcept;
  /// The receiver that refused; empty for the engine's own failure.
  [[nodiscard]] std::string_view producer() const noexcept;
  /// The details arm (HistErrorDetails::NONE when empty).
  [[nodiscard]] link::HistErrorDetails details_type() const noexcept;

  /// Same code, message, producer and details (the whole error compared by
  /// its canonical JSON, the schema's writer: the same bytes History keeps).
  friend bool operator==(const TypedError &, const TypedError &);

 private:
  std::string bytes_;
  std::size_t offset_{0U};
};

/// The message as History and P2 show it (presentation only): a receiver's
/// (non-empty `producer`) with its structured cause named once
/// (orchestration_ports.py `describe_owner_failure`); the engine's own as it
/// is. Allocates (cold).
[[nodiscard]] std::string PresentedMessage(const TypedError &error);
/// orchestration_ports.py `describe_owner_failure` over a details object
/// (today's JSON): `message` with the structured cause (`reason`) and a
/// failed reference named once, at most 1024 bytes.
[[nodiscard]] std::string DescribeOwnerFailure(const std::string &message,
                                               const CanonicalValue::Object &details);
/// The error's `details` as today's JSON object (the schema's writer; the
/// Mock start acknowledgement `mock_simulation` a host adds to a refusal is
/// left out: History never stores it). Presentation only; allocates.
[[nodiscard]] CanonicalValue::Object PresentedDetails(const TypedError &error);

/// A node's typed failure reason.
using NodeFailure = TypedError;

/// One node attempt's identity: the run, the captured node and the attempt
/// number, one counter per run from 1 (RB-09; test_repeat_retry
/// `attempt_numbers_count_from_one_per_run_without_identity_history`).
struct NodeAttempt {
  RunId program_run_id{};
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  /// The leaf's index in its run's image (RunImage NodeIndex), set by the
  /// run: the run owner finds the node's record by it (F4, C6). Not part of
  /// the identity.
  std::uint32_t node_index{kNoNodeIndex};
  static constexpr std::uint32_t kNoNodeIndex = 0xFFFFFFFFU;
  friend bool operator==(const NodeAttempt &a, const NodeAttempt &b) noexcept {
    return a.program_run_id == b.program_run_id && a.node_attempt_id == b.node_attempt_id &&
           a.node_instance_id == b.node_instance_id;
  }
};

}  // namespace manyforge::program_engine
