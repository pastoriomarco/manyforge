import { useContext, useEffect, useRef, useState } from 'react';

import { api, HISTORIAN_PAGE_LIMIT } from '../api/client';
import { HistoryDiscovery } from './HistoryDiscovery';
import type { HistorianListQuery } from '../api/client';
import {
  fullId, isApplicationStartId, parseIdFilter, type ApplicationStartId, type DisplayIdKind,
} from '../api/applicationIdentity';
import type { HistorianDetail, HistorianEvent, HistorianEventSummary, HistorianRetention, ProgramNodeCounts } from '../types/headless';
import { parseProgramRunEnd, parseTypedError } from '../api/parsers/components';
import { parseProgramNodeCounts } from '../api/parsers/historian';
import { ErrorCutHint, NodeCountsTable } from './ProgramHistoryRecords';
import { codedErrorText, localText, runEndPresentation, utcText, type RunEndPresentation } from '../state/componentPresentation';
import { humanizeReasonCode, structuredErrorText, typedErrorDisplay } from '../state/structuredError';
import { CollisionBodyLabelContext, type CollisionBodyLabel } from '../state/collisionBodyLabels';
import { failedMoveLines, historyRecordLines } from './historyRecordFacts';
import { copyToClipboard } from '../utils/clipboard';
import type { NoticeHistoryRef } from '../state/workbenchNotices';

export type HistorySeverityFilter = 'all' | 'info' | 'warning' | 'error';
export type HistoryAlarmFilter =
  | 'all'
  | 'lifecycle'
  | 'activation'
  | 'return'
  | 'acknowledgement'
  | 'raw';
export type HistoryAlarmPhase =
  | 'activation'
  | 'return'
  | 'acknowledgement'
  | null;

export interface ExecutionHistoryEventView extends Pick<HistorianEventSummary, 'subject' | 'outcome'> {
  id: string;
  sequence?: number;
  timestampNs: string;
  timestamp?: string | null;
  timestampUtcNs?: string | null;
  clockOwner?: string | null;
  wallClockRegressed?: boolean;
  severity?: string | null;
  channel: string;
  message: string;
  executionId?: number | null;
  programRunId?: number | null;
  operationId?: number | null;
  /** The application start the row belongs to. */
  applicationStartId?: ApplicationStartId;
  type: string;
  alarmPhase?: HistoryAlarmPhase;
  details?: unknown;
}

const MAXIMUM_MOUNTED_HISTORY_ROWS = 32;

/** A recorded UTC time with date and milliseconds: `2026-11-24 14:02:03.123 UTC`. */
export function historyUtcText(utcNs: string): string {
  return utcText(utcNs);
}

/** The same time as the operator reads it, in the browser's local time:
 * `2026-11-24 15:02:03.123`. History stores and exports UTC; the tooltip
 * shows it. */
export function historyLocalText(utcNs: string): string {
  return localText(utcNs);
}

/** Ids an event names, by payload key, that a History filter takes. */
export type HistoryIdKey =
  | 'application_start_id' | 'program_run_id' | 'operation_id' | 'node_attempt_id'
  | 'stop_event_id' | 'node_instance_id' | 'action_span_id' | 'intervention_session_id'
  | 'rule_id' | 'incident_id' | 'condition_id';

const HISTORY_ID_LABELS: Readonly<Record<HistoryIdKey, string>> = {
  application_start_id: 'Start',
  program_run_id: 'Program run',
  operation_id: 'Operation',
  node_attempt_id: 'Node attempt',
  stop_event_id: 'Stop',
  node_instance_id: 'Node instance',
  action_span_id: 'Action span',
  intervention_session_id: 'Intervention',
  rule_id: 'Rule',
  incident_id: 'Incident',
  condition_id: 'Condition',
};

const NUMBERED_HISTORY_IDS: ReadonlySet<string> = new Set(
  ['program_run_id', 'operation_id', 'node_attempt_id', 'stop_event_id'],
);

/** The correlation filter each remaining id sets. */
const CORRELATION_ID_FILTERS = {
  stop_event_id: 'stopEventId',
  node_instance_id: 'nodeInstanceId',
  action_span_id: 'actionSpanId',
  intervention_session_id: 'interventionSessionId',
  rule_id: 'ruleId',
  incident_id: 'incidentId',
  condition_id: 'conditionId',
} as const;

export interface HistoryIdReference {
  key: HistoryIdKey;
  value: string;
}

function historyIdText(key: string, value: unknown): string | null {
  if (!Object.hasOwn(HISTORY_ID_LABELS, key)) return null;
  if (NUMBERED_HISTORY_IDS.has(key)) {
    return Number.isSafeInteger(value) && (value as number) > 0 ? String(value) : null;
  }
  if (key === 'application_start_id') return isApplicationStartId(value) ? value : null;
  return typeof value === 'string' && value !== '' && value.length <= 1024 ? value : null;
}

/** Every distinct filterable id anywhere in an event payload, in payload order. */
export function historyIdReferences(payload: unknown): HistoryIdReference[] {
  const found = new Map<string, HistoryIdReference>();
  const visit = (value: unknown) => {
    if (value === null || typeof value !== 'object') return;
    if (Array.isArray(value)) {
      value.forEach(visit);
      return;
    }
    for (const [key, item] of Object.entries(value)) {
      const text = historyIdText(key, item);
      if (text === null) visit(item);
      else found.set(`${key}\n${text}`, { key: key as HistoryIdKey, value: text });
    }
  };
  visit(payload);
  return [...found.values()];
}

