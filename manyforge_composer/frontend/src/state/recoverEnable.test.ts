import { describe, expect, it } from 'vitest';
import type { ActionResult, ComponentState, RecoveryPreflight } from '../types/components';
import {
  actionResultText,
  componentSummary,
  componentTone,
  latchCauseText,
  needsRecovery,
  recoveryCauseText,
  stateLabel,
} from './componentPresentation';
import { recoveryTargets } from './activateExecute';
import { recoveryBlockers, recoveryConfirmation, withinConfirmed } from './recoverEnable';
import { errorCatalogRow } from './commandRefusal';

/** The catalogue's compact text of the `estop` stop code (the code itself without a row). */
const ESTOP_TEXT = errorCatalogRow('estop')?.[0] ?? 'estop';

const stop = { code: 'estop' as const, since_ns: 1, vendor_code: 'C2' };
function state(component_id: string, patch: Partial<ComponentState> = {}): ComponentState {
  return { component_id, lifecycle: 'prepared', activity: 'idle', streams: [], capabilities: [], observed_at_ns: 1, ...patch };
}
const owner = state('xarm', { stop });
const arm = state('xarm.arm', { owner_id: 'xarm', reason: { code: 'stopped_by_estop' } });
const io = state('xarm.io', { owner_id: 'xarm' });
const ownerRow = { component_id: 'xarm', owner_id: null, stop, eligibility: 'recover' as const,
  cause: { code: 'estop', vendor_code: 'C2', clearable: true,
    operator_action: 'recover' as const, concerns: ['xarm.arm'] } };
const preflight: RecoveryPreflight = { snapshot_id: 's', components: [ownerRow,
  { component_id: 'xarm.arm', owner_id: 'xarm', cause: null, stop: null, eligibility: 'unknown' }] };

describe('e-stop presentation (OD-54)', () => {
  it('shows the robot controller as E-stop (a stop, not a fault) and its members with the reason', () => {
    expect(stateLabel(owner)).toBe('E-stop');
    expect(componentSummary(owner)).toBe(`E-stop · ${ESTOP_TEXT} (C2)`);
    expect(componentTone(owner)).toBe('warning');
    expect(componentSummary(arm)).toBe('Prepared · Stopped by e-stop');
    expect(latchCauseText({ component_id: 'xarm', kind: 'stop', stop })).toBe(`xarm: ${ESTOP_TEXT} (C2)`);
  });
  it('names the step that stopped a Recover and enable', () => {
    const base: Pick<ActionResult, 'action' | 'started_at_ns' | 'finished_at_ns'> = {
      action: 'enable', started_at_ns: 1, finished_at_ns: 2,
    };
    expect(actionResultText({ ...base, outcome: 'succeeded', phases: [
      { component_id: 'xarm', action: 'recover', outcome: 'succeeded' },
      { component_id: 'xarm.arm', action: 'enable', outcome: 'succeeded' }] })).toBe('Recover and enable succeeded');
    expect(actionResultText({ ...base, outcome: 'failed', phases: [
      { component_id: 'xarm', action: 'recover', outcome: 'failed', error: { code: 'robot_error_not_cleared' } }] }))
      .toBe("Recover and enable stopped: Recover xarm failed: Couldn't clear the robot error");
    expect(actionResultText({ ...base, outcome: 'unknown', phases: [
      { component_id: 'xarm', action: 'recover', outcome: 'succeeded' },
      { component_id: 'xarm.arm', action: 'enable', outcome: 'unknown' }] }))
      .toBe('Recover and enable stopped: Enable xarm.arm, outcome unknown (not resent)');
  });
});

describe('what needs recovery', () => {
  it('a component with its own fault or e-stop, or whose robot controller reports one that concerns it', () => {
    const states = [owner, arm, io];
    expect(needsRecovery(arm, states)).toBe(true);
    // The robot controller's stop applies to every member.
    expect(needsRecovery(io, states)).toBe(true);
    const faulted = state('xarm', { lifecycle: 'fault', fault: { code: 'fault_collision', clearable: true,
      operator_action: 'recover', concerns: ['xarm.arm'], since_ns: 1 } });
    expect(needsRecovery(arm, [faulted, arm, io])).toBe(true);
    expect(needsRecovery(io, [faulted, state('xarm.arm', { owner_id: 'xarm' }), io])).toBe(false);
    expect(needsRecovery(state('sim', { capabilities: ['sim_reset'], fault: faulted.fault }), [])).toBe(false);
    // Robot controllers aren't enabled: only their members are targets.
    expect(recoveryTargets([owner, arm, io])).toEqual(['xarm.arm', 'xarm.io']);
    expect(recoveryTargets([owner, state('xarm.arm', { owner_id: 'xarm', lifecycle: 'enabled' })])).toEqual([]);
  });
});

describe('the confirmation', () => {
  it('sends back exactly the facts shown', () => {
    expect(recoveryConfirmation(preflight)).toEqual({ snapshot_id: 's', confirmed: [
      { component_id: 'xarm', cause_code: 'estop', vendor_code: 'C2', stop_code: 'estop', stop_vendor_code: 'C2', eligibility: 'recover' },
      { component_id: 'xarm.arm', cause_code: null, vendor_code: null, stop_code: null, stop_vendor_code: null, eligibility: 'unknown' },
    ] });
    expect(recoveryCauseText(preflight.components[0]!)).toBe(`xarm: ${ESTOP_TEXT} (C2)`);
    expect(recoveryCauseText(preflight.components[1]!)).toBe('xarm.arm: state unknown until its robot controller recovers');
  });
  it('blocks what cannot be recovered here, and an unknown member without a recoverable robot controller', () => {
    expect(recoveryBlockers(preflight)).toEqual([]);
    expect(recoveryBlockers({ snapshot_id: 's', components: [{ ...ownerRow, eligibility: 'blocked' }] })[0])
      .toMatch(/^xarm: /);
    expect(recoveryBlockers({ snapshot_id: 's', components: [preflight.components[1]!] }))
      .toEqual(["xarm.arm: its state is unknown and its robot controller can't be recovered first."]);
  });
  it('lets a recovered robot controller drop out, and refuses a new or different cause', () => {
    const recovered: RecoveryPreflight = { snapshot_id: 't', components: [
      { ...ownerRow, stop: null, cause: null, eligibility: 'ready' },
      { component_id: 'xarm.io', owner_id: 'xarm', cause: null, stop: null, eligibility: 'ready' }] };
    expect(withinConfirmed(recovered, [preflight])).toBe(true);
    expect(withinConfirmed(preflight, [preflight])).toBe(true);
    const different: RecoveryPreflight = { snapshot_id: 'u', components: [
      { ...ownerRow, stop: null, cause: { ...ownerRow.cause, code: 'fault_collision' } }] };
    expect(withinConfirmed(different, [preflight])).toBe(false);
  });
});
