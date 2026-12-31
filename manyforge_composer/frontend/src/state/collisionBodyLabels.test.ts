import { describe, expect, it } from 'vitest';

import type { LogicalSceneObject, SourceModelProjection } from '../types/api';
import { collisionBodyLabel, sceneResourceLabel } from './collisionBodyLabels';
import { runEndPresentation, typedErrorText } from './componentPresentation';
import { typedErrorDisplay } from './structuredError';
import { historyRecordLines } from '../components/historyRecordFacts';

const jaw = 'component/pincopen/model/tool/body/grip/collision/1';
const marker = 'scene/bin_perception.part.1.3/shape/0';
const map = 'occupancy/cell-map';
const model = {
  targets: [],
  occurrences: [{ component_id: 'pincopen', model_instance_id: 'tool', collision_bodies: [{
    collision_body_role_id: 'grip', source_link_names: ['po_right_jaw', 'po_left_jaw'],
  }], links: [
    { source_link_name: 'po_left_jaw', viewer_link_name: 'mf1_link_9a451d3a' },
  ] }],
} as unknown as SourceModelProjection;
const objects = [{ scene_resource_id: 'bin_perception.part.1.3', collision_shapes: [{}] }] as LogicalSceneObject[];
const label = (id: string) => collisionBodyLabel(id, model, objects);

describe('collision names from the retained model and Scene', () => {
  it('resolves a passive camera without a command target', () => {
    const camera = { ...model, occurrences: [{ ...model.occurrences[0], component_id: 'bin_camera',
      model_instance_id: 'bin_camera.model', links: [{ source_link_name: 'camera_link', viewer_link_name: 'cam' }],
      collision_bodies: [{ collision_body_role_id: 'default_collision', source_link_names: ['camera_link'] }] }] };
    expect(collisionBodyLabel('component/bin_camera/model/bin_camera.model/body/default_collision/collision/0',
      camera, [])).toBe('bin_camera camera_link');
  });

  it('uses the exact source link, Scene part and map without guessing unknown or stale IDs', () => {
    expect(label(jaw)).toBe('pincopen po_left_jaw');
    expect(label(marker)).toBe('part 1.3');
    expect(sceneResourceLabel('bin_perception.part.1.3')).toBe(label(marker));
    expect(label(map)).toBe('occupancy map');
    for (const id of ['occupancy/', 'mf1_link_unknown', 'scene/missing/shape/0',
      'scene/bin_perception.part.1.3/shape/1', 'component/pincopen/model/tool/body/grip/collision/0']) {
      expect(label(id)).toBe(id);
    }
    expect(collisionBodyLabel(jaw, null, [])).toBe(jaw);
    expect(collisionBodyLabel(marker, model, [])).toBe(marker);
  });

  it.each([
    ['no_feasible_candidate', null, 'contact', marker, 'pincopen po_left_jaw touches part 1.3'],
    ['ik_failed', 'native_ik_collision', 'clearance', map, 'pincopen po_left_jaw is too close to occupancy map'],
    ['planning_failed', 'native_start_state_collision', undefined, map,
      'Start position · pincopen po_left_jaw touches occupancy map'],
    ['planning_failed', 'native_goal_state_collision', 'clearance', marker,
      'Goal pose · pincopen po_left_jaw is too close to part 1.3'],
  ] as const)('shows the same pair on %s/%s in the warning, hold, end and History', (code, reason, classification, b, text) => {
    const error = { code, reason, producer: 'planner', details: {
      collision_body_a: jaw, collision_body_b: b, ...(classification ? { classification } : {}),
    } };
    expect(typedErrorText(error, label)).toBe(text);
    expect(typedErrorDisplay(error, null, label)).toMatchObject({
      message: text, details: { collision_body_a: label(jaw), collision_body_b: label(b) },
    });
    expect(runEndPresentation({ end_reason: 'failed', details: { error } }, label).text)
      .toBe(`Ended by failure: ${text}`);
    expect(historyRecordLines({ component: 'manyforge.program_runner', eventType: 'program_node_attempt_finished',
      payload: { error } }, label)).toEqual([text]);
    expect(error.details.collision_body_a).toBe(jaw);
  });
});