/**
 * The selected event as the backend recorded it, for a developer: the detail's
 * event in its wire field names, with the row's sequence, start and recorded UTC.
 */
export function historyRawEvent(
  detail: HistorianDetail,
  row: ExecutionHistoryEventView | undefined,
): Record<string, unknown> {
  const { event } = detail;
  return {
    sequence: detail.sequence,
    ...(row?.applicationStartId === undefined ? {} : { application_start_id: row.applicationStartId }),
    ...(row?.timestampUtcNs == null ? {} : { occurred_at_utc_ns: row.timestampUtcNs }),
    ...(row?.clockOwner == null ? {} : { clock_owner: row.clockOwner }),
    event: {
      schema_version: event.schemaVersion,
      event_id: event.eventId,
      component: event.component,
      event_type: event.eventType,
      severity: event.severity,
      occurred_at_ns: event.occurredAtNs,
      occurred_at_wall: event.occurredAtWall,
      payload: event.payload,
    },
  };
}

export interface HistoryMark { applicationStartId: string; lastSequence: number }
type FollowRead = (query: HistorianListQuery, mark: HistoryMark, signal: AbortSignal) => Promise<void>;

// Coalesce commits during a read. Only a new filter or leaving Follow cancels a read.
export function useHistoryFollow(
  query: HistorianListQuery | null, mark?: HistoryMark | null, read?: FollowRead,
): void {
  const latest = useRef({ query, mark, read });
  const wake = useRef<() => void>(() => {});
  const filter = JSON.stringify(query);
  useEffect(() => { latest.current = { query, mark, read }; });
  useEffect(() => {
    if (!latest.current.query) return;
    const controller = new AbortController();
    const { signal } = controller;
    let busy = false;
    let seen: HistoryMark | undefined;
    const drain = async () => {
      if (busy) return;
      busy = true;
      try {
        while (!signal.aborted && !document.hidden) {
          const next = latest.current;
          if (!next.mark || !next.query || !next.read ||
              (seen?.applicationStartId === next.mark.applicationStartId &&
               seen.lastSequence >= next.mark.lastSequence)) break;
          seen = next.mark;
          await next.read(next.query, seen, signal);
        }
      } finally {
        busy = false;
      }
    };
    wake.current = () => { void drain(); };
    document.addEventListener('visibilitychange', wake.current);
    wake.current();
    return () => {
      controller.abort();
      document.removeEventListener('visibilitychange', wake.current);
      wake.current = () => {};
    };
  }, [filter]);
  useEffect(() => { wake.current(); }, [mark?.applicationStartId, mark?.lastSequence]);
}

/**
 * A run's rows in recorded-time order (sequence order is ingest order, and a
 * runner's batched records arrive late), each with the time since the row
 * before it. Rows without a recorded UTC time keep their place at the end.
 */
export function historyTimeline(
  events: readonly ExecutionHistoryEventView[],
): { event: ExecutionHistoryEventView; sincePreviousMs: number | null }[] {
  const timed = events.filter((event) => event.timestampUtcNs != null)
    .map((event) => ({ event, utcNs: BigInt(event.timestampUtcNs as string) }))
    .sort((left, right) => (left.utcNs < right.utcNs ? -1 : left.utcNs > right.utcNs ? 1
      : (left.event.sequence ?? 0) - (right.event.sequence ?? 0)));
  return [
    ...timed.map(({ event, utcNs }, index) => ({
      event,
      sincePreviousMs: index === 0 ? null : Number((utcNs - timed[index - 1].utcNs) / 1_000n) / 1_000,
    })),
    ...events.filter((event) => event.timestampUtcNs == null)
      .map((event) => ({ event, sincePreviousMs: null })),
  ];
}

/** The run end a Program run's end event carries, if this is one. */
export function historyRunEnd(payload: Record<string, unknown>, bodyLabel?: CollisionBodyLabel): RunEndPresentation | null {
  if (payload.run_end === undefined || payload.run_end === null) return null;
  return runEndPresentation(parseProgramRunEnd(payload.run_end, 'history.run_end'), bodyLabel);
}

/**
 * The motion a finished motion's blend joined into (its attempt row's
 * `blend_joined_into`), if this is such a row; null when no blend joined.
 */
export function historyBlendJoinedInto(eventType: string, payload: Record<string, unknown>): string | null {
  if (eventType !== 'program_node_attempt_finished') return null;
  const { attempt } = payload;
  if (typeof attempt !== 'object' || attempt === null) return null;
  const into = (attempt as Record<string, unknown>).blend_joined_into;
  return typeof into === 'string' && into !== '' ? into : null;
}

export function historySeverityGroup(
  severity: string | null | undefined,
): Exclude<HistorySeverityFilter, 'all'> {
  const normalized = (severity ?? 'INFO').toUpperCase();
  if (normalized === 'ERROR' || normalized === 'CRITICAL') return 'error';
  if (normalized === 'WARN' || normalized === 'WARNING') return 'warning';
  return 'info';
}

/**
 * A typed run or operation filter: the display form (`3f9a/op7`), the full
 * form (`<16 hex>/op7`) or the bare number. The full form names its own
 * start; the other two name the current start, so a display prefix of
 * another start names nothing. Null for text that names nothing.
 */
