import { useContext } from 'react';
import { CollisionBodyLabelContext, type CollisionBodyLabel } from '../state/collisionBodyLabels';
import { ERROR_CATALOG } from '../api/errorCatalog.generated';
import { parseTypedError } from '../api/parsers/components';
import { typedErrorText } from '../state/componentPresentation';
import { KernelErrorPanel } from './KernelErrorPanel';
import type { KernelErrorPresentation } from './KernelErrorPanel';

export interface OperatorAlarmView {
  conditionId: string;
  activationId: string;
  recordRevision: number;
  definitionId: string;
  lifecycleLabel: string;
  priorityLabel: string;
  severity: KernelErrorPresentation['severity'];
  title: string;
  message: string;
  operatorResponse: string;
  details: Record<string, unknown>;
}

const PROGRAM_RUNNER_LOSS = 'manyforge.runtime.program_runner_loss';

/**
 * A Program Runner loss's cause: its typed `fault_code` (the Runner fault's
 * own code, or `program_runner_contact_lost`, OD-296 (a)), shown as that
 * code's catalog text; an unknown code keeps the alarm message.
 */
function programRunnerFaultCause(details: Record<string, unknown>): string | undefined {
  const code = details.fault_code;
  if (typeof code !== 'string') return undefined;
  return Object.hasOwn(ERROR_CATALOG, code) ? ERROR_CATALOG[code][1] : undefined;
}

/**
 * What went wrong, for the headline: the owner's typed failure rendered from
 * the catalog (a Program operation failure carries the run owner's error
 * whole, C19), a composed failure message (session, disk), a Program Runner
 * fault's catalog text, else the alarm message. The definition title is the
 * category and goes into the status line.
 */
export function operatorAlarmCause(
  alarm: { definitionId: string; message: string; details: Record<string, unknown> },
  bodyLabel?: CollisionBodyLabel,
): string {
  if (alarm.definitionId === PROGRAM_RUNNER_LOSS) {
    return programRunnerFaultCause(alarm.details) ?? alarm.message;
  }
  const field = alarm.definitionId === 'scene.carried_object_lost' ? 'error' : 'failure';
  const failure = alarm.details[field];
  if (failure !== null && typeof failure === 'object' && !Array.isArray(failure)
    && 'producer' in failure) {
    return typedErrorText(parseTypedError(failure, `alarm.details.${field}`), bodyLabel);
  }
  const message = failure !== null && typeof failure === 'object' && !Array.isArray(failure)
    ? (failure as Record<string, unknown>).message
    : undefined;
  return typeof message === 'string' && message.trim() !== '' ? message : alarm.message;
}

/** "<category> · node <id> · <lifecycle> · <priority> · <n> occurrences". */
export function operatorAlarmStatus(alarm: OperatorAlarmView): string {
  const node = alarm.details.node_instance_id;
  const occurrenceCount = alarm.details.occurrence_count;
  return [
    alarm.title,
    typeof node === 'string' ? `node ${node}` : null,
    alarm.lifecycleLabel,
    alarm.priorityLabel,
    typeof occurrenceCount === 'number'
      ? `${occurrenceCount} occurrence${occurrenceCount === 1 ? '' : 's'}`
      : null,
  ].filter((part) => part !== null).join(' · ');
}

interface OperatorAlarmPanelProps {
  alarm: OperatorAlarmView;
  busy?: boolean;
  onAcknowledge?: (alarm: OperatorAlarmView) => void;
  onMinimize?: () => void;
}

/**
 * Alarm presentation and exact-record callback binding retained for a future client. The
 * headless owner supplies lifecycle and freshness; this component only maps
 * those facts and submits acknowledgement intent through its callback.
 */
export function OperatorAlarmPanel({
  alarm,
  busy = false,
  onAcknowledge,
  onMinimize,
}: OperatorAlarmPanelProps) {
  const cause = operatorAlarmCause(alarm, useContext(CollisionBodyLabelContext));
  const status = operatorAlarmStatus(alarm);
  return (
    <div className="operator-alarm-panel">
      <details>
        <summary>{cause} · {status}</summary>
        <KernelErrorPanel
          error={{
            code: alarm.definitionId,
            message: alarm.message,
            details: {
              ...alarm.details,
              condition_id: alarm.conditionId,
              activation_id: alarm.activationId,
              record_revision: alarm.recordRevision,
            },
          }}
          presentation={{
            headline: cause,
            status,
            hint: alarm.operatorResponse,
            severity: alarm.severity,
          }}
          presentationKey={`${alarm.conditionId}:${alarm.activationId}`}
          eyebrow="Operator alarm"
        />
      </details>
      <div className="operator-alarm-actions">
        {onMinimize && <button type="button" onClick={onMinimize}>Minimize</button>}
        {onAcknowledge && (
          <button
            type="button"
            disabled={busy}
            onClick={() => onAcknowledge(alarm)}
            title="Acknowledge this exact activation and revision; this does not clear the condition or resume motion."
          >
            Acknowledge alarm
          </button>
        )}
      </div>
    </div>
  );
}
