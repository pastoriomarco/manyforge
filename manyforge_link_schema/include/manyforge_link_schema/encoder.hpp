#pragma once

// The link schemas' encoder (C7, OD-470): one FlatBufferBuilder and one
// bounded offset stack, reused for every message. A hot link's encoder
// reserves both at construction, so encoding allocates nothing afterwards
// (C2); a cold link's gets its space as a message is built, within the same
// bounds (OD-470 (u); catalog::k<Root>ReservedUpFront). Every write is reserved before
// it is made: a message that may not fit its byte bound, a vector or string
// over its schema `capacity`, an offset stack overflow or a missing required
// member is a typed refusal (C3), returned at once, before the builder grows
// or the oversized input is read; the message is not sent. Each root's bounds
// are generated (catalog::k<Root>RequestBytes/Offsets, ...AnswerBytes/Offsets).
//
// The generated encoders (`<schema>_encode.generated.hpp`) take plain input
// views: `std::string_view`, `Seq<T>` (pointer + size over the caller's
// storage; a vector of structs: the flatc struct type itself), a pointer for
// a nested table, `UnionIn<U>` for a union. Every `<Table>In` also has
// `built`: an offset of that table already written into this encoder's
// builder (L2 D6: schema_json::FromCanonicalValue, checked with `Adopt`);
// when set, Encode returns it and reads no other member. `UnionIn<U>` has
// `built` too: a union value already written into this builder; when set,
// Encode writes that offset with `type` and does not read `value`.
//
// Copy: per table T, `Copy(Encoder &, const T &verified)` writes a deep copy
// of a flatc-verified table into this encoder's builder, field by field, with
// Encode's reservations and typed refusals (a string or vector over its
// numeric schema `capacity` is kCapacityExceeded; `runtime:` capacities are
// held by their source and not checked); per union U, `Copy<U>(Encoder &, U
// type, const void *value)` (NONE: a null offset). An absent non-optional
// string or vector is written empty, as Encode writes an empty view.
// FlatBuffers forbids nesting: Copy runs after `Begin()` and before the parent
// object that refers to it is started, i.e. the caller copies first, sets
// `built` (a `<Table>In`'s or a `UnionIn`'s) to the result, then encodes the
// parent.

#include <flatbuffers/flatbuffers.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace manyforge::link {

/// A view of `size` elements at `data` (the caller's storage).
template <class T>
struct Seq {
  const T *data{nullptr};
  std::size_t size{0U};
};

/// A union value: its type and a pointer to the value's input view, or
/// `built`: the value already written into the encoder's builder (Copy<U>).
template <class U>
struct UnionIn {
  U type{};
  const void *value{nullptr};
  flatbuffers::Offset<void> built{};
};

enum class EncodeError : std::uint8_t {
  kNone,
  /// A vector holds more elements, or a string more bytes, than its schema
  /// `capacity`, or the encoder's offset stack is full.
  kCapacityExceeded,
  /// A required member (table or union) is absent.
  kMissingRequired,
  /// The message may not fit the encoder's byte bound: the next write would
  /// pass it (each write is reserved with its largest padding).
  kOversized,
  /// An `error_shape` table's reason is not one its code allows, or its
  /// details arm is not its code's (common.fbs, OD-516 (3.3)).
  kErrorShapeRefused,
};

/// The builder with its used bytes visible (its buffer and the scratch the
/// builder keeps at the buffer's other end share one allocation).
class BoundedBuilder final : public flatbuffers::FlatBufferBuilder {
 public:
  using flatbuffers::FlatBufferBuilder::FlatBufferBuilder;
  [[nodiscard]] std::size_t Used() const noexcept { return buf_.size() + buf_.scratch_size(); }
};

class Encoder {
 public:
  /// The most padding a vector adds (to its length's and its elements'
  /// alignment) plus its length; a string's (alignment, terminator, length);
  /// `Finish`'s (to the minimum alignment, the identifier, the root offset).
  static constexpr std::size_t kVectorOverhead = 3U + 7U + 4U;
  static constexpr std::size_t kStringOverhead = 3U + 1U + 4U;
  static constexpr std::size_t kFinishOverhead = 7U + 4U + 4U;
  /// A cold encoder's first buffer (FlatBuffers' default); it grows from there.
  static constexpr std::size_t kColdInitialBytes = 1024U;

  /// `maximum_bytes`: the largest message; `offset_capacity`: the offset
  /// stack, the most pending vector elements along one nesting path;
  /// `reserved_up_front`: both are reserved here (a hot link), else they grow
  /// as a message is built (a cold link).
  Encoder(std::size_t maximum_bytes, std::size_t offset_capacity, bool reserved_up_front)
      : maximum_bytes_(maximum_bytes),
        builder_(reserved_up_front ? maximum_bytes : kColdInitialBytes),
        capacity_(offset_capacity) {
    if (!reserved_up_front) return;
    offsets_.reserve(offset_capacity);
    types_.reserve(offset_capacity);
    // Reserve the buffer now (the builder allocates lazily).
    static_cast<void>(builder_.CreateString(std::string_view{}));
    builder_.Clear();
  }

  Encoder(const Encoder &) = delete;
  Encoder &operator=(const Encoder &) = delete;

  /// Starts a message (keeps the buffer).
  void Begin() noexcept {
    builder_.Clear();
    offsets_.clear();
    types_.clear();
    error_ = EncodeError::kNone;
  }

