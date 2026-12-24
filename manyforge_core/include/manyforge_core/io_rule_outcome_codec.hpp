#pragma once

// The I/O rule outcome rows (OperationParticipant.io_rule_outcomes; OD-498 (a)
// G3-4) have one schema, shared.fbs IoRuleOutcome (C7, OD-497 (23)): History's
// journal rows and the execution reply carry the same members. The DTO ->
// table mapping below is the only one (the host's reply writer uses it too);
// the JSON form is the schema's canonical writer and reader. The domain checks
// (identities, positive counters, chronology, the trip and source-loss cross
// references, one row per registration) stay hand-written: no schema
// expresses them; Encode and Decode run them.

#include <flatbuffers/flatbuffers.h>
#include <manyforge_core/types/io_motion_rule.hpp>
#include <manyforge_core/types/operation_runtime.hpp>
#include <manyforge_link_schema/shared_generated.h>
#include <span>
#include <string>
#include <string_view>

namespace manyforge::core {

/// One closed factual representation shared by public, native and durable
/// operation projections. It never derives a policy result or recovery grant.
[[nodiscard]] Result<std::string> EncodeIoRuleOutcomes(
    std::span<const IoMotionRuleOutcomeDTO> outcomes);
[[nodiscard]] Result<std::vector<IoMotionRuleOutcomeDTO>> DecodeIoRuleOutcomes(
    std::string_view canonical_json);

/// The row as its schema table, member for member (decimal texts as stored).
/// Throws ProblemError on a value no table member takes (an unknown enum
/// value); the row's domain checks are run by EncodeIoRuleOutcomes (a
/// failure is `io_rule_outcome_invalid` with the typed problem at
/// `[row].path`).
[[nodiscard]] flatbuffers::Offset<link::IoRuleOutcome> WriteIoRuleOutcome(
    flatbuffers::FlatBufferBuilder& fbb, const IoMotionRuleOutcomeDTO& outcome);
/// `IoSourceCursor` (shared.fbs; the host's I/O replies use it as well).
[[nodiscard]] flatbuffers::Offset<link::IoSourceCursor> WriteIoSourceCursor(
    flatbuffers::FlatBufferBuilder& fbb, const IoSourceCursorDTO& cursor);

/// Historical containment permits a positive execution origin no later than
/// the current control revision. Every other addressed identity remains exact.
/// Live rule admission validates the exact prepared execution separately.
[[nodiscard]] Result<void> ValidateIoRuleOutcomeParticipant(
    const OperationNumber& operation_id, OperationRevision operation_revision,
    const OperationParticipantId& participant_id,
    const ControllableComponentId& controllable_component_id,
    const CommandTargetId& command_target_id, const ControllerGoalId& controller_goal_id,
    std::span<const IoMotionRuleOutcomeDTO> outcomes);
[[nodiscard]] Result<void> ValidateIoRuleOutcomeParticipant(
    const OperationNumber& operation_id, OperationRevision operation_revision,
    const OperationParticipantStateDTO& participant);

}  // namespace manyforge::core
