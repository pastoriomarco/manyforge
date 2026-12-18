import type { DirectControlMotionStatus, TcpEntryIdentity } from '../types/robotControl';
import { requestJson } from './client';
import { fail, numberAt, objectAt } from './parsers/shared';

// The selected tool owns the frame. The arm supplies the measured joint state.
export function readTouchPosition(
  programBindingId: string,
  target: Pick<DirectControlMotionStatus, 'controllableComponentId' | 'commandTargetId' | 'baseFrame'>,
  tcp: TcpEntryIdentity,
): Promise<[number, number, number]> {
  const query = {
    schema_version: 'manyforge.target_observation_query.v3',
    kind: 'frame_pose',
    program_binding_id: programBindingId,
    target: { component_id: target.controllableComponentId, command_target_id: target.commandTargetId },
    frame: { component_id: tcp.frameComponentId, frame_id: tcp.frameRoleId },
    relative_to_frame: { component_id: target.baseFrame.componentId, frame_id: target.baseFrame.frameId },
  };
  return requestJson<[number, number, number]>('/api/execution/frame-pose', (value) => {
    const reply = objectAt(value, 'framePose');
    const row = objectAt(reply.target_observation, 'framePose.target_observation');
    const arm = objectAt(row.target, 'framePose.target');
    const frame = objectAt(row.frame, 'framePose.frame');
    const base = objectAt(row.relative_to_frame, 'framePose.relative_to_frame');
    if (reply.api_version !== 'manyforge.execution_command_response.v8' || reply.command !== 'query_target'
        || reply.ok !== true || row.schema_version !== 'manyforge.target_observation.v3'
        || row.kind !== query.kind || row.program_binding_id !== programBindingId
        || arm.component_id !== query.target.component_id || arm.command_target_id !== query.target.command_target_id
        || frame.component_id !== query.frame.component_id || frame.frame_id !== query.frame.frame_id
        || base.component_id !== query.relative_to_frame.component_id || base.frame_id !== query.relative_to_frame.frame_id) {
      return fail('framePose', 'the requested frame observation in the applied binding');
    }
    const position = objectAt(objectAt(row.value, 'framePose.value').position_m, 'framePose.position_m');
    return [numberAt(position.x_m, 'framePose.x_m'), numberAt(position.y_m, 'framePose.y_m'),
      numberAt(position.z_m, 'framePose.z_m')];
  }, undefined, { method: 'POST', body: JSON.stringify(query) });
}
