#pragma once

// The Manager's change records of History (G slice 2): the named Apply's
// terminal, the documents it applied (kept once by digest), the application
// start with the site settings it read. The Manager writes them from its own
// facts; see manager_change_records.cpp.

#include <optional>
#include <string>
#include <vector>

#include <manyforge_component_manager/manager_apply_journal.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <manyforge_headless/event_historian.hpp>

namespace manyforge::headless {

/// A document in force (an applied Deployment or Program, the preparation
/// receipt, the site settings), by its bytes.
struct AppliedDocument final {
  /// `deployment`, `program`, `receipt`, `site_settings` or `software`.
  std::string role;
  std::string media_type;
  std::string bytes;
};

/// The documents one Apply applied, read through the deployment stores'
/// verified readers: the candidate retained bundle (the Deployment), the
/// Program of the prepared receipt (none for a Scenario without one) and the
/// receipt itself. A segment row holds the base64 of at most
/// `private_stream::history::kHistoryContentSegmentRawBytes` of a document.
/// Throws (typed) when a stored document is missing or does not verify.
[[nodiscard]] std::vector<AppliedDocument>
ReadAppliedDocuments(const deployment::IVerifiedRetainedBundleSource &bundles,
                     const deployment::IProgramSource &programs,
                     const component_manager::PersistedManagerApplyStatus &status);

/// `sha256:<hex>` of the document's bytes: its name in History.
[[nodiscard]] std::string AppliedDocumentDigest(const AppliedDocument &document);

/// An `applied_content` header and its `applied_content_segment` records.
[[nodiscard]] std::vector<HistorianEvent>
AppliedContentEvents(const AppliedDocument &document, const HistorianRecordTime &time);

/// `apply_finished` under `manyforge.manager` for a status that holds its
/// terminal outcome, naming `documents` as the Apply's content (empty for a
/// failed Apply: known to have changed nothing).
[[nodiscard]] HistorianEvent
ApplyFinishedEvent(const component_manager::PersistedManagerApplyStatus &status,
                   const std::vector<AppliedDocument> &documents,
                   const HistorianRecordTime &time);

/// Whether the Apply's documents are kept: it succeeded or its effect is
/// unknown (the cell may run it); a known-failed Apply keeps none.
[[nodiscard]] bool AppliedContentIsKept(const component_manager::ManagerApplyTerminalOutcomeDTO &terminal) noexcept;

/// What runs, as a `software` document: `version`, the built image's own
/// facts (`image`, those its environment names) and `overrides`, the set
/// environment variables that change motion or collision checking outside the
/// site settings and the Deployment (`MANYFORGE_EXPERIMENTAL_*`,
/// `MANYFORGE_SCHEDULED_*`, `MANYFORGE_VALIDATION_*`; the execution host
/// inherits them). Reads the environment: at the start, one thread.
[[nodiscard]] AppliedDocument SoftwareDocument();

/// `application_started` under `manyforge.manager`, naming the site settings
/// (when there is a document) and the software as content.
[[nodiscard]] HistorianEvent
ApplicationStartedEvent(const std::string &application_start_id,
                        const std::optional<AppliedDocument> &site_settings,
                        const AppliedDocument &software,
                        const HistorianRecordTime &time);

} // namespace manyforge::headless
