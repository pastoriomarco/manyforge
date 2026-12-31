// Presentation of the backend's component, latch, readiness, run-end and I/O
// facts: labels and catalogue texts only. Nothing here decides health,
// severity of a component or whether something is allowed.
import type {
  ActionResult,
  CellLatch,
  ComponentLifecycle,
  ComponentState,
  ComponentStop,
  ExternalText,
  Fault,
  ProgramRunEnd,
  RecoveryComponent,
  RunBlockedReason,
  RunReadiness,
  SignalSample,
  SignalSource,
  TypedCause,
} from '../types/components';
import { LIFECYCLE_ACTIONS, OWNER_UNAVAILABLE, STOPPED_BY_ESTOP, type ComponentAction } from '../types/components';
import type { CollisionBodyLabel } from './collisionBodyLabels';
import { errorCatalogRow } from './commandRefusal';

export type PresentationTone = 'ok' | 'neutral' | 'warning' | 'error';

export const LIFECYCLE_LABELS: Readonly<Record<ComponentLifecycle, string>> = {
  offline: 'Offline',
  not_prepared: 'Not prepared',
  prepared: 'Prepared',
  enabled: 'Enabled',
  fault: 'Fault',
};

const ACTION_LABELS: Readonly<Record<string, string>> = {
  prepare: 'Prepare',
  enable: 'Enable',
  disable: 'Disable',
  recover: 'Recover',
  reset_position: 'Reset position',
  power_off: 'Power off',
  reboot: 'Reboot',
  sim_reset: 'Reset simulation',
  start_handeye_calibration: 'Start hand-eye calibration',
  end_handeye_calibration: 'End hand-eye calibration',
};

export function actionLabel(action: string): string {
  return ACTION_LABELS[action] ?? action.replaceAll('_', ' ');
}

const ACTION_BUSY_LABELS: Readonly<Record<string, string>> = {
  prepare: 'Preparing…',
  enable: 'Enabling…',
  disable: 'Disabling…',
  recover: 'Recovering…',
  reset_position: 'Resetting position…',
  power_off: 'Powering off…',
  reboot: 'Rebooting…',
  sim_reset: 'Resetting simulation…',
  start_handeye_calibration: 'Starting hand-eye calibration…',
  end_handeye_calibration: 'Ending hand-eye calibration…',
};

/** The busy label of an action's button while its request runs. */
export function actionBusyLabel(action: string): string {
  return ACTION_BUSY_LABELS[action] ?? `${actionLabel(action)}…`;
}

/** Actions the operator confirms first: an owner's power actions. */
export const CONFIRMED_ACTIONS: ReadonlySet<string> = new Set(['power_off', 'reboot']);

function listText(items: readonly string[]): string {
  return items.length < 2 ? items.join('') : `${items.slice(0, -1).join(', ')} and ${items.at(-1)}`;
}

/**
 * The confirmation of a power action: the host disables
 * the robot controller's members first, then shuts its controller down or restarts it
 * (a reboot prepares the robot controller again once its controller answers).
 */
export function confirmedActionText(action: string, state: ComponentState,
  states: readonly ComponentState[]): { title: string; body: string[] } {
  const id = state.component_id;
  const enabled = states.filter((member) => member.owner_id === id && member.lifecycle === 'enabled')
    .map((member) => member.component_id);
  const first = enabled.length === 0 ? '' : ` disables ${listText(enabled)} first, then`;
  if (action === 'reboot') {
    return { title: `Reboot ${id}?`, body: [
      `Reboot${first} restarts the controller of ${id}.`,
      `Once the controller answers again, ${id} is prepared; its members stay disabled until they are enabled again.`,
    ] };
  }
  return { title: `Power off ${id}?`, body: [
    `Power off${first} shuts down the controller of ${id}.`,
    `It stays off until it is switched on again at the robot controller; then Prepare ${id}.`,
  ] };
}

/** The components some other component names as its owner (the robot controllers). */
export function ownerIds(states: readonly ComponentState[]): Set<string> {
  return new Set(states.flatMap((state) => (state.owner_id === undefined ? [] : [state.owner_id])));
}

/**
 * The four lifecycle actions plus the declared action
 * capabilities; an owner offers Prepare and Recover, no Enable/Disable.
 * An enabled component isn't offered Prepare: the host refuses it
 * (`component_enabled`); Disable takes it back to prepared.
 */
