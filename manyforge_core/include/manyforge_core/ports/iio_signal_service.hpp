#pragma once

#include <manyforge_core/types/io_blackboard.hpp>
#include <manyforge_core/types/io_confirm.hpp>
#include <manyforge_core/types/io_rule.hpp>
#include <manyforge_core/types/io_rule_state.hpp>
#include <manyforge_core/types/io_rule_service_configuration.hpp>
#include <manyforge_core/types/io_signal.hpp>
#include <manyforge_core/types/program_mock_simulation.hpp>
#include <memory>
#include <span>

namespace manyforge::core {

/// Read-only observations and zero-claim watches; no physical command authority.
/// The existing host must validate each live Run/node-attempt before registering,
/// serialized with its authoritative teardown. ReleaseRunWatches drains watches
/// after that existing gate has closed; this port is not another Run registry.
class IIoSignalService {
 public:
  virtual ~IIoSignalService() = default;
  /// Trusted existing Kernel/host source owner; public packets cannot install.
  virtual Result<void> InstallProgramBlackboardSource(const IoProgramBlackboardSourceBindingDTO&,
                                                      const std::optional<IoSourceIncarnation>&) {
    return Result<void>::Err(BlackboardUnsupported());
  }
  /// One owner-qualified replacement baseline. Validation precedes mutation;
  /// planned Run/Reset handoff neither creates a source loss nor clears one.
  virtual Result<IoProgramBlackboardAcknowledgementDTO> PublishProgramBlackboardBaseline(
      const IoProgramBlackboardSourceBindingDTO&,
      const std::optional<IoSourceIncarnation>&,
      const IoProgramBlackboardPublicationDTO&) {
    return Result<IoProgramBlackboardAcknowledgementDTO>::Err(BlackboardUnsupported());
  }
  virtual Result<IoProgramBlackboardAcknowledgementDTO> PublishProgramBlackboard(
      const IoProgramBlackboardPublicationDTO&) {
    return Result<IoProgramBlackboardAcknowledgementDTO>::Err(BlackboardUnsupported());
  }
  virtual Result<void> RetireProgramBlackboardSource(const IoProgramBlackboardSourceBindingDTO&) {
    return Result<void>::Err(BlackboardUnsupported());
  }

  /// Positive only for an exact retained retirement record and an available
  /// accepted replacement baseline. Kernel supplies current health/context;
  /// missing or evicted proof never grants a superseded acknowledgement.
  virtual Result<bool> WasProgramBlackboardScopeRetired(const IoProgramBlackboardScopeDTO&) const {
    return Result<bool>::Err(BlackboardUnsupported());
  }

  virtual Result<IoRuleServiceConfigurationDTO> RuleServiceConfiguration() const {
    return Result<IoRuleServiceConfigurationDTO>::Err(RuleUnsupported());
  }

