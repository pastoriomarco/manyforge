import { api, HISTORIAN_PAGE_LIMIT } from '../api/client';
import type { ExecutionHistoryEventView } from './ExecutionHistoryPanel';

const MOVE_TYPES = new Set([
  'motion.move_to_joint_target', 'motion.move_to_pose', 'motion.follow_cartesian_path',
  'motion.move_until_signal', 'motion.probe_search', 'planning.plan_pick_sequence', 'planning.plan_place_sequence',
]);

/** Details and summary navigation identify the same failed moves. */
export function isFailedMove(eventType: string, subject: unknown, outcome: unknown): boolean {
  return eventType === 'program_node_attempt_finished' && outcome === 'failed'
    && typeof subject === 'string' && MOVE_TYPES.has(subject);
}


export type MoveRef = { sequence: number; eventId: string };

/** Read summaries only, from this run and application start. Keep just
 * the identities used to fetch one detail when the operator steps. */
export async function failedMoves(row: ExecutionHistoryEventView, signal: AbortSignal) {
  const { applicationStartId, programRunId } = row;
  if (!applicationStartId || programRunId == null) return [];
  const moves: MoveRef[] = [];
  let beforeSequence: number | undefined;
  while (!signal.aborted) {
    const page = await api.history.list({ applicationStartId, programRunId, beforeSequence,
      eventTypes: ['program_node_attempt_finished'], severities: ['WARN'], limit: HISTORIAN_PAGE_LIMIT }, signal);
    for (const entry of page.events) {
      const { event, sequence } = entry;
      if (entry.applicationStartId === applicationStartId && event.programRunId === programRunId
        && isFailedMove(event.eventType, event.subject, event.outcome))
        moves.push({ sequence, eventId: event.eventId });
    }
    if (!page.truncated) break;
    const cursor = page.nextBeforeSequence;
    if (cursor === null || (beforeSequence !== undefined && cursor >= beforeSequence))
      throw new Error('History cursor did not advance');
    beforeSequence = cursor;
  }
  return moves.sort((a, b) => a.sequence - b.sequence);
}
