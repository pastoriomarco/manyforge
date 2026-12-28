import { afterEach, describe, expect, it, vi } from 'vitest';

import { parseApplyResult, parseCellLatch, parseComponentState, parseRunReadiness, parseSignalSample } from '../api/parsers/components';
import { applyFailureParts, applyImpactSummary, applyResultText } from '../components/ApplyImpact';
import { applyPreviewFixture } from '../test/applyPreview';
import { COMPONENT_CAPABILITIES } from '../types/components';
import {
  ageText,
  actionResultText,
  blockedReasonText,
  ruleHoldMeeting,
  codedErrorText,
  componentStateDetail,
  componentStateTree,
  componentSummary,
  componentTone,
  enableAllTargets,
  faultPresentation,
  flattenComponentTree,
  prepareAllTargets,
  haltCauseText,
  latchCauseText,
  latchSummary,
  offeredActions,
  ownerIds,
  reasonText,
  runEndPresentation,
  COMPONENT_STATES_UNAVAILABLE,
  missingComponentStateText,
  streamLabel,
  stopText,
  typedErrorText,
} from './componentPresentation';
import { errorCatalogRow } from './commandRefusal';

const robot = {
  component_id: 'lite6_robot',
  lifecycle: 'fault',
  fault: {
    code: 'fault_protective_stop', clearable: true, operator_action: 'enable',
    vendor_code: 'C31', external_text: { text: 'Abnormal current', cut: false }, since_ns: 5,
  },
  activity: 'idle',
  streams: [{ stream_id: 'joints', freshness: 'fresh', age_ns: 1000 }],
  capabilities: ['reset_position', 'io_manual_write'],
  observed_at_ns: 10,
};

afterEach(() => vi.unstubAllEnvs());

