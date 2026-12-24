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
  it('names a next Probe search, which never blends; a next Move until signal is blended into', () => {
    const probe = [sequence('root', [
      move('pick_approach', { blend_zone_m: 0.02 }),
      { ...move('pick_touch', {}), node_id: 'motion.probe_search' },
    ])];
    expect(blendZoneNotes(probe, 'pick_approach')).toEqual([
      'The next move pick_touch is a Probe search, which never blends: this move stops exactly.',
    ]);
    const signal = [sequence('root', [
      move('pick_approach', { blend_zone_m: 0.02 }),
      { ...move('pick_touch', {}), node_id: 'motion.move_until_signal' },
    ])];
    expect(blendZoneNotes(signal, 'pick_approach')).toEqual([]);
  });

  it('notes a Move until signal whose end without a trip does not continue or writes a stop pose', () => {
    const until = (id: string, parameters: Record<string, JsonValue>): ProgramTreeNode => (
      { ...move(id, parameters), node_id: 'motion.move_until_signal' });
    const chain = (first: ProgramTreeNode) => [sequence('root', [first, until('second', {})])];
    // Same or different signal: the default on_no_signal (success) continues.
    expect(blendZoneNotes(chain(until('first', { blend_zone_m: 0.01 })), 'first')).toEqual([]);
    expect(blendZoneNotes(chain(until('first', { blend_zone_m: 0.01, on_no_signal: 'success' })), 'first')).toEqual([]);
    expect(blendZoneNotes(chain(until('first', { blend_zone_m: 0.01, on_no_signal: 'failure' })), 'first')[0])
      .toMatch(/^An end without a trip does not continue/);
    const bound = { ...until('first', { blend_zone_m: 0.01 }),
      value_sources: { on_no_signal: { kind: 'blackboard_key', reference: 'route' } } } as ProgramTreeNode;
    expect(blendZoneNotes(chain(bound), 'first')[0]).toMatch(/^An end without a trip does not continue/);
    expect(blendZoneNotes(chain(until('first', { blend_zone_m: 0.01, stop_pose_key: 'touched' })), 'first')[0])
      .toMatch(/^This move writes the pose where the robot stops/);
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
