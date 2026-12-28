import { act } from 'react';
import { api } from '../api/client';
import { reactPropsHost } from '../test/reactPropsHost';
import { renderToStaticMarkup } from 'react-dom/server';
import { afterEach, expect, it, vi } from 'vitest';
import type { HistorianDetail } from '../types/headless';
import { HistoryPosePanel, readHistoryPose, useHistoryPose } from './HistoryPose';

const model = { graph_revision: 'graph', retained_bundle_id: 'bundle' };
const arm = { component_id: 'arm', joints: { joint_names: ['j1'], positions_rad: [0.2] } };
const absent = { available: false, reason: 'not published', value: null };
const detail = (fields: object): HistorianDetail => ({
  schemaVersion: 'manyforge.historian_detail.v3', sequence: 8,
  sections: { incident: absent, executionDigest: absent, blackboard: absent, latency: absent },
  event: { schemaVersion: 'manyforge.historian_event.v3', component: 'manyforge.program_runner',
    occurredAtNs: '8', occurredAtWall: '2026-12-28T22:00:00Z', severity: 'WARN', eventId: 'move', eventType: 'program_node_attempt_finished', payload: {
    subject: 'planning.plan_pick_sequence', outcome: 'failed',
    error: { code: 'ik_failed', producer: 'planner', details: {} },
    attempt: { node_instance_id: 'pick.plan', node_attempt_id: 1, applied_model: model, ...fields },
  } },
});

it('reads recorded joints only and refuses absent model identity and partial tool samples', () => {
  const recorded = (positions_si: number[]) => detail({ rejected_pose: { ...arm,
    gripper_joints: { joint_names: ['jaw'], positions_si } } });
  expect(readHistoryPose(recorded([0])).failure?.rejectedPose?.gripperJoints?.positionsSi).toEqual([0]);
  expect(readHistoryPose(recorded([])).failure).toBeUndefined();
  expect(readHistoryPose(detail({ rejected_pose: arm })).failure?.rejectedPose?.gripperJoints).toBeUndefined();
  expect(readHistoryPose(detail({ rejected_pose: arm, applied_model: undefined })).failure).toBeUndefined();
  expect(readHistoryPose(detail({})).reason).toContain('No rejected pose');
});
it('keeps failures without poses in the inspector and disables only the end of the run', () => {
  const item = detail({});
  const html = renderToStaticMarkup(<HistoryPosePanel selection={{ detail: item,
    moves: [{ sequence: 8, eventId: 'move' }, { sequence: 12, eventId: 'other' }] }}
    reason={readHistoryPose(item).reason} missing={[]} step={async () => {}} close={() => {}} />);
  expect(html).toContain('Failed move 1 of 2');
  expect(html).toContain('No rejected pose');
  expect(html).toMatch(/disabled=""[^>]*>Previous/);
  expect(html).not.toMatch(/disabled=""[^>]*>Next/);
  expect(html).toContain('pick.plan');
});

afterEach(() => {
  vi.restoreAllMocks();
  vi.unstubAllGlobals();
});

it('clears and restores the pose when stepping across a failure without coordinates', async () => {
  const { host, find, all } = reactPropsHost();
  const origin = { applicationStartId: '3f9a0000000000a1', programRunId: 7,
    id: '1:a', type: 'program_node_attempt_finished', channel: '', message: '', timestampNs: '1' } as const;
  const first = detail({ rejected_pose: arm });
  const second = detail({});
  second.sequence = 12;
  second.event.eventId = 'other';
  vi.spyOn(api.history, 'list').mockResolvedValue({
    events: [second, first].map(({ sequence, event }) => ({ sequence, applicationStartId: origin.applicationStartId,
      event: { eventType: origin.type, eventId: event.eventId, programRunId: 7,
        subject: 'planning.plan_pick_sequence', outcome: 'failed' } })),
    truncated: false, nextBeforeSequence: null,
  } as unknown as Awaited<ReturnType<typeof api.history.list>>);
  vi.spyOn(api.history, 'detail').mockResolvedValueOnce(second).mockResolvedValueOnce(first);
  function Review({ blocked = false }) {
    const review = useHistoryPose(blocked);
    return <>
      <button onClick={() => review.show?.({ detail: first, origin })}>Show pose</button>
      {review.pose?.failure && <span>Recorded arm</span>}
      {review.selection && <HistoryPosePanel selection={review.selection} step={review.step}
        close={review.close} reason={review.pose?.reason} missing={[]} />}
    </>;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const click = (name: string) => act(() => find((p) => p.children === name).onClick!());
  const count = (name: string) => all((p) => p.children === name).length;
  try {
    await act(() => root.render(<Review />));
    await click('Show pose');
    expect(count('Recorded arm')).toBe(1);
    await click('Next');
    expect(count('Failed move 2 of 2')).toBe(1);
    expect(count('Recorded arm')).toBe(0);
    expect(count('No rejected pose recorded for this move.')).toBe(1);
    await click('Previous');
    expect(count('Recorded arm')).toBe(1);
    await act(() => root.render(<Review blocked />));
    await act(() => root.render(<Review />));
    expect(count('Recorded arm')).toBe(0);
    expect(count('Hide pose')).toBe(0);
  } finally {
    await act(() => root.unmount());
  }
});
