import { useContext, useEffect, useMemo, useRef, useState, useSyncExternalStore } from 'react';
import { api, apiErrorCode, HISTORIAN_PAGE_LIMIT } from '../api/client';
import type { HistorianListQuery } from '../api/client';
import { useShellHeadlessState } from '../hooks/useHeadlessState';
import type {
  ControlClientIncidentKind,
  HeadlessStateResult,
  HeadlessStateSource,
} from '../hooks/useHeadlessState';
import type {
  AlarmPriority,
  HistorianStoredEvent,
  HistorianDetail,
  HistorianRetention,
  AlarmMembership,
  OperatorAlarmRecord,
  OperatorAlarmSnapshot,
} from '../types/headless';
import {
  acknowledgementFence,
  acknowledgementFenceMatches,
} from '../utils/alarmFences';
import type { AlarmAcknowledgementFence } from '../utils/alarmFences';
import { CollisionBodyLabelContext, type CollisionBodyLabel } from '../state/collisionBodyLabels';
import { OperatorAlarmPanel, operatorAlarmCause } from './OperatorAlarmPanel';
import type { OperatorAlarmView } from './OperatorAlarmPanel';
import { HistoryPoseContext } from './HistoryPose';
import { ExecutionHistoryPanel } from './ExecutionHistoryPanel';
import type {
  ExecutionHistoryEventView,
  HistoryAlarmPhase,
  HistoryMark,
} from './ExecutionHistoryPanel';
import { FailureCapturePanel } from './FailureCapturePanel';
import { useOperationalErrorMirror } from '../state/operationalErrors';
import {
  alarmActionErrorMessage as actionErrorMessage,
  useExactAlarmAcknowledgement,
} from '../hooks/useExactAlarmAcknowledgement';
import {
  RECENT_NOTICE_LIMIT,
  useRecentNotices,
  type NoticeHistoryRef,
  type RecentNotice,
  type WorkbenchNotice,
} from '../state/workbenchNotices';
import { onOpenHistoryRequest, takeOpenHistoryRequest } from '../state/historyNavigation';
import { localText, utcText } from '../state/componentPresentation';
import { historianEventText } from '../state/structuredError';
import { OverlayPanel } from './OverlayPanel';
import { NoticeActions, NoticeItem, NotificationRail } from './WorkbenchNotifications';


/** The state label: Active or Resolved. */
function lifecycleLabel(alarm: OperatorAlarmRecord): string {
  switch (alarm.lifecycleState) {
    case 'active_unacknowledged':
      return 'Active';
    case 'active_acknowledged':
      return 'Active · Acknowledged';
    case 'returned_unacknowledged':
      return 'Resolved';
    case 'returned_acknowledged':
      return 'Resolved · Acknowledged';
  }
}

/** Colour means severity: red for an error, yellow for a warning. */
function alarmSeverity(priority: AlarmPriority): OperatorAlarmView['severity'] {
  if (priority === 'critical') return 'critical';
  if (priority === 'high') return 'error';
  return 'warning';
}

function isErrorAlarm(alarm: OperatorAlarmRecord): boolean {
  return alarmSeverity(alarm.priority) !== 'warning';
}

export function attentionAlarmsNewestFirst(
  alarms: OperatorAlarmRecord[],
): OperatorAlarmRecord[] {
  return alarms
    .filter((alarm) =>
      alarm.lifecycleState === 'active_unacknowledged'
      || alarm.lifecycleState === 'returned_unacknowledged')
    .sort((left, right) =>
      Number(BigInt(right.activatedAtNs) - BigInt(left.activatedAtNs))
      || left.conditionId.localeCompare(right.conditionId));
}

export function operatorAlarmView(alarm: OperatorAlarmRecord): OperatorAlarmView {
  return {
    conditionId: alarm.conditionId,
    activationId: alarm.activationId,
    recordRevision: alarm.recordRevision,
    definitionId: alarm.definitionId,
    lifecycleLabel: lifecycleLabel(alarm),
    priorityLabel: `${alarm.priority.charAt(0).toUpperCase()}${alarm.priority.slice(1)} priority`,
    severity: alarmSeverity(alarm.priority),
    title: alarm.title,
    message: alarm.message,
    operatorResponse: alarm.operatorResponse,
    details: {
      ...alarm.details,
      alarm_class: alarm.alarmClass,
      occurrence_count: alarm.occurrenceCount,
      consequence: alarm.consequence,
      subject: alarm.subject,
      requires_motion_attention: alarm.requiresMotionAttention,
    },
  };
}