export function offeredActions(state: ComponentState, owner = false): ComponentAction[] {
  const lifecycle = (owner ? ['prepare', 'recover'] as const : LIFECYCLE_ACTIONS)
    .filter((action) => action !== 'prepare' || state.lifecycle !== 'enabled');
  return [...lifecycle,
    ...state.capabilities.filter((capability) => capability !== 'io_manual_write' && capability !== 'io_output_readback')];
}

/** One component of the cell's tree with the components under it. */
export interface ComponentTreeNode<T> {
  item: T;
  children: ComponentTreeNode<T>[];
}

/**
 * The items as one tree, in the given order: a robot controller's members under their
 * owner, a mounted component under the component it is mounted on (the
 * owner wins when an item has both). An item whose parent isn't listed stays
 * at the top.
 */
export function componentTree<T>(
  items: readonly T[],
  idOf: (item: T) => string,
  parentOf: (item: T) => string | null,
): ComponentTreeNode<T>[] {
  const ids = new Set(items.map(idOf));
  const parent = (item: T) => {
    const id = parentOf(item);
    return id !== null && ids.has(id) ? id : null;
  };
  const under = (parentId: string | null): ComponentTreeNode<T>[] => items
    .filter((item) => parent(item) === parentId)
    .map((item) => ({ item, children: under(idOf(item)) }));
  return under(null);
}

/** The tree in display order, each item with its depth (0 at the top). */
export function flattenComponentTree<T>(
  nodes: readonly ComponentTreeNode<T>[],
  depth = 0,
): Array<{ item: T; depth: number }> {
  return nodes.flatMap((node) => [{ item: node.item, depth }, ...flattenComponentTree(node.children, depth + 1)]);
}

/**
 * The cell's states as one tree: members under their owner, a mounted
 * component under its parent (`mounts`: child id to parent id, from the
 * Deployment's `attachments[]`).
 */
export function componentStateTree(
  states: readonly ComponentState[],
  mounts: Readonly<Record<string, string>> = {},
): ComponentTreeNode<ComponentState>[] {
  return componentTree(states, (state) => state.component_id,
    (state) => state.owner_id ?? mounts[state.component_id] ?? null);
}

function isSimulator(state: ComponentState): boolean {
  return state.capabilities.includes('sim_reset');
}

/** Prepare all offline or not-prepared non-simulator components, in cell order. */
export function prepareAllTargets(states: readonly ComponentState[]): string[] {
  return states.filter((state) => !isSimulator(state)
    && (state.lifecycle === 'not_prepared' || state.lifecycle === 'offline'))
    .map((state) => state.component_id);
}

/**
 * Enable every non-simulator member and owner-less component that isn't
 * enabled yet; the backend prepares an unprepared one (and its robot controller) first.
 */
export function enableAllTargets(states: readonly ComponentState[]): string[] {
  const owners = ownerIds(states);
  return states.filter((state) => !isSimulator(state) && !owners.has(state.component_id)
    && (state.lifecycle === 'prepared' || state.lifecycle === 'not_prepared'
      || state.lifecycle === 'offline'))
    .map((state) => state.component_id);
}

function compactText(code: string): string {
  return errorCatalogRow(code)?.[0] ?? code;
}

/** What an error's text can be built from: its code, the reason token behind it and, for the REST
 * carriers that still render one, a message (used only for a code without a catalogue row). */
interface ErrorTextSource {
  code: string;
  reason?: string | null;
  message?: string;
}

/** The catalogue's compact text for a typed error (`code: reason` when it has a reason);
 * a code without a row falls back to the code itself. */
export function codedErrorText(error: ErrorTextSource): string {
  const head = errorCatalogRow(error.code)?.[0] ?? (error.message || error.code);
  // A reason that repeats its code adds nothing.
  return error.reason && error.reason !== error.code ? `${head}: ${compactText(error.reason)}` : head;
}

/** The catalogue's full text (the operator action) of the code, then of its reason; the
 * compact text for a code without a full text. */
export function codedErrorDetail(error: ErrorTextSource): string {
  const fulls = [errorCatalogRow(error.code)?.[1], error.reason ? errorCatalogRow(error.reason)?.[1] : undefined]
    .filter((full): full is string => full !== undefined && full !== '');
  return fulls.length === 0 ? codedErrorText(error) : fulls.join(' ');
}

/** The mark of a cut external text: ` (cut)`; empty when whole. */
export function externalTextMark(external: ExternalText): string {
  return external.cut ? ' (cut)' : '';
}

