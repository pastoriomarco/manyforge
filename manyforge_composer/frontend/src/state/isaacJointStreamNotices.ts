import type { ComponentState } from '../types/components';
import type { DeploymentLane } from '../types/deploymentLanes';
import type { WorkbenchNotice } from './workbenchNotices';

function warning(id: string, title: string, message: string): WorkbenchNotice {
  return { id, title, message, severity: 'warning', domain: 'runtime' };
}

/** Current component facts only. A paused simulator explains its missing streams,
 * but in a mixed cell a missing camera might belong to a real robot. */
export function isaacJointStreamNotices(
  states: readonly ComponentState[] | null,
  lanes: readonly DeploymentLane[] = [],
): WorkbenchNotice[] {
  if (!states) return [];
  const notices: WorkbenchNotice[] = [];
  const isaacOnly = lanes.length === 1 && lanes[0] === 'isaac';
  for (const state of states) {
    const reason = state.reason?.code;
    if (reason === 'simulator_unreachable') {
      notices.push(warning(`isaac.simulator.${state.component_id}`, 'Isaac Sim is unreachable',
        `Open the scene in Isaac Sim and check the ROS bridge for ${state.component_id}.`));
    } else if (reason === 'simulation_stopped' || reason === 'simulation_paused') {
      const status = reason === 'simulation_stopped' ? 'stopped' : 'paused';
      notices.push(warning(`isaac.simulator.${state.component_id}`, `Isaac Sim is ${status}`,
        `Press Play in Isaac Sim to resume streams for ${state.component_id}.`));
    }
  }
  const simulatorBlocked = notices.length > 0;
  if (simulatorBlocked && isaacOnly) return notices;

  const images: string[] = [];
  const waiting: string[] = [];
  for (const state of states) {
    if (state.lifecycle !== 'enabled' && state.lifecycle !== 'prepared') continue;
    const reason = state.reason?.code;
    const id = state.component_id;
    // The robot subscribes to Isaac feedback itself. Its optional viewer
    // overlay has a separate budget and cannot establish motion readiness.
    if (!simulatorBlocked && (isaacOnly || reason === 'simulation_not_playing')) {
      const joints = state.streams.find((s) => s.stream_id === 'measured_joints');
      if (joints && joints.freshness !== 'fresh') {
        notices.push(warning(`isaac.joint-state.${id}`, joints.freshness === 'none'
          ? 'Waiting for Isaac joint-state feedback' : 'Isaac joint-state feedback is stale',
        `Check the joint-state publisher for ${id} in Isaac Sim. Motion needs fresh feedback.`));
      } else if (reason === 'simulation_not_playing') {
        notices.push(warning(`isaac.feedback.${id}`, 'Waiting for Isaac feedback',
          `Check playback and the feedback streams for ${id} in Isaac Sim.`));
      }
    }
    const missing = state.streams
      .filter((s) => (s.stream_id === 'color' || s.stream_id === 'depth') && s.freshness !== 'fresh')
      .map((s) => s.stream_id);
    if (missing.length) images.push(`${id} (${missing.join(', ')})`);
    if (reason === 'perception_camera_unavailable') waiting.push(id);
  }
  if (images.length || waiting.length) {
    const message = [
      images.length && `No data from ${images.join(', ')}. Check that the camera is running and publishing.`,
      waiting.length && `${waiting.join(', ')} ${waiting.length === 1 ? 'is' : 'are'} starting or waiting for camera images. Observe parts pauses the Program until ${waiting.length === 1 ? 'it is' : 'they are'} ready.`,
    ].filter(Boolean).join(' ');
    notices.push(warning('runtime.camera', images.length ? 'Waiting for camera data' : 'Perception is starting', message));
  }
  return notices;
}