describe('component model v2 wire parsing', () => {
  it('parses a component state with its fault, keeping the contract field names', () => {
    const state = parseComponentState(robot, 'state');
    expect(state.fault?.operator_action).toBe('enable');
    expect(state.streams[0]).toEqual({ stream_id: 'joints', freshness: 'fresh', age_ns: 1000 });
    expect(() => parseComponentState({ ...robot, lifecycle: 'active' }, 'state')).toThrow();
  });

  it('parses a fault\'s UTC start and a launch fault\'s output tail (its external text), both optional', () => {
    const plain = parseComponentState({ ...robot, fault: { ...robot.fault, external_text: undefined } }, 'state').fault!;
    expect(plain).not.toHaveProperty('since_utc_ns');
    expect(plain).not.toHaveProperty('external_text');
    expect(faultPresentation(plain)).toMatchObject({ since: null, sinceUtc: null, outputTail: null, externalText: null });
    const tail = { text: 'Traceback\nValueError: bad config', cut: true };
    const launched = parseComponentState({ ...robot, fault: {
      code: 'fault_process_exited', clearable: true, operator_action: 'recover', since_ns: 5,
      since_utc_ns: '1795514400123000000', external_text: tail, details: { exit_status: 1, pid: 42 },
    }, stop: { code: 'estop', since_ns: 5, since_utc_ns: 1_795_514_400_000_000_000 } }, 'state');
    expect(launched.fault).toMatchObject({ since_utc_ns: '1795514400123000000', external_text: tail,
      details: { exit_status: 1, pid: 42 } });
    expect(launched.stop?.since_utc_ns).toBe('1795514400000000000');
    // Shown in the browser's local time (UTC+05:30 here), UTC for the tooltip.
    vi.stubEnv('TZ', 'Asia/Kolkata');
    expect(faultPresentation(launched.fault!, 1_795_514_400_123 + 125_000)).toMatchObject({
      since: 'since 2026-11-24 15:30:00.123 (2 min ago)',
      sinceUtc: '2026-11-24 10:00:00.123 UTC',
      outputTail: 'Traceback\nValueError: bad config\n(cut)',
      externalText: null,
    });
    expect(() => parseComponentState({ ...robot, fault: { ...robot.fault, since_utc_ns: -1 } }, 'state')).toThrow();
    expect(() => parseComponentState({ ...robot, fault: { ...robot.fault, external_text: { text: 'x' } } }, 'state'))
      .toThrow();
  });

  it('parses a fault\'s typed cause and presents it from the catalogue', () => {
    const failed = parseComponentState({ ...robot, fault: {
      code: 'fault_ros_transport_failed', clearable: true, operator_action: 'recover', since_ns: 5,
      cause: { code: 'ros_graph_watch_failed', producer: 'kernel' },
    } }, 'state').fault!;
    expect(failed.cause).toEqual({ code: 'ros_graph_watch_failed', producer: 'kernel' });
    expect(faultPresentation(failed)).toMatchObject({
      title: 'ROS connection failed', cause: 'Cause: Component ROS graph watch failed', externalText: null,
    });
    expect(faultPresentation(parseComponentState(robot, 'state').fault!).cause).toBeNull();
    expect(() => parseComponentState({ ...robot, fault: { ...robot.fault, cause: { code: 'x' } } }, 'state'))
      .toThrow();
  });

  it('accepts a steady-clock since_ns above 2^53 as decimal text', () => {
    const late = parseComponentState({ ...robot, fault: { ...robot.fault, since_ns: '9007199254740993' },
      stop: { code: 'estop', since_ns: '9007199254740993' } }, 'state');
    expect(late.fault?.since_ns).toBe(Number('9007199254740993'));
    expect(late.stop?.since_ns).toBe(Number('9007199254740993'));
    expect(() => parseComponentState({ ...robot, fault: { ...robot.fault, since_ns: '01' } }, 'state')).toThrow();
  });

  it('parses the optional read-only details', () => {
    expect(parseComponentState(robot, 'state')).not.toHaveProperty('details');
    const details = [{ name: 'Mode', value: '1' }, { name: 'Error code', value: 'C2' }];
    expect(parseComponentState({ ...robot, details }, 'state').details).toEqual(details);
    expect(() => parseComponentState({ ...robot, details: [{ name: 'Mode', value: 1 }] }, 'state')).toThrow();
  });

  it('parses the optional endpoints', () => {
    expect(parseComponentState(robot, 'state')).not.toHaveProperty('endpoints');
    const endpoints = [{ role_id: 'assistant_request', url: 'http://127.0.0.1:41234' }];
    expect(parseComponentState({ ...robot, endpoints }, 'state').endpoints).toEqual(endpoints);
    expect(() => parseComponentState({ ...robot, endpoints: [{ role_id: 'assistant_request' }] }, 'state'))
      .toThrow();
  });

  it('parses latch, readiness, samples and Apply results', () => {
    expect(parseCellLatch({ latched: true, causes: [{ component_id: 'a', kind: 'offline' }] }).causes[0])
      .toEqual({ component_id: 'a', kind: 'offline' });
    // The REST rendering's `message` is dropped; a cause is kept typed.
    const cause = { code: 'component_fault', reason: null, producer: 'execution_host' };
    expect(parseRunReadiness({ can_execute: false, can_resume: false, motion_clear: false, blocked_reasons: [
      { code: 'rule_holds', message: 'held', rule_id: 'door' },
      { code: 'component_unhealthy', message: 'x', component_id: 'arm', cause },
    ] }).blocked_reasons).toEqual([{ code: 'rule_holds', rule_id: 'door' },
      { code: 'component_unhealthy', component_id: 'arm', cause }]);
    expect(() => parseRunReadiness({ can_execute: false, can_resume: false, motion_clear: false, blocked_reasons: [
      { code: 'component_unhealthy', cause: { code: 'component_fault' } },
    ] })).toThrow();
    // An ErrorCause has no details.
    expect(() => parseRunReadiness({ can_execute: false, can_resume: false, motion_clear: false, blocked_reasons: [
      { code: 'component_unhealthy', component_id: 'arm', cause: { ...cause, details: {} } },
    ] })).toThrow();
    expect(parseSignalSample({ signal_id: 'plc/DO1', value: true, source: 'outside', age_ns: 2, fresh: true,
      controller_owned: false }, 's').source).toBe('outside');
    expect(() => parseSignalSample({ signal_id: 'x', value: 'on', source: 'device', age_ns: 0, fresh: true }, 's'))
      .toThrow();
    expect(parseApplyResult({ outcome: 'succeeded', components: [
      { component_id: 'a', disposition: 'replace', lifecycle_after: 'prepared' },
      { component_id: 'b', disposition: 'remove' },
    ] }).components).toEqual([
      { component_id: 'a', disposition: 'replace', lifecycle_after: 'prepared' },
      { component_id: 'b', disposition: 'remove' },
    ]);
  });
});

/** The catalogue's compact text of a code; the code itself without a row. */
const compact = (code: string) => errorCatalogRow(code)?.[0] ?? code;