/** The marked outside text after an error's text: ` · "text" (cut)`; empty without one. */
export function externalTextSuffix(external: ExternalText | undefined): string {
  return external === undefined ? '' : ` · "${external.text}"${externalTextMark(external)}`;
}

/** The text of a typed cause: `compact(code): compact(reason)`, then its marked outside text. */
function causeText(cause: TypedCause): string {
  return `${codedErrorText(cause)}${externalTextSuffix(cause.external_text)}`;
}

/** The component fault behind a stopped motion: `lite6: Connection lost`; null when unnamed. */
function namedComponentFault(error: { code: string; details?: Record<string, unknown> | null }): string | null {
  if (error.code !== 'component_fault') return null;
  const { component_id: component, fault_code: fault } = error.details ?? {};
  return typeof component === 'string' && component !== '' && typeof fault === 'string' && fault !== ''
    ? `${component}: ${compactText(fault)}` : null;
}

interface TypedErrorSource {
  code: string;
  reason?: string | null;
  cause?: TypedCause;
  external_text?: ExternalText;
  details?: Record<string, unknown> | null;
}

/** Only planning failures that can carry the planner's blocking pair. */
export function hasPlanningPairCode(code: string): boolean {
  return code === 'validation_collision' || code === 'contact_rule_violation'
    || code === 'no_feasible_candidate' || code === 'ik_failed' || code === 'planning_failed';
}

/** Report the same pair on the ghost and in the notice. first_pair may be allowed. */
export function blockingPair(error: TypedErrorSource) {
  const d = error.details;
  if (error.code !== 'validation_collision' && error.code !== 'contact_rule_violation') {
    return { a: d?.collision_body_a, b: d?.collision_body_b, classification: d?.classification,
      depth: d?.penetration_depth_m };
  }
  if (error.reason === 'collision_validation_inconclusive' || error.reason === 'collision_validation_cancelled'
    || error.reason === 'collision_validation_wall_timeout') return {};
  const record = (v: unknown) => v && typeof v === 'object' && !Array.isArray(v)
    ? v as Record<string, unknown> : undefined;
  const result = record(d?.collision_result);
  const rule = record(d?.contact_rule);
  const names = result?.first_failure_pair;
  const fromResult = Array.isArray(names) && names.length === 2 && names[0] && names[1];
  const a: unknown = fromResult ? names[0] : rule?.contact_body_a;
  const b: unknown = fromResult ? names[1] : rule?.contact_body_b;
  const matched = rule?.contact_present === true && ((a === rule.contact_body_a && b === rule.contact_body_b)
    || (a === rule.contact_body_b && b === rule.contact_body_a));
  const depth = (fromResult ? result?.penetration_depth_m : undefined) ?? (matched ? rule.penetration_depth_m : undefined);
  return { a, b, depth, classification: fromResult && result?.signed_clearance_m != null ? 'clearance' : 'contact' };
}

/** The planning clock covers one stage, unlike the duration of the entire attempt. */
function planningTimeoutText(error: TypedErrorSource): string | null {
  const details = error.details;
  if (!details || error.cause?.code !== 'planning_timeout') return null;
  // Only a pick timeout carries the attempted candidate index (including zero).
  const place = details.candidate_index == null;
  const point = place ? 'the drop point' : 'the part';
  const step = details.failure_stage === 'approach' ? `above ${point}`
    : details.failure_stage === 'descend' ? `the descent to ${point}`
    : details.failure_stage === 'retreat' ? `the retreat from ${place ? point : 'the pick point'}` : null;
  if (!step) return null;
  const number = (value: unknown) => {
    const n = typeof value === 'string' && /^\d+$/.test(value) ? Number(value) : value;
    return typeof n === 'number' && Number.isFinite(n) ? n : null;
  };
  const budget = number(details.planning_budget_ns);
  const elapsed = number(details.planning_elapsed_ns);
  const limit = budget !== null && budget > 0 ? ageText(budget) : null;
  const time = elapsed !== null && elapsed >= 0 ? ageText(elapsed) : null;
  const message = limit === null ? 'timed out' : `reached its ${limit} limit`;
  return `Planning ${step} ${message}` + (time && time !== limit ? ` (${time} elapsed)` : '');
}

