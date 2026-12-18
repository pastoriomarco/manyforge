import { expect, it } from 'vitest';
import type { ComposerHeadlessState } from '../types/headless';
import { buildProgramResetRequest } from './useProgramRuntime';
it('ordinary Idle Reset carries genuine null run/claim/terminal with the exact cycle', () => {
  const cycle = { state: 'idle_after_reset', programRunId: null, cycleClaimGeneration: null,
    terminalOrSettlementReference: null, cycleGeneration: 4,
    allowedCommands: [{ commandKind: 'program_reset', allowed: true }] };
  const snapshot = { programCycle: cycle } as unknown as ComposerHeadlessState;
  expect(buildProgramResetRequest(snapshot)).toMatchObject({
    program_run_id: null, expected_cycle_generation: 4,
    expected_claim_generation: null, terminal_reference: null, settlement_evidence_digest: null });
  for (const changed of [{ state: 'running' }, { cycleClaimGeneration: 3 }, { terminalOrSettlementReference: 'old' }])
    expect(buildProgramResetRequest(
      { programCycle: { ...cycle, ...changed } } as unknown as ComposerHeadlessState,
    )).toBeNull();
});

it('a run-less Reset after a failed idle Reset is sent with the exact cycle and options', () => {
  const cycle = { state: 'terminal_awaiting_reset', programRunId: null, cycleClaimGeneration: null,
    terminalOrSettlementReference: null, cycleGeneration: 7,
    allowedCommands: [{ commandKind: 'program_reset', allowed: true }] };
  const snapshot = { programCycle: cycle } as unknown as ComposerHeadlessState;
  expect(buildProgramResetRequest(snapshot, { resetRobotPosition: true })).toMatchObject({
    program_run_id: null, expected_cycle_generation: 7, expected_claim_generation: null,
    terminal_reference: null, settlement_evidence_digest: null,
    reload_initial_scene: false, reset_robot_position: true, reset_stored_values: false });
  // The owner's permission still decides.
  expect(buildProgramResetRequest({ programCycle: { ...cycle,
    allowedCommands: [{ commandKind: 'program_reset', allowed: false }] } } as unknown as ComposerHeadlessState))
    .toBeNull();
  // Other identity fields keep it unsent.
  for (const changed of [{ cycleClaimGeneration: 3 }, { terminalOrSettlementReference: 'old' }])
    expect(buildProgramResetRequest(
      { programCycle: { ...cycle, ...changed } } as unknown as ComposerHeadlessState,
    )).toBeNull();
});

it('a run-less Reset while resetting or running is not sent', () => {
  const cycle = { programRunId: null, cycleClaimGeneration: null,
    terminalOrSettlementReference: null, cycleGeneration: 7,
    allowedCommands: [{ commandKind: 'program_reset', allowed: true }] };
  for (const state of ['resetting', 'running'])
    expect(buildProgramResetRequest(
      { programCycle: { ...cycle, state } } as unknown as ComposerHeadlessState,
    )).toBeNull();
});

it('idle Reset still uses the caller options, including the empty contract-141 Reset', () => {
  const cycle = { state: 'idle_after_reset', programRunId: null, cycleClaimGeneration: null,
    terminalOrSettlementReference: null, cycleGeneration: 4,
    currentCommandKind: null, resetOptions: null,
    allowedCommands: [{ commandKind: 'program_reset', allowed: true }] };
  const snapshot = { programCycle: cycle } as unknown as ComposerHeadlessState;
  expect(buildProgramResetRequest(snapshot)).toMatchObject({
    program_run_id: null, reload_initial_scene: false, reset_robot_position: false });
  expect(buildProgramResetRequest(snapshot, { resetRobotPosition: true })).toMatchObject({
    reload_initial_scene: false, reset_robot_position: true, reset_stored_values: false });
  // Reset stored values is its own selector, independent of Reload initial scene (OD-393).
  expect(buildProgramResetRequest(snapshot, { resetStoredValues: true })).toMatchObject({
    reload_initial_scene: false, reset_robot_position: false, reset_stored_values: true });
});
