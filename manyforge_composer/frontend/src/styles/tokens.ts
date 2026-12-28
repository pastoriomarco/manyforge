// Colours used outside CSS: React Flow edges, node icons and the three.js
// viewport. Values that also exist in tokens.css are listed in
// CSS_SHARED_TOKENS; tokens.test.ts keeps the two files equal.

import type { ProgramNodeStatus } from '../types/api';

/**
 * ``stopping``: a Stop is ending its work (motion, gripper); it shows
 * ``held`` once stopped (the robot's Stopping, in the held colour).
 * ``held``: ticking, but its owner work waits for the operator's Run.
 * ``interrupted``: a cancellable node stopped by a Program Stop, Reset or
 * cancel while it ran; not a failure. A Halt freezes it and interrupts nothing.
 */
export type ProgramExecutionStatus = ProgramNodeStatus;

/** Execution status on Program canvas node borders and the edges into them. */
export const STATUS_COLORS: Record<ProgramExecutionStatus, string> = {
  idle: '#677b87',
  running: '#e2b94e',
  stopping: '#d45fc8',
  held: '#d45fc8',
  success: '#65c59b',
  failure: '#d86f66',
  interrupted: '#d0894a',
  suspended: '#9b91c3',
};

/** Node availability that is shown (executable nodes show no symbol). */
export const AVAILABILITY_COLORS = {
  configuration_required: '#d5a34b',
  unavailable: '#7d8d96',
} as const;

export type ProgramCategoryFamily =
  | 'execution_control'
  | 'motion'
  | 'gripper'
  | 'world'
  | 'logic';

/** Each catalog category belongs to one of five families. */
export const CATEGORY_FAMILIES: Readonly<Record<string, ProgramCategoryFamily>> = {
  control_flow: 'execution_control',
  recovery: 'execution_control',
  motion: 'motion',
  gripper: 'gripper',
  scene: 'world',
  model: 'world',
  geometry: 'world',
  simulation: 'world',
  perception: 'world',
  logic: 'logic',
  io: 'logic',
  assistant: 'logic',
};

export const CATEGORY_FAMILY_COLORS: Record<ProgramCategoryFamily | 'unknown', string> = {
  execution_control: '#9daab4',
  motion: '#6798c1',
  gripper: '#b07088',
  world: '#9674b4',
  logic: '#b7a78f',
  unknown: '#91a5af',
};

/** Program canvas background grid (React Flow). */
export const CANVAS_COLORS = {
  grid: '#29404d',
} as const;

/**
 * 3D viewport palette. Preview colours: cyan current receipt,
 * amber stale/pending/unvalidated, red rejected target.
 */
export const VIEWPORT_COLORS = {
  background: '#081019',
  noEmissive: '#000000',
  hemisphereSky: '#dbeaff',
  hemisphereGround: '#121d27',
  gridCell: '#243341',
  gridSection: '#496071',
  primitive: '#aebdcc',
  collision: '#ffb44a',
  collisionEmissive: '#6f2a12',
  error: '#ef766f',
  /** Run target. Hue above the occupancy height ramp's 0–288 degrees. */
  objectTarget: '#ff1493',
  objectTargetEmissive: '#a60050',
  objectSelected: '#65d3f2',
  objectSelectedEmissive: '#144c62',
  objectAttached: '#5fa84a',
  objectAttachedEmissive: '#173d16',
  objectDraft: '#e4ac55',
  objectDraftEmissive: '#573411',
  objectComparison: '#43d7ec',
  objectComparisonEmissive: '#0c5060',
  object: '#8c6fe0',
  objectEmissive: '#251a48',
  previewCurrent: '#58ddff',
  previewPending: '#f2bb56',
  previewRejected: '#ff7066',
  previewTargetEmissive: '#62421d',
  previewSolvedEmissive: '#153c49',
  frameTarget: '#43d7ec',
  frameTargetEmissive: '#0c5060',
  pointCloud: '#75d7ff',
  /** Silhouette drawn by the viewer's optional object outline. */
  outline: '#b8c7d4',
  pointCloudVertexTint: '#ffffff',
  /** Occupied voxels of the occupancy map. */
  occupancyVoxel: '#ff9f43',
} as const;

/** CSS custom properties that must hold the same values (tokens.test.ts). */
export const CSS_SHARED_TOKENS: Readonly<Record<string, string>> = {
  '--mf-bg-neutral-00': VIEWPORT_COLORS.noEmissive,
  '--mf-status-idle': STATUS_COLORS.idle,
  '--mf-status-running': STATUS_COLORS.running,
  '--mf-status-held': STATUS_COLORS.held,
  '--mf-status-success': STATUS_COLORS.success,
  '--mf-status-failure': STATUS_COLORS.failure,
  '--mf-status-interrupted': STATUS_COLORS.interrupted,
  '--mf-status-suspended': STATUS_COLORS.suspended,
  '--mf-availability-configuration-required': AVAILABILITY_COLORS.configuration_required,
  '--mf-availability-unavailable': AVAILABILITY_COLORS.unavailable,
  '--mf-category-execution-control': CATEGORY_FAMILY_COLORS.execution_control,
  '--mf-category-motion': CATEGORY_FAMILY_COLORS.motion,
  '--mf-category-gripper': CATEGORY_FAMILY_COLORS.gripper,
  '--mf-category-world': CATEGORY_FAMILY_COLORS.world,
  '--mf-category-logic': CATEGORY_FAMILY_COLORS.logic,
  '--mf-category-unknown': CATEGORY_FAMILY_COLORS.unknown,
};

export function programCategoryFamily(category: string): ProgramCategoryFamily | 'unknown' {
  return CATEGORY_FAMILIES[category] ?? 'unknown';
}
