import type { FailureDetails, FailureOrigin, ProgramRunStatus, StructuredError } from '../types/api';
import type { HistorianEventSummary } from '../types/headless';
import { errorReferenceText, type ErrorReference } from './errorReference';
import type { CollisionBodyLabel } from './collisionBodyLabels';
import { ageText, codedErrorText, hasPlanningPairCode, typedErrorText } from './componentPresentation';
import { refusalMembershipConditionIds } from './operatorAlarmRefusal';

/**
 * The one display projection of a StructuredError: run status, recovery offer
 * and API refusals all render their failure through these functions.
 *
 * Display only. Nothing here selects, enables or orders a recovery action;
 * those come from the owner's offer and run state. The message is shown as the
 * producer wrote it and is never parsed or rebuilt from the details.
 */

export interface StructuredErrorRow {
  label: string;
  value: string;
}

export interface StructuredErrorDisplay {
  /** The humanized stable code. */
  title: string;
  /** The producer's message; empty when the carrier has none. */
  message: string;
  /** Labelled details, then the origin. */
  rows: StructuredErrorRow[];
  /** The History key of the error's whole record (`error_reference` filter); absent without a reference. */
  historyReference?: string;
}

type FailureContext = Pick<StructuredError, 'details' | 'origin'>;

/** A stable code as words: `owner_refused` → `owner refused`. */
export function humanizeReasonCode(code: string): string {
  return code.trim().replaceAll('_', ' ');
}

function quoted(value: string): string {
  return `'${value}'`;
}

function detailValue(value: string | number | boolean | Record<string, string> | null): string {
  if (value === null) return 'none';
  if (typeof value === 'boolean') return value ? 'yes' : 'no';
  if (typeof value === 'object') return JSON.stringify(value);
  return String(value);
}

/** Whether the producer's message already names this value as a whole token. */
function messageNames(message: string, value: string): boolean {
  let start = message.indexOf(value);
  while (start >= 0) {
    const before = message.charAt(start - 1);
    const after = message.charAt(start + value.length);
    if (!/[A-Za-z0-9_]/.test(before) && !/[A-Za-z0-9_]/.test(after)) return true;
    start = message.indexOf(value, start + 1);
  }
  return false;
}

/**
 * Labelled rows for a failure's bounded details and origin. A reason or
 * reference the producer's `message` already names is not repeated.
 */
export function structuredErrorRows(
  { details, origin }: FailureContext,
  message = '',
): StructuredErrorRow[] {
  const rows: StructuredErrorRow[] = [];
  const shown = new Set<string>();
  const text = (key: string): string | null => {
    const value = details?.[key];
    if (typeof value !== 'string' || value.length === 0) return null;
    shown.add(key);
    return value;
  };
  const reason = text('reason');
  if (reason !== null && !messageNames(message, reason)) rows.push({ label: 'Reason', value: reason });
  const referenceType = text('reference_type');
  if (referenceType !== null) {
    const referenceId = text('reference_id');
    const componentId = text('component_id');
    const value = `${referenceType}${referenceId === null ? '' : ` ${quoted(referenceId)}`}${
      componentId === null ? '' : ` of component ${quoted(componentId)}`}`;
    if (!messageNames(message, `reference ${value}`)) rows.push({ label: 'Reference', value });
  }
  const sourceKind = text('source_kind');
  if (sourceKind !== null) {
    const sourceReference = text('source_reference');
    const problem = text('input_problem');
    rows.push({
      label: 'Input',
      value: `${text('path') ?? 'node inputs'} from ${humanizeReasonCode(sourceKind)}${
        sourceReference === null ? '' : ` ${quoted(sourceReference)}`}${
        problem === null ? '' : ` (${problem})`}`,
    });
    // A null path or reference is part of this row, not a separate detail.
    shown.add('path').add('source_reference').add('input_problem');
  }
  // Operator-alarm attention refusals carry the gating interlocks.
  const interlocks = text('interlock_alarms');
  if (interlocks !== null) {
    const conditions = refusalMembershipConditionIds(interlocks);
    if (conditions.length > 0) rows.push({ label: 'Alarm interlocks', value: conditions.join(', ') });
  }
  // A refusal's typed numbers: JSON integers, or decimal strings beyond 2^53-1.
  const integer = (key: string): string | null => {
    const value = details?.[key];
    if (typeof value === 'number' && Number.isSafeInteger(value)) return String(value);
    return typeof value === 'string' && /^-?\d+$/.test(value) ? value : null;
  };
  // A stale control command: how old it was against its freshness limit.
  const elapsed = integer('elapsed_ns');
  const validFor = integer('valid_for_ns');
  if (elapsed !== null && validFor !== null) {
    rows.push({ label: 'Age', value: `${ageText(Number(elapsed))}, limit ${ageText(Number(validFor))}` });
    shown.add('elapsed_ns').add('valid_for_ns');
  }
  // A command sent against an older execution-control revision.
  const expectedRevision = integer('expected_execution_control_revision');
  const currentRevision = integer('current_execution_control_revision');
  if (expectedRevision !== null && currentRevision !== null) {
    rows.push({ label: 'Control revision', value: `expected ${expectedRevision}, current ${currentRevision}` });
    shown.add('expected_execution_control_revision').add('current_execution_control_revision');
  }
  const requiredAction = text('required_action');
  if (requiredAction !== null) {
    rows.push({ label: 'Required action', value: humanizeReasonCode(requiredAction) });
  }
  // Every other detail (an API refusal's details are the code's own payload)
  // is shown under its own key.
  for (const key of Object.keys(details ?? {}).sort()) {
    if (shown.has(key)) continue;
    const label = humanizeReasonCode(key);
    rows.push({
      label: label.charAt(0).toUpperCase() + label.slice(1),
      value: detailValue(details![key]),
    });
  }
  if (origin !== null) {
    const node = origin.nodeInstanceId === null ? null : `node ${quoted(origin.nodeInstanceId)}`;
    const value = origin.kind === 'program_node'
      ? node!
      : origin.kind === 'owner'
        ? `${origin.ownerApi ?? 'owner'} for ${node}`
        : `Program runner${node === null ? '' : ` at ${node}`}`;
    rows.push({ label: 'Origin', value });
  }
  return rows;
}

