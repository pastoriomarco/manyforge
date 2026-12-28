import { isFailedMove } from './historyNavigation';
import type { HistorianEvent } from '../types/headless';
import type { CollisionBodyLabel } from '../state/collisionBodyLabels';
import { ageText, blockingPair, codedErrorText, hasPlanningPairCode, typedErrorText } from '../state/componentPresentation';
import { humanizeReasonCode } from '../state/structuredError';

// What a History record says, in words: the lines above the recorded event.
// A member that is absent or of another type says nothing; the recorded event
// below shows it whole.

type Members = Record<string, unknown>;

const members = (value: unknown): Members => (
  typeof value === 'object' && value !== null && !Array.isArray(value) ? value as Members : {});
const rows = (value: unknown): Members[] => (Array.isArray(value) ? value.map(members) : []);
const text = (value: unknown): string | null => (typeof value === 'string' && value !== '' ? value : null);
const number = (value: unknown): number | null => {
  const parsed = typeof value === 'string' && /^\d+$/.test(value) ? Number(value) : value;
  return typeof parsed === 'number' && Number.isFinite(parsed) ? parsed : null;
};
const sentence = (value: string): string => value.charAt(0).toUpperCase() + value.slice(1);
const counted = (count: number, one: string, many = `${one}s`): string => (
  `${count.toLocaleString('en-US')} ${count === 1 ? one : many}`);

/** A recorded typed error as text; null when the value is none. */
function errorText(value: unknown, bodyLabel?: CollisionBodyLabel): string | null {
  const error = members(value);
  const code = text(error.code);
  if (code === null) return null;
  const external = (owner: Members) => {
    const outside = members(owner.external_text);
    return typeof outside.text === 'string' && outside.text !== ''
      ? { external_text: { text: outside.text, cut: outside.cut === true } } : {};
  };
  const cause = members(error.cause);
  const causeCode = text(cause.code);
  return typedErrorText({
    code,
    reason: text(error.reason),
    // The pair is on the owning error, not its lean cause.
    ...(hasPlanningPairCode(code) ? { details: members(error.details) } : {}),
    ...external(error),
    ...(causeCode === null ? {} : {
      cause: { code: causeCode, producer: text(cause.producer) ?? '', ...external(cause),
        ...(text(cause.reason) === null ? {} : { reason: text(cause.reason)! }) },
    }),
  }, bodyLabel);
}

const COMMAND_NAMES: Readonly<Record<string, string>> = {
  resume_halt: 'Resume after Halt',
  discard_halt: 'Discard the Halt',
  blackboard_write: 'Set Program value',
  persistent_value_write: 'Change stored value',
  set_persistent_value: 'Set stored value',
  reset_persistent_value: 'Reset stored value',
  clear_persistent_values: 'Clear stored values',
  reconcile_persistent_values: 'Match stored values to the applied Program',
  stored_values_dropped: 'Stored values not used',
  stored_values_save: 'Save stored values',
  mock_input_set: 'Set Mock input',
  scenario_load: 'Load Scenario',
  scenario_new: 'New Scenario',
  scenario_save: 'Save Scenario',
  workspace_restore: 'Restore the workspace',
  deployment_apply: 'Apply Deployment',
  deployment_revert: 'Revert Deployment',
  program_apply: 'Apply Program',
  program_revert: 'Revert Program',
  scene_preparation: 'Prepare the Scene',
  apply_acknowledge: 'Acknowledge the failed Apply',
  apply_release_for_new: 'Release the failed Apply for New',
  component_recover_enable: 'Recover and Enable a component group',
  component_group_action: 'Component group action',
  handeye_start: 'Start hand-eye calibration',
  handeye_solve: 'Solve hand-eye calibration',
  runtime_scale: 'Speed change',
};

const commandName = (command: string): string => (
  COMMAND_NAMES[command] ?? sentence(humanizeReasonCode(command)));

// The facts of a command shown by name, in this order; the others stay in the
// recorded event.
const COMMAND_FACTS: readonly [string, string][] = [
  ['action', 'Action'], ['members', 'Components'], ['component_id', 'Component'],
  ['signal_id', 'Signal'], ['operation_kind', 'Operation'], ['key', 'Key'], ['keys', 'Keys'],
  ['value', 'Value'], ['scale', 'Speed'], ['reason', 'Reason'], ['scenario_id', 'Scenario'],
  ['path', 'Path'], ['step', 'Step'], ['node_instance_id', 'Node'], ['method', 'Method'],
  ['failed_writes', 'Failed saves'],
];

const WORDED_FACTS = new Set(['action', 'operation_kind', 'reason', 'step']);

