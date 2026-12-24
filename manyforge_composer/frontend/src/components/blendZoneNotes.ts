import type { ProgramTreeNode } from '../types/api';
import { flattenProgramForest } from '../utils/programAuthoring';


function targetKey(node: ProgramTreeNode): string | null {
  const target = node.parameters.target;
  if (target === null || typeof target !== 'object' || Array.isArray(target)) return null;
  return JSON.stringify([target.component_id ?? null, target.command_target_id ?? null]);
}

/**
 * Display-only notes under a motion's blend zone when the zone can never take
 * effect, by the look-ahead's rules (spec 400 §7.4.4; look_ahead.cpp,
 * captured_program.cpp ContinuesWithoutTrip): a Move until signal whose end
 * without a trip does not continue (on_no_signal failure or from a value
 * source) or that writes a stop pose; the next move is a Probe search;
 * another robot's move comes first (the Sequence's order holds); and a move
 * no later move of the same robot follows. A contact collision rule or a
 * signal rule is no reason: blended, the next move's rules take over at the
 * hand-over. Only certain cases: a zone bound to a value source is checked
 * as if positive, and a move inside anything but Sequences is not judged for a
 * missing successor. Never refuses; the user owns the Program logic.
 */
export function blendZoneNotes(roots: ProgramTreeNode[], selectedId: string | null): string[] {
  if (selectedId === null) return [];
  const flat = flattenProgramForest(roots);
  const at = flat.findIndex(({ node }) => node.instance_id === selectedId);
  if (at < 0) return [];
  const { node, parentId, index } = flat[at];
  const zone = node.parameters.blend_zone_m;
  const bound = node.value_sources?.blend_zone_m !== undefined;
  if (!bound && !(typeof zone === 'number' && zone > 0)) return [];
  if (node.node_id === 'motion.move_until_signal') {
    if (node.value_sources?.on_no_signal !== undefined || node.parameters.on_no_signal === 'failure') {
      return ['An end without a trip does not continue to the next move (on_no_signal), so this move always stops exactly and the blend zone has no effect.'];
    }
    if (node.parameters.stop_pose_key !== undefined) {
      return ['This move writes the pose where the robot stops (stop_pose_key), so it always stops exactly and the blend zone has no effect.'];
    }
  }
  const target = targetKey(node);
  if (target === null) return [];
  const byId = new Map(flat.map((entry) => [entry.node.instance_id, entry]));
  const parent = parentId === null ? null : byId.get(parentId)?.node ?? null;
  const next = parent?.node_id === 'sequence' ? parent.children[index + 1] : undefined;
  if (next !== undefined && next.node_id === 'motion.probe_search' && targetKey(next) === target) {
    return [`The next move ${next.instance_id} is a Probe search, which never blends: this move stops exactly.`];
  }
  // Every ancestor a Sequence: the tree runs on in document order, so a later
  // move of the same robot can only come after this node.
  for (let ancestor = parentId; ancestor !== null; ancestor = byId.get(ancestor)?.parentId ?? null) {
    if (byId.get(ancestor)?.node.node_id !== 'sequence') return [];
  }
  const laterMotions = flat.slice(at + 1).filter(({ node: other }) => other.node_id.startsWith('motion.'));
  const sameRobot = laterMotions.findIndex(({ node: other }) => targetKey(other) === target);
  if (sameRobot < 0) {
    return ['No later move of the same robot follows this move, so it always stops exactly and the blend zone has no effect.'];
  }
  // Another robot's move before it, on a path of Sequences alone, always runs
  // in between: the Sequence's order holds, so this move stops exactly first.
  const between = laterMotions.slice(0, sameRobot).find(({ parentId: up }) => {
    for (let ancestor = up; ancestor !== null; ancestor = byId.get(ancestor)?.parentId ?? null) {
      if (byId.get(ancestor)?.node.node_id !== 'sequence') return false;
    }
    return true;
  });
  return between === undefined ? [] : [`Another robot's move ${between.node.instance_id} comes before this robot's next move, and the Sequence's order holds: this move stops exactly and the blend zone has no effect.`];
}
