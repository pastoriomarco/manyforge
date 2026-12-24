import { useCallback, useEffect, useRef, useState } from 'react';

import {
  subscribePointCloudObserver,
  type OccupancyVoxelFrame,
  type PointCloudFrame,
} from '../api/pointcloudObserverClient';
import {
  consumeLatestFrame,
  emptyLatestFrameSlot,
  invalidateLatestFrame,
  publishLatestFrame,
} from '../state/latestFrameSlot';

export interface PointCloudFrameState {
  frame: PointCloudFrame | null;
  /** The latest occupancy-map packet (an empty map is a frame with no voxel). */
  voxels: OccupancyVoxelFrame | null;
  error: string | null;
  clear: () => void;
}

function sameMapRevision(
  previous: OccupancyVoxelFrame | null,
  next: OccupancyVoxelFrame | null,
): boolean {
  return previous !== null
    && next !== null
    && previous.ownerEpoch === next.ownerEpoch
    && previous.streamGeneration === next.streamGeneration
    && previous.mapRevision === next.mapRevision;
}

/**
 * The one observer socket: point clouds when `enabled` (at most
 * `pointsRateHz` a second), occupancy voxels when `voxelsEnabled`. The socket
 * asks the Composer for just these, so a source runs only while some viewer
 * shows its kind. Each kind keeps its own latest-frame slot; a kind that is
 * not enabled is dropped on arrival (another viewer may ask for it).
 *
 * `deploymentGeneration` is the active deployment (scene runtime identity):
 * a Load or Apply starts every source again (a map restarts empty, a removed
 * component sends nothing more), so a new one drops what the previous one
 * showed and the viewer waits for the sources of the new one.
 */
export function usePointCloudFrame(
  enabled: boolean,
  cellId: string | undefined,
  voxelsEnabled: boolean,
  pointsRateHz: number,
  deploymentGeneration: number | null = null,
): PointCloudFrameState {
  const [frame, setFrame] = useState<PointCloudFrame | null>(null);
  const [voxels, setVoxels] = useState<OccupancyVoxelFrame | null>(null);
  const [error, setError] = useState<string | null>(null);
  const slot = useRef(emptyLatestFrameSlot<PointCloudFrame>());
  const voxelSlot = useRef(emptyLatestFrameSlot<OccupancyVoxelFrame>());
  const animation = useRef<number | null>(null);
  const clear = useCallback(() => {
    slot.current = invalidateLatestFrame(slot.current);
    setFrame(null);
  }, []);
  const active = enabled || voxelsEnabled;

  useEffect(() => () => {
    // Runs when the deployment changes (and at unmount): the socket stays.
    slot.current = invalidateLatestFrame(slot.current);
    voxelSlot.current = invalidateLatestFrame(voxelSlot.current);
    setFrame(null);
    setVoxels(null);
  }, [deploymentGeneration]);

  useEffect(() => {
    if (!active || cellId === undefined) {
      slot.current = invalidateLatestFrame(slot.current);
      voxelSlot.current = invalidateLatestFrame(voxelSlot.current);
      setFrame(null);
      setVoxels(null);
      setError(null);
      return undefined;
    }
    const flush = () => {
      animation.current = null;
      const consumed = consumeLatestFrame(slot.current);
      slot.current = consumed.state;
      if (consumed.changed) setFrame(consumed.frame);
      const consumedVoxels = consumeLatestFrame(voxelSlot.current);
      voxelSlot.current = consumedVoxels.state;
      // Redraw only on a new map revision (the map republishes about once a second).
      if (consumedVoxels.changed) {
        setVoxels((previous) => (sameMapRevision(previous, consumedVoxels.frame)
          ? previous
          : consumedVoxels.frame));
      }
    };
    const unsubscribe = subscribePointCloudObserver(
      cellId,
      (observed) => {
        if (observed.kind === 'points') {
          if (!enabled) return;
          slot.current = publishLatestFrame(slot.current, observed.observation);
        } else {
          if (!voxelsEnabled) return;
          voxelSlot.current = publishLatestFrame(voxelSlot.current, observed.observation);
        }
        setError(null);
        if (animation.current === null) {
          animation.current = requestAnimationFrame(flush);
        }
      },
      (reason) => setError(reason.message),
      { points: enabled, voxels: voxelsEnabled, pointsRateHz },
    );
    return () => {
      unsubscribe();
      if (animation.current !== null) cancelAnimationFrame(animation.current);
      animation.current = null;
      slot.current = invalidateLatestFrame(slot.current);
      voxelSlot.current = invalidateLatestFrame(voxelSlot.current);
      setFrame(null);
      setVoxels(null);
    };
  }, [active, cellId, enabled, voxelsEnabled, pointsRateHz]);

  return { frame, voxels, error, clear };
}