function commandLines(payload: Members): string[] {
  const command = text(payload.subject);
  if (command === null) return [];
  const facts = members(payload.command);
  const repeats = number(facts.repeat_count) ?? 1;
  const durationMs = number(facts.duration_ms);
  const outcome = text(payload.outcome);
  const count = repeats === 1 ? '' : ` ${repeats.toLocaleString('en-US')} times`;
  const lines = [`${commandName(command)}: ${outcome === null ? 'ended' : humanizeReasonCode(outcome)}${
    durationMs === null
      ? count
      // The row that ends a run of identical answers counts those after its first.
      : number(facts.failed_writes) === null
        ? `${repeats === 1 ? ' once' : count} more within ${ageText(durationMs * 1e6)}`
        : ` after ${ageText(durationMs * 1e6)}`}`];
  const named = COMMAND_FACTS.flatMap(([name, label]) => {
    const value = facts[name];
    if (typeof value !== 'string' && typeof value !== 'number' && typeof value !== 'boolean') return [];
    const shown = WORDED_FACTS.has(name) && typeof value === 'string'
      ? codedErrorText({ code: value, message: humanizeReasonCode(value) }) : String(value);
    return [`${label}: ${shown}`];
  });
  if (named.length > 0) lines.push(named.join(' · '));
  return lines;
}

function rejectionLines(component: string, payload: Members): string[] {
  const count = number(payload.count);
  if (count === null) return [];
  const source = text(payload.source);
  const start = number(payload.window_start_ns);
  const end = number(payload.window_end_ns);
  const within = start === null || end === null || end <= start ? '' : ` within ${ageText(end - start)}`;
  const first = errorText(payload.first_rejection);
  return [
    component === 'manyforge.manager'
      // The Manager counts the refusals of one command after the first, which has its own row.
      ? `${source === null ? 'Request' : sentence(humanizeReasonCode(source))} refused ${
        count === 1 ? 'once' : `${count.toLocaleString('en-US')} times`} more${within}`
      : `${counted(count, 'request')} rejected from ${source ?? 'other or unknown addresses'}${within}`,
    ...(first === null ? [] : [`First: ${first}`]),
  ];
}

const LATCH_CAUSES: Readonly<Record<string, string>> = {
  fault: 'fault', offline: 'offline', activity_unknown: 'activity unknown', stop: 'stopped',
};

function latchLines(payload: Members): string[] {
  const causes = rows(payload.causes).map((cause) => {
    const code = text(cause.code);
    return `${text(cause.component_id) ?? 'cell'} ${LATCH_CAUSES[String(cause.kind)] ?? humanizeReasonCode(String(cause.kind))}${
      code === null ? '' : ` (${codedErrorText({ code, message: humanizeReasonCode(code) })})`}`;
  }).join(', ');
  const lastedNs = number(payload.duration_ns);
  return [`${payload.latched === true
    ? 'Cell latched' : `Cell latch cleared${lastedNs === null ? '' : ` after ${ageText(lastedNs)}`}`}${
    causes === '' ? '' : `: ${causes}`}`];
}

function previousSessionLines(payload: Members): string[] {
  const exit = members(payload.manager_exit);
  const signal = number(exit.signal);
  const status = typeof exit.exit_status === 'number' ? exit.exit_status : null;
  const failure = errorText(payload.launch_failure);
  const removed = members(payload.removed_files);
  const count = number(removed.count) ?? 0;
  const items = Array.isArray(removed.items) ? removed.items.filter((item) => typeof item === 'string') : [];
  const warning = text(removed.warning);
  return [
    ...(signal !== null ? [`The Manager was ended by signal ${signal}`]
      : status !== null ? [`The Manager exited with status ${status}`] : []),
    ...(failure === null ? [] : [`Launcher: ${failure}`]),
    ...(count === 0 ? [] : [`${counted(count, 'earlier run or History file', 'earlier runs or History files')} removed for room: ${
      items.join(', ')}${items.length < count ? ', …' : ''}`]),
    ...(warning === null ? [] : [`Clean-up warning: ${warning}`]),
  ];
}

function callerLine(payload: Members): string[] {
  const caller = members(payload.caller);
  const by = text(caller.principal_id) ?? text(caller.source_label);
  const from = [text(caller.transport), text(caller.client_address)].filter((part) => part !== null).join(', ');
  if (by === null && from === '') return [];
  return [`Asked by ${by === null ? from : `${humanizeReasonCode(by)}${from === '' ? '' : ` (${from})`}`}`];
}