function historyIdFilter(
  text: string,
  kind: DisplayIdKind,
  current: ApplicationStartId | null,
): { value: number; applicationStartId: ApplicationStartId } | null {
  const parsed = parseIdFilter(text, kind);
  if (parsed === null) return null;
  if (parsed.applicationStartId !== null) {
    return { value: parsed.value, applicationStartId: parsed.applicationStartId };
  }
  if (current === null
    || (parsed.applicationStartPrefix !== null && !current.startsWith(parsed.applicationStartPrefix))) return null;
  return { value: parsed.value, applicationStartId: current };
}

/**
 * The start selector's entries: the current start first, then the earlier
 * starts that have History rows, newest first (as discovery lists them).
 * An earlier start is labelled with the local time of its last event
 * once that row is loaded (`lastEventUtcNs`), else with its 4-hex prefix.
 */
export function historyStartOptions(
  current: ApplicationStartId | null,
  discovered: readonly string[],
  lastEventUtcNs: Readonly<Record<string, string | null>> = {},
): { value: ApplicationStartId | ''; label: string; title?: string }[] {
  const earlier = discovered.filter((start) => start !== current);
  return [
    { value: '', label: 'Current start', title: current ?? undefined },
    ...earlier.map((start, index) => {
      const last = lastEventUtcNs[start];
      const label = last == null
        ? `Earlier start ${start.slice(0, 4)}`
        : `Earlier start, last event ${historyLocalText(last)}`;
      return { value: start, label: `${label}${index === 0 ? ' (previous start)' : ''}`, title: start };
    }),
  ];
}

/** The backend query, or null when a run or operation filter names nothing. */
export function historyFilterQuery(options: {
  severity: HistorySeverityFilter;
  alarmView: HistoryAlarmFilter;
  timeWindow: 'all' | 'minute' | 'five_minutes' | 'hour';
  component: string;
  eventType: string;
  search: string;
  programRunId: string;
  operationId: string;
  /** A node attempt number; it names an attempt of the selected (else the current) start. */
  nodeAttemptId?: string;
  /** The current start, for the display form and the bare number. */
  applicationStartId: ApplicationStartId | null;
  /** The start chosen in the start selector; null is the current start. */
  startFilter?: ApplicationStartId | null;
  correlations?: Partial<HistorianListQuery>;
}): HistorianListQuery | null {
  const startFilter = options.startFilter ?? null;
  const base = startFilter ?? options.applicationStartId;
  const run = options.programRunId.trim() === ''
    ? undefined : historyIdFilter(options.programRunId, 'run', base);
  const operation = options.operationId.trim() === ''
    ? undefined : historyIdFilter(options.operationId, 'op', base);
  const attemptText = (options.nodeAttemptId ?? '').trim();
  const attempt = attemptText === '' ? undefined
    : /^[1-9]\d{0,15}$/.test(attemptText) && Number.isSafeInteger(Number(attemptText)) ? Number(attemptText) : null;
  if (run === null || operation === null || attempt === null
    || (run !== undefined && operation !== undefined
      && run.applicationStartId !== operation.applicationStartId)
    || (startFilter !== null && (run ?? operation) !== undefined
      && (run ?? operation)!.applicationStartId !== startFilter)) return null;
  return {
    ...options.correlations,
    limit: HISTORIAN_PAGE_LIMIT,
    recentSeconds: { all: undefined, minute: 60, five_minutes: 300, hour: 3600 }[options.timeWindow],
    severities: { all: undefined, info: ['INFO', 'DEBUG'], warning: ['WARN'], error: ['ERROR', 'CRITICAL'] }[options.severity],
    alarmPhase: { all: undefined, lifecycle: 'all', activation: 'activated', return: 'returned', acknowledgement: 'acknowledged', raw: 'raw' }[options.alarmView] as HistorianListQuery['alarmPhase'],
    components: options.component.trim() ? [options.component.trim()] : undefined,
    eventTypes: options.eventType.trim() ? [options.eventType.trim()] : undefined,
    programRunId: run?.value,
    operationId: operation?.value,
    nodeAttemptId: attempt,
    applicationStartId: (run ?? operation)?.applicationStartId ?? startFilter ?? undefined,
    search: options.search.trim() || undefined,
  };
}

function eventTime(event: ExecutionHistoryEventView): string {
  if (event.timestampUtcNs != null) return historyLocalText(event.timestampUtcNs);
  return event.clockOwner
    ? `UTC unavailable · ${event.clockOwner}: ${event.timestampNs} ns`
    : 'Recorded UTC unavailable';
}

/** The row time's tooltip: the full UTC time and the original recorded wall time. */
function eventTimeTitle(event: ExecutionHistoryEventView): string | undefined {
  const lines = [
    event.timestampUtcNs == null ? null : historyUtcText(event.timestampUtcNs),
    event.timestamp ? `Original recorded wall time: ${event.timestamp}` : null,
  ].filter((line) => line !== null);
  return lines.length === 0 ? undefined : lines.join('\n');
}

/** A retention coverage bound: local time, UTC in the tooltip. */
function CoverageTime({ utcNs }: { utcNs: string | null }) {
  return utcNs === null
    ? <>unavailable</>
    : <time title={historyUtcText(utcNs)}>{historyLocalText(utcNs)}</time>;
}

