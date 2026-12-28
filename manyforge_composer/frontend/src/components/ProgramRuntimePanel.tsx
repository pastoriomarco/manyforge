import {
  memo, useContext, useDeferredValue, useEffect, useMemo, useRef, useState, useSyncExternalStore, type CSSProperties, type RefObject,
} from 'react';
import { CollisionBodyLabelContext, sceneResourceLabel, type CollisionBodyLabel } from '../state/collisionBodyLabels';
import { ErrorHistoryLink } from './ErrorHistoryLink';

import {
  displayRunId,
  programMotionStopSettled,
  type ProgramPendingCommand,
  type ProgramResetOptions,
  type ProgramRuntimeController,
} from '../hooks/useProgramRuntime';
import { busyLabel, busyReason, type BusyOperation } from '../state/busyOperation';
import { RELOAD_INITIAL_SCENE_NOTE } from '../state/initialSceneApplied';
import { ruleHoldsMessage } from '../state/commandRefusal';
import type { RobotControlController } from '../hooks/useRobotControl';
import type {
  MotionFailedAuditEvent,
  ProgramRunStatus,
  CycleRecoveryOffer,
  JsonValue,
  ProgramExecutionSelectionControls,
  ProgramInterventionStopScope,
  ProgramOperatorQuestion,
  ProgramOperatorQuestionSeverity,
  ProgramRunKeyValue,
  ProgramRunStateName,
  RuntimeControlAuditEvent,
  TakeoverFallbackAuditEvent,
} from '../types/api';
import type { ExecutionObservationTransportStatus } from '../types/viewerObservation';
import type { OperationStateName } from '../types/robotControl';
import { manualOperationRequiresRecovery, robotControlHasActiveOperation } from '../state/robotControl';
import {
  appliedExecutionSelectionRows, executionGroupDisplay, executionGroupScopes,
  executionGroupVisibilityChange, executionGroupVisibilityUnavailableReason,
  executionSelectionIsQuiescent, type ExecutionGroupFallback, type ExecutionGroupScope,
} from '../state/programExecutionGroups';
import { useComposerSettings } from '../hooks/useComposerSettings';
import { MOTION_CONTROL_WIDTH_REM, type ComposerSettings } from '../state/composerSettings';
import { OverlayPanel } from './OverlayPanel';
import { ActivateExecuteDialog } from './ActivateExecuteDialog';
import { useAuthoringAdmissionTooltip } from './authoringAdmission';
import { ActiveTcpHoldHistory, activeTcpSnapshot, type ResumeTcpChange } from '../state/activeTcpResume';
import { NamespaceGroupOptions, useNamespaceGroups } from './common/NamespaceGroupOptions';
import { groupByNamespace } from '../utils/blackboardNamespaces';
import { activeProgramWaits, programWaitLine, type ProgramWait } from '../state/programWaits';
import type { SignalSample } from '../types/components';
import {
  blockedReasonText,
  executeBlockedReasons,
  haltCauseText,
  latchCauseText,
  latchSummary,
  runEndPresentation,
  type PresentationTone,
  hasPlanningPairCode, ruleHoldMeeting, typedErrorText } from '../state/componentPresentation';
import { PendingApplyNote, SettingsSubheading } from './SettingsScope';
import { ProgramRunSetup, type AdmittedSpeedsView } from './ProgramRunSetup';
import { api } from '../api/client';
import type { RunKeyValuesView } from '../hooks/useProgramRunKeyValues';
import { requestOpenSettings } from '../state/settingsNavigation';
import { ERROR_CATALOG } from '../api/errorCatalog.generated';
import {
  isMotionFailedAuditEvent,
  isTakeoverFallbackAuditEvent,
  parseApiErrorDto,
} from '../api/parsers';
import {
  BlackboardValueEditor,
  formatBlackboardValue,
  blackboardValueDraft,
  blackboardValueDraftIssue,
  blackboardValueEditable,
  parseBlackboardValueDraft,
} from './BlackboardValueEditor';
import { blendMissCauses, blendReasonWithNode, isBlendReasonCode } from './programLookAhead';
import { useHistoryFollow, type HistoryMark } from './ExecutionHistoryPanel';
import type { HistorianListQuery } from '../api/client';
import type { HistorianDetail, HistorianPage } from '../types/headless';
import type { RosDiscoveryStatus } from '../types/api';
import { RosNetworkSection } from './RosNetworkSection';
import { PersistentKeyResetNotice, PersistentKeyValuesSection } from './PersistentKeyValues';
import {
  BRIEF_NOTICE_MS,
  recordRecentNotice,
  useBriefNotice,
  usePublishWorkbenchNotices,
  type NoticeAction,
  type WorkbenchNotice,
} from '../state/workbenchNotices';
import {
  formatStructuredError,
  humanizeReasonCode,
  runReason,
  structuredErrorText,
  typedErrorDisplay,
} from '../state/structuredError';


/** One recovery command as the Motion or Program panel offers it. */
export interface ProgramRecoveryCommand {
  label: string;
  enabled: boolean;
  /** Why it is disabled, shown next to it. */
  reason: string | null;
  run: () => void;
  /** What it does, when it differs from the command's usual meaning. */
  meaning?: string;
}

/**
 * The held offer's commands for the Recovery block: the Motion panel's Retry
 * and Continue and the Program panel's Reset, with their handlers and
 * enabled state.
 */
export interface ProgramRecoveryCommands {
  retry: ProgramRecoveryCommand | null;
  continue: ProgramRecoveryCommand | null;
  reset: ProgramRecoveryCommand;
}

interface ProgramRuntimePanelProps {
  enabled: boolean;
  controller: ProgramRuntimeController;
  recovery?: ProgramRecoveryCommands | null;
  recoveryRef?: RefObject<HTMLElement | null>;
}

const subscribeNothing = () => () => undefined;

const RECOVERY_COMMAND_MEANING = {
  retry: 'Re-run the node.',
  continue: 'Fail the node; the Program tree handles the FAILURE.',
  reset: 'End the run.',
} as const;

function RecoveryCommandRow({
  command,
  meaning,
  className,
}: {
  command: ProgramRecoveryCommand;
  meaning: string;
  className?: string;
}) {
  return (
    <div className="program-recovery-command">
      <button
        type="button"
        className={className}
        disabled={!command.enabled}
        onClick={command.run}
      >{command.label}</button>
      <span>{meaning}</span>
      {command.reason !== null && (
        <span className="inline-message severity-error">{command.reason}</span>
      )}
    </div>
  );
}

/** Question severity onto the shared notice severities (a fault reads as an error). */
const QUESTION_SEVERITY: Readonly<Record<ProgramOperatorQuestionSeverity, WorkbenchNotice['severity']>> = {
  info: 'info',
  warning: 'warning',
  fault: 'error',
};

const QUESTION_SEVERITY_LABEL: Readonly<Record<ProgramOperatorQuestionSeverity, string>> = {
  info: 'Info',
  warning: 'Warning',
  fault: 'Fault',
};

/**
 * One open operator question: its message, node, the motion groups it holds,
 * and one button per option. Only the node's branch waits for the answer.
 */
function OperatorQuestionSection({
  question,
  pending,
  refusal,
  answer,
}: {
  question: ProgramOperatorQuestion;
  /** The control command in progress, if any. */
  pending: string | null;
  /** The Composer-side refusal (unapplied Draft, assistant turn), as for Retry. */
  refusal: string | null;
  answer: (optionId: string) => void;
}) {
  const titleId = `operator-question-${question.nodeInstanceId}`;
  const severity = QUESTION_SEVERITY[question.severity];
  return (
    <section
      className={`runtime-control-section${question.severity === 'fault' ? ' program-recovery-failed' : ''}`}
      aria-labelledby={titleId}
    >
      <div className="runtime-control-heading">
        <div>
          <span>{`${QUESTION_SEVERITY_LABEL[question.severity]} · node `}<code>{question.nodeInstanceId}</code></span>
          <h3 id={titleId}>Question</h3>
        </div>
        <code>offer {question.offerRevision}</code>
      </div>
      <p className={`inline-message severity-${severity}`}>{question.message}</p>
      {question.holdMotionGroupIds.length > 0 && (
        <p className="hint">
          Holds motion {question.holdMotionGroupIds.join(', ')}: stopped until Run, also after the answer.
        </p>
      )}
      <div className="runtime-control-actions">
        {question.options.map((option) => {
          const optionPending = pending === `recovery:${question.offerId}:${option.optionId}`;
          return (
            <button
              key={option.optionId}
              type="button"
              className={option.result === 'failure' ? 'danger-button' : undefined}
              disabled={pending !== null || refusal !== null}
              title={refusal
                ?? (option.result === 'failure' ? 'The node fails with this answer.' : undefined)}
              onClick={() => answer(option.optionId)}
            >{optionPending ? `${option.label}…` : option.label}</button>
          );
        })}
      </div>
    </section>
  );
}

function shortIdentity(value: string | null): string {
  if (!value) return 'none';
  return value.length > 26 ? `${value.slice(0, 22)}…` : value;
}

function stateLabel(state: string, motionStopSettled = false): string {
  if (
    motionStopSettled
    && (state === 'running' || state === 'intervention_required')
  ) return 'Stopped';
  if (state === 'halted') return 'Halted';
  if (state === 'halting') return 'Halting';
  // A run that is over says so; its kind says how it ended.
  if (state === 'stopped' || state === 'succeeded' || state === 'failed') return `Ended · ${state}`;
  return state.replaceAll('_', ' ');
}

/** Retry variants the backend may offer for a node paused on failure; the
 * Motion panel shows one Retry for whichever is enabled. */
const RETRY_ACTION_IDS: readonly string[] = [
  'retry_motion_from_current_state',
  'retry_after_scene_repair',
  'retry_runtime_step',
];

/** A failure hold's Retry also takes the Kernel's replan from the stopped
 * state (a cleanly contained collision Stop, OD-373); an operator Stop's
 * replan stays its Resume. */
const FAILURE_RETRY_ACTION_IDS: readonly string[] = [
  ...RETRY_ACTION_IDS,
  'replan_from_stopped_state',
];

/** The Program commands' busy labels while their request is in flight. */
const RUNTIME_OPERATIONS: Partial<Record<NonNullable<ProgramPendingCommand>, BusyOperation>> = {
  run: { command: 'run', label: 'Executing…', name: 'Execute' },
  'resume-halt': { command: 'resume-halt', label: 'Executing…', name: 'Execute' },
  reset: { command: 'reset', label: 'Resetting…', name: 'Reset' },
  halt: { command: 'halt', label: 'Halting…', name: 'Halt' },
};
const ACTIVATE_OPERATION: BusyOperation = { command: 'activate', label: 'Activating…', name: 'Activate and execute' };

const MANUAL_RESULT_PENDING = 'Manual result: implementation pending (open point U10). Disabled in Composer until its safety rules are designed.';

const MOTION_STATE_LABEL: Readonly<Record<string, string>> = {
  running: 'Running',
  ready: 'Waiting for Run',
  held: 'Stopped',
  stopping: 'Stopping',
  faulted: 'Stop fault',
  mixed: 'Mixed',
};

/** "2 running · 1 waiting" from the owner's per-node statuses. */
function nodeActivitySummary(statuses: Record<string, string>): string {
  const values = Object.values(statuses);
  const running = values.filter((status) => status === 'running').length;
  const stopped = values.filter((status) => status === 'held').length;
  return `${running} node${running === 1 ? '' : 's'} running · ${stopped} stopped`;
}

// Defer only the progress count. Warnings and command availability use the
// current run, including the current held and unavailable node statuses.
function NodeActivity({ statuses }: { statuses: Record<string, string> }) {
  const displayed = useDeferredValue(statuses);
  return useMemo(() => nodeActivitySummary(displayed), [displayed]);
}

function motionFailureTitle({ facts }: MotionFailedAuditEvent): string {
  const { nodeInstanceId, sceneResourceId, retryNumber, retryLimit } = facts;
  const object = sceneResourceId === null ? null : sceneResourceLabel(sceneResourceId);
  return nodeInstanceId + (object ? ` · ${object}` : '')
    + (retryNumber === null ? '' : ` · retry ${retryNumber} of ${retryLimit}`);
}

function motionFailureNotice(
  programRunId: number, event: MotionFailedAuditEvent, bodyLabel?: CollisionBodyLabel,
): WorkbenchNotice {
  return {
    id: `program.motion-failed.${programRunId}.${event.eventRevision}`,
    severity: 'warning',
    domain: 'runtime',
    title: motionFailureTitle(event),
    message: typedErrorText(event.facts.error, bodyLabel),
    history: { programRunId },
  };
}

/**
 * "Spring-back fallback on move · planning timeout during <stage> (planning cap
 * 400 ms · prep 534 of 500 ms)", the stage only when the Kernel names it: a motion
 * takeover that did not complete as a moving replacement. Null for another event.
 */
export function takeoverFallbackText(event: RuntimeControlAuditEvent): string | null {
  if (!isTakeoverFallbackAuditEvent(event)) return null;
  const {
    nodeInstanceId, path, code, failureStage, preparationMs, budgetMs, planningCapMs,
  } = event.facts;
  const head = path === 'spring_back_hold' ? 'Spring-back fallback' : 'Stop fallback';
  const label = [
    code === null ? null : humanizeReasonCode(code),
    failureStage === null ? null : `during ${failureStage}`,
  ].filter((part) => part !== null).join(' ');
  const reason = label === '' ? '' : ` · ${label}`;
  return `${head} on ${nodeInstanceId}${reason} (planning cap ${Math.round(planningCapMs)} ms · prep ${Math.round(preparationMs)} of ${Math.round(budgetMs)} ms)`;
}

/** The brief warning for one takeover fallback. */
function takeoverFallbackBriefNotice(
  programRunId: number | null,
  event: TakeoverFallbackAuditEvent,
): WorkbenchNotice {
  return {
    id: `program.takeover-fallback.${programRunId}.${event.eventRevision}`,
    severity: 'warning',
    domain: 'runtime',
    title: takeoverFallbackText(event) as string,
    message: 'Recorded in the runtime-control events.',
  };
}

function newestTakeoverFallback(
  audit: readonly RuntimeControlAuditEvent[],
): TakeoverFallbackAuditEvent | null {
  return audit.findLast(isTakeoverFallbackAuditEvent) ?? null;
}

const SIMULATION_NOT_PLAYING = 'program_node_simulation_not_playing';
const SIMULATION_HOLD_ENDED = 'program_node_simulation_hold_ended';

interface SimulationHoldEvent {
  /** True for the refusal that holds an attempt, false for that hold's end. */
  held: boolean;
  nodeInstanceId: string;
}

/** A `simulation_not_playing` hold (SIM-1) or its end, or null for another event. */
function simulationHoldEvent(event: RuntimeControlAuditEvent): SimulationHoldEvent | null {
  if (event.kind !== SIMULATION_NOT_PLAYING && event.kind !== SIMULATION_HOLD_ENDED) return null;
  const node = (event.facts as Record<string, JsonValue>).node_instance_id;
  return typeof node === 'string' ? { held: event.kind === SIMULATION_NOT_PLAYING, nodeInstanceId: node } : null;
}

/**
 * "Simulation not playing on move · stopped, waiting for Run" /
 * "Simulation hold ended on move", or null for another event.
 */
export function simulationRefusalAuditText(event: RuntimeControlAuditEvent): string | null {
  const hold = simulationHoldEvent(event);
  if (hold === null) return null;
  return hold.held
    ? `Simulation not playing on ${hold.nodeInstanceId} · stopped, waiting for Run`
    : `Simulation hold ended on ${hold.nodeInstanceId}`;
}

function stringFacts(value: JsonValue | undefined): string[] | null {
  return Array.isArray(value) && value.every((item) => typeof item === 'string')
    ? value as string[]
    : null;
}

/**
 * The Program's operator questions and group Stops (OD-342):
 * "Question on ask_bin (warning): Bin is full. · options continue, abort · holds motion left_arm",
 * "Answer on ask_bin: Bin emptied, continue (failure)" or
 * "Program node stop_left stopped motion left_arm · waits for Run"; null for another event.
 */
export function programOperatorAuditText(event: RuntimeControlAuditEvent): string | null {
  const facts = event.facts as Record<string, JsonValue>;
  const node = facts.node_instance_id;
  if (typeof node !== 'string') return null;
  if (event.kind === 'program_operator_choice_requested') {
    const options = stringFacts(facts.option_ids);
    const groups = stringFacts(facts.hold_motion_group_ids);
    const severity = typeof facts.severity === 'string' ? ` (${facts.severity})` : '';
    const message = typeof facts.message === 'string' ? `: ${facts.message}` : '';
    return `Question on ${node}${severity}${message}`
      + (options === null || options.length === 0 ? '' : ` · options ${options.join(', ')}`)
      + (groups === null || groups.length === 0 ? '' : ` · holds motion ${groups.join(', ')}`);
  }
  if (event.kind === 'program_operator_choice_answered') {
    const label = typeof facts.label === 'string' ? facts.label
      : typeof facts.option_id === 'string' ? facts.option_id : 'an option';
    return `Answer on ${node}: ${label}${facts.result === 'failure' ? ' (failure)' : ''}`;
  }
  if (event.kind === 'program_motion_groups_stopped') {
    const groups = stringFacts(facts.group_ids);
    return `Program node ${node} stopped motion${groups === null || groups.length === 0 ? '' : ` ${groups.join(', ')}`} · waits for Run`;
  }
  return null;
}

/**
 * SIM-1: the held nodes whose current attempt a `simulation_not_playing`
 * refusal holds (handled as the operator's Stop, so the node waits for Run):
 * the node's newest hold event is the refusal, not its end. A later attempt
 * (held by an ordinary Stop, or moving on) has ended that hold.
 */
export function simulationHeldNodes(
  audit: readonly RuntimeControlAuditEvent[],
  nodeStatuses: Readonly<Record<string, string>>,
): string[] {
  const newest = new Map<string, boolean>();
  for (const event of audit) {
    const hold = simulationHoldEvent(event);
    if (hold !== null) newest.set(hold.nodeInstanceId, hold.held);
  }
  return [...newest].filter(([node, held]) => held && nodeStatuses[node] === 'held').map(([node]) => node);
}