/** What the record says, one line each; none for a record whose title already says it. */
export function historyRecordLines(
  event: Pick<HistorianEvent, 'component' | 'eventType' | 'payload'>, bodyLabel?: CollisionBodyLabel,
): string[] {
  const { component, eventType, payload } = event;
  const lines: string[] = [];
  if (payload.kind === 'command_finished') lines.push(...commandLines(payload));
  if (eventType === 'requests_rejected') lines.push(...rejectionLines(component, payload));
  if (eventType === 'cell_latch_changed') lines.push(...latchLines(members(payload.journal_payload)));
  if (eventType === 'previous_session_report') lines.push(...previousSessionLines(payload));
  const run = members(payload.run_event);
  const lateTicks = number(run.late_ticks);
  if (lateTicks !== null && lateTicks > 0) {
    const longest = number(run.longest_tick_ms);
    lines.push(`${counted(lateTicks, 'Program tick')} took longer than planned${
      longest === null ? '' : `, the longest ${ageText(longest * 1e6)}`}`);
  }
  const where = [
    ['component_id', 'Component'], ['command_target_id', 'Target'], ['pid', 'Process'], ['command', 'Command'],
  ].flatMap(([name, label]) => {
    const value = payload[name];
    return typeof value === 'string' || typeof value === 'number' ? [`${label} ${value}`] : [];
  });
  // A Program run's end shows its error itself.
  const error = payload.run_end == null ? errorText(payload.error, bodyLabel) : null;
  if (error !== null) lines.push(where.length === 0 ? error : `${where.join(' · ')}: ${error}`);
  for (const motion of rows(members(members(payload.journal_payload).intent).prepared_motion_diagnostics)) {
    const replanned = errorText(motion.replan_error, bodyLabel);
    if (replanned !== null) lines.push(`First path rejected, planned again: ${replanned}`);
  }
  return [...lines, ...callerLine(payload)];
}

/** One saved attempt. Never look up a part by its id in today's Scene. */
export function failedMoveLines(event: Pick<HistorianEvent, 'eventType' | 'payload'>): string[] {
  const { eventType, payload } = event;
  const attempt = members(payload.attempt);
  const subject = text(payload.subject);
  const node = text(attempt.node_instance_id);
  if (!node || !isFailedMove(eventType, subject, payload.outcome)) return [];

  const pose = members(attempt.rejected_pose);
  const facts = members(attempt.pick_evidence);
  const duration = number(attempt.duration_ms);
  const lines = [node + (duration === null ? '' : ' · attempt duration ' + ageText(duration * 1e6))];
  if (pose.joints !== undefined) {
    const tool = members(pose.gripper_joints);
    const names = tool.joint_names;
    const values = tool.positions_si;
    const paired = Array.isArray(names) && Array.isArray(values) && names.length > 0
      && names.length === values.length && names.every(text) && new Set(names).size === names.length
      && values.every(Number.isFinite);
    if (!paired) lines.push('Gripper positions not recorded');
  }
  const tried = number(facts.attempted_count);
  const total = number(facts.candidate_count);
  if (tried !== null && total !== null && total > 0) lines.push(`Tried ${tried} of ${total} candidates`);
  const error = members(payload.error);
  const details = members(error.details);
  // Pick and Place reports both number candidates from 1.
  const index = number(pose.candidate_index) ?? number(details.candidate_index);
  const stage = text(pose.stage) ?? text(details.failure_stage);
  const roll = number(facts.roll_deg);
  const direction = facts.straight_down === true ? 'Straight down'
    : roll === null ? null : roll === 0 ? 'Slope matched' : `Roll ${roll > 0 ? '+' : ''}${roll}°`;
  const detail = [index === null || index < 1 ? null : `Candidate ${index}`, stage?.replaceAll('_', ' '), direction]
    .filter(Boolean).join(' · ');
  if (detail) lines.push(detail);
  for (const [label, object] of [['Target', members(facts.target)], ['Blocked by', members(facts.blocker)]] as const) {
    const id = text(object.scene_resource_id);
    if (!id) continue;
    const position = members(members(object.pose_in_cell).position_m);
    const xyz = [position.x_m, position.y_m, position.z_m].map(number);
    const location = xyz.every((v): v is number => v !== null)
      ? ' · cell XYZ ' + xyz.map((v) => (v * 1000).toFixed(1)).join(', ') + ' mm'
      : ' · Object position not recorded';
    lines.push(label + ' ' + id + location);
  }
  const { a, b } = blockingPair({ code: text(error.code) ?? '', reason: text(error.reason),
    details });
  const saved = [members(facts.target).scene_resource_id, members(facts.blocker).scene_resource_id];
  if ([a, b].some((id) => {
    if (typeof id !== 'string' || !id.startsWith('scene/')) return false;
    const end = id.lastIndexOf('/shape/');
    return end > 6 && !saved.includes(id.slice(6, end));
  })) lines.push('Object position not recorded');
  return lines;
}
