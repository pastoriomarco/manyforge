import { act, useEffect } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import { BRIEF_NOTICE_MS, type WorkbenchNotice } from '../state/workbenchNotices';
import type {
  MotionFailedAuditEvent,
  RuntimeControlAuditEvent,
  TakeoverFallbackAuditEvent,
} from '../types/api';
import type { HistorianDetail, HistorianPage } from '../types/headless';
import type { HistoryMark } from './ExecutionHistoryPanel';
import {
  blendMissNotice,
  type BlendMissHistoryReader,
  useBriefMotionFailures,
  useBriefBlendMiss,
  useBriefIoSourceUnavailable,
  useBriefTakeoverFallback,
} from './ProgramRuntimePanel';

afterEach(() => {
  vi.useRealTimers();
  vi.unstubAllGlobals();
});

// Minimal React DOM host (see state/workbenchNotices.brief.test.tsx).
function stubDom() {
  const node = (tag: string): Record<string, unknown> => ({
    nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
    namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document, style: {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
    setAttribute: () => undefined, removeAttribute: () => undefined,
  });
  const document: Record<string, unknown> = {
    nodeType: 9, activeElement: null, defaultView: {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
  };
  document.createElement = node;
  document.documentElement = node('html');
  const window = {
    document, HTMLIFrameElement: class {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    setTimeout: globalThis.setTimeout, clearTimeout: globalThis.clearTimeout,
  };
  document.defaultView = window;
  vi.stubGlobal('window', window);
  vi.stubGlobal('document', document);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  return node('div');
}

function motionFailed(eventRevision: number, retry = false): MotionFailedAuditEvent {
  return {
    eventRevision,
    kind: 'program_motion_failed',
    facts: {
      nodeInstanceId: 'pick_part.plan', nodeAttemptId: 100 + eventRevision,
      sceneResourceId: retry ? 'bin_perception.part.1.8' : null,
      error: { code: 'test_failure', producer: 'planner', reason: 'test_reason', details: {} },
      retryNumber: retry ? 1 : null, retryLimit: retry ? 3 : null,
    },
  };
}

async function motionProbe() {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const host = stubDom();
  let current: ReturnType<typeof useBriefMotionFailures>;
  type Snapshot = Parameters<typeof useBriefMotionFailures>;
  function Probe({ snapshot }: { snapshot: Snapshot }) {
    const failures = useBriefMotionFailures(...snapshot);
    useEffect(() => { current = failures; });
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  return {
    render: (...snapshot: Snapshot) => act(() => root.render(<Probe snapshot={snapshot} />)),
    shown: () => current.notices,
    rejected: () => current.rejected,
    hide: () => act(() => current.hideRejectedPose?.()),
    unmount: () => act(() => root.unmount()),
  };
}

function withPose(revision: number) {
  const event = motionFailed(revision);
  event.facts.rejectedPose = { componentId: 'robot', joints: { jointNames: ['j1'], positionsRad: [revision] } };
  return event;
}

it('shows only the latest rejected pose, yields to a manual preview and expires with its message', async () => {
  const { render, shown, rejected, unmount } = await motionProbe();
  const first = withPose(1);
  const second = withPose(2);
  await render(1, [], null, null);
  await render(1, [first], null, null);
  expect(rejected()).toBe(first);
  await act(() => { vi.advanceTimersByTime(1000); });
  await render(1, [first, second], null, null);
  expect(rejected()).toBe(second);
  await render(1, [first, second], null, null, true);
  expect(rejected()).toBeNull();
  expect(shown()).toHaveLength(2);
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS - 1); });
  await render(1, [first, second], null, null);
  expect(rejected()).toBe(second);
  expect(shown()).toHaveLength(1);
  await act(() => { vi.advanceTimersByTime(1); });
  expect(rejected()).toBeNull();
  expect(shown()).toEqual([]);
  await unmount();
});

it('clears the old ghost immediately on a failure without a pose', async () => {
  const { render, shown, rejected, unmount } = await motionProbe();
  await render(1, [], null, null);
  await render(1, [withPose(1)], null, null);
  expect(rejected()).not.toBeNull();
  await render(1, [withPose(1), motionFailed(2)], null, null);
  expect(shown()).toHaveLength(2);
  expect(rejected()).toBeNull();
  await unmount();
});

it('retains the focused paused pose until hidden, released or reset without replaying it', async () => {
  const { render, shown, rejected, hide, unmount } = await motionProbe();
  const first = withPose(1);
  const second = withPose(2);
  await render(1, [first], first.facts, null);
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS * 2); });
  expect(shown()).toEqual([]);
  expect(rejected()).toBe(first);
  await hide();
  await render(1, [withPose(1)], first.facts, null);
  expect(rejected()).toBeNull();
  await render(1, [first, second], second.facts, null);
  expect(rejected()).toBe(second);
  await render(1, [first, second], null, null);
  expect(rejected()).toBeNull();
  await render(1, [first, second, withPose(3)], withPose(3).facts, null);
  expect(rejected()).not.toBeNull();
  await render(null, [], null, null);
  expect(rejected()).toBeNull();
  await unmount();
});