  virtual Result<IoRuleRegistrationDTO> ArmRule(const IoRuleArmRequestDTO&) {
    return Result<IoRuleRegistrationDTO>::Err(RuleUnsupported());
  }
  virtual Result<IoRuleConditionSnapshotDTO> ReadRuleConditionSnapshot(
      const IoRuleRegistrationDTO&) const {
    return Result<IoRuleConditionSnapshotDTO>::Err(RuleUnsupported());
  }
  virtual Result<IoRuleEvidenceDTO> ReadRuleEvidence(const IoRuleRegistrationDTO&) const {
    return Result<IoRuleEvidenceDTO>::Err(RuleUnsupported());
  }
  virtual Result<IoRuleEvidenceDTO> RetireRule(const IoRuleRegistrationDTO&) {
    return Result<IoRuleEvidenceDTO>::Err(RuleUnsupported());
  }
  virtual Result<void> EvaluateRules() { return Result<void>::Err(RuleUnsupported()); }
  /// OD-515 (A1): one rule-state slot per rule of the installed catalog,
  /// reserved at Apply (the catalog's sorted rule ids; slot index = the
  /// Kernel's rule index). The same table again is inert.
  virtual Result<void> ReserveRuleStates(std::span<const InterruptPolicyId>) {
    return Result<void>::Err(RuleUnsupported());
  }
  /// The Kernel's changed rule states, handed over after its unlock; a newer
  /// `state_sequence` wins, an older or equal one is inert. Node conditions
  /// read the slots at their next evaluation.
  virtual Result<void> UpdateRuleStates(std::span<IoRuleStateSlotDTO>) {
    return Result<void>::Err(RuleUnsupported());
  }
  /// The host's changed device anomaly values (`io_anomaly.<component>.<name>`
  /// in a condition), one row per device; the service keeps one slot per
  /// device of its catalog, reserved at construction. Conditions read the
  /// slots at their next evaluation; a device of no slot has no consumer and
  /// its row is ignored.
  virtual Result<void> UpdateIoAnomalies(std::span<const IoAnomalyRowDTO>) {
    return Result<void>::Err(RuleUnsupported());
  }
  virtual Result<std::optional<TimePoint>> NextRuleExpiry() const {
    return Result<std::optional<TimePoint>>::Err(RuleUnsupported());
  }
  /// OD-651: bind one arm's confirm items at the arm (allocates; never on
  /// the send path): each item's one input resolved to its I/O signal, the
  /// served Program values' source and key position, or its rule's state
  /// slot; each condition checked. Refused for an unknown signal, a key the
  /// served values do not carry or carry with another type, or a condition
  /// that is not one input's comparison.
  virtual Result<std::shared_ptr<IoConfirmBinding>> BindConfirm(std::span<const IoConfirmItemDTO>) {
    return Result<std::shared_ptr<IoConfirmBinding>>::Err(RuleUnsupported());
  }
  /// OD-651: one coherent read of exactly the bound items' sources, under the
  /// service's one lock, at the time of the call (the send): each value
  /// qualified as a rule input is (an I/O sample valid, available, of the
  /// current incarnation and loss generation and, for an age-checked signal,
  /// not older than `maximum_age_ns` nor received in the future; a served key
  /// present in the current publication; a rule state received and known),
  /// then each condition evaluated, with no latch and no evidence vectors.
  /// The index of the first item that did not qualify or did not give its
  /// expected result, else kIoConfirmPassed (evidence written into the
  /// binding). Bounded by the bound items; no allocation, I/O or logging.
  /// A binding this service did not make fails item 0.
  [[nodiscard]] virtual std::size_t ReadConfirm(IoConfirmBinding&) noexcept { return 0U; }
  /// Clears one output's core-held `changed_outside` signal
  /// (node `io.clear_outside_change`); refused for an output without it.
  virtual Result<void> ClearOutsideChange(const IoSignalId&) {
    return Result<void>::Err(ChangedOutsideUnsupported());
  }
  /// Clears every `changed_outside` signal of a component that became
  /// `prepared` (the value at that moment isn't a change).
  virtual Result<void> ClearComponentOutsideChanges(const ControllableComponentId&) {
    return Result<void>::Err(ChangedOutsideUnsupported());
  }
  virtual Result<IoSignalObservationDTO> ReadSignal(const IoSignalId& signal) const = 0;
  virtual Result<IoWatchRegistrationDTO> RegisterLevelWatch(
      const IoLevelWatchRequestDTO& request) = 0;
  virtual Result<IoWatchResultDTO> ReadWatch(const IoWatchRegistrationDTO& registration) const = 0;
  virtual Result<void> ReleaseWatch(const IoWatchRegistrationDTO& registration) = 0;
  // The existing Kernel gate owns late-register fencing. This service only
  // erases actual watches for the exact attempt, never installs tombstones.
  virtual Result<void> ReleaseNodeWatches(const IoWatchScopeDTO&) {
    return Result<void>::Err(MakeError("unsupported_capability", ErrorReason::io_watch_scope_release_unsupported));
  }
  virtual Result<void> ReleaseRunWatches(const ProgramRunNumber& run_id) = 0;

  /// Called only under the existing current captured Run admission lock,
  /// serialized with ReleaseRunWatches. The service alone owns bounded per-node
  /// index/replay/timers; the Kernel must not duplicate that ordering state.
  /// Same index/attempt/rows returns the original success OR error inertly.
  /// maximum_node_entries is the actual captured node-table size, not caller
  /// capacity. There is no condition evaluator or physical command grant.
  /// Explicit initial actual paused state AND complete held-node mask must be
  /// accepted before the first node START; absence never means running.
  /// Effective pause is Run paused OR node held. Changes retain remaining time.
  /// Lower revisions are inert; equal revision with another snapshot refuses.
  virtual Result<void> SetProgramRunMockSimulationPaused(
      const ProgramRunMockSimulationPauseRequestDTO&) {
    return Result<void>::Err(MakeError("unsupported_capability", ErrorReason::mock_simulation_unsupported));
  }

  /// End affects only the exact current captured Run/node occurrence. Older
  /// END is inert; retained original START results are never republished.
  virtual Result<void> EndProgramNodeMockSimulation(
      const ProgramNodeMockSimulationScopeDTO&, std::size_t maximum_node_entries) {
    (void)maximum_node_entries;
    return Result<void>::Err(MakeError("unsupported_capability", ErrorReason::mock_simulation_unsupported));
  }

  virtual Result<ProgramNodeMockSimulationAcknowledgementDTO>
  StartProgramNodeMockSimulation(
      const ProgramNodeMockSimulationRequestDTO&,
      std::span<const ResolvedProgramMockSimulationSignalDTO>, std::size_t maximum_node_entries) {
    (void)maximum_node_entries;
    return Result<ProgramNodeMockSimulationAcknowledgementDTO>::Err(MakeError("unsupported_capability", ErrorReason::mock_simulation_unsupported));
  }

 private:
  static ErrorDTO BlackboardUnsupported() {
    return MakeError("unsupported_capability", ErrorReason::program_bb_service_unsupported);
  }
  static ErrorDTO ChangedOutsideUnsupported() {
    return MakeError("unsupported_capability", ErrorReason::io_changed_outside_unsupported);
  }
  static ErrorDTO RuleUnsupported() {
    return MakeError("unsupported_capability", ErrorReason::io_rule_service_unsupported);
  }
};

}  // namespace manyforge::core
