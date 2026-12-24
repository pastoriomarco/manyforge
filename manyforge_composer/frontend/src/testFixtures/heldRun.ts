/** Shared held-run fixtures: a run paused on a failed motion node. */
import type {
  CatalogEntry,
  CycleRecoveryOffer,
  ProgramAuthoringDocument,
  ProgramDocument,
  ProgramRunStatus,
} from '../types/api';

const digest = (fill: string) => `sha256:${fill.repeat(64)}`;

export function heldProgram(): ProgramDocument {
  return {
    api_version: 'manyforge.program.v5',
    program_revision: digest('a'),
    program_profile: 'manyforge-cell-v1',
    catalog: { api_version: 'manyforge.node_catalog.v4', content_version: 'fixture' },
    parameters: [{
      parameter_id: 'approach_height', type: 'float64', default: 0.1,
    }],
    blackboard: {
      namespaces: [],
      keys: [
        { key: 'pick_pose', type: 'stored_pose', access: 'read_write', persistence: 'run' },
        { key: 'layer', type: 'int64', access: 'read_write', persistence: 'persistent', initial: 0 },
        { key: 'offset', type: 'float64', access: 'read', persistence: 'run', expression: 'param.approach_height * 2' },
      ],
    },
    tree: {
      node_id: 'control.sequence',
      instance_id: 'root',
      parameters: {},
      children: [
        {
          node_id: 'motion.move_to_pose',
          instance_id: 'move',
          parameters: { target: { component_id: 'robot', command_target_id: 'arm' }, goal: { position_m: [0.3, 0, 0.9] }, speed: 0.2 },
          value_sources: {
            approach: { kind: 'program_parameter', reference: 'approach_height' },
            layer: { kind: 'blackboard_key', reference: 'layer' },
            clearance: { kind: 'expression', expression: 'key.offset + param.approach_height' },
          },
          children: [],
        },
        {
          node_id: 'timer.wait',
          instance_id: 'settle',
          parameters: {},
          value_sources: {
            duration_s: { kind: 'program_parameter', reference: 'approach_height' },
          },
          children: [],
        },
      ],
    },
  };
}

export function heldAuthoring(program = heldProgram()): ProgramAuthoringDocument {
  const { program_revision: _revision, tree, ...rest } = program;
  void _revision;
  return {
    ...rest,
    schema_version: 'manyforge.composer_authoring_forest.v2',
    forest: [structuredClone(tree)],
    positions: {},
  };
}

export const heldCatalog: CatalogEntry[] = [{
  id: 'motion.move_to_pose',
  parameters: ['target', 'goal', 'speed', 'approach', 'layer', 'clearance'].map((id) => ({
    id, required: false, schema: { type: id === 'goal' || id === 'target' ? 'object' : 'number' },
    schemaHash: 'x', hasDefault: false,
  })),
} as unknown as CatalogEntry];

export function heldOffer(patch: Partial<CycleRecoveryOffer> = {}): CycleRecoveryOffer {
  return {
    schemaVersion: 'manyforge.cycle_recovery_offer.v7',
    offerId: digest('e'),
    offerRevision: 1,
    programRunId: 1,
    programBindingId: digest('c'),
    nodeInstanceId: 'move',
    nodeAttemptId: 1,
    recoveryClass: 'node_failure_pause',
    actions: [],
    reason: {
      code: 'ik_failed',
      reason: 'native_ik_no_solution',
      details: { path: 'goal.position_m[2]' },
      origin: null,
    },
    policy: { allowIntervention: true, maxRetries: 0 },
    retriesUsed: 0,
    ...patch,
  } as unknown as CycleRecoveryOffer;
}

export function heldRun(): ProgramRunStatus {
  return {
    runRevision: 4,
    state: 'intervention_required',
    capture: {
      programRunId: 1,
      programRevision: digest('a'),
      programBindingId: digest('c'),
    },
    error: null,
    reasonCode: null,
    origin: null,
    lookAhead: [],
    motionMarks: {},
    nodeIoWriteDetails: {},
  } as unknown as ProgramRunStatus;
}

