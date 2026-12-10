#pragma once

// The operator commands of P1 as the engine keeps them (OD-470 (bj) 130):
// one struct per command, holding exactly the members its handler reads,
// with their types and owned text. The P1 port fills them from the verified
// request table (p1.fbs; program_command_port.cpp), which lives in its
// receive buffer only during the call; the handlers keep what they need
// across their asynchronous steps (the run start's reads, the Reset's
// History row, the run owner's waiting commands, the stored-value command).
//
// A member that today's handler reads only when it is present is an
// optional: the port always sets it (the wire always carries it); the
// engine's own commands (a recovery offer's nested Reset or Resume, a
// stored-value edit for the live run) leave it unset as they did before.
// A Program value is the CanonicalValue the value store and the persistent
// register take (the port converts it from the wire's ProgramValue).

#include "manyforge_program_engine/operation_intent.hpp"
#include "manyforge_program_engine/types.hpp"

#include <manyforge_link_schema/node_parameters_native.generated.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// p1.fbs P1StartRunRequest.
struct StartRunRequest {
  std::string request_key;
  std::string source_label;
  std::string scenario_id;
  std::string source_document_digest;
  std::string expected_applied_record_digest;
  std::string draft_program_revision;
  friend bool operator==(const StartRunRequest &, const StartRunRequest &) = default;
};

/// p1.fbs P1ResetCycleRequest, or a recovery offer's nested Reset (its key,
/// source, run, cycle and claim; no option).
struct ResetCycleRequest {
  std::string request_key;
  std::string source_label;
  bool reload_initial_scene{false};
  bool reset_robot_position{false};
  bool reset_stored_values{false};
  std::optional<std::uint64_t> program_run_id;
  std::optional<std::uint64_t> expected_cycle_generation;
  std::optional<std::uint64_t> expected_claim_generation;
  std::optional<std::string> terminal_reference;
  std::optional<std::string> settlement_evidence_digest;
  friend bool operator==(const ResetCycleRequest &, const ResetCycleRequest &) = default;
};

/// p1.fbs P1RecoveryActionRequest.
struct RecoveryActionRequest {
  std::string request_key;
  std::string source_label;
  std::string offer_id;
  std::optional<std::uint64_t> offer_revision;
  std::string action_id;
  std::optional<std::string> reason;
  friend bool operator==(const RecoveryActionRequest &, const RecoveryActionRequest &) = default;
};

/// p1.fbs P1ScenePreparationRequest.
struct ScenePreparationRequest {
  std::optional<std::string> request_key;
  std::string source_label;
  bool clear_empty_scene{false};
  std::optional<std::string> expected_applied_record_digest;
  std::optional<std::uint64_t> expected_admission_generation;
  std::optional<std::uint64_t> expected_publication_generation;
  friend bool operator==(const ScenePreparationRequest &, const ScenePreparationRequest &) = default;
};

/// p1.fbs P1PersistentValueSetRequest, ...ResetRequest and
/// ...ValuesClearRequest (`value` only for a set; `key`, the revision and
/// the fences not for a clear).
struct PersistentEditRequest {
  std::string request_key;
  std::string source_label;
  std::string project_path;
  std::string key;
  std::string expected_program_revision;
  std::optional<std::uint64_t> program_run_id;
  std::optional<std::uint64_t> expected_run_revision;
  std::optional<CanonicalValue> value;
  friend bool operator==(const PersistentEditRequest &, const PersistentEditRequest &) = default;
};

/// A held node's recovery the run resumes through its selection's Resume
/// (the run owner's own; no wire member).
struct RecoveryResume {
  std::string offer_id;
  std::string action;
  std::string node;
  std::uint64_t attempt{};
  friend bool operator==(const RecoveryResume &, const RecoveryResume &) = default;
};

/// p1.fbs P1SelectionReleaseBody (start_motion, resume_motion), or the run
/// owner's Resume of one held node's selection (`recovery`).
struct SelectionReleaseRequest {
  std::string request_key;
  std::string source_label;
  std::optional<std::string> reason;
  /// The selected groups (`all` names every group).
  std::vector<std::string> group_ids;
  std::optional<std::uint64_t> expected_hold_revision;
  std::optional<RecoveryResume> recovery;
  friend bool operator==(const SelectionReleaseRequest &, const SelectionReleaseRequest &) = default;
};

/// p1.fbs P1ResumeHaltBody.
struct ResumeHaltRequest {
  std::string request_key;
  std::string source_label;
  std::optional<std::uint64_t> expected_run_revision;
  std::optional<std::string> reason;
  friend bool operator==(const ResumeHaltRequest &, const ResumeHaltRequest &) = default;
};

/// p1.fbs P1ManualHandoverBody.
struct ManualHandoverRequest {
  std::string request_key;
  std::string source_label;
  std::optional<std::uint64_t> expected_run_revision;
  std::optional<std::string> reason;
  /// The Kernel operation (shared.fbs OperationIntent, typed: OD-470 (bl)
  /// 137), which the L1 request `read_manual_handover` carries.
  intent::OperationIntent operation;
  friend bool operator==(const ManualHandoverRequest &, const ManualHandoverRequest &) = default;
};

