/// <reference types="node" />

import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it } from 'vitest';
import { ERROR_CATALOG } from '../api/errorCatalog.generated';
import { OperatorAlarmPanel, operatorAlarmCause, operatorAlarmStatus } from './OperatorAlarmPanel';
import { typedErrorText } from '../state/componentPresentation';

describe('operator alarm presentation', () => {
  it('shows the reported joint position and limits on a finger loss', () => {
    const error = {
      'code': 'carried_object_lost',
      'details': {
        'actual_position': 0.18,
        'carried_object_attachment_id': 'attachment.1',
        'command_target_id': 'arm',
        'controllable_component_id': 'robot',
        'detach': false,
        'max_position': 0.17,
        'min_position': 0.11,
        'scene_resource_id': 'box',
        'stop_motion': true
      },
      'producer': 'component_manager',
      'reason': 'gripper_left_held_range'
    };
    const text = operatorAlarmCause({
      definitionId: 'scene.carried_object_lost', message: 'Lost', details: { error },
    });
    expect(text).toContain('0.18, expected 0.11 to 0.17');
    expect(typedErrorText({ ...error, reason: 'gripper_overclosed_detached_estimate' })).toContain('estimated');
  });

  it('renders adapter-supplied lifecycle copy and exact-record action context', () => {
    const html = renderToStaticMarkup(createElement(OperatorAlarmPanel, {
      alarm: {
        conditionId: 'condition-1',
        activationId: 'activation-2',
        recordRevision: 3,
        definitionId: 'manyforge.test.alarm',
        lifecycleLabel: 'Active · Acknowledgement required',
        priorityLabel: 'High priority',
        severity: 'warning',
        title: 'Test alarm',
        message: 'A condition requires attention.',
        operatorResponse: 'Inspect the observed condition.',
        details: {
          activation_id: 'forged-activation',
          record_revision: 999,
        },
      },
      onAcknowledge: () => undefined,
      onMinimize: () => undefined,
    }));
    expect(html).toContain('Active · Acknowledgement required');
    expect(html).toContain('activation-2');
    expect(html).not.toContain('forged-activation');
    expect(html).not.toContain('999');
    expect(html).toContain('severity-warning');
    expect(html).toContain(
      'data-presentation-key="condition-1:activation-2"',
    );
    expect(html).toContain('record revision');
    expect(html).toContain('does not clear the condition or resume motion');
    expect(html).toContain('<details>');
    expect(html).not.toContain('<details open="">');
  });

  it('heads with the cause, then the category, node and lifecycle in one status line', () => {
    const alarm = {
      conditionId: 'condition-1',
      activationId: 'activation-2',
      recordRevision: 3,
      definitionId: 'manyforge.program.operation_failure',
      lifecycleLabel: 'Active · Acknowledgement required',
      priorityLabel: 'High priority',
      severity: 'error' as const,
      title: 'Program operation failed',
      message: 'Program operation failed',
      operatorResponse: 'Review the original operation failure.',
      details: {
        // The run owner's typed error whole (C19; live regression).
        failure: {
          code: 'ik_failed', details: {}, producer: 'candidate_worker', reason: 'native_ik_no_solution',
        },
        node_instance_id: 'unreachable_hold',
        occurrence_count: 1,
      },
    };
    const cause = typedErrorText({ code: 'ik_failed', reason: 'native_ik_no_solution' });
    expect(cause).not.toBe('Program operation failed');
    const status = 'Program operation failed · node unreachable_hold · Active · '
      + 'Acknowledgement required · High priority · 1 occurrence';
    expect(operatorAlarmCause(alarm)).toBe(cause);
    expect(operatorAlarmStatus(alarm)).toBe(status);
    const html = renderToStaticMarkup(createElement(OperatorAlarmPanel, { alarm }));
    expect(html).toContain(`<summary>${cause} · ${status}</summary>`);
    expect(html).toContain(`<h2>${cause}</h2><p class="kernel-error-status">${status}</p>`);
    expect(html).toContain('<p>Review the original operation failure.</p>');
    // The full details table stays, collapsed under Technical details.
    expect(html).toMatch(/<details class="kernel-error-technical"><summary>Technical details<\/summary>.*node instance id/);
    // A composed failure message (session, disk) is the cause as written.
    expect(operatorAlarmCause({ ...alarm, details: { failure: { message: 'Disk is full' } } }))
      .toBe('Disk is full');
    // Without a failure message the alarm message is the cause.
    expect(operatorAlarmCause({ ...alarm, details: { failure: { message: '' } } }))
      .toBe('Program operation failed');
  });

  it('heads a Program Runner loss with its typed code\'s catalog text', () => {
    const alarm = {
      definitionId: 'manyforge.runtime.program_runner_loss',
      message: 'The Program Runner stopped answering or failed during a run, and the run was halted.',
      details: {
        failure_predicate: 'program_runner_fault',
        fault_code: 'program_tick_worker_failed',
        message: 'RuntimeError: tick failed',
      },
    };
    expect(operatorAlarmCause(alarm)).toBe(ERROR_CATALOG.program_tick_worker_failed[1]);
    // A lost contact carries program_runner_contact_lost (OD-296 (a)).
    expect(operatorAlarmCause({
      ...alarm,
      details: {
        failure_predicate: 'program_runner_liveness_probe',
        fault_code: 'program_runner_contact_lost',
        message: 'connection refused',
      },
    })).toBe(ERROR_CATALOG.program_runner_contact_lost[1]);
    // A fault message without a known code: the alarm message.
    expect(operatorAlarmCause({
      ...alarm,
      details: { failure_predicate: 'program_runner_fault', fault_code: 'unexpected', message: 'unexpected' },
    })).toBe(alarm.message);
  });
});
