import { readFileSync } from 'node:fs';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';

import { ExecuteBlockedRow, NoticeItem, NoticeRow, WorkbenchNotificationStack } from '../components/WorkbenchNotifications';
import { parseRunReadiness } from '../api/parsers/components';
import { blockedReasonText, executeBlockedReasons } from './componentPresentation';
import {
  activeViewerIncidentKinds,
  classifyWorkbenchNotices,
  noticeRowSummary,
  noticeSignature,
  noticesOfSeverity,
  type WorkbenchNotice,
} from './workbenchNotices';

function notice(overrides: Partial<WorkbenchNotice> & Pick<WorkbenchNotice, 'id' | 'severity'>): WorkbenchNotice {
  return {
    domain: 'viewer',
    title: overrides.id,
    message: `${overrides.id} detail`,
    ...overrides,
  };
}

describe('workbench notification model', () => {
  it('republishes a notice when only its pinned lines, details or alarms change', () => {
    const waiting = notice({ id: 'program.waiting', severity: 'info', message: '', pinnedLines: ['input a = true — n1'] });
    const signature = noticeSignature([waiting]);
    expect(noticeSignature([{ ...waiting, pinnedLines: ['key cycle_on == true — n2'] }])).not.toBe(signature);
    expect(noticeSignature([{ ...waiting, details: 'more' }])).not.toBe(signature);
    expect(noticeSignature([{ ...waiting, alarmDefinitionIds: ['a'] }])).not.toBe(signature);
    expect(noticeSignature([{ ...waiting, alarmSubjects: [{ definitionId: 'a', subjectId: 'b' }] }])).not.toBe(signature);
    expect(noticeSignature([{ ...waiting }])).toBe(signature);
  });

  it('orders errors, warnings, then information while keeping producer order', () => {
    const ordered = classifyWorkbenchNotices([
      notice({ id: 'info.a', severity: 'info' }),
      notice({ id: 'warning.a', severity: 'warning' }),
      notice({ id: 'error.a', severity: 'error' }),
      notice({ id: 'info.b', severity: 'info' }),
      notice({ id: 'error.b', severity: 'error' }),
    ], null);
    expect(ordered.map((row) => row.id)).toEqual([
      'error.a', 'error.b', 'warning.a', 'info.a', 'info.b',
    ]);
    expect(noticesOfSeverity(ordered, 'warning').map((row) => row.id)).toEqual(['warning.a']);
  });

  it('presents only the expected related gap of a controlled transition as information', () => {
    const expected = notice({
      id: 'viewer.scene', severity: 'error', expectedDuringTransition: true,
      incidentKind: 'viewer_scene_unverified',
    });
    const failure = notice({
      id: 'viewer.model', severity: 'error', incidentKind: 'viewer_model_unavailable',
    });
    const outside = classifyWorkbenchNotices([expected, failure], null);
    expect(outside.map((row) => row.severity)).toEqual(['error', 'error']);
    expect(activeViewerIncidentKinds(outside)).toEqual([
      'viewer_scene_unverified', 'viewer_model_unavailable',
    ]);
    const during = classifyWorkbenchNotices([expected, failure], { key: 'apply.1:1', preexisting: new Set() });
    // The initialization/unrelated failure stays red and is still reported.
    expect(during.find((row) => row.id === 'viewer.model')?.severity).toBe('error');
    expect(during.find((row) => row.id === 'viewer.scene')?.severity).toBe('info');
    expect(activeViewerIncidentKinds(during)).toEqual(['viewer_model_unavailable']);
  });

  it('never downgrades a condition that was already present when the transition began', () => {
    const scene = notice({
      id: 'viewer.scene', severity: 'error', expectedDuringTransition: true,
      incidentKind: 'viewer_scene_unverified',
    });
    const during = classifyWorkbenchNotices([scene], {
      key: 'apply.1:1', preexisting: new Set(['viewer.scene']),
    });
    expect(during[0].severity).toBe('error');
    expect(activeViewerIncidentKinds(during)).toEqual(['viewer_scene_unverified']);
  });

  it('scopes a transition only while its key is present and captures earlier conditions', () => {
    const source = readFileSync(new URL('../App.tsx', import.meta.url), 'utf8');
    // Only a read pending owner status is evidence; no advertised, submitted
    // or unobservable operation scopes a transition.
    expect(source).toContain("&& activationStatus?.state === 'pending'");
    expect(source).toContain('&& !activationUnobservable');
    expect(source).not.toContain('maintenance !== null\n    || activationPending');
    expect(source).not.toContain('deploymentController.applying;\n');
    expect(source).toContain('useTransitionScope(transitionKey, workbenchNotices)');
  });

  it('reports each viewer incident kind once regardless of repeated notices', () => {
    expect(activeViewerIncidentKinds([
      notice({ id: 'a', severity: 'error', incidentKind: 'viewer_geometry_unavailable' }),
      notice({ id: 'b', severity: 'error', incidentKind: 'viewer_geometry_unavailable' }),
      notice({ id: 'c', severity: 'warning', incidentKind: 'viewer_model_unavailable' }),
    ])).toEqual(['viewer_geometry_unavailable']);
  });

  it('summarizes a row in one line', () => {
    expect(noticeRowSummary([], { one: 'warning', many: 'warnings' })).toBe('');
    expect(noticeRowSummary([notice({ id: 'one', severity: 'warning' })], {
      one: 'warning', many: 'warnings',
    })).toBe('one · one detail');
    expect(noticeRowSummary([
      notice({ id: 'first', severity: 'info' }),
      notice({ id: 'second', severity: 'info' }),
    ], { one: 'activity', many: 'activities' })).toBe('2 activities · none in progress · first');
    expect(noticeRowSummary([
      notice({ id: 'done', severity: 'info' }),
      notice({ id: 'running', severity: 'info', busy: true }),
    ], { one: 'activity', many: 'activities' })).toBe('2 activities · 1 in progress · running');
  });

  it('renders warning and activity rows without acknowledgement but with source actions', () => {
    const retry = vi.fn();
    const warning = renderToStaticMarkup(<NoticeRow severity="warning" notices={[
      notice({
        id: 'viewer.point-cloud', severity: 'warning', title: 'Point-cloud layer unavailable',
        message: 'Frame source offline.',
        actions: [{ id: 'retry', label: 'Retry layer', run: retry }],
      }),
    ]} />);
    expect(warning).toContain('Warnings');
    expect(warning).toContain('Point-cloud layer unavailable · Frame source offline.');
    expect(warning).toContain('>Retry layer</button>');
    expect(warning).not.toMatch(/Acknowledge|Dismiss/);
    const activity = renderToStaticMarkup(<NoticeRow severity="info" notices={[
      notice({ id: 'activation', severity: 'info', title: 'Activation in progress', busy: true }),
    ]} />);
    expect(activity).toContain('Activity');
    expect(activity).toContain('notification-busy');
    expect(renderToStaticMarkup(<NoticeRow severity="info" notices={[]} />)).toBe('');
  });

  it('shows every row with content and nothing when all are empty', () => {
    expect(renderToStaticMarkup(
      <WorkbenchNotificationStack errorRow={null} warnings={[]} activity={[]} />,
    )).toBe('');
    const markup = renderToStaticMarkup(<WorkbenchNotificationStack
      errorRow={<section className="error-row-marker" />}
      executeBlocked={['arm: Component not enabled']}
      warnings={[notice({ id: 'w', severity: 'warning' })]}
      activity={[notice({ id: 'i', severity: 'info' })]}
    />);
    const order = ['error-row-marker', 'aria-label="Execute blocked"', 'aria-label="Warnings"', 'aria-label="Activity"']
      .map((token) => markup.indexOf(token));
    expect(order.every((index) => index >= 0)).toBe(true);
    expect([...order].sort((left, right) => left - right)).toEqual(order);
  });
});