function alarmPhase(eventType: string): HistoryAlarmPhase {
  if (eventType === 'operator_alarm_activated') return 'activation';
  if (eventType === 'operator_alarm_returned') return 'return';
  if (eventType === 'operator_alarm_acknowledged'
    || eventType === 'operator_alarms_acknowledged') return 'acknowledgement';
  return null;
}

export function historianEventView(
  stored: HistorianStoredEvent,
): ExecutionHistoryEventView {
  return {
    id: `${stored.sequence}:${stored.event.eventId}`,
    sequence: stored.sequence,
    timestampNs: stored.event.occurredAtNs,
    timestamp: stored.event.occurredAtWall,
    timestampUtcNs: stored.event.occurredAtUtcNs,
    severity: stored.event.conditionSeverity,
    clockOwner: stored.event.clockOwner,
    wallClockRegressed: stored.event.wallClockRegressed,
    channel: stored.event.component,
    message: stored.event.conditionId === null
      ? historianEventText(stored.event)
      : `${historianEventText(stored.event)}: ${stored.event.conditionId}`,
    type: stored.event.eventType,
    subject: stored.event.subject,
    outcome: stored.event.outcome,
    alarmPhase: alarmPhase(stored.event.eventType),
    programRunId: stored.event.programRunId,
    operationId: stored.event.operationId,
    applicationStartId: stored.applicationStartId,
  };
}

interface HeadlessRuntimeSurfacesProps {
  enabled: boolean;
  headlessStateSource: HeadlessStateSource;
  conditions?: WorkbenchNotice[];
  attentionRequest?: string | null;
  expanded?: boolean;
  onExpandedChange?: (expanded: boolean) => void;
  onClose?: () => void;
}

interface HeadlessRuntimeSurfacesViewProps {
  historyMark?: HistoryMark | null;
  enabled: boolean;
  headlessState: HeadlessStateResult;
  /** Current unresolved error conditions. They have source actions but no
   * acknowledgement or dismissal and stay until their source resolves. */
  conditions?: WorkbenchNotice[];
  attentionRequest?: string | null;
  expanded?: boolean;
  onExpandedChange?: (expanded: boolean) => void;
  onClose?: () => void;
  reportClientIncident?: (
    kind: ControlClientIncidentKind,
    active: boolean,
    reasonCode: string,
  ) => void;
}

interface RuntimeAttentionFence {
  alarmFence: AlarmAcknowledgementFence | null;
}

/**
 * One item per failure: each attention alarm whose definition (or definition
 * and subject) a current notice represents goes inside that notice; the
 * others stand alone.
 */
export function partitionRepresentedAlarms(
  alarms: readonly OperatorAlarmRecord[],
  conditions: readonly WorkbenchNotice[],
): { standalone: OperatorAlarmRecord[]; represented: Map<string, OperatorAlarmRecord[]> } {
  const standalone: OperatorAlarmRecord[] = [];
  const represented = new Map<string, OperatorAlarmRecord[]>();
  for (const alarm of alarms) {
    const notice = conditions.find((condition) => (
      condition.alarmDefinitionIds?.includes(alarm.definitionId) === true
      || condition.alarmSubjects?.some(({ definitionId, subjectId }) => (
        definitionId === alarm.definitionId && subjectId === alarm.subject.subjectId)) === true
    ));
    if (notice === undefined) standalone.push(alarm);
    else represented.set(notice.id, [...(represented.get(notice.id) ?? []), alarm]);
  }
  return { standalone, represented };
}

/**
 * The alarms of the red row: unacknowledged errors, newest first. An error
 * stays red, Active or Resolved, until the operator acknowledges it; then it
 * goes to History. Acknowledgement never gates anything.
 */
export function errorAlarms(
  alarms: OperatorAlarmSnapshot | null | undefined,
): OperatorAlarmRecord[] {
  return attentionAlarmsNewestFirst(alarms?.alarms ?? []).filter(isErrorAlarm);
}

