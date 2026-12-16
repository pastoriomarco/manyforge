#pragma once

// The production converter of the typed L2 documents (OD-493 G-cat2, L2 D6,
// OD-487 item 23): the Manager's validated canonical JSON (CanonicalValue)
// -> the FlatBuffers tables of the link schemas, driven by the generated
// descriptors (schema_json.hpp), so every document (Program with its typed
// node parameters, binding, status, graph, node environment, receipt, frame
// facts, scene results) is converted by the same code: no per-kind code.
// The reverse is schema_json::ToCanonicalValue / CanonicalJson.
//
// Cold path (Apply, run start, a run-start read's answer): it allocates and
// may try union values in scratch builders. Bounds (C3): every numeric schema
// `capacity` is checked before the value is written, and the message's byte
// bound through the encoder (Encoder::Adopt). Anything that does not fit is a
// typed refusal (DocumentError), never a cut: nothing is sent.

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/schema_json.hpp>

#include <flatbuffers/flatbuffers.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace manyforge::link::document {

using content_identity::CanonicalValue;

enum class DocumentError : std::uint8_t {
  kNone,
  /// The value does not have the table's shape (an unknown or missing
  /// member, a wrong type, an out-of-range number, a value outside its enum
  /// or union): the producer and the schema disagree, a defect.
  kShape,
  /// A vector or string over its schema `capacity` (ProblemKind::too_large).
  kCapacityExceeded,
  /// The message would pass the encoder's byte bound (EncodeError::kOversized).
  kOversized,
};

/// A refused conversion: its typed reason, where (the schema path, at most
/// 256 B) and what (the closed `ProblemKind`), no prose (C19); the producer
/// passes them as the typed details of its error.
struct DocumentRefusal {
  DocumentError error{DocumentError::kNone};
  std::string path;
  ProblemKind problem{ProblemKind::missing};
};

/// One converted table: its offset in the encoder's builder, or the refusal.
struct Converted {
  flatbuffers::Offset<void> offset{};
  DocumentRefusal refusal{};
  [[nodiscard]] bool ok() const noexcept { return refusal.error == DocumentError::kNone; }
};

/// `json` as table `table_index` (schema_json::TableIndex), written into
/// `encoder.builder()` after `Begin()` and before the parent that refers to it
/// is started (FlatBuffers forbids nesting): the offset for a `<Table>In`'s or
/// `UnionIn`'s `built`. A refusal leaves the encoder unusable for this message
/// (the caller begins again).
[[nodiscard]] Converted Convert(Encoder &encoder, int table_index, const CanonicalValue &json,
                                const schema_json::Hints &hints = {});

/// One L2 answer: the finished frame, or the refusal.
struct EncodedFrame {
  std::span<const std::uint8_t> bytes{};
  DocumentRefusal refusal{};
  [[nodiscard]] bool ok() const noexcept { return refusal.error == DocumentError::kNone; }
};

/// The L2 `result` frame answering request `request_id` of `element` /
/// `command` (contract §1): `value` (the reply without `api_version`, `ok` and
/// `command`) as the result arm named as the request's L2Request value (the
/// catalog row of that element and command). One generic path for every L2
/// answer. `encoder`: bounded by catalog::kL2FrameAnswerBytes; Begin() is
/// called here. The bytes live in the encoder until its next Begin().
[[nodiscard]] EncodedFrame EncodeL2Result(Encoder &encoder, std::uint64_t request_id, std::string_view element,
                                          std::string_view command, const CanonicalValue &value);

}  // namespace manyforge::link::document