describe('component model v2 presentation', () => {
  it('offers the lifecycle actions plus declared action capabilities only', () => {
    expect(offeredActions(parseComponentState(robot, 'state')))
      .toEqual(['prepare', 'enable', 'disable', 'recover', 'reset_position']);
  });

  it('shows a fault in red with its catalogue text, operator action and vendor detail', () => {
    const state = parseComponentState(robot, 'state');
    expect(componentTone(state)).toBe('error');
    const fault = faultPresentation(state.fault!);
    expect(fault.title).toBe('Robot stopped itself');
    expect(fault.operatorAction).toBe('Enable');
    expect(fault.vendor).toBe('Vendor: C31');
    expect(fault.externalText).toBe('"Abnormal current"');
    expect(componentSummary(state)).toBe('Fault · Robot stopped itself');
  });

  it('declares sim_reset as a component capability and offers it as an action', () => {
    expect(COMPONENT_CAPABILITIES).toContain('sim_reset');
    const simulator = parseComponentState({
      component_id: 'isaac_sim', lifecycle: 'enabled', activity: 'idle',
      streams: [], capabilities: ['sim_reset'], observed_at_ns: 10,
    }, 'simulator');
    expect(offeredActions(simulator)).toContain('sim_reset');
  });

  it('shows a simulator fault as a warning while preserving its reported state and reason', () => {
    const fault = parseComponentState({
      component_id: 'isaac_sim', lifecycle: 'fault', activity: 'idle',
      fault: {
        code: 'fault_process_exited',
        clearable: true, operator_action: 'recover', since_ns: 5,
      },
      streams: [], capabilities: ['sim_reset'], observed_at_ns: 10,
    }, 'simulator');
    expect(componentTone(fault)).toBe('warning');
    expect(fault.lifecycle).toBe('fault');
    expect(fault.fault?.code).toBe('fault_process_exited');
  });

  it('keeps an unreachable simulator offline and presents it as a warning', () => {
    const simulator = parseComponentState({
      component_id: 'isaac_sim', lifecycle: 'offline', activity: 'idle',
      reason: { code: 'simulator_unreachable' },
      streams: [], capabilities: ['sim_reset'], observed_at_ns: 10,
    }, 'simulator');
    expect(componentTone(simulator)).toBe('warning');
    expect(simulator.lifecycle).toBe('offline');
    expect(simulator.reason?.code).toBe('simulator_unreachable');
  });

  it('shows an unknown simulator action as a warning and preserves its action result', () => {
    const simulator = parseComponentState({
      component_id: 'isaac_sim', lifecycle: 'enabled', activity: 'idle',
      last_action: { action: 'sim_reset', outcome: 'unknown', started_at_ns: 1, finished_at_ns: 2 },
      streams: [], capabilities: ['sim_reset'], observed_at_ns: 10,
    }, 'simulator');
    expect(componentTone(simulator)).toBe('warning');
    expect(actionResultText(simulator.last_action!)).toBe(
      'Reset simulation: outcome unknown (not resent)',
    );
  });

  it('explains partial activation and offers Disable and Recover', () => {
    const tool = parseComponentState({
      component_id: 'tool', lifecycle: 'not_prepared', activity: 'idle',
      reason: { code: 'ros2_control_partial_activation' },
      streams: [], capabilities: [], observed_at_ns: 1,
    }, 'tool');
    expect(componentSummary(tool)).toBe('Not prepared · Tool partially active');
    expect(offeredActions(tool)).toContain('disable');
    expect(offeredActions(tool)).toContain('recover');
  });

  it('shows a simulated component that stays enabled while the simulation is not playing (SIM-1)', () => {
    const state = parseComponentState({
      component_id: 'isaac_ur10e_light_robot', lifecycle: 'enabled', activity: 'idle',
      reason: { code: 'simulation_not_playing' },
      streams: [{ stream_id: 'measured_joints', freshness: 'stale', age_ns: 2_000_000_000 }],
      capabilities: [], observed_at_ns: 1,
    }, 'state');
    expect(componentTone(state)).toBe('ok');
    expect(componentSummary(state)).toBe('Enabled · Simulation not playing');
  });

  it('shows a component whose last Stop ended uncontained as stop unconfirmed, activity unknown (F2)', () => {
    const reason = { code: 'stop_unconfirmed' };
    const state = parseComponentState({
      component_id: 'lite6_robot', lifecycle: 'enabled', activity: 'unknown', reason,
      streams: [], capabilities: [], observed_at_ns: 1,
    }, 'state');
    expect(componentTone(state)).toBe('warning');
    expect(componentSummary(state)).toBe('Enabled · Stop not confirmed · activity unknown');
    // The latch cause carries the same reason.
    const latch = parseCellLatch({ latched: true, causes: [
      { component_id: 'lite6_robot', kind: 'activity_unknown', reason },
    ] });
    expect(latch.causes[0]?.reason).toEqual(reason);
    expect(latchCauseText(latch.causes[0]!)).toBe('lite6_robot: Stop not confirmed');
    expect(latchCauseText({ component_id: 'a', kind: 'activity_unknown' }))
      .toBe("a: can't report whether it is still moving");
  });

  it('names the cause of a Halt from its Stop, and nothing for other or unknown kinds', () => {
    const cause = (kind: string, sourceLabel: string | null = null) => haltCauseText({ kind, sourceLabel });
    // The catalogue's compact text of each cause's reason token.
    expect(cause('halt')).toBe('Halted by the operator');
    expect(cause('halt', 'composer_ui')).toBe('Halted by the operator');
    expect(cause('halt', 'disk_cannot_keep_records'))
      .toBe("Halted: the disk cannot keep ManyForge's records");
    expect(cause('halt', 'disk_cannot_keep_records')).toBe(errorCatalogRow('disk_cannot_keep_records')?.[0]);
    expect(cause('internal_fault')).toBe('Halted: internal fault');
    expect(cause('stop_failed_halt')).toBe('Halted: a stop was not confirmed');
    expect(cause('runner_loss')).toBe('Halted: the Program runner stopped answering');
    for (const kind of ['constructor', 'toString']) {
      expect(cause(kind)).toBeNull();
    }
    for (const kind of ['planned_stop', 'program_end', 'cell_stop', 'stop_all', 'some_future_kind', '']) {
      expect(cause(kind)).toBeNull();
    }
    expect(haltCauseText(null)).toBeNull();
  });

  it('summarizes the latch as "N errors require attention · <leading cause>"', () => {
    expect(latchSummary({ latched: false, causes: [] })).toBeNull();
    expect(latchSummary({ latched: true, causes: [{ component_id: 'a', kind: 'offline' }] })).toBe('a: offline');
    expect(latchSummary({ latched: true, causes: [
      { component_id: 'a', kind: 'activity_unknown' }, { component_id: 'b', kind: 'offline' },
    ] })).toBe("2 errors require attention · a: can't report whether it is still moving");
  });

  it('names blocked reasons with their ids and run ends with their cause', () => {
    expect(blockedReasonText({ code: 'component_not_enabled', component_id: 'lite6_robot' }))
      .toBe('lite6_robot: Component not enabled');
    expect(runEndPresentation({ end_reason: 'completed', details: {} }).tone).toBe('neutral');
    expect(runEndPresentation({ end_reason: 'stopped', details: { stopped_by: 'rule', rule_id: 'door' } }).text)
      .toBe('Stopped by rule door');
    expect(runEndPresentation({ end_reason: 'cell_fault', details: { component_id: 'lite6_robot' } }))
      .toMatchObject({ label: 'Ended by a cell fault', tone: 'error' });
    expect(ageText(2_500_000)).toBe('3 ms');
  });

  it('names the blocked pair for a failed candidate without treating clearance as contact', () => {
    const cause = { code: 'ik_failed', producer: 'planner', reason: 'native_ik_collision' };
    const pair = { collision_body_a: 'left jaw', collision_body_b: 'part 1.3',
      failure_stage: 'approach', candidate_index: 0 };
    const blocked = { code: 'no_feasible_candidate', producer: 'runner', cause,
      details: { ...pair, classification: 'contact' } };
    expect(typedErrorText(blocked)).toBe('left jaw touches part 1.3');
    expect(typedErrorText({ ...blocked, cause: { code: 'invariant_violation', producer: 'kernel',
      reason: 'carried_object_physical_parent_ambiguous' } }))
      .toBe('Multiple rigid bodies could carry the object');
    expect(runEndPresentation({ end_reason: 'failed',
      details: { node_instance_id: 'pick_part.plan', error: blocked } }).text)
      .toBe('Ended by failure at pick_part.plan: left jaw touches part 1.3');
    expect(typedErrorText({ ...blocked, details: { ...pair, collision_body_b: 'the occupancy map',
      classification: 'clearance' } })).toBe('left jaw is too close to the occupancy map');
    expect(typedErrorText({ ...blocked, details: { ...pair, classification: 'clearance' },
      cause: { ...cause, external_text: { text: 'outside', cut: true } } }))
      .toBe('left jaw is too close to part 1.3 · "outside" (cut)');
    // An incomplete pair cannot support a claim about a specific object.
    expect(typedErrorText({ ...blocked, details: { ...blocked.details, collision_body_a: '' } }))
      .toBe('The collision check blocked this arm position');
  });

  it('describes a failed IK search without claiming that the grasp is out of reach', () => {
    const cause = { code: 'ik_failed', producer: 'planner', reason: 'native_ik_no_solution' };
    expect(typedErrorText({ code: 'no_feasible_candidate', cause, details: {} }))
      .toBe('No arm position found for this grasp');
    expect(typedErrorText({ code: 'other', cause, details: {} }))
      .toBe(`other — cause: ${compact('ik_failed')}: ${compact('native_ik_no_solution')}`);
  });

  it('renders a stop, a typed cause and an error reason from the catalogue plus the marked external text', () => {
    expect(stopText({ code: 'estop', since_ns: 1 })).toBe(compact('estop'));
    expect(stopText({ code: 'estop', since_ns: 1, vendor_code: 'C2' })).toBe(`${compact('estop')} (C2)`);
    expect(stopText({ code: 'estop', since_ns: 1, vendor_code: 'C2',
      external_text: { text: 'Emergency input', cut: true } }))
      .toBe(`${compact('estop')} (C2) · "Emergency input" (cut)`);
    expect(stopText({ code: 'estop', since_ns: 1, external_text: { text: 'x', cut: true } }))
      .toBe(`${compact('estop')} · "x" (cut)`);
    const cause = { code: 'component_fault', reason: 'fault_protective_stop', producer: 'execution_host',
      details: { component_id: 'arm' }, external_text: { text: 'Abnormal current', cut: false } };
    expect(blockedReasonText({ code: 'component_unhealthy', component_id: 'arm', cause })).toBe(
      `arm: ${compact('component_unhealthy')} — cause: ${compact('component_fault')}: ${compact('fault_protective_stop')}`
      + ' · "Abnormal current"');
    expect(blockedReasonText({ code: 'cell_latched', cause: { ...cause, reason: null } }))
      .toBe(`${compact('cell_latched')} — cause: ${compact('component_fault')} · "Abnormal current"`);
    expect(codedErrorText({ code: 'a_code_without_a_row' })).toBe('a_code_without_a_row');
    // A stopped motion names the component and its fault; unnamed, the text isn't repeated.
    expect(typedErrorText({ code: 'component_fault', reason: 'component_fault',
      details: { component_id: 'lite6', fault_code: 'fault_communication' } })).toBe('lite6: Connection lost');
    expect(typedErrorText({ code: 'component_fault', reason: 'component_fault', details: {} }))
      .toBe(compact('component_fault'));
    expect(codedErrorText({ code: 'component_action_outcome_unknown', reason: 'owner_unavailable' }))
      .toBe(`${compact('component_action_outcome_unknown')}: ${compact('owner_unavailable')}`);
    expect(actionResultText({ action: 'enable', outcome: 'failed', started_at_ns: 1, finished_at_ns: 2,
      error: { code: 'owner_not_prepared', cause } }))
      .toBe(`Enable failed: ${compact('owner_not_prepared')}`);
    // A failed Prepare names its typed cause: the starter's code and its text.
    expect(actionResultText({ action: 'prepare', outcome: 'failed', started_at_ns: 1, finished_at_ns: 2,
      error: { code: 'component_process_start_failed', vendor_code: 'starter_camera_not_found',
        external_text: { text: '243322073694', cut: false } } }))
      .toBe(`Prepare failed: ${compact('component_process_start_failed')} (starter_camera_not_found)`
        + ' · "243322073694"');
  });

  it('states the Preview impact and the Apply result', () => {
    expect(applyImpactSummary(applyPreviewFixture([
      { component_id: 'lite6_robot', disposition: 'replace', reasons: ['mount'], restarts: true },
      { component_id: 'lite_gripper', disposition: 'replace', reasons: ['mount'], restarts: true },
      { component_id: 'camera', disposition: 'retain', reasons: [], restarts: false },
    ]))).toBe('Restarts lite6_robot and lite_gripper; the others keep running.');
    expect(applyResultText({ outcome: 'succeeded', components: [
      { component_id: 'old_arm', disposition: 'remove' },
      { component_id: 'arm', disposition: 'add', lifecycle_after: 'prepared' },
    ] })).toBe('Applied: old_arm removed, arm prepared.');
    // The Apply continues past a failed step; each failure is named.
    const gripperError = { code: 'component_action_outcome_unknown', message: 'no reply' };
    const memberError = { code: 'owner_not_prepared', message: 'owner' };
    expect(applyResultText(parseApplyResult({ outcome: 'failed', error: gripperError, components: [
      { component_id: 'lite6_robot', disposition: 'add', lifecycle_after: 'prepared' },
      { component_id: 'gripper', disposition: 'add', lifecycle_after: 'not_prepared', error: gripperError },
      { component_id: 'io_member', disposition: 'add', lifecycle_after: 'offline', error: memberError },
      { component_id: 'camera', disposition: 'retain', lifecycle_after: 'enabled' },
    ] }))).toBe(`Apply failed: lite6_robot prepared; gripper: ${codedErrorText(gripperError)}; `
      + `io_member: ${codedErrorText(memberError)}.`);
    expect(applyResultText({ outcome: 'failed', components: [],
      error: { code: 'cell_latched', message: 'x' } })).toContain('Cell latched');
    // The Apply's own failure (no component row carries it) leads the line.
    const fenceError = { code: 'apply_fence_evidence_failed', message: 'fence' };
    expect(applyResultText({ outcome: 'failed', error: fenceError, components: [
      { component_id: 'lite6_robot', disposition: 'replace', lifecycle_after: 'prepared' },
    ] })).toBe(`Apply failed: ${codedErrorText(fenceError)}; lite6_robot prepared.`);
    // Both: the Apply's own failure first, the component's on its named row.
    const duplicate = { code: 'duplicate_component_instance', message: 'conflicting endpoints' };
    expect(applyResultText({ outcome: 'failed', error: fenceError, components: [
      { component_id: 'lite6', disposition: 'replace', lifecycle_after: 'prepared' },
      { component_id: 'lite_gripper', disposition: 'replace', lifecycle_after: 'prepared', error: duplicate },
    ] })).toBe(`Apply failed: ${codedErrorText(fenceError)}; lite6 prepared; `
      + `lite_gripper: ${codedErrorText(duplicate)}.`);
    // A host refusal names its typed cause on the component it concerns; a
    // component the failed Apply never installed isn't called removed.
    const site = { code: 'site_settings_unavailable',
      message: 'component lite6_robot: no site settings file is configured for this machine' };
    expect(applyResultText({ outcome: 'failed', error: site, components: [
      { component_id: 'lite6', disposition: 'add' },
      { component_id: 'lite6_robot', disposition: 'add', error: site },
      { component_id: 'old_arm', disposition: 'remove' },
    ] })).toBe('Apply failed: lite6 not in the cell; lite6_robot: No site settings file; old_arm removed.');
    // A failed Load shows the first failure alone; the rows are the detail.
    expect(applyFailureParts({ outcome: 'failed', error: site, components: [
      { component_id: 'lite6', disposition: 'add' },
      { component_id: 'lite6_robot', disposition: 'add', error: site },
      { component_id: 'old_arm', disposition: 'remove' },
    ] })).toEqual({
      headline: 'Apply failed: No site settings file.',
      rows: ['lite6 not in the cell', 'lite6_robot: No site settings file', 'old_arm removed'],
    });
    expect(applyFailureParts({ outcome: 'failed', components: [] }).headline).toBe('Apply failed.');
  });
});