it('times out a terminal pose even when the end message replaces its brief warning', async () => {
  const { render, shown, rejected, unmount } = await motionProbe();
  const failure = withPose(1);
  await render(1, [], null, null);
  await render(1, [failure], null, { end_reason: 'failed',
    details: { node_instance_id: failure.facts.nodeInstanceId, error: failure.facts.error } });
  expect(shown()).toEqual([]);
  expect(rejected()).toBe(failure);
  expect(vi.getTimerCount()).toBe(1);
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(rejected()).toBeNull();
  await unmount();
});

it('announces every new motion failure in a burst, once, with independent expiry', async () => {
  const { render, shown, unmount } = await motionProbe();
  const history = [motionFailed(1)];
  await render(1, null, null, null);
  await render(1, history, null, null);
  expect(shown()).toEqual([]);
  const burst = [...history, motionFailed(2, true), { eventRevision: 3, kind: 'other', facts: {} }, motionFailed(4)];
  await render(1, burst, null, null);
  expect(shown()).toMatchObject([
    { id: 'program.motion-failed.1.2', severity: 'warning', domain: 'runtime',
      title: 'pick_part.plan · part 1.8 · retry 1 of 3', message: 'test_failure: test_reason',
      history: { programRunId: 1 } },
    { id: 'program.motion-failed.1.4', title: 'pick_part.plan', message: 'test_failure: test_reason' },
  ]);
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS - 1); });
  await render(1, [motionFailed(4), motionFailed(5)], null, null);
  expect(shown()).toHaveLength(3);
  await act(() => { vi.advanceTimersByTime(1); });
  expect(shown().map((notice) => notice.id)).toEqual(['program.motion-failed.1.5']);
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  await render(1, [motionFailed(5)], null, null);
  expect(shown()).toEqual([]);
  await render(2, [motionFailed(1)], null, null);
  expect(shown().map((notice) => notice.id)).toEqual(['program.motion-failed.2.1']);
  await unmount();
});

it('shows even a first-snapshot failure when the panel observed idle', async () => {
  const { render, shown, unmount } = await motionProbe();
  await render(null, [], null, null);
  await render(1, [motionFailed(1)], null, null);
  expect(shown().map((notice) => notice.id)).toEqual(['program.motion-failed.1.1']);
  await unmount();
});

it('suppresses only the paused attempt and never replays it on release', async () => {
  const { render, shown, unmount } = await motionProbe();
  await render(1, [], null, null);
  const audit = [motionFailed(1), motionFailed(2, true), motionFailed(3)];
  audit[1].facts.nodeAttemptId = audit[2].facts.nodeAttemptId;
  await render(1, audit, audit[2].facts, null);
  expect(shown().map((notice) => notice.id)).toEqual(['program.motion-failed.1.1', 'program.motion-failed.1.2']);
  await render(1, audit, null, null);
  expect(shown()).toHaveLength(2);
  await render(1, audit, audit[0].facts, null);
  expect(shown().map((notice) => notice.id)).toEqual(['program.motion-failed.1.2']);
  await unmount();
});

it('only suppresses a failed end matching the latest non-retry node and typed error', async () => {
  const { render, shown, unmount } = await motionProbe();
  await render(1, [], null, null);
  const audit = [motionFailed(1), motionFailed(2), motionFailed(3, true)];
  const { nodeInstanceId, error } = audit[1].facts;
  await render(1, audit, null, { end_reason: 'failed',
    details: { node_instance_id: 'another_node', error } });
  expect(shown()).toHaveLength(3);
  await render(1, audit, null, { end_reason: 'failed',
    details: { node_instance_id: nodeInstanceId, error: { ...error, reason: 'other' } } });
  expect(shown()).toHaveLength(3);
  await render(1, audit, null, { end_reason: 'failed',
    details: { node_instance_id: nodeInstanceId, error: { ...error } } });
  expect(shown().map((notice) => notice.id)).toEqual(['program.motion-failed.1.1', 'program.motion-failed.1.3']);
  await unmount();
});

