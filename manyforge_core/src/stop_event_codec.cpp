// The two Stop-event journal rows written from their schema (C7, OD-497
// (23)): the record is mapped member for member onto the generated
// operation_journal.fbs tables HistStopEventV1Accepted / ...Completed and the
// link schema's canonical writer produces the bytes. The members, their JSON
// names, presence and number forms are the schema's; the checks below are the
// record's own (ranges, counts, the accepted/completed rules).

#include <cstddef>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/stop_event_codec.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/program_contract.hpp>
#include <manyforge_core/types/stop_evidence_policy.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/operation_journal_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::core {
namespace {

namespace sj = link::schema_json;
using Fbb = flatbuffers::FlatBufferBuilder;

constexpr std::uint64_t kMaximumSafeInteger = 9007199254740991ULL;

void Require(const bool condition, const char* path, const ProblemKind kind) {
  if (!condition) throw ProblemError(path, kind);
}

/// An id or count: a JSON integer, at most 2^53 - 1.
[[nodiscard]] std::int64_t Integer(const std::uint64_t value) {
  Require(value <= kMaximumSafeInteger, "integer", ProblemKind::out_of_range);
  return static_cast<std::int64_t>(value);
}

/// Kernel monotonic time, as operation rows write it: never negative (the
/// writer: a number up to 2^53 - 1 ns, canonical decimal text above).
[[nodiscard]] std::int64_t Time(const std::int64_t value) {
  Require(value >= 0, "time", ProblemKind::out_of_range);
  return value;
}

// The core enums onto the schema enums (same members, same JSON names).

[[nodiscard]] link::StopKind KindOf(const StopKind value) {
  switch (value) {
    case StopKind::kGroups:
      return link::StopKind::groups;
    case StopKind::kStopAll:
      return link::StopKind::stop_all;
    case StopKind::kHalt:
      return link::StopKind::halt;
    case StopKind::kOperation:
      return link::StopKind::operation;
    case StopKind::kCellStop:
      return link::StopKind::cell_stop;
    case StopKind::kRuleFailNode:
      return link::StopKind::rule_fail_node;
    case StopKind::kRuleHold:
      return link::StopKind::rule_hold;
    case StopKind::kInterruptRule:
      return link::StopKind::interrupt_rule;
    case StopKind::kRunnerLoss:
      return link::StopKind::runner_loss;
    case StopKind::kProgramEnd:
      return link::StopKind::program_end;
    case StopKind::kInternalFault:
      return link::StopKind::internal_fault;
    case StopKind::kTakeover:
      return link::StopKind::takeover;
    case StopKind::kRuntimeCollision:
      return link::StopKind::runtime_collision;
    case StopKind::kHoldTimeout:
      return link::StopKind::hold_timeout;
    case StopKind::kOperationReset:
      return link::StopKind::operation_reset;
    case StopKind::kPreparedDispatchInvalid:
      return link::StopKind::prepared_dispatch_invalid;
    case StopKind::kPlannedStop:
      return link::StopKind::planned_stop;
    case StopKind::kStopFailedHalt:
      return link::StopKind::stop_failed_halt;
    case StopKind::kComponentFault:
      return link::StopKind::component_fault;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::StopWidenReason WidenReasonOf(const StopWidenReason value) {
  switch (value) {
    case StopWidenReason::kNone:
      return link::StopWidenReason::none;
    case StopWidenReason::kUnknownTarget:
      return link::StopWidenReason::unknown_target;
    case StopWidenReason::kMalformed:
      return link::StopWidenReason::malformed;
    case StopWidenReason::kKeyConflict:
      return link::StopWidenReason::key_conflict;
    case StopWidenReason::kStaleStart:
      return link::StopWidenReason::stale_start;
    case StopWidenReason::kUnreadableKind:
      return link::StopWidenReason::unreadable_kind;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::StopPhase PhaseOf(const StopPhase value) {
  switch (value) {
    case StopPhase::kRunning:
      return link::StopPhase::running;
    case StopPhase::kStopping:
      return link::StopPhase::stopping;
    case StopPhase::kStopped:
      return link::StopPhase::stopped;
    case StopPhase::kFailed:
      return link::StopPhase::failed;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::HistStopEventV1CompletedCoveredItemContainingStageKind StageKindOf(
    const StopEscalationStageKind value) {
  switch (value) {
    case StopEscalationStageKind::kNominal:
      return link::HistStopEventV1CompletedCoveredItemContainingStageKind::nominal;
    case StopEscalationStageKind::kControlledFallback:
      return link::HistStopEventV1CompletedCoveredItemContainingStageKind::controlled_fallback;
    case StopEscalationStageKind::kSoftwareHard:
      return link::HistStopEventV1CompletedCoveredItemContainingStageKind::software_hard;
    case StopEscalationStageKind::kSafetySystemRequest:
      return link::HistStopEventV1CompletedCoveredItemContainingStageKind::safety_system_request;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::HistStopEventV1CompletedCoveredItemDeviationRefusedModesItemMode ModeOf(
    const MotionInterruptStopMode value) {
  using Mode = link::HistStopEventV1CompletedCoveredItemDeviationRefusedModesItemMode;
  switch (value) {
    case MotionInterruptStopMode::kSpringBackHold:
      return Mode::spring_back_hold;
    case MotionInterruptStopMode::kSoftOnPath:
      return Mode::soft_on_path;
    case MotionInterruptStopMode::kHardDeceleration:
      return Mode::hard_deceleration;
    case MotionInterruptStopMode::kSpringBackFast:
      return Mode::spring_back_fast;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::HistStopEventV1CompletedCoveredItemDeviationHardStopLevel HardLevelOf(
    const StopHardLevel value) {
  using Level = link::HistStopEventV1CompletedCoveredItemDeviationHardStopLevel;
  switch (value) {
    case StopHardLevel::goal_already_terminal:
      return Level::goal_already_terminal;
    case StopHardLevel::controlled_hard_stop:
      return Level::controlled_hard_stop;
    case StopHardLevel::jtc_cancel_decelerate_on_cancel:
      return Level::jtc_cancel_decelerate_on_cancel;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::HistStopEventV1CompletedResult ResultOf(const StopEventResult value) {
  switch (value) {
    case StopEventResult::kNoEffect:
      return link::HistStopEventV1CompletedResult::no_effect;
    case StopEventResult::kStopped:
      return link::HistStopEventV1CompletedResult::stopped;
    case StopEventResult::kStoppedEscalated:
      return link::HistStopEventV1CompletedResult::stopped_escalated;
    case StopEventResult::kSomeFailed:
      return link::HistStopEventV1CompletedResult::some_failed;
    case StopEventResult::kPending:  // a completed row has a final result (checked first)
      break;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::AttributionTransport Transport(const RequestTransportDTO value) {
  switch (value) {
    case RequestTransportDTO::kRos:
      return link::AttributionTransport::ros;
    case RequestTransportDTO::kHttp:
      return link::AttributionTransport::http;
    case RequestTransportDTO::kInternal:
      return link::AttributionTransport::internal;
    case RequestTransportDTO::kWs:
      return link::AttributionTransport::ws;
    case RequestTransportDTO::kMcp:
      return link::AttributionTransport::mcp;
  }
  throw ProblemError("token", ProblemKind::empty);
}

[[nodiscard]] link::AttributionAssurance Assurance(const RequestAssuranceDTO value) {
  switch (value) {
    case RequestAssuranceDTO::kUnverified:
      return link::AttributionAssurance::unverified;
    case RequestAssuranceDTO::kExternallyAuthenticated:
      return link::AttributionAssurance::externally_authenticated;
  }
  throw ProblemError("token", ProblemKind::empty);
}

/// An encoded error code's text, or no string (the member is null).
[[nodiscard]] flatbuffers::Offset<flatbuffers::String> ErrorCodeText(Fbb& fbb, const std::uint16_t code) {
  const auto text = StopEventErrorCodeText(code);
  return text ? fbb.CreateString(text->data(), text->size()) : flatbuffers::Offset<flatbuffers::String>();
}

[[nodiscard]] flatbuffers::Offset<flatbuffers::String> Text(Fbb& fbb, const std::string_view text) {
  return fbb.CreateString(text.data(), text.size());
}

/// Group names: the record keeps indexes into the capture's named
/// selections; the built-in `all` selector is not stored there (it is the
/// complete node list), so the one index past the named selections names it.
[[nodiscard]] flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>> GroupNames(
    Fbb& fbb, const StopEventRecord& record) {
  const std::size_t stored = record.group_count;
  Require(stored <= record.groups.size(), "groups", ProblemKind::cardinality);
  Require(stored == 0U || (record.capture != nullptr && record.capture->table != nullptr), "groups",
          ProblemKind::missing);
  std::vector<flatbuffers::Offset<flatbuffers::String>> names;
  names.reserve(stored);
  for (std::size_t index = 0U; index < stored; ++index) {
    const auto& selections = record.capture->table->named_selections;
    const auto group = record.groups[index];
    Require(group <= selections.size(), "groups[]", ProblemKind::out_of_range);
    names.push_back(group == selections.size() ? fbb.CreateString("all")
                                               : fbb.CreateString(selections[group].group_id));
  }
  return fbb.CreateVector(names);
}

[[nodiscard]] flatbuffers::Offset<flatbuffers::Vector<link::HistStopEventV1AcceptedHoldChangeItem>> HoldChange(
    Fbb& fbb, const std::uint8_t bits) {
  using Item = link::HistStopEventV1AcceptedHoldChangeItem;
  std::vector<Item> items;
  for (const auto& [bit, item] :
       {std::pair{StopHoldChange::kNodes, Item::nodes}, std::pair{StopHoldChange::kAllGroups, Item::all_groups},
        std::pair{StopHoldChange::kFrozen, Item::frozen}, std::pair{StopHoldChange::kRule, Item::rule}}) {
    if ((bits & static_cast<std::uint8_t>(bit)) != 0U) items.push_back(item);
  }
  return fbb.CreateVector(items);
}

[[nodiscard]] std::span<const StopCoveredEntry> Covered(const StopEventRecord& record) {
  Require(record.covered_count <= record.covered.size(), "covered", ProblemKind::cardinality);
  return {record.covered.data(), record.covered_count};
}

/// Why the participant's Stop ran differently than asked, or no table.
[[nodiscard]] flatbuffers::Offset<link::HistStopEventV1CompletedCoveredItemDeviation> Deviation(
    Fbb& fbb, const StopCoveredEntry& entry) {
  if (entry.deviation == nullptr) return {};
  const auto& deviation = *entry.deviation;
  std::vector<flatbuffers::Offset<link::HistStopEventV1CompletedCoveredItemDeviationFailedStagesItem>>
      stages;
  stages.reserve(deviation.failed_stages.size());
  for (const auto& failed : deviation.failed_stages) {
    const auto error = WholeLinkError(fbb, failed.error);
    link::HistStopEventV1CompletedCoveredItemDeviationFailedStagesItemBuilder item(fbb);
    item.add_stage_index(Integer(failed.stage));
    item.add_stage_kind(StageKindOf(failed.kind));
    item.add_error(error);
    stages.push_back(item.Finish());
  }
  std::vector<flatbuffers::Offset<link::HistStopEventV1CompletedCoveredItemDeviationRefusedModesItem>>
      modes;
  modes.reserve(deviation.refused_modes.size());
  for (const auto& refused : deviation.refused_modes) {
    link::HistStopEventV1CompletedCoveredItemDeviationRefusedModesItemBuilder item(fbb);
    item.add_mode(ModeOf(refused.mode));
    if (refused.reason) item.add_reason(*refused.reason);
    modes.push_back(item.Finish());
  }
  const auto failed_stages = fbb.CreateVector(stages);
  const auto refused_modes = fbb.CreateVector(modes);
  const auto brake_reason = deviation.brake_fallback ? Text(fbb, deviation.brake_fallback->reason)
                                                     : flatbuffers::Offset<flatbuffers::String>();
  const auto monitoring_lost = deviation.monitoring_lost
                                   ? WholeLinkError(fbb, *deviation.monitoring_lost)
                                   : flatbuffers::Offset<link::LinkError>();
  link::HistStopEventV1CompletedCoveredItemDeviationBuilder table(fbb);
  table.add_failed_stages(failed_stages);
  table.add_refused_modes(refused_modes);
  if (deviation.executed_mode) table.add_executed_mode(ModeOf(*deviation.executed_mode));
  if (deviation.brake_fallback) {
    table.add_hard_stop_level(HardLevelOf(deviation.brake_fallback->level));
    table.add_hard_stop_fallback_reason(brake_reason);
  }
  if (deviation.monitoring_lost) table.add_monitoring_lost(monitoring_lost);
  return table.Finish();
}

/// The members both rows share, checked before anything is written.
struct Common final {
  std::int64_t event_id;
  link::StopKind applied;
  std::int64_t accepted_at_ns;
};

[[nodiscard]] Common CommonOf(const StopEventRecord& record) {
  Require(record.event_id.nonzero(), "event_id", ProblemKind::missing);
  return {Integer(record.event_id.value()), KindOf(record.applied),
          Time(record.accepted_at_ns)};
}

/// The finished row as RFC 8785 canonical JSON, by its schema table.
template <class Row>
[[nodiscard]] std::string Canonical(Fbb& fbb, const flatbuffers::Offset<Row> root, const int table_index) {
  fbb.Finish(root);
  return sj::CanonicalJson(
      reinterpret_cast<const flatbuffers::Table*>(flatbuffers::GetRoot<Row>(fbb.GetBufferPointer())), table_index);
}

}  // namespace

std::optional<std::string_view> StopEventErrorCodeText(const std::uint16_t code) noexcept {
  if (code == 0U) return std::nullopt;
  if (code == kStopErrorCodeUncatalogued) return std::string_view("uncatalogued");
  return error_codes::kSortedCodes[code - 1U];
}

std::string EncodeStopEventAccepted(const StopEventRecord& record) {
  static const int kTable = sj::TableIndex("HistStopEventV1Accepted");
  const auto common = CommonOf(record);
  Fbb fbb;

  flatbuffers::Offset<link::HistStopEventV1AcceptedCausedBy> caused_by;
  if (record.requested == StopKind::kStopFailedHalt) {
    caused_by = link::CreateHistStopEventV1AcceptedCausedBy(
        fbb, Integer(record.caused_by.event_id.value()), Integer(record.caused_by.operation_id.value()),
        Integer(record.caused_by.participant_ordinal));
  }

  std::vector<flatbuffers::Offset<link::StopAcceptedParticipant>> covered_rows;
  for (const auto& entry : Covered(record)) {
    covered_rows.push_back(link::CreateStopAcceptedParticipant(
        fbb, static_cast<std::uint64_t>(Integer(entry.operation_id.value())),
        static_cast<std::uint64_t>(Integer(entry.participant_ordinal)), entry.started));
  }
  const auto covered = fbb.CreateVector(covered_rows);

  Require(record.stale_count <= record.stale.size() && record.stale_count <= record.stale_total,
          "stale_diagnostics", ProblemKind::cardinality);
  std::vector<flatbuffers::Offset<link::StopStaleDiagnostic>> stale_rows;
  stale_rows.reserve(record.stale_count);
  for (std::size_t index = 0U; index < record.stale_count; ++index) {
    const auto& entry = record.stale[index];
    stale_rows.push_back(link::CreateStopStaleDiagnostic(
        fbb, static_cast<std::uint64_t>(Integer(entry.actual.value())),
        static_cast<std::uint64_t>(Integer(entry.expected.value())),
        static_cast<std::uint64_t>(Integer(entry.operation_id.value()))));
  }
  const auto stale = fbb.CreateVector(stale_rows);

  const auto request_key = Text(fbb, RequestKeyText(record.request_key));
  const auto requested = KindOf(record.requested);
  const auto widen_reason = WidenReasonOf(record.widen_reason);

  const auto principal = record.principal.length == 0U ? flatbuffers::Offset<flatbuffers::String>()
                                                       : Text(fbb, record.principal.view());
  const auto client_address = record.client_address.known()
                                  ? Text(fbb, FormatClientAddress(record.client_address))
                                  : flatbuffers::Offset<flatbuffers::String>();
  link::RequestAttributionBuilder attribution_builder(fbb);
  attribution_builder.add_assurance(Assurance(record.assurance));
  if (!principal.IsNull()) attribution_builder.add_principal_id(principal);
  attribution_builder.add_transport(Transport(record.transport));
  if (!client_address.IsNull()) attribution_builder.add_client_address(client_address);
  const auto attribution = attribution_builder.Finish();

  const auto source_label = Text(fbb, record.source_label.view());
  const auto reason = Text(fbb, record.reason.view());
  const auto groups = GroupNames(fbb, record);
  const auto group_count = Integer(record.group_count);
  const auto hold_change = HoldChange(fbb, record.hold_change);
  const auto hold_revision_after = Integer(record.hold_revision_after);
  const auto stale_total = Integer(record.stale_total);
  const auto program_run_id =
      record.run_number.nonzero() ? std::optional<std::int64_t>(Integer(record.run_number.value())) : std::nullopt;
  flatbuffers::Offset<link::HistStopEventV1AcceptedFenceDegraded> fence_degraded;
  if (record.fence_degraded) {
    fence_degraded =
        link::CreateHistStopEventV1AcceptedFenceDegraded(fbb, ErrorCodeText(fbb, record.fence_degraded_reason));
  }

  link::HistStopEventV1AcceptedBuilder row(fbb);
  row.add_accepted_at_ns(common.accepted_at_ns);
  row.add_applied(common.applied);
  row.add_attribution(attribution);
  if (!caused_by.IsNull()) row.add_caused_by(caused_by);
  row.add_covered(covered);
  row.add_event_id(common.event_id);
  if (!fence_degraded.IsNull()) row.add_fence_degraded(fence_degraded);
  row.add_group_count(group_count);
  row.add_groups(groups);
  row.add_hold_change(hold_change);
  row.add_hold_revision_after(hold_revision_after);
  if (program_run_id) row.add_program_run_id(*program_run_id);
  row.add_reason(reason);
  row.add_request_key(request_key);
  row.add_requested(requested);
  row.add_row(link::HistStopEventV1AcceptedRow::accepted);
  row.add_schema_version(link::HistStopEventV1AcceptedSchemaVersion::manyforge_stop_event_v1);
  row.add_source_label(source_label);
  row.add_stale_diagnostics(stale);
  row.add_stale_total(stale_total);
  row.add_widen_reason(widen_reason);
  return Canonical(fbb, row.Finish(), kTable);
}

std::string EncodeStopEventCompleted(const StopEventRecord& record) {
  static const int kTable = sj::TableIndex("HistStopEventV1Completed");
  Require(
      record.result != StopEventResult::kPending && record.completed_at_ns >= record.accepted_at_ns,
      "result", ProblemKind::incomplete);
  const auto common = CommonOf(record);
  Fbb fbb;
  std::vector<flatbuffers::Offset<link::HistStopEventV1CompletedCoveredItem>> covered_rows;
  for (const auto& entry : Covered(record)) {
    const bool contained = entry.containing_stage != kNoStopStage;
    const auto operation_id = Integer(entry.operation_id.value());
    const auto participant_ordinal = Integer(entry.participant_ordinal);
    const auto phase = PhaseOf(entry.phase);
    const auto error_code = ErrorCodeText(fbb, entry.error_code);
    const auto deviation = Deviation(fbb, entry);
    link::HistStopEventV1CompletedCoveredItemBuilder item(fbb);
    if (contained) {
      item.add_containing_stage_index(Integer(entry.containing_stage));
      item.add_containing_stage_kind(StageKindOf(entry.containing_stage_kind));
    }
    if (!error_code.IsNull()) item.add_error_code(error_code);
    if (!deviation.IsNull()) item.add_deviation(deviation);
    item.add_escalated(entry.escalated);
    item.add_operation_id(operation_id);
    item.add_participant_ordinal(participant_ordinal);
    item.add_phase(phase);
    item.add_started(entry.started);
    item.add_stop_path_collision(entry.stop_path_collision);
    covered_rows.push_back(item.Finish());
  }
  const auto covered = fbb.CreateVector(covered_rows);
  const auto result = ResultOf(record.result);
  const auto completed_at_ns = Time(record.completed_at_ns);

  link::HistStopEventV1CompletedBuilder row(fbb);
  row.add_accepted_at_ns(common.accepted_at_ns);
  row.add_applied(common.applied);
  row.add_completed_at_ns(completed_at_ns);
  row.add_covered(covered);
  row.add_event_id(common.event_id);
  row.add_result(result);
  row.add_row(link::HistStopEventV1CompletedRow::completed);
  row.add_schema_version(link::HistStopEventV1AcceptedSchemaVersion::manyforge_stop_event_v1);
  return Canonical(fbb, row.Finish(), kTable);
}

}  // namespace manyforge::core