  /// Finishes a message with its file identifier: the bytes, or the refusal.
  template <class T>
  [[nodiscard]] std::span<const std::uint8_t> Finish(flatbuffers::Offset<T> root,
                                                     const char *identifier) {
    if (!Reserve(kFinishOverhead)) return {};
    builder_.Finish(root, identifier);
    return {builder_.GetBufferPointer(), builder_.GetSize()};
  }

  [[nodiscard]] EncodeError error() const noexcept { return error_; }
  [[nodiscard]] bool failed() const noexcept { return error_ != EncodeError::kNone; }
  [[nodiscard]] flatbuffers::FlatBufferBuilder &builder() noexcept { return builder_; }

  // --- used by the generated encoders --------------------------------------

  void Fail(EncodeError error) noexcept {
    if (error_ == EncodeError::kNone) error_ = error;
  }

  /// Whether `bytes` more fit the message's bound; refuses `kOversized` when
  /// not. The bound is within the reserved buffer, so the builder never grows.
  [[nodiscard]] bool Reserve(std::size_t bytes) noexcept {
    if (failed()) return false;
    if (bytes > maximum_bytes_ - builder_.Used()) {
      Fail(EncodeError::kOversized);
      return false;
    }
    return true;
  }

  [[nodiscard]] std::size_t Mark() const noexcept { return offsets_.size(); }

  void Push(flatbuffers::uoffset_t offset) { PushUnion(0U, offset); }

  void PushUnion(std::uint8_t type, flatbuffers::uoffset_t offset) {
    if (offsets_.size() == capacity_) {
      Fail(EncodeError::kCapacityExceeded);
      return;
    }
    types_.push_back(type);
    offsets_.push_back(flatbuffers::Offset<void>(offset));
  }

  /// The vector of the offsets pushed since `mark`.
  template <class T>
  flatbuffers::Offset<void> Pop(std::size_t mark) {
    static_assert(sizeof(flatbuffers::Offset<T>) == sizeof(flatbuffers::Offset<void>));
    const std::size_t count = offsets_.size() - mark;
    flatbuffers::Offset<void> vector{};
    if (Reserve(count * sizeof(flatbuffers::uoffset_t) + kVectorOverhead)) {
      const auto *first = reinterpret_cast<const flatbuffers::Offset<T> *>(offsets_.data() + mark);
      vector = flatbuffers::Offset<void>(builder_.CreateVector(first, count).o);
    }
    offsets_.resize(mark);
    types_.resize(mark);
    return vector;
  }

  /// The type vector of the union values pushed since `mark` (the values stay
  /// for `Pop<void>`).
  flatbuffers::Offset<void> PopUnionTypes(std::size_t mark) {
    const std::size_t count = types_.size() - mark;
    if (!Reserve(count + kVectorOverhead)) return {};
    return flatbuffers::Offset<void>(builder_.CreateVector(types_.data() + mark, count).o);
  }

  flatbuffers::Offset<flatbuffers::String> String(std::string_view text) {
    if (!Reserve(text.size() + kStringOverhead)) return {};
    return builder_.CreateString(text.data(), text.size());
  }

  template <class T>
  flatbuffers::Offset<void> Scalars(const Seq<T> &values) {
    if (!Reserve(values.size * sizeof(T) + kVectorOverhead)) return {};
    return flatbuffers::Offset<void>(builder_.CreateVector(values.data, values.size).o);
  }

  template <class Underlying, class E>
  flatbuffers::Offset<void> Enums(const Seq<E> &values) {
    if (!Reserve(values.size * sizeof(Underlying) + kVectorOverhead)) return {};
    return flatbuffers::Offset<void>(
        builder_.CreateVectorScalarCast<Underlying>(values.data, values.size).o);
  }

  /// A vector of structs (flatc's struct types; contiguous, filled in place
  /// by the generated mutable accessors).
  template <class S>
  flatbuffers::Offset<void> Structs(const Seq<S> &values) {
    if (!Reserve(values.size * sizeof(S) + kVectorOverhead)) return {};
    return flatbuffers::Offset<void>(builder_.CreateVectorOfStructs(values.data, values.size).o);
  }

  /// A table written straight into builder() (L2 D6: a cold Apply-time
  /// document, schema_json::FromCanonicalValue), for an `In`'s `built`: the
  /// offset, or the kOversized refusal when the builder passed the bound.
  template <class T>
  [[nodiscard]] flatbuffers::Offset<T> Adopt(const flatbuffers::Offset<T> offset) noexcept {
    if (failed()) return {};
    if (builder_.Used() > maximum_bytes_) {
      Fail(EncodeError::kOversized);
      return {};
    }
    return offset;
  }

  flatbuffers::Offset<void> Strings(const Seq<std::string_view> &values) {
    const auto mark = Mark();
    for (std::size_t i = 0; i < values.size && !failed(); ++i) Push(String(values.data[i]).o);
    return Pop<flatbuffers::String>(mark);
  }

 private:
  std::size_t maximum_bytes_;
  BoundedBuilder builder_;
  /// The pending offsets and, beside them, their union types.
  std::vector<flatbuffers::Offset<void>> offsets_;
  std::vector<std::uint8_t> types_;
  std::size_t capacity_;
  EncodeError error_{EncodeError::kNone};
};

}  // namespace manyforge::link
