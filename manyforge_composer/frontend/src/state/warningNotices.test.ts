import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';

import { NoticeRow } from '../components/WorkbenchNotifications';
import { resetApplyNotice } from '../hooks/useResetApply';
import type { OperatorAlarmRecord } from '../types/headless';
import { activationFailureNotice } from './activationNotices';
import type { ResetApplyPlan, ResetApplySequence } from './resetApply';
import {
  acknowledgeActions,
  alarmWarningNotices,
  composerWarningNotices,
  estopWarningNotices,
  locallyAcknowledgedWarnings,
  resetReachedIdle,
  viewerConditionWarning,
} from './warningNotices';
import type { WorkbenchNotice } from './workbenchNotices';

const labels = (notice: WorkbenchNotice | undefined) => notice?.actions?.map((action) => action.label);

describe('warnings: what blocks nothing stays until acknowledged', () => {
  it('shows a Composer request failure as a warning acknowledged in the registry', () => {
    const dismiss = vi.fn();
    const [notice] = composerWarningNotices([{
      id: 'composer.program_runtime:3', title: 'Program Run, Stop, or Reset failed',
      message: 'Program execution failed.', active: false, acknowledgementRequired: true,
      severity: 'warning',
    }], dismiss);
    expect(notice).toMatchObject({ severity: 'warning', title: 'Program Run, Stop, or Reset failed' });
    expect(labels(notice)).toEqual(['Acknowledge']);
    expect(notice?.details).toBeUndefined();
    notice?.actions?.[0]?.run();
    expect(dismiss).toHaveBeenCalledWith('composer.program_runtime:3');
  });

  it('shows the typed code of a Composer request failure in the notice detail', () => {
    const [notice] = composerWarningNotices([{
      id: 'composer.program_runtime:4', title: 'Program Run, Stop, or Reset failed',
      message: 'Run failed. The Program run started and then failed.', code: 'program_run_started_then_failed',
      active: true, acknowledgementRequired: true, severity: 'warning',
    }], vi.fn());
    expect(notice?.message).toBe('Run failed. The Program run started and then failed.');
    expect(notice?.details).toBe('Code: program_run_started_then_failed');
  });

  it('keeps a stopped Apply until acknowledged, then stops following it', () => {
    const dismiss = vi.fn();
    const acknowledge = vi.fn();
    const stopped = resetApplyNotice({
      plan: { correlationId: 'corr-1', document: 'program' } as unknown as ResetApplyPlan,
      phase: { kind: 'failed', stage: 'apply', message: 'refused', unknown: false, apply: null },
    } as ResetApplySequence, dismiss);
    const [shown] = locallyAcknowledgedWarnings([stopped], new Set(), acknowledge);
    expect(shown?.severity).toBe('warning');
    expect(labels(shown)).toEqual(['Acknowledge']);
    shown?.actions?.[0]?.run();
    expect(acknowledge).toHaveBeenCalledWith('reset-apply.corr-1');
    expect(dismiss).toHaveBeenCalledOnce();
    expect(locallyAcknowledgedWarnings([stopped], new Set([stopped.id]), acknowledge)).toEqual([]);
  });

  it('keeps a refused Activation that changed nothing red, with one Acknowledge (item 21)', () => {
    const run = vi.fn();
    const dismiss = vi.fn();
    const notice = activationFailureNotice('activation.b:1', '3f9a/apply2', {
      state: 'failed',
      failureAcknowledgement: 'unavailable',
      failure: {
        code: 'manager_apply_preflight_refused', message: 'Candidate preflight was refused.',
        phase: 'accepted', effectDisposition: 'known',
        causeCode: 'typed_cause_code', causeDetails: {}, producer: 'component_manager',
        effectBoundary: 'before_effect',
      },
    }, true, { busy: false, error: null, outcomeUnknown: false, run, dismiss });
    expect(notice).not.toBeNull();
    // A failed Apply is an error: never a warning, never locally acknowledgeable as one.
    const [shown] = locallyAcknowledgedWarnings([notice!], new Set(), vi.fn());
    expect(shown?.severity).toBe('error');
    expect(shown?.acknowledgeable).toBeUndefined();
    expect(labels(shown)).toEqual(['Acknowledge']);
    // Refused before the fence: nothing is held, so Acknowledge hides it here.
    shown?.actions?.[0]?.run();
    expect(dismiss).toHaveBeenCalledOnce();
    expect(run).not.toHaveBeenCalled();
  });

  it('shows a viewer condition as a warning that keeps its Reload action', () => {
    const reload = vi.fn();
    const viewer = viewerConditionWarning({
      id: 'viewer.asset', severity: 'error', domain: 'viewer', title: 'Robot geometry unavailable',
      message: 'mesh failed', incidentKind: 'viewer_geometry_unavailable',
      actions: [{ id: 'reload-active-model', label: 'Reload active model', run: reload }],
    });
    const [shown] = locallyAcknowledgedWarnings([viewer], new Set(), vi.fn());
    expect(shown?.severity).toBe('warning');
    expect(labels(shown)).toEqual(['Reload active model', 'Acknowledge']);
  });

  it('shows a non-gating alarm as a warning with the exact server acknowledgement', () => {
    const alarm = {
      conditionId: 'carried', activationId: 'carried.1', recordRevision: 2,
      title: 'Carried object lost', message: 'The gripper lost the object.',
      consequence: '', operatorResponse: 'Inspect the cell.',
    } as unknown as OperatorAlarmRecord;
    const acknowledge = vi.fn();
    const [notice] = alarmWarningNotices([alarm], null, acknowledge);
    expect(notice).toMatchObject({
      id: 'alarm.carried.1', severity: 'warning', title: 'Carried object lost',
      details: 'Inspect the cell.',
    });
    notice?.actions?.[0]?.run();
    expect(acknowledge).toHaveBeenCalledWith(alarm);
    expect(alarmWarningNotices([alarm], 'carried.1', acknowledge)[0]?.actions?.[0]?.disabled)
      .toBe(true);
  });

  it('acknowledges every warning at once without confirmation', () => {
    const first = vi.fn();
    const second = vi.fn();
    const notices = [
      ...composerWarningNotices([
        { id: 'a', title: 'A', message: 'a', active: true, acknowledgementRequired: true, severity: 'warning' },
        { id: 'b', title: 'B', message: 'b', active: true, acknowledgementRequired: true, severity: 'warning' },
      ], (id) => (id === 'a' ? first() : second())),
      // A source action other than Acknowledge is never run in bulk.
      { id: 'other.warning', severity: 'warning' as const, domain: 'runtime' as const,
        title: 'Other', message: 'other',
        actions: [{ id: 'dismiss', label: 'Dismiss', run: vi.fn() }] },
    ];
    const all = acknowledgeActions(notices);
    expect(all).toHaveLength(2);
    all.forEach((action) => action.run());
    expect(first).toHaveBeenCalledOnce();
    expect(second).toHaveBeenCalledOnce();
    const row = renderToStaticMarkup(createElement(NoticeRow, { severity: 'warning', notices }));
    expect(row).toContain('>Acknowledge all</button>');
    expect(row).not.toContain('Confirm');
  });

  it('clears warnings when a Reset reaches Idle, not on page load or while Idle', () => {
    expect(resetReachedIdle('resetting', 'idle_after_reset')).toBe(true);
    expect(resetReachedIdle('terminal_awaiting_reset', 'idle_after_reset')).toBe(true);
    expect(resetReachedIdle(undefined, 'idle_after_reset')).toBe(false);
    expect(resetReachedIdle('idle_after_reset', 'idle_after_reset')).toBe(false);
    expect(resetReachedIdle('idle_after_reset', 'running')).toBe(false);
  });
});