interface ExecutionHistoryPanelProps {
  open: boolean;
  onClose: () => void;
  events: ExecutionHistoryEventView[];
  eyebrow?: string;
  loading?: boolean;
  error?: string | null;
  retention?: HistorianRetention | null;
  currentProgramRunId?: number | null;
  /** The current application-start id (`A`); run and operation filters need it. */
  applicationStartId?: ApplicationStartId | null;
  embedded?: boolean;
  onReload?: (query: HistorianListQuery) => void;
  historyMark?: HistoryMark | null;
  gapOldest?: number | null;
  onFollow?: FollowRead;
  /** The Program run the shown page is filtered to, if one: the page also shows as its timeline. */
  timelineRunId?: number | null;
  onLoadOlder?: () => void;
  onLoadNewer?: () => void;
  hasOlder?: boolean;
  hasNewer?: boolean;
  selectedDetail?: HistorianDetail | null;
  detailLoading?: boolean;
  detailError?: string | null;
  onShowPose?: () => void;
  onSelectEvent?: (event: ExecutionHistoryEventView) => void;
  /**
   * The run or operation filter the panel starts with (a Recent notice's
   * "see History"); its page is read once when shown. Remount to apply another.
   */
  preset?: NoticeHistoryRef;
}

/** A mark's reason: 1..256 UTF-8 bytes (the host's bound). */
export function signalMarkReasonValid(reason: string): boolean {
  const bytes = new TextEncoder().encode(reason).length;
  return bytes >= 1 && bytes <= 256;
}

/**
 * Only a bounded, already-filtered backend page is rendered. Filters never
 * scan the browser's current page or turn unrelated owner clocks into UTC.
 */