describe('Execute blocked row (OD-588)', () => {
  // The live readiness payload of a real Lite 6 at C2: the cause carries no `details`.
  const live = parseRunReadiness({
    can_execute: false, can_resume: false, motion_clear: true,
    blocked_reasons: [
      { code: 'component_unhealthy', component_id: 'lite6', message: 'x',
        cause: { code: 'stopped_by_estop', producer: 'component_manager',
          external_text: { text: 'Emergency IO of Control Box is triggered', cut: false } } },
      { code: 'component_not_enabled', component_id: 'lite6_robot' },
      { code: 'component_not_enabled', component_id: 'lite6_robot_controller_io' },
      { code: 'run_in_progress' },
    ],
  });

  it('lists every reason Execute is blocked by, in order, without a run in progress', () => {
    const lines = executeBlockedReasons(live).map(blockedReasonText);
    expect(lines).toHaveLength(3);
    expect(lines[0]).toMatch(/^lite6: .* — cause: Stopped by e-stop/);
    expect(lines[1]).toMatch(/^lite6_robot: /);
    expect(lines[2]).toMatch(/^lite6_robot_controller_io: /);
    expect(executeBlockedReasons({ ...live, can_execute: true })).toEqual([]);
    expect(executeBlockedReasons(null)).toEqual([]);
  });

  it('lists nothing while only the Kernel admission of the new cell state is pending', () => {
    expect(executeBlockedReasons({ ...live, blocked_reasons: [
      { code: 'cell_admission_pending' },
      { code: 'rule_holds', rule_id: 'door' },
    ] })).toEqual([]);
  });

  it('shows the count and the leading reason collapsed, in the warning style', () => {
    const lines = executeBlockedReasons(live).map(blockedReasonText);
    const markup = renderToStaticMarkup(<ExecuteBlockedRow reasons={lines} />);
    expect(markup).toContain('workbench-notice-row severity-warning collapsed');
    expect(markup).toContain('>Blocked<');
    expect(markup).toContain(`3 reasons block Execute · ${lines[0]!.replaceAll('"', '&quot;')}`);
    expect(markup).not.toContain('Reasons blocking Execute');
    expect(renderToStaticMarkup(<ExecuteBlockedRow reasons={['arm: Component not enabled']} />))
      .toContain('>arm: Component not enabled<');
    expect(renderToStaticMarkup(<ExecuteBlockedRow reasons={[]} />)).toBe('');
  });
});

describe('notice details', () => {
  it('keeps technical details collapsed without hiding the plain message', () => {
    const markup = renderToStaticMarkup(<NoticeItem notice={{
      id: 'details.a', severity: 'warning', domain: 'recovery',
      title: 'Plain title',
      message: 'The plain message stays visible.',
      details: 'Technical detail: code_a; family_b.',
    }} />);
    expect(markup).toContain('The plain message stays visible.');
    expect(markup).toContain('<details><summary>Details</summary>');
    expect(markup).not.toContain('<details open');
    expect(markup).toContain('code_a');
  });
});