describe('e-stop: an amber notice while the cell latch reports it', () => {
  const stopCause = {
    component_id: 'lite6', kind: 'stop' as const,
    stop: { code: 'estop' as const, message: 'Emergency stop reported by the robot controller', vendor_code: 'C2', since_ns: 1 },
  };

  it('shows each e-stopped robot controller with Open Components and no Acknowledge', () => {
    const open = vi.fn();
    const notices = estopWarningNotices({
      latched: true,
      causes: [stopCause, { component_id: 'gripper', kind: 'offline' }],
    }, open);
    expect(notices).toHaveLength(1);
    expect(notices[0]).toMatchObject({
      id: 'estop.lite6', severity: 'warning', domain: 'recovery', title: 'E-stop: lite6',
      message: 'Emergency stop reported by the robot controller (C2)',
    });
    expect(labels(notices[0])).toEqual(['Open Components']);
    expect(acknowledgeActions(notices)).toEqual([]);
    notices[0]?.actions?.[0]?.run();
    expect(open).toHaveBeenCalledOnce();
  });

  it('is gone when the latch no longer reports the e-stop', () => {
    expect(estopWarningNotices({ latched: false, causes: [] }, vi.fn())).toEqual([]);
    expect(estopWarningNotices(null, vi.fn())).toEqual([]);
  });
});
