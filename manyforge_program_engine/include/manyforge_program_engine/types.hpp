#pragma once

// Basic types of the Program engine (engine-receiver contract §1). ROS-free,
// no I/O.

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/error_details_encode.generated.hpp>
#include <manyforge_link_schema/external_text.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

using content_identity::CanonicalValue;

/// The producer the engine's own errors carry on P1 and P2.
inline constexpr std::string_view kEngineProducer = "program_runner";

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

/// The reason of an error (OD-516 (3.3)): one append-only enum beside the
/// code, closed per code by the generated shape table.
using ErrorReason = link::ErrorReason;
/// A typed problem's kind (OD-516 (3.1)).
using ProblemKind = link::ProblemKind;

/// The cause of an engine-built error (C18; one level, OD-511 (d)): another
/// error copied whole (a TypedError's or a verified LinkError), a verified
/// ErrorCause copied as it is, or a cause built here (its views read within
/// the call). Empty: no cause.
struct ErrorCauseRef {
  const link::LinkError *error{nullptr};
  const link::ErrorCause *cause{nullptr};
  const link::ErrorCauseIn *built{nullptr};

  ErrorCauseRef() = default;
  ErrorCauseRef(const link::LinkError *e) noexcept : error(e) {}  // NOLINT: implicit by design
  ErrorCauseRef(const link::ErrorCause *c) noexcept : cause(c) {}  // NOLINT
  ErrorCauseRef(const link::ErrorCauseIn *in) noexcept : built(in) {}  // NOLINT
  [[nodiscard]] bool empty() const noexcept { return error == nullptr && cause == nullptr && built == nullptr; }
};

/// The parts of an engine-built error besides code, reason and details: the
/// producer (empty: the engine itself, kEngineProducer), the cause, and text that
/// entered ManyForge from outside (an OS, library or peer text, C19), cut at
/// `external_ceiling` by the one cut helper (link::CutToCeiling) and marked.
struct ErrorParts {
  std::string_view producer{};
  ErrorCauseRef cause{};
  std::string_view external_text{};
  std::size_t external_ceiling{link::kExternalTextBytes};
};