const contactConditions = new Map<string, string>([
  ['initial_sample_in_contact', 'already touching at the start'],
  ['contact_before_terminal_window', 'contact before the allowed window'],
  ['grasp_contact_before_terminal_window', 'grasp contact before the allowed window'],
  ['contact_penetration_exceeded', 'overlap exceeded the limit'],
  ['contact_compression_step_exceeded', 'compression increased too quickly'],
  ['initial_penetration_exceeds_policy', 'initial overlap exceeded the limit'],
  ['final_sample_not_separated', 'still touching at the end'],
  ['penetration_increased', 'overlap increased during release'],
  ['insufficient_release_progress', 'overlap decreased too little during release'],
  ['new_active_contact_after_clear_start', 'new contact during release'],
  ['recontact_after_release', 'contact resumed after separation'],
  ['recontact_penetration_exceeds_policy', 'overlap exceeded the limit on recontact'],
]);

const incompleteChecks = new Map<string, string>([
  ['collision_validation_inconclusive', ''],
  ['missing_contact_release_clearance', 'release clearance unavailable'],
  ['missing_grasp_contact_clearance', 'grasp clearance unavailable'],
  ['missing_signed_clearance', 'signed clearance unavailable'],
]);

function planningCheckText(error: TypedErrorSource) {
  const d = error.details;
  if (error.code !== 'no_feasible_candidate' || !d) return { text: '', incomplete: false };
  const key = typeof d.contact_rule_violation === 'string' ? d.contact_rule_violation : '';
  const incomplete = incompleteChecks.has(key);
  const fraction = d.sample_fraction;
  const text = [incomplete && 'Collision check incomplete',
    incomplete ? incompleteChecks.get(key) : contactConditions.get(key),
    typeof fraction === 'number' && fraction >= 0 && fraction <= 1 && `at ${Math.round(fraction * 100)}% of the move`,
    typeof d.collision_rule_id === 'string' && d.collision_rule_id && `rule ${d.collision_rule_id}`]
    .filter(Boolean).join(' · ');
  return { text, incomplete };
}

function planningFailureText(error: TypedErrorSource, label?: CollisionBodyLabel): string | null {
  if (!hasPlanningPairCode(error.code)) return null;
  // A prior grasp's collision remains inspectable even when a later
  // internal failure ended the search.
  if (error.code === 'no_feasible_candidate' && error.cause?.code === 'invariant_violation') {
    return error.cause.reason ? compactText(error.cause.reason) : compactText(error.cause.code);
  }
  const { text: check, incomplete } = planningCheckText(error);
  if (incomplete) return check;
  const { a, b, classification, depth } = blockingPair(error);
  if (typeof a === 'string' && a !== '' && typeof b === 'string' && b !== '') {
    const start = error.reason === 'native_start_state_collision';
    const goal = error.reason === 'native_goal_state_collision';
    const where = start ? 'Start position · ' : goal ? 'Goal pose · ' : '';
    // A native start or goal contact can omit classification. Clearance is explicit.
    const action = classification === 'clearance' ? 'is too close to'
      : classification === 'contact' || (classification == null && (start || goal)) ? 'touches' : null;
    const metric = action === 'touches' && typeof depth === 'number' && Number.isFinite(depth) && depth >= 0
      ? ` · overlap ${depth < 0.0001 ? 'under 0.1' : (depth * 1000).toFixed(1)} mm` : '';
    if (action !== null) return [`${where}${label?.(a) ?? a} ${action} ${label?.(b) ?? b}${metric}`, check]
      .filter(Boolean).join(' · ');
  }
  if (error.code !== 'no_feasible_candidate') return null;
  if (check) return check;
  const timeout = planningTimeoutText(error);
  if (timeout) return timeout;
  if (error.cause?.reason === 'native_ik_collision') return 'The collision check blocked this arm position';
  // An unsuccessful search does not prove that the pose is unreachable.
  return error.cause?.reason === 'native_ik_no_solution' ? 'No arm position found for this grasp' : null;
}

/** One typed error, naming a blocked candidate's pair or a stopped component's fault
 * when known. Preserve marked outside text on both the cause and the error. */
export function typedErrorText(error: TypedErrorSource, label?: CollisionBodyLabel): string {
  if (error.code === 'carried_object_lost' && (
    error.reason === 'gripper_left_held_range' ||
    error.reason === 'gripper_overclosed_detached_estimate'
  )) {
    const { actual_position: actual, min_position: min, max_position: max } = error.details ?? {};
    const values = [actual, min, max].every(Number.isFinite)
      ? ` (${actual}, expected ${min} to ${max})` : '';
    const outcome = error.reason === 'gripper_overclosed_detached_estimate'
      ? 'Detached at the last carried Scene pose (estimated).'
      : 'Check the part before detaching it.';
    return `Gripper position left the held range${values}. ${outcome}`
      + externalTextSuffix(error.external_text);
  }
  const candidate = planningFailureText(error, label);
  if (candidate !== null) {
    return candidate + externalTextSuffix(error.cause?.external_text) + externalTextSuffix(error.external_text);
  }
  const cause = error.cause === undefined ? '' : ` — cause: ${causeText(error.cause)}`;
  return `${namedComponentFault(error) ?? codedErrorText(error)}${cause}${externalTextSuffix(error.external_text)}`;
}