describe('robot controllers: owners and members', () => {
  const owner = parseComponentState({
    component_id: 'lite6', lifecycle: 'fault',
    fault: { code: 'fault_protective_stop', clearable: true, operator_action: 'recover',
      concerns: ['lite6_robot', 'lite6_robot_controller_io'], since_ns: 5 },
    activity: 'idle', streams: [], capabilities: ['power_off', 'reboot'], observed_at_ns: 10,
  }, 'owner');
  const arm = parseComponentState({
    component_id: 'lite6_robot', owner_id: 'lite6', role: 'arm', lifecycle: 'offline',
    reason: { code: 'owner_unavailable' },
    activity: 'idle', streams: [], capabilities: [], observed_at_ns: 10,
  }, 'arm');
  const io = parseComponentState({
    component_id: 'lite6_robot_controller_io', owner_id: 'lite6', role: 'controller_io', lifecycle: 'prepared',
    activity: 'idle', streams: [], capabilities: ['io_manual_write'], observed_at_ns: 10,
  }, 'io');
  const plc = parseComponentState({
    component_id: 'plc', lifecycle: 'enabled', activity: 'idle', streams: [], capabilities: [], observed_at_ns: 10,
  }, 'plc');

  it('parses owner_id, role and the fault\'s concerns', () => {
    expect(arm.owner_id).toBe('lite6');
    expect(arm.role).toBe('arm');
    expect(owner.fault?.concerns).toEqual(['lite6_robot', 'lite6_robot_controller_io']);
    expect(plc).not.toHaveProperty('owner_id');
    expect(() => parseComponentState({ ...plc, owner_id: 3 }, 'plc')).toThrow();
  });

  it('offers an owner Prepare, Recover and its capabilities, no Enable or Disable', () => {
    const states = [owner, arm, io, plc];
    expect([...ownerIds(states)]).toEqual(['lite6']);
    expect(offeredActions(owner, true)).toEqual(['prepare', 'recover', 'power_off', 'reboot']);
    expect(offeredActions(arm)).toEqual(['prepare', 'enable', 'disable', 'recover']);
  });

  it.each(['prepared', 'not_prepared'])('offers Recover on a %s row with an ended launch', (lifecycle) => {
    const state = parseComponentState({ ...robot, lifecycle, fault: undefined,
      launch_restart_required: true }, 'state');
    expect(state.launch_restart_required).toBe(true);
    expect(offeredActions(state)).toContain('recover');
    expect(offeredActions(state, true)).toContain('recover');
  });

  it('offers no Prepare on an enabled component, which the host refuses (component_enabled)', () => {
    const enabled = parseComponentState({ ...robot, lifecycle: 'enabled', fault: undefined }, 'state');
    expect(offeredActions(enabled)).toEqual(['enable', 'disable', 'recover', 'reset_position']);
    expect(offeredActions({ ...enabled, lifecycle: 'prepared' })[0]).toBe('prepare');
  });

  it('shows a member offline through its owner with the owner\'s own fault', () => {
    expect(reasonText(arm, [owner, arm])).toBe('through lite6: Robot stopped itself');
    expect(componentSummary(arm, [owner, arm])).toBe('Offline · through lite6: Robot stopped itself');
    // Without the owner's state: the catalogue's text of the code.
    expect(reasonText(arm)).toBe(compact('owner_unavailable'));
    expect(reasonText(plc)).toBeNull();
  });

  it('omits the simulator from Prepare and Enable targets while retaining ordinary targets', () => {
    const offlineSimulator = parseComponentState({
      component_id: 'isaac_sim', lifecycle: 'offline', activity: 'idle',
      streams: [], capabilities: ['sim_reset'], observed_at_ns: 10,
    }, 'simulator');
    const pausedSimulator = { ...offlineSimulator, lifecycle: 'prepared' as const };
    const unpreparedSimulator = { ...offlineSimulator, lifecycle: 'not_prepared' as const };
    const offlineRobot = { ...plc, component_id: 'offline_robot', lifecycle: 'offline' as const };
    const preparedRobot = { ...plc, component_id: 'prepared_robot', lifecycle: 'prepared' as const };

    expect(prepareAllTargets([offlineSimulator, unpreparedSimulator, offlineRobot])).toEqual(['offline_robot']);
    expect(enableAllTargets([pausedSimulator, preparedRobot])).toEqual(['prepared_robot']);
  });

  it('lists one tree (members under their robot controller, a mounted tool under its parent) and names the members an owner fault concerns', () => {
    const gripper = { ...plc, component_id: 'lite_gripper' };
    const tree = (states: Parameters<typeof componentStateTree>[0], mounts?: Record<string, string>) => (
      flattenComponentTree(componentStateTree(states, mounts)).map(({ item, depth }) => [item.component_id, depth]));
    expect(tree([gripper, arm, plc, owner, io], { lite_gripper: 'lite6_robot' })).toEqual([
      ['plc', 0], ['lite6', 0], ['lite6_robot', 1], ['lite_gripper', 2], ['lite6_robot_controller_io', 1],
    ]);
    // A member whose owner isn't listed, a tool whose parent isn't: on their own.
    expect(tree([gripper, arm], { lite_gripper: 'other' })).toEqual([['lite_gripper', 0], ['lite6_robot', 0]]);
    expect(componentStateDetail(arm, [owner, arm])).toBe('through lite6: Robot stopped itself');
    expect(componentStateDetail(plc)).toBeNull();
    // Prepare all: not prepared or offline; Enable all: not yet enabled (the
    // backend prepares an unprepared one first), never an owner.
    expect(prepareAllTargets([owner, arm, io, plc])).toEqual(['lite6_robot']);
    expect(enableAllTargets([{ ...owner, lifecycle: 'prepared' }, arm, io, plc]))
      .toEqual(['lite6_robot', 'lite6_robot_controller_io']);
    expect(latchCauseText({ component_id: 'lite6', kind: 'fault', fault: owner.fault }))
      .toBe('lite6: Robot stopped itself (concerns lite6_robot, lite6_robot_controller_io)');
  });
});

