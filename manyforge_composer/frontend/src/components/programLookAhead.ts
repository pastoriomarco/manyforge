import { ERROR_CATALOG } from '../api/errorCatalog.generated';
import { CATEGORY_FAMILY_COLORS } from '../styles/tokens';
import type {
  ProgramBlendReason,
  ProgramBlendResult,
  ProgramExecutionSelectionControls,
  ProgramLookAheadEntry,
  ProgramMotionMark,
} from '../types/api';

interface LookAheadDot {
  key: string;
  color: string;
  tooltip: string;
}

export interface ProgramLookAheadIndicators {
  dots: LookAheadDot[];
  mark?: string;
}

function stopReason({ code, nodeKind, otherTimings, dependsOn }: ProgramLookAheadEntry['reason']): string {
  switch (code) {
    case 'blocking_node': {
      const blocking = nodeKind === null ? 'Blocking node' : `Blocking node (${nodeKind})`;
      const timings = otherTimings?.map((timing) => timing.replaceAll('_', ' ')).join(', ');
      return timings ? `${blocking}. Other timings are ${timings}.` : blocking;
    }
    case 'later_motion_depends': {
      const dependency = dependsOn === 'tool_or_scene' ? 'the tool or scene'
        : dependsOn === 'end_position' ? 'the end position'
          : dependsOn === 'value' ? 'a value that can still be written' : null;
      return dependency === null ? 'A later motion has a dependency' : `A later motion depends on ${dependency}`;
    }
    case 'parallel_boundary': return 'Parallel boundary';
    case 'reaction_scope': return 'Reaction scope';
    case 'window_full': return 'Look-ahead window full';
    case 'end_of_branch': return 'End of branch';
  }
}

const BLEND_REASONS: Record<ProgramBlendReason['code'], string> = {
  look_ahead_stopped: 'No motion to blend into: look-ahead stopped',
  tree_not_there_yet: 'The tree cannot reach the node at the commit point',
  not_prepared_in_time: 'The motion was not prepared in time',
  joined_path_in_collision: 'The joined path is in collision',
  value_changed_too_late: 'A value changed too late',
  speed_changed_before_commit: 'Speed changed before the commit',
  joined_path_unavailable: 'The joined path is unavailable',
  controller_rejected: 'The controller rejected the blend',
  scene_changed_before_send: 'The scene changed before the next motion was sent',
  collision_monitoring_changed_before_send: 'Collision monitoring changed before the next motion was sent',
  send_window_missed: 'The next motion could not be sent in time',
  controller_state_unconfirmed: "The robot's current motion could not be confirmed when the next motion was sent",
  motion_changed_before_send: 'The current motion changed before the next motion was sent',
  send_refused: 'The next motion could not be sent',
  preparation_not_started: "The next motion's preparation did not start before this motion ended",
  goal_moved_before_send: "The next motion's goal moved before it was sent",
  preparation_failed: 'The next motion could not be planned',
};

/** Whether `code` is a typed blend reason code this client knows. */
export function isBlendReasonCode(code: string): code is ProgramBlendReason['code'] {
  return Object.hasOwn(BLEND_REASONS, code);
}

/** The operator cause text for a typed blend reason code. */
export function blendReasonText(code: ProgramBlendReason['code']): string {
  return BLEND_REASONS[code];
}

/**
 * The catalog title of the typed refusal behind a blend miss's class (OD-652),
 * or null when none was typed or the catalog does not know it.
 */
export function blendRefusalTitle(errorReason: string | null): string | null {
  return errorReason !== null && Object.hasOwn(ERROR_CATALOG, errorReason) ? ERROR_CATALOG[errorReason][0] : null;
}

/** A typed blend reason with the node it names, when it names one. */
export function blendReasonWithNode(code: ProgramBlendReason['code'], node: string | null): string {
  const text = BLEND_REASONS[code];
  if (code === 'look_ahead_stopped') {
    // No node: the look-ahead is off (no motions prepared ahead).
    return node === null ? 'No motion to blend into: look-ahead is off' : `${text} at ${node}`;
  }
  return node === null ? text : `${text} (${node})`;
}

function blendReason(reason: ProgramBlendReason): string {
  return blendReasonWithNode(reason.code, reason.nodeInstanceId);
}

const JOIN_FAILURES: Record<string, string> = {
  zero_translation: 'the moves share no TCP travel to blend',
  pure_rotation: 'the move only rotates the TCP',
  frames: 'the moves use different frames',
  collision_authority: 'the moves have different collision rules',
  connector: 'no connector onto the joined path qualified',
  limit: 'a motion limit',
  continuity: 'the joined path does not continue the current motion',
};

const JOIN_PARTS: Record<string, string> = {
  approach: 'on the approach side',
  corner: 'in the corner',
  departure: 'after the zone',
};

const formatted = (value: number, digits: number) => value.toFixed(digits);

/**
 * The failing check of a joined path's typed refusal (`planning_failure`
 * `join_*` details): which check, measured against allowed, and where, e.g.
 * "TCP speed 0.29 m/s > 0.20 m/s on the approach side"; null without one.
 */