/** The vendor code in brackets: ` (C31)`; empty without one. */
function vendorSuffix(vendorCode: string | undefined | null): string {
  return vendorCode === undefined || vendorCode === null ? '' : ` (${vendorCode})`;
}

export interface FaultPresentation {
  title: string;
  /** The typed fault code, shown beside the catalogue text. */
  code: string;
  detail: string;
  vendor: string | null;
  /** The controller's outside text, marked (`"Abnormal current"`); null without it, or when
   * it is a launch's process output (`outputTail`). */
  externalText: string | null;
  /** A launch fault's last process output lines (its outside text); null without them. */
  outputTail: string | null;
  /** The typed error behind the fault (`Cause: <cause text>`); null without one. */
  cause: string | null;
  /** The action the fault names for the operator; null for `none`. */
  operatorAction: string | null;
  /** When it began, in local time (`since 2026-11-24 15:02:03.123 (5 min ago)`);
   * null when the owner sends no UTC time. */
  since: string | null;
  /** The same time in UTC, for the tooltip; null with `since`. */
  sinceUtc: string | null;
}

/** The code of a fault whose outside text is the exited process's output tail. */
const FAULT_PROCESS_EXITED = 'fault_process_exited';

export function faultPresentation(fault: Fault, nowMs = Date.now()): FaultPresentation {
  const external = fault.external_text;
  const isOutputTail = external !== undefined && fault.code === FAULT_PROCESS_EXITED;
  return {
    title: codedErrorText(fault),
    code: fault.code,
    detail: codedErrorDetail(fault),
    vendor: fault.vendor_code === undefined || fault.vendor_code === '' ? null : `Vendor: ${fault.vendor_code}`,
    externalText: external === undefined || isOutputTail ? null : `"${external.text}"${externalTextMark(external)}`,
    outputTail: isOutputTail && external.text !== ''
      ? `${external.text}${external.cut ? `\n${externalTextMark(external).trim()}` : ''}` : null,
    cause: fault.cause === undefined ? null : `Cause: ${causeText(fault.cause)}`,
    operatorAction: fault.operator_action === 'none' ? null : actionLabel(fault.operator_action),
    since: fault.since_utc_ns === undefined ? null : sinceText(fault.since_utc_ns, nowMs),
    sinceUtc: fault.since_utc_ns === undefined ? null : utcText(fault.since_utc_ns),
  };
}

/** A UTC nanosecond time (decimal text) with date and milliseconds: `2026-11-24 14:02:03.123 UTC`. */
export function utcText(utcNs: string): string {
  return `${new Date(Number(BigInt(utcNs) / 1_000_000n)).toISOString().replace('T', ' ').replace('Z', '')} UTC`;
}

/** The same time in the browser's local time, with date and milliseconds:
 * `2026-11-24 15:02:03.123`. Operators read local time; tooltips, copies and
 * exports keep UTC (`utcText`). */
export function localText(utcNs: string): string {
  const time = new Date(Number(BigInt(utcNs) / 1_000_000n));
  const pad = (value: number, width = 2) => String(value).padStart(width, '0');
  return `${time.getFullYear()}-${pad(time.getMonth() + 1)}-${pad(time.getDate())} `
    + `${pad(time.getHours())}:${pad(time.getMinutes())}:${pad(time.getSeconds())}.${pad(time.getMilliseconds(), 3)}`;
}

/** A coarse elapsed time: `40 s`, `12 min`, `3 h 5 min`. */
export function elapsedText(ms: number): string {
  const seconds = Math.max(0, Math.floor(ms / 1000));
  if (seconds < 60) return `${seconds} s`;
  const minutes = Math.floor(seconds / 60);
  return minutes < 60 ? `${minutes} min` : `${Math.floor(minutes / 60)} h ${minutes % 60} min`;
}

