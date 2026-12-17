#pragma once

#include <manyforge_deployment/program_reference_validator.hpp>

#include <manyforge_link_schema/external_text.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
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

inline CanonicalValue program_reference_location_value(
    const ProgramReferenceLocation &location) {
  using V = CanonicalValue;
  const auto optional_text = [](const std::optional<std::string> &text) {
    return text ? V(*text) : V(nullptr);
  };
  return V(V::Object{
      {"document", V("program")},
      {"path", V(location.path)},
      {"node_instance_id", optional_text(location.node_instance_id)},
      {"parameter", optional_text(location.parameter)},
  });
}

inline CanonicalValue program_reference_diagnostic_value(
    const ProgramReferenceDiagnostic &diagnostic) {
  using V = CanonicalValue;
  return V(V::Object{
      {"code", V(diagnostic.code)},
      {"location", program_reference_location_value(diagnostic.location)},
      {"payload", program_reference_payload_value(diagnostic)},
  });
}

/// Bound the successful check with separate totals, spending bytes first on
/// diagnostics. Both arrays preserve their original order.
inline std::string bounded_program_reference_check(
    const std::vector<ProgramReferenceDiagnostic> &diagnostics,
    const std::vector<ProgramReferenceNotice> &notices,
    const std::size_t maximum_bytes) {
  using V = CanonicalValue;
  const auto envelope = [&](V::Array errors, V::Array warnings) {
    return V(V::Object{
        {"diagnostics", V(std::move(errors))},
        {"diagnostics_total", V(static_cast<double>(diagnostics.size()))},
        {"notices", V(std::move(warnings))},
        {"notices_total", V(static_cast<double>(notices.size()))},
    });
  };
  std::size_t bytes = canonical_json(envelope({}, {})).size() + 1U;
  if (bytes > maximum_bytes)
    throw std::length_error("reference check envelope exceeds output bound");
  const auto append = [&](V::Array &rows, V row) {
    const auto extra = canonical_json(row).size() + (rows.empty() ? 0U : 1U);
    if (extra > maximum_bytes - bytes) return false;
    bytes += extra;
    rows.push_back(std::move(row));
    return true;
  };
  V::Array errors;
  for (const auto &diagnostic : diagnostics)
    if (!append(errors, program_reference_diagnostic_value(diagnostic))) break;
  V::Array warnings;
  if (errors.size() == diagnostics.size()) {
    for (const auto &notice : notices) {
      if (!append(warnings, V(V::Object{
              {"code", V(std::string(notice.code.token))},
              {"location", program_reference_location_value(notice.location)},
          }))) break;
    }
  }
  return canonical_json(envelope(std::move(errors), std::move(warnings)));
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
/// `diagnostics_total` is the count of all (OD-547 (2), OD-549 (5): it
/// replaces OD-532's `total_count` and `truncated`; fewer rows than the
/// total says the prefix was cut).
inline std::string bounded_program_reference_refusal(
    const std::vector<ProgramReferenceDiagnostic> &diagnostics,
    const std::size_t maximum_bytes) {
  using V = CanonicalValue;
  const auto envelope = [&](V::Array rows) {
    return V(V::Object{
        {"code", V("program_reference_validation_failed")},
        {"diagnostics", V(std::move(rows))},
        {"diagnostics_total", V(static_cast<double>(diagnostics.size()))},
    });
  };
  std::size_t bytes = canonical_json(envelope({})).size() + 1U;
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
  return canonical_json(envelope(std::move(rows)));
}

/// OD-549 (3): the most diagnostics a refused Apply's record keeps, here and
/// in the Manager (headless derives it from the History record ceiling and
/// static_asserts it equal to this).
inline constexpr std::size_t kRecordedReferenceDiagnosticsLimit = 50U;

/// The diagnostics a refused Apply's History record keeps (OD-549 (3) as
/// amended), as indices into `diagnostics` (the validator's order, the tree
/// order its sort gives): all when there are at most `limit`; else the first
/// diagnostic of each distinct (code, component_id) pair first (a payload
/// without `component_id` counts as its own component), then the remaining
/// slots filled in order; the kept ones are returned in order. So one
/// repeated problem cannot hide a different one. Cold path; allocates.
[[nodiscard]] inline std::vector<std::size_t> recorded_program_reference_diagnostics(
    const std::vector<ProgramReferenceDiagnostic> &diagnostics, const std::size_t limit) {
  std::vector<std::size_t> kept;
  if (diagnostics.size() <= limit) {
    kept.resize(diagnostics.size());
    for (std::size_t index = 0U; index < kept.size(); ++index) kept[index] = index;
    return kept;
  }
  const auto component = [](const ProgramReferenceDiagnostic &diagnostic) -> std::string_view {
    if (!diagnostic.payload.is_object()) return {};
    const auto *value = diagnostic.payload.find_object_member("component_id");
    return value != nullptr && value->is_string() ? std::string_view(value->as_string())
                                                  : std::string_view();
  };
  std::vector<bool> chosen(diagnostics.size(), false);
  std::set<std::pair<std::string_view, std::string_view>> seen;
  std::size_t count = 0U;
  for (std::size_t index = 0U; index < diagnostics.size() && count < limit; ++index) {
    if (!seen.emplace(diagnostics[index].code, component(diagnostics[index])).second) continue;
    chosen[index] = true;
    ++count;
  }
  for (std::size_t index = 0U; index < diagnostics.size() && count < limit; ++index) {
    if (chosen[index]) continue;
    chosen[index] = true;
    ++count;
  }
  kept.reserve(count);
  for (std::size_t index = 0U; index < diagnostics.size(); ++index)
    if (chosen[index]) kept.push_back(index);
  return kept;
}

/// The typed `program_reference_validation_failed` refusal (OD-547 (2),
/// OD-549 (3)): its `diagnostics` the kept ones
/// (recorded_program_reference_diagnostics, at most `limit`), each text cut
/// at its schema capacity on a UTF-8 boundary (C19: the whole Program is the
/// input's owner's to check again), and `diagnostics_total` all of them. This
/// is the error whole, as its writer's record keeps it; a carrier's copy is
/// cut to the first entry and the total (core::LinkErrorOffset). Cold path.
[[nodiscard]] inline core::ErrorDTO program_reference_refusal_error(
    const std::vector<ProgramReferenceDiagnostic> &diagnostics, const std::size_t limit,
    const std::string_view producer) {
  const auto capped = [](const std::string_view text, const link::TextCapacity capacity) {
    return std::string(link::CutToCeiling(text, static_cast<std::size_t>(capacity)).text);
  };
  link::ErrorDetailsProgramArtifactT details;
  for (const auto index : recorded_program_reference_diagnostics(diagnostics, limit)) {
    const auto &diagnostic = diagnostics[index];
    auto item = std::make_unique<link::ErrorDetailsProgramArtifactDiagnosticsItemT>();
    item->code = capped(diagnostic.code, link::TextCapacity::identity);
    item->location = std::make_unique<link::ErrorDetailsProgramArtifactDiagnosticsItemLocationT>();
    item->location->path = capped(diagnostic.location.path, link::TextCapacity::text);
    if (diagnostic.location.node_instance_id)
      item->location->node_instance_id =
          capped(*diagnostic.location.node_instance_id, link::TextCapacity::identity);
    if (diagnostic.location.parameter)
      item->location->parameter = capped(*diagnostic.location.parameter, link::TextCapacity::identity);
    details.diagnostics.push_back(std::move(item));
  }
  details.diagnostics_total = static_cast<std::uint64_t>(diagnostics.size());
  auto error = core::MakeError("program_reference_validation_failed", std::move(details));
  error.producer = std::string(producer);
  return error;
}

}  // namespace manyforge::deployment
