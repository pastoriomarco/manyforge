#pragma once

// Test-only canonical-JSON view of the link schemas (OD-470): whole messages
// (the engine-link frames' JSON mapping included) from today's canonical
// JSON into FlatBuffers and back, over the production reader and writer
// (manyforge_link_schema/schema_json.hpp), so the reference tests and
// fixtures keep comparing JSON. Never used on a hot path: it allocates
// freely and throws ViewError on any mismatch (strict: unknown members,
// missing members, wrong types and out-of-range numbers all fail).

#include <manyforge_link_schema/schema_json.hpp>

#include <flatbuffers/flatbuffers.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::link::json_view {

// The descriptors, TableIndex/EnumIndex and the shared helpers (production).
using namespace schema_json;  // NOLINT(google-build-using-namespace): one view over one catalog
using ViewError = schema_json::SchemaJsonError;

/// One JSON object (or tuple array) as a table, built into `builder` (the
/// production reader).
[[nodiscard]] inline flatbuffers::Offset<void> FromJson(flatbuffers::FlatBufferBuilder &builder, const int table,
                                                        const CanonicalValue &json, const Hints &hints = {}) {
  return schema_json::FromCanonicalValue(builder, table, json, hints);
}
/// One table as its JSON value (the production writer).
[[nodiscard]] inline CanonicalValue ToJson(const flatbuffers::Table *table, const int table_index) {
  return schema_json::ToCanonicalValue(table, table_index);
}

/// A whole message of interface root `root` (ExecutionCommand, ExecutionReply,
/// L1Frame, L2Frame, L3Frame) from its canonical JSON text: the finished
/// buffer with the root's file identifier.
[[nodiscard]] std::vector<std::uint8_t> MessageFromJson(std::string_view root,
                                                        std::string_view json,
                                                        const Hints &hints = {});
/// A message's canonical JSON text.
[[nodiscard]] std::string MessageToJson(std::string_view root, const std::uint8_t *buffer);

}  // namespace manyforge::link::json_view