export function ExecutionHistoryPanel({
  open,
  onClose,
  events,
  eyebrow = 'Authoritative event projection',
  loading = false,
  error = null,
  retention = null,
  currentProgramRunId,
  applicationStartId = null,
  embedded = false,
  onReload,
  onFollow,
  historyMark,
  gapOldest,
  timelineRunId = null,
  onLoadOlder,
  onLoadNewer,
  hasOlder = false,
  hasNewer = false,
  selectedDetail = null,
  detailLoading = false,
  detailError = null,
  onSelectEvent,
  onShowPose,
  preset,
}: ExecutionHistoryPanelProps) {
  const bodyLabel = useContext(CollisionBodyLabelContext);
  const [severity, setSeverity] = useState<HistorySeverityFilter>('all');
  const [alarmView, setAlarmView] = useState<HistoryAlarmFilter>('all');
  const [search, setSearch] = useState('');
  const [timeWindow, setTimeWindow] = useState<'all' | 'minute' | 'five_minutes' | 'hour'>('all');
  const [component, setComponent] = useState('');
  const [eventType, setEventType] = useState('');
  const [programRunId, setProgramRunId] = useState(preset?.programRunId === undefined ? '' : String(preset.programRunId));
  const [operationId, setOperationId] = useState(preset?.operationId === undefined ? '' : String(preset.operationId));
  const [nodeAttemptId, setNodeAttemptId] = useState('');
  const [follow, setFollow] = useState(false);
  const [copied, setCopied] = useState<{ sequence: number; ok: boolean } | null>(null);
  const [currentOnly, setCurrentOnly] = useState(false);
  const [correlations, setCorrelations] = useState<Partial<HistorianListQuery>>(
    preset?.errorReference === undefined ? {} : { errorReference: preset.errorReference });
  const [startFilter, setStartFilter] = useState<ApplicationStartId | null>(null);
  const [earlierStarts, setEarlierStarts] = useState<string[]>([]);
  const [startsError, setStartsError] = useState<string | null>(null);
  const [markReason, setMarkReason] = useState('');
  const [markState, setMarkState] = useState<{ sending: boolean; done: boolean; error: string | null }>(
    { sending: false, done: false, error: null },
  );
  const [lastEventUtcNs, setLastEventUtcNs] = useState<Record<string, string | null>>({});
  // The starts with History rows, one bounded page, read when the page opens;
  // then each listed start's last event (one row), one query at a time. A
  // failed label read leaves that start's fallback label.
  useEffect(() => {
    if (!open) return undefined;
    const request = new AbortController();
    void (async () => {
      let starts: string[];
      try {
        starts = (await api.history.discovery('application_start_id', '', request.signal)).values;
      } catch (reason) {
        if (!request.signal.aborted) setStartsError(reason instanceof Error ? reason.message : String(reason));
        return;
      }
      if (request.signal.aborted) return;
      setEarlierStarts(starts);
      setStartsError(null);
      for (const start of starts) {
        if (start === applicationStartId) continue;
        try {
          const page = await api.history.list({ applicationStartId: start, limit: 1 }, request.signal);
          if (request.signal.aborted) return;
          const last = page.events[0]?.event.occurredAtUtcNs ?? null;
          setLastEventUtcNs((known) => ({ ...known, [start]: last }));
        } catch {
          if (request.signal.aborted) return;
        }
      }
    })();
    return () => request.abort();
  }, [open, applicationStartId]);
  const query = historyFilterQuery({
    severity, alarmView, timeWindow, component, eventType, search, operationId, nodeAttemptId,
    programRunId: currentOnly && currentProgramRunId ? String(currentProgramRunId) : programRunId,
    applicationStartId,
    startFilter,
    correlations,
  });
  const validSearch = search.trim() === '' || Array.from(search.trim()).length >= 3;
  // The start a run or operation filter names, else the current start: run
  // numbers, the run list and rows are read against it.
  const selectedStart = query?.applicationStartId ?? applicationStartId;
  useHistoryFollow(open && follow && !loading && validSearch ? query : null, historyMark, onFollow);
  const presetRead = useRef(preset === undefined);
  useEffect(() => {
    if (!open || presetRead.current || query === null) return;
    presetRead.current = true;
    onReload?.(query);
  });
  if (!open) return null;
  const selectedRow = selectedDetail === null ? undefined
    : events.find((event) => event.sequence === selectedDetail.sequence);
  const moveLines = selectedDetail ? failedMoveLines(selectedDetail.event) : [];
  const recordedEvent = selectedDetail === null ? ''
    : JSON.stringify(historyRawEvent(selectedDetail, selectedRow), null, 2);
  // An id of the selected row sets its filter, under the row's own start.
  const applyReference = ({ key, value }: HistoryIdReference) => {
    const rowStart = selectedRow?.applicationStartId ?? selectedStart;
    const otherStart = rowStart !== null && rowStart !== applicationStartId ? rowStart : null;
    const numbered = (kind: DisplayIdKind) => (
      otherStart === null ? value : fullId(otherStart, kind, Number(value)));
    if (key === 'application_start_id') {
      setStartFilter(value === applicationStartId ? null : value);
      return;
    }
    setStartFilter(otherStart);
    if (key === 'program_run_id') {
      setCurrentOnly(false);
      setProgramRunId(numbered('run'));
    } else if (key === 'operation_id') setOperationId(numbered('op'));
    else if (key === 'node_attempt_id') setNodeAttemptId(value);
    else {
      setCorrelations({
        ...correlations,
        [CORRELATION_ID_FILTERS[key]]: key === 'stop_event_id' ? numbered('stop') : value,
      });
    }
  };

  // One operator mark: the host takes it and the signal recording follows.
  const sendMark = () => {
    if (!signalMarkReasonValid(markReason) || markState.sending) return;
    setMarkState({ sending: true, done: false, error: null });
    api.execution.markSignalRecording(markReason).then(
      () => { setMarkReason(''); setMarkState({ sending: false, done: true, error: null }); },
      (reason: unknown) => setMarkState({
        sending: false, done: false, error: reason instanceof Error ? reason.message : String(reason),
      }),
    );
  };

  return (
    <section
      className={`history-panel${embedded ? ' history-panel-embedded' : ''}`}
      aria-labelledby="history-title"
    >
      <header>
        <div>
          <p className="eyebrow">{eyebrow}</p>
          <h2 id="history-title">Runtime history</h2>
        </div>
        <div className="button-row">
          {onFollow && (
            <label className="history-follow-toggle" title="Append new records when History changes.">
              <input type="checkbox" aria-label="Follow" checked={follow} onChange={(event) => setFollow(event.target.checked)} />
              Follow
            </label>
          )}
          <input
            aria-label="Mark reason"
            placeholder="Mark reason"
            value={markReason}
            onChange={(event) => { setMarkReason(event.target.value); setMarkState({ sending: false, done: false, error: null }); }}
          />
          <button
            type="button"
            title="Start a signal recording now, with this reason."
            disabled={markState.sending || !signalMarkReasonValid(markReason)}
            onClick={sendMark}
          >Mark</button>
          {markState.done && <span role="status">Marked</span>}
          {onReload && <button type="button" disabled={loading || !validSearch || query === null} onClick={() => { if (query !== null) onReload(query); }}>Refresh</button>}
          {!embedded && <button type="button" onClick={onClose}>Close</button>}
        </div>
      </header>
      <div className="history-filters">
        <label>
          <span>Time</span>
          <select
            value={timeWindow}
            onChange={(event) => setTimeWindow(event.target.value as typeof timeWindow)}
          >
            <option value="all">All retained time</option>
            <option value="minute">Latest minute</option>
            <option value="five_minutes">Latest 5 minutes</option>
            <option value="hour">Latest hour</option>
          </select>
        </label>
        <label>
          <span>Start</span>
          <select
            value={startFilter ?? ''}
            title={startFilter ?? applicationStartId ?? undefined}
            onChange={(event) => setStartFilter(event.target.value === '' ? null : event.target.value)}
          >
            {historyStartOptions(applicationStartId, earlierStarts, lastEventUtcNs).map((option) => (
              <option key={option.value} value={option.value} title={option.title}>{option.label}</option>
            ))}
          </select>
        </label>
        <label>
          <span>Severity</span>
          <select
            value={severity}
            onChange={(event) => setSeverity(event.target.value as HistorySeverityFilter)}
          >
            <option value="all">All</option>
            <option value="info">Info</option>
            <option value="warning">Warnings</option>
            <option value="error">Errors</option>
          </select>
        </label>
        <label>
          <span>Component</span>
          <input
            value={component}
            onChange={(event) => setComponent(event.target.value)}
            placeholder="manyforge.runtime"
          />
        </label>
        <label>
          <span>Event type</span>
          <input
            value={eventType}
            onChange={(event) => setEventType(event.target.value)}
            placeholder="operation_completed"
          />
        </label>
        <label>
          <span>Program run</span>
          <input
            value={programRunId}
            disabled={currentOnly && Boolean(currentProgramRunId)}
            onChange={(event) => setProgramRunId(event.target.value)}
            placeholder="Run number"
          />
        </label>
        <label>
          <span>Operation</span>
          <input
            value={operationId}
            onChange={(event) => setOperationId(event.target.value)}
            placeholder="Operation number"
          />
        </label>
        <label>
          <span>Node attempt</span>
          <input
            value={nodeAttemptId}
            onChange={(event) => setNodeAttemptId(event.target.value)}
            placeholder="Attempt number"
          />
        </label>
        <label>
          <span>Alarm events</span>
          <select
            value={alarmView}
            onChange={(event) => setAlarmView(event.target.value as HistoryAlarmFilter)}
          >
            <option value="all">All events</option>
            <option value="lifecycle">Alarm lifecycle</option>
            <option value="activation">Activations</option>
            <option value="return">Returns</option>
            <option value="acknowledgement">Acknowledgements</option>
            <option value="raw">Non-alarm events</option>
          </select>
        </label>
        <label>
          <span>Search</span>
          <input value={search} maxLength={256} placeholder="At least 3 characters" onChange={(event) => setSearch(event.target.value)} />
        </label>
        <label className="history-current-toggle">
          <input
            type="checkbox"
            checked={currentOnly}
            disabled={!currentProgramRunId}
            onChange={(event) => setCurrentOnly(event.target.checked)}
          />
          Current Program run
        </label>
        {onReload && (
          <button type="button" disabled={loading || !validSearch || query === null} onClick={() => { if (query !== null) onReload(query); }}>Apply filters</button>
        )}
      </div>
      <HistoryDiscovery key={selectedStart ?? ''} applicationStartId={selectedStart} onSelect={(kind, value) => {
        if (kind === 'program_run_id') {
          setCurrentOnly(false);
          setProgramRunId(selectedStart !== null && selectedStart !== (startFilter ?? applicationStartId)
            ? fullId(selectedStart, 'run', Number(value)) : value);
        }
        else if (kind === 'component') setComponent(value);
        else if (kind === 'event_type') setEventType(value);
        else setCorrelations({ ...correlations, channel: value });
      }} />
      {markState.error && <p role="alert" className="error-state notice severity-error">{markState.error}</p>}
      {startsError && <p role="alert" className="error-state notice severity-error">{startsError}</p>}
      {validSearch && query !== null && <p>
        <a href={api.history.exportUrl(query)} download="manyforge-debug.json">Export filtered diagnostic bundle</a>
        {' · '}<a href={api.history.exportUrl(query, true)} download="manyforge-trace.json">Normalized trace</a>
        {' '}<span className="muted">Up to 256 retained events; coverage and continuation are included.</span>
      </p>}
      <details className="history-correlation-filters">
        <summary>Exact causal references</summary>
        <div className="history-filters">
          {([
            ['channel', 'Exact component / channel'], ['errorReference', 'Error reference'],
            ['actionSpanId', 'Action span'], ['nodeInstanceId', 'Node instance'], ['stopEventId', 'Stop'],
            ['interventionSessionId', 'Intervention'], ['ruleId', 'Rule'],
            ['incidentId', 'Incident'], ['conditionId', 'Condition'],
          ] as const).map(([key, label]) => (
            <label key={key}><span>{label}</span>
              <input value={correlations[key] ?? ''} maxLength={1024}
                onChange={(event) => setCorrelations({ ...correlations, [key]: event.target.value.trim() || undefined })} />
            </label>
          ))}
        </div>
      </details>
      {retention && <details className="history-retention">
        <summary>Retention and recorded-time coverage</summary>
        <p className="muted">Bounded local history, not a permanent archive. Important events, routine progress and Program node attempts have independent limits. Export evidence before it is pruned.</p>
        {!retention.priorPruningKnown && <p className="muted">Legacy history did not retain pruning counts; coverage before this migration is unknown.</p>}
        {retention.olderHistoryFiles.map((file) => <p key={file.fileName} className="muted">
          Earlier history{file.format === null ? '' : ` (format ${file.format})`} is in <code>{file.fileName}</code> and is not shown here.
        </p>)}
        {retention.partitions.map((part) => <p key={part.partition}>
          <strong>{part.partition}</strong>: {part.retainedCount} retained; {part.prunedCount} pruned{part.lossCounterSaturated ? ' (at least)' : ''}.
          {' '}Recorded: <CoverageTime utcNs={part.firstRecordedUtcNs} />
          {' → '}<CoverageTime utcNs={part.lastRecordedUtcNs} />.
          {' '}{part.unknownTimeCount} unknown times; {part.regressedTimeCount} clock regressions.
        </p>)}
        <p>
          <strong>failure captures</strong>: {retention.captures.liveCount} of {retention.captures.liveCaptureLimit} retained
          {' '}protecting {retention.captures.protectedCount} events ({retention.captures.protectedBytes} of {retention.captures.protectedByteLimit} bytes);
          {' '}{retention.captures.retiredCount} retired, releasing {retention.captures.releasedRows} events to ordinary pruning.
        </p>
      </details>}
      <div className="history-events">
        {loading && <p className="muted">Loading history…</p>}
        {gapOldest != null && (
          <p role="status" className="notice severity-warning">
            Some history expired before it could be read. The oldest retained sequence is {gapOldest}.
          </p>
        )}
        {error && <p className="error-state notice severity-error" role="alert">{error}</p>}
        {!loading && !error && events.length === 0 && (
          <p className="muted">
            {hasOlder
              ? 'No events matched in this part of the history. Use Older to continue.'
              : 'No events match these filters.'}
          </p>
        )}
        {timelineRunId !== null && events.length > 0 && (
          <details className="history-timeline">
            <summary>Run {timelineRunId} timeline · this page, oldest first</summary>
            <ol>
              {historyTimeline(events.slice(0, MAXIMUM_MOUNTED_HISTORY_ROWS)).map(({ event, sincePreviousMs }) => (
                <li key={event.id} className={`severity-${historySeverityGroup(event.severity)}`}>
                  <time title={event.timestampUtcNs == null ? undefined : historyUtcText(event.timestampUtcNs)}>
                    {event.timestampUtcNs == null ? 'time unknown' : historyLocalText(event.timestampUtcNs).slice(11)}
                  </time>
                  <small title="Time since the row before">{sincePreviousMs === null ? '' : `+${(sincePreviousMs / 1000).toFixed(3)} s`}</small>
                  <small>{event.type.replaceAll('_', ' ')}</small>
                  <span>{event.message || event.type}</span>
                </li>
              ))}
            </ol>
          </details>
        )}
        {events.slice(0, MAXIMUM_MOUNTED_HISTORY_ROWS).map((event) => (
          <button
            type="button"
            key={event.id}
            disabled={loading}
            className={`history-event severity-${historySeverityGroup(event.severity)}${
              event.sequence !== undefined
                && selectedDetail !== null
                && selectedDetail.sequence === event.sequence ? ' selected' : ''
            }`}
            onClick={() => onSelectEvent?.(event)}
          >
            <header>
              <strong>{event.message || event.type}</strong>
              <time title={eventTimeTitle(event)}>{eventTime(event)}{event.wallClockRegressed ? ' · clock moved backward' : ''}</time>
            </header>
            <small>
              {event.channel} · {event.type}
              {event.applicationStartId !== undefined && event.applicationStartId !== selectedStart
                && <> · start {event.applicationStartId.slice(0, 4)}</>}
            </small>
          </button>
        ))}
        {(hasNewer || hasOlder) && (
          <nav className="history-page-navigation" aria-label="History pages">
            <button
              type="button"
              disabled={loading || !hasNewer}
              onClick={onLoadNewer}
            >Newer</button>
            <button
              type="button"
              disabled={loading || !hasOlder}
              onClick={() => {
                // An older page is not the newest one: reading it ends Follow.
                setFollow(false);
                onLoadOlder?.();
              }}
            >Older</button>
          </nav>
        )}
      </div>
      {(detailLoading || detailError !== null || selectedDetail !== null) && (
        <section className="history-detail" aria-label="Selected history event detail">
          {detailLoading && <p className="muted">Loading exact event detail…</p>}
          {detailError && <p className="error-state notice severity-error" role="alert">{detailError}</p>}
          {selectedDetail && (
            <>
              <header>
                <strong>{selectedDetail.event.eventType.replaceAll('_', ' ')}</strong>
                <span className="button-row">
                  <code>sequence {selectedDetail.sequence}</code>
                  <button
                    type="button"
                    title="Copy the whole recorded event, with its ids, as JSON."
                    onClick={() => setCopied({
                      sequence: selectedDetail.sequence,
                      ok: copyToClipboard(recordedEvent),
                    })}
                  >{copied?.sequence !== selectedDetail.sequence ? 'Copy' : copied.ok ? 'Copied' : 'Copy failed'}</button>
                </span>
              </header>
              {typeof selectedDetail.event.payload.code === 'string'
                && <p><strong>{codedErrorText({ code: selectedDetail.event.payload.code })}</strong></p>}
              {moveLines.length > 0 && onShowPose && (
                <button type="button" disabled={detailLoading} onClick={onShowPose}>Show pose</button>
              )}
              {moveLines.map((line, index) => <p key={index}>{line}</p>)}
              <HistoryRunEnd payload={selectedDetail.event.payload} />
              {historyRecordLines(selectedDetail.event, bodyLabel).map((line, index) => <p role="status" key={index}>{line}</p>)}
              <HistoryBlendJoined event={selectedDetail.event} />
              <HistoryStopDeviations event={selectedDetail.event} />
              <HistoryErrorCut payload={selectedDetail.event.payload} />
              <HistoryNodeCounts event={selectedDetail.event} />
              <HistoryReferences payload={selectedDetail.event.payload} onUse={applyReference} />
              <div className="history-detail-sections" key={selectedDetail.sequence}>
                <details open={moveLines.length === 0}>
                  <summary>Recorded event</summary>
                  <pre>{recordedEvent}</pre>
                </details>
                {Object.entries(selectedDetail.sections).map(([name, section]) => (
                  <details key={name} open={moveLines.length === 0 && section.available}>
                    <summary>{name.replaceAll(/([A-Z])/g, ' $1')}</summary>
                    {section.available
                      ? <pre>{JSON.stringify(section.value, null, 2)}</pre>
                      : <p className="muted">{section.reason}</p>}
                  </details>
                ))}
              </div>
            </>
          )}
        </section>
      )}
    </section>
  );
}

