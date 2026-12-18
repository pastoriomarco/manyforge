import { describe, expect, it } from 'vitest';

import type {
  CatalogEntry,
  CatalogParameter,
  ProgramAuthoringDocument,
  ProgramParameterDeclaration,
  ProgramTreeNode,
} from '../types/api';
import {
  catalogParameterSourceable,
  collectProgramBindingCandidates,
  collectProgramParameterUsages,
  deriveProgramMotionConfiguration,
  nextProgramInstanceId,
  programDiagnosticNodeId,
  programLocationText,
  programMotionDefaultRoles,
  programSemanticChoices,
  programSemanticExpectedAccess,
  programSemanticExpectedType,
  resolveProgramParameterLiteralValue,
} from './programAuthoring';

function parameter(
  id: string,
  type: string,
  semanticType?: string,
): CatalogParameter {
  return {
    id,
    required: false,
    schema: {
      type,
      ...(semanticType ? { 'x-manyforge-semantic-type': semanticType } : {}),
    },
    schemaHash: `sha256:${id}`,
    hasDefault: false,
  };
}

const entry: CatalogEntry = {
  id: 'move',
  name: 'Move',
  category: 'motion',
  description: '',
  stability: 'stable',
  kind: 'leaf',
  childrenMin: 0,
  childrenMax: 0,
  parameters: [
    parameter('velocity_scale', 'number'),
    parameter('max_tcp_linear_speed_mps', 'number'),
  ],
  requiredCapabilities: [],
  execution: { awaitsResult: true, cancellable: true, ownerApi: 'kernel.operation', timing: null, laterMotionsDepend: null },
  runners: { program_engine: 'move_v1' },
  tags: [],
  minProgramProfile: 'manyforge-cell-v1',
  blackboard: { reads: [], writes: [] },
  ownerContext: null,
  outcomes: {},
  eventFamily: 'manyforge.program.node',
};

const declaration: ProgramParameterDeclaration = {
  parameter_id: 'vscale',
  type: 'float64',
  default: 0.3,
};

function tree(overrides: Partial<ProgramTreeNode> = {}): ProgramTreeNode {
  return {
    node_id: 'move',
    instance_id: 'n1',
    parameters: {},
    children: [],
    ...overrides,
  };
}

