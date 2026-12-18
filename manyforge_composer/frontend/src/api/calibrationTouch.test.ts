import { afterEach, expect, it, vi } from 'vitest';
import { readTouchPosition } from './calibrationTouch';

const binding = 'sha256:' + 'a'.repeat(64);
const robot = { controllableComponentId: 'arm', commandTargetId: 'motion',
  baseFrame: { componentId: 'arm', frameId: 'base' } };
const tcp = { componentId: 'tool', targetId: 'gripper', frameComponentId: 'tool', frameRoleId: 'tcp' };

afterEach(() => { vi.unstubAllGlobals(); });

function respond(programBindingId: string) {
  vi.stubGlobal('fetch', async (_url: string, init: RequestInit) => {
    const query = JSON.parse(String(init.body));
    expect(query).toEqual({ schema_version: 'manyforge.target_observation_query.v3', kind: 'frame_pose',
      program_binding_id: binding, target: { component_id: 'arm', command_target_id: 'motion' },
      frame: { component_id: 'tool', frame_id: 'tcp' }, relative_to_frame: { component_id: 'arm', frame_id: 'base' } });
    return Response.json({ api_version: 'manyforge.execution_command_response.v8', ok: true, command: 'query_target',
      target_observation: { ...query, schema_version: 'manyforge.target_observation.v3',
        program_binding_id: programBindingId, source_epoch: 'robot', source_sequence: 123,
        value: { position_m: { x_m: 0.1, y_m: -0.2, z_m: 0.3 }, orientation: { x: 0, y: 0, z: 0, w: 1 } } } });
  });
}

it('reads the tool frame relative to the selected arm base on demand', async () => {
  respond(binding);
  await expect(readTouchPosition(binding, robot, tcp)).resolves.toEqual([0.1, -0.2, 0.3]);
});

it('does not record a pose from a different binding', async () => {
  respond('sha256:' + 'b'.repeat(64));
  await expect(readTouchPosition(binding, robot, tcp)).rejects.toThrow(/applied binding/);
});