/** What red "Acknowledge all" acknowledges: the red row's alarms, each by its exact revision. */
export function redAcknowledgementMembers(
  alarms: OperatorAlarmSnapshot | null | undefined,
): AlarmMembership[] {
  return errorAlarms(alarms).map(
    ({ conditionId, activationId, recordRevision }) => ({ conditionId, activationId, recordRevision }),
  );
}

/** Unacknowledged warnings (yellow), newest first. */
export function warningAlarms(
  alarms: OperatorAlarmSnapshot | null | undefined,
): OperatorAlarmRecord[] {
  return attentionAlarmsNewestFirst(alarms?.alarms ?? [])
    .filter((alarm) => !isErrorAlarm(alarm));
}

/**
 * The red row's badge: each condition and each blocking alarm once; an alarm
 * a condition represents counts with it.
 */
export function runtimeErrorItemCount(
  alarms: OperatorAlarmSnapshot | null | undefined,
  conditions: readonly WorkbenchNotice[],
): number {
  const { standalone } = partitionRepresentedAlarms(errorAlarms(alarms), conditions);
  return standalone.length + conditions.length;
}

export function runtimeAttentionSummary(
  attentionAlarms: OperatorAlarmRecord[],
  conditions: readonly WorkbenchNotice[] = [],
  bodyLabel?: CollisionBodyLabel,
): string {
  const { standalone: alarms, represented } = partitionRepresentedAlarms(
    attentionAlarms,
    conditions,
  );
  const count = alarms.length + conditions.length;
  if (count === 0) return 'No messages require attention';
  if (count > 1) return `${count} errors require attention · ${
    conditions[0]?.title ?? alarms[0]?.title}`;
  const condition = conditions[0];
  if (condition !== undefined) {
    const alarm = represented.get(condition.id)?.[0];
    if (alarm !== undefined) return `${condition.title} · ${operatorAlarmCause(alarm, bodyLabel)}`;
    return condition.message ? `${condition.title} · ${condition.message}` : condition.title;
  }
  return alarms[0]?.title ?? 'Attention required';
}