const IO_SOURCE_UNAVAILABLE = 'program_node_io_source_unavailable';
const IO_SOURCE_AVAILABLE = 'program_node_io_source_available';

interface IoSourceTransition {
  unavailable: boolean;
  nodeInstanceId: string;
  quality: string | null;
}

/** The facts of an io wait's source transition, or null for another event. */
function ioSourceTransition(event: RuntimeControlAuditEvent): IoSourceTransition | null {
  if (event.kind !== IO_SOURCE_UNAVAILABLE && event.kind !== IO_SOURCE_AVAILABLE) return null;
  const facts = event.facts as Record<string, JsonValue>;
  if (typeof facts.node_instance_id !== 'string') return null;
  return {
    unavailable: event.kind === IO_SOURCE_UNAVAILABLE,
    nodeInstanceId: facts.node_instance_id,
    quality: typeof facts.quality === 'string' ? facts.quality : null,
  };
}

/**
 * "Input source unavailable for wait_part (stale) · still waiting" /
 * "Input source available again for wait_part", or null for another event.
 */
export function ioSourceAuditText(event: RuntimeControlAuditEvent): string | null {
  const transition = ioSourceTransition(event);
  if (transition === null) return null;
  return transition.unavailable
    ? `Input source unavailable for ${transition.nodeInstanceId}${transition.quality === null ? '' : ` (${transition.quality})`} · still waiting`
    : `Input source available again for ${transition.nodeInstanceId}`;
}

/**
 * The running io waits whose newest source transition is "unavailable": the
 * Runner keeps such a node RUNNING and records the transition as an event.
 */
export function ioSourceUnavailableNodes(
  audit: readonly RuntimeControlAuditEvent[],
  nodeStatuses: Readonly<Record<string, string>>,
): IoSourceTransition[] {
  const newest = new Map<string, IoSourceTransition>();
  for (const event of audit) {
    const transition = ioSourceTransition(event);
    if (transition !== null) newest.set(transition.nodeInstanceId, transition);
  }
  return [...newest.values()].filter((transition) => (
    transition.unavailable && nodeStatuses[transition.nodeInstanceId] === 'running'
  ));
}

function ioSourceUnavailableText(transition: IoSourceTransition): string {
  return `Waiting on ${transition.nodeInstanceId}: input source unavailable${transition.quality === null ? '' : ` (${transition.quality})`}. The wait continues once the source is fresh again.`;
}

function newestIoSourceUnavailable(
  audit: readonly RuntimeControlAuditEvent[],
): RuntimeControlAuditEvent | null {
  return audit.findLast((event) => ioSourceTransition(event)?.unavailable === true) ?? null;
}

function ioSourceBriefNotice(
  programRunId: number | null,
  event: RuntimeControlAuditEvent,
): WorkbenchNotice {
  const transition = ioSourceTransition(event) as IoSourceTransition;
  return {
    id: `program.io-source-unavailable.${programRunId}.${event.eventRevision}`,
    severity: 'warning',
    domain: 'runtime',
    title: `Input source unavailable on ${transition.nodeInstanceId} · still waiting`,
    message: 'Recorded in the runtime-control events.',
  };
}

/**
 * The brief warning for the newest event `newestOf` selects that the panel
 * has not yet announced. The first loaded audit is history and announces
 * nothing, so an event already in it never re-shows, even after a remount. A
 * later revision, or the first such event of a new run, is new. `useBriefNotice`
 * keys the notice by its run and revision, so an unchanged event never
 * restarts its timer.
 */
function useBriefNewestAuditEvent<E extends RuntimeControlAuditEvent>(
  programRunId: number | null,
  audit: readonly RuntimeControlAuditEvent[] | null,
  newestOf: (audit: readonly RuntimeControlAuditEvent[]) => E | null,
  noticeOf: (programRunId: number | null, event: E) => WorkbenchNotice,
): WorkbenchNotice | null {
  const [baseline, setBaseline] = useState<{ runId: number | null; revision: number } | null>(null);
  if (audit !== null && baseline === null) {
    setBaseline({ runId: programRunId, revision: newestOf(audit)?.eventRevision ?? 0 });
  }
  const newest = audit === null ? null : newestOf(audit);
  const fresh = newest !== null && baseline !== null
    && (baseline.runId !== programRunId || newest.eventRevision > baseline.revision)
    ? newest
    : null;
  // Recent's "see History" filters by the run.
  return useBriefNotice(fresh === null ? null : {
    ...noticeOf(programRunId, fresh),
    ...(programRunId === null ? {} : { history: { programRunId } }),
  });
}

/** The History reads the blend-miss notices use (api.history by default). */
export interface BlendMissHistoryReader {
  list: (query: HistorianListQuery, signal?: AbortSignal) => Promise<HistorianPage>;
  detail: (sequence: number, signal?: AbortSignal) => Promise<HistorianDetail>;
}

/**
 * The brief warning for one History `blend_not_possible` record (OD-652): its
 * motion (A), its typed cause, the node the cause names when not A, and the
 * catalog title of the original refusal behind the cause. Keyed by run, node
 * and attempt: one notice per miss. Null for a record without those facts.
 */
export function blendMissNotice(programRunId: number, payload: Record<string, unknown>): WorkbenchNotice | null {
  const facts = payload.run_event;
  if (typeof facts !== 'object' || facts === null) return null;
  const { node_instance_id: node, node_attempt_id: attempt, reason, reason_node_instance_id: reasonNode,
    error_reason: errorReason, join_failure: joinFailure, join_part: joinPart, join_check: joinCheck,
    join_measured: joinMeasured, join_allowed: joinAllowed } = facts as Record<string, unknown>;
  if (typeof node !== 'string' || typeof attempt !== 'number' || typeof reason !== 'string'
    || !isBlendReasonCode(reason)) return null;
  const cause = blendReasonWithNode(reason, typeof reasonNode === 'string' ? reasonNode : null);
  // The record's flat join members name the failing check and its numbers.
  const check = { details: { join_failure: joinFailure, join_part: joinPart, join_check: joinCheck,
    join_measured: joinMeasured, join_allowed: joinAllowed } };
  const causes = blendMissCauses(typeof errorReason === 'string' ? errorReason : null, check).trim();
  return {
    id: `program.blend-miss.${programRunId}.${node}.${attempt}`,
    severity: 'warning',
    domain: 'runtime',
    title: `Blend at ${node} not possible: ${cause.charAt(0).toLowerCase()}${cause.slice(1)} — stopped exactly.`,
    message: causes === '' ? 'Recorded in the run History.' : `${causes} Recorded in the run History.`,
    history: { programRunId },
  };
}

/**
 * The brief warnings for blend misses (OD-652): one per History
 * `blend_not_possible` record of the run, read in History order as History
 * moves (the existing follow), each recorded in Recent and shown for
 * BRIEF_NOTICE_MS without acknowledgement. Records before the first History
 * mark the panel sees are history and announce nothing; a later run's records
 * are new. A read History no longer keeps (a cursor gap) announces nothing.
 */
export function useBriefBlendMiss(
  programRunId: number | null,
  mark: HistoryMark | null,
  history: BlendMissHistoryReader = api.history,
): WorkbenchNotice[] {
  const [live, setLive] = useState<WorkbenchNotice[]>([]);
  // The History sequence read up to; null until the first mark (the baseline).
  const cursor = useRef<number | null>(null);
  const timers = useRef(new Set<number>());
  // Before the follow below: the first mark is the baseline, never read.
  useEffect(() => {
    if (cursor.current === null && mark !== null) cursor.current = mark.lastSequence;
  }, [mark]);
  const read = async (query: HistorianListQuery, current: HistoryMark, signal: AbortSignal) => {
    const announce = (notice: WorkbenchNotice) => {
      recordRecentNotice(notice);
      setLive((shown) => [...shown, notice]);
      const timer = window.setTimeout(() => {
        timers.current.delete(timer);
        setLive((shown) => shown.filter((item) => item !== notice));
      }, BRIEF_NOTICE_MS);
      timers.current.add(timer);
    };
    try {
      while (!signal.aborted && cursor.current !== null && cursor.current < current.lastSequence) {
        const page = await history.list({ ...query, afterSequence: cursor.current }, signal);
        if (signal.aborted) return;
        for (const row of page.gap === null ? page.events : []) {
          if (row.event.eventType === 'blend_not_possible' && row.event.programRunId !== null) {
            const detail = await history.detail(row.sequence, signal);
            if (signal.aborted) return;
            const notice = blendMissNotice(row.event.programRunId, detail.event.payload);
            if (notice !== null) announce(notice);
          }
          cursor.current = row.sequence;
        }
        // A filtered scan can advance even when it returned no rows.
        cursor.current = page.nextAfterSequence
          ?? Math.max(current.lastSequence, page.events.at(-1)?.sequence ?? 0);
      }
    } catch {
      // A failed read announces nothing more; the next History move reads on
      // from the last record read. The miss stays in History.
    }
  };
  useHistoryFollow(
    programRunId === null ? null : { programRunId, eventTypes: ['blend_not_possible'] },
    mark,
    read,
  );
  useEffect(() => () => {
    for (const timer of timers.current) window.clearTimeout(timer);
  }, []);
  return live;
}

const NO_HISTORY_SUBSCRIPTION = () => () => undefined;
const NO_HISTORY_MARK = (): HistoryMark | null => null;

/** The brief warning for a newly unavailable io wait source. */
export function useBriefIoSourceUnavailable(
  programRunId: number | null,
  audit: readonly RuntimeControlAuditEvent[] | null,
): WorkbenchNotice | null {
  return useBriefNewestAuditEvent(
    programRunId,
    audit,
    newestIoSourceUnavailable,
    ioSourceBriefNotice,
  );
}

interface MotionFailureCursor {
  runId: number | null;
  revision: number;
  live: MotionFailedAuditEvent[];
  latest: MotionFailedAuditEvent | null;
  mutedEnd: number | null;
}

/**
 * The first loaded audit is history. Then consume every new revision, even
 * when several attempts reach the panel together. A pause or an end can
 * arrive with the audit or later, while a brief warning is still visible.
 */
export function useBriefMotionFailures(
  programRunId: number | null,
  audit: readonly RuntimeControlAuditEvent[] | null,
  pause: Pick<CycleRecoveryOffer, 'nodeInstanceId' | 'nodeAttemptId'> | null,
  runEnd: ProgramRunStatus['runEnd'],
  previewOpen = false,
) {
  const bodyLabel = useContext(CollisionBodyLabelContext);
  const [cursor, setCursor] = useState<MotionFailureCursor | null>(null);
  const [hidden, setHidden] = useState<MotionFailedAuditEvent | null>(null);
  // Earlier automatic retries can share the held attempt ID.
  const held = ({ facts }: MotionFailedAuditEvent) => facts.retryNumber === null
    && pause?.nodeInstanceId === facts.nodeInstanceId && pause.nodeAttemptId === facts.nodeAttemptId;
  if (audit !== null) {
    const revision = audit.at(-1)?.eventRevision ?? 0;
    const sameRun = cursor?.runId === programRunId;
    const previous = sameRun ? cursor.revision : 0;
    const live = sameRun ? cursor.live : [];
    const fresh = cursor === null || revision <= previous ? [] : audit.filter(
      (event): event is MotionFailedAuditEvent => event.eventRevision > previous && isMotionFailedAuditEvent(event),
    );
    // A failed end names the node and typed error, but no attempt ID.
    // Only the last non-retrying failure can be the one that ended the run.
    const end = runEnd?.end_reason === 'failed' ? runEnd.details : null;
    const terminal = end === null ? null : audit.findLast(
      (event) => isMotionFailedAuditEvent(event) && event.facts.retryNumber === null,
    );
    // A terminal message replaces the warning, but its rejected pose still
    // uses the same brief lifetime. A pause owns its pose until release.
    const mutedEnd = terminal && isMotionFailedAuditEvent(terminal)
      && end?.node_instance_id === terminal.facts.nodeInstanceId
      && JSON.stringify(end.error) === JSON.stringify(terminal.facts.error)
      ? terminal.eventRevision : sameRun ? cursor.mutedEnd : null;
    const brief = [...live, ...fresh].filter((event) => !held(event));
    if (!sameRun || revision > previous || brief.length !== live.length || mutedEnd !== cursor.mutedEnd) {
      // Keep the newest event even if it has no pose. An older pose must
      // never reappear after a replacement or after a pause is released.
      const latest = fresh.at(-1) ?? (sameRun ? cursor.latest : audit.findLast(isMotionFailedAuditEvent) ?? null);
      setCursor({ runId: programRunId, revision: Math.max(previous, revision), live: brief, latest, mutedEnd });
    }
  }

  const timers = useRef(new Map<MotionFailedAuditEvent, number>());
  useEffect(() => {
    if (cursor === null || cursor.runId === null) return;
    for (const event of cursor.live) {
      if (timers.current.has(event)) continue;
      if (event.eventRevision !== cursor.mutedEnd) recordRecentNotice(motionFailureNotice(cursor.runId, event, bodyLabel));
      const timer = window.setTimeout(() => {
        timers.current.delete(event);
        setCursor((seen) => seen?.live.includes(event)
          ? { ...seen, live: seen.live.filter((item) => item !== event) } : seen);
      }, BRIEF_NOTICE_MS);
      timers.current.set(event, timer);
    }
  }, [cursor, bodyLabel]);
  useEffect(() => {
    const active = timers.current;
    return () => {
      for (const timer of active.values()) window.clearTimeout(timer);
      active.clear();
    };
  }, []);
  const current = programRunId !== null && cursor?.runId === programRunId ? cursor : null;
  const latest = current?.latest;
  const rejected = !previewOpen && latest?.facts.rejectedPose !== undefined && latest !== hidden
    && (held(latest) || current?.live.includes(latest)) ? latest : null;
  return {
    notices: current === null || programRunId === null ? [] : current.live
      .filter((event) => event.eventRevision !== current.mutedEnd)
      .map((event) => motionFailureNotice(programRunId, event, bodyLabel)),
    rejected,
    hideRejectedPose: rejected !== null && held(rejected) ? () => setHidden(rejected) : undefined,
  };
}

/** The Scene and the notices share one audit cursor and one set of expiry timers. */
export function useProgramMotionFailures(
  program: ProgramRuntimeController, robot: RobotControlController, previewOpen: boolean,
) {
  const { state } = program;
  const { programRecovery, resetRequired } = transportRecoveryFacts(program, robot);
  const runId = state.run?.capture.programRunId ?? null;
  const failures = useBriefMotionFailures(
    runId,
    // Confirmed idle is an empty baseline even if the first run fails immediately.
    runId === null && program.cycleState === 'idle_after_reset' ? []
      : state.controls?.programRunId === runId ? state.controls.runtimeControls?.audit ?? null : null,
    programRecovery ? state.controls?.recoveryOffer ?? null : null,
    resetRequired ? state.run?.runEnd ?? null : null,
    previewOpen,
  );
  usePublishWorkbenchNotices('program-motion-failed', failures.notices);
  return failures;
}

/** The brief warning for the newest takeover fallback. */
export function useBriefTakeoverFallback(
  programRunId: number | null,
  audit: readonly RuntimeControlAuditEvent[] | null,
): WorkbenchNotice | null {
  return useBriefNewestAuditEvent(
    programRunId,
    audit,
    newestTakeoverFallback,
    takeoverFallbackBriefNotice,
  );
}

function actionLabel(value: string): string {
  const label = value.replace(/^recovery\./, '').replaceAll('_', ' ');
  return label.charAt(0).toUpperCase() + label.slice(1);
}

const RUNTIME_MONITOR_NON_CONTACT_REASONS = [
  'runtime_monitor_observation_lost',
  'runtime_monitor_checks_stopped',
  'component_fault',
] as const;

/**
 * The Recovery line's class label. A runtime-monitor Stop for lost position
 * feedback, for collision checks that did not run in time (OD-217), or a
 * component fault's Stop (OD-379) keeps the `runtime_collision` recovery
 * class but is not a collision: it is named by its reason's catalog text.
 * Display only.
 */
export function recoveryClassLabel(
  offer: Pick<CycleRecoveryOffer, 'recoveryClass' | 'reason'>,
): string {
  if (offer.recoveryClass === 'runtime_collision') {
    const reason = RUNTIME_MONITOR_NON_CONTACT_REASONS.find(
      (code) => offer.reason.code === code || offer.reason.reason === code,
    );
    if (reason !== undefined) return ERROR_CATALOG[reason][0];
  }
  return actionLabel(offer.recoveryClass);
}

function cycleFailureMessage(
  failure: Record<string, JsonValue> | null, bodyLabel?: CollisionBodyLabel,
): string | null {
  const structured = parseApiErrorDto({ detail: failure });
  if (structured && hasPlanningPairCode(structured.code) && structured.details?.collision_body_a
    && structured.details.collision_body_b) {
    const reason = typeof failure?.reason === 'string' ? failure.reason : null;
    return structuredErrorText(typedErrorDisplay({
      code: structured.code, reason, details: structured.details,
    }, null, bodyLabel));
  }
  if (structured !== null) return structuredErrorText(structured);
  const message = failure?.message;
  if (typeof message === 'string' && message.length > 0) return message;
  const code = failure?.code;
  return typeof code === 'string' ? humanizeReasonCode(code) : null;
}

/** One key's current value as the Keys panel shows it. */
export function runKeyValueText(row: ProgramRunKeyValue): string {
  if (row.valueState === 'value') return formatBlackboardValue(row.type, row.value);
  return row.valueState === 'no_value' ? 'no value' : 'too large to show';
}

