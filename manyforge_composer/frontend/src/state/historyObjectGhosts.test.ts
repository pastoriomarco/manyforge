import { describe, expect, it } from 'vitest';
import type { LogicalSceneObject } from '../types/api';
import { historyObjectGhosts } from './historyObjectGhosts';

const saved = {
  scene_resource_id: 'marker',
  pose_in_cell: {
    position_m: { x_m: 0.1, y_m: -0.07, z_m: 0.2 },
    orientation: { w: 0, x: 0, y: 1, z: 0 },
  },
};
const mesh = { ...saved, perception_component_id: 'sensor', mesh_index: 0,
  mesh_scale: { x_m: 1, y_m: 1, z_m: 1 } };
function observed(id: string, uri = 'parts/barrel.stl'): LogicalSceneObject {
  return {
    scene_resource_id: id,
    observed_set: { perception_component_id: 'sensor' },
    collision_shapes: [{ type: 'mesh', resource_uri: uri, scale: { x: 1, y: 1, z: 1 } }],
    placement: { kind: 'cell_fixed', cell_id: 'cell', pose_in_cell: {
      position_m: { x: 97, y: 98, z: 99 }, orientation_xyzw: [0, 0, 0, 1],
    } },
    provider_evidence: null,
  };
}

describe('History object ghosts', () => {
  it('uses the saved cell pose and dimensions for both roles, even when IDs have been reused', () => {
    const target = { ...saved, cylinder_radius_m: 0.006, cylinder_height_m: 0.12 };
    const blocker = { ...saved, scene_resource_id: 'box', box_dimensions_m: { x_m: 1, y_m: 2, z_m: 3 } };
    expect(historyObjectGhosts({ target, blocker }, [observed('marker')], false)).toEqual({
      ghosts: [
        { role: 'target', id: 'marker', position: [0.1, -0.07, 0.2], orientation: [0, 1, 0, 0],
          shape: { type: 'cylinder', radius_m: 0.006, height_m: 0.12 } },
        { role: 'blocker', id: 'box', position: [0.1, -0.07, 0.2], orientation: [0, 1, 0, 0],
          shape: { type: 'box', dimensions_m: { x: 1, y: 2, z: 3 } } },
      ], missing: [],
    });
  });

  it('resolves a unique model mesh across instances and never borrows their poses', () => {
    const current = [observed('another'), observed('third')];
    const { ghosts, missing } = historyObjectGhosts({ target: mesh }, current);
    expect(missing).toEqual([]);
    expect(ghosts).toEqual([{ role: 'target', id: 'marker', position: [0.1, -0.07, 0.2],
      orientation: [0, 1, 0, 0], shape: current[0].collision_shapes[0] }]);
  });

  it('omits absent, ambiguous or mismatched mesh references without hiding a valid sibling', () => {
    const current = [observed('marker')];
    const blocker = { ...saved, scene_resource_id: 'other', sphere_radius_m: 0.02 };
    const unresolved = (target: unknown, objects = current, owner = true) => {
      const result = historyObjectGhosts({ target, blocker }, objects, owner);
      expect(result.missing).toEqual(['Target geometry unavailable']);
      expect(result.ghosts.map((item) => item.role)).toEqual(['blocker']);
    };
    unresolved(saved);
    unresolved(mesh, current, false);
    unresolved(mesh, []);
    unresolved(mesh, [...current, observed('another', 'different.stl')]);
    unresolved({ ...mesh, mesh_index: 1 });
    unresolved({ ...mesh, perception_component_id: 'other' });
    unresolved({ ...mesh, mesh_scale: { x_m: 2, y_m: 1, z_m: 1 } });
    unresolved({ ...saved, mesh_digest: 'sha256:' + 'b'.repeat(64), mesh_scale: mesh.mesh_scale });
    unresolved({ ...saved, cylinder_radius_m: 0.1 });
    unresolved({ ...saved, sphere_radius_m: -1 });
    unresolved({ ...mesh, sphere_radius_m: 0.1 });
  });

  it('rejects invalid poses and treats absent records as empty', () => {
    const target = { ...mesh, pose_in_cell: { ...mesh.pose_in_cell, orientation: { x: 0, y: 0, z: 0, w: 0 } } };
    expect(historyObjectGhosts({ target }, [observed('marker')])).toEqual({
      ghosts: [], missing: ['Target pose unavailable'],
    });
    expect(historyObjectGhosts(null, [])).toEqual({ ghosts: [], missing: [] });
  });
});
