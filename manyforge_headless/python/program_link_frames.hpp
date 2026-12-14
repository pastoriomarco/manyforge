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
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::headless::gateway::frames {

namespace sj = link::schema_json;

/// The producer of the runner's refusals (program_link.cpp RunnerError).
inline constexpr std::string_view kRunnerProducer = "program_runner";

inline std::string Text(const std::span<const std::uint8_t> bytes) {
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

/// A frame of the Manager that its link schema does not allow: the code's
/// typed problem names the member, the reason the check.
inline GatewayError ResponseInvalid(const link::ErrorReason reason,
                                    const std::string_view path,
                                    const core::ProblemKind kind =
                                        core::ProblemKind::mismatch) {
  auto error = core::ProblemError(std::string(path), kind)
                   .AsError("program_runner_response_invalid", reason);
  error.producer = std::string(kRunnerProducer);
  return GatewayError(std::move(error));
}

/// The Manager's Hello names another schema version than Headless reads.
inline GatewayError Mismatch(const std::string_view link_name, const std::uint32_t expected,
                             const std::uint32_t received) {
  link::ErrorDetailsLinkVersionT details;
  details.link = std::string(link_name);
  details.expected_version = static_cast<std::uint64_t>(expected);
  details.received_version = static_cast<std::uint64_t>(received);
  auto error = core::MakeError("link_schema_version_mismatch", std::move(details));
  error.producer = std::string(kRunnerProducer);
  return GatewayError(std::move(error));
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
    throw ResponseInvalid(link::ErrorReason::response_schema_invalid, "response",
                          error.code() == sj::SchemaJsonCode::kCapacityExceeded
                              ? core::ProblemKind::too_large
                              : core::ProblemKind::mismatch);
  }
}

/// The member `name` of a JSON object, or null.
inline const CanonicalValue *Member(const CanonicalValue &object, const std::string_view name) {
  return object.is_object() ? sj::FindMember(object.as_object(), name) : nullptr;
}

/// A peer's typed error (an error frame's LinkError) whole, its own code,
/// reason, details, producer, cause and text kept (C18, C19).
inline GatewayError FromLinkError(const link::LinkError &error) {
  link::LinkErrorT owned;
  error.UnPackTo(&owned);
  return GatewayError(std::move(owned));
}

}  // namespace manyforge::headless::gateway::frames
