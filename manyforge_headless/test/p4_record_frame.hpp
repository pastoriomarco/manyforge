#pragma once

// Test-only: a P4 record (today's record JSON, as the engine's History
// recorder still hands it over) as the typed `P4Frame` it travels in, built
// by the link schema's test-only canonical-JSON reader (json_view.hpp;
// strict: a member, type or record kind the schema does not declare throws
// json_view::ViewError), and the frame's record for ProgramRecordEvents.

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/p4_generated.h>

#include <json_view.hpp>

#include <cstdint>
#include <vector>

namespace manyforge::headless::test {

/// The frame `{record, schema_version: program_records_stream.v1}` of `record`.
[[nodiscard]] inline std::vector<std::uint8_t> P4RecordMessage(
    const content_identity::CanonicalValue &record) {
  using content_identity::CanonicalValue;
  return link::json_view::MessageFromJson(
      "P4Frame",
      content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
          {"record", record},
          {"schema_version", CanonicalValue("manyforge.program_records_stream.v1")}})),
      {{"P4Message", "record"}});
}

/// The record of a message made by P4RecordMessage.
[[nodiscard]] inline const link::P4RecordFrame &P4RecordOf(const std::vector<std::uint8_t> &message) {
  return *link::GetP4Frame(message.data())->message_as_record();
}

}  // namespace manyforge::headless::test
