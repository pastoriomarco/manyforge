// The production converter of the typed L2 documents; see
// manyforge_link_schema/document_converter.hpp.

#include "manyforge_link_schema/document_converter.hpp"

#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_generated.h>

namespace manyforge::link::document {
namespace {

DocumentError ErrorOf(const ProblemKind kind) noexcept {
  return kind == ProblemKind::too_large ? DocumentError::kCapacityExceeded : DocumentError::kShape;
}

/// The refusal's path as ValidationProblem.path takes it (capacity text, 256 B).
constexpr std::size_t kPathBytes = 256U;
std::string Clip(const std::string_view path) {
  return std::string(CutToCeiling(path, kPathBytes).text);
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
    out.refusal = {DocumentError::kOversized, Clip(schema_json::TableAt(table_index).name), ProblemKind::too_large};
    return out;
  }
  try {
    out.offset = schema_json::FromCanonicalValue(encoder.builder(), table_index, json, hints);
  } catch (const schema_json::SchemaJsonError &error) {
    out.refusal = {ErrorOf(error.kind()), Clip(error.path()), error.kind()};
    if (out.refusal.error == DocumentError::kCapacityExceeded) encoder.Fail(EncodeError::kCapacityExceeded);
    return out;
  }
  // The message's byte bound: the reader writes the builder directly.
  out.offset = encoder.Adopt(out.offset);
  if (out.offset.IsNull())
    out.refusal = {DocumentError::kOversized, Clip(schema_json::TableAt(table_index).name), ProblemKind::too_large};
  return out;
}

EncodedFrame EncodeL2Result(Encoder &encoder, const std::uint64_t request_id, const std::string_view element,
                            const std::string_view command, const CanonicalValue &value) {
  EncodedFrame out;
  int table = -1;
  const auto arm = ResultValueOf(element, command, table);
  if (arm == 0U) {
    out.refusal = {DocumentError::kShape, Clip(std::string(element) + "/" + std::string(command)),
                   ProblemKind::unknown_reference};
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
  if (encoder.failed() || out.bytes.empty()) {
    const auto error = encoder.error() == EncodeError::kCapacityExceeded ? DocumentError::kCapacityExceeded
                       : encoder.error() == EncodeError::kOversized      ? DocumentError::kOversized
                                                                         : DocumentError::kShape;
    out.refusal = {error, "L2ResultFrame",
                   error == DocumentError::kShape ? ProblemKind::invalid_value : ProblemKind::too_large};
  }
  return out;
}

}  // namespace manyforge::link::document