it('shows a brief warning when an io wait source becomes unavailable, not when it recovers', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const host = stubDom();
  let shown = null as WorkbenchNotice | null;
  function Probe({ audit }: { audit: RuntimeControlAuditEvent[] | null }) {
    const notice = useBriefIoSourceUnavailable(1, audit);
    useEffect(() => { shown = notice; });
    return null;
  }
  const io = (eventRevision: number, available: boolean): RuntimeControlAuditEvent => ({
    eventRevision,
    kind: available ? 'program_node_io_source_available' : 'program_node_io_source_unavailable',
    facts: { node_instance_id: 'wait_part', node_attempt_id: 'a1', quality: available ? 'fresh' : 'stale' },
  });
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const render = (audit: RuntimeControlAuditEvent[] | null) => act(() => {
    root.render(<Probe audit={audit} />);
  });
  await render([io(2, false)]);
  expect(shown).toBeNull();
  await render([io(2, false), io(3, true)]);
  expect(shown).toBeNull();
  await render([io(2, false), io(3, true), io(4, false)]);
  expect(shown).toMatchObject({
    severity: 'warning',
    domain: 'runtime',
    title: 'Input source unavailable on wait_part · still waiting',
  });
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(shown).toBeNull();
  await act(() => root.unmount());
});

it('shows a brief warning for a new takeover fallback on either path', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const host = stubDom();
  let shown = null as WorkbenchNotice | null;
  function Probe({ audit }: { audit: RuntimeControlAuditEvent[] | null }) {
    const notice = useBriefTakeoverFallback(1, audit);
    useEffect(() => { shown = notice; });
    return null;
  }
  const fallback = (
    eventRevision: number,
    path: TakeoverFallbackAuditEvent['facts']['path'],
    code: string | null,
    failureStage: string | null = null,
  ): TakeoverFallbackAuditEvent => ({
    eventRevision,
    kind: 'program_node_takeover_fallback',
    facts: {
      nodeInstanceId: 'move', incumbentOperationId: 1, path,
      code, message: code === null ? null : 'late', failureStage, preparationMs: 40.5, budgetMs: 30,
      planningCapMs: 24,
    },
  });
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const render = (audit: RuntimeControlAuditEvent[] | null) => act(() => {
    root.render(<Probe audit={audit} />);
  });
  // A smooth takeover records no event, so the history alone shows nothing.
  await render([]);
  expect(shown).toBeNull();
  await render([fallback(2, 'spring_back_hold', 'takeover_preparation_late')]);
  expect(shown).toMatchObject({
    severity: 'warning',
    domain: 'runtime',
    title: 'Spring-back fallback on move · takeover preparation late (planning cap 24 ms · prep 41 of 30 ms)',
    message: 'Recorded in the runtime-control events.',
  });
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(shown).toBeNull();
  await render([
    fallback(2, 'spring_back_hold', 'takeover_preparation_late'),
    fallback(3, 'ordinary_containment', null),
  ]);
  expect(shown?.title).toBe('Stop fallback on move (planning cap 24 ms · prep 41 of 30 ms)');
  expect(shown?.severity).toBe('warning');
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(shown).toBeNull();
  // The stage where the time ran out, when the Kernel names it.
  await render([
    fallback(2, 'spring_back_hold', 'takeover_preparation_late'),
    fallback(3, 'ordinary_containment', null),
    fallback(4, 'spring_back_hold', 'planning_timeout', 'spring_back_planning'),
  ]);
  expect(shown?.title).toBe(
    'Spring-back fallback on move · planning timeout during spring_back_planning (planning cap 24 ms · prep 41 of 30 ms)',
  );
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(shown).toBeNull();
  await act(() => root.unmount());
});

type MissRecord = { sequence: number; runId: number; facts: Record<string, unknown> };

/** A History holding blend-miss records, read as api.history does (filtered by run, after a cursor). */
function missHistory(records: MissRecord[]): BlendMissHistoryReader {
  return {
    list: async (query) => {
      const after = query.afterSequence ?? 0;
      const events = records
        .filter((record) => record.sequence > after && record.runId === query.programRunId)
        .map((record) => ({
          sequence: record.sequence,
          applicationStartId: '0123456789abcdef',
          event: { eventType: 'blend_not_possible', programRunId: record.runId },
        }));
      return {
        events, nextAfterSequence: null, gap: null,
      } as unknown as HistorianPage;
    },
    detail: async (sequence) => {
      const record = records.find((item) => item.sequence === sequence)!;
      return { sequence, event: { payload: { run_event: record.facts } } } as unknown as HistorianDetail;
    },
  };
}