/// p1.fbs P1BlackboardWriteBody, or a stored-value set for the live run.
struct BlackboardWriteRequest {
  std::string request_key;
  std::string source_label;
  std::optional<std::uint64_t> expected_run_revision;
  std::string key;
  CanonicalValue value;
  friend bool operator==(const BlackboardWriteRequest &, const BlackboardWriteRequest &) = default;
};

/// A stored-value reset for the live run (`reset_runtime_blackboard`).
struct ValueResetRequest {
  std::string request_key;
  std::string source_label;
  std::string key;
  friend bool operator==(const ValueResetRequest &, const ValueResetRequest &) = default;
};

/// p1.fbs P1ManualOutcome.
enum class ManualOutcome : std::uint8_t { kSucceeded, kFailed };

/// p1.fbs P1ManualResultBody.
struct ManualResultRequest {
  std::string request_key;
  std::string source_label;
  std::optional<std::uint64_t> expected_run_revision;
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  ManualOutcome outcome{ManualOutcome::kSucceeded};
  /// The typed output (p1.fbs ProgramValue); null: none.
  std::optional<link::params::ProgramValue> output;
  friend bool operator==(const ManualResultRequest &, const ManualResultRequest &) = default;
};

/// p1.fbs P1ProposedInput.
struct ProposedInput {
  std::string path;
  CanonicalValue value;
  friend bool operator==(const ProposedInput &, const ProposedInput &) = default;
};

/// p1.fbs P1NodePreviewBody (`ProgramNodeCorrectionPreviewRequest`); its
/// shape is checked by ValidNodePreviewRequest (node_preview.hpp).
struct NodePreviewRequest {
  /// "" when the request names none.
  std::string request_key;
  RunId program_run_id{};
  std::string program_revision;
  std::string program_binding_id;
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  std::vector<ProposedInput> proposed;
  friend bool operator==(const NodePreviewRequest &, const NodePreviewRequest &) = default;
};

/// p1.fbs P1NodeAvailabilityRequest: the Applied selection's identities.
struct NodeAvailabilityRequest {
  std::string graph_revision;
  std::string node_environment_digest;
  std::string program_binding_id;
  std::string program_revision;
  std::string retained_bundle_id;
  std::string scenario_id;
  std::string source_record_digest;
  friend bool operator==(const NodeAvailabilityRequest &, const NodeAvailabilityRequest &) = default;
};

/// p1.fbs P1CandidateCapacityRequest (absent setting members: the defaults).
struct CandidateCapacityRequest {
  std::optional<std::uint64_t> text_bytes;
  std::optional<std::uint64_t> list_items;
  std::vector<std::string> persistent_keys;
  friend bool operator==(const CandidateCapacityRequest &, const CandidateCapacityRequest &) = default;
};

/// A command's members by its kind; `std::monostate` for one without
/// members (`reconcile_persistent_values`).
using OperatorRequest =
    std::variant<std::monostate, StartRunRequest, ResetCycleRequest, RecoveryActionRequest,
                 ScenePreparationRequest, PersistentEditRequest, SelectionReleaseRequest, ResumeHaltRequest,
                 ManualHandoverRequest, BlackboardWriteRequest, ManualResultRequest, NodePreviewRequest,
                 NodeAvailabilityRequest, CandidateCapacityRequest>;

/// A run command's kind (F5: dispatched by this tag, never by its name; the
/// name is for records and refusal texts only). Start and Resume share
/// SelectionReleaseRequest, so the members alone do not tell them apart.
enum class RunCommandKind : std::uint8_t {
  kResumeMotion,
  kStartMotion,
  kResumeHalt,
  kApplyRecoveryAction,
  kManualResult,
  kWriteRuntimeBlackboard,
  /// An operator Reset of a persistent key the live run holds.
  kResetRuntimeBlackboard,
  kPrepareManualHandover,
};
/// The command's name as records and refusal texts print it (`manual_result`
/// for P1's `stage_manual_result`, as before).
[[nodiscard]] constexpr std::string_view RunCommandKindName(const RunCommandKind kind) noexcept {
  switch (kind) {
    case RunCommandKind::kResumeMotion:
      return "resume_motion";
    case RunCommandKind::kStartMotion:
      return "start_motion";
    case RunCommandKind::kResumeHalt:
      return "resume_halt";
    case RunCommandKind::kApplyRecoveryAction:
      return "apply_recovery_action";
    case RunCommandKind::kManualResult:
      return "manual_result";
    case RunCommandKind::kWriteRuntimeBlackboard:
      return "write_runtime_blackboard";
    case RunCommandKind::kResetRuntimeBlackboard:
      return "reset_runtime_blackboard";
    case RunCommandKind::kPrepareManualHandover:
      return "prepare_manual_handover";
  }
  return "";
}

/// A run command's members (RunCommand, run_owner.hpp).
using RunRequest = std::variant<SelectionReleaseRequest, ResumeHaltRequest, RecoveryActionRequest,
                                ManualResultRequest, BlackboardWriteRequest, ValueResetRequest,
                                ManualHandoverRequest>;

}  // namespace manyforge::program_engine
