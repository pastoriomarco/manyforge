#pragma once

// The one computation of Execute/Resume readiness (RunReadiness), from the
// execution host's component model, the Program cycle's facts, the applied
// Program's status and whether a manual operation is resident (industrial
// execution S1.10, OD-416 D3). The Manager runs it for its run-start read
// `run_readiness` (manager-command.sock and the engine link L2); Headless
// calls it through the Python binding for its REST read and the control
// stream's `run_readiness` event. It was `component_model.run_readiness`
// (Python) before; its reasons and order are unchanged. A reason is typed
// (l2.fbs ReadinessReason: code, the ids it names, the typed cause), without
// text: the presentation renders it from the catalog (OD-516 (3.2)).
//
// Pure: no I/O, no lock, no state. A malformed component model is refused
// with `execution_command_response_invalid` (OperatorAlarmError), as the
// host reply's parse refused it.

#include <manyforge_content_identity/canonical_value.hpp>

#include <string>
#include <variant>

namespace manyforge::headless {

/// What readiness needs of the Program cycle.
struct RunCycleFacts final {
  std::string state;
  /// The cycle offers `program_resume_halt` as allowed.
  bool resume_halt_allowed{};
};

/// No current cycle facts, and why: `program_control_state_synchronizing`
/// or `program_control_source_unavailable`.
struct RunCycleUnknown final {
  std::string code;
};

using RunReadinessCycle = std::variant<RunCycleFacts, RunCycleUnknown>;

/// The cycle facts of one Program cycle status (`state`, `allowed_commands`).
[[nodiscard]] RunCycleFacts
RunCycleFactsOf(const content_identity::CanonicalValue &program_cycle);

/// A manual operation the execution host still holds (`resident`), from the
/// host's `control_state` reply (null: none).
[[nodiscard]] bool
ManualOperationResident(const content_identity::CanonicalValue &control_state);

/// The same fact from the host's `read_component_model` reply (its
/// `manual_operation_resident`, read on the component lane): the Manager's
/// run-readiness read (audit R5). Absent or not a bool: false.
[[nodiscard]] bool ComponentModelManualOperationResident(
    const content_identity::CanonicalValue &component_model);

/// The host's `authoring_allowed` in the same reply: the Kernel's cell
/// admission accepts a new claim. Absent or not a bool: false.
[[nodiscard]] bool ComponentModelAuthoringAllowed(
    const content_identity::CanonicalValue &component_model);

/// RunReadiness `{blocked_reasons, can_execute, can_resume, motion_clear}`.
/// `component_model`: the host's `read_component_model` value (its members
/// `component_states`, `cell_latch`, `signal_samples`, `rule_holds`,
/// `required_signal_ids`, `program_motion_component_ids`,
/// `execution_blocks`; others are ignored). `applied_status`: the applied
/// Program status, null when unknown. `authoring_allowed`: false blocks
/// Execute (`cell_admission_pending`) when nothing else does, so Execute is
/// offered only once the Kernel accepts the run. The Program engine's own
/// question passes true: its run's claim is decided by the Kernel itself.
[[nodiscard]] content_identity::CanonicalValue
RunReadiness(const content_identity::CanonicalValue &component_model,
             const RunReadinessCycle &cycle,
             const content_identity::CanonicalValue &applied_status,
             bool manual_operation_in_progress, bool authoring_allowed);

}  // namespace manyforge::headless