export function blendJoinCheckText(details: Readonly<Record<string, unknown>> | undefined): string | null {
  if (details === undefined) return null;
  const { join_check: check, join_measured: measured, join_allowed: allowed,
    join_part: part, join_failure: failure } = details;
  const where = typeof part === 'string' && Object.hasOwn(JOIN_PARTS, part) ? ` ${JOIN_PARTS[part]}` : '';
  if (typeof measured === 'number' && typeof allowed === 'number') {
    if (check === 'tcp_linear_speed') {
      return `TCP speed ${formatted(measured, 2)} m/s > ${formatted(allowed, 2)} m/s${where}`;
    }
    if (check === 'line_translation') {
      return `Line deviation ${formatted(measured * 1000, 1)} mm > ${formatted(allowed * 1000, 1)} mm${where}`;
    }
    if (check === 'line_rotation') {
      const degrees = (radians: number) => formatted((radians * 180) / Math.PI, 1);
      return `Orientation deviation ${degrees(measured)}° > ${degrees(allowed)}°${where}`;
    }
  }
  if (typeof failure === 'string' && Object.hasOwn(JOIN_FAILURES, failure)) {
    const text = JOIN_FAILURES[failure];
    return `Failed check: ${text}${where}`;
  }
  return null;
}

/**
 * A blend miss's typed causes after its class: the catalog title of the
 * original refusal (OD-652) and the failing check of the joined path, each
 * ending in a period; '' without either.
 */
export function blendMissCauses(errorReason: string | null,
  error: Readonly<{ details: Record<string, unknown> }> | null): string {
  const refusal = blendRefusalTitle(errorReason);
  const check = blendJoinCheckText(error?.details);
  return [refusal, check].filter((text) => text !== null).map((text) => ` ${text}.`).join('');
}

function lastBlendText(last: ProgramBlendResult): string {
  return last.joined ? 'Last blend joined.'
    : `Last blend was not possible. ${blendReason(last.reason)}.${blendMissCauses(last.errorReason, last.error)}`;
}

function motionMarkTooltip(mark: ProgramMotionMark): string {
  const current = mark.blend === null ? (mark.prepared ? 'Planned ahead' : '')
    : mark.blend.status === 'ready' ? 'Blend ready'
      : `Will stop exactly. ${blendReason(mark.blend.reason)}.`;
  if (mark.lastBlend === null) return current;
  const last = lastBlendText(mark.lastBlend);
  return current ? `${current}\n${last}` : last;
}

const COLORS = Object.values(CATEGORY_FAMILY_COLORS);
export type ProgramLookAheadGroup = Pick<ProgramExecutionSelectionControls['groups'][number],
  'groupId' | 'runtimeScaleSelector'>;

function robotKey({ componentId, commandTargetId }: ProgramLookAheadEntry['robot']): string {
  return JSON.stringify([componentId, commandTargetId]);
}

/** Project the pushed state onto visible Program nodes independently of node status. */
export function programLookAheadIndicators(
  entries: readonly ProgramLookAheadEntry[] | undefined,
  motionMarks: Readonly<Record<string, ProgramMotionMark>> | undefined,
  groups: readonly ProgramLookAheadGroup[] | undefined,
): ReadonlyMap<string, ProgramLookAheadIndicators> {
  const nodes = new Map<string, ProgramLookAheadIndicators>();
  for (const [node, mark] of Object.entries(motionMarks ?? {})) {
    nodes.set(node, { dots: [], mark: motionMarkTooltip(mark) });
  }
  if (nodes.size === 0 || !entries?.length) return nodes;

  const groupsByRobot = new Map<string, string | null>();
  const groupIds = groups?.filter((group) => group.groupId !== 'all').map((group) => group.groupId).sort() ?? [];
  const allRobots = new Set<string>();
  for (const { groupId, runtimeScaleSelector } of groups ?? []) {
    if (runtimeScaleSelector === null) continue;
    const targets = runtimeScaleSelector.kind === 'group' ? runtimeScaleSelector.groupTargets : [runtimeScaleSelector];
    for (const target of targets) {
      const robot = robotKey(target);
      allRobots.add(robot);
      if (groupId === 'all') continue;
      // When a robot belongs to several selections the cursor does not say which one owns it.
      const previous = groupsByRobot.get(robot);
      groupsByRobot.set(robot, previous === undefined || previous === groupId ? groupId : null);
    }
  }
  const ungrouped = [...allRobots].filter((robot) => !groupsByRobot.get(robot)).sort();
  const colorByGroup = new Map(groupIds.map((group, index) => [group, index]));
  const colorByUngroupedRobot = new Map(ungrouped.map((robot, index) => [robot, groupIds.length + index]));
  for (const entry of entries) {
    const robot = robotKey(entry.robot);
    const group = groupsByRobot.get(robot);
    let colorIndex = colorByGroup.get(group ?? '') ?? colorByUngroupedRobot.get(robot);
    if (colorIndex === undefined) {
      colorIndex = 0;
      for (let at = 0; at < robot.length; at += 1) {
        colorIndex = (colorIndex * 31 + robot.charCodeAt(at)) % COLORS.length;
      }
    }
    const indicators = nodes.get(entry.stopsAt) ?? { dots: [] };
    indicators.dots.push({
      key: JSON.stringify([robot, entry.branch]),
      color: COLORS[colorIndex % COLORS.length],
      tooltip: `${entry.robot.componentId} / ${entry.robot.commandTargetId}, branch ${entry.branch}. ${stopReason(entry.reason)}`,
    });
    nodes.set(entry.stopsAt, indicators);
  }
  return nodes;
}

export function sameLookAheadIndicators(
  left: ProgramLookAheadIndicators | undefined,
  right: ProgramLookAheadIndicators | undefined,
): boolean {
  return left === right || (left !== undefined && right !== undefined
    && left.mark === right.mark && left.dots.length === right.dots.length
    && left.dots.every(({ key, color, tooltip }, i) => {
      const dot = right.dots[i];
      return key === dot.key && color === dot.color && tooltip === dot.tooltip;
    }));
}
