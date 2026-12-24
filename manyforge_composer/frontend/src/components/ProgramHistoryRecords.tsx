import { localText, utcText } from '../state/componentPresentation';
import type {
  ProgramFlightRecorder,
  ProgramFlightRecorderTriggerKind,
  ProgramNodeCounts,
} from '../types/headless';

// OD-455, OD-673: History's two Program record kinds. An attempt that
// completed in the engine step it started and repeated its node's previous
// recorded outcome is counted per node and window (number, first and last
// time), not recorded again; a run's last 200 attempts are kept in memory and
// saved as a flight recorder at a failure, failure pause, Stop, Halt or cell
// latch, where it opens a failure capture.

const TRIGGER_TEXT: Readonly<Record<ProgramFlightRecorderTriggerKind, string>> = {
  run_failed: 'run failure',
  failure_pause: 'failure pause',
  stop: 'Stop',
  halt: 'Halt',
  cell_latched: 'cell latch',
};

/** OD-498 (e): the hint that a recorded error text is a cut copy. */
export function ErrorCutHint() {
  return <small className="muted" title="The recorded error text is cut at its byte limit.">(cut)</small>;
}

/** A recorded time as its local time of day with milliseconds; UTC in the tooltip. */
function TimeOfDay({ utcNs }: { utcNs: string }) {
  return <time title={utcText(utcNs)}>{localText(utcNs).slice(11)}</time>;
}

function count(value: number): string {
  return value.toLocaleString('en-US');
}

/** The counted nodes of one window: node, kind, succeeded, failed, first and last time. */
export function NodeCountsTable({ counts }: { counts: ProgramNodeCounts }) {
  return (
    <table className="history-records-table" aria-label="Instant node counts">
      <thead>
        <tr>
          <th>Node</th><th>Kind</th><th>Succeeded</th><th>Failed</th><th>First</th><th>Last</th>
        </tr>
      </thead>
      <tbody>
        {counts.nodes.map((node) => (
          <tr key={node.nodeInstanceId}>
            <td>{node.nodeInstanceId}</td>
            <td>{node.nodeId}</td>
            <td>{count(node.succeeded)}</td>
            <td>{count(node.failed)}</td>
            <td><TimeOfDay utcNs={node.firstFinishedUtcNs} /></td>
            <td><TimeOfDay utcNs={node.lastFinishedUtcNs} /></td>
          </tr>
        ))}
      </tbody>
    </table>
  );
}

/** A flight recorder: its trigger, its attempts oldest first, then the counts at that instant. */
export function FlightRecorderView({ recorder }: { recorder: ProgramFlightRecorder }) {
  const { trigger, attempts, counts } = recorder;
  return (
    <div className="history-flight-recorder" aria-label={`Run ${recorder.programRunId} flight recorder`}>
      <p>
        <strong>Flight recorder at {TRIGGER_TEXT[trigger.kind]}</strong>
        {' · '}<TimeOfDay utcNs={trigger.atUtcNs} />
        {trigger.nodeInstanceId !== null && <> · node {trigger.nodeInstanceId}</>}
        {trigger.nodeAttemptId !== null && <> attempt {trigger.nodeAttemptId}</>}
        {trigger.stopEventId !== null && <> · Stop {trigger.stopEventId}</>}
        {trigger.code !== null && <> · <code>{trigger.code}</code></>}
      </p>
      <p className="muted">
        Run {recorder.programRunId}: its last {attempts.length} attempts, oldest first
        {recorder.overwritten > 0 ? `; ${count(recorder.overwritten)} earlier attempts are known only as counts` : ''}.
      </p>
      <table className="history-records-table" aria-label="Flight recorder attempts">
        <thead>
          <tr>
            <th>Node</th><th>Kind</th><th>Attempt</th><th>Outcome</th><th>Start</th><th>End</th><th>Error code</th>
          </tr>
        </thead>
        <tbody>
          {attempts.map((attempt) => (
            <tr key={`${attempt.nodeInstanceId}\n${attempt.nodeAttemptId}`}>
              <td>{attempt.nodeInstanceId}</td>
              <td>{attempt.nodeId}</td>
              <td>{attempt.nodeAttemptId}</td>
              <td>{attempt.outcome.replaceAll('_', ' ')}</td>
              <td><TimeOfDay utcNs={attempt.startedUtcNs} /></td>
              <td><TimeOfDay utcNs={attempt.finishedUtcNs} /></td>
              <td>{attempt.errorCode ?? ''}{attempt.errorCut && <> <ErrorCutHint /></>}</td>
            </tr>
          ))}
        </tbody>
      </table>
      {counts.parts === 0
        ? <p className="muted">No instant node ran since the previous count row.</p>
        : (
          <p>
            Instant nodes from <TimeOfDay utcNs={counts.fromUtcNs} /> to <TimeOfDay utcNs={counts.toUtcNs} />:
            {' '}{count(counts.succeeded)} succeeded
            {counts.failed > 0 ? `, ${count(counts.failed)} failed` : ''}; each node is in the
            {counts.parts === 1 ? ' count row' : ` ${counts.parts} count rows`} saved with this flight recorder.
          </p>
        )}
    </div>
  );
}
