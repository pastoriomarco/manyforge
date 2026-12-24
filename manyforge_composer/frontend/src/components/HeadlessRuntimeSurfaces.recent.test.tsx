import { act } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import { api } from '../api/client';
import { reactPropsHost, type MountedProps } from '../test/reactPropsHost';
import { recordRecentNotice } from '../state/workbenchNotices';
import { HeadlessRuntimeSurfacesView } from './HeadlessRuntimeSurfaces';

afterEach(() => {
  vi.restoreAllMocks();
  vi.unstubAllGlobals();
  vi.unstubAllEnvs();
});

const text = (props: MountedProps): string => (Array.isArray(props.children)
  ? props.children.filter((part) => typeof part === 'string' || typeof part === 'number').join('')
  : typeof props.children === 'string' ? props.children : '');

it('lists the recent notices newest first; see History opens History filtered by the notice\'s run', async () => {
  vi.stubEnv('TZ', 'Asia/Kolkata');
  const { host, find, all } = reactPropsHost();
  const list = vi.spyOn(api.history, 'list').mockResolvedValue({
    events: [], retention: null, truncated: false, nextBeforeSequence: null,
    nextAfterSequence: null, gap: null, oldestKeptSequence: null,
    timeWindow: { startUtcNs: null, endUtcNs: null },
  } as unknown as Awaited<ReturnType<typeof api.history.list>>);
  vi.spyOn(api.history, 'discovery').mockResolvedValue({ kind: 'application_start_id', values: [] } as never);
  recordRecentNotice({ id: 'a', severity: 'info', domain: 'runtime', title: 'Program', message: 'Saved.' }, 1_795_514_400_123);
  recordRecentNotice({
    id: 'b', severity: 'warning', domain: 'runtime', title: 'Retrying pick', message: '',
    history: { programRunId: 3 },
  }, 1_795_514_401_000);
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  await act(() => root.render(<HeadlessRuntimeSurfacesView enabled expanded headlessState={{
    // Only what the overlay reads: no alarms, the current start and run.
    snapshot: {
      applicationStartId: '3f9a0000000000a1', alarms: { alarms: [], generation: 1 }, programCycle: { programRunId: 3 },
    },
    error: null, transportStatus: 'connected', transportError: null,
    commandLatch: false, semanticStatus: 'current', semanticReason: null, reconnect: () => undefined,
  } as never} />));
  await act(() => find((props) => text(props) === 'Recent 2').onClick!());
  // Local time (UTC+05:30 here) with milliseconds; UTC in the tooltip.
  const times = all((props) => typeof props.title === 'string' && props.title.endsWith(' UTC'));
  expect(times.map((props) => [props.children, props.title])).toEqual([
    ['2026-11-24 15:30:01.000', '2026-11-24 10:00:01.000 UTC'],
    ['2026-11-24 15:30:00.123', '2026-11-24 10:00:00.123 UTC'],
  ]);
  const links = all((props) => props.children === 'see History');
  expect(links).toHaveLength(2);
  await act(async () => { links[0].onClick!(); });
  expect(list).toHaveBeenCalledWith(
    expect.objectContaining({ programRunId: 3, applicationStartId: '3f9a0000000000a1' }), expect.anything());
  await act(() => root.unmount());
});

it('appends after the shown sequence through empty scans and reports a retention gap', async () => {
  const { host, find, all } = reactPropsHost();
  const applicationStartId = '3f9a0000000000a1';
  const page = (sequences: number[], next: number | null, expired = false) => ({
    events: sequences.map(sequence => ({
      sequence, applicationStartId,
      event: { eventType: 'operation_completed', eventId: String(sequence),
        component: 'runtime', conditionId: null, conditionSeverity: 'INFO' },
    })),
    retention: null, truncated: next !== null, nextBeforeSequence: null, nextAfterSequence: next,
    oldestKeptSequence: expired ? 5 : 1, gap: expired ? 'history_cursor_expired' : null,
    timeWindow: { startUtcNs: null, endUtcNs: null },
  } as unknown as Awaited<ReturnType<typeof api.history.list>>);
  const list = vi.spyOn(api.history, 'list')
    .mockResolvedValueOnce(page([2], null))
    .mockResolvedValueOnce(page([], 7, true))
    .mockResolvedValueOnce(page([9, 12], null));
  vi.spyOn(api.history, 'discovery').mockResolvedValue({ kind: 'application_start_id', values: [] } as never);
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  await act(() => root.render(<HeadlessRuntimeSurfacesView enabled expanded
    historyMark={{ applicationStartId, lastSequence: 12 }}
    headlessState={{ snapshot: {
      applicationStartId, alarms: { alarms: [], generation: 1 }, programCycle: { programRunId: null },
    }, error: null, reconnect: () => undefined } as never} />));
  await act(async () => { find(props => props.children === 'History').onClick!(); });
  await act(async () => { find(props => props['aria-label'] === 'Follow').onChange!({ target: { checked: true } }); });
  expect(list.mock.calls.map(([query]) => query?.afterSequence)).toEqual([undefined, 2, 7]);
  expect(all(props => String(props.className).startsWith('history-event severity-'))).toHaveLength(3);
  expect(find(props => text(props).includes('oldest retained sequence is 5'))).toBeDefined();
  await act(() => root.unmount());
});