/** When a state began, in local time: `since 2026-11-24 15:02:03.123 (12 min ago)`. */
export function sinceText(utcNs: string, nowMs: number): string {
  return `since ${localText(utcNs)} (${elapsedText(nowMs - Number(BigInt(utcNs) / 1_000_000n))} ago)`;
}

/** An e-stop as the operator reads it: "E-stop pressed or not yet cleared (C2)". */
export function stopText(stop: ComponentStop): string {
  return `${codedErrorText(stop)}${vendorSuffix(stop.vendor_code)}${externalTextSuffix(stop.external_text)}`;
}

/** The state's label: "E-stop" while the component reports one (it's a stop, not a fault). */
export function stateLabel(state: ComponentState): string {
  return state.stop !== undefined ? 'E-stop' : LIFECYCLE_LABELS[state.lifecycle];
}

/**
 * Whether Enable on this component has to recover first: it, or the
 * robot controller it belongs to, reports a fault or an e-stop. The preflight
 * decides what can be recovered; the simulator is never part of it.
 */
export function needsRecovery(state: ComponentState, states: readonly ComponentState[]): boolean {
  if (isSimulator(state)) return false;
  if (state.fault !== undefined || state.stop !== undefined || state.reason?.code === STOPPED_BY_ESTOP) return true;
  const owner = state.owner_id === undefined ? undefined
    : states.find((candidate) => candidate.component_id === state.owner_id);
  return owner !== undefined && (owner.stop !== undefined
    || (owner.fault !== undefined && (owner.fault.concerns ?? []).includes(state.component_id)));
}

/** One preflight row: "xarm: E-stop pressed or not yet cleared (C2)" or its fault. */
export function recoveryCauseText(row: RecoveryComponent): string {
  const cause = row.stop !== null ? stopText(row.stop)
    : row.cause !== null
      ? `${codedErrorText(row.cause)}${vendorSuffix(row.cause.vendor_code)}${externalTextSuffix(row.cause.external_text)}`
      : row.eligibility === 'unknown' ? 'state unknown until its robot controller recovers' : 'ready';
  return `${row.component_id}: ${cause}`;
}

/** Colour of a component's state: simulator faults and unknown actions are warnings. */
export function componentTone(state: ComponentState): PresentationTone {
  const simulator = state.capabilities.includes('sim_reset');
  if (
    simulator
    && (state.lifecycle === 'fault' || state.last_action?.outcome === 'unknown')
  ) return 'warning';
  if (state.lifecycle === 'fault') return 'error';
  if (state.stop !== undefined || state.lifecycle === 'offline' || state.activity === 'unknown') return 'warning';
  return state.lifecycle === 'enabled' ? 'ok' : 'neutral';
}

/**
 * Why a component is offline or not prepared, or why an enabled simulated
 * one doesn't move (`simulation_not_playing`). A member offline through its
 * owner shows the owner's own fault or reason, read from the owner's
 * state when `states` has it, else the catalogue's text of the code.
 */
export function reasonText(state: ComponentState, states: readonly ComponentState[] = []): string | null {
  if (state.reason === undefined) return null;
  if (state.reason.code !== OWNER_UNAVAILABLE || state.owner_id === undefined) return codedErrorText(state.reason);
  const owner = states.find((candidate) => candidate.component_id === state.owner_id);
  if (owner === undefined) return codedErrorText(state.reason);
  const cause = owner.fault !== undefined ? codedErrorText(owner.fault)
    : owner.reason !== undefined ? codedErrorText(owner.reason) : LIFECYCLE_LABELS[owner.lifecycle];
  return `through ${owner.component_id}: ${cause}`;
}

/** A component's fault, reason or action in progress, after its state; null when none. */
export function componentStateDetail(state: ComponentState, states: readonly ComponentState[] = []): string | null {
  const parts: string[] = [];
  const reason = reasonText(state, states);
  if (state.stop !== undefined) parts.push(stopText(state.stop));
  else if (state.fault !== undefined) parts.push(codedErrorText(state.fault));
  else if (reason !== null) parts.push(reason);
  if (state.action !== undefined) parts.push(`${actionLabel(state.action.action)} in progress`);
  else if (state.activity !== 'idle') parts.push(state.activity === 'busy' ? 'busy' : 'activity unknown');
  return parts.length === 0 ? null : parts.join(' · ');
}

/** One line for a component: state, then its fault, reason or action in progress. */
export function componentSummary(state: ComponentState, states: readonly ComponentState[] = []): string {
  const detail = componentStateDetail(state, states);
  return detail === null ? stateLabel(state) : `${stateLabel(state)} · ${detail}`;
}