function ProgramRunKeyValuesSection({ runId, values: shown, error, setPanelOpen }: RunKeyValuesView) {
  useEffect(() => {
    setPanelOpen(true);
    return () => setPanelOpen(false);
  }, [setPanelOpen]);
  return (
    <section className="runtime-control-section" aria-labelledby="run-key-values-title">
      <div className="runtime-control-heading">
        <div>
          <span>Current run</span>
          <h3 id="run-key-values-title">Key values</h3>
        </div>
      </div>
      {runId === null && <p className="panel-state">No run is active.</p>}
      {error !== null && (
        <p className="inline-message severity-error" role="alert">
          Current values could not be read: {error}
        </p>
      )}
      {shown !== null && shown.keys.length === 0 && (
        <p className="panel-state">The Program declares no keys.</p>
      )}
      {shown !== null && shown.keys.length > 0 && (
        <div className="program-run-setup-table-wrap">
          <table className="program-key-values-table">
            <thead>
              <tr><th scope="col">Key</th><th scope="col">Type</th><th scope="col">Value</th></tr>
            </thead>
            <tbody>
              {shown.keys.map((row) => (
                <tr key={row.key} data-run-key={row.key}>
                  <td><code>{row.key}</code></td>
                  <td>{row.type}</td>
                  <td className={row.valueState === 'value' ? undefined : 'hint'}>
                    {runKeyValueText(row)}
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      )}
    </section>
  );
}

/**
 * Program keys (viewer "Keys" panel): the current run's key values, write a
 * current-run value, and the stored (persistent) values of the Applied
 * Program.
 */
export function ProgramKeysPanel({
  enabled,
  controller,
  runValues,
  onEditInitial,
}: {
  enabled: boolean;
  controller: ProgramRuntimeController;
  runValues: RunKeyValuesView;
  /** Opens a key's declaration in the Program tab (its initial value). */
  onEditInitial?: (key: string) => void;
}) {
  const {
    state,
    writeRuntimeBlackboard,
    persistentValues,
    runnerAllows,
    runnerRefusal,
    runnerBusyReason,
  } = controller;
  const [blackboardKey, setBlackboardKey] = useState('');
  const keyNamespaces = useNamespaceGroups();
  const [blackboardDraft, setBlackboardDraft] = useState('');
  const [blackboardPoseIssue, setBlackboardPoseIssue] = useState<string | null>(null);
  const [blackboardError, setBlackboardError] = useState<string | null>(null);
  const [blackboardWritten, setBlackboardWritten] = useState<string | null>(null);
  const declaredKeys = state.applied?.program.blackboard?.keys ?? [];
  // Operator writes follow the key's access and use its typed editor; a
  // computed key always holds its formula's result.
  const writableKeys = declaredKeys.filter((key) => (
    (key.access === 'write' || key.access === 'read_write')
    && key.expression === undefined
    && blackboardValueEditable(key.type)
  ));
  const hasPersistentKeys = declaredKeys.some((key) => key.persistence === 'persistent');
  const sceneResourceIds = useMemo(
    () => (state.applied?.program.scene ?? []).map((resource) => resource.scene_resource_id),
    [state.applied],
  );
  const selectedBlackboardKey = writableKeys.find(
    (key) => key.key === blackboardKey,
  ) ?? null;
  // The backend says when writes are refused (for example after Halt).
  const blackboardWriteRefusal = runnerAllows('program_runtime_blackboard_write')
    ? null
    : runnerRefusal('program_runtime_blackboard_write')
      ?? 'writes are allowed only while the run is running or paused on a failure';
  const blackboardIssue = selectedBlackboardKey === null
    ? null
    : blackboardPoseIssue ?? blackboardValueDraftIssue(
      selectedBlackboardKey.type,
      blackboardDraft,
      sceneResourceIds,
    );
  const showRuntime = enabled && state.run !== null && writableKeys.length > 0;
  const showStored = enabled && hasPersistentKeys && state.applied !== null;
  const showValues = enabled && state.applied !== null;
  return (
    <div className="program-keys-panel">
      {/* Writes first, then stored values, then the long list of current values. */}
      {!showRuntime && !showStored && (
        <p className="panel-state">
          {state.applied === null
            ? 'No Applied Program.'
            : state.run === null
              ? 'Current-run values can be written while a run is active. The Program has no stored values.'
              : 'The Program has no keys the operator may write.'}
        </p>
      )}
      {showRuntime && (
        <section className="runtime-control-section" aria-labelledby="runtime-blackboard-title">
          <div className="runtime-control-heading">
            <div>
              <span>Typed current-run value</span>
              <h3 id="runtime-blackboard-title">Runtime blackboard</h3>
            </div>
          </div>
          <label className="runtime-control-field">
            <span>Writable key</span>
            <select
              value={blackboardKey}
              onChange={(event) => {
                if (keyNamespaces.handleToggle(event.currentTarget.value)) return;
                const key = writableKeys.find((row) => row.key === event.currentTarget.value);
                setBlackboardKey(event.currentTarget.value);
                setBlackboardDraft(key === undefined
                  ? ''
                  : blackboardValueDraft(key.type, key.initial, sceneResourceIds));
                setBlackboardPoseIssue(null);
                setBlackboardError(null);
                setBlackboardWritten(null);
              }}
            >
              <option value="">Choose a key</option>
              <NamespaceGroupOptions
                groups={groupByNamespace(writableKeys, (key) => key.key)}
                expanded={keyNamespaces.expanded}
                current={blackboardKey}
                valueOf={(key) => key.key}
                option={(key) => (
                  <option key={key.key} value={key.key}>
                    {key.key} · {key.type}
                  </option>
                )}
              />
            </select>
          </label>
          {selectedBlackboardKey !== null && (
            <BlackboardValueEditor
              // Another key starts its own fields: unfinished text of the
              // previous key's pose is not shown over the new draft.
              key={selectedBlackboardKey.key}
              id="runtime-blackboard-value"
              label={`Value (${selectedBlackboardKey.type})`}
              type={selectedBlackboardKey.type}
              draft={blackboardDraft}
              sceneResourceIds={sceneResourceIds}
              frameScope={state.applied === null ? undefined : {
                program: state.applied.program,
                ...(selectedBlackboardKey.allowed_frames === undefined
                  ? {}
                  : { allowedFrames: selectedBlackboardKey.allowed_frames }),
              }}
              disabled={state.controlPending !== null}
              onDraftChange={(draft) => {
                setBlackboardDraft(draft);
                setBlackboardError(null);
                setBlackboardWritten(null);
              }}
              onInvalidChange={setBlackboardPoseIssue}
            />
          )}
          {blackboardWriteRefusal !== null && (
            <p className="hint" role="status">
              Writes are refused now: {blackboardWriteRefusal.replaceAll('_', ' ')}.
            </p>
          )}
          {blackboardIssue !== null && (
            <p className="inline-message severity-error">{blackboardIssue}</p>
          )}
          {blackboardError && (
            <p className="inline-message severity-error" role="alert">
              Not written: {blackboardError}
            </p>
          )}
          {blackboardWritten && <p className="hint" role="status">{blackboardWritten}</p>}
          <button
            type="button"
            disabled={
              selectedBlackboardKey === null
              || blackboardIssue !== null
              || blackboardWriteRefusal !== null
              || runnerBusyReason !== null
              || state.controlPending !== null
            }
            title={runnerBusyReason ?? undefined}
            onClick={() => {
              if (selectedBlackboardKey === null) return;
              const { key, type } = selectedBlackboardKey;
              const value = parseBlackboardValueDraft(type, blackboardDraft, sceneResourceIds);
              setBlackboardError(null);
              setBlackboardWritten(null);
              void writeRuntimeBlackboard(key, value).then((refusal) => {
                if (refusal === null) setBlackboardWritten(`Wrote ${key}.`);
                else setBlackboardError(refusal);
              });
            }}
          >
            Write current-run value
          </button>
        </section>
      )}

      {showStored && state.applied !== null && (
        <PersistentKeyValuesSection
          projectPath={state.applied.projectPath}
          appliedRevision={state.applied.programRevision}
          runId={state.run?.capture.programRunId ?? null}
          valuesRevision={state.run?.valuesRevision ?? null}
          applicationStartId={controller.applicationStartId}
          sceneResourceIds={sceneResourceIds}
          frameProgram={{
            program: state.applied.program,
            frames: state.applied.programBinding.frame_bindings.map((row) => row.reference),
          }}
          client={persistentValues}
          runnerBusyReason={runnerBusyReason}
          onEditInitial={onEditInitial}
        />
      )}
      {showValues && <ProgramRunKeyValuesSection {...runValues} />}
    </div>
  );
}

export function ProgramRuntimePanel({
  enabled,
  controller,
  recovery = null,
  recoveryRef,
}: ProgramRuntimePanelProps) {
  const {
    state,
    cycleFailure,
    refresh,
    stageManualResult,
    answerOperatorQuestion,
    composerRefusalReason,
  } = controller;
  const bodyLabel = useContext(CollisionBodyLabelContext);
  const [manualOutput, setManualOutput] = useState('null');
  const [manualError, setManualError] = useState<string | null>(null);
  const controls = state.controls?.runtimeControls ?? null;
  const recoveryOffer = state.controls?.recoveryOffer ?? null;
  const operatorQuestions = state.controls?.operatorQuestions ?? [];
  const ordinaryMotionHeld = recoveryOffer?.recoveryClass === 'ordinary_operator_stop';
  const ioSourceUnavailable = state.run === null || controls === null
    ? []
    : ioSourceUnavailableNodes(controls.audit, state.run.nodeStatuses);
  const simulationHeld = state.run === null || controls === null
    ? []
    : simulationHeldNodes(controls.audit, state.run.nodeStatuses);
  const runReasonStructured = state.run === null ? null : runReason(state.run, bodyLabel);
  const runReasonShown = runReasonStructured === null ? null : formatStructuredError(runReasonStructured);
  const runEnd = state.run?.runEnd == null ? null : runEndPresentation(state.run.runEnd, bodyLabel);
  // Present only while the run is halting or halted (its `halt` is null otherwise).
  const haltCause = haltCauseText(state.run?.halt ?? null);
  const blockedReasons = executeBlockedReasons(controller.readiness);
  // A Close whose required grasp confirmation saw no evidence: the run's
  // reason reads as a failure.
  const graspNotConfirmed = runReasonStructured?.code === 'grasp_not_confirmed';
  // A held failure carries its cause on the offer; the run's failure is set
  // only once the cycle itself requires recovery.
  const failureHold = recoveryOffer !== null && !ordinaryMotionHeld;
  const recoveryCause = cycleFailureMessage(cycleFailure, bodyLabel)
    ?? (failureHold ? typedErrorDisplay(recoveryOffer.reason, recoveryOffer.reason.origin, bodyLabel).message : null);
  // Live motion of the whole Program, from the owner's group projection
  // (the Kernel's active-operation count is only set while a Stop settles).
  const allMotion = state.controls?.executionSelections.groups
    .find((group) => group.groupId === 'all') ?? null;
  // Never turn a missing projection into "not moving".
  const motionSummary = state.run === null
    ? (state.runnerAvailable ? 'None' : 'Unknown')
    : ['halted', 'halting'].includes(state.run.state)
      ? 'Halted'
      : allMotion === null
        ? 'Unknown'
        : MOTION_STATE_LABEL[allMotion.state] ?? 'Unknown';
  const hasAdvanced = enabled && controls !== null && controls.audit.length > 0;

  return (
    <section className="panel program-runtime-panel" aria-labelledby="program-runtime-title">
      <header className="panel-header">
        <div>
          <p className="eyebrow">Program execution</p>
          <h2 id="program-runtime-title">Program run</h2>
        </div>
        <button
          type="button"
          className="quiet-button"
          disabled={!enabled || state.pending !== null || state.controlPending !== null}
          onClick={() => { void refresh(); }}
        >
          Refresh status
        </button>
      </header>

      {!enabled && (
        <div className="panel-state">
          Program execution requires the configured headless product.
        </div>
      )}

      {enabled && state.loading && state.applied === null && (
        <div className="panel-state" role="status">
          Reading Applied Program and runner status…
        </div>
      )}

      {enabled && state.nonExecutable !== null && state.nonExecutable.programRevision === null && (
        <div className="panel-state" role="status">
          No Program is applied. Add steps and Apply to enable Execute. Manual control remains independent.
        </div>
      )}
      {enabled && state.nonExecutable !== null && state.nonExecutable.programRevision !== null && (
        <div className="program-feedback" role="alert" aria-label="Applied Program not executable">
          <p>
            The Applied Program of Scenario <strong>{state.nonExecutable.origin.scenarioId}</strong> is not
            executable in the active Deployment. It is kept unchanged; edit it and
            Apply again to run it.
          </p>
          <ul>
            {state.nonExecutable.unresolvedReferences.map((reference) => (
              <li key={`${reference.target.component_id}/${reference.target.command_target_id}`}>
                <code>{reference.target.component_id}</code>
                <code>/{reference.target.command_target_id}</code>
                {': '}
                {reference.reason.replaceAll('_', ' ')}
              </li>
            ))}
          </ul>
          {state.nonExecutable.affectedNodes.length > 0 && (
            <p>
              Affected steps: {state.nonExecutable.affectedNodes.join(', ')}
              {state.nonExecutable.affectedExecutionGroups.length > 0
                && `; groups: ${state.nonExecutable.affectedExecutionGroups.join(', ')}`}
            </p>
          )}
        </div>
      )}

      {enabled && state.observationError !== null && (
        <div className="program-feedback" role="status">
          Runtime facts are reconnecting automatically: {state.observationError}
        </div>
      )}

      {enabled && (
        <div className="program-runtime-grid">
          <div className="program-runtime-fact">
            <span>Applied Program</span>
            <strong>
              {state.applied?.scenarioId ?? state.nonExecutable?.origin.scenarioId ?? 'none'}
            </strong>
            <small>
              {state.applied
                ? shortIdentity(state.applied.programRevision)
                : state.nonExecutable !== null
                  ? (state.nonExecutable.programRevision === null ? 'no Program' : 'not executable in this Deployment')
                  : 'Apply a validated Draft before Execute.'}
            </small>
            {state.applied && (
              <a
                href="/api/program/applied"
                target="_blank"
                rel="noreferrer"
              >
                View Applied Program and Binding (JSON)
              </a>
            )}
          </div>
          <div className="program-runtime-fact">
            <span>Run state</span>
            <strong className={runEnd === null ? undefined : `run-end tone-${runEnd.tone}`}>
              {runEnd !== null
                ? runEnd.label
                : state.run
                  ? stateLabel(
                    state.run.state,
                    programMotionStopSettled(state.run, state.controls),
                  )
                  : state.runnerAvailable
                    ? 'idle'
                    : 'unavailable'}
            </strong>
            <small>
              {state.run
                ? `${runEnd === null ? '' : `${runEnd.text} · `}${displayRunId(controller.applicationStartId, state.run.capture.programRunId)} · revision ${state.run.runRevision}`
                : state.runnerAvailable
                  ? 'No run is active.'
                  : 'No current owner projection; execution state is unknown.'}
            </small>
          </div>
          <div className="program-runtime-fact">
            <span>Program in this run</span>
            <strong>{state.run?.capture.scenarioId ?? 'none'}</strong>
            <small>
              {state.run
                ? `${shortIdentity(state.run.capture.programRevision)} · fixed for this run`
                : 'Execute captures the Applied Program for the run.'}
            </small>
          </div>
          <div className="program-runtime-fact">
            <span>Motion</span>
            <strong>{motionSummary}</strong>
            <small>
              {state.run
                ? <NodeActivity
                    key={state.run.capture.programRunId}
                    statuses={state.run.nodeStatuses}
                  />
                : state.runnerAvailable
                  ? 'No run is active.'
                  : 'Runner unavailable: this never proves that robot work stopped.'}
            </small>
          </div>
        </div>
      )}

      {enabled && blockedReasons.length > 0 && (
        <section className="program-feedback" aria-label="Execute and Resume blocked">
          <span>Execute and Resume are blocked:</span>
          <ul>
            {blockedReasons.map((reason) => (
              <li key={`${reason.code}:${reason.component_id ?? reason.rule_id ?? reason.signal_id ?? ''}`}>
                {blockedReasonText(reason)}
              </li>
            ))}
          </ul>
        </section>
      )}

      {ordinaryMotionHeld ? (
        <div className="program-feedback" role="status">
          <span>Program motion stopped and held. Resume Motion replans from current state.</span>
        </div>
      ) : runReasonShown !== null && (
        <div className={`program-feedback${failureHold || graspNotConfirmed ? ' error-state' : ''}`} role="status">
          <span>
            {graspNotConfirmed ? <strong>{runReasonShown.title}</strong> : runReasonShown.title}
            {runReasonShown.message ? `: ${runReasonShown.message}` : ''}
            {runReasonShown.rows.map((row) => (
              <small key={row.label}>{` · ${row.label}: ${row.value}`}</small>
            ))}
            {runReasonShown.historyReference !== undefined && (
              <>
                {' · '}
                <ErrorHistoryLink reference={runReasonShown.historyReference} />
              </>
            )}
          </span>
        </div>
      )}
      {haltCause !== null && (
        <div className="program-feedback" role="status" aria-label="Halt cause">
          <span>{haltCause}</span>
        </div>
      )}
      {simulationHeld.map((node) => (
        <p key={`simulation.${node}`} className="inline-message severity-warning" role="status">
          {`Waiting for Run on ${node}: Simulation not playing. Play the simulation, then Run.`}
        </p>
      ))}
      {ioSourceUnavailable.map((transition) => (
        <p
          key={transition.nodeInstanceId}
          className="inline-message severity-warning"
          role="status"
        >
          {ioSourceUnavailableText(transition)}
        </p>
      ))}
      {enabled && recoveryOffer !== null && (
        <section
          ref={recoveryRef}
          tabIndex={-1}
          className={`runtime-control-section${recoveryCause === null ? '' : ' program-recovery-failed'}`}
          aria-labelledby="runtime-recovery-title"
        >
          <div className="runtime-control-heading">
            <div>
              <span>Current held attempt</span>
              <h3 id="runtime-recovery-title">Recovery</h3>
            </div>
            <code>offer {recoveryOffer.offerRevision}</code>
          </div>
          {recoveryCause !== null && <p className="program-recovery-cause">{recoveryCause}</p>}
          <p>
            {recoveryClassLabel(recoveryOffer)} · node{' '}
            <code>{recoveryOffer.nodeInstanceId}</code>
          </p>
          <ol className="program-recovery-steps">
            <li>
              <strong>Fix the cause.</strong>{' '}
              To correct its inputs, change a runtime value for this run under
              Advanced below, or edit the Draft: Apply then Resets the run, and
              Retry, Resume and Execute wait until the edits are Applied or
              Discarded.
            </li>
            {recovery !== null && (
              <li>
                <strong>Go on.</strong>
                {recovery.retry !== null && (
                  <RecoveryCommandRow
                    command={recovery.retry}
                    meaning={RECOVERY_COMMAND_MEANING.retry}
                    className="transport-group-resume"
                  />
                )}
                {recovery.continue !== null && (
                  <RecoveryCommandRow
                    command={recovery.continue}
                    meaning={recovery.continue.meaning ?? RECOVERY_COMMAND_MEANING.continue}
                    className="danger-button"
                  />
                )}
                <RecoveryCommandRow
                  command={recovery.reset}
                  meaning={RECOVERY_COMMAND_MEANING.reset}
                  className="transport-reset"
                />
              </li>
            )}
          </ol>
          <p className="hint">
            Retry limit {recoveryOffer.policy.maxRetries === 0
              ? 'Unlimited'
              : `${recoveryOffer.policy.maxRetries}`} · {recoveryOffer.retriesUsed} used
            {recoveryOffer.policy.allowIntervention ? '' : ' · intervention not allowed'}
          </p>
          {/* Kept visible but disabled: the backend path exists, but operator
              use is pending design (open point U10). */}
          <details>
            <summary title={MANUAL_RESULT_PENDING}>
              Stage a manual result (not available yet)
            </summary>
            <label className="runtime-control-field">
              <span>Output (JSON)</span>
              <textarea
                rows={2}
                disabled
                title={MANUAL_RESULT_PENDING}
                value={manualOutput}
                onChange={(event) => {
                  setManualOutput(event.currentTarget.value);
                  setManualError(null);
                }}
              />
            </label>
            {manualError && <p className="inline-message severity-error">{manualError}</p>}
            <div className="runtime-control-actions">
              {(['succeeded', 'failed'] as const).map((outcome) => (
                <button
                  key={outcome}
                  type="button"
                  disabled
                  title={MANUAL_RESULT_PENDING}
                  onClick={() => {
                    try {
                      const output = JSON.parse(manualOutput) as JsonValue;
                      setManualError(null);
                      stageManualResult(outcome, output);
                    } catch {
                      setManualError('Output must be valid JSON.');
                    }
                  }}
                >
                  Mark {outcome === 'succeeded' ? 'success' : 'failure'}
                </button>
              ))}
            </div>
          </details>
        </section>
      )}
      {enabled && operatorQuestions.map((question) => (
        <OperatorQuestionSection
          key={question.offerId}
          question={question}
          pending={state.controlPending}
          refusal={composerRefusalReason}
          answer={(optionId) => answerOperatorQuestion(question, optionId)}
        />
      ))}

      {/* Rarely needed tools, kept out of the way; they exist only during a
          run, so the section is shown only when it has content. */}
      {hasAdvanced && <details className="runtime-advanced">
        <summary>Advanced: runtime-control audit</summary>
      {controls !== null && controls.audit.length > 0 && (
        <details className="runtime-control-section">
          <summary>Recent runtime-control events ({controls.audit.length})</summary>
          {controls.audit[0].eventRevision > 1 && (
            <p>Earlier events are outside this recent window. Use Runtime / history for retained operational history.</p>
          )}
          <ol className="runtime-control-audit">
            {controls.audit.map((event) => {
              if (isMotionFailedAuditEvent(event)) {
                return (
                  <li key={event.eventRevision}>
                    <code>{event.eventRevision}</code>{' '}
                    <span className="inline-message severity-error">
                      {motionFailureTitle(event)}: {typedErrorText(event.facts.error, bodyLabel)}
                    </span>
                  </li>
                );
              }
              return (
                <li key={event.eventRevision}>
                  <code>{event.eventRevision}</code>{' '}
                  {ioSourceTransition(event)?.unavailable === true ? (
                    <span className="inline-message severity-warning">{ioSourceAuditText(event)}</span>
                  ) : takeoverFallbackText(event)
                    ?? ioSourceAuditText(event)
                    ?? simulationRefusalAuditText(event)
                    ?? programOperatorAuditText(event)
                    ?? actionLabel(event.kind)}
                </li>
              );
            })}
          </ol>
        </details>
      )}
      </details>}
    </section>
  );
}

/**
 * Compact viewport transport. It renders one owner-backed control column per
 * displayed Program scope and keeps whole-Program/cell commands separate.
 */
type ManualRecoveryOperation = NonNullable<
  RobotControlController['currentStatus']
>['manualOperations'][number];

/** Owner-projected recovery facts shared by the controls and their notices. */
function transportRecoveryFacts(
  program: ProgramRuntimeController,
  robot: RobotControlController,
  bodyLabel?: CollisionBodyLabel,
) {
  const { state, cycleState, cycleFailure } = program;
  const manualRecovery = robot.currentStatus?.manualOperations
    .filter(manualOperationRequiresRecovery) ?? [];
  // The backend's cell latch, derived from component states.
  const cellLatch = program.cellLatch?.latched === true ? program.cellLatch : null;
  const recoveryOffer = state.controls?.recoveryOffer;
  const runReasonStructured = state.run == null ? null : runReason(state.run, bodyLabel);
  // The held node's own failure first: parallel branches can hold several
  // nodes, and the run status names only the run's reason.
  const programRecoveryMessage = cycleFailureMessage(cycleFailure, bodyLabel)
    ?? (recoveryOffer == null ? null : structuredErrorText(typedErrorDisplay(recoveryOffer.reason, recoveryOffer.reason.origin, bodyLabel)))
    ?? (runReasonStructured === null ? null : structuredErrorText(runReasonStructured))
    ?? 'Review the backend recovery requirements before continuing.';
  const programRecovery = state.run?.state === 'intervention_required'
    && recoveryOffer != null && recoveryOffer.recoveryClass !== 'ordinary_operator_stop';
  const resetRequired = cycleState === 'terminal_awaiting_reset';
  return {
    manualRecovery,
    cellLatch,
    programRecovery,
    programRecoveryMessage,
    resetRequired,
  };
}

function manualRecoveryTarget(
  robot: RobotControlController,
  operation: ManualRecoveryOperation,
) {
  const nativeStatus = robot.currentStatus;
  const motionTarget = operation.controllableComponentId === undefined
    || operation.commandTargetId === undefined
    ? undefined
    : (robot.motionTargets ?? []).find((candidate) => (
      candidate.controllableComponentId === operation.controllableComponentId
      && candidate.commandTargetId === operation.commandTargetId
    ));
  const gripperTarget = operation.controllableComponentId === undefined
    || operation.commandTargetId === undefined
    ? undefined
    : (robot.gripperTargets ?? []).find((candidate) => (
      candidate.controllableComponentId === operation.controllableComponentId
      && candidate.commandTargetId === operation.commandTargetId
    ));
  const gripper = gripperTarget !== undefined
    || (motionTarget === undefined
      && nativeStatus?.directControlGripper != null
      && operation.payloadKind === 'capability_command');
  const target = gripper
    ? (gripperTarget ?? nativeStatus?.directControlGripper ?? undefined)
    : (motionTarget ?? nativeStatus?.directControl ?? undefined);
  return { motionTarget, gripperTarget, gripper, target };
}

/**
 * Select the exact addressed component in Robot Control for a manual
 * recovery. A gripper operation selects its owning motion target first; the
 * tool then follows. A tool component (merge 6) has no motion target: it is
 * selected itself, as the Components page does.
 */
export function selectManualRecoveryTarget(
  robot: RobotControlController,
  operation: ManualRecoveryOperation,
): void {
  const target = manualRecoveryTarget(robot, operation);
  const owningMotion = target.motionTarget
    ?? (target.target === undefined ? undefined : (robot.motionTargets ?? [])
      .find((candidate) => (
        candidate.controllableComponentId
          === target.target?.controllableComponentId
      )));
  if (owningMotion !== undefined) {
    robot.selectRobot(
      owningMotion.controllableComponentId,
      owningMotion.commandTargetId,
    );
  } else if (target.gripper && target.target !== undefined) {
    robot.selectRobot(target.target.controllableComponentId, '');
  }
  if (target.gripperTarget !== undefined) {
    robot.selectTool(target.gripperTarget.commandTargetId);
  }
  robot.selectMode(target.gripper ? 'gripper' : 'joint');
}

/** Run-end colour as notice severity: a cell fault is the error, the rest warn. */
const NOTICE_SEVERITY: Readonly<Record<PresentationTone, WorkbenchNotice['severity']>> = {
  ok: 'info',
  neutral: 'info',
  warning: 'warning',
  error: 'error',
};

function programResetAction(onReset: { run: () => void; disabled: boolean }): NoticeAction {
  return {
    id: 'reset',
    label: 'Reset',
    title: 'Reset the Program cycle, as Reset in the Program controls.',
    disabled: onReset.disabled,
    run: onReset.run,
  };
}

/**
 * Execution guidance as typed notices for the one notification stack.
 * Recovery conditions are errors carrying their existing guarded owner
 * actions (the single place those actions appear); they have no
 * acknowledgement and disappear when the owner reports recovery. A missing
 * control connection is reported once by the connection condition, not here.
 */
export function deriveTransportGuidance({
  bodyLabel,
  enabled,
  program,
  robot,
  observationTransport,
  motionActive,
  onOpenManualRecovery,
  onReviewProgramRecovery,
  onHideRejectedPose,
  onReset,
  io = null,
  nowMs = Date.now(),
}: {
  bodyLabel?: CollisionBodyLabel;
  enabled: boolean;
  program: ProgramRuntimeController;
  robot: RobotControlController;
  /** The pushed I/O samples (null: not known): an input wait shows its input's current value. */
  io?: readonly SignalSample[] | null;
  /** Wall time a wait's elapsed time counts to. */
  nowMs?: number;
  observationTransport?: ExecutionObservationTransportStatus;
  motionActive: boolean;
  onOpenManualRecovery?: (operation: ManualRecoveryOperation) => void;
  onReviewProgramRecovery: () => void;
  onHideRejectedPose?: () => void;
  /** The Program-panel Reset (same path and enabled state); null when unavailable. */
  onReset?: { run: () => void; disabled: boolean };
}): WorkbenchNotice[] {
  const notices: WorkbenchNotice[] = [];
  const phase = observationTransport?.phase;
  if (phase === 'synchronizing') {
    notices.push({
      id: 'observation.live-view',
      severity: 'info',
      domain: 'viewer',
      title: 'Live robot view synchronizing',
      message: observationTransport?.message
        ?? 'The current robot state is being reloaded for the active model.',
      busy: true,
    });
  } else if (phase === 'waiting') {
    notices.push({
      id: 'observation.live-view',
      severity: 'info',
      domain: 'viewer',
      title: 'Waiting for the live robot view',
      message: 'The displayed pose is not yet confirmed by the current runtime.',
      busy: true,
    });
  } else if (phase === 'reconnecting') {
    notices.push({
      id: 'observation.live-view',
      severity: 'error',
      domain: 'viewer',
      title: 'Live robot view disconnected',
      message: `${observationTransport?.message ?? 'The measured-state stream is reconnecting.'} The displayed pose is stale; do not rely on it.`,
      expectedDuringTransition: true,
      incidentKind: 'viewer_observation_stale',
    });
  }
  if (!enabled) return notices;
  const facts = transportRecoveryFacts(program, robot, bodyLabel);
  if (robot.currentStatus == null && phase !== 'no_robot_loaded') {
    notices.push({
      id: 'recovery.robot-status',
      severity: 'error',
      domain: 'recovery',
      title: 'Robot status unavailable',
      message: 'Last-known manual and cell recovery status is not current.',
    });
    return notices;
  }
  for (const operation of facts.manualRecovery) {
    const { gripper, target } = manualRecoveryTarget(robot, operation);
    notices.push({
      id: `recovery.manual.${operation.operationId}`,
      severity: 'error',
      domain: 'recovery',
      title: `Manual ${gripper ? 'gripper' : 'motion'} recovery required`,
      message: `${target?.controllableComponentId} / ${target?.commandTargetId}. ${
        (operation.terminalError === null ? null : typedErrorText(operation.terminalError, bodyLabel))
          ?? operation.state.replaceAll('_', ' ')
      }. Program Run remains blocked. Use Robot control → Reset operation, or Reset in the Program controls.`,
      actions: onOpenManualRecovery === undefined ? undefined : [{
        id: 'open-recovery',
        label: `Open ${gripper ? 'gripper' : 'robot'} recovery`,
        title: "Open this target's Robot panel. This does not reset or move the robot.",
        disabled: motionActive && robot.state.operation?.operationId !== operation.operationId,
        run: () => onOpenManualRecovery(operation),
      }],
    });
  }
  if (facts.cellLatch !== null) {
    // One error item for the latch; every active cause in its message.
    // Nothing here acknowledges or clears it: it clears by itself when every
    // component is healthy and idle.
    notices.push({
      id: 'cell.latch',
      severity: 'error',
      domain: 'recovery',
      title: latchSummary(facts.cellLatch) ?? 'Cell latched',
      // Each faulted component's "Component fault" alarm is shown inside
      // this item while the cell is latched: one item per failure.
      alarmSubjects: facts.cellLatch.causes
        .filter((cause) => cause.kind === 'fault')
        .map((cause) => ({
          definitionId: 'manyforge.runtime.component_fault',
          subjectId: cause.component_id,
        })),
      message: [
        ...facts.cellLatch.causes.map((cause) => `${latchCauseText(cause)}.`),
        'Program run and resume, nodes, manual motion and manual I/O are blocked.',
        'Fix each component with its own actions on the Components page; the latch clears by itself when every component is healthy and idle.',
      ].join(' '),
    });
  }
  if (facts.programRecovery) {
    notices.push({
      id: 'recovery.program',
      severity: 'error',
      domain: 'recovery',
      title: 'Program recovery required',
      alarmDefinitionIds: ['manyforge.program.operation_failure'],
      message: facts.programRecoveryMessage,
      actions: [{
        id: 'review-program-recovery',
        label: 'Review Program recovery',
        title: 'Open the Program recovery details and owner-offered actions.',
        run: onReviewProgramRecovery,
      }, ...(onHideRejectedPose === undefined ? [] : [{
        id: 'hide-rejected-pose',
        label: 'Hide rejected pose',
        title: 'Hide the rejected pose in the 3D viewer. The pause stays active.',
        run: onHideRejectedPose,
      }])],
    });
  } else if (facts.resetRequired) {
    // The run's own end reason names why it ended.
    const runEnd = program.state.run?.runEnd == null ? null : runEndPresentation(program.state.run.runEnd, bodyLabel);
    if (runEnd !== null) {
      notices.push({
        id: 'program.reset-required',
        severity: NOTICE_SEVERITY[runEnd.tone],
        domain: 'runtime',
        title: runEnd.text,
        message: 'Use Reset in the Program controls before another Execute.',
        actions: onReset === undefined ? undefined : [programResetAction(onReset)],
      });
    } else {
      notices.push({
        id: 'program.reset-required',
        severity: program.cycleFailure === null ? 'info' : 'error',
        domain: 'runtime',
        title: program.cycleFailure === null ? 'Program finished' : 'Run failed',
        message: program.cycleFailure === null
          ? 'Use Reset in the Program controls before another Execute.'
          : facts.programRecoveryMessage,
        // Red blocks the next Run until Reset, so it carries Reset.
        actions: program.cycleFailure === null || onReset === undefined
          ? undefined : [programResetAction(onReset)],
      });
    }
  }
  // An open operator question is answered where it is seen: one notice per
  // question, one action per option (OD-342), as in the run details.
  for (const question of program.state.controls?.operatorQuestions ?? []) {
    const refusal = program.composerRefusalReason;
    notices.push({
      id: `program.question.${question.offerId}`,
      severity: QUESTION_SEVERITY[question.severity],
      domain: 'runtime',
      title: `Question from ${question.nodeInstanceId}`,
      message: question.holdMotionGroupIds.length === 0
        ? question.message
        : `${question.message} Holds motion ${question.holdMotionGroupIds.join(', ')} until Run.`,
      actions: question.options.map((option) => ({
        id: `answer-${option.optionId}`,
        label: option.label,
        title: refusal ?? (option.result === 'failure' ? 'The node fails with this answer.' : undefined),
        disabled: program.state.controlPending !== null || refusal !== null,
        run: () => program.answerOperatorQuestion(question, option.optionId),
      })),
    });
  }
  const waiting = programWaitNotice(program, io, nowMs);
  if (waiting !== null) notices.push(waiting);
  return notices;
}

/** The running Program's active waits (OD-354); empty when nothing waits. */
function programWaitsShown(program: ProgramRuntimeController): ProgramWait[] {
  const { run, applied } = program.state;
  // The node statuses name nodes of the captured Program: read its tree only when it is the Applied one.
  if (run === null || applied === null || run.state !== 'running'
    || run.capture.programRevision !== applied.programRevision) return [];
  return activeProgramWaits(applied.program.tree, run.nodeStatuses);
}

/** What the running Program waits for (OD-354); null when nothing waits. */
function programWaitNotice(
  program: ProgramRuntimeController,
  io: readonly SignalSample[] | null,
  nowMs: number,
): WorkbenchNotice | null {
  const activeRun = program.state.run;
  if (activeRun?.state === 'stopping') {
    const peers = Object.values(activeRun.nodeWaitValues ?? {}).flatMap((wait) =>
      wait.kind === 'data_exchange' ? [`${wait.componentId} ${wait.operation}`] : []);
    if (peers.length > 0) {
      return {
        id: 'program.waiting',
        severity: 'info',
        domain: 'runtime',
        title: 'Stopping',
        message: '',
        pinnedLines: [...new Set(peers)].map((peer) => `Waiting for ${peer}`),
      };
    }
  }
  const waits = programWaitsShown(program);
  if (waits.length === 0) return null;
  const run = program.state.run!;
  const observation = { runningSinceUtcNs: run.nodeRunningSinceUtcNs, waitValues: run.nodeWaitValues, nowMs };
  return {
    id: 'program.waiting',
    severity: 'info',
    domain: 'runtime',
    title: 'Waiting',
    message: '',
    // Every active wait on its own line, always shown while it waits.
    pinnedLines: waits.map((wait) => programWaitLine(wait, io, observation)),
  };
}

/** Wall time, ticking each second while a shown wait counts its elapsed time. */
function useWaitClock(program: ProgramRuntimeController): number {
  const since = program.state.run?.nodeRunningSinceUtcNs;
  const counting = since !== undefined && programWaitsShown(program)
    .some((wait) => wait.nodeInstanceIds.some((id) => since[id] !== undefined));
  const [nowMs, setNowMs] = useState(() => Date.now());
  useEffect(() => {
    if (!counting) return undefined;
    setNowMs(Date.now());
    const timer = window.setInterval(() => setNowMs(Date.now()), 1000);
    return () => window.clearInterval(timer);
  }, [counting]);
  return nowMs;
}

/** Operator explanation for an automatically revealed All column. */
export function executionGroupFallbackMessage(fallback: ExecutionGroupFallback): string {
  switch (fallback) {
    case 'uncovered':
      return 'All is shown because the chosen groups leave some move, gripper or I/O nodes without a visible control.';
    case 'empty':
      return 'All is shown because the chosen visibility shows no group.';
    case 'membership_unavailable':
      return 'All is shown because group membership is unavailable: the current run was captured from a different Program revision than the Applied Program, so coverage is not inferred.';
  }
}

const NO_PROGRAM_RUNNING = 'No Program is running.';
const HALT_ACTIVE = 'Halt active. Press Execute to release it.';
// Speed changes are refused during an Apply (no motion runs then).
const APPLY_IN_PROGRESS = 'A Manager Apply is in progress.';
/** With no Program the All column stays: its Stop is Stop all (OP-3). */
const NO_PROGRAM_SELECTIONS: ProgramExecutionSelectionControls['groups'] = [{
  groupId: 'all',
  nodeCount: 0,
  heldNodeCount: 0,
  state: 'unavailable',
  stopAllowed: false,
  startAllowed: false,
  startUnavailableReason: 'program_run_not_active',
  resumeAllowed: false,
  resumeUnavailableReason: 'program_run_not_active',
  runtimeScaleSelector: null,
  runtimeScaleUnavailableReason: 'program_run_not_active',
  resourceIds: [],
  stoppedBy: null,
  stoppedByNodeInstanceId: null,
}];

/**
 * Execution groups of the Applied Program and which of them the Motion panel
 * shows: the Applied Program's viewer choice, so hiding a group takes effect
 * with Apply like any other Program change.
 */
function useTransportGroups(program: ProgramRuntimeController) {
  const { state } = program;
  const appliedSelections = useMemo(
    () => appliedExecutionSelectionRows(state.applied),
    [state.applied],
  );
  const capturedRevision = state.run?.capture.programRevision;
  // Applied membership describes the run only when the run captured that revision.
  const membershipKnown = state.applied !== null
    && (capturedRevision === undefined || capturedRevision === state.applied.programRevision);
  const scopes = useMemo(() => !membershipKnown || state.applied === null ? [] : executionGroupScopes(
    [state.applied.program.tree], Object.keys(state.applied.program.execution_groups ?? {}),
  ), [state.applied, membershipKnown]);
  const projectedSelections = state.controls?.executionSelections.groups;
  const selections = projectedSelections !== undefined && projectedSelections.length > 0
    ? projectedSelections
    : appliedSelections.length > 0 ? appliedSelections : NO_PROGRAM_SELECTIONS;
  const allGroup = selections.find((group) => group.groupId === 'all');
  const namedGroups = selections.filter((group) => group.groupId !== 'all');
  const display = executionGroupDisplay(
    selections.map((group) => group.groupId),
    state.applied?.program.viewer?.hidden_execution_groups,
    scopes,
  );
  const visibleGroups = selections.filter((group) => display.shown.includes(group.groupId));
  // Count deliberately hidden named groups; All is a coverage fallback, not a hidden-group badge.
  const hiddenGroupCount = namedGroups
    .filter((group) => !display.shown.includes(group.groupId)).length;
  // A group's motion components, from the Applied binding (rule hold scope).
  const groupMotionComponentIds = (groupId: string): string[] => {
    const targets = scopes.find((scope) => scope.groupId === groupId)?.motionTargetKeys ?? [];
    return [...new Set(targets.map((key) => key.split('/')[0]!))];
  };
  // Targets show as `component/target`, the Program's own references.
  const groupTitle = (groupId: string) => {
    const targets = scopes.find((scope) => scope.groupId === groupId)?.targetKeys ?? [];
    return targets.length === 0 ? groupId : `${groupId}: ${targets.join(', ')}`;
  };
  return {
    selections, allGroup, visibleGroups, hiddenGroupCount, fallback: display.fallback, groupTitle,
    groupMotionComponentIds,
  };
}

/** The Draft Program's choice of shown execution groups (a Program setting). */
export interface DraftGroupVisibility {
  /** The Draft's memberships, including "all". Never used for runtime admission. */
  scopes: ExecutionGroupScope[];
  hidden: string[] | undefined;
  /** The Draft's choice differs from the Applied Program's. */
  pendingApply: boolean;
  /** Undefined while the Draft cannot be edited. */
  onChange?: (hidden: string[]) => void;
}

/**
 * Motion panel settings, shown in the 3D viewer's settings panel. Displayed
 * groups are a Program setting (they take effect with Apply); layout and
 * confirmations are installation settings. Halt and Stop are never hidden or
 * confirmed away. Checkboxes show the saved preference; an automatically
 * revealed All is marked, never saved.
 */
export function MotionControlSettings({ groups }: { groups: DraftGroupVisibility | null }) {
  const composerSettings = useComposerSettings();
  const preferences = composerSettings.settings.motionPanel;
  const setPreferences = (change: Partial<ComposerSettings['motionPanel']>) => composerSettings.update(
    (current) => ({ ...current, motionPanel: { ...current.motionPanel, ...change } }),
  );
  const groupIds = groups?.scopes.map((scope) => scope.groupId) ?? [];
  const display = groups === null ? null : executionGroupDisplay(groupIds, groups.hidden, groups.scopes);
  const preferred = display?.preferred ?? [];
  const toggle = (groupId: string, visible: boolean) => {
    if (groups?.onChange === undefined) return;
    const change = executionGroupVisibilityChange(groupIds, groups.hidden, groups.scopes, groupId, visible);
    if ('hidden' in change) groups.onChange(change.hidden);
  };
  return (
    <div className="drows">
      {groups !== null && groupIds.length > 0 && (
        <fieldset
          aria-label="Displayed groups"
          disabled={groups.onChange === undefined}
        >
          <SettingsSubheading title="Displayed groups" scope="program" />
          {groups.scopes.map(({ groupId, hardwareNodeIds, targetKeys }) => {
            const reason = preferred.includes(groupId)
              ? executionGroupVisibilityUnavailableReason(groups.scopes, preferred.filter((id) => id !== groupId))
              : null;
            const automatic = groupId === 'all' && display?.fallback != null;
            return <label className="toggle-control" key={groupId} title={reason ?? undefined}>
              <input
                type="checkbox"
                checked={preferred.includes(groupId)}
                disabled={reason !== null}
                onChange={(event) => toggle(groupId, event.target.checked)}
              />
              <span title={groupId}>{groupId === 'all' ? 'All groups' : groupId}</span>
              {automatic && <span className="hint"> (shown automatically)</span>}
              <span className="hint" title="Move, gripper command and I/O output nodes">
                {hardwareNodeIds.length} hardware node{hardwareNodeIds.length === 1 ? '' : 's'}
                {targetKeys.length > 0 && ` · ${targetKeys.join(', ')}`}
              </span>
            </label>;
          })}
          {display?.fallback != null && (
            <span className="hint">
              {executionGroupFallbackMessage(display.fallback)} The saved choice is kept; check All to keep it shown.
            </span>
          )}
          {groups.pendingApply && <PendingApplyNote />}
          {groups.onChange === undefined && (
            <span className="hint">The Program Draft cannot be edited right now.</span>
          )}
        </fieldset>
      )}
      <fieldset aria-label="Layout and confirmations">
        <SettingsSubheading
          title="Layout and confirmations"
          scope="installation"
          onRestoreDefaults={() => composerSettings.restoreSection('motionPanel')}
        />
        <label>
          <span>Control width</span>
          <span className="dunit">
            <input
              type="range"
              min={MOTION_CONTROL_WIDTH_REM.min}
              max={MOTION_CONTROL_WIDTH_REM.max}
              step="0.25"
              value={preferences.controlWidthRem}
              onChange={(event) => setPreferences({ controlWidthRem: Number(event.target.value) })}
            />
            <output>{preferences.controlWidthRem.toFixed(2).replace(/\.00$/, '')} rem</output>
          </span>
        </label>
        <label className="toggle-control">
          <input
            type="checkbox"
            checked={preferences.confirmHalt}
            onChange={(event) => setPreferences({ confirmHalt: event.target.checked })}
          />
          <span>Confirm before halting the Program</span>
        </label>
        <label className="toggle-control">
          <input
            type="checkbox"
            checked={preferences.confirmReset}
            onChange={(event) => setPreferences({ confirmReset: event.target.checked })}
          />
          <span>Confirm before resetting a running or ended Program</span>
        </label>
      </fieldset>
    </div>
  );
}

// Every Reset option starts off each time the confirmation opens.
const NO_RESET_OPTIONS: Required<ProgramResetOptions> = {
  reloadInitialScene: false,
  resetRobotPosition: false,
  resetStoredValues: false,
};

/** The help text of the Reset stored values option (OD-393). */
export const RESET_STORED_VALUES_NOTE = 'Part dimensions, offsets and other values kept between runs return to the Program\'s initial values.';

/** What a Reset with these options leaves as it is, for the confirmation. */
export function resetKeptMessage(
  options: Pick<Required<ProgramResetOptions>, 'reloadInitialScene' | 'resetRobotPosition'>,
): string | null {
  if (options.reloadInitialScene && options.resetRobotPosition) return null;
  if (options.reloadInitialScene) return 'Robot positions stay as they are.';
  if (options.resetRobotPosition) return 'The Scene, carried objects and gripper state stay as they are.';
  return 'The Scene, carried objects, gripper state and robot positions stay as they are.';
}

// A manual operation in these states may move or is about to (OD-300).
const ACTIVE_OPERATION_STATES: ReadonlySet<OperationStateName> = new Set([
  'queued', 'resolving', 'planning', 'validating', 'prepared', 'dispatching', 'executing', 'stopping',
]);
const TERMINAL_RUN_STATES: ReadonlySet<ProgramRunStateName> = new Set(['stopped', 'succeeded', 'failed']);

// Memoized: the viewer renders it on every viewer render; it renders again
// only when one of its own inputs changes.
export const ProgramTransportControls = memo(function ProgramTransportControls({
  enabled,
  program,
  robot,
  authoringAdmissionAllowed = null,
  observationTransport,
  onOpenRuntimeHistory,
  onOpenRobotControls,
  onOpenViewerSettings,
  rosDiscovery,
  onHideRejectedPose,
  viewerPreviewActive = false,
  resetReloadRequest = 0,
}: {
  enabled: boolean;
  program: ProgramRuntimeController;
  robot: RobotControlController;
  /** Current Headless authoring admission; unknown leaves existing behavior unchanged. */
  authoringAdmissionAllowed?: boolean | null;
  observationTransport?: ExecutionObservationTransportStatus;
  onOpenRuntimeHistory?: () => void;
  onOpenRobotControls?: () => void;
  /** The gear opens the 3D viewer settings (which include these controls). */
  onOpenViewerSettings?: () => void;
  /** The running session's ROS network; absent when unknown. */
  rosDiscovery?: RosDiscoveryStatus;
  /** A Draft scene or target preview is visible in the viewer. */
  viewerPreviewActive?: boolean;
  onHideRejectedPose?: () => void;
  resetReloadRequest?: number;
}) {
  const bodyLabel = useContext(CollisionBodyLabelContext);
  const authoringAdmissionTooltip = useAuthoringAdmissionTooltip();
  const [detailsOpen, setDetailsOpen] = useState(false);
  const tcpHoldHistory = useRef(new ActiveTcpHoldHistory());
  const locallyStartedRun = useRef(false);
  const [resumeIntent, setResumeIntent] = useState<{
    runId: number; groupId: string | null; changes: ResumeTcpChange[]; error?: string;
  } | null>(null);
  useEffect(() => {
    const source = robot.controlSource;
    if (source == null) return;
    const onShellChange = () => {
      const transport = source.getShellSnapshot().transportStatus;
      if (transport !== 'connecting' && transport !== 'disconnected') return;
      tcpHoldHistory.current.clear();
      locallyStartedRun.current = false;
      setResumeIntent(null);
    };
    onShellChange();
    const unsubscribe = source.subscribeShell(onShellChange);
    return () => {
      unsubscribe();
    };
  }, [robot.controlSource]);
  const [haltIntent, setHaltIntent] = useState<'confirm' | null>(null);
  // The confirmed Halt's Stop all was refused or failed (the dialog says so).
  const [haltStopAllFailed, setHaltStopAllFailed] = useState(false);
  const haltRequest = useRef(0);
  // Reset during execution ends the run and restarts the tree, so it is
  // confirmed like Halt: motion stops first, the question comes after.
  const [resetIntent, setResetIntent] = useState<'stopping' | 'confirm' | 'automatic' | null>(null);
  const [resetSelection, setResetSelection] = useState(NO_RESET_OPTIONS);
  // Continue fails the held node; it is confirmed when the backend asks.
  const [continueIntent, setContinueIntent] = useState<
    Pick<CycleRecoveryOffer, 'offerId' | 'offerRevision' | 'nodeInstanceId'> | null
  >(null);
  // Installation settings; they never add a confirmation to Stop.
  const preferences = useComposerSettings().settings.motionPanel;
  const detailsButton = useRef<HTMLButtonElement>(null);
  const haltButton = useRef<HTMLButtonElement>(null);
  const resetButton = useRef<HTMLButtonElement>(null);
  const { state, cycleState } = program;
  // Run details reads the owner-admitted speeds only while it is open, and
  // again when the run advances; it never estimates one.
  const [admittedSpeeds, setAdmittedSpeeds] = useState<AdmittedSpeedsView>({ kind: 'no_run' });
  const detailsRunId = state.run?.capture.programRunId ?? null;
  const detailsRunRevision = state.run?.runRevision ?? null;
  const detailsStartId = program.applicationStartId;
  useEffect(() => {
    if (!detailsOpen) return undefined;
    if (detailsRunId === null) {
      setAdmittedSpeeds({ kind: 'no_run' });
      return undefined;
    }
    if (detailsStartId === null) {
      setAdmittedSpeeds({ kind: 'unavailable', reason: 'Execution owner identity is unavailable.' });
      return undefined;
    }
    const controller = new AbortController();
    setAdmittedSpeeds((current) => (current.kind === 'ready' && current.speeds.programRunId === detailsRunId
      ? current
      : { kind: 'loading' }));
    api.execution.admittedSpeeds(detailsRunId, detailsStartId, controller.signal).then(
      (speeds) => setAdmittedSpeeds({ kind: 'ready', speeds }),
      (error: unknown) => {
        if (controller.signal.aborted) return;
        setAdmittedSpeeds({ kind: 'unavailable', reason: error instanceof Error ? error.message : String(error) });
      },
    );
    return () => controller.abort();
  }, [detailsOpen, detailsRunId, detailsRunRevision, detailsStartId]);
  const {
    selections, allGroup, visibleGroups, hiddenGroupCount, fallback: groupFallback, groupTitle,
    groupMotionComponentIds,
  } = useTransportGroups(program);
  const selectionGroupPending = (
    groupId: string,
    kind: 'start-motion' | 'motion-stop' | 'resume-motion',
  ) => (
    state.selectionPending.some((request) => (
      request.kind === kind && request.groupIds.includes(groupId)
    ))
  );
  const runCapture = state.run?.capture;
  const runBinding = state.applied !== null && runCapture !== undefined
    && state.applied.programRevision === runCapture.programRevision
    && state.applied.programBinding.program_binding_id === runCapture.programBindingId
    ? state.applied.programBinding : null;
  const currentTcp = activeTcpSnapshot(runBinding, robot.tcpResumeStatus ?? null,
    runCapture?.graphRevision ?? '', runCapture?.retainedBundleId ?? '');
  // The Runner and TCP streams have no shared ordering
  // at Hold, so this GUI observation is not an exact hold-time TCP reading.
  const observedRun = robot.tcpResumeCycle?.run ?? null;
  const observedControls = robot.tcpResumeCycle?.runtimeControls ?? null;
  const resumeCycleMatches = robot.tcpResumeFresh === true && state.run !== null
    && observedRun !== null && observedControls !== null
    && observedRun.capture.programRunId === runCapture?.programRunId
    && observedRun.runRevision === state.run.runRevision
    && observedControls.programRunId === observedRun.capture.programRunId
    && observedControls.runRevision === observedRun.runRevision;
  const tcpSelections = resumeCycleMatches ? observedControls?.executionSelections.groups ?? [] : [];
  const heldTcpKeys = tcpSelections.filter((group) => (group.ordinaryHeldNodeCount ?? 0) > 0)
    .map((group) => `group:${group.groupId}`);
  const unknownTcpKeys = tcpSelections.filter((group) => group.ordinaryHeldNodeCount == null)
    .map((group) => `group:${group.groupId}`);
  if (resumeCycleMatches && observedRun?.state === 'halted') heldTcpKeys.push('full');
  else if (resumeCycleMatches && observedRun?.state === 'halting') unknownTcpKeys.push('full');
  // eslint-disable-next-line react-hooks/exhaustive-deps -- TCP hold history intentionally observes every commit.
  useEffect(() => {
    if (robot.tcpResumeConnectionLost === true) {
      tcpHoldHistory.current.clear();
      locallyStartedRun.current = false;
      setResumeIntent(null);
      return;
    }
    if (state.run === null) {
      locallyStartedRun.current = state.pending === 'run';
      return;
    }
    if (!resumeCycleMatches) return;
    tcpHoldHistory.current.observe(runCapture?.programRunId ?? null, heldTcpKeys, currentTcp, unknownTcpKeys,
      locallyStartedRun.current);
    locallyStartedRun.current = false;
  });
  const requestTcpResume = (key: string, groupId: string | null, send: () => void) => {
    const runId = runCapture?.programRunId;
    const changes = heldTcpKeys.includes(key) && !tcpHoldHistory.current.isOverlapping(heldTcpKeys, unknownTcpKeys)
      ? tcpHoldHistory.current.changes(key, currentTcp, runId) : [];
    if (runId !== undefined && changes.length > 0) setResumeIntent({ runId, groupId, changes });
    else send();
  };
  const motionActive = robotControlHasActiveOperation(robot.state);
  const programMotionRunning = ['running', 'intervention_required'].includes(state.run?.state ?? '');
  const programHalting = state.run?.state === 'halting';
  const programHalted = state.run?.state === 'halted';
  // Execute and Resume follow the backend's RunReadiness. The
  // GUI adds only the in-flight guard, the Applied Program the request names,
  // the Composer-side refusal (unapplied Draft, running assistant turn; not part of RunReadiness) and,
  // the Runner's own Run gate (scene preparation, Apply, runner).
  const readiness = program.readiness;
  // Another Program command in progress (any panel or client): the runner
  // refuses its commands meanwhile (OD-144). Stop, Stop all and Halt never
  // pass through the runner and are never held back by it.
  const runnerBusy = program.runnerBusyReason;
  const canRun = enabled
    && state.applied !== null
    && state.pending === null
    && program.composerRefusalReason === null
    && runnerBusy === null
    && program.runnerAllows('program_run')
    && readiness?.can_execute === true;
  const canResumeHalt = enabled
    && programHalted
    && state.pending === null
    && program.composerRefusalReason === null
    && runnerBusy === null
    && readiness?.can_resume === true;
  const readinessReasons = (readiness?.blocked_reasons ?? []).map(blockedReasonText);
  const runRefusalCode = program.runnerAllows('program_run') ? null : program.runnerRefusal('program_run');
  const runRefusal = runRefusalCode === null ? null : humanizeReasonCode(runRefusalCode);
  // Blocked only by components not enabled, Execute offers
  // to activate them first ("Activate components and execute?").
  const canActivateExecute = enabled
    && state.applied !== null
    && state.pending === null
    && program.composerRefusalReason === null
    && runnerBusy === null
    && program.runnerAllows('program_run')
    && program.activation.available;
  const authoringAdmissionBlocked = authoringAdmissionAllowed === false;
  const executeAdmissionBlocked = authoringAdmissionBlocked && !canResumeHalt;
  const canRunOrResume = canResumeHalt
    || (!authoringAdmissionBlocked && (canRun || canActivateExecute));
  const canReset = enabled
    && state.pending === null
    && state.selectionPending.length === 0
    && state.controlPending === null
    && runnerBusy === null
    && program.runnerAllows('program_reset');
  const allMotionQuiesced = state.runnerAvailable && executionSelectionIsQuiescent(allGroup);
  // OD-300: Stop all and Halt are enabled only when there is something to
  // stop. A status feed that is not current keeps both enabled: disabled
  // only ever means the cell said nothing is moving.
  const statusFeedCurrent = robot.statusFeedCurrent === true;
  const manualMotionActive = motionActive || (robot.currentStatus?.manualOperations ?? [])
    .some((operation) => ACTIVE_OPERATION_STATES.has(operation.state));
  // A claimed run is one Halt acts on: it freezes the Program and blocks new
  // manual moves. An already halted run has nothing more for Halt to do.
  const runClaimed = state.run !== null && !TERMINAL_RUN_STATES.has(state.run.state);
  const programMotionActive = cycleState === 'starting'
    || (runClaimed && !executionSelectionIsQuiescent(allGroup));
  const canStopAll = !statusFeedCurrent || manualMotionActive || programMotionActive;
  const canHalt = canStopAll || (runClaimed && !programHalted);
  // Paused on failed nodes: each active hold has its own offer and owns its
  // motion groups (a hold in no named group: every group no other hold
  // names). A group's Retry (in place of Run/Resume) and Continue (in place
  // of Stop) target the hold that owns it; the first hold in arrival order
  // wins when two hold the same group. The focused offer when it is no
  // hold (an operator Stop) keeps its Retry on every group, as it did before.
  const recoveryHolds = state.controls?.recoveryHolds ?? [];
  const focusedOffer = state.controls?.recoveryOffer ?? null;
  const operatorOffer = focusedOffer !== null
    && !recoveryHolds.some((hold) => hold.offer.offerId === focusedOffer.offerId)
    ? focusedOffer
    : null;
  // Retry and Continue let held motion continue: like a group's Run/Resume
  // they need motion_clear.
  const recoveryCommandAllowed = enabled
    && state.pending === null
    && state.controlPending === null
    && program.composerRefusalReason === null
    && runnerBusy === null
    && readiness?.motion_clear === true;
  const offerControls = (
    offer: CycleRecoveryOffer,
    interventionStopScope: ProgramInterventionStopScope,
    retryActionIds: readonly string[],
  ) => {
    // A disabled Retry still replaces Run/Resume: the pause must not be
    // bypassed, and its reason (e.g. containment not confirmed) is shown.
    const retryActions = offer.actions.filter(
      (action) => retryActionIds.includes(action.actionId),
    );
    const retryAction = retryActions.find((action) => action.enabled)
      ?? retryActions[0]
      ?? null;
    const continueAction = offer.actions.find(
      (action) => action.actionId === 'continue_with_failure',
    ) ?? null;
    return {
      offer,
      interventionStopScope,
      retryAction,
      canRetry: recoveryCommandAllowed && retryAction?.enabled === true,
      retryPending: retryAction !== null
        && state.controlPending === `recovery:${offer.offerId}:${retryAction.actionId}`,
      continueAction,
      canContinue: recoveryCommandAllowed && continueAction?.enabled === true,
      continuePending: state.controlPending === `recovery:${offer.offerId}:continue_with_failure`,
    };
  };
  const holdsControls = recoveryHolds.map((hold) => ({
    hold,
    ...offerControls(hold.offer, hold.interventionStopScope, FAILURE_RETRY_ACTION_IDS),
  }));
  const operatorControls = operatorOffer === null
    ? null
    : offerControls(operatorOffer, 'all', RETRY_ACTION_IDS);
  // A hold whose node is in no named group (['all']) owns every group that
  // no other hold names.
  const groupHold = (groupId: string) => holdsControls.find(
    (controls) => controls.hold.motionGroupIds.includes(groupId),
  ) ?? holdsControls.find(
    (controls) => controls.hold.motionGroupIds.length === 1
      && controls.hold.motionGroupIds[0] === 'all',
  ) ?? null;
  const heldNodeNames = recoveryHolds.map((hold) => hold.offer.nodeInstanceId).join(', ');
  const retryTitle = (controls: ReturnType<typeof offerControls>): string => {
    const { retryAction, offer } = controls;
    if (retryAction === null) return '';
    if (!retryAction.enabled) {
      if (retryAction.disabledReasonCode === 'program_halt_active') {
        return HALT_ACTIVE;
      }
      return retryAction.disabledReasonCode === 'failure_pause_containment_unconfirmed'
        ? 'Retry waits until stopping the Program\'s other motion is confirmed.'
        : `Retry is unavailable: ${(retryAction.disabledReasonCode ?? 'not allowed').replaceAll('_', ' ')}.`;
    }
    return runnerBusy ?? program.composerRefusalReason
      ?? (controls.interventionStopScope === 'own_groups'
        ? `Retry ${offer.nodeInstanceId} and let its groups continue.`
        : recoveryHolds.length > 1
          ? `Retry ${offer.nodeInstanceId} and let the Program's motion continue, except groups other held nodes own.`
          : `Retry ${offer.nodeInstanceId} and let all the Program's motion continue.`);
  };
  const continueTarget = continueIntent === null ? null : holdsControls.find((controls) => (
    controls.offer.offerId === continueIntent.offerId
    && controls.offer.offerRevision === continueIntent.offerRevision
  )) ?? null;
  const requestContinue = (controls: ReturnType<typeof offerControls>) => {
    if (!controls.canContinue || controls.continueAction === null) return;
    if (controls.continueAction.requiresConfirmation) {
      setContinueIntent({
        offerId: controls.offer.offerId,
        offerRevision: controls.offer.offerRevision,
        nodeInstanceId: controls.offer.nodeInstanceId,
      });
    } else {
      program.applyRecoveryAction(controls.offer, 'continue_with_failure');
      setDetailsOpen(false);
    }
  };
  // A group Stop is available whenever there is a run to stop: nothing in
  // progress (starting, another command, an earlier Stop or Halt, a
  // connection that is not current) holds it back. While a Halt or a Forced
  // Program End ends the run, the owner answers a motion Stop with no effect.
  // Stop all (the All column) and Halt name no run: they are always available.
  const runToStop = programMotionRunning || programHalting
    || state.run?.state === 'stopping';

  // Ask only once every motion group has stopped (no groups: nothing moves).
  // A completed Halt has already contained all motion; while it settles,
  // wait for it rather than sending a motion Stop the owner would refuse.
  // A run with nothing left to stop (ended, or none) is settled too.
  const motionSettled = allGroup === undefined || allMotionQuiesced || programHalted
    || !runToStop;
  useEffect(() => {
    if (resetIntent === 'stopping' && motionSettled) setResetIntent('confirm');
    if (resetIntent === 'automatic' && motionSettled) {
      setResetIntent(null);
      void program.reset();
    }
  }, [motionSettled, program, resetIntent]);

  const executionActive = cycleState === 'running' || programMotionRunning;
  // Name the Motion-panel button that continues the run, as it is labelled
  // there: Run for a group not started yet, Resume for a stopped one.
  const continueStates = new Set(selections.map((group) => group.state));
  const continueLabel = continueStates.has('held') && continueStates.has('ready')
    ? 'Run or Resume'
    : continueStates.has('held') ? 'Resume' : 'Run';
  // Idle, Reset restores only what its options select (possibly nothing), so it always asks.
  const idleReset = cycleState === 'idle_after_reset' && !executionActive;
  // A finished, stopped or failed run asks too when Reset confirmation is on,
  // so its options can be chosen in the same step.
  const endedReset = cycleState === 'terminal_awaiting_reset' && !executionActive;
  const positionAvailability = program.resetRobotPositionAvailability;
  const positionAvailable = positionAvailability?.available === true;
  const positionUnavailableReason = positionAvailability === null
    ? 'The backend does not report whether robot positions can be reset.'
    : positionAvailability.reason !== null && Object.hasOwn(ERROR_CATALOG, positionAvailability.reason)
      ? ERROR_CATALOG[positionAvailability.reason][1]
      : positionAvailability.reason;
  // Reload needs an applied Program: with none there is no initial scene.
  const reloadAvailable = state.applied !== null;
  const handledReloadRequest = useRef(0);
  useEffect(() => {
    if (resetReloadRequest === 0 || resetReloadRequest === handledReloadRequest.current) return;
    handledReloadRequest.current = resetReloadRequest;
    setResetSelection({ ...NO_RESET_OPTIONS, reloadInitialScene: true });
    setResetIntent('confirm');
  }, [resetReloadRequest]);
  const reloadUnavailableReason = reloadAvailable
    ? null
    : 'No applied Program is available, so there is no initial scene to reload. Load a Scenario first.';
  // Stored values exist only for the applied Program's persistent keys.
  const appliedPersistentKeys = (state.applied?.program.blackboard?.keys ?? [])
    .some((key) => key.persistence === 'persistent');
  const storedValuesUnavailableReason = appliedPersistentKeys
    ? null
    : 'The applied Program has no persistent keys, so there are no stored values to reset.';
  const resetSelectionApplied = {
    reloadInitialScene: reloadAvailable && resetSelection.reloadInitialScene,
    resetRobotPosition: positionAvailable && resetSelection.resetRobotPosition,
    resetStoredValues: appliedPersistentKeys && resetSelection.resetStoredValues,
  };
  const resetKept = resetKeptMessage(resetSelectionApplied);
  const confirmReset = preferences.confirmReset;
  const requestProgramReset = async () => {
    if (!canReset) return;
    setResetSelection(NO_RESET_OPTIONS);
    // A stopped manual move always asks: the window offers its own reset.
    if (idleReset || (stoppedManualMoves.length > 0 && !executionActive)) {
      setResetIntent('confirm');
      return;
    }
    if (!executionActive) {
      if (endedReset && confirmReset) setResetIntent('confirm');
      else void program.reset();
      return;
    }
    if (!motionSettled) {
      setResetIntent(confirmReset ? 'stopping' : 'automatic');
      if (programHalting) return;
      const accepted = await program.stopMotion(['all']);
      if (!accepted) setResetIntent(null);
      return;
    }
    if (confirmReset) setResetIntent('confirm');
    else void program.reset();
  };

  const requestProgramHalt = () => {
    // Stop all goes out at once, unconfirmed; the question that follows is
    // only about halting the Program. A refused Stop all does not end the
    // Halt: the question still follows and says so. Cancel leaves the
    // Program's groups stopped, ready for Resume. With the confirmation off,
    // Halt follows at once (both are idempotent; nothing waits).
    // With no run claimed, Halt equals Stop all (R2): nothing to confirm.
    const request = ++haltRequest.current;
    setHaltStopAllFailed(false);
    void program.stopAll().then((accepted) => {
      if (!accepted && haltRequest.current === request) setHaltStopAllFailed(true);
    });
    if (preferences.confirmHalt && runClaimed) setHaltIntent('confirm');
    else void program.halt();
  };
  const nativeStatus = robot.currentStatus;
  const {
    manualRecovery,
    cellLatch,
    programRecovery,
    resetRequired,
  } = transportRecoveryFacts(program, robot);
  const recoveryRequired = manualRecovery.length > 0 || cellLatch !== null || programRecovery;
  const stoppedManualMoves = manualRecovery.map((operation) => {
    const { target } = manualRecoveryTarget(robot, operation);
    return { operation, name: target === undefined
      ? `operation ${operation.operationId}`
      : `${target.controllableComponentId} / ${target.commandTargetId}` };
  });
  const groupScaleStopAffects = (groupId: string): boolean => {
    if (['stopping', 'halting'].includes(state.run?.state ?? '') || state.pending === 'stop-all') return true;
    if (selections.some((group) => group.groupId === groupId && group.state === 'stopping')) {
      return true;
    }
    return state.selectionPending.some((request) => (
      request.kind === 'motion-stop'
      && (groupId === 'all'
        || request.groupIds.includes(groupId)
        || request.groupIds.includes('all'))
    ));
  };
  const blockedReason = !enabled
    ? 'Control status unavailable. Commands are disabled until a current backend status is received.'
    : manualRecovery.length > 0
      ? 'A stopped manual operation blocks the cell. Press Reset operation in Robot control, or Reset here.'
      : cellLatch !== null
        ? latchSummary(cellLatch)
        : programRecovery
          ? 'The Program requires recovery. Review the current owner-offered actions.'
          : resetRequired ? 'Reset the Program before starting another run.'
            : nativeStatus == null
              ? observationTransport?.phase === 'no_robot_loaded'
                ? 'No robot loaded'
                : 'Robot status unavailable. Last-known manual and cell recovery status is not current.' : null;
  const openManualRecovery = (operation: ManualRecoveryOperation) => {
    selectManualRecoveryTarget(robot, operation);
    onOpenRobotControls?.();
    // Once the panel is shown, put the focus on its Reset operation.
    requestAnimationFrame(() => requestOpenSettings('robot-recovery'));
  };
  const briefIoSource = useBriefIoSourceUnavailable(
    program.state.run?.capture.programRunId ?? null,
    program.state.run === null ? null : program.state.controls?.runtimeControls?.audit ?? null,
  );
  // OD-652: one brief warning per History blend-miss record of the run.
  const historyMark = useSyncExternalStore(
    robot.controlSource?.subscribeHistory ?? NO_HISTORY_SUBSCRIPTION,
    robot.controlSource?.getHistoryMark ?? NO_HISTORY_MARK,
    robot.controlSource?.getHistoryMark ?? NO_HISTORY_MARK,
  );
  const briefBlendMiss = useBriefBlendMiss(program.state.run?.capture.programRunId ?? null, historyMark);
  usePublishWorkbenchNotices('program-blend-miss', briefBlendMiss);
  usePublishWorkbenchNotices('program-io-source', briefIoSource === null ? [] : [briefIoSource]);
  const briefTakeover = useBriefTakeoverFallback(
    program.state.run?.capture.programRunId ?? null,
    program.state.run === null ? null : program.state.controls?.runtimeControls?.audit ?? null,
  );
  usePublishWorkbenchNotices('program-takeover', briefTakeover === null ? [] : [briefTakeover]);
  // The Program command in flight names itself until its pushed state arrives.
  const runtimeOperation = state.pending === null ? null : RUNTIME_OPERATIONS[state.pending] ?? null;
  const activationOperation = program.activation.flow !== null && program.activation.flow.phase !== 'offered'
    && program.activation.flow.phase !== 'failed' ? ACTIVATE_OPERATION : null;
  const resetLabel = resetIntent === 'stopping' || resetIntent === 'automatic' ? 'Stopping'
    : state.pending === 'reset' ? busyLabel(runtimeOperation, 'reset', 'Reset')
      : cycleState === 'resetting' || state.controlPending?.endsWith(':reset_cycle') ? 'Resetting' : 'Reset';
  // The Recovery block in Program run details offers the focused offer's
  // Motion-panel Retry and Continue and the Program-panel Reset: the same
  // handlers and enabled state, each disabled one with its reason.
  const focusedHoldControls = focusedOffer === null ? undefined : holdsControls.find(
    (controls) => controls.offer.offerId === focusedOffer.offerId,
  );
  const focusedControls = focusedHoldControls ?? operatorControls;
  const recoveryCommands: ProgramRecoveryCommands | null = focusedControls === null ? null : {
    retry: focusedControls.retryAction === null ? null : {
      label: focusedControls.retryPending ? 'Retrying' : 'Retry',
      enabled: focusedControls.canRetry,
      reason: focusedControls.canRetry ? null : retryTitle(focusedControls),
      run: () => {
        if (focusedControls.canRetry && focusedControls.retryAction !== null) {
          program.applyRecoveryAction(focusedControls.offer, focusedControls.retryAction.actionId);
          // Close Program run details so the operator can follow the execution.
          setDetailsOpen(false);
        }
      },
    },
    // Continue exists only for a failure hold, as in the Motion panel.
    continue: focusedHoldControls?.continueAction == null ? null : {
      label: focusedHoldControls.continuePending ? 'Continuing' : 'Continue',
      enabled: focusedHoldControls.canContinue,
      reason: focusedHoldControls.canContinue ? null
        : runnerBusy ?? program.composerRefusalReason
          ?? (focusedHoldControls.continueAction.enabled ? null
            : focusedHoldControls.continueAction.disabledReasonCode === 'program_halt_active' ? HALT_ACTIVE
            : `Continue is unavailable: ${(focusedHoldControls.continueAction.disabledReasonCode ?? 'not allowed').replaceAll('_', ' ')}.`),
      run: () => requestContinue(focusedHoldControls),
    },
    reset: {
      label: resetLabel,
      enabled: canReset && resetIntent === null,
      reason: canReset ? null : runnerBusy ?? 'Reset is unavailable in the current backend control state.',
      run: () => { void requestProgramReset(); },
    },
  };
  // "Review Program recovery" opens Program run details on the Recovery
  // block, after the overlay has focused its close button.
  const recoverySection = useRef<HTMLElement>(null);
  const [focusRecovery, setFocusRecovery] = useState(false);
  useEffect(() => {
    if (!focusRecovery || !detailsOpen) return;
    window.requestAnimationFrame(() => {
      setFocusRecovery(false);
      recoverySection.current?.scrollIntoView?.({ block: 'start' });
      recoverySection.current?.focus({ preventScroll: true });
    });
  }, [detailsOpen, focusRecovery]);
  // The pushed I/O samples, for the current value of an input wait.
  const pushedIo = () => robot.controlSource?.getCellState().io ?? null;
  const io = useSyncExternalStore(robot.controlSource?.subscribeCellState ?? subscribeNothing, pushedIo, pushedIo);
  const waitClockMs = useWaitClock(program);
  usePublishWorkbenchNotices('transport', deriveTransportGuidance({
    bodyLabel,
    enabled,
    program,
    robot,
    io,
    nowMs: waitClockMs,
    observationTransport,
    motionActive,
    onOpenManualRecovery: onOpenRobotControls === undefined ? undefined : openManualRecovery,
    onHideRejectedPose,
    onReviewProgramRecovery: () => {
      setDetailsOpen(true);
      setFocusRecovery(true);
    },
    onReset: { run: () => { void requestProgramReset(); }, disabled: !canReset || resetIntent !== null },
  }));
  // Keep the control panels at their established sizes. Only the center
  // guidance track is elastic; additional Motion groups widen the left panel
  // by exactly one control column plus its inter-column gap.
  const motionPanelWidthRem = visibleGroups.length === 0
    ? 12.725
    : (visibleGroups.length * preferences.controlWidthRem)
      + (Math.max(0, visibleGroups.length - 1) * 0.35)
      + 0.725;

  return (
    <>
      <div
        className="viewer-transport"
        aria-label="Program and motion controls"
        style={{
          '--viewer-transport-column-width': `${preferences.controlWidthRem}rem`,
          '--viewer-transport-motion-panel-width': `${motionPanelWidthRem}rem`,
        } as CSSProperties}
      >
        <div className="transport-control-layout">
          <section className="transport-motion-panel" aria-label="Motion controls">
            <h3 className="transport-panel-title">Motion</h3>
            {groupFallback !== null && (
              <p className="hint" role="status">{executionGroupFallbackMessage(groupFallback)}</p>
            )}
            <div className="transport-group-grid" aria-label="Motion group controls">
          {visibleGroups.length === 0 && (
            // Never without a Program: its All column stays (Stop all, OP-3).
            <p className="transport-groups-empty">
              No command groups are displayed. Open Settings to choose one.
            </p>
          )}
          {visibleGroups.map((group) => {
            const stopPending = selectionGroupPending(group.groupId, 'motion-stop');
            // Run and Resume are one command: release the group's never-started
            // and stopped work. Only the label differs.
            const releasePending = selectionGroupPending(group.groupId, 'start-motion')
              || selectionGroupPending(group.groupId, 'resume-motion');
            const selectionTransitionPending = state.selectionPending.length > 0;
            // Stop is available whenever there is a run to stop; a group
            // already held, or not yet started, has none. A repeated press
            // sends another Stop.
            // The All column's Stop is Stop all: it names no run and is
            // always available (with no Program it stops manual moves).
            const allColumn = group.groupId === 'all';
            const noProgramColumn = group === NO_PROGRAM_SELECTIONS[0];
            const canGroupStop = allColumn ? canStopAll : (runToStop
              && group.state !== 'held'
              && group.state !== 'ready');
            // A rule hold whose scope meets this group gates its Run/Resume,
            // Retry and Continue (the kernel refuses them with `rule_holds`).
            const ruleHold = ruleHoldMeeting(readiness?.blocked_reasons ?? [],
              groupMotionComponentIds(group.groupId));
            const canGroupRelease = enabled
              && state.runnerAvailable
              && cycleState === 'running'
              && programMotionRunning
              && state.pending === null
              && !selectionTransitionPending
              && group.resumeAllowed
              && !releasePending
              && state.controlPending === null
              && program.composerRefusalReason === null
              && runnerBusy === null
              && readiness?.motion_clear === true
              && ruleHold === null;
            const releaseLabel = group.state === 'ready' ? 'Run' : 'Resume';
            // Resume follows the recorded hold: while the group's Stop still
            // settles (Kernel stopping, or its hold not yet recorded), it shows
            // a disabled "Stopping…" rather than an action the Runner refuses.
            const stopSettling = group.state === 'stopping'
              || group.resumeUnavailableReason === 'selected_motion_stop_settling';
            // The hold that owns this group takes its Retry and Continue. A group
            // no hold owns takes an operator Stop's Retry when it has one;
            // otherwise a stopped or held group waits while any hold is active.
            // A running group keeps its ordinary state.
            const owner = groupHold(group.groupId);
            const retryTarget = owner ?? operatorControls;
            const retry = retryTarget?.retryAction ?? null;
            const canRetryGroup = retryTarget?.canRetry === true && ruleHold === null;
            const retryPending = retryTarget?.retryPending === true;
            const waitsForHold = owner === null
              && recoveryHolds.length > 0
              && (group.state === 'held' || group.state === 'ready');
            const scale = program.groupRuntimeScales[group.groupId];
            const scaleAvailable = enabled
              && blockedReason === null
              && state.applied !== null
              && state.run !== null
              && state.controls !== null
              && program.runnerAllows('runtime_scale')
              && !groupScaleStopAffects(group.groupId)
              && group.state !== 'stopping'
              && !program.applyInProgress
              && scale?.status?.supported === true
              && scale.status.frozen === false;
            const scaleReason = (program.applyInProgress ? APPLY_IN_PROGRESS : null)
              ?? scale?.error
              ?? group.runtimeScaleUnavailableReason
              ?? (scale?.status?.reason ? typedErrorText(scale.status.reason) : null)
              ?? 'The group has no qualified runtime velocity control.';
            const requestedScale = scale?.draft ?? scale?.status?.requestedScale ?? 1;
            const effectiveScale = scale?.status?.effectiveScale ?? null;
            const effectiveDiffers = effectiveScale !== null
              && Math.abs(effectiveScale - requestedScale) > 0.005;
            const effectiveMixed = effectiveScale === null
              && scale?.status !== null
              && scale?.status !== undefined
              && (scale.status.applicationState === 'applied'
                || scale.status.activeOperationId !== null
                || ['running', 'mixed'].includes(group.state));
            const scaleOutput = scaleAvailable
              ? `${Math.round(requestedScale * 100)}%${effectiveDiffers || effectiveMixed ? '*' : ''}`
              : '—';
            return (
              <section
                className="transport-group-column"
                key={group.groupId}
                aria-label={`${group.groupId} controls`}
              >
                <button
                  type="button"
                  className="transport-group-resume"
                  disabled={retry !== null ? !canRetryGroup : waitsForHold || stopSettling || !canGroupRelease}
                  title={noProgramColumn
                    ? NO_PROGRAM_RUNNING
                    : ruleHold !== null
                    ? ruleHoldsMessage(ruleHold.rule_id ?? null)
                    : retry !== null && retryTarget !== null
                    ? retryTitle(retryTarget)
                    : waitsForHold
                      ? `${group.groupId} waits for held node${recoveryHolds.length > 1 ? 's' : ''} ${heldNodeNames}: Retry or Continue ${recoveryHolds.length > 1 ? 'them' : 'it'} first.`
                      : stopSettling
                        ? `${group.groupId} is stopping: Resume is available once its Stop has settled.`
                      : canGroupRelease
                        ? `${releaseLabel} ${group.groupId}: its stopped and not-yet-started motion continues.`
                        : group.state === 'running'
                          ? `${group.groupId} motion is running.`
                          : runnerBusy ?? program.composerRefusalReason
                            ?? (group.resumeUnavailableReason === 'program_halt_active' ? HALT_ACTIVE
                              : group.resumeUnavailableReason?.replaceAll('_', ' '))
                            ?? `${releaseLabel} is unavailable for this group.`}
                  onClick={() => {
                    if (retryTarget !== null && retry !== null) {
                      if (canRetryGroup) program.applyRecoveryAction(retryTarget.offer, retry.actionId);
                    } else if (!waitsForHold && !stopSettling && canGroupRelease) {
                      requestTcpResume(`group:${group.groupId}`, group.groupId, () => { void program.resumeMotion([group.groupId]); });
                    }
                  }}
                >{retry !== null ? (retryPending ? 'Retrying' : 'Retry')
                  : releasePending ? (group.state === 'ready' ? 'Starting' : 'Resuming')
                    : stopSettling ? 'Stopping…'
                    : group.state === 'running' ? 'Running' : releaseLabel}</button>
                {owner?.continueAction != null ? (
                  <button
                    type="button"
                    className="danger-button transport-group-stop"
                    disabled={!owner.canContinue || ruleHold !== null}
                    title={(ruleHold === null ? undefined : ruleHoldsMessage(ruleHold.rule_id ?? null)) ?? runnerBusy
                      ?? (owner.continueAction.disabledReasonCode === 'program_halt_active' ? HALT_ACTIVE : 'Continuing fails the node')}
                    aria-label={`Continue ${group.groupId}: fail held node ${owner.offer.nodeInstanceId}`}
                    onClick={() => requestContinue(owner)}
                  >{owner.continuePending ? 'Continuing' : 'Continue'}</button>
                ) : (
                  <button
                    type="button"
                    className="danger-button transport-group-stop"
                    disabled={!canGroupStop}
                    title={allColumn
                      ? canStopAll
                        ? 'Stop all motion in the cell, manual moves included, without resetting the Program. Every group stays stopped until Resume.'
                        : 'Nothing is moving.'
                      : canGroupStop
                      ? `Stop motion in ${group.groupId} without resetting the Program.`
                      : group.state === 'held'
                        ? 'This group is already stopped.'
                        : 'Stop is unavailable for this group.'}
                    onClick={() => {
                      if (allColumn) void program.stopAll();
                      else void program.stopMotion([group.groupId]);
                    }}
                  >{allColumn
                    ? (state.pending === 'stop-all' || group.state === 'stopping' ? 'Stopping' : 'Stop')
                    : stopPending || group.state === 'stopping' ? 'Stopping'
                      : 'Stop'}</button>
                )}
                <label className="transport-group-scale" title={scaleAvailable
                  ? `Scale current and subsequent moves for ${group.groupId}.`
                    + (effectiveDiffers
                      ? ` Requested ${Math.round(requestedScale * 100)}%; effective ${Math.round(effectiveScale! * 100)}%.`
                      : effectiveMixed
                        ? ' Effective member scales are mixed or not yet settled.'
                        : '')
                  : noProgramColumn ? NO_PROGRAM_RUNNING : scaleReason}
                >
                  <span>Velocity</span>
                  <input
                    type="range"
                    min="0"
                    max="1"
                    step="0.01"
                    value={requestedScale}
                    disabled={!scaleAvailable}
                    onChange={(event) => program.setGroupRuntimeScale(group.groupId, Number(event.target.value))}
                    onPointerUp={() => program.commitGroupRuntimeScale()}
                    onKeyUp={() => program.commitGroupRuntimeScale()}
                    onBlur={() => program.commitGroupRuntimeScale()}
                  />
                  <output
                    aria-busy={scale?.pending || undefined}
                    aria-label={`Requested velocity ${scaleOutput}`}
                  >{scale?.pending ? '…' : scaleOutput}</output>
                </label>
                {group.stoppedBy === 'program' ? (
                  <span
                    className="transport-group-name"
                    role="status"
                    title={`Stopped by Program node ${group.stoppedByNodeInstanceId} · waits for Run`}
                  >
                    {`${group.groupId} · by Program`}
                  </span>
                ) : (
                  <span className="transport-group-name" title={groupTitle(group.groupId)}>
                    {group.groupId === 'all' ? 'All groups' : group.groupId}
                  </span>
                )}
              </section>
            );
          })}
            </div>
          </section>
          <section className="transport-unique-column" aria-label="Program and cell controls">
          <h3 className="transport-panel-title">Program</h3>
          <button
            type="button"
            className="transport-run transport-unique-control"
            disabled={!canRunOrResume || program.activation.flow !== null}
            title={executeAdmissionBlocked
              ? authoringAdmissionTooltip
              : busyReason(runtimeOperation) ?? busyReason(activationOperation) ?? (canResumeHalt
                ? 'Resume the halted Program tree. Motion stays stopped until Run or Resume in the Motion panel.'
                : canRun
                  ? 'Execute the exact Applied Program without starting robot motion.'
                  : canActivateExecute
                    ? `Activate the components that are not enabled, then execute the Program once.\n${readinessReasons.join('\n')}`
                    : runnerBusy ?? program.composerRefusalReason
                      ?? (readinessReasons.length > 0 ? readinessReasons.join('\n') : null)
                      ?? runRefusal
                      ?? blockedReason
                      ?? (readiness === null
                        ? "Execute readiness unavailable: the execution host's state can't be read."
                        : 'Execute requires an Applied Program.'))}
            onClick={() => {
              if (canResumeHalt) requestTcpResume('full', null, () => { void program.resumeHalt(); });
              else if (canRun) void program.run();
              else program.activation.open();
            }}
          >{state.pending === 'run' || state.pending === 'resume-halt'
            ? busyLabel(runtimeOperation, ['run', 'resume-halt'], 'Execute')
            : canResumeHalt
              ? 'Execute'
              : cycleState === 'starting'
                ? 'Executing'
                : programMotionRunning ? 'Executing' : 'Execute'}</button>
          <button
            ref={haltButton}
            type="button"
            className="danger-button transport-full-stop transport-unique-control"
            disabled={!canHalt}
            title={canHalt
              ? 'Stop all motion in the cell, then halt Program execution.'
              : 'Nothing is running.'}
            onClick={requestProgramHalt}
          >{haltIntent !== null || programHalting ? 'Halting' : 'Halt'}</button>
          <button
            ref={resetButton}
            type="button"
            className={canReset ? 'transport-reset transport-unique-control meaningful' : 'transport-reset transport-unique-control'}
            disabled={!canReset || resetIntent !== null}
            title={busyReason(runtimeOperation) ?? (canReset
              ? stoppedManualMoves.length > 0 && !executionActive
                ? 'Clear the stopped manual operation, or reset the Program too.'
                : resetRequired ? 'Reset the completed Program cycle.'
                : executionActive
                  ? 'Stop all Program motion, then confirm ending this run and resetting the Program.'
                  : idleReset ? 'Reload the initial Scene or reset robot positions.'
                    : 'Reset the current Program cycle using its exact owner evidence.'
              : runnerBusy ?? 'Reset is unavailable in the current backend control state.')}
            onClick={() => { void requestProgramReset(); }}
          >{resetLabel}</button>
          <div className="transport-unique-icons">
            <button
              ref={detailsButton}
              type="button"
              className="icon-button transport-unique-icon"
              data-recovery-required={enabled && recoveryRequired || undefined}
              aria-label="Program run information"
              title={blockedReason ?? 'Program and cell run information'}
              onClick={() => setDetailsOpen(true)}
            >i</button>
            <button
              type="button"
              className="icon-button transport-unique-icon transport-settings-button"
              aria-label={hiddenGroupCount > 0
                ? `Open viewer settings; ${hiddenGroupCount} command groups hidden`
                : 'Open viewer settings'}
              title={viewerPreviewActive
                ? 'A Draft scene or target preview is visible. Open the viewer settings for layer details.'
                : '3D viewer settings'}
              disabled={onOpenViewerSettings === undefined}
              onClick={onOpenViewerSettings}
            >
              <span className="transport-settings-glyph" aria-hidden="true">⚙</span>
              {hiddenGroupCount > 0 && (
                <span
                  className="transport-hidden-group-count"
                  aria-hidden="true"
                >{hiddenGroupCount}</span>
              )}
              {viewerPreviewActive && hiddenGroupCount === 0 && (
                <span className="viewer-preview-dot" aria-hidden="true" />
              )}
            </button>
          </div>
          </section>
        </div>
      </div>
      <OverlayPanel
        open={detailsOpen}
        title="Program run details"
        titleId="program-run-details-title"
        kind="info"
        onClose={() => setDetailsOpen(false)}
        returnFocusRef={detailsButton}
      >
        <ProgramRuntimePanel
          enabled={enabled}
          controller={program}
          recovery={recoveryCommands}
          recoveryRef={recoverySection}
        />
        {cellLatch !== null && (
          <section className="runtime-detail-group" aria-labelledby="program-cell-latch-title">
            <h4 id="program-cell-latch-title">{latchSummary(cellLatch)}</h4>
            <ul aria-label="Cell latch causes">
              {cellLatch.causes.map((cause) => (
                <li key={`${cause.component_id}:${cause.kind}`} className="inline-message severity-error">
                  {latchCauseText(cause)}
                </li>
              ))}
            </ul>
            <p className="muted">
              Fix each component with its own actions on the Components page. The latch clears
              by itself when every component is healthy and idle; then Execute or Resume as usual.
            </p>
          </section>
        )}
        <details className="runtime-detail-group runtime-detail-disclosure">
          <summary>How execution and motion work</summary>
          <dl className="runtime-stop-levels">
            <div>
              <dt>Execute</dt>
              <dd>Starts the Program tree. Motion does not start: each motion group waits for Run.</dd>
            </div>
            <div>
              <dt>Run / Resume</dt>
              <dd>In the Motion panel: lets a group move. It is one command: the button says Run when nothing in the group has moved yet, Resume otherwise. Stopped work continues from where the robot is now.</dd>
            </div>
            <div>
              <dt>Stop</dt>
              <dd>Stops one group&apos;s motion. The tree keeps its place; Resume continues. In All groups, Stop stops all motion in the cell, manual moves included, and every group waits for Resume.</dd>
            </div>
            <div>
              <dt>Retry</dt>
              <dd>Shown instead of Run/Resume when the Program paused on a failed node: retries that node. Retry and Continue release the node&apos;s own motion groups and, with its intervention stop scope All (the default), also the groups no other paused node holds. To start over, use Reset.</dd>
            </div>
            <div>
              <dt>Question</dt>
              <dd>A Program node asks the operator to choose. Only its branch waits; the rest of the tree goes on. Groups it stopped wait for Run, also after the answer.</dd>
            </div>
            <div>
              <dt>Halt</dt>
              <dd>Stops all motion in the cell and pauses the tree. Execute resumes the tree; motion stays stopped until Run or Resume. Manual moves stay blocked until Execute or Reset.</dd>
            </div>
            <div>
              <dt>Reset</dt>
              <dd>Ends the run; the next Execute starts from the beginning. The Scene and robot positions stay as they are unless you select Reload initial scene or (simulators only) Reset robot position.</dd>
            </div>
            <div>
              <dt>Magenta node</dt>
              <dd>The node is running but its work waits for Run, Resume or Retry.</dd>
            </div>
            <div>
              <dt>Closing Composer</dt>
              <dd>Closing or reloading Composer only stops watching: it never sends Stop and cannot change robot work already sent.</dd>
            </div>
            <div>
              <dt>Failure pause</dt>
              <dd>A node allowed to pause for the operator (its Recovery policy) failed: the tree waits and Program motion is stopped until Retry, Continue or Reset: all of it, or only the node&apos;s own motion groups when its intervention stop scope is Own groups.</dd>
            </div>
          </dl>
        </details>
        <details className="runtime-detail-group runtime-detail-disclosure">
          <summary>3D viewer legend</summary>
          <dl className="runtime-stop-levels">
            <div>
              <dt>Purple object</dt>
              <dd>A Scene object as the owner currently has it.</dd>
            </div>
            <div>
              <dt>Light blue object</dt>
              <dd>The selected object.</dd>
            </div>
            <div>
              <dt>Green object</dt>
              <dd>An object attached to a robot or gripper.</dd>
            </div>
            <div>
              <dt>Amber, see-through</dt>
              <dd>The Program Draft&apos;s Scene: a preview, not the current Scene.</dd>
            </div>
            <div>
              <dt>Robot ghost</dt>
              <dd>A manual-move target preview: cyan when validated, amber while pending, red when rejected. It never moves the robot; only Approve does.</dd>
            </div>
            <div>
              <dt>Orange wireframe</dt>
              <dd>Collision geometry, when shown.</dd>
            </div>
            <div>
              <dt>Light edges</dt>
              <dd>Object outline, when shown: one edge per robot, gripper or object.</dd>
            </div>
            <div>
              <dt>Settings</dt>
              <dd>The gear next to this button opens the viewer settings: what is shown, frames and axes, and these control panels.</dd>
            </div>
          </dl>
        </details>
        <details className="runtime-detail-group runtime-detail-disclosure">
          <summary>Status colours</summary>
          <div className="status-legend">
            <h4>Deployment button: runtime health</h4>
            <dl className="status-legend-rows">
              {([
                ['ready', 'Green', 'every component is ready.'],
                ['degraded', 'Amber', 'degraded: some components need attention.'],
                ['fault', 'Red', 'a component is faulted.'],
                ['offline', 'Dark red', 'offline: no component status.'],
                ['waiting', 'Grey', 'waiting for the first status.'],
              ] as const).map(([readiness, colour, text]) => (
                <div key={readiness}>
                  <dt><span className={`status-legend-button readiness-${readiness}`}>Deployment</span></dt>
                  <dd><strong>{colour}</strong>: {text}</dd>
                </div>
              ))}
            </dl>
            <h4>Dot on the Deployment button</h4>
            <dl className="status-legend-rows">
              <div>
                <dt><span className="status-legend-dot"><span className="deployment-status-indicator" /></span></dt>
                <dd><strong>Green</strong>: the live status feed is connected.</dd>
              </div>
              <div>
                <dt><span className="status-legend-dot offline"><span className="deployment-status-indicator" /></span></dt>
                <dd><strong>Grey</strong>: live status unavailable; what you see may be stale.</dd>
              </div>
              <div>
                <dt><span className="status-legend-dot"><span className="deployment-status-indicator has-attention">2</span></span></dt>
                <dd><strong>Number</strong>: alarms or errors to review in Runtime / history.</dd>
              </div>
            </dl>
            <h4>D / S / A beside the workspace buttons</h4>
            <dl className="status-legend-rows">
              <div>
                <dt>
                  <span className="status-legend-letters">
                    <span className="document-state document-state-letter state-draft">D</span>
                    <span className="document-state document-state-letter state-saved">S</span>
                    <span className="document-state document-state-letter state-different">A</span>
                  </span>
                </dt>
                <dd>
                  <strong>Draft, Saved, Applied</strong> of the Program (left, Scene edits
                  included) and of the Deployment (right). They appear only while
                  something differs. Green matches, amber differs: Save, or Apply
                  (Execute waits until Apply or Discard). Hover a letter for details.
                </dd>
              </div>
            </dl>
          </div>
        </details>
        <details className="runtime-detail-group runtime-detail-disclosure">
          <summary>Current setup</summary>
          <ProgramRunSetup
            applied={state.applied}
            applicationStartId={program.applicationStartId}
            targets={robot.currentStatus?.directControlTargets ?? []}
            admitted={admittedSpeeds}
            groups={selections.map((group) => {
              const scale = program.groupRuntimeScales[group.groupId];
              const requested = scale?.draft ?? scale?.status?.requestedScale ?? null;
              return {
                groupId: group.groupId,
                nodeCount: group.nodeCount,
                state: group.state,
                velocity: requested === null ? '—' : `${Math.round(requested * 100)}%`,
              };
            })}
          />
        </details>
        {rosDiscovery !== undefined && <RosNetworkSection status={rosDiscovery} />}
        {onOpenRuntimeHistory && (
          <button
            type="button"
            className="runtime-detail-button"
            onClick={() => {
              setDetailsOpen(false);
              onOpenRuntimeHistory();
            }}
          >
            Open Runtime/history
          </button>
        )}
      </OverlayPanel>
      <ActivateExecuteDialog
        activation={program.activation}
        authoringAdmissionAllowed={authoringAdmissionAllowed}
      />
      <OverlayPanel
        open={resumeIntent !== null}
        title="Resume with the new TCP?"
        titleId="program-resume-tcp-confirmation-title"
        kind="dialog"
        compact
        onClose={() => setResumeIntent(null)}
      >
        <div className="dialog-copy transport-confirmation">
          {resumeIntent?.changes.map((change) => (
            <p key={change.robot}>{change.robot}: Active TCP is now {change.newDisplay} (was {change.oldDisplay}).</p>
          ))}
          {resumeIntent?.error && <p>{resumeIntent.error}</p>}
          <div className="dialog-actions">
            <button type="button" onClick={() => setResumeIntent(null)}>Cancel</button>
            <button type="button" className="primary-action" onClick={() => {
              if (resumeIntent === null || runCapture?.programRunId !== resumeIntent.runId) {
                if (resumeIntent !== null) setResumeIntent({ ...resumeIntent, error: 'Resume is no longer available.' });
                return;
              }
              const key = resumeIntent.groupId === null ? 'full' : `group:${resumeIntent.groupId}`;
              const changes = !heldTcpKeys.includes(key)
                || tcpHoldHistory.current.isOverlapping(heldTcpKeys, unknownTcpKeys) ? []
                : tcpHoldHistory.current.changes(key, currentTcp, runCapture.programRunId);
              if (JSON.stringify(changes) !== JSON.stringify(resumeIntent.changes)) {
                if (changes.length > 0) { setResumeIntent({ ...resumeIntent, changes, error: undefined }); return; }
              }
              const group = selections.find((row) => row.groupId === resumeIntent.groupId);
              const owner = group === undefined ? null : groupHold(group.groupId);
              const retryTarget = owner ?? operatorControls;
              const waitsForHold = owner === null && recoveryHolds.length > 0
                && (group?.state === 'held' || group?.state === 'ready');
              if (resumeIntent.groupId === null) {
                if (canResumeHalt) {
                  setResumeIntent(null);
                  void program.resumeHalt();
                } else setResumeIntent({ ...resumeIntent, error: 'Resume is no longer available.' });
              } else if (enabled && state.runnerAvailable && cycleState === 'running'
                  && programMotionRunning && state.pending === null
                  && state.controlPending === null && state.selectionPending.length === 0
                  && retryTarget?.retryAction == null && !waitsForHold
                  && group?.resumeAllowed && group.state !== 'stopping'
                  && group.resumeUnavailableReason !== 'selected_motion_stop_settling'
                  && program.composerRefusalReason === null
                  && runnerBusy === null
                  && readiness?.motion_clear === true) {
                setResumeIntent(null);
                void program.resumeMotion([resumeIntent.groupId]);
              } else setResumeIntent({ ...resumeIntent, error: 'Resume is no longer available.' });
            }}>Resume</button>
          </div>
        </div>
      </OverlayPanel>
      <OverlayPanel
        open={resetIntent === 'confirm'}
        title={idleReset ? 'Reset the Program?'
          : endedReset ? 'Reset the ended Program run?' : 'Reset the running Program?'}
        titleId="program-reset-confirmation-title"
        kind="dialog"
        compact
        onClose={() => setResetIntent(null)}
        returnFocusRef={resetButton}
      >
        <div className="dialog-copy transport-confirmation">
          {idleReset
            ? <p>No run is active. Choose what Reset restores:</p>
            : <>
              <p>{endedReset ? 'The run has ended. Reset clears it:' : 'Motion is stopped. Reset also ends this run:'}</p>
              <ul>
                <li>its progress is discarded;</li>
                <li>the next Execute starts the tree from the beginning.</li>
              </ul>
            </>}
          {stoppedManualMoves.length > 0 && (
            <div className="notice severity-warning transport-reset-manual">
              <p>
                <strong>A stopped manual operation blocks the cell</strong>
                {' '}({stoppedManualMoves.map(({ name }) => name).join(', ')}).
                {' '}Reset Program clears it too. To clear only the manual operation, use Reset operation in
                {' '}Robot control.
              </p>
              {onOpenRobotControls !== undefined && (
                <button type="button" onClick={() => {
                  setResetIntent(null);
                  openManualRecovery(stoppedManualMoves[0].operation);
                }}>Go to Reset operation</button>
              )}
            </div>
          )}
          <fieldset className="transport-reset-options">
            <label className="toggle-control" title={reloadUnavailableReason ?? undefined}>
              <input
                type="checkbox"
                name="reloadInitialScene"
                checked={resetSelectionApplied.reloadInitialScene}
                disabled={!reloadAvailable}
                onChange={(event) => {
                  const reloadInitialScene = event.target.checked;
                  setResetSelection((current) => ({ ...current, reloadInitialScene }));
                }}
              />
              <span>Reload initial scene</span>
            </label>
            <small className="transport-reset-option-note">
              {reloadUnavailableReason ?? RELOAD_INITIAL_SCENE_NOTE}
            </small>
            <label className="toggle-control" title={positionUnavailableReason ?? undefined}>
              <input
                type="checkbox"
                checked={resetSelectionApplied.resetRobotPosition}
                disabled={!positionAvailable}
                onChange={(event) => {
                  const resetRobotPosition = event.target.checked;
                  setResetSelection((current) => ({ ...current, resetRobotPosition }));
                }}
              />
              <span>Reset robot position</span>
            </label>
            <small className="transport-reset-option-note">
              {positionAvailable
                ? 'Simulator only: robots are set to the Deployment\'s initial joint positions.'
                : positionUnavailableReason}
            </small>
            <label className="toggle-control" title={storedValuesUnavailableReason ?? undefined}>
              <input
                type="checkbox"
                name="resetStoredValues"
                checked={resetSelectionApplied.resetStoredValues}
                disabled={!appliedPersistentKeys}
                onChange={(event) => {
                  const resetStoredValues = event.target.checked;
                  setResetSelection((current) => ({ ...current, resetStoredValues }));
                }}
              />
              <span>Reset stored values to their initial values</span>
            </label>
            <small className="transport-reset-option-note">
              {storedValuesUnavailableReason ?? RESET_STORED_VALUES_NOTE}
            </small>
          </fieldset>
          {resetSelectionApplied.resetStoredValues && (
            <PersistentKeyResetNotice client={program.persistentValues} />
          )}
          {resetKept !== null && <p>{resetKept}</p>}
          {!idleReset && !endedReset && <p>
            {programHalted
              ? 'Cancel keeps the run halted; Execute resumes it.'
              : `Cancel keeps the run stopped; ${continueLabel} in the Motion panel continues it.`}
          </p>}
          <div className="dialog-actions">
            <button type="button" onClick={() => setResetIntent(null)}>Cancel</button>
            <button
              type="button"
              className="danger-button"
              // An ended run, or no run at all, has no live motion selections
              // (all groups are unavailable); the owner's Reset admission
              // (canReset) is authoritative there.
              // An idle Reset may restore nothing.
              disabled={!canReset || (!motionSettled && !endedReset && !idleReset)}
              onClick={() => {
                setResetIntent(null);
                void program.reset(resetSelectionApplied);
              }}
            >Reset Program</button>
          </div>
        </div>
      </OverlayPanel>
      <OverlayPanel
        open={haltIntent === 'confirm'}
        title="Halt Program execution?"
        titleId="program-halt-confirmation-title"
        kind="dialog"
        compact
        onClose={() => setHaltIntent(null)}
        returnFocusRef={haltButton}
      >
        <div className="dialog-copy transport-confirmation">
          {haltStopAllFailed && (
            <p className="inline-message severity-error" role="alert">
              Stop all not confirmed{state.error === null ? '.' : `: ${state.error}`}
            </p>
          )}
          <p>
            {allMotionQuiesced ? 'Motion is stopped. ' : ''}Halt also pauses the
            Program tree; Execute resumes it later, with motion still stopped
            until Run or Resume. Manual moves stay blocked until Execute or Reset.
            Choose Cancel if you only meant to stop motion.
          </p>
          {programMotionRunning && !allMotionQuiesced && (
            <p role="status">Waiting for all motion groups to stop…</p>
          )}
          <div className="dialog-actions">
            <button type="button" onClick={() => setHaltIntent(null)}>Cancel</button>
            <button
              type="button"
              className="danger-button"
              onClick={() => {
                setHaltIntent(null);
                void program.halt();
              }}
            >Halt Program</button>
          </div>
        </div>
      </OverlayPanel>
      <OverlayPanel
        open={continueIntent !== null}
        title="Continue with a failed node?"
        titleId="program-continue-confirmation-title"
        kind="dialog"
        compact
        onClose={() => setContinueIntent(null)}
      >
        <div className="dialog-copy transport-confirmation">
          <p>
            Continuing fails the node <code>{continueIntent?.nodeInstanceId}</code>:
            its held operation is closed, it returns FAILURE to the Program
            tree, and the motion groups it holds resume.
          </p>
          {continueTarget === null || !continueTarget.canContinue ? (
            <p role="status">Continue is no longer available for this hold.</p>
          ) : null}
          <div className="dialog-actions">
            <button type="button" onClick={() => setContinueIntent(null)}>Cancel</button>
            <button
              type="button"
              className="danger-button"
              disabled={continueTarget === null || !continueTarget.canContinue}
              onClick={() => {
                setContinueIntent(null);
                if (continueTarget !== null) {
                  program.applyRecoveryAction(continueTarget.offer, 'continue_with_failure');
                  setDetailsOpen(false);
                }
              }}
            >Continue</button>
          </div>
        </div>
      </OverlayPanel>
    </>
  );
});
