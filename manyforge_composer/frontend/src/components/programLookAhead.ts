import { CATEGORY_FAMILY_COLORS } from '../styles/tokens';
import type {
  ProgramBlendReason,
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
  look_ahead_stopped: 'Look-ahead stopped',
  tree_not_there_yet: 'The tree cannot reach the node at the commit point',
  not_prepared_in_time: 'The motion was not prepared in time',
  joined_path_in_collision: 'The joined path is in collision',
  value_changed_too_late: 'A value changed too late',
  speed_changed_before_commit: 'Speed changed before the commit',
  joined_path_unavailable: 'The joined path is unavailable',
  controller_rejected: 'The controller rejected the blend',
};

function blendReason(reason: ProgramBlendReason): string {
  const text = BLEND_REASONS[reason.code];
  return reason.nodeInstanceId === null ? text : `${text} (${reason.nodeInstanceId})`;
}

function motionMarkTooltip(mark: ProgramMotionMark): string {
  const current = mark.blend === null ? (mark.prepared ? 'Planned ahead' : '')
    : mark.blend.status === 'ready' ? 'Blend ready'
      : `Will stop exactly. ${blendReason(mark.blend.reason)}.`;
  if (mark.lastBlendNotPossible === null) return current;
  const last = `Last blend was not possible. ${blendReason(mark.lastBlendNotPossible)}.`;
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
