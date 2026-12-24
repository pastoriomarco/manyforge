import { act, useEffect } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import type { ObservedFrame, OccupancyVoxelFrame } from '../api/pointcloudObserverClient';
import { reactPropsHost } from '../test/reactPropsHost';

const observer = vi.hoisted(() => ({
  handler: null as ((observed: ObservedFrame) => void) | null,
  subscribed: 0,
}));

vi.mock('../api/pointcloudObserverClient', () => ({
  subscribePointCloudObserver: (_cell: string, handler: (observed: ObservedFrame) => void) => {
    observer.handler = handler;
    observer.subscribed += 1;
    return () => { observer.handler = null; };
  },
}));

const { usePointCloudFrame } = await import('./usePointCloudFrame');

afterEach(() => {
  vi.unstubAllGlobals();
  observer.handler = null;
  observer.subscribed = 0;
});

function voxelFrame(sequence: bigint): ObservedFrame {
  const frame: OccupancyVoxelFrame = {
    ownerId: 'manyforge.occupancy_map',
    ownerEpoch: 'occupancy.a',
    cellId: 'cell',
    frameId: 'cell',
    streamGeneration: 1n,
    sequence,
    timestampNs: 1n,
    voxelSizeM: 0.05,
    mapRevision: sequence,
    voxelCount: 1,
    centres: new Float32Array([0, 0, 0]),
  };
  return { kind: 'voxels', observation: { streamIdentity: 'occupancy.a/1', sequence, frame } };
}

it('drops the shown occupancy map when the deployment changes, keeping the socket', async () => {
  const { host } = reactPropsHost();
  const frames: Array<() => void> = [];
  vi.stubGlobal('requestAnimationFrame', (callback: () => void) => frames.push(callback));
  vi.stubGlobal('cancelAnimationFrame', () => undefined);
  const shown: { voxels: OccupancyVoxelFrame | null } = { voxels: null };
  function Probe({ generation }: { generation: number | null }) {
    const state = usePointCloudFrame(false, 'cell', true, 10, generation);
    useEffect(() => { shown.voxels = state.voxels; });
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const deliver = (observed: ObservedFrame) => act(() => {
    observer.handler?.(observed);
    frames.splice(0).forEach((callback) => callback());
  });
  const render = (generation: number | null) => act(() => {
    root.render(<Probe generation={generation} />);
  });

  await render(3);
  expect(observer.subscribed).toBe(1);
  await deliver(voxelFrame(1n));
  expect(shown.voxels?.mapRevision).toBe(1n);

  // Same deployment: the map stays.
  await render(3);
  expect(shown.voxels?.mapRevision).toBe(1n);

  // A Load that has no map component: nothing more arrives, the old map goes.
  await render(4);
  expect(shown.voxels).toBeNull();
  expect(observer.subscribed).toBe(1);

  // A source of the new deployment is shown again.
  await deliver(voxelFrame(2n));
  expect(shown.voxels?.mapRevision).toBe(2n);
  await act(() => root.unmount());
});