/** The state badge (`status-pill`) classes of each tone. */
export const TONE_BADGE_CLASSES: Readonly<Record<PresentationTone, string>> = {
  ok: 'status-pill status-pill-connected',
  neutral: 'status-pill',
  warning: 'status-pill status-pill-danger',
  error: 'status-pill status-pill-error',
};

export function actionResultText(result: ActionResult): string {
  // Recover and enable: name the step that didn't succeed.
  const phase = result.phases?.find((step) => step.outcome !== 'succeeded');
  if (phase !== undefined && result.outcome !== 'succeeded') {
    const step = `${actionLabel(phase.action)} ${phase.component_id}`;
    if (phase.outcome === 'unknown') return `Recover and enable stopped: ${step}, outcome unknown (not resent)`;
    return `Recover and enable stopped: ${step} failed${phase.error === undefined ? '' : `: ${codedErrorText(phase.error)}`}`;
  }
  if (result.phases !== undefined && result.outcome === 'succeeded') return 'Recover and enable succeeded';
  const name = actionLabel(result.action);
  if (result.outcome === 'succeeded') return `${name} succeeded`;
  if (result.outcome === 'unknown') return `${name}: outcome unknown (not resent)`;
  // The typed cause in full, e.g. a failed Prepare's starter code and its text (OD-653 (C)).
  return result.error === undefined ? `${name} failed`
    : `${name} failed: ${codedErrorText(result.error)}${vendorSuffix(result.error.vendor_code)}`
      + externalTextSuffix(result.error.external_text);
}

/**
 * Cell latch cause kinds, as the operator reads them. A robot controller is one
 * cause: its fault names the members it concerns.
 */
export function latchCauseText(cause: CellLatch['causes'][number]): string {
  if (cause.kind === 'fault') {
    const concerns = cause.fault?.concerns ?? [];
    return `${cause.component_id}: ${cause.fault === undefined ? 'fault' : codedErrorText(cause.fault)}`
      + (concerns.length === 0 ? '' : ` (concerns ${concerns.join(', ')})`);
  }
  if (cause.kind === 'stop') return `${cause.component_id}: ${cause.stop === undefined ? 'E-stop' : stopText(cause.stop)}`;
  if (cause.kind === 'offline') return `${cause.component_id}: offline`;
  if (cause.reason !== undefined) return `${cause.component_id}: ${codedErrorText(cause.reason)}`;
  return `${cause.component_id}: can't report whether it is still moving`;
}

/** "N errors require attention · <leading cause>", or the single cause. */
export function latchSummary(latch: CellLatch): string | null {
  if (!latch.latched || latch.causes.length === 0) return null;
  const leading = latchCauseText(latch.causes[0]!);
  return latch.causes.length === 1 ? leading : `${latch.causes.length} errors require attention · ${leading}`;
}

/**
 * The reasons readiness blocks Execute, in the order Headless sends them; a
 * run in progress is shown by the run itself, not as a blocked reason. While
 * the Kernel has yet to accept the cell's new state nothing else blocks, and it
 * clears by itself: nothing is listed.
 */
export function executeBlockedReasons(readiness: RunReadiness | null): RunBlockedReason[] {
  if (readiness === null || readiness.can_execute
    || readiness.blocked_reasons.some((reason) => reason.code === 'cell_admission_pending')) return [];
  return readiness.blocked_reasons
    .filter((reason) => reason.code !== 'run_in_progress' && reason.code !== 'program_motion_running');
}

/** One Execute/Resume blocked reason, with the ids it names. */
export function blockedReasonText(reason: RunBlockedReason): string {
  const subject = reason.component_id ?? reason.rule_id ?? reason.signal_id;
  const text = codedErrorText(reason);
  const cause = reason.cause === undefined ? '' : ` — cause: ${causeText(reason.cause)}`;
  return `${subject === undefined ? text : `${subject}: ${text}`}${cause}`;
}

/**
 * The `rule_holds` reason gating motion of these components, as the
 * backend's `rule_hold_meets_program`: `everything` always; `all_motion`
 * when they move anything; execution groups when they share a component.
 */
export function ruleHoldMeeting(
  reasons: readonly RunBlockedReason[],
  motionComponentIds: readonly string[],
): RunBlockedReason | null {
  return reasons.find((reason) => reason.code === 'rule_holds' && (
    reason.scope === 'all_motion' ? motionComponentIds.length > 0
      : reason.scope === 'execution_groups'
        ? (reason.component_ids ?? []).some((id) => motionComponentIds.includes(id))
        : true)) ?? null;
}

