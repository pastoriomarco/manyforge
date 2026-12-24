import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';

import type {
  CatalogEntry,
  ProgramAuthoringDocument,
  ProgramTreeNode,
} from '../../types/api';
import { ProgramSchemaValueEditor } from './ProgramSchemaValueEditor';

const entry: CatalogEntry = {
  id: 'scene.attach_carried_object',
  name: 'Attach object',
  category: 'scene',
  description: '',
  stability: 'stable',
  kind: 'leaf',
  childrenMin: 0,
  childrenMax: 0,
  parameters: [],
  requiredCapabilities: [],
  execution: { awaitsResult: true, cancellable: false, ownerApi: 'scene', timing: null, laterMotionsDepend: null },
  runners: { program_engine: 'attach_v1' },
  tags: [],
  minProgramProfile: 'manyforge-cell-v1',
  blackboard: { reads: [], writes: [] },
  ownerContext: null,
  outcomes: {},
  eventFamily: null,
};

const node: ProgramTreeNode = {
  node_id: entry.id,
  instance_id: 'attach',
  parameters: { target: { component_id: 'tool', command_target_id: 'gripper' } },
  children: [],
};

const program: ProgramAuthoringDocument = {
  api_version: 'manyforge.program.v5',
  program_profile: 'manyforge-cell-v1',
  catalog: { api_version: 'manyforge.node_catalog.v4', content_version: '5.2.0' },
  schema_version: 'manyforge.composer_authoring_forest.v2',
  forest: [node],
  positions: {},
};

const context = { entry, node, parameterId: 'touch_bodies', program };

describe('schema-derived Program value editor', () => {
  it('renders scoped semantic arrays as structured rows rather than JSON text', () => {
    const markup = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{
          type: 'array',
          minItems: 1,
          items: {
            type: 'object',
            'x-manyforge-semantic-type': 'collision_body_reference',
          },
        }}
        value={[{ component_id: 'tool', collision_body_id: 'gripper_collision' }]}
        disabled={false}
        context={{ ...context, directReferenceChoices: {
          // The scoped choices: the moving gripper's bodies only (OD-28 direct references).
          collision_body_reference: ['finger', 'gripper_collision'].map((collision_body_id) => ({
            value: { component_id: 'tool', collision_body_id }, label: `tool · ${collision_body_id}`,
          })),
        } }}
        onCommit={vi.fn()}
      />,
    );

    expect(markup).toContain('<details');
    expect(markup).toContain('tool · gripper_collision</option>');
    expect(markup).toContain('tool · finger</option>');
    // Exactly the scoped choices, the current one selected; no unavailable or other-target body.
    expect(markup.match(/<option /g)).toHaveLength(2);
    expect(markup).toContain('selected="">tool · gripper_collision</option>');
    expect(markup).not.toContain('arm_collision');
    expect(markup).not.toContain('<textarea');
    expect(markup).toContain('Add row');
  });

  it('shows each Cartesian waypoint corner blend radius, empty when the node value applies', () => {
    const markup = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{
          type: 'array',
          minItems: 1,
          items: {
            type: 'object',
            properties: {
              position_m: { type: 'array', items: { type: 'number' } },
              orientation: { type: 'object', properties: { rpy_deg: { type: 'array' } } },
              blend_radius_m: { type: 'number', minimum: 0 },
            },
            required: ['position_m', 'orientation'],
          },
        }}
        value={[
          { position_m: [0, 0, 0], orientation: { rpy_deg: [0, 0, 0] }, blend_radius_m: 0.02 },
          { position_m: [0.1, 0, 0], orientation: { rpy_deg: [0, 0, 0] } },
        ]}
        disabled={false}
        context={context}
        path="path"
        onCommit={vi.fn()}
      />,
    );
    expect(markup).toMatch(/aria-label="Waypoint 1 corner blend radius \(m\)"[^>]*value="0.02"|value="0.02"[^>]*aria-label="Waypoint 1 corner blend radius \(m\)"/);
    expect(markup).toContain('aria-label="Waypoint 2 corner blend radius (m)"');
    expect(markup).toContain('placeholder="Node value"');
  });

  it('leaves an optional enum without a default unset', () => {
    const markup = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{ type: 'string', enum: ['constant_speed', 'time_optimal'] }}
        value={undefined}
        disabled={false}
        context={{ ...context, parameterId: 'cartesian_timing' }}
        path="cartesian_timing"
        onCommit={vi.fn()}
      />,
    );
    expect(markup).toMatch(/<option value=""[^>]*selected=""[^>]*>Select a value</);
    expect(markup).toContain('constant_speed');
    expect(markup).toContain('time_optimal');
  });

  it('renders a list of enum values as one checkbox per value', () => {
    // OD-608: Check object's succeed_when.
    const markup = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{ type: 'array', minItems: 1, maxItems: 3,
          items: { type: 'string', enum: ['absent', 'free', 'carried'] } }}
        value={['absent', 'carried']}
        disabled={false}
        context={{ ...context, parameterId: 'succeed_when' }}
        path="succeed_when"
        onCommit={vi.fn()}
      />,
    );
    expect(markup).toContain('program-schema-enum-set');
    expect(markup.match(/type="checkbox"/g)).toHaveLength(3);
    expect(markup).toMatch(/<input type="checkbox" checked=""[^>]*\/>absent/);
    expect(markup).toMatch(/<input type="checkbox"(?![^>]*checked)[^>]*\/>free/);
    expect(markup).toMatch(/<input type="checkbox" checked=""[^>]*\/>carried/);
    expect(markup).not.toContain('Add row');
  });

  it('renders fixed numeric tuples and schema-valued maps without raw JSON', () => {
    const tuple = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{ type: 'array', minItems: 3, maxItems: 3, items: { type: 'number' } }}
        value={[1, 2, 3]}
        disabled={false}
        context={context}
        path="position_m"
        onCommit={vi.fn()}
      />,
    );
    expect(tuple.match(/type="number"/g)).toHaveLength(3);
    expect(tuple).toContain('>X<');
    expect(tuple).toContain('>Y<');
    expect(tuple).toContain('>Z<');

    const map = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{
          type: 'object',
          properties: {},
          additionalProperties: {
            type: 'object',
            properties: { limit: { type: 'number' } },
            required: ['limit'],
            additionalProperties: false,
          },
        }}
        value={{ joint_1: { limit: 1 } }}
        disabled={false}
        context={context}
        path="limits"
        onCommit={vi.fn()}
      />,
    );
    expect(map).toContain('program-schema-map-row');
    expect(map).toContain('joint_1');
    expect(map).not.toContain('<textarea');
  });

  it('starts absent fixed tuples and closed objects with complete structured fields', () => {
    const tuple = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{ type: 'array', minItems: 3, maxItems: 3, items: { type: 'number' } }}
        value={undefined}
        disabled={false}
        context={context}
        path="position_m"
        onCommit={vi.fn()}
      />,
    );
    expect(tuple.match(/value="0"/g)).toHaveLength(3);

    const object = renderToStaticMarkup(
      <ProgramSchemaValueEditor
        schema={{
          type: 'object',
          properties: {
            enabled: { type: 'boolean' },
            count: { type: 'integer' },
          },
          required: ['enabled', 'count'],
          additionalProperties: false,
        }}
        value={undefined}
        disabled={false}
        context={context}
        path="settings"
        onCommit={vi.fn()}
      />,
    );
    expect(object).toContain('enabled');
    expect(object).toContain('count');
    expect(object).not.toContain('<textarea');
  });
});