describe('stream labels and unavailable states', () => {
  it('labels declared streams, pose streams per object and policy, and passes others through', () => {
    expect(streamLabel('measured_joints')).toBe('Measured joints');
    expect(streamLabel('gripper_feedback')).toBe('Gripper feedback');
    expect(streamLabel('endpoint')).toBe('Model endpoint');
    expect(streamLabel('poses/part')).toBe('Pose part');
    expect(streamLabel('poses/robot/viewer.measured_robot')).toBe('Pose robot / viewer.measured_robot');
    expect(streamLabel('io_states')).toBe('io_states');
  });

  it('says unavailable, not "not in the cell", while the host state cannot be read', () => {
    expect(missingComponentStateText(false)).toBe(COMPONENT_STATES_UNAVAILABLE);
    expect(missingComponentStateText(true)).toBe('Not in the cell: the next Apply brings it up.');
  });
});

describe('ruleHoldMeeting (as the backend rule_hold_meets_program)', () => {
  const hold = (scope: string, component_ids?: string[]) => ({
    code: 'rule_holds', rule_id: 'door', scope,
    ...(component_ids === undefined ? {} : { component_ids }),
  });
  it('meets by scope', () => {
    expect(ruleHoldMeeting([hold('everything')], [])).not.toBeNull();
    expect(ruleHoldMeeting([hold('all_motion')], ['robot'])).not.toBeNull();
    expect(ruleHoldMeeting([hold('all_motion')], [])).toBeNull();
    expect(ruleHoldMeeting([hold('execution_groups', ['other', 'robot'])], ['robot'])).not.toBeNull();
    expect(ruleHoldMeeting([hold('execution_groups', ['other'])], ['robot'])).toBeNull();
    expect(ruleHoldMeeting([{ code: 'cell_latched' }], ['robot'])).toBeNull();
  });
  it('parses the scope fields of a rule_holds reason', () => {
    const parsed = parseRunReadiness({ can_execute: false, can_resume: false, motion_clear: true,
      blocked_reasons: [hold('execution_groups', ['robot'])] });
    expect(parsed.blocked_reasons[0]).toEqual(hold('execution_groups', ['robot']));
  });
});