export function formatStructuredError(error: StructuredError): StructuredErrorDisplay {
  return {
    title: humanizeReasonCode(error.code),
    message: error.message,
    rows: structuredErrorRows(error, error.message),
    ...(error.historyReference === undefined ? {} : { historyReference: error.historyReference }),
  };
}

function rowsText(rows: readonly StructuredErrorRow[]): string {
  return rows.map((row) => `${row.label}: ${row.value}`).join('; ');
}

/** The rows on one line (`Reference: …; Origin: …`), or null when there are none. */
export function failureContextText(context: FailureContext): string | null {
  const rows = structuredErrorRows(context);
  return rows.length === 0 ? null : rowsText(rows);
}

/** One line for notices and summaries: the message (or the code) and its rows. */
export function structuredErrorText(error: StructuredError): string {
  const { title, message, rows } = formatStructuredError(error);
  const lead = message || title;
  return rows.length === 0 ? lead : `${lead} (${rowsText(rows)})`;
}

/** A typed error's details as display details: the scalar values only (never shown raw). */
export function scalarDetails(details: Record<string, unknown> | null): FailureDetails | null {
  return details === null ? null : Object.fromEntries(Object.entries(details).filter(
    (entry): entry is [string, string | number | boolean | null] => entry[1] === null
      || ['string', 'number', 'boolean'].includes(typeof entry[1]),
  )) as FailureDetails;
}

/**
 * A typed error for display: the catalogue text of its code and reason, its
 * marked external text and its cause (`typedErrorText`), the scalar details
 * and the origin.
 */
export function typedErrorDisplay(
  error: Parameters<typeof typedErrorText>[0] & {
    code: string; details: Record<string, unknown> | null; reference?: ErrorReference;
  },
  origin: FailureOrigin | null,
  label?: CollisionBodyLabel,
): StructuredError {
  const historyReference = errorReferenceText(error.reference) ?? errorReferenceText(error.cause?.reference);
  const details = scalarDetails(error.details);
  if (label && details && hasPlanningPairCode(error.code)) {
    for (const key of ['collision_body_a', 'collision_body_b']) {
      if (typeof details[key] === 'string') details[key] = label(details[key]);
    }
  }
  return {
    code: error.code,
    message: typedErrorText(error, label),
    details,
    origin,
    ...(historyReference === null ? {} : { historyReference }),
  };
}

/**
 * Why the run is in its state, for display: the run's typed error, or the
 * hold's reason code alone; null when it names none.
 */
export function runReason(
  run: Pick<ProgramRunStatus, 'error' | 'reasonCode' | 'origin'>,
  label?: CollisionBodyLabel,
): StructuredError | null {
  if (run.error !== null) return typedErrorDisplay(run.error, run.origin, label);
  return run.reasonCode === null ? null : typedErrorDisplay({ code: run.reasonCode, details: null }, run.origin);
}

/**
 * A History row's text: the catalogue text of the record's typed error (its code and reason) or
 * of its event token (its code alone, OD-561), else its humanized event type.
 */
export function historianEventText(event: Pick<HistorianEventSummary, 'eventType' | 'code' | 'reason'>): string {
  if (event.code === undefined) return humanizeReasonCode(event.eventType);
  const text = codedErrorText({ code: event.code, reason: event.reason });
  // A completed Stop's error is its first stage that was not carried out, not the Stop's own end.
  return event.eventType === 'stop_event_completed'
    ? `${humanizeReasonCode(event.eventType)} · stage not carried out: ${text}` : text;
}