export interface RunEndPresentation {
  label: string;
  tone: PresentationTone;
  text: string;
}

/** The disk check's Halt: its source label, a catalogue reason token. */
const DISK_CANNOT_KEEP_RECORDS_SOURCE = 'disk_cannot_keep_records';

/** The catalogue reason of each Stop kind with an operator text, as the cause of a Halt. */
const HALT_CAUSE_REASONS: Readonly<Record<string, string>> = {
  halt: 'halt_by_operator',
  internal_fault: 'halt_internal_fault',
  stop_failed_halt: 'halt_stop_failed',
  runner_loss: 'halt_runner_loss',
};

/**
 * Why the run is halted, from the Stop that froze it (run status `halt`), in the catalogue's
 * compact text; null for a kind with no operator text (planned stop, Program end, unknown).
 */
export function haltCauseText(halt: { kind: string; sourceLabel: string | null } | null): string | null {
  if (halt === null || !Object.hasOwn(HALT_CAUSE_REASONS, halt.kind)) {
    return null;
  }
  const reason = halt.kind === 'halt' && halt.sourceLabel === DISK_CANNOT_KEEP_RECORDS_SOURCE
    ? DISK_CANNOT_KEEP_RECORDS_SOURCE : HALT_CAUSE_REASONS[halt.kind];
  return compactText(reason);
}

/** Why a run ended. */
export function runEndPresentation(end: ProgramRunEnd, label?: CollisionBodyLabel): RunEndPresentation {
  const { details } = end;
  const error = details.error === undefined ? null : typedErrorText(details.error, label);
  switch (end.end_reason) {
    case 'completed':
      return { label: 'Completed', tone: 'neutral', text: 'Completed' };
    case 'failed': {
      const node = details.node_instance_id === undefined ? '' : ` at ${details.node_instance_id}`;
      return { label: 'Ended by failure', tone: 'warning',
        text: `Ended by failure${node}${error === null ? '' : `: ${error}`}` };
    }
    case 'stopped': {
      const who = details.stopped_by === 'rule'
        ? `rule ${details.rule_id ?? ''}`.trim() : 'the operator';
      return { label: 'Stopped', tone: 'warning', text: `Stopped by ${who}` };
    }
    case 'cell_fault': {
      const component = details.component_id ?? 'a component';
      return { label: 'Ended by a cell fault', tone: 'error',
        text: `Ended by a cell fault: ${component}${error === null ? '' : ` (${error})`}` };
    }
  }
}

export const SIGNAL_SOURCE_LABELS: Readonly<Record<SignalSource, string>> = {
  device: 'device',
  manyforge_write: 'ManyForge',
  outside: 'outside',
  not_readable: 'no read-back',
};

export function signalValueText(sample: SignalSample): string {
  if (sample.value === null) return 'unknown';
  if (typeof sample.value === 'boolean') return sample.value ? 'on' : 'off';
  return String(sample.value);
}

/** A sample's age for display: ms below a second, seconds above. */
export function ageText(ageNs: number): string {
  const ms = ageNs / 1e6;
  return ms < 1000 ? `${Math.round(ms)} ms` : `${(ms / 1000).toFixed(1)} s`;
}

/**
 * Shown instead of last values while the backend can't read the execution
 * host's component model (the pushed cell facts are null).
 */
export const COMPONENT_STATES_UNAVAILABLE = "Component states unavailable: the execution host's state can't be read.";

/** The status line of a component without a pushed state. */
export function missingComponentStateText(statesKnown: boolean): string {
  return statesKnown ? 'Not in the cell: the next Apply brings it up.' : COMPONENT_STATES_UNAVAILABLE;
}

const STREAM_LABELS: Readonly<Record<string, string>> = {
  measured_joints: 'Measured joints',
  gripper_feedback: 'Gripper feedback',
  endpoint: 'Model endpoint',
  inputs: 'Inputs',
};

/** Short label of one declared stream id; pose-source ids are `poses/<object>/<policy>`. */
export function streamLabel(streamId: string): string {
  const pose = /^poses\/(.+)\/([^/]+)$/.exec(streamId);
  if (pose) return `Pose ${pose[1]} / ${pose[2]}`;
  const objectPose = /^poses\/([^/]+)$/.exec(streamId);
  if (objectPose) return `Pose ${objectPose[1]}`;
  return STREAM_LABELS[streamId] ?? streamId;
}
