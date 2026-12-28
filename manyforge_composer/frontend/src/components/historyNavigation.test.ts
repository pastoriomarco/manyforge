import { afterEach, expect, it, vi } from 'vitest';
import { api } from '../api/client';
import type { HistorianPage } from '../types/headless';
import { failedMoves } from './historyNavigation';

const row = { applicationStartId: '3f9a0000000000a1', programRunId: 7,
  id: '1:a', type: 'program_node_attempt_finished', channel: '', message: '', timestampNs: '1' } as const;
const entry = (sequence: number, fields = {}) => ({ sequence, applicationStartId: row.applicationStartId,
  event: { eventType: row.type, eventId: String(sequence), subject: 'planning.plan_pick_sequence',
    programRunId: 7, outcome: 'failed', ...fields } });
const page = (events: unknown[], nextBeforeSequence: number | null = null) =>
  ({ events, truncated: nextBeforeSequence !== null, nextBeforeSequence }) as HistorianPage;

afterEach(() => { vi.restoreAllMocks(); });
it('uses only matching failed moves across pages, regardless of pose, filtering by run and application start', async () => {
  const list = vi.spyOn(api.history, 'list').mockResolvedValueOnce(page([
    entry(9), entry(8, { subject: 'logic.check' }), entry(7, { outcome: 'succeeded' }),
    entry(6, { programRunId: 9 }), { ...entry(5), applicationStartId: '0000000000000001' },
    entry(4, { subject: undefined, outcome: undefined }),
  ], 4)).mockResolvedValueOnce(page([], 3)).mockResolvedValueOnce(page([entry(2, { subject: 'motion.move_to_pose' })]));
  const signal = new AbortController().signal;
  expect(await failedMoves(row, signal)).toEqual([{ sequence: 2, eventId: '2' }, { sequence: 9, eventId: '9' }]);
  expect(list).toHaveBeenLastCalledWith(expect.objectContaining({ applicationStartId: row.applicationStartId,
    programRunId: 7, beforeSequence: 3 }), signal);
});
it('does not request unscoped summaries', async () => {
  const list = vi.spyOn(api.history, 'list');
  expect(await failedMoves({ ...row, programRunId: null }, new AbortController().signal)).toEqual([]);
  expect(list).not.toHaveBeenCalled();
});
