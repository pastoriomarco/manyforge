import { newRequestKey } from './applicationIdentity';
import { ApiError, resolveStructuralAssetUrl } from './client';
import { parseMotionPreviewResponse, sameClientRequestKey } from './parsers/execution';
import { buildPoseMotionIntent, selectedStatusForState } from '../state/robotControl';
import type { JsonValue, ProgramTreeNode } from '../types/api';
import type { ExecutionOwnerStatus } from '../types/robotControl';

export type Vector3 = [number, number, number];
type Pose = { position_m: Vector3; orientation_xyzw: [number, number, number, number] };
export type HandeyeSetup = 'eye_in_hand' | 'fixed_camera';
export type HandeyeMethod = 'tsai' | 'park' | 'horaud' | 'andreff' | 'daniilidis'
  | 'shah' | 'li' | 'poseloop' | 'reproj';

export interface HandeyeSessionRequest {
  setup: HandeyeSetup;
  board: {
    squares_x: number;
    squares_y: number;
    square_length_m: number;
    marker_length_m: number;
    dictionary: string;
  };
  camera: { optical_frame: string; mount_frame: string; mount_parent_frame: string };
  robot: { component_id: string; command_target_id: string; base_frame: string; flange_frame: string };
}

export interface HandeyeStatus {
  session_id: string;
  camera_known: boolean;
  frames_known: boolean;
  live: { reason: string | null; corner_count: number; still_s: number };
  samples: Array<{
    sample_id: number; role: 'calibration' | 'validation'; planned_index: number | null;
    excluded: boolean; corner_count: number;
  }>;
  run: null | {
    program_run_id: number; dwell_index: number | null;
    end_reason: string | null; observation_lost: boolean;
  };
  solve: { state: 'idle' | 'running' | 'done' | 'refused'; code: string | null };
}

export interface PlannedHandeyePose {
  index: number;
  role: 'calibration' | 'validation';
  flange_pose_in_base: Pose;
}

type TouchPoint = { corner_id: number; position_m: Vector3; tcp_residual_m?: Vector3 };
type Residuals = {
  sample_count: number; translation_max_mm: number; rotation_max_deg: number; reprojection_rms_px: number;
};
export type HandeyeRecord = Record<string, JsonValue> & {
  calibration_id: string;
  accepted: boolean;
  reasons: string[];
  mount_pose: Pose;
  validation: Residuals;
  methods: Array<{ method: string; failed: boolean; validation?: Residuals }>;
  touch_points: TouchPoint[];
};

async function readJson<T>(path: string, method: 'GET' | 'POST' | 'DELETE', body?: unknown, signal?: AbortSignal): Promise<T> {
  const response = await fetch(resolveStructuralAssetUrl(path), {
    method,
    headers: body === undefined ? { Accept: 'application/json' }
      : { Accept: 'application/json', 'Content-Type': 'application/json' },
    body: body === undefined ? undefined : JSON.stringify(body),
    signal,
  });
  const result: unknown = response.status === 204 ? null : await response.json().catch((error: unknown) => {
    if (response.ok) throw error;
    return null;
  });
  if (!response.ok) {
    const row = result as { code?: string; detail?: { code?: string } } | null;
    throw new ApiError(row?.code ?? row?.detail?.code ?? `HTTP ${response.status}`, response.status, result);
  }
  return result as T;
}

function sessionPath(id: string): string {
  if (!/^s[0-9]{1,12}$/.test(id)) throw new Error('Invalid calibration session ID.');
  return `/api/handeye/sessions/${id}`;
}