function miss(sequence: number, node: string, attempt: number, reason: string,
  extra: Record<string, unknown> = {}): MissRecord {
  return { sequence, runId: 1, facts: { node_instance_id: node, node_attempt_id: attempt, reason, ...extra } };
}

it('shows one brief warning per History blend-miss record, none for records already there', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const host = stubDom();
  let shown = [] as WorkbenchNotice[];
  const records: MissRecord[] = [miss(3, 'move', 1, 'not_prepared_in_time')];
  const reader = missHistory(records);
  function Probe({ runId, mark }: { runId: number | null; mark: HistoryMark | null }) {
    const notice = useBriefBlendMiss(runId, mark, reader);
    useEffect(() => { shown = notice; });
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const render = async (runId: number | null, lastSequence: number | null) => {
    await act(() => {
      root.render(<Probe runId={runId} mark={lastSequence === null ? null
        : { applicationStartId: '0123456789abcdef', lastSequence }} />);
    });
    // Let the History reads settle.
    await act(async () => { for (let step = 0; step < 20; step += 1) await Promise.resolve(); });
  };

  // A miss already in History when the panel starts is history.
  await render(1, 5);
  expect(shown).toEqual([]);

  // A new record shows once, for the brief window, keyed by run, node and attempt.
  records.push(miss(6, 'move', 2, 'not_prepared_in_time'));
  await render(1, 6);
  expect(shown).toHaveLength(1);
  expect(shown[0]).toMatchObject({
    id: 'program.blend-miss.1.move.2',
    severity: 'warning',
    domain: 'runtime',
    title: 'Blend at move not possible: the motion was not prepared in time — stopped exactly.',
    message: 'Recorded in the run History.',
    history: { programRunId: 1 },
  });
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS - 1); });
  expect(shown).toHaveLength(1);
  await act(() => { vi.advanceTimersByTime(1); });
  expect(shown).toEqual([]);

  // The same mark again reads nothing new.
  await render(1, 6);
  expect(shown).toEqual([]);

  // Two records in one History move: one notice each, in order, with the node
  // the cause names and the original refusal's catalog title.
  records.push(
    miss(7, 'move', 3, 'send_refused', { error_reason: 'motion_replacement_delivery_lead_expired' }),
    miss(8, 'place', 1, 'value_changed_too_late', { reason_node_instance_id: 'gate' }),
  );
  await render(1, 8);
  expect(shown.map((notice) => notice.id)).toEqual([
    'program.blend-miss.1.move.3', 'program.blend-miss.1.place.1']);
  expect(shown[0]?.message).toBe('Motion takeover too late to join. Recorded in the run History.');
  expect(shown[1]?.title).toBe('Blend at place not possible: a value changed too late (gate) — stopped exactly.');
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(shown).toEqual([]);

  // A new run's first miss is new.
  records.push({ ...miss(9, 'move', 1, 'send_window_missed'), runId: 2 });
  await render(2, 9);
  expect(shown.map((notice) => notice.id)).toEqual(['program.blend-miss.2.move.1']);
  await act(() => root.unmount());
});

it('builds no notice from a record without its typed facts', () => {
  expect(blendMissNotice(1, {})).toBeNull();
  expect(blendMissNotice(1, { run_event: { node_instance_id: 'move', node_attempt_id: 1, reason: 'too_fast' } }))
    .toBeNull();
});

it('names the failing check of a refused joined path, and the node a stopped look-ahead names', () => {
  const refused = blendMissNotice(1, { run_event: {
    node_instance_id: 'pick_1_approach', node_attempt_id: 4, reason: 'joined_path_unavailable',
    join_failure: 'connector', join_part: 'departure', join_check: 'line_translation',
    join_measured: 0.0032, join_allowed: 0.001,
  } });
  expect(refused?.message).toBe('Line deviation 3.2 mm > 1.0 mm after the zone. Recorded in the run History.');
  const ineligible = blendMissNotice(1, { run_event: {
    node_instance_id: 'relative_exit', node_attempt_id: 2, reason: 'look_ahead_stopped',
    reason_node_instance_id: 'relative_exit',
  } });
  expect(ineligible?.title).toBe(
    'Blend at relative_exit not possible: no motion to blend into: look-ahead stopped at relative_exit — stopped exactly.');
  const off = blendMissNotice(1, { run_event: {
    node_instance_id: 'approach', node_attempt_id: 1, reason: 'look_ahead_stopped',
  } });
  expect(off?.title).toBe('Blend at approach not possible: no motion to blend into: look-ahead is off — stopped exactly.');
});