function HistoryReferences({ payload, onUse }: {
  payload: Record<string, unknown>;
  onUse: (reference: HistoryIdReference) => void;
}) {
  const references = historyIdReferences(payload);
  if (references.length === 0) return null;
  return (
    <p className="history-detail-references">
      <span className="muted">Set filter:</span>
      {references.map((reference) => {
        const label = HISTORY_ID_LABELS[reference.key];
        return (
          <button
            type="button"
            className="text-button"
            key={`${reference.key}\n${reference.value}`}
            title={`Set the ${label} filter to ${reference.value}; Apply filters reads it.`}
            onClick={() => onUse(reference)}
          >{label} {reference.key === 'application_start_id' ? reference.value.slice(0, 4) : reference.value}</button>
        );
      })}
    </p>
  );
}

/** OD-455, OD-673: a count row shows its counted nodes as a table (number, first and last time). */
function HistoryNodeCounts({ event }: { event: HistorianEvent }) {
  if (event.eventType !== 'program_node_counts') return null;
  let counts: ProgramNodeCounts;
  try {
    counts = parseProgramNodeCounts(event.payload, 'history.payload');
  } catch (reason) {
    return <p className="error-state notice severity-error" role="alert">{reason instanceof Error ? reason.message : String(reason)}</p>;
  }
  return <NodeCountsTable counts={counts} />;
}