export const handeye = {
  create: (body: HandeyeSessionRequest) => readJson<HandeyeStatus>('/api/handeye/sessions', 'POST', body),
  close: (id: string) => readJson<null>(sessionPath(id), 'DELETE'),
  status: (id: string, signal?: AbortSignal) => readJson<HandeyeStatus>(sessionPath(id), 'GET', undefined, signal),
  preview: (id: string, revision: string) =>
    resolveStructuralAssetUrl(`${sessionPath(id)}/preview.jpg?${new URLSearchParams({ revision })}`),
  plan: (id: string) => readJson<{ poses: PlannedHandeyePose[] }>(`${sessionPath(id)}/poses`, 'POST'),
  program: (id: string, keptIndices: number[]) =>
    readJson<{ subtree: ProgramTreeNode }>(`${sessionPath(id)}/program`, 'POST', { kept_indices: keptIndices }),
  derive: (destination: string, program: ProgramTreeNode) =>
    readJson<{ status: 'derived'; path: string }>('/api/scenario-documents/derive', 'POST', {
      destination, program, request_key: newRequestKey(),
    }),
  linkRun: (id: string, runId: number) =>
    readJson<HandeyeStatus>(`${sessionPath(id)}/run`, 'POST', { program_run_id: runId }),
  exclude: (id: string, sampleId: number, excluded: boolean) =>
    readJson<HandeyeStatus>(`${sessionPath(id)}/samples/${sampleId}/exclude`, 'POST', { excluded }),
  solve: (id: string, method: HandeyeMethod) =>
    readJson<HandeyeStatus>(`${sessionPath(id)}/solve`, 'POST', { method }),
  result: (id: string, signal?: AbortSignal) =>
    readJson<HandeyeRecord | null>(`${sessionPath(id)}/result`, 'GET', undefined, signal),
};

export function calibrationRobot(owner: ExecutionOwnerStatus | null, robot: HandeyeSessionRequest['robot']) {
  const status = selectedStatusForState({
    status: owner,
    selectedControllableComponentId: robot.component_id,
    selectedMotionTargetId: robot.command_target_id,
    selectedGripperTargetId: null,
  });
  const target = status?.directControl;
  if (!status || !target || target.controllableComponentId !== robot.component_id
      || target.commandTargetId !== robot.command_target_id
      || target.baseFrame.componentId !== robot.component_id || target.baseFrame.frameId !== 'base') return null;
  const matchesFrame = (role: 'base' | 'flange', name: string) => target.targetDescriptor.frames.some((frame) =>
    frame.frameComponentId === robot.component_id && frame.frameRoleId === role && frame.compiledFrameName === name);
  return matchesFrame('base', robot.base_frame) && matchesFrame('flange', robot.flange_frame) ? status : null;
}

export async function previewHandeyePose(
  owner: ExecutionOwnerStatus | null, robot: HandeyeSessionRequest['robot'], pose: PlannedHandeyePose,
) {
  const status = calibrationRobot(owner, robot);
  if (!status) throw new Error('The selected robot base and motion target are unavailable.');
  const { position_m: [x_m, y_m, z_m], orientation_xyzw: [x, y, z, w] } = pose.flange_pose_in_base;
  const key = newRequestKey();
  const intent = buildPoseMotionIntent(status, { position_m: { x_m, y_m, z_m }, orientation: { x, y, z, w } }, key);
  const [participant] = intent.participants;
  if (participant.payload.kind !== 'motion') throw new Error('Expected a flange motion preview.');
  const target = participant.target;
  const flange = { component_id: robot.component_id, frame_id: 'flange' };
  const receipt = parseMotionPreviewResponse(await readJson<unknown>('/api/execution/motion-previews', 'POST', {
    ...intent, application_start_id: status.applicationStartId,
    participants: [{ ...participant, payload: { ...participant.payload, tcp_endpoint: {
      kind: 'entry', target, frame: flange,
    } } }],
  }));
  const resolved = receipt.resolvedTcp;
  if (!sameClientRequestKey(receipt.requestKey, key)
      || receipt.programBindingId !== intent.program_binding_id
      || receipt.programRevision !== intent.program_revision
      || receipt.graphRevision !== intent.expected_graph_revision
      || receipt.retainedBundleId !== intent.expected_retained_bundle_id
      || receipt.target.componentId !== robot.component_id
      || receipt.target.commandTargetId !== robot.command_target_id
      || receipt.requiredCapabilityId !== participant.required_capability_id
      || resolved.source !== 'explicit_entry'
      || resolved.entry.target.componentId !== robot.component_id
      || resolved.entry.target.commandTargetId !== robot.command_target_id
      || resolved.entry.frame.componentId !== robot.component_id
      || resolved.entry.frame.frameId !== 'flange'
      || !receipt.commitEligible || receipt.pathPreview.samples.length === 0
      || receipt.pathPreview.samples.some((sample) => sample.status !== 'checked'
        || sample.contacts.some((contact) => contact.disposition !== 'allowed')
        || (sample.clearanceViolations?.length ?? 0) > 0)) {
    throw new Error('No collision-checked flange preview is available for this view.');
  }
}
