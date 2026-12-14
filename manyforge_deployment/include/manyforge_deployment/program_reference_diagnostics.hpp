#pragma once

#include <manyforge_deployment/program_reference_validator.hpp>

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::deployment {

/// The row's wire payload: its members, plus the typed cause's code and
/// reason as `cause` when the row has one.
inline CanonicalValue program_reference_payload_value(
    const ProgramReferenceDiagnostic &diagnostic) {
  using V = CanonicalValue;
  if (!diagnostic.cause) return diagnostic.payload;
  V::Object cause{{"code", V(diagnostic.cause->code)}};
  if (diagnostic.cause->reason)
    cause.emplace_back(
        "reason", V(std::string(link::EnumNameErrorReason(*diagnostic.cause->reason))));
  auto payload = diagnostic.payload.as_object();
  payload.emplace_back("cause", V(std::move(cause)));
  return V(std::move(payload));
}

inline CanonicalValue program_reference_diagnostic_value(
    const ProgramReferenceDiagnostic &diagnostic) {
  using V = CanonicalValue;
  const auto optional_text = [](const std::optional<std::string> &text) {
    return text ? V(*text) : V(nullptr);
  };
  return V(V::Object{
      {"code", V(diagnostic.code)},
      {"location", V(V::Object{
          {"document", V("program")},
          {"path", V(diagnostic.location.path)},
          {"node_instance_id", optional_text(diagnostic.location.node_instance_id)},
          {"parameter", optional_text(diagnostic.location.parameter)},
      })},
      {"payload", program_reference_payload_value(diagnostic)},
  });
}

inline CanonicalValue program_reference_diagnostics_value(
    const std::vector<ProgramReferenceDiagnostic> &diagnostics) {
  CanonicalValue::Array rows;
  rows.reserve(diagnostics.size());
  for (const auto &diagnostic : diagnostics)
    rows.push_back(program_reference_diagnostic_value(diagnostic));
  return CanonicalValue(std::move(rows));
}

/// Preserve the validator's sorted prefix; `maximum_bytes` includes newline.
inline std::string bounded_program_reference_refusal(
    const std::vector<ProgramReferenceDiagnostic> &diagnostics,
    const std::size_t maximum_bytes) {
  using V = CanonicalValue;
  const auto envelope = [&](V::Array rows, bool truncated) {
    return V(V::Object{
        {"code", V("program_reference_validation_failed")},
        {"diagnostics", V(std::move(rows))},
        {"total_count", V(static_cast<double>(diagnostics.size()))},
        {"truncated", V(truncated)},
    });
  };
  // `false` is one byte longer than `true`, giving a safe bound for either.
  std::size_t bytes = canonical_json(envelope({}, false)).size() + 1U;
  if (bytes > maximum_bytes)
    throw std::length_error("reference refusal envelope exceeds output bound");
  V::Array rows;
  for (const auto &diagnostic : diagnostics) {
    auto row = program_reference_diagnostic_value(diagnostic);
    const auto extra = canonical_json(row).size() + (rows.empty() ? 0U : 1U);
    if (extra > maximum_bytes - bytes) break;
    bytes += extra;
    rows.push_back(std::move(row));
  }
  const bool truncated = rows.size() != diagnostics.size();
  return canonical_json(envelope(std::move(rows), truncated));
}

}  // namespace manyforge::deployment
