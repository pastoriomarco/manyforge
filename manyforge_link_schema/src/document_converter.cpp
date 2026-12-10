// The production converter of the typed L2 documents; see
// manyforge_link_schema/document_converter.hpp.

#include "manyforge_link_schema/document_converter.hpp"

#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_generated.h>

namespace manyforge::link::document {
namespace {

DocumentError ErrorOf(const schema_json::SchemaJsonCode code) noexcept {
  return code == schema_json::SchemaJsonCode::kCapacityExceeded ? DocumentError::kCapacityExceeded
                                                                : DocumentError::kShape;
}

/// The L2Result value answering the L2Request value of (`element`,
/// `command`): the value of the same name (l2.fbs: both unions name their
/// values `<element>_<command>`); 0 when the catalog has no such request.
std::uint8_t ResultValueOf(const std::string_view element, const std::string_view command, int &table) {
  const auto &requests = schema_json::EnumAt(schema_json::EnumIndex("L2Request"));
  const auto &results = schema_json::EnumAt(schema_json::EnumIndex("L2Result"));
  for (std::size_t i = 1; i < requests.count; ++i) {
    if (element != requests.values[i].element || command != requests.values[i].command) continue;
    const std::string_view name = requests.values[i].name;
    for (std::size_t j = 1; j < results.count; ++j)
      if (name == results.values[j].name) {
        table = results.values[j].table;
        return static_cast<std::uint8_t>(results.values[j].value);
      }
  }
  return 0U;
}

}  // namespace

Converted Convert(Encoder &encoder, const int table_index, const CanonicalValue &json,
                  const schema_json::Hints &hints) {
  Converted out;
  if (encoder.failed()) {
    out.refusal = {DocumentError::kOversized, "the encoder refused an earlier write"};
    return out;
  }
  try {
    out.offset = schema_json::FromCanonicalValue(encoder.builder(), table_index, json, hints);
  } catch (const schema_json::SchemaJsonError &error) {
    out.refusal = {ErrorOf(error.code()), error.what()};
    if (out.refusal.error == DocumentError::kCapacityExceeded) encoder.Fail(EncodeError::kCapacityExceeded);
    return out;
  }
  // The message's byte bound: the reader writes the builder directly.
  out.offset = encoder.Adopt(out.offset);
  if (out.offset.IsNull())
    out.refusal = {DocumentError::kOversized,
                   std::string(schema_json::TableAt(table_index).name) + " passes the message's byte bound"};
  return out;
}

EncodedFrame EncodeL2Result(Encoder &encoder, const std::uint64_t request_id, const std::string_view element,
                            const std::string_view command, const CanonicalValue &value) {
  EncodedFrame out;
  int table = -1;
  const auto arm = ResultValueOf(element, command, table);
  if (arm == 0U) {
    out.refusal = {DocumentError::kShape,
                   "L2 has no result for " + std::string(element) + "/" + std::string(command)};
    return out;
  }
  encoder.Begin();
  const auto converted = Convert(encoder, table, value);
  if (!converted.ok()) {
    out.refusal = converted.refusal;
    return out;
  }
  L2ResultFrameIn frame{};
  frame.request_id = request_id;
  frame.value.type = static_cast<L2Result>(arm);
  frame.value.built = converted.offset;
  L2FrameIn root{};
  root.message = {L2Message::result, &frame};
  out.bytes = encoder.Finish(Encode(encoder, root), L2FrameIdentifier());
  if (encoder.failed() || out.bytes.empty())
    out.refusal = {encoder.error() == EncodeError::kCapacityExceeded ? DocumentError::kCapacityExceeded
                   : encoder.error() == EncodeError::kOversized      ? DocumentError::kOversized
                                                                     : DocumentError::kShape,
                   "the L2 result frame is refused by its encoder"};
  return out;
}

}  // namespace manyforge::link::document
