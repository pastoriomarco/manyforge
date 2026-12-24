#pragma once
// OD-650 round 4: the Applied Deployment's global rule catalog of one host
// publication, read from the host's `cell` fact (F8 `rule_catalog`,
// l1_values.fbs RuleCatalogSnapshot). It is the one complete catalog a run's
// description and a between-runs baseline use; F6 (`rule_state`) stays the
// rules' live state. The host derives it once per publication, with that
// publication's capacities, so an Apply never shows a mixed or partial
// catalog (the race of per-rule F6 rows against the `targets` reply).

#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_link_schema/l2_generated.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::program_engine {

struct AppliedRuleCatalog {
  /// The host publication it belongs to (ExecutionIdentity
  /// `active_publication_generation`; F8 `publication_generation`).
  std::uint64_t publication_generation{};
  /// The installed global rules, sorted and unique.
  std::vector<std::string> rule_ids;
  /// The distinct Program keys they read, sorted.
  std::vector<std::string> read_keys;
};

/// F8's catalog, of its own publication; nullopt when F8 carries none (no
/// composition).
[[nodiscard]] inline std::optional<AppliedRuleCatalog> RuleCatalogOf(const link::CellValue &cell) {
  const link::RuleCatalogSnapshot *snapshot = cell.rule_catalog();
  if (snapshot == nullptr)
    return std::nullopt;
  AppliedRuleCatalog catalog;
  catalog.publication_generation = cell.publication_generation();
  catalog.rule_ids.reserve(snapshot->rule_ids()->size());
  for (const auto *id : *snapshot->rule_ids())
    catalog.rule_ids.emplace_back(id->string_view());
  catalog.read_keys.reserve(snapshot->read_keys()->size());
  for (const auto *key : *snapshot->read_keys())
    catalog.read_keys.emplace_back(key->string_view());
  return catalog;
}

/// Whether F8's catalog was installed for `selection` (its retained bundle,
/// graph and Program binding, all three): the publication a run, a
/// between-runs source or a subject declaration of that Applied selection
/// uses. Membership only: F6 states are not part of it (F6 carries no
/// publication).
[[nodiscard]] inline bool CatalogNames(const link::CellValue &cell, const link::AppliedSelection &selection) {
  const link::RuleCatalogSnapshot *snapshot = cell.rule_catalog();
  return snapshot != nullptr &&
         snapshot->retained_bundle_id()->string_view() == selection.retained_bundle_id()->string_view() &&
         snapshot->graph_revision()->string_view() == selection.graph_revision()->string_view() &&
         snapshot->program_binding_id() != nullptr &&
         snapshot->program_binding_id()->string_view() == selection.program_binding_id()->string_view();
}

}  // namespace manyforge::program_engine
