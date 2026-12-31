import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState } from 'react';
import { api } from '../api/client';
import { parseTypedError } from '../api/parsers/components';
import { parseRejectedPose } from '../api/parsers/programRuntime';
import { arrayAt, integerAt, nonEmptyStringAt, numberAt, objectAt } from '../api/parsers/shared';
import type { MotionFailedAuditFacts } from '../types/api';
import type { HistorianDetail } from '../types/headless';
import { CollisionBodyLabelContext } from '../state/collisionBodyLabels';
import type { ExecutionHistoryEventView as Row } from './ExecutionHistoryPanel';
import { failedMoves, type MoveRef } from './historyNavigation';
import { failedMoveLines, historyRecordLines } from './historyRecordFacts';

interface Selection {
  detail: HistorianDetail;
  origin?: Row;
  moves?: MoveRef[];
  error?: string;
}

export const HistoryPoseContext = createContext<{
  show: ((selection: Selection) => void) | null; close: () => void; active: boolean;
} | null>(null);

export function readHistoryPose(detail: HistorianDetail) {
  const payload = detail.event.payload;
  if (!failedMoveLines(detail.event).length) return { reason: 'No failed move in this record.' };
  try {
    const attempt = objectAt(payload.attempt, 'attempt');
    if (!attempt.rejected_pose) return { reason: 'No rejected pose recorded for this move.' };
    if (!attempt.applied_model) return { reason: 'The model was not recorded with this pose.' };
    const model = objectAt(attempt.applied_model, 'applied_model');
    const capture = {
      graphRevision: nonEmptyStringAt(model.graph_revision, 'graph_revision'),
      retainedBundleId: nonEmptyStringAt(model.retained_bundle_id, 'retained_bundle_id'),
    };
    const { gripper_joints: tool, ...arm } = objectAt(attempt.rejected_pose, 'rejected_pose');
    const rejectedPose = parseRejectedPose(arm, 'rejected_pose');
    if (tool !== undefined) {
      const joints = objectAt(tool, 'gripper_joints');
      const jointNames = arrayAt(joints.joint_names, 'joint_names').map((n) => nonEmptyStringAt(n, 'joint'));
      const positionsSi = arrayAt(joints.positions_si, 'positions_si').map((v) => numberAt(v, 'position'));
      if (!jointNames.length || new Set(jointNames).size !== jointNames.length || jointNames.length !== positionsSi.length)
        return { reason: 'Incomplete gripper positions.' };
      rejectedPose.gripperJoints = { jointNames, positionsSi };
    }
    const failure: MotionFailedAuditFacts = {
      nodeInstanceId: nonEmptyStringAt(attempt.node_instance_id, 'node_instance_id'),
      nodeAttemptId: integerAt(attempt.node_attempt_id, 'node_attempt_id'),
      error: parseTypedError(payload.error, 'error'), rejectedPose,
      retryNumber: null, retryLimit: null, sceneResourceId: null,
    };
    return { capture, failure, evidence: attempt.pick_evidence ?? null };
  } catch {
    return { reason: 'The stored pose or failure data is incomplete.' };
  }
}

export function useHistoryPose(blocked: boolean) {
  const [selection, select] = useState<Selection | null>(null);
  const close = useCallback(() => select(null), []);
  useEffect(() => { if (blocked) close(); }, [blocked, close]);
  const active = blocked ? null : selection;
  const pose = useMemo(() => active && readHistoryPose(active.detail), [active]);
  const origin = active?.origin;
  useEffect(() => {
    if (!origin) return;
    const read = new AbortController();
    void failedMoves(origin, read.signal).then((moves) => {
      if (!read.signal.aborted) select((item) => item?.origin === origin ? { ...item, moves } : item);
    }).catch(() => {
      if (!read.signal.aborted) select((item) => item?.origin === origin
        ? { ...item, error: 'Could not load the failed moves for this run.' } : item);
    });
    return () => read.abort();
  }, [origin]);
  const pending = useRef<AbortController | null>(null);
  useEffect(() => () => pending.current?.abort(), [active]);
  const step = useCallback(async (row: MoveRef) => {
    if (!active || row.sequence === undefined) return;
    pending.current?.abort();
    const request = new AbortController();
    pending.current = request;
    try {
      const detail = await api.history.detail(row.sequence, request.signal);
      if (request.signal.aborted) return;
      if (detail.sequence !== row.sequence || row.eventId !== detail.event.eventId || !failedMoveLines(detail.event).length)
        throw new Error('History identity mismatch');
      select((current) => current === active ? { ...active, detail, error: undefined } : current);
    } catch {
      if (!request.signal.aborted) select((current) => current === active
        ? { ...active, error: 'Could not load that move. The previous selection is still shown.' } : current);
    }
  }, [active]);
  return { selection: active, pose, close, step, show: blocked ? null : select };
}

export function HistoryPosePanel({ selection, step, close, reason, missing }: {
  selection: Selection; step: (row: MoveRef) => Promise<void>; close: () => void;
  reason?: string; missing: readonly string[];
}) {
  const label = useContext(CollisionBodyLabelContext);
  const { moves = [], detail } = selection;
  const index = moves.findIndex((r) => r.sequence === detail.sequence && r.eventId === detail.event.eventId);
  const previous = index > 0 ? moves[index - 1] : undefined;
  const next = index >= 0 ? moves[index + 1] : undefined;
  return (
    <div className="viewer-options-body dpanel">
      <strong>{index >= 0 ? `Failed move ${index + 1} of ${moves.length}` : `Recorded move · #${detail.sequence}`}</strong>
      <div className="history-detail-references">
        <button type="button" disabled={!previous} onClick={() => previous && void step(previous)}>Previous</button>
        <button type="button" disabled={!next} onClick={() => next && void step(next)}>Next</button>
        <button type="button" onClick={close}>Hide pose</button>
      </div>
      {index < 0 && selection.moves && <small>This record has no matching move summary.</small>}
      {selection.error && <p role="status">{selection.error}</p>}
      {reason && <p role="status" className="central-inspector-notice notice severity-warning">{reason}</p>}
      {missing.map((line) => <p key={line}>{line}</p>)}
      {[...failedMoveLines(detail.event), ...historyRecordLines(detail.event, label)]
        .map((line, i) => <p key={i}>{line}</p>)}
    </div>
  );
}
