#pragma once

// Shared by program_link_bindings.cpp (Headless's M1/M2 client) and
// program_link_standin_bindings.cpp (the Manager's stand-in): the typed
// errors of a frame Headless cannot take, and today's JSON view of a
// verified table (schema_json::ToCanonicalValue, the shared canonical
// writer). Memory work only; the GIL may be released.

#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/schema_json.hpp>

#include <flatbuffers/flatbuffers.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "manyforge_headless/gateway_core.hpp"

namespace manyforge::headless::gateway::frames {

namespace sj = link::schema_json;

/// The producer of the runner's refusals (program_link.cpp RunnerError).
inline constexpr std::string_view kRunnerProducer = "program_runner";

inline std::string Text(const std::span<const std::uint8_t> bytes) {
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

/// A frame of the Manager that its link schema does not allow.
inline GatewayError ResponseInvalid(const std::string_view reason) {
  return GatewayError("program_runner_response_invalid",
                      "Program runner returned an invalid response: " + std::string(reason), {},
                      std::string(kRunnerProducer));
}

/// The Manager's Hello names another schema version than Headless reads.
inline GatewayError Mismatch(const std::string_view link_name, const std::uint32_t expected,
                             const std::uint32_t received) {
  return GatewayError("link_schema_version_mismatch",
                      "Headless reads " + std::string(link_name) + " schema version " + std::to_string(expected) +
                          ", the Manager sends version " + std::to_string(received));
}

inline int LinkErrorTable() {
  static const int index = sj::TableIndex("LinkError");
  return index;
}

/// Table `table` (of schema table `index`) as today's JSON.
inline CanonicalValue View(const void *table, const int index) {
  try {
    return sj::ToCanonicalValue(static_cast<const flatbuffers::Table *>(table), index);
  } catch (const sj::SchemaJsonError &error) {
    throw ResponseInvalid(error.what());
  }
}

/// The member `name` of a JSON object, or null.
inline const CanonicalValue *Member(const CanonicalValue &object, const std::string_view name) {
  return object.is_object() ? sj::FindMember(object.as_object(), name) : nullptr;
}

/// A peer's typed error (an error frame's LinkError) as the gateway's error,
/// code, message, details and producer kept (C18, C19).
inline GatewayError FromLinkError(const link::LinkError &error) {
  const CanonicalValue view = View(&error, LinkErrorTable());
  const CanonicalValue *details = Member(view, "details");
  return GatewayError(error.code()->str(), error.message()->str(),
                      details != nullptr && details->is_object() ? details->as_object() : CanonicalValue::Object{},
                      error.producer()->str());
}

}  // namespace manyforge::headless::gateway::frames
