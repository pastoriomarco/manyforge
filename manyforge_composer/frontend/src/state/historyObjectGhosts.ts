import type { LogicalSceneObject, LogicalSceneShape, QuaternionXyzwTuple, Vector3Tuple } from '../types/api';

export interface HistoryObjectGhost {
  role: 'target' | 'blocker';
  id: string;
  position: Vector3Tuple;
  orientation: QuaternionXyzwTuple;
  shape: LogicalSceneShape;
}

type Row = Record<string, unknown>;
const row = (value: unknown): Row => value !== null && typeof value === 'object' && !Array.isArray(value)
  ? value as Row : {};
const finite = (value: unknown): value is number => typeof value === 'number' && Number.isFinite(value);
const positive = (value: unknown): value is number => finite(value) && value > 0;

function xyz(value: unknown) {
  const { x_m: x, y_m: y, z_m: z } = row(value);
  return finite(x) && finite(y) && finite(z) ? { x, y, z } : null;
}

function savedShape(saved: Row, objects: readonly LogicalSceneObject[], ownerAvailable: boolean): LogicalSceneShape | null {
  const { box_dimensions_m: box, sphere_radius_m: sphere, cylinder_radius_m: radius,
    cylinder_height_m: height, mesh_scale: scale } = saved;
  if ([box, sphere, radius ?? height, scale].filter((v) => v !== undefined).length !== 1) return null;
  if (box !== undefined) {
    const size = xyz(box);
    return size && [size.x, size.y, size.z].every(positive) ? { type: 'box', dimensions_m: size } : null;
  }
  if (positive(sphere)) return { type: 'sphere', radius_m: sphere };
  if (positive(radius) && positive(height)) return { type: 'cylinder', radius_m: radius, height_m: height };

  // A resolver's converted asset hash is not the source digest. Only the
  // applied perception model has an unambiguous mesh reference here.
  const { perception_component_id: provider, mesh_index: index } = saved;
  const size = xyz(scale);
  if (!ownerAvailable || saved.mesh_digest !== undefined || typeof provider !== 'string' || !provider ||
      !finite(index) || !Number.isSafeInteger(index) || index < 0 ||
      !size || ![size.x, size.y, size.z].every(positive)) return null;
  let match: Extract<LogicalSceneShape, { type: 'mesh' }> | null = null;
  for (const object of objects) {
    const source = object.observed_set;
    if (source?.perception_component_id !== provider || (source.mesh_index ?? 0) !== index) continue;
    const [shape] = object.collision_shapes;
    if (object.collision_shapes.length !== 1 || shape.type !== 'mesh' || !shape.resource_uri ||
        shape.scale.x !== size.x || shape.scale.y !== size.y || shape.scale.z !== size.z ||
        (match && match.resource_uri !== shape.resource_uri)) return null;
    match = shape;
  }
  return match;
}

/** Called only after matching the captured Applied model. Current observations
 * may identify mesh assets, never an object's saved pose or instance identity. */
export function historyObjectGhosts(evidence: unknown, sceneObjects: readonly LogicalSceneObject[], ownerAvailable = true) {
  const ghosts: HistoryObjectGhost[] = [];
  const missing: string[] = [];
  const facts = row(evidence);
  for (const role of ['target', 'blocker'] as const) {
    if (facts[role] === undefined) continue;
    const saved = row(facts[role]);
    const id = saved.scene_resource_id;
    const pose = row(saved.pose_in_cell);
    const position = xyz(pose.position_m);
    const { x, y, z, w } = row(pose.orientation);
    const label = role === 'target' ? 'Target' : 'Blocking object';
    if (typeof id !== 'string' || !id || !position || !finite(x) || !finite(y) || !finite(z) || !finite(w)
      || Math.abs(Math.hypot(x, y, z, w) - 1) > 1e-6) {
      missing.push(label + ' pose unavailable');
      continue;
    }
    const shape = savedShape(saved, sceneObjects, ownerAvailable);
    if (!shape) {
      missing.push(label + ' geometry unavailable');
      continue;
    }
    ghosts.push({ role, id, position: [position.x, position.y, position.z], orientation: [x, y, z, w], shape });
  }
  return { ghosts, missing };
}