/// A typed failure (decision 8; OD-516 (3.2)): one verified `LinkError`
/// (error_details.fbs: code, reason, the code's details arm, producer,
/// cause, external_text) in its own buffer, read zero-copy through
/// `error()`. `code()` is the identity, `reason()` its typed reason; there is
/// no text: the catalog renders it at presentation (C19).
///
/// One form for every source: a receiver's refusal or error frame (`Of`, the
/// one LinkError -> TypedError helper, shared by the leaves' RefusalOf and
/// the run owner), and the engine's own failures (`Make` for a code without
/// members of its own, `Encode` from the code's generated details arm). A
/// receiver's error keeps its `producer`; the engine's own names the engine
/// (kEngineProducer): every published error names its producer.
///
/// Storage: the copied verified message and the error's offset inside it;
/// copying copies the bytes. Assigning (copy or move) into a TypedError
/// whose buffer holds the bytes, and the in-place `Set*` forms, reuse that
/// buffer: a holder reserved at run open (`Reserve`) allocates nothing for a
/// kept failure (C2). The factories allocate their result (cold failure path).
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
  /// A verified error whose message bytes are not at hand: re-encoded whole
  /// (code, reason, details, producer, cause, external text), its producer
  /// `producer_if_none` when it names none. Cold.
  [[nodiscard]] static TypedError CopyOf(const link::LinkError &error, std::string_view producer_if_none = {});
  /// The engine's own failure: encodes `error` (its views are read within
  /// the call) with `parts`' cause and external text when `error` names none.
  /// A (code, reason, arm) the generated shape table refuses, or a member
  /// over its capacity, is a defect of the producer; the failure is still
  /// kept (OD-491): its code, its allowed reason and the code's arm without
  /// members.
  [[nodiscard]] static TypedError Encode(const link::LinkErrorIn &error, const ErrorParts &parts = {});
  /// A code with no members to fill: its own arm (from the shape table)
  /// without members, `reason` when given.
  [[nodiscard]] static TypedError Make(std::string_view code, std::optional<ErrorReason> reason = std::nullopt,
                                       const ErrorParts &parts = {});
  /// The same from the code's details arm (`link::ErrorDetails<Arm>In`): its
  /// union arm follows from its type.
  template <class ArmIn>
  [[nodiscard]] static TypedError Encode(std::string_view code, const ArmIn &details,
                                         const ErrorParts &parts = {}) {
    return Encode(In(code, std::nullopt, details), parts);
  }
  template <class ArmIn>
  [[nodiscard]] static TypedError Encode(std::string_view code, ErrorReason reason, const ArmIn &details,
                                         const ErrorParts &parts = {}) {
    return Encode(In(code, reason, details), parts);
  }
  /// The input view of `code` with `details` (for callers that keep the
  /// view, e.g. to encode it into their own message).
  template <class ArmIn>
  [[nodiscard]] static link::LinkErrorIn In(std::string_view code, std::optional<ErrorReason> reason,
                                            const ArmIn &details) {
    using Table = typename OffsetTable<decltype(ArmIn::built)>::type;
    static_assert(link::ErrorDetailsTraits<Table>::enum_value != link::ErrorDetails::NONE,
                  "not an ErrorDetails arm");
    link::LinkErrorIn in;
    in.code = code;
    in.reason = reason;
    in.details = {link::ErrorDetailsTraits<Table>::enum_value, &details};
    return in;
  }

  /// The same in place, into this object's buffer.
  void SetOf(std::string_view verified_message, const link::LinkError &error);
  /// CopyOf in place: into the reserved storage, no allocation within it.
  void SetCopy(const link::LinkError &error, std::string_view producer_if_none = {});
  void SetEncoded(const link::LinkErrorIn &error, const ErrorParts &parts = {});
  void SetMade(std::string_view code, std::optional<ErrorReason> reason = std::nullopt,
               const ErrorParts &parts = {});

  TypedError(const TypedError &other) = default;
  TypedError &operator=(const TypedError &other);
  TypedError(TypedError &&) noexcept = default;
  TypedError &operator=(TypedError &&other) noexcept;

  /// Reserves the buffer for an error of up to `bytes` (run open: the
  /// largest error the holder can keep).
  void Reserve(std::size_t bytes) { bytes_.reserve(bytes); }
  /// The same error with this producer (empty only for a History record that
  /// names none). Cold path: re-encodes the error.
  void SetProducer(std::string_view producer);
  /// Empties it (keeps the buffer).
  void clear() noexcept { bytes_.clear(); offset_ = 0U; }

  [[nodiscard]] bool empty() const noexcept { return bytes_.empty(); }
  /// The verified error; valid while this object is unchanged. Must not be
  /// called on an empty TypedError.
  [[nodiscard]] const link::LinkError &error() const noexcept;
  [[nodiscard]] std::string_view code() const noexcept;
  [[nodiscard]] std::optional<ErrorReason> reason() const noexcept;
  [[nodiscard]] bool has_reason(ErrorReason reason) const noexcept { return this->reason() == reason; }
  /// The receiver that refused; kEngineProducer for the engine's own failure.
  [[nodiscard]] std::string_view producer() const noexcept;
  /// The details arm (ErrorDetails::NONE when empty).
  [[nodiscard]] link::ErrorDetails details_type() const noexcept;
  /// The cause (C18), else null.
  [[nodiscard]] const link::ErrorCause *cause() const noexcept;
  /// The outside text, else null.
  [[nodiscard]] const link::ExternalText *external_text() const noexcept;

  /// Same code, reason, producer, details, cause and external text (the whole
  /// error compared by its canonical JSON, the schema's writer: the same
  /// bytes History keeps).
  friend bool operator==(const TypedError &, const TypedError &);

 private:
  /// Keeps `bytes` (else the kept form of `error`) in this buffer.
  void Store(std::span<const std::uint8_t> bytes, const link::LinkErrorIn &error);

  std::string bytes_;
  std::size_t offset_{0U};
};

/// The error's `details` as a JSON object (the schema's writer; the Mock
/// start acknowledgement `mock_simulation` a host adds to a refusal is left
/// out: History never stores it). For JSON records only; allocates.
[[nodiscard]] CanonicalValue::Object PresentedDetails(const TypedError &error);
/// The whole error as a JSON value (the schema's writer: code, reason,
/// details, producer, cause, external_text), for JSON records (journal,
/// status JSON). Null for an empty error. Allocates.
[[nodiscard]] CanonicalValue ErrorValue(const TypedError &error);
/// The whole error as its compact canonical JSON (code, reason, details,
/// producer, cause, external_text) for log lines: C++ renders no catalog
/// text (OD-516 (3.2)). Cold; allocates.
[[nodiscard]] std::string ErrorJson(const TypedError &error);

/// The engine's error references (OD-547 (1), (4)): the engine process's
/// writer epoch (drawn once, at the first use, which `main` makes at start)
/// and its sequence, counted from 1 in memory per engine process. Every error
/// the engine makes itself (`TypedError::Encode`/`Make`) carries the next
/// reference; an error that names one (a peer's) keeps it. Two integers, no
/// allocation, no lock (C2).
[[nodiscard]] core::ErrorReferenceSource &EngineErrorReferences();

/// A core error (the Manager gateway's, the loop's) as the engine's typed
/// error: the same code, reason, lean details (core::LinkErrorOffset), cause,
/// outside text and reference; `producer_if_none` names this boundary when
/// the error names none. Cold.
[[nodiscard]] TypedError TypedErrorOfCore(const core::ErrorDTO &error, std::string_view producer_if_none = {});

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