/** OD-498 (e): a recorded error whose text History marked `truncated`. */
function HistoryErrorCut({ payload }: { payload: Record<string, unknown> }) {
  const { error } = payload;
  if (typeof error !== 'object' || error === null || (error as Record<string, unknown>).truncated !== true) return null;
  return <p className="muted">Error text <ErrorCutHint /></p>;
}

function HistoryBlendJoined({ event }: { event: HistorianEvent }) {
  const into = historyBlendJoinedInto(event.eventType, event.payload);
  if (into === null) return null;
  return <p role="status">Blended into <code>{into}</code></p>;
}

const STOP_STAGE_LABELS: Record<string, string> = {
  nominal: 'Gentle stop',
  controlled_fallback: 'Fallback stop',
  software_hard: 'Hard stop',
  safety_system_request: 'Safety system stop',
};

const STOP_MODE_LABELS: Record<string, string> = {
  soft_on_path: 'soft stop on the path',
  spring_back_hold: 'spring back and hold',
  spring_back_fast: 'fast spring back',
  hard_deceleration: 'hard stop',
};

const HARD_STOP_LEVEL_LABELS: Record<string, string> = {
  goal_already_terminal: 'the motion had already ended',
  controlled_hard_stop: 'the controlled brake was used',
  jtc_cancel_decelerate_on_cancel: "the controller's own cancel was used",
};