export function HeadlessRuntimeSurfacesView({
  enabled,
  headlessState,
  historyMark,
  conditions = [],
  attentionRequest = null,
  expanded = true,
  onExpandedChange,
  onClose,
  reportClientIncident,
}: HeadlessRuntimeSurfacesViewProps) {
  const { snapshot, error, reconnect } = headlessState;
  const {
    busyActivation,
    error: actionError,
    errorCode: actionErrorCode,
    setError: setActionError,
    acknowledge: acknowledgeExact,
  } = useExactAlarmAcknowledgement();
  const [bulkBusy, setBulkBusy] = useState(false);
  const [bulkFence, setBulkFence] = useState<RuntimeAttentionFence | null>(null);
  const [mode, setMode] = useState<'attention' | 'active' | 'recent' | 'history' | 'captures'>('attention');
  const recent = useRecentNotices();
  // A Recent notice's "see History": the History panel restarts with its filter.
  const [historyPreset, setHistoryPreset] = useState<{ key: number; filter?: NoticeHistoryRef }>({ key: 0 });
  const [historyLoading, setHistoryLoading] = useState(false);
  // A failed read's text and typed code.
  const [historyFailure, setHistoryFailure] = useState<{ text: string; code: string | null } | null>(null);
  const historyError = historyFailure?.text ?? null;
  const [historyPage, setHistoryPage] = useState({
    filter: '', cursor: 0, following: false, rows: [] as ExecutionHistoryEventView[], older: false,
  });
  const historyEvents = historyPage.rows;
  const review = useContext(HistoryPoseContext);
  const reviewing = review?.active && mode === 'history';
  const position = useRef(historyPage);
  const [historyGap, setHistoryGap] = useState<number | null>(null);
  const [historyRetention, setHistoryRetention] = useState<HistorianRetention | null>(null);
  const [historyQuery, setHistoryQuery] = useState<HistorianListQuery>({
    limit: HISTORIAN_PAGE_LIMIT,
  });
  const [historyBefore, setHistoryBefore] = useState<number | null>(null);
  const [historyNewerCursors, setHistoryNewerCursors] = useState<
    Array<number | null>
  >([]);
  const [historyNextBefore, setHistoryNextBefore] = useState<number | null>(null);
  const [historyHasOlder, setHistoryHasOlder] = useState(false);
  const [historyDetail, setHistoryDetail] = useState<HistorianDetail | null>(null);
  const [historyDetailLoading, setHistoryDetailLoading] = useState(false);
  const [historyDetailFailure, setHistoryDetailFailure] = useState<{ text: string; code: string | null } | null>(null);
  const historyDetailError = historyDetailFailure?.text ?? null;
  const historyRequest = useRef<AbortController | null>(null);
  const historyDetailRequest = useRef<AbortController | null>(null);
  useEffect(() => () => {
    historyRequest.current?.abort();
    historyDetailRequest.current?.abort();
  }, []);
  useEffect(() => {
    if (!enabled || !expanded || mode !== 'history') {
      historyRequest.current?.abort();
      historyDetailRequest.current?.abort();
      setHistoryLoading(false);
      setHistoryDetailLoading(false);
    }
  }, [enabled, expanded, mode]);
  const acknowledgeAllButton = useRef<HTMLButtonElement>(null);
  // "details in History" of a structured error: History restarts with its filter.
  useEffect(() => {
    const show = () => {
      const filter = takeOpenHistoryRequest();
      if (filter === null) return;
      setMode('history');
      setHistoryPreset((current) => ({ key: current.key + 1, filter }));
    };
    show();
    return onOpenHistoryRequest(show);
  }, []);
  useEffect(() => {
    if (attentionRequest !== null) setMode('attention');
  }, [attentionRequest]);
  useOperationalErrorMirror({
    source: 'composer.runtime_history',
    title: 'Runtime history request failed',
    message: historyError,
    code: historyFailure?.code,
    onDismiss: () => setHistoryFailure(null),
  });
  useEffect(() => {
    reportClientIncident?.(
      'history_request_failed',
      historyError !== null,
      'history_request_failed',
    );
  }, [historyError, reportClientIncident]);
  useEffect(() => {
    reportClientIncident?.(
      'history_detail_request_failed',
      historyDetailError !== null,
      'history_detail_request_failed',
    );
  }, [historyDetailError, reportClientIncident]);
  useOperationalErrorMirror({
    source: 'composer.runtime_history_detail',
    title: 'Runtime history detail request failed',
    message: historyDetailError,
    code: historyDetailFailure?.code,
    onDismiss: () => setHistoryDetailFailure(null),
  });
  useOperationalErrorMirror({
    source: 'composer.alarm_acknowledgement',
    title: 'Alarm acknowledgement failed',
    message: actionError,
    code: actionErrorCode,
    onDismiss: () => setActionError(null),
  });
  const standing = snapshot?.alarms.alarms.filter((alarm) =>
    alarm.lifecycleState === 'active_acknowledged') ?? [];
  // The red row: unacknowledged errors, Active or Resolved.
  const shownAlarms = useMemo(() => errorAlarms(snapshot?.alarms), [snapshot]);
  const acknowledgeable = (alarm: OperatorAlarmRecord) => alarm.lifecycleState !== 'active_acknowledged';
  const attentionCount = shownAlarms.filter(acknowledgeable).length;
  // Conditions are counted and shown but never enter acknowledgement. An
  // alarm a condition represents is shown and counted inside it.
  const { standalone, represented } = useMemo(
    () => partitionRepresentedAlarms(shownAlarms, conditions),
    [shownAlarms, conditions],
  );
  const itemCount = standalone.length + conditions.length;
  const attentionSummary = runtimeAttentionSummary(shownAlarms, conditions, useContext(CollisionBodyLabelContext));
  const singleAlarm = itemCount === 1 && standalone[0] !== undefined
    && acknowledgeable(standalone[0]) ? standalone[0] : undefined;
  const singleCondition = itemCount === 1 ? conditions[0] : undefined;
  useEffect(() => {
    if (attentionCount < 2) setBulkFence(null);
  }, [attentionCount]);

  const loadHistory = async (
    query: HistorianListQuery = historyQuery,
    beforeSequence: number | null = null,
    newerCursors: Array<number | null> = [],
  ) => {
    historyRequest.current?.abort();
    const request = new AbortController();
    historyRequest.current = request;
    historyDetailRequest.current?.abort();
    setHistoryDetailLoading(false);
    setHistoryLoading(true);
    setHistoryFailure(null);
    try {
      const effectiveQuery = {
        ...query,
        ...(beforeSequence !== null
          ? { beforeSequence }
          : { beforeSequence: undefined }),
      };
      const page = await api.history.list(effectiveQuery, request.signal);
      if (request.signal.aborted) return;
      historyDetailRequest.current?.abort();
      setHistoryDetailLoading(false);
      position.current = { filter: JSON.stringify(query), cursor: page.events[0]?.sequence ?? 0,
        following: false, rows: page.events.map(historianEventView), older: page.truncated };
      setHistoryGap(null);
      setHistoryPage(position.current);
      setHistoryRetention(page.retention);
      // Freeze the server's UTC window for navigation; Refresh requests a new
      // relative window. Client time and owner-monotonic samples are irrelevant.
      setHistoryQuery({ ...query, recentSeconds: undefined,
        startUtcNs: page.timeWindow.startUtcNs ?? undefined,
        endUtcNs: page.timeWindow.endUtcNs ?? undefined });
      setHistoryBefore(beforeSequence);
      setHistoryNewerCursors(newerCursors.slice(-32));
      setHistoryNextBefore(page.nextBeforeSequence);
      setHistoryHasOlder(page.truncated && page.nextBeforeSequence !== null);
      setHistoryDetail(null);
      setHistoryDetailFailure(null);
    } catch (reason) {
      if (!request.signal.aborted) setHistoryFailure({ text: actionErrorMessage(reason), code: apiErrorCode(reason) });
    } finally {
      if (!request.signal.aborted) setHistoryLoading(false);
    }
  };

  const followHistory = async (query: HistorianListQuery, mark: HistoryMark, signal: AbortSignal) => {
    const filter = JSON.stringify(query);
    const same = position.current.filter === filter;
    let cursor = same ? position.current.cursor : 0;
    let rows = same ? [...position.current.rows] : [];
    if (!position.current.following) rows.reverse(); // Browse pages are newest first.
    let older = same && position.current.older;
    try {
      while (!signal.aborted && cursor < mark.lastSequence) {
        const page = await api.history.list({ ...query, afterSequence: cursor }, signal);
        if (signal.aborted) return;
        if (page.gap === 'history_cursor_expired') setHistoryGap(page.oldestKeptSequence);
        else if (!same && cursor === 0) setHistoryGap(null);
        const window = page.timeWindow;
        if (window.startUtcNs !== null) {
          const start = BigInt(window.startUtcNs);
          rows = rows.filter(row => row.timestampUtcNs != null && BigInt(row.timestampUtcNs) >= start);
        }
        rows.push(...page.events.map(historianEventView));
        older ||= rows.length > HISTORIAN_PAGE_LIMIT;
        rows = rows.slice(-HISTORIAN_PAGE_LIMIT);
        // A filtered scan can advance even when it returned no rows.
        const next = page.nextAfterSequence ?? Math.max(mark.lastSequence, page.events.at(-1)?.sequence ?? 0);
        position.current = { filter, cursor: next, following: true, rows: [...rows], older };
        setHistoryPage(position.current);
        setHistoryRetention(page.retention);
        setHistoryQuery({ ...query, recentSeconds: undefined,
          startUtcNs: window.startUtcNs ?? undefined, endUtcNs: window.endUtcNs ?? undefined });
        setHistoryBefore(null);
        setHistoryNewerCursors([]);
        setHistoryNextBefore(rows[0]?.sequence ?? null);
        setHistoryHasOlder(older && rows.length > 0);
        setHistoryFailure(null);
        cursor = next;
      }
    } catch (reason) {
      if (!signal.aborted) setHistoryFailure({ text: actionErrorMessage(reason), code: apiErrorCode(reason) });
    }
  };

  const loadHistoryDetail = async (event: ExecutionHistoryEventView) => {
    if (historyLoading) return;
    historyDetailRequest.current?.abort();
    if (event.sequence === undefined) {
      setHistoryDetail(null);
      setHistoryDetailFailure(null);
      return;
    }
    const request = new AbortController();
    historyDetailRequest.current = request;
    setHistoryDetailLoading(true);
    setHistoryDetailFailure(null);
    try {
      const detail = await api.history.detail(event.sequence, request.signal);
      if (!request.signal.aborted) setHistoryDetail(detail);
    } catch (reason) {
      if (!request.signal.aborted) {
        setHistoryDetail(null);
        setHistoryDetailFailure({ text: actionErrorMessage(reason), code: apiErrorCode(reason) });
      }
    } finally {
      if (!request.signal.aborted) setHistoryDetailLoading(false);
    }
  };

  const acknowledge = async (view: OperatorAlarmView) => {
    const alarm = snapshot?.alarms.alarms.find(
      (candidate) => candidate.conditionId === view.conditionId
        && candidate.activationId === view.activationId
        && candidate.recordRevision === view.recordRevision,
    );
    if (snapshot === null || alarm === undefined) return;
    await acknowledgeExact([alarm], snapshot.applicationStartId);
  };

  const gatingMembers = () => redAcknowledgementMembers(snapshot?.alarms);
  const requestBulkConfirmation = () => {
    const members = gatingMembers();
    setBulkFence({
      alarmFence: snapshot === null || members.length === 0
        ? null
        : acknowledgementFence(
            snapshot.applicationStartId,
            snapshot.alarms.generation,
            members,
          ),
    });
    setActionError(null);
  };

  const confirmBulk = async () => {
    if (bulkFence === null) return;
    const members = gatingMembers();
    const alarmSetChanged = bulkFence.alarmFence !== null && (
      snapshot === null
      || !acknowledgementFenceMatches(
        bulkFence.alarmFence,
        snapshot.applicationStartId,
        snapshot.alarms.generation,
        members,
      )
    );
    if (alarmSetChanged) {
      setBulkFence(null);
      setActionError('The attention set changed. Review it before confirming again.');
      onExpandedChange?.(true);
      return;
    }
    setBulkBusy(true);
    try {
      if (bulkFence.alarmFence !== null && snapshot !== null) {
        await acknowledgeExact(members, snapshot.applicationStartId);
      }
      setBulkFence(null);
    } finally {
      setBulkBusy(false);
    }
  };

  const seeHistory = (notice: RecentNotice) => {
    setMode('history');
    if (notice.history !== undefined) setHistoryPreset({ key: notice.sequence, filter: notice.history });
    else if (historyEvents.length === 0 && !historyLoading) void loadHistory();
  };

  if (!enabled) return null;
  return (
    <section
      className={`runtime-observability-surface ${expanded && !reviewing ? 'expanded' : 'collapsed'}${
        itemCount > 0 ? ' has-attention attention-error' : ''
      }`}
      role="dialog"
      aria-modal="false"
      aria-label="Errors, alarms, and runtime history"
    >
      <NotificationRail
        className="runtime-observability-rail"
        label={itemCount > 0 ? 'Errors' : 'Runtime / history'}
        summary={attentionSummary}
        expanded={expanded && !reviewing}
        onToggle={() => reviewing ? review.close() : onExpandedChange?.(!expanded)}
        expandLabel="runtime details"
        onClose={onClose}
        closeLabel="Close runtime messages"
        actions={<>
          {singleCondition !== undefined && !expanded && (
            <NoticeActions notice={singleCondition} />
          )}
          {singleAlarm !== undefined && (
            <button
              type="button"
              disabled={bulkBusy || busyActivation === singleAlarm.activationId}
              title="Acknowledge this exact alarm activation and revision. This does not clear the condition or resume motion."
              onClick={() => { void acknowledge(operatorAlarmView(singleAlarm)); }}
            >
              Acknowledge
            </button>
          )}
          {attentionCount > 1 && (
            <button
              ref={acknowledgeAllButton}
              type="button"
              disabled={bulkBusy || busyActivation !== null}
              title="Acknowledge the exact current alarm set. Unresolved error conditions remain. This does not change execution."
              onClick={requestBulkConfirmation}
            >
              Acknowledge all
            </button>
          )}
        </>}
      />
      {expanded && (
      <div className={reviewing ? undefined : "runtime-observability-details"} hidden={reviewing}>
      <nav className="runtime-observability-tabs" aria-label="Runtime observability sections">
        <button
          type="button"
          className={mode === 'attention' ? 'active' : ''}
          aria-pressed={mode === 'attention'}
          onClick={() => setMode('attention')}
        >
          Attention{itemCount > 0 ? ` ${itemCount}` : ''}
        </button>
        <button
          type="button"
          className={mode === 'active' ? 'active' : ''}
          aria-pressed={mode === 'active'}
          onClick={() => setMode('active')}
        >
          Active{standing.length > 0 ? ` ${standing.length}` : ''}
        </button>
        <button
          type="button"
          className={mode === 'recent' ? 'active' : ''}
          aria-pressed={mode === 'recent'}
          onClick={() => setMode('recent')}
        >Recent{recent.length > 0 ? ` ${recent.length}` : ''}</button>
        <button
          type="button"
          className={mode === 'history' ? 'active' : ''}
          aria-pressed={mode === 'history'}
          onClick={() => {
            setMode('history');
            if (historyEvents.length === 0 && !historyLoading) void loadHistory();
          }}
        >History</button>
        <button
          type="button"
          className={mode === 'captures' ? 'active' : ''}
          aria-pressed={mode === 'captures'}
          onClick={() => setMode('captures')}
        >Captures</button>
      </nav>

      <FailureCapturePanel open={enabled && expanded && mode === 'captures'} />

      {mode === 'attention' && (
        <div className="runtime-observability-section" aria-label="Attention required">
          <header className="runtime-observability-section-header">
            <div>
              <strong>Attention required</strong>
              <small>What blocks motion or commands now: unresolved error conditions and gating backend alarms.</small>
            </div>
          </header>
          {itemCount === 0 && <p className="muted">Nothing currently requires attention.</p>}
          {conditions.map((condition) => (
            <NoticeItem key={condition.id} notice={condition}>
              {represented.get(condition.id)?.map((alarm) => (
                <OperatorAlarmPanel
                  key={alarm.activationId}
                  alarm={operatorAlarmView(alarm)}
                  busy={busyActivation === alarm.activationId}
                  onAcknowledge={acknowledgeable(alarm)
                    ? (value) => { void acknowledge(value); }
                    : undefined}
                />
              ))}
            </NoticeItem>
          ))}
          {standalone.map((alarm) => (
          <OperatorAlarmPanel
            key={alarm.activationId}
            alarm={operatorAlarmView(alarm)}
            busy={busyActivation === alarm.activationId}
            onAcknowledge={acknowledgeable(alarm)
              ? (value) => { void acknowledge(value); }
              : undefined}
          />
          ))}
          {actionError !== null && (
          <p className="error-state notice severity-error" role="alert">{actionError}</p>
          )}
          {error !== null && (
          <button type="button" className="text-button" onClick={reconnect}>
            Reconnect headless projection
          </button>
          )}
        </div>
      )}

      {mode === 'active' && (
        <div className="runtime-observability-section" aria-label="Active alarms">
          <header className="runtime-observability-section-header">
            <div>
              <strong>Active conditions</strong>
              <small>Standing owner-issued conditions that need no further acknowledgement.</small>
            </div>
          </header>
          {standing.length === 0 && <p className="muted">No standing alarm remains active.</p>}
          {standing.map((alarm) => (
            <OperatorAlarmPanel
              key={alarm.activationId}
              alarm={operatorAlarmView(alarm)}
              busy={false}
            />
          ))}
        </div>
      )}

      {mode === 'recent' && (
        <div className="runtime-observability-section" aria-label="Recent notices">
          <header className="runtime-observability-section-header">
            <div>
              <strong>Recent notices</strong>
              <small>The last {RECENT_NOTICE_LIMIT} brief notices shown in this browser tab, newest first. Not kept after a reload; History holds the record.</small>
            </div>
          </header>
          {recent.length === 0 && <p className="muted">No brief notice shown yet.</p>}
          {recent.length > 0 && (
            <ol className="recent-notices">
              {recent.map((notice) => (
                <li key={notice.sequence} className={`severity-${notice.severity}`}>
                  <time title={utcText(String(BigInt(notice.presentedAtMs) * 1_000_000n))}>
                    {localText(String(BigInt(notice.presentedAtMs) * 1_000_000n))}
                  </time>
                  <span><strong>{notice.title}</strong>{notice.message !== '' && ` · ${notice.message}`}</span>
                  <button type="button" className="text-button"
                    title={notice.history === undefined ? 'Open History.' : 'Open History filtered to this notice\'s run or operation.'}
                    onClick={() => seeHistory(notice)}
                  >see History</button>
                </li>
              ))}
            </ol>
          )}
        </div>
      )}

      <ExecutionHistoryPanel
        key={historyPreset.key}
        preset={historyPreset.filter}
        open={enabled && expanded && mode === 'history'}
        embedded
        onClose={() => setMode('attention')}
        onReload={(query) => { void loadHistory(query); }}
        historyMark={historyMark}
        gapOldest={historyGap}
        onFollow={followHistory}
        timelineRunId={historyQuery.programRunId ?? null}
        onLoadOlder={() => {
          if (historyNextBefore !== null) {
            void loadHistory(
              historyQuery,
              historyNextBefore,
              [...historyNewerCursors, historyBefore],
            );
          }
        }}
        onLoadNewer={() => {
          const before = historyNewerCursors.at(-1);
          if (before !== undefined) {
            void loadHistory(
              historyQuery,
              before,
              historyNewerCursors.slice(0, -1),
            );
          }
        }}
        hasOlder={historyHasOlder}
        hasNewer={historyNewerCursors.length > 0}
        events={historyEvents}
        retention={historyRetention}
        currentProgramRunId={snapshot?.programCycle.programRunId ?? null}
        applicationStartId={snapshot?.applicationStartId ?? null}
        eyebrow="Backend history"
        loading={historyLoading}
        error={historyError}
        selectedDetail={historyDetail}
        onShowPose={review?.show && historyDetail ? () =>
          review.show?.({ detail: historyDetail, origin: historyEvents.find((row) =>
            row.sequence === historyDetail.sequence && row.id === historyDetail.sequence + ':' + historyDetail.event.eventId) }) : undefined}
        detailLoading={historyDetailLoading}
        detailError={historyDetailError}
        onSelectEvent={(event) => { void loadHistoryDetail(event); }}
      />
      </div>
      )}
      <OverlayPanel
        open={bulkFence !== null}
        title="Confirm acknowledge all"
        titleId="runtime-acknowledge-all-confirmation-title"
        compact
        onClose={() => setBulkFence(null)}
        returnFocusRef={acknowledgeAllButton}
      >
        <div className="dialog-copy runtime-bulk-confirmation">
          <p>
            Acknowledge the exact current set of {attentionCount} attention messages?
          </p>
          <p>
            Active backend conditions remain active.
            This does not resume motion or otherwise change execution.
          </p>
          <div className="dialog-actions">
            <button type="button" disabled={bulkBusy} onClick={() => setBulkFence(null)}>
              Cancel
            </button>
            <button
              type="button"
              className="primary-action"
              disabled={bulkBusy}
              onClick={() => { void confirmBulk(); }}
            >
              {bulkBusy ? 'Acknowledging' : 'Acknowledge all'}
            </button>
          </div>
        </div>
      </OverlayPanel>
    </section>
  );
}

export function HeadlessRuntimeSurfaces({
  enabled,
  headlessStateSource,
  conditions = [],
  attentionRequest = null,
  expanded = true,
  onExpandedChange,
  onClose,
}: HeadlessRuntimeSurfacesProps) {
  const historyMark = useSyncExternalStore(
    headlessStateSource.subscribeHistory, headlessStateSource.getHistoryMark, headlessStateSource.getHistoryMark,
  );
  const headlessState = useShellHeadlessState(headlessStateSource);
  useEffect(() => {
    if (onClose === undefined) return undefined;
    const handleKeyDown = (event: KeyboardEvent) => {
      if (event.key !== 'Escape') return;
      event.preventDefault();
      onClose();
    };
    document.addEventListener('keydown', handleKeyDown);
    return () => document.removeEventListener('keydown', handleKeyDown);
  }, [onClose]);
  return (
    <HeadlessRuntimeSurfacesView
      enabled={enabled}
      headlessState={headlessState}
      historyMark={historyMark}
      conditions={conditions}
      attentionRequest={attentionRequest}
      expanded={expanded}
      onExpandedChange={onExpandedChange}
      onClose={onClose}
      reportClientIncident={headlessStateSource.reportClientIncident}
    />
  );
}
