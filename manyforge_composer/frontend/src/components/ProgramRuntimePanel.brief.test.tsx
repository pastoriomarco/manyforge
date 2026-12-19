import { act, useEffect } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import { BRIEF_NOTICE_MS, type WorkbenchNotice } from '../state/workbenchNotices';
import type {
  AutomaticRetryAuditEvent,
  RuntimeControlAuditEvent,
  TakeoverFallbackAuditEvent,
} from '../types/api';
import type { HistorianDetail, HistorianPage } from '../types/headless';
import type { HistoryMark } from './ExecutionHistoryPanel';
import {
  blendMissNotice,
  type BlendMissHistoryReader,
  useBriefAutomaticRetry,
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

function retry(eventRevision: number, attempt: number, cause: string): AutomaticRetryAuditEvent {
  return {
    eventRevision,
    kind: 'program_node_automatic_retry',
    facts: {
      nodeInstanceId: 'move', attempt, maxAttempts: 4, cause, delayS: 1, failure: null,
    },
  };
}

it('shows a brief warning for each new automatic retry, and never re-shows one it has seen', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const host = stubDom();
  let shown = null as WorkbenchNotice | null;
  function Probe({ runId, audit }: { runId: number | null; audit: RuntimeControlAuditEvent[] | null }) {
    const notice = useBriefAutomaticRetry(runId, audit);
    useEffect(() => { shown = notice; });
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const render = (runId: number | null, audit: RuntimeControlAuditEvent[] | null) => act(() => {
    root.render(<Probe runId={runId} audit={audit} />);
  });

  // Events already in the history when the panel starts show nothing.
  const history = [retry(2, 2, 'collision_stop_nominal')];
  await render(1,history);
  expect(shown).toBeNull();

  // A new retry shows one warning (amber, no acknowledgement) for BRIEF_NOTICE_MS.
  await render(1,[...history, retry(3, 3, 'planning_no_effect')]);
  expect(shown).toMatchObject({
    severity: 'warning',
    domain: 'runtime',
    title: 'Planning failed on move · attempt 3 of 4',
  });
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS - 1); });
  expect(shown).not.toBeNull();
  await act(() => { vi.advanceTimersByTime(1); });
  expect(shown).toBeNull();

  // The same events again, as a fresh snapshot: nothing re-shows.
  await render(1,[...history, retry(3, 3, 'planning_no_effect')]);
  expect(shown).toBeNull();

  // A newer retry re-triggers, and restarts the timer.
  await render(1,[...history, retry(3, 3, 'planning_no_effect'), retry(4, 4, 'collision_stop_nominal')]);
  expect(shown?.title).toBe('Collision Stop on move · attempt 4 of 4');
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS - 1); });
  expect(shown?.title).toBe('Collision Stop on move · attempt 4 of 4');
  await act(() => { vi.advanceTimersByTime(1); });
  expect(shown).toBeNull();

  // The first retry of a new run is new too.
  await render(2,[retry(2, 2, 'collision_stop_nominal')]);
  expect(shown?.title).toBe('Collision Stop on move · attempt 2 of 4');
  await act(() => root.unmount());
});

it('shows the first retry of a run that started with none, and nothing before the audit loads', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const host = stubDom();
  let shown = null as WorkbenchNotice | null;
  function Probe({ runId, audit }: { runId: number | null; audit: RuntimeControlAuditEvent[] | null }) {
    const notice = useBriefAutomaticRetry(runId, audit);
    useEffect(() => { shown = notice; });
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const render = (runId: number | null, audit: RuntimeControlAuditEvent[] | null) => act(() => {
    root.render(<Probe runId={runId} audit={audit} />);
  });

  // Controls not loaded yet: nothing to announce, and nothing to baseline.
  await render(1,null);
  expect(shown).toBeNull();
  // The first loaded audit has no retry: it is the baseline.
  await render(1,[]);
  expect(shown).toBeNull();
  // The first retry of the run is new, and is announced.
  await render(1,[retry(2, 2, 'planning_no_effect')]);
  expect(shown?.title).toBe('Planning failed on move · attempt 2 of 4');
  await act(() => { vi.advanceTimersByTime(BRIEF_NOTICE_MS); });
  expect(shown).toBeNull();
  await act(() => root.unmount());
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
