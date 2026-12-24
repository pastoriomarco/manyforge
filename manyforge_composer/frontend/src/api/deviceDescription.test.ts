import { describe, expect, it } from 'vitest';

import {
  checkDescription,
  checkMockResults,
  checkValue,
  type DeviceDescription,
  type Field,
} from './deviceDescription.generated';

function device(outputs: Field[]): DeviceDescription {
  return {
    interface: 'manyforge.data_exchange.v1',
    device: { vendor: 'Example', model: 'Meter', adapter_version: '1' },
    operations: [{
      name: 'measure', stop: 'atomic', inputs: [], outputs,
      errors: [{
        code: 'disconnected', reasons: ['connection_lost'], outcome: 'effect_unknown', alarm: 'medium',
        details: [{ key: 'id', type: 'int64', min: 1 }],
      }],
    }],
  };
}

describe('imported device descriptions', () => {
  it('closes records, rejects reserved and duplicate names and validates bounds', () => {
    const field: Field = { key: 'state', type: 'string', values: ['ok', 'failed'] };
    const description = device([field]);
    expect(checkDescription(description)).toBe(true);
    expect(checkDescription({ ...description, unknown: true })).toBe(false);
    expect(checkDescription({ ...description, interface: 'manyforge.data_exchange.v2' })).toBe(false);
    expect(checkDescription(device([field, field]))).toBe(false);
    expect(checkDescription(device([{ ...field, key: 'phase' }]))).toBe(false);
    expect(checkDescription(device([{ key: 'text', type: 'string' }]))).toBe(false);
    expect(checkDescription(device([{ key: 'count', type: 'int64', min: 2, max: 1 }]))).toBe(false);
    expect(checkDescription(device([{ key: 'count', type: 'int64', max: 0.5 }]))).toBe(false);
    expect(checkValue({ key: 'text', type: 'string', max_length: 1 }, '😀')).toBe(true);
  });

  it('uses the same typed field for outputs and error details', () => {
    const d = device([{ key: 'count', type: 'int64', min: 1, max: 3, presence: 'omittable' }]);
    const success = (outputs: unknown) => ({ outcome: 'completed', outputs });
    const error = (id: number) => ({
      outcome: 'effect_unknown', error: { code: 'disconnected', reason: 'connection_lost', details: { id } },
    });
    expect(checkMockResults(d, { measure: [success({ count: 3 }), success({}), error(1)] })).toBe(true);
    for (const invalid of [success({ count: 4 }), success({ count: null }), success({ other: 1 }), error(0)]) {
      expect(checkMockResults(d, { measure: [invalid] })).toBe(false);
    }
    expect(checkMockResults(d, { measure: [] })).toBe(false);
  });

  it('validates authored pose frames and unit quaternion orientation', () => {
    const field: Field = { key: 'pose', type: 'stored_pose' };
    const pose = {
      frame_ref: { kind: 'target_frame', frame: { component_id: 'arm', frame_id: 'tool' } },
      orientation: { rpy_deg: [90, 0, 0] },
      position_m: [0, 0, 1],
    };
    expect(checkValue(field, pose)).toBe(true);
    expect(checkValue(field, { ...pose, orientation: { xyzw: [0, 0, 0, 0] } })).toBe(false);
  });
});
