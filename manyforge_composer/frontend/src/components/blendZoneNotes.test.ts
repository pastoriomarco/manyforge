import { describe, expect, it } from 'vitest';
import type { JsonValue, ProgramTreeNode } from '../types/api';
import { blendZoneNotes } from './blendZoneNotes';

const target = (component: string) => ({ component_id: component, command_target_id: 'arm' });
const contact = [{ rule_id: 'tube_into_endplate', b: [], contact: { end_from_fraction: 0 } }];

function move(id: string, parameters: Record<string, JsonValue>, component = 'uf850_arm'): ProgramTreeNode {
  return { node_id: 'motion.move_to_pose', instance_id: id, parameters: { target: target(component), ...parameters },
    children: [] };
}
const sequence = (id: string, children: ProgramTreeNode[], nodeId = 'sequence'): ProgramTreeNode => (
  { node_id: nodeId, instance_id: id, parameters: {}, children });

describe('blendZoneNotes', () => {
  it('notes no contact rule: blended, the next move\'s rules take over at the hand-over (P05 relative_exit)', () => {
    const roots = [sequence('root', [
      move('relative_exit', { blend_zone_m: 0.01, collision_rules: contact }),
      move('relative_retract', { blend_zone_m: 0.02 }),
    ])];
    expect(blendZoneNotes(roots, 'relative_exit')).toEqual([]);
    const into = [sequence('root', [
      move('approach', { blend_zone_m: 0.05 }),
      move('insert', { collision_rules: contact }),
    ])];
    expect(blendZoneNotes(into, 'approach')).toEqual([]);
  });

  it('warns about a missing successor only where the tree is Sequences alone', () => {
    const last = [sequence('root', [move('a', {}), move('b', { blend_zone_m: 0.05 })])];
    expect(blendZoneNotes(last, 'b')[0]).toMatch(/^No later move of the same robot/);
    // Another robot's move is no successor.
    const other = [sequence('root', [move('b', { blend_zone_m: 0.05 }), move('c', {}, 'lite6_arm')])];
    expect(blendZoneNotes(other, 'b')[0]).toMatch(/^No later move of the same robot/);
    // A later move of the same robot in an outer Sequence can follow.
    const outer = [sequence('root', [sequence('inner', [move('b', { blend_zone_m: 0.05 })]), move('c', {})])];
    expect(blendZoneNotes(outer, 'b')).toEqual([]);
    // Inside a Parallel (or any other composite) a successor is not judged.
    const parallel = [sequence('root', [sequence('cycle', [move('b', { blend_zone_m: 0.05 })])], 'parallel')];
    expect(blendZoneNotes(parallel, 'b')).toEqual([]);
  });
  it('names the next move whose end is its result (Move until signal, Probe search)', () => {
    const roots = [sequence('root', [
      move('pick_approach', { blend_zone_m: 0.02 }),
      { ...move('pick_touch', {}), node_id: 'motion.move_until_signal' },
    ])];
    expect(blendZoneNotes(roots, 'pick_approach')[0]).toMatch(/^The next move pick_touch ends where its signal or contact stops it/);
  });

  it("names another robot's move that runs between this move and the next of its robot", () => {
    const roots = [sequence('root', [
      move('a', { blend_zone_m: 0.05 }),
      move('other', {}, 'lite6_arm'),
      move('b', {}),
    ])];
    expect(blendZoneNotes(roots, 'a')).toEqual([
      "Another robot's move other comes before this robot's next move, and the Sequence's order holds: this move stops exactly and the blend zone has no effect.",
    ]);
    // Inside another composite the other robot's move may not run: not judged.
    const maybe = [sequence('root', [
      move('a', { blend_zone_m: 0.05 }),
      sequence('choice', [move('other', {}, 'lite6_arm')], 'fallback'),
      move('b', {}),
    ])];
    expect(blendZoneNotes(maybe, 'a')).toEqual([]);
  });
});