it('reports only measured penetration of the actual blocking pair', () => {
  const rule = { contact_present: true, contact_body_a: 'part', contact_body_b: 'jaw',
    max_penetration_m: 0.002, penetration_depth_m: 0.000278 };
  const path = (result: Record<string, unknown>) => typedErrorText({ code: 'validation_collision',
    details: { collision_result: result, contact_rule: rule } });
  expect(path({ first_failure_pair: ['jaw', 'part'] })).toBe('jaw touches part · overlap 0.3 mm');
  for (const penetration_depth_m of [0, 0.00009]) {
    expect(path({ first_failure_pair: ['jaw', 'part'], penetration_depth_m }))
      .toBe('jaw touches part · overlap under 0.1 mm');
  }
  expect(path({ first_failure_pair: ['jaw', 'rim'] })).toBe('jaw touches rim');
  expect(path({ first_pair: ['table', 'bin'] })).toBe('part touches jaw · overlap 0.3 mm');
  expect(path({ first_failure_pair: ['jaw', 'part'], signed_clearance_m: 0.001 })).toBe('jaw is too close to part');
  expect(typedErrorText({ code: 'no_feasible_candidate', details: { collision_body_a: 'jaw',
    collision_body_b: 'rim', classification: 'contact', penetration_depth_m: 0.0015 } }))
    .toBe('jaw touches rim · overlap 1.5 mm');
});

it('explains a Program binding outside its physical owner', () => {
  expect(typedErrorText({
    code: 'invariant_violation', reason: 'runtime_program_binding_crosses_physical_owner', details: {},
  })).toBe('Internal consistency error: Program binding exceeds the component binding');
});
