import { describe, expect, it } from 'vitest';

import {
  failureContextText,
  formatStructuredError,
  historianEventText,
  humanizeReasonCode,
  structuredErrorRows,
  structuredErrorText,
} from './structuredError';

describe('structured error display', () => {
  it('labels an owner refusal reference and its origin', () => {
    expect(formatStructuredError({
      code: 'owner_request_failed',
      message: 'frame role tool0 is not available',
      details: {
        reason: 'frame_unresolved',
        reference_type: 'component_frame',
        reference_id: 'tool0',
        component_id: 'arm',
      },
      origin: { kind: 'owner', nodeInstanceId: 'move_to_pick', ownerApi: 'scene.frames' },
    })).toEqual({
      title: 'owner request failed',
      message: 'frame role tool0 is not available',
      rows: [
        { label: 'Reason', value: 'frame_unresolved' },
        { label: 'Reference', value: "component_frame 'tool0' of component 'arm'" },
        { label: 'Origin', value: "scene.frames for node 'move_to_pick'" },
      ],
    });
  });

  it('preserves a qualified reference carried as a structured detail', () => {
    expect(structuredErrorRows({
      details: { reference: { component_id: 'arm', frame_id: 'base' } },
      origin: null,
    })).toEqual([{ label: 'Reference', value: '{"component_id":"arm","frame_id":"base"}' }]);
  });

  it('does not repeat a reason or reference the owner message already names', () => {
    // describe_owner_failure: the Runner message names details.reason and the reference.
    expect(structuredErrorText({
      code: 'request_ledger_full',
      message: "cell-admission request rejected (claim_capacity_exhausted; reference component_frame 'tool0' of component 'arm')",
      details: {
        reason: 'claim_capacity_exhausted',
        reference_type: 'component_frame',
        reference_id: 'tool0',
        component_id: 'arm',
      },
      origin: { kind: 'owner', nodeInstanceId: 'move', ownerApi: 'kernel.cell_admission' },
    })).toBe(
      "cell-admission request rejected (claim_capacity_exhausted; reference component_frame 'tool0' of component 'arm')"
        + " (Origin: kernel.cell_admission for node 'move')",
    );
    // Only a whole-token mention counts as named.
    expect(structuredErrorRows({
      details: { reason: 'capacity' }, origin: null,
    }, 'claim_capacity_exhausted')).toEqual([{ label: 'Reason', value: 'capacity' }]);
  });

  it('labels a node input failure', () => {
    expect(structuredErrorRows({
      details: {
        input_problem: 'missing',
        path: 'duration_s',
        source_kind: 'blackboard_key',
        source_reference: 'delay',
      },
      origin: { kind: 'program_node', nodeInstanceId: 'wait', ownerApi: null },
    })).toEqual([
      { label: 'Input', value: "duration_s from blackboard key 'delay' (missing)" },
      { label: 'Origin', value: "node 'wait'" },
    ]);
    expect(structuredErrorRows({
      details: { input_problem: 'invalid', path: null, source_kind: 'parameter', source_reference: null },
      origin: null,
    })).toEqual([{ label: 'Input', value: 'node inputs from parameter (invalid)' }]);
  });

  it('labels the required ErrorDTO details and any other API detail', () => {
    expect(structuredErrorRows({
      details: {
        component_id: 'arm.left',
        retryable: false,
        required_action: 'reset_cycle',
        maximum_admitted: 4,
        lane: 'ordinary',
      },
      origin: null,
    })).toEqual([
      { label: 'Required action', value: 'reset cycle' },
      { label: 'Component id', value: 'arm.left' },
      { label: 'Lane', value: 'ordinary' },
      { label: 'Maximum admitted', value: '4' },
      { label: 'Retryable', value: 'no' },
    ]);
    // A registered key outside its group is still shown, never dropped.
    expect(structuredErrorRows({
      details: { path: '/projects/cell', reference_id: 'tool0', component_id: null },
      origin: null,
    })).toEqual([
      { label: 'Component id', value: 'none' },
      { label: 'Path', value: '/projects/cell' },
      { label: 'Reference id', value: 'tool0' },
    ]);
  });

  it('shows a stale command\'s age and limit and a stale revision', () => {
    expect(structuredErrorRows({
      details: { elapsed_ns: 2_400_000_000, valid_for_ns: '1000000000', component_id: 'arm' },
      origin: null,
    })).toEqual([
      { label: 'Age', value: '2.4 s, limit 1.0 s' },
      { label: 'Component id', value: 'arm' },
    ]);
    expect(structuredErrorRows({
      details: { expected_execution_control_revision: 3, current_execution_control_revision: '9007199254740993' },
      origin: null,
    })).toEqual([{ label: 'Control revision', value: 'expected 3, current 9007199254740993' }]);
    // Only one of a pair: shown under its own key.
    expect(structuredErrorRows({ details: { elapsed_ns: 5 }, origin: null }))
      .toEqual([{ label: 'Elapsed ns', value: '5' }]);
  });

  it('names a runner origin with or without one exact node', () => {
    expect(failureContextText({
      details: null,
      origin: { kind: 'program_runner', nodeInstanceId: null, ownerApi: null },
    })).toBe('Origin: Program runner');
    expect(failureContextText({
      details: null,
      origin: { kind: 'program_runner', nodeInstanceId: 'seq', ownerApi: null },
    })).toBe("Origin: Program runner at node 'seq'");
    expect(failureContextText({
      details: null,
      origin: { kind: 'owner', nodeInstanceId: 'grip', ownerApi: null },
    })).toBe("Origin: owner for node 'grip'");
    expect(failureContextText({ details: null, origin: null })).toBeNull();
  });

  it('keeps the message as produced and falls back to the code', () => {
    expect(structuredErrorText({
      code: 'operator_stop', message: 'Stopped by the operator.', details: null, origin: null,
    })).toBe('Stopped by the operator.');
    expect(structuredErrorText({
      code: 'node_input_unavailable',
      message: '',
      details: null,
      origin: { kind: 'program_node', nodeInstanceId: 'wait', ownerApi: null },
    })).toBe("node input unavailable (Origin: node 'wait')");
    expect(humanizeReasonCode(' stop_fault ')).toBe('stop fault');
  });
});

describe('History row text', () => {
  const row = { eventType: 'clock_anchor' } as const;

  it('renders an event token from the catalogue, without a reason', () => {
    expect(historianEventText({ ...row, code: 'history_clock_anchor' })).toBe('Clock anchor');
  });

  it('renders an error code with its reason', () => {
    expect(historianEventText({ ...row, code: 'historian_queue_overflow', reason: 'member_over_capacity' }))
      .toBe('History fell behind: Member too large');
  });

  it('names a completed Stop\'s stage that was not carried out', () => {
    expect(historianEventText({
      eventType: 'stop_event_completed', code: 'motion_interrupt_backend_stop_failed', reason: 'member_over_capacity',
    })).toMatch(/^stop event completed · stage not carried out: .+: Member too large$/);
  });

  it('falls back to the humanized event type without a code', () => {
    expect(historianEventText(row)).toBe('clock anchor');
  });
});