const memberRecord = (value: unknown): Record<string, unknown> => (
  typeof value === 'object' && value !== null && !Array.isArray(value) ? value as Record<string, unknown> : {});
const memberRecords = (value: unknown): Record<string, unknown>[] => (
  Array.isArray(value) ? value.map(memberRecord) : []);
const labelled = (labels: Record<string, string>, token: unknown): string => (
  labels[String(token)] ?? humanizeReasonCode(String(token)));

/** Why a completed Stop ran differently than asked: one line per deviation, none when it ran as asked. */
export function historyStopDeviations(eventType: string, payload: Record<string, unknown>): string[] {
  if (eventType !== 'stop_event_completed') return [];
  const covered = memberRecords(memberRecord(payload.journal_payload).covered);
  return covered.flatMap((entry) => {
    const deviation = memberRecord(entry.deviation);
    const lines = memberRecords(deviation.failed_stages).map((failed) => (
      `${labelled(STOP_STAGE_LABELS, failed.stage_kind)} not carried out: ${
        structuredErrorText(typedErrorDisplay(parseTypedError(failed.error, 'history.failed_stage.error'), null))}`));
    const refused = memberRecords(deviation.refused_modes);
    if (refused.length > 0) {
      const modes = refused.map(({ mode, reason }) => `${labelled(STOP_MODE_LABELS, mode)}${
        typeof reason === 'string' ? ` (${codedErrorText({ code: reason, message: humanizeReasonCode(reason) })})` : ''}`);
      lines.push(`Stopped with ${labelled(STOP_MODE_LABELS, deviation.executed_mode)} instead of ${modes.join(', then ')}`);
    }
    if (typeof deviation.hard_stop_fallback_reason === 'string') {
      lines.push(`Hard stop brake not used, ${labelled(HARD_STOP_LEVEL_LABELS, deviation.hard_stop_level)}: ${
        codedErrorText({
          code: deviation.hard_stop_fallback_reason, message: humanizeReasonCode(deviation.hard_stop_fallback_reason),
        })}`);
    }
    if (deviation.monitoring_lost !== undefined) {
      lines.push(`Collision checks lost while stopping, the rest of the Stop ran without them: ${structuredErrorText(
        typedErrorDisplay(parseTypedError(deviation.monitoring_lost, 'history.monitoring_lost'), null))}`);
    }
    if (entry.stop_path_collision === true) lines.push('Collision reported while stopping');
    return covered.length > 1 ? lines.map((line) => `Operation ${String(entry.operation_id)}: ${line}`) : lines;
  });
}

function HistoryStopDeviations({ event }: { event: HistorianEvent }) {
  let lines: string[];
  try {
    lines = historyStopDeviations(event.eventType, event.payload);
  } catch (reason) {
    return <p className="error-state notice severity-error" role="alert">{reason instanceof Error ? reason.message : String(reason)}</p>;
  }
  return <>{lines.map((line, index) => <p role="status" key={index}>{line}</p>)}</>;
}

function HistoryRunEnd({ payload }: { payload: Record<string, unknown> }) {
  const end = historyRunEnd(payload, useContext(CollisionBodyLabelContext));
  if (end === null) return null;
  return <p className={`run-end tone-${end.tone}`} role="status"><strong>{end.label}</strong> · {end.text}</p>;
}
