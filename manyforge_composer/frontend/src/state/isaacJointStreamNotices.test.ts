import { describe, expect, it } from 'vitest';
import type { ComponentState } from '../types/components';
import { isaacJointStreamNotices } from './isaacJointStreamNotices';

const arm: ComponentState = {
  component_id: 'lite6_robot', lifecycle: 'enabled', activity: 'idle',
  streams: [{ stream_id: 'measured_joints', freshness: 'none' }],
  capabilities: [], observed_at_ns: 1,
};
const camera: ComponentState = {
  ...arm, component_id: 'wrist', lifecycle: 'prepared',
  streams: [{ stream_id: 'color', freshness: 'fresh' }, { stream_id: 'depth', freshness: 'stale' }],
};
const perception: ComponentState = {
  ...arm, component_id: 'parts', streams: [], reason: { code: 'perception_camera_unavailable' },
};

describe('component stream notices', () => {
  it('uses the controller stream before feedback, on arrival, on loss and on recovery', () => {
    const current = structuredClone(arm);
    const notices = () => isaacJointStreamNotices([current], ['isaac']);
    expect(notices()[0]).toMatchObject({
      severity: 'warning', domain: 'runtime', title: 'Waiting for Isaac joint-state feedback',
    });
    expect(notices()[0]?.message).toContain('lite6_robot');
    current.streams[0]!.freshness = 'fresh';
    expect(notices()).toEqual([]);
    current.streams[0]!.freshness = 'stale';
    current.reason = { code: 'simulation_not_playing' };
    expect(notices().map((n) => n.title)).toEqual(['Isaac joint-state feedback is stale']);
    current.streams[0]!.freshness = 'fresh';
    delete current.reason;
    expect(notices()).toEqual([]);
  });

  it.each([
    ['simulation_stopped', 'Press Play'],
    ['simulation_paused', 'Press Play'],
    ['simulator_unreachable', 'ROS bridge'],
  ])('shows the common cause %s until the simulator returns', (code, action) => {
    const sim: ComponentState = {
      ...arm, component_id: 'sim', lifecycle: code === 'simulator_unreachable' ? 'offline' : 'prepared',
      streams: [], reason: { code },
    };
    const states = [sim, arm, camera, perception];
    const blocked = isaacJointStreamNotices(states, ['isaac']);
    expect(blocked).toHaveLength(1);
    expect(blocked[0]?.message).toContain(action);
    expect(isaacJointStreamNotices(states, ['isaac', 'real']).map(n => n.id))
      .toContain('runtime.camera');
    sim.lifecycle = 'enabled';
    delete sim.reason;
    expect(isaacJointStreamNotices(states, ['isaac'])).toHaveLength(2);
  });

  it('groups the missing image and its waiting provider on Real and clears at readiness', () => {
    const notices = isaacJointStreamNotices([arm, camera, perception], ['real']);
    expect(notices).toHaveLength(1);
    expect(notices[0]?.message).toBe(
      'No data from wrist (depth). Check that the camera is running and publishing. '
      + 'parts is starting or waiting for camera images. Observe parts pauses the Program until it is ready.',
    );
    const fresh = structuredClone(camera);
    fresh.streams[1]!.freshness = 'fresh';
    expect(isaacJointStreamNotices([fresh, perception], ['real'])[0]?.title).toBe('Perception is starting');
    expect(isaacJointStreamNotices([fresh], ['real'])).toEqual([]);
  });

  it('does not deduce playback from a missing joint stream or report inactive cameras', () => {
    expect(isaacJointStreamNotices(null, ['isaac'])).toEqual([]);
    expect(isaacJointStreamNotices([arm], ['mock'])).toEqual([]);
    expect(isaacJointStreamNotices([{ ...camera, lifecycle: 'not_prepared' }], ['isaac'])).toEqual([]);
    const notices = isaacJointStreamNotices([arm, { ...arm, component_id: 'arm2' }], ['isaac']);
    expect(new Set(notices.map(n => n.id)).size).toBe(2);
    expect(notices[0]?.message).not.toMatch(/paused|stopped/i);
  });
});