describe('Program parameter binding continuity', () => {
  it('offers type-compatible, dynamically safe, unbound fields', () => {
    const got = collectProgramBindingCandidates(tree(), [entry], declaration);
    expect(got.map((candidate) => candidate.fieldName)).toEqual([
      'max_tcp_linear_speed_mps',
      'velocity_scale',
    ]);
  });

  it('excludes a field already bound through exact value_sources', () => {
    const got = collectProgramBindingCandidates(tree({
      value_sources: {
        velocity_scale: { kind: 'program_parameter', reference: 'vscale' },
      },
    }), [entry], declaration);
    expect(got.map((candidate) => candidate.fieldName)).toEqual([
      'max_tcp_linear_speed_mps',
    ]);
  });

  it('excludes type-mismatched and semantic selector fields', () => {
    const stringDeclaration = { ...declaration, type: 'string' };
    expect(collectProgramBindingCandidates(tree(), [entry], stringDeclaration)).toEqual([]);

    const targetSelectorEntry: CatalogEntry = {
      ...entry,
      id: 'motion.move_to_joint_target',
      parameters: [parameter('target', 'object')],
      requiredCapabilities: [{
        capabilityId: 'execution.trajectory.execute',
        scope: 'target_binding',
        effectful: true,
        targetParameter: 'target',
      }],
    };
    expect(catalogParameterSourceable(targetSelectorEntry, 'target')).toBe(false);
  });

  it('retains the v1 declared-scene-resource value-source exception', () => {
    const sceneEntry = {
      ...entry,
      parameters: [parameter('scene_resource_id', 'string', 'scene_resource')],
    };
    const sceneDeclaration = {
      ...declaration,
      parameter_id: 'selected_object',
      type: 'scene_resource',
      default: 'workpiece',
    };

    expect(collectProgramBindingCandidates(
      tree(),
      [sceneEntry],
      sceneDeclaration,
    )).toEqual([{
      nodeId: 'n1',
      nodeLabel: 'n1',
      fieldName: 'scene_resource_id',
    }]);
  });

  it('offers stored poses only to an exact pose-shaped object destination', () => {
    const objectEntry = {
      ...entry,
      parameters: [{
        ...parameter('payload', 'object'),
        schema: {
          type: 'object',
          properties: {
            position_m: { type: 'array' },
            orientation: { type: 'object' },
          },
        },
      }, parameter('other_object', 'object')],
    };
    const poseDeclaration = {
      ...declaration,
      parameter_id: 'home',
      type: 'stored_pose',
      default: {
        frame_ref: { kind: 'target_frame', frame: { component_id: 'robot', frame_id: 'tcp' } },
        position_m: [0, 0, 0],
        orientation: { xyzw: [0, 0, 0, 1] },
      },
    };

    expect(collectProgramBindingCandidates(
      tree(),
      [objectEntry],
      poseDeclaration,
    ).map((candidate) => candidate.fieldName)).toEqual(['payload']);
  });

  it('reverts a bound field to the Program parameter default', () => {
    expect(resolveProgramParameterLiteralValue(
      { kind: 'program_parameter', reference: 'vscale' },
      undefined,
      1,
      [declaration],
    )).toBe(0.3);
  });

  it('falls back to the catalog default when the declaration is gone', () => {
    expect(resolveProgramParameterLiteralValue(
      { kind: 'program_parameter', reference: 'gone' },
      undefined,
      1,
      [declaration],
    )).toBe(1);
  });

  it('keeps an existing literal unchanged', () => {
    expect(resolveProgramParameterLiteralValue(undefined, 0.5, 1, [declaration])).toBe(0.5);
  });

  it('reports exact value_sources usages and deterministic suffixes', () => {
    const root = tree({
      value_sources: {
        velocity_scale: { kind: 'program_parameter', reference: 'vscale' },
      },
    });
    expect(collectProgramParameterUsages(root).vscale).toEqual([{
      nodeId: 'n1',
      nodeLabel: 'n1',
      fieldName: 'velocity_scale',
    }]);
    expect(nextProgramInstanceId('motion.move', ['motion.move', 'motion.move_2'])).toBe(
      'motion.move_3',
    );
  });

  it('projects backend diagnostic paths onto retained node identities', () => {
    const root = tree({
      children: [{
        node_id: 'move',
        instance_id: 'child',
        parameters: {},
        children: [],
      }],
    });
    expect(programDiagnosticNodeId(
      [root],
      'forest[0].children[0].parameters.velocity_scale',
    )).toBe('child');
    expect(programDiagnosticNodeId([root], 'program.viewer')).toBeNull();
  });

  it('derives compatible blackboard choices alongside direct target references', () => {
    const semanticEntry: CatalogEntry = {
      ...entry,
      parameters: [parameter('output_key', 'string', 'blackboard_key')],
      blackboard: {
        reads: [],
        writes: [{ keyParameter: 'output_key', valueType: 'scene_selection_result' }],
      },
    };
    const selected = tree({ parameters: { target: { component_id: 'robot', command_target_id: 'arm' } } });
    const program: ProgramAuthoringDocument = {
      api_version: 'manyforge.program.v5',
      program_profile: 'manyforge-cell-v1',
      catalog: { api_version: 'manyforge.node_catalog.v4', content_version: '5.2.0' },
      blackboard: { namespaces: [], keys: [
        { key: 'selection', type: 'scene_selection_result', access: 'write', persistence: 'run' },
        { key: 'wrong_type', type: 'bool', access: 'write', persistence: 'run' },
      ] },
      schema_version: 'manyforge.composer_authoring_forest.v2', forest: [selected], positions: {},
    };
    expect(programSemanticChoices(semanticEntry.parameters[0]!.schema, selected,
      semanticEntry, 'output_key', program).map((choice) => choice.value)).toEqual(['selection']);
    expect(programSemanticExpectedType(semanticEntry, 'output_key', 'blackboard_key')).toBe('scene_selection_result');
    expect(programSemanticExpectedAccess(semanticEntry, 'output_key')).toBe('write');
  });

  it('offers the attach node grasp-lost key as a writable bool key', () => {
    const attach: CatalogEntry = {
      ...entry,
      id: 'scene.attach_carried_object',
      parameters: [parameter('on_grasp_lost', 'string', 'blackboard_key')],
    };
    const selected = tree({
      node_id: 'scene.attach_carried_object',
      parameters: { on_grasp_lost: { raise_alarm: false, stop_motion: false, set_key: null, detach: true } },
    });
    const program: ProgramAuthoringDocument = {
      api_version: 'manyforge.program.v5',
      program_profile: 'manyforge-cell-v1',
      catalog: { api_version: 'manyforge.node_catalog.v4', content_version: '5.2.0' },
      blackboard: {
        namespaces: [],
        keys: [
          { key: 'computed_lost', type: 'bool', access: 'read', persistence: 'run', expression: 'true' },
          { key: 'count', type: 'int64', access: 'read_write', persistence: 'run' },
          { key: 'part_lost', type: 'bool', access: 'read_write', persistence: 'run' },
          { key: 'read_only', type: 'bool', access: 'read', persistence: 'run' },
          { key: 'sink', type: 'bool', access: 'write', persistence: 'run' },
        ],
      },
      schema_version: 'manyforge.composer_authoring_forest.v2',
      forest: [selected],
      positions: {},
    };
    expect(programSemanticChoices(
      attach.parameters[0]!.schema,
      selected,
      attach,
      'on_grasp_lost',
      program,
    ).map((choice) => choice.value)).toEqual(['part_lost', 'sink']);
    expect(programSemanticExpectedType(attach, 'on_grasp_lost', 'blackboard_key')).toBe('bool');
    expect(programSemanticExpectedAccess(attach, 'on_grasp_lost')).toBe('read_write');
  });

  it('binds each motion field to the Program parameter of the same name, per field', () => {
    const motionEntry: CatalogEntry = {
      ...entry,
      parameters: [
        parameter('velocity_scale', 'number'),
        parameter('acceleration_scale', 'number'),
        parameter('translation_tol_m', 'number'),
        parameter('blend_radius_m', 'number'),
      ],
    };
    const program = {
      api_version: 'manyforge.program.v5',
      program_profile: 'manyforge-cell-v1',
      catalog: {
        api_version: 'manyforge.node_catalog.v4',
        content_version: '2.4.0',
      },
      parameters: [
        { ...declaration, parameter_id: 'cycle_acceleration', default: 0.7 },
        { ...declaration, parameter_id: 'translation_tol_m', default: 0.005 },
        { ...declaration, parameter_id: 'velocity_scale', default: 0.35 },
      ],
      schema_version: 'manyforge.composer_authoring_forest.v2',
      forest: [tree({
        parameters: { translation_tol_m: 0.002 },
        value_sources: {
          velocity_scale: { kind: 'program_parameter', reference: 'velocity_scale' },
          acceleration_scale: { kind: 'program_parameter', reference: 'cycle_acceleration' },
        },
      })],
      positions: {},
    } satisfies ProgramAuthoringDocument;

    expect(deriveProgramMotionConfiguration(program, [motionEntry])).toEqual({
      available: true,
      configuration: {
        bindings: {
          velocity_scale: 'velocity_scale',
          translation_tol_m: 'translation_tol_m',
        },
        values: {
          velocity_scale: 0.35,
          translation_tol_m: 0.005,
        },
        usageCounts: {
          velocity_scale: 1,
          acceleration_scale: 0,
          translation_tol_m: 0,
          blend_radius_m: 0,
        },
        dynamicCounts: {
          velocity_scale: 0,
          acceleration_scale: 1,
          translation_tol_m: 0,
          blend_radius_m: 0,
        },
        applicableCounts: {
          velocity_scale: 1,
          acceleration_scale: 1,
          translation_tol_m: 1,
          blend_radius_m: 1,
        },
      },
    });
  });

  it('never treats a renamed parameter as a motion default', () => {
    const motionEntry: CatalogEntry = {
      ...entry,
      parameters: [parameter('velocity_scale', 'number')],
    };
    const program = {
      api_version: 'manyforge.program.v5',
      program_profile: 'manyforge-cell-v1',
      catalog: {
        api_version: 'manyforge.node_catalog.v4',
        content_version: '2.4.0',
      },
      parameters: [declaration],
      schema_version: 'manyforge.composer_authoring_forest.v2',
      forest: [tree({
        value_sources: {
          velocity_scale: { kind: 'program_parameter', reference: 'vscale' },
        },
      })],
      positions: {},
    } satisfies ProgramAuthoringDocument;

    const result = deriveProgramMotionConfiguration(program, [motionEntry]);
    expect(result.available).toBe(true);
    if (!result.available) return;
    expect(result.configuration.bindings).toEqual({});
    expect(result.configuration.dynamicCounts.velocity_scale).toBe(1);
    expect(programMotionDefaultRoles(result).size).toBe(0);
  });

  it('retains a declared Cartesian default when this Program has no Cartesian node', () => {
    const motionEntry: CatalogEntry = {
      ...entry,
      parameters: [
        parameter('velocity_scale', 'number'),
        parameter('acceleration_scale', 'number'),
        parameter('max_tcp_linear_speed_mps', 'number'),
        parameter('translation_tol_m', 'number'),
      ],
    };
    const fields = {
      velocity_scale: 0.35,
      acceleration_scale: 0.7,
      max_tcp_linear_speed_mps: 0.12,
      translation_tol_m: 0.005,
    };
    const program = {
      api_version: 'manyforge.program.v5',
      program_profile: 'manyforge-cell-v1',
      catalog: {
        api_version: 'manyforge.node_catalog.v4',
        content_version: '2.4.0',
      },
      parameters: [
        ...Object.entries(fields).map(([parameter_id, defaultValue]) => ({
          ...declaration, parameter_id, default: defaultValue,
        })),
        { ...declaration, parameter_id: 'blend_radius_m', default: 0.01 },
      ],
      schema_version: 'manyforge.composer_authoring_forest.v2',
      forest: [tree({
        value_sources: Object.fromEntries(Object.keys(fields).map((field) => [field, {
          kind: 'program_parameter' as const,
          reference: field,
        }])),
      })],
      positions: {},
    } satisfies ProgramAuthoringDocument;

    const result = deriveProgramMotionConfiguration(program, [motionEntry]);
    expect(result.available).toBe(true);
    if (!result.available) return;
    expect(result.configuration.bindings.blend_radius_m)
      .toBe('blend_radius_m');
    expect(result.configuration.values.blend_radius_m).toBe(0.01);
    expect(result.configuration.applicableCounts.blend_radius_m).toBe(0);
  });
});

describe('Program validation location text', () => {
  it('shows the node label with the path as tooltip', () => {
    expect(programLocationText({ node_instance_id: 'Pick part', path: '/forest/0/children/0' }))
      .toEqual({ text: 'Pick part', title: '/forest/0/children/0' });
  });

  it('keeps the path when no node exists', () => {
    expect(programLocationText({ node_instance_id: null, path: '/scene/x' }))
      .toEqual({ text: '/scene/x', title: undefined });
  });
});
