import { act, useEffect, useState } from 'react';
import { afterEach, describe, expect, it, vi } from 'vitest';

import type {
  BlackboardKeyDeclaration,
  CatalogEntry,
  CatalogJsonSchema,
  JsonValue,
  ProgramAuthoringDocument,
  ProgramTreeNode,
} from '../../types/api';
import { ProgramSchemaValueEditor, defaultSchemaValue } from './ProgramSchemaValueEditor';
import { firstCatalogSchemaValidationMessage } from '../../utils/catalogSchema';

afterEach(() => {
  vi.unstubAllGlobals();
});

type FakeNode = Record<string, unknown>;

// Minimal React DOM host (the pattern of MeasuredRobotFrameDriver.test.tsx):
// real commits, state and effects, no DOM package. Every created element is
// kept so a test finds a mounted control and calls its React handlers.
function stubDom() {
  const created: FakeNode[] = [];
  const node = (tag: string): FakeNode => {
    const element: FakeNode = {
      nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
      namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document, style: {},
      options: [],
      addEventListener: () => undefined, removeEventListener: () => undefined,
      appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
      setAttribute: () => undefined, removeAttribute: () => undefined,
    };
    created.push(element);
    return element;
  };
  const document: Record<string, unknown> = {
    nodeType: 9, activeElement: null, defaultView: {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    createTextNode: (text: string) => ({ nodeType: 3, nodeValue: text, ownerDocument: document }),
  };
  document.createElement = node;
  document.documentElement = node('html');
  const window = {
    document, HTMLIFrameElement: class {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    setTimeout: globalThis.setTimeout, clearTimeout: globalThis.clearTimeout,
  };
  document.defaultView = window;
  vi.stubGlobal('window', window);
  vi.stubGlobal('document', document);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  return { host: node('div'), created };
}

type Handler = (event: unknown) => void;
type ReactProps = Record<string, unknown> & { onFocus?: Handler; onChange?: Handler; onBlur?: Handler };

function reactProps(element: FakeNode): ReactProps | undefined {
  const key = Object.keys(element).find((name) => name.startsWith('__reactProps$'));
  return key === undefined ? undefined : element[key] as ReactProps;
}

// The value of a key-typed parameter (Set value): its schema follows the key.
const VALUE_SCHEMA: CatalogJsonSchema = {
  anyOf: [
    { type: 'number' },
    {
      type: 'object',
      properties: { frame_ref: { type: 'object' }, position_m: { type: 'array' }, orientation: { type: 'object' } },
    },
  ],
  'x-manyforge-value-type-from-key': 'key',
};

const keys: BlackboardKeyDeclaration[] = [
  { key: 'place_pose', type: 'stored_pose', access: 'read_write', persistence: 'run' },
  { key: 'force', type: 'float64', access: 'read_write', persistence: 'run' },
];

const setValue: CatalogEntry = {
  id: 'logic.set_value',
  name: 'Set value',
  category: 'logic',
  description: '',
  stability: 'stable',
  kind: 'leaf',
  childrenMin: 0,
  childrenMax: 0,
  parameters: [
    { id: 'key', required: true, schema: { type: 'string', 'x-manyforge-semantic-type': 'blackboard_key' }, schemaHash: 'sha256:k', hasDefault: false },
    { id: 'value', required: true, schema: VALUE_SCHEMA, schemaHash: 'sha256:v', hasDefault: false },
  ],
  requiredCapabilities: [],
  execution: { awaitsResult: false, cancellable: false, ownerApi: 'orchestration.blackboard', timing: null, laterMotionsDepend: null },
  runners: {},
  tags: [],
  minProgramProfile: null,
  blackboard: { reads: [], writes: [] },
  ownerContext: null,
  outcomes: {},
  eventFamily: null,
};

const program = {
  scene: [],
  blackboard: { namespaces: [], keys },
  parameters: [],
} as unknown as ProgramAuthoringDocument;

const TRIGGER_POINT_SCHEMA: CatalogJsonSchema = {
  type: 'object', additionalProperties: false, required: ['from'],
  properties: { from: { type: 'string', enum: ['start', 'end'] },
    distance_m: { type: 'number', minimum: 0 }, time_s: { type: 'number', minimum: 0 } },
  allOf: [{ oneOf: [{ required: ['distance_m'] }, { required: ['time_s'] }] }],
};

it('keeps trigger point units exclusive and preserves the other authored points', async () => {
  const { host, created } = stubDom();
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  const onCommit = vi.fn();
  const value = {
    point: { from: 'end', distance_m: 0.02 },
    point_if_blending_out: { from: 'end', time_s: 0.1 },
  };
  const schema = {
    type: 'object', required: ['point'], additionalProperties: false,
    properties: { point: TRIGGER_POINT_SCHEMA, point_if_not_blended_in: TRIGGER_POINT_SCHEMA,
      point_if_blending_out: TRIGGER_POINT_SCHEMA },
  };
  try {
    await act(() => root.render(<ProgramSchemaValueEditor schema={schema} value={value}
      path="triggers[0]" disabled={false}
      context={{ entry: setValue, node: { node_id: 'motion.move_to_pose', instance_id: 'move',
        children: [], parameters: {} }, parameterId: 'triggers', program }}
      onCommit={onCommit} />));
    const measure = created.map(reactProps).find((props) => props?.value === 'distance_m' && props.onChange !== undefined);
    expect(measure?.onChange).toBeDefined();
    await act(() => measure?.onChange?.({ target: { value: 'time_s' } }));
    expect(onCommit).toHaveBeenLastCalledWith({ ...value, point: { from: 'end', time_s: 0 } }, undefined);
  } finally { await act(() => root.unmount()); }
});

it('only offers a start-relative point for motion that ends on a signal', async () => {
  const { host, created } = stubDom();
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  try {
    await act(() => root.render(<ProgramSchemaValueEditor schema={TRIGGER_POINT_SCHEMA}
      value={{ from: 'start', distance_m: 0 }} path="triggers[0].point" disabled={false}
      context={{ entry: setValue, node: { node_id: 'motion.move_until_signal', instance_id: 'seek',
        children: [], parameters: {} }, parameterId: 'triggers', program }}
      onCommit={vi.fn()} />));
    expect(created.some((element) => element.nodeName === 'OPTION' && reactProps(element)?.value === '"start"')).toBe(true);
    expect(created.some((element) => element.nodeName === 'OPTION' && reactProps(element)?.value === '"end"')).toBe(false);
  } finally { await act(() => root.unmount()); }
});

const POSE: JsonValue = {
  frame_ref: { kind: 'cell_frame' },
  position_m: [0, 0, 0],
  orientation: { rpy_deg: [0, 0, 0] },
};

const GRIPPER_POSITION_SCHEMA: CatalogJsonSchema = {
  type: 'object', additionalProperties: false, required: ['kind'],
  properties: {
    kind: { type: 'string', enum: ['angular_rad', 'linear_m', 'named_preset'] },
    name: { type: 'string', enum: ['open', 'closed'] },
    value_m: { type: 'number' },
    value_rad: { type: 'number' },
  },
  allOf: [
    ...[['angular_rad', 'value_rad'], ['linear_m', 'value_m'], ['named_preset', 'name']]
      .flatMap(([kind, field]) => [
        { if: { required: ['kind'], properties: { kind: { const: kind } } },
          then: { required: [field] } },
        { if: { not: { required: ['kind'], properties: { kind: { const: kind } } } },
          then: { not: { required: [field] } } },
      ]),
  ],
};

describe('a mounted symbolic gripper coordinate editor', () => {
  it.each([
    ['gripper.command_position', 'position'],
    ['planning.plan_pick_sequence', 'tool_position'],
    ['planning.plan_place_sequence', 'tool_position'],
  ])('keeps preset names in %s.%s until runtime resolution', async (nodeId, parameterId) => {
    const { host, created } = stubDom();
    const committed: JsonValue[] = [];
    const entry: CatalogEntry = { ...setValue, id: nodeId, parameters: [{
      id: parameterId, required: true, schema: GRIPPER_POSITION_SCHEMA,
      schemaHash: 'sha256:coordinate-position', hasDefault: false,
    }] };
    function Host() {
      const [value, setStored] = useState<JsonValue>({ kind: 'linear_m', value_m: 0.01 });
      return <ProgramSchemaValueEditor schema={GRIPPER_POSITION_SCHEMA} value={value}
        disabled={false} path={parameterId}
        context={{ entry, node: { node_id: nodeId, instance_id: 'gripper-node',
          parameters: { [parameterId]: value }, children: [] }, parameterId, program }}
        onCommit={(next) => { committed.push(next); setStored(next); }} />;
    }
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    const control = (label: string) => {
      const props = created.map(reactProps).filter((props) => props?.['aria-label'] === label).at(-1);
      if (props === undefined) throw new Error(`No mounted control ${label}`);
      return props;
    };
    const choose = async (label: string, value: string) => {
      await act(() => control(label).onChange!({ target: { value } }));
    };
    try {
      await act(() => root.render(<Host />));
      expect(committed).toEqual([]);
      await choose('Coordinate kind', 'named_preset');
      expect(committed).toEqual([{ kind: 'named_preset', name: 'open' }]);
      expect(control('Gripper preset').value).toBe('open');
      await choose('Gripper preset', 'closed');
      expect(committed.at(-1)).toEqual({ kind: 'named_preset', name: 'closed' });
      expect(control('Gripper preset').value).toBe('closed');
      const beforeInvalid = committed.length;
      await choose('Gripper preset', 'vendor_open');
      expect(committed).toHaveLength(beforeInvalid);
      await choose('Coordinate kind', 'angular_rad');
      expect(committed.at(-1)).toEqual({ kind: 'angular_rad', value_rad: 0 });
      expect(control('Value (rad)').value).toBe('0');
      for (const value of committed) {
        expect(firstCatalogSchemaValidationMessage(GRIPPER_POSITION_SCHEMA, value, parameterId))
          .toBeNull();
      }
    } finally { await act(() => root.unmount()); }
  });

  it.each(['open', 'closed'])('shows an existing %s name without authoring on mount', async (name) => {
    const { host, created } = stubDom();
    const onCommit = vi.fn();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    try {
      await act(() => root.render(<ProgramSchemaValueEditor schema={GRIPPER_POSITION_SCHEMA}
        value={{ kind: 'named_preset', name }} disabled={true} path="position"
        context={{ entry: setValue, node: { node_id: 'gripper.command_position',
          instance_id: 'gripper-node', parameters: {}, children: [] }, parameterId: 'position', program }}
        onCommit={onCommit} />));
      const preset = created.map(reactProps).find((props) => props?.['aria-label'] === 'Gripper preset');
      expect(preset?.value).toBe(name);
      expect(preset?.disabled).toBe(true);
      expect(onCommit).not.toHaveBeenCalled();
    } finally { await act(() => root.unmount()); }
  });
});

interface Mounted {
  /** The mounted control with this aria-label or id (the most recently created). */
  control: (name: string) => FakeNode;
  type: (name: string, text: string) => Promise<void>;
  /** Replace the stored value as another editor or undo would. */
  replaceValue: (value: JsonValue) => Promise<void>;
  committed: JsonValue[];
  invalid: () => string | null;
  unmount: () => Promise<void>;
}

async function mountKeyValue(key: string, initial: JsonValue): Promise<Mounted> {
  const { host, created } = stubDom();
  const committed: JsonValue[] = [];
  let lastInvalid: string | null = null;
  let replace: (value: JsonValue) => void = () => undefined;
  const node: ProgramTreeNode = {
    node_id: setValue.id, instance_id: 'set', parameters: { key }, children: [],
  };
  function Host() {
    const [value, setStored] = useState<JsonValue>(initial);
    useEffect(() => { replace = setStored; }, []);
    return (
      <ProgramSchemaValueEditor
        schema={VALUE_SCHEMA}
        value={value}
        disabled={false}
        context={{ entry: setValue, node: { ...node, parameters: { key, value } }, parameterId: 'value', program }}
        path="value"
        onCommit={(next) => {
          committed.push(next);
          setStored(next);
        }}
        onInvalidChange={(message) => { lastInvalid = message; }}
      />
    );
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  await act(() => { root.render(<Host />); });
  const control = (name: string) => {
    const found = created.filter((element) => {
      const props = reactProps(element);
      return props?.['aria-label'] === name || props?.id === name;
    }).at(-1);
    if (found === undefined) throw new Error(`No control ${name}`);
    return found;
  };
  return {
    control,
    type: async (name, text) => {
      // Focus, type, leave: the order a browser delivers to the field.
      const target = { value: text };
      await act(() => { reactProps(control(name))!.onFocus!({ target, currentTarget: target }); });
      await act(() => { reactProps(control(name))!.onChange!({ target, currentTarget: target }); });
      await act(() => {
        reactProps(control(name))!.onBlur!({
          target, currentTarget: target, relatedTarget: null,
        });
      });
    },
    replaceValue: async (value) => { await act(() => { replace(value); }); },
    committed,
    invalid: () => lastInvalid,
    unmount: async () => { await act(() => { root.unmount(); }); },
  };
}

describe('a mounted key-typed value editor', () => {
  it('reports an unfinished pose coordinate to the parameter', async () => {
    const editor = await mountKeyValue('place_pose', POSE);
    expect(editor.invalid()).toBeNull();
    await editor.type('Position x', 'abc');

    // The pose still holds the previous x; Apply must not take it as complete.
    expect(editor.committed).toEqual([]);
    expect(editor.invalid()).toBe('Position x must be a finite number.');

    await editor.type('Position x', '0.5');
    expect(editor.invalid()).toBeNull();
    expect(editor.committed.at(-1)).toMatchObject({ position_m: [0.5, 0, 0] });
    await editor.unmount();
  });

  it('keeps a sibling coordinate unfinished across another coordinate commit', async () => {
    const editor = await mountKeyValue('place_pose', POSE);
    await editor.type('Position x', 'abc');
    const x = editor.control('Position x');

    await editor.type('Position y', '2');

    expect(editor.committed).toEqual([{ ...POSE as object, position_m: [0, 2, 0] }]);
    // Same mounted field, still showing what was typed, still reported.
    expect(editor.control('Position x')).toBe(x);
    expect(reactProps(x)?.value).toBe('abc');
    expect(editor.invalid()).toBe('Position x must be a finite number.');
    await editor.unmount();
  });

  it('shows a value stored elsewhere without remounting the field', async () => {
    const editor = await mountKeyValue('force', 1.5);
    const field = editor.control('property-set-value-value');
    expect(reactProps(field)?.value).toBe('1.5');

    await editor.replaceValue(4);

    expect(editor.control('property-set-value-value')).toBe(field);
    expect(reactProps(field)?.value).toBe('4');
    expect(editor.invalid()).toBeNull();
    await editor.unmount();
  });
});

describe('an absent motion-pose goal', () => {
  const vector: CatalogJsonSchema = {
    type: 'array', minItems: 3, maxItems: 3, items: { type: 'number' },
  };
  const schema: CatalogJsonSchema = {
    type: 'object', additionalProperties: false,
    required: ['position_m', 'orientation'],
    properties: {
      position_m: vector,
      orientation: {
        type: 'object', additionalProperties: false,
        properties: {
          rpy_deg: vector,
          xyzw: { ...vector, minItems: 4, maxItems: 4 },
        },
        allOf: [{ oneOf: [{ required: ['rpy_deg'] }, { required: ['xyzw'] }] }],
      },
      frame_ref: {
        type: 'object', additionalProperties: false, required: ['kind'],
        properties: { kind: { type: 'string', enum: ['cell_frame'] } },
      },
    },
  };

  it.each(['Position y', 'Orientation y', 'Add frame reference'])(
    'commits a complete goal only after explicitly editing %s', async (action) => {
      const { host, created } = stubDom();
      const onCommit = vi.fn();
      const { createRoot } = await import('react-dom/client');
      const root = createRoot(host as unknown as Element);
      try {
        await act(() => root.render(
          <ProgramSchemaValueEditor schema={schema} value={undefined} disabled={false}
            context={{ entry: setValue, node: {
              node_id: 'motion.move_to_pose', instance_id: 'move', parameters: {}, children: [],
            }, parameterId: 'goal', program }}
            path="goal" onCommit={onCommit} />,
        ));
        expect(onCommit).not.toHaveBeenCalled();
        const control = created.find((element) => {
          const props = reactProps(element);
          return props?.['aria-label'] === action
            || (element.tagName === 'BUTTON' && props?.children === action);
        })!;
        expect(control).toBeDefined();
        expect(reactProps(control)?.disabled).toBe(false);
        if (action === 'Add frame reference') {
          await act(() => (reactProps(control)!.onClick as () => void)());
        } else {
          const target = { value: '0.5' };
          await act(() => reactProps(control)!.onFocus!({ target }));
          await act(() => reactProps(control)!.onChange!({ target }));
          await act(() => reactProps(control)!.onBlur!({ target }));
        }
        expect(onCommit).toHaveBeenCalledTimes(1);
        const goal = onCommit.mock.calls[0][0];
        expect(firstCatalogSchemaValidationMessage(schema, goal, 'goal')).toBeNull();
        expect(goal).toEqual({
          position_m: action === 'Position y' ? [0, 0.5, 0] : [0, 0, 0],
          orientation: { rpy_deg: action === 'Orientation y' ? [0, 0, 0.5] : [0, 0, 0] },
          ...(action === 'Add frame reference' ? { frame_ref: { kind: 'cell_frame' } } : {}),
        });
      } finally {
        await act(() => root.unmount());
      }
    },
  );

  it.each([
    [{ position_m: [0, 0, 0.1], orientation: { rpy_deg: [180, 0, 0] } }, false],
    [{ position_m: [0, 0, 0.1], orientation: { rpy_deg: [180, 0, 0] }, frame_ref: { kind: 'cell_frame' } }, true],
  ])('offers no goal frame on a relative node (%#)', async (goal, framed) => {
    const { host, created } = stubDom();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    try {
      await act(() => root.render(
        <ProgramSchemaValueEditor schema={schema} value={goal as JsonValue} disabled={false}
          context={{ entry: setValue, node: {
            node_id: 'motion.move_to_pose', instance_id: 'move',
            parameters: { target_mode: 'relative' }, children: [],
          }, parameterId: 'goal', program }}
          path="goal" onCommit={vi.fn()} />,
      ));
      const texts = created.map((element) => reactProps(element)?.children);
      expect(texts).not.toContain('Add frame reference');
      // An existing frame stays visible, so it can be removed.
      expect(texts.includes('Remove frame reference')).toBe(framed);
    } finally {
      await act(() => root.unmount());
    }
  });

  it.each([
    ['motion.move_to_pose', 'relative', 'absolute', false],
    ['motion.move_to_pose', 'absolute', 'relative', true],
    ['motion.move_to_pose', undefined, 'relative', false],
    ['motion.move_to_pose', undefined, 'absolute', true],
    ['motion.follow_cartesian_path', 'relative', 'absolute', false],
    ['motion.follow_cartesian_path', 'absolute', 'relative', true],
    ['motion.follow_cartesian_path', undefined, 'relative', false],
    ['motion.follow_cartesian_path', undefined, 'absolute', true],
  ])('uses literal or catalog target mode for %s (%s, default %s)', async (
    nodeId, literalMode, defaultMode, offersFrame,
  ) => {
    const { host, created } = stubDom();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    const waypoint = { position_m: [0, 0, 0.1], orientation: { rpy_deg: [180, 0, 0] } };
    const isPath = nodeId === 'motion.follow_cartesian_path';
    const entry: CatalogEntry = {
      ...setValue,
      id: nodeId,
      parameters: [{ id: 'target_mode', required: false, schema: { type: 'string' },
        schemaHash: 'target-mode', hasDefault: true, default: defaultMode }],
    };
    try {
      await act(() => root.render(
        <ProgramSchemaValueEditor schema={isPath ? { type: 'array', items: schema } : schema}
          value={isPath ? [waypoint, waypoint] : waypoint} disabled={false}
          context={{ entry, node: { node_id: nodeId, instance_id: 'move',
            parameters: literalMode === undefined ? {} : { target_mode: literalMode }, children: [] },
          parameterId: isPath ? 'path' : 'goal', program }}
          path={isPath ? 'path' : 'goal'} onCommit={vi.fn()} />,
      ));
      const addButtons = created.filter((element) => element.tagName === 'BUTTON'
        && reactProps(element)?.children === 'Add frame reference');
      expect(addButtons).toHaveLength(offersFrame ? (isPath ? 2 : 1) : 0);
    } finally {
      await act(() => root.unmount());
    }
  });

  it.each(['motion.move_to_pose', 'motion.follow_cartesian_path'])(
    'removes an existing relative goal frame for %s', async (nodeId) => {
      const { host, created } = stubDom();
      const onCommit = vi.fn();
      const { createRoot } = await import('react-dom/client');
      const root = createRoot(host as unknown as Element);
      const unframed = { position_m: [0, 0, 0.1], orientation: { rpy_deg: [180, 0, 0] } };
      const framed = { ...unframed, frame_ref: { kind: 'cell_frame' } };
      const isPath = nodeId === 'motion.follow_cartesian_path';
      try {
        await act(() => root.render(
          <ProgramSchemaValueEditor schema={isPath ? { type: 'array', items: schema } : schema}
            value={isPath ? [framed, unframed] : framed} disabled={false}
            context={{ entry: setValue, node: { node_id: nodeId, instance_id: 'move',
              parameters: { target_mode: 'relative' }, children: [] },
            parameterId: isPath ? 'path' : 'goal', program }}
            path={isPath ? 'path' : 'goal'} onCommit={onCommit} />,
        ));
        const remove = created.find((element) => element.tagName === 'BUTTON'
          && reactProps(element)?.children === 'Remove frame reference');
        expect(remove).toBeDefined();
        await act(() => (reactProps(remove!)!.onClick as () => void)());
        expect(onCommit).toHaveBeenCalledOnce();
        expect(onCommit).toHaveBeenCalledWith(isPath ? [unframed, unframed] : unframed);
      } finally {
        await act(() => root.unmount());
      }
    },
  );
});

describe('a mounted optional io wait timeout', () => {
  it('omits timeout_s on an empty value and validates a number against the catalog range', async () => {
    const { host, created } = stubDom();
    const onCommit = vi.fn();
    const onOmit = vi.fn();
    const invalid: (string | null)[] = [];
    const schema: CatalogJsonSchema = { type: 'number', minimum: 0.01, maximum: 3600 };
    const entry: CatalogEntry = { ...setValue, id: 'io.wait_for_input', parameters: [{
      id: 'timeout_s', required: false, schema, schemaHash: 'sha256:timeout', hasDefault: false,
    }] };
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    const input = () => {
      const props = created.map(reactProps)
        .filter((props) => props?.placeholder === 'Wait forever').at(-1);
      if (props === undefined) throw new Error('No mounted timeout input');
      return props;
    };
    const type = async (text: string) => {
      await act(() => input().onFocus!({}));
      await act(() => input().onChange!({ target: { value: text } }));
      await act(() => input().onBlur!({}));
    };
    try {
      await act(() => root.render(<ProgramSchemaValueEditor schema={schema} value={5}
        disabled={false} path="timeout_s"
        context={{ entry, node: { node_id: entry.id, instance_id: 'wait_part',
          parameters: { timeout_s: 5 }, children: [] }, parameterId: 'timeout_s', program,
          emptyOmits: { placeholder: 'Wait forever', onOmit } }}
        onCommit={onCommit} onInvalidChange={(message) => invalid.push(message)} />));
      await type('');
      expect(onOmit).toHaveBeenCalledTimes(1);
      expect(onCommit).not.toHaveBeenCalled();
      await type('0');
      expect(onCommit).not.toHaveBeenCalled();
      expect(invalid.at(-1)).toMatch(/timeout_s/);
      await type('2.5');
      expect(onCommit).toHaveBeenCalledWith(2.5);
      expect(onOmit).toHaveBeenCalledTimes(1);
    } finally { await act(() => root.unmount()); }
  });
});

describe('a mounted list of enum values', () => {
  it('keeps the last required value chosen and commits the others in schema order', async () => {
    const { host, created } = stubDom();
    const onCommit = vi.fn();
    const invalid: (string | null)[] = [];
    const schema: CatalogJsonSchema = { type: 'array', minItems: 1, maxItems: 3,
      items: { type: 'string', enum: ['absent', 'free', 'carried'] } };
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    const boxes = () => created.map(reactProps).filter((props) => props?.type === 'checkbox');
    const render = (value: JsonValue) => act(() => root.render(<ProgramSchemaValueEditor
      schema={schema} value={value} disabled={false} path="succeed_when"
      context={{ entry: { ...setValue, id: 'scene.check_object' }, node: { node_id: 'scene.check_object',
        instance_id: 'check', parameters: { succeed_when: value }, children: [] },
        parameterId: 'succeed_when', program }}
      onCommit={onCommit} onInvalidChange={(message) => invalid.push(message)} />));
    try {
      await render(['free']);
      expect(boxes().map((props) => [props!.checked, props!.disabled]))
        .toEqual([[false, false], [true, true], [false, false]]);
      await act(() => boxes()[2]!.onChange!({ target: { checked: true } }));
      expect(onCommit.mock.calls.at(-1)?.[0]).toEqual(['free', 'carried']);
      await render(['free', 'carried']);
      expect(boxes().map((props) => props!.disabled)).toEqual([false, false, false]);
      await act(() => boxes()[1]!.onChange!({ target: { checked: false } }));
      expect(onCommit.mock.calls.at(-1)?.[0]).toEqual(['carried']);
      expect(invalid.filter((message) => message !== null)).toEqual([]);
    } finally { await act(() => root.unmount()); }
  });
});

describe('a mounted scene shape', () => {
  const positive: CatalogJsonSchema = { type: 'number', exclusiveMinimum: 0 };
  const positiveVector: CatalogJsonSchema = {
    type: 'array', minItems: 3, maxItems: 3, items: positive,
  };
  const when = (type: string, fields: string[]): CatalogJsonSchema => ({
    if: { required: ['type'], properties: { type: { const: type } } },
    then: { required: fields },
  });
  // The catalog's #/schema_types/shape as the composer serves it.
  const shape: CatalogJsonSchema = {
    type: 'object', additionalProperties: false, required: ['type'],
    properties: {
      type: { type: 'string', enum: ['box', 'sphere', 'cylinder', 'mesh'] },
      box_dimensions_m: positiveVector,
      sphere_radius_m: positive,
      cylinder_radius_m: positive,
      cylinder_height_m: positive,
      mesh_resource_uri: { type: 'string' },
      mesh_scale: positiveVector,
    },
    allOf: [
      when('box', ['box_dimensions_m']),
      when('sphere', ['sphere_radius_m']),
      when('cylinder', ['cylinder_radius_m', 'cylinder_height_m']),
      when('mesh', ['mesh_resource_uri']),
    ],
  };

  function Owner({ initial, onCommit, onInvalidChange }: {
    initial: JsonValue;
    onCommit: (value: JsonValue) => void;
    onInvalidChange: (message: string | null) => void;
  }) {
    const [value, setShape] = useState<JsonValue>(initial);
    return (
      <ProgramSchemaValueEditor schema={shape} value={value} disabled={false}
        context={{ entry: { ...setValue, id: 'scene.upsert_object', parameters: [] }, node: {
          node_id: 'scene.upsert_object', instance_id: 'upsert', parameters: {}, children: [],
        }, parameterId: 'shape', program }}
        path="shape"
        onCommit={(next) => { onCommit(next); setShape(next); }}
        onInvalidChange={onInvalidChange} />
    );
  }

  async function mount(initial: JsonValue) {
    const { host, created } = stubDom();
    const onCommit = vi.fn();
    const onInvalidChange = vi.fn();
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    await act(() => root.render(
      <Owner initial={initial} onCommit={onCommit} onInvalidChange={onInvalidChange} />,
    ));
    const numbers = () => created.filter((element) => element.tagName === 'INPUT'
      && reactProps(element)?.type === 'number');
    const type = (next: string) => act(() => reactProps(created.find((element) => (
      element.tagName === 'SELECT'))!)!.onChange!({ target: { value: next } }));
    const typeInto = (field: FakeNode, number: number) => act(() => reactProps(field)!.onChange!({
      currentTarget: { valueAsNumber: number },
    }));
    return { root, created, numbers, type, typeInto, onCommit, onInvalidChange };
  }

  const buttonText = (element: FakeNode) => [reactProps(element)?.children].flat()
    .filter((part) => typeof part === 'string').join('');

  it('seeds a new shape as a valid box', () => {
    expect(defaultSchemaValue(shape)).toEqual({ type: 'box', box_dimensions_m: [0.1, 0.1, 0.1] });
    expect(firstCatalogSchemaValidationMessage(shape, defaultSchemaValue(shape), 'shape')).toBeNull();
  });

  it('offers no "Add" buttons: the chosen type shows its own fields', async () => {
    const { root, created, numbers } = await mount({ type: 'box', box_dimensions_m: [0.1, 0.1, 0.1] });
    try {
      expect(created.filter((element) => element.tagName === 'BUTTON')
        .map(buttonText).filter((text) => text.startsWith('Add'))).toEqual([]);
      expect(numbers().map((field) => reactProps(field)?.value)).toEqual([0.1, 0.1, 0.1]);
    } finally { await act(() => root.unmount()); }
  });

  it('replaces the shape with the chosen type\'s valid default', async () => {
    const { root, type, onCommit, onInvalidChange } = await mount(
      { type: 'box', box_dimensions_m: [0.1, 0.1, 0.1] },
    );
    try {
      await type('sphere');
      expect(onCommit.mock.calls.at(-1)?.[0]).toEqual({ type: 'sphere', sphere_radius_m: 0.05 });
      await type('cylinder');
      expect(onCommit.mock.calls.at(-1)?.[0])
        .toEqual({ type: 'cylinder', cylinder_radius_m: 0.05, cylinder_height_m: 0.1 });
      expect(onInvalidChange.mock.calls.at(-1)?.[0] ?? null).toBeNull();
    } finally { await act(() => root.unmount()); }
  });

  it('keeps a stored box and edits one dimension in place', async () => {
    const { root, numbers, typeInto, onCommit, onInvalidChange } = await mount(
      { type: 'box', box_dimensions_m: [0.06, 0.015, 0.015] },
    );
    try {
      expect(numbers().slice(-3).map((field) => reactProps(field)?.value)).toEqual([0.06, 0.015, 0.015]);
      expect(onCommit).not.toHaveBeenCalled();
      await typeInto(numbers().at(-1)!, 0.02);
      expect(onCommit.mock.calls.at(-1)?.[0]).toEqual({ type: 'box', box_dimensions_m: [0.06, 0.015, 0.02] });
      expect(onInvalidChange.mock.calls.at(-1)?.[0] ?? null).toBeNull();
    } finally { await act(() => root.unmount()); }
  });

  it('reports a refused edit and does not commit it', async () => {
    const { root, numbers, typeInto, onCommit, onInvalidChange } = await mount(
      { type: 'sphere', sphere_radius_m: 0.05 },
    );
    try {
      await typeInto(numbers().at(-1)!, 0);
      expect(onCommit).not.toHaveBeenCalled();
      expect(onInvalidChange.mock.calls.at(-1)?.[0]).toEqual(expect.any(String));
      await typeInto(numbers().at(-1)!, 0.04);
      expect(onCommit.mock.calls.at(-1)?.[0]).toEqual({ type: 'sphere', sphere_radius_m: 0.04 });
      expect(onInvalidChange.mock.calls.at(-1)?.[0] ?? null).toBeNull();
    } finally { await act(() => root.unmount()); }
  });
});

describe('a mounted fixed numeric tuple', () => {
  it('keeps a later position across the publication of an earlier one', async () => {
    const { host, created } = stubDom();
    const committed: JsonValue[] = [];
    let publish: (value: JsonValue) => void = () => undefined;
    // The stored value changes only by publication, never by the commit itself.
    function Host() {
      const [value, setStored] = useState<JsonValue>([0, 0, 0]);
      useEffect(() => { publish = setStored; }, []);
      return <ProgramSchemaValueEditor
        schema={{ type: 'array', minItems: 3, maxItems: 3, items: { type: 'number' } }}
        value={value} disabled={false} path="position_m"
        context={{ entry: setValue, node: { node_id: setValue.id, instance_id: 'set',
          parameters: {}, children: [] }, parameterId: 'position_m', program }}
        onCommit={(next) => { committed.push(next); }} />;
    }
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(host as unknown as Element);
    const field = (index: number) => created.filter((element) => element.tagName === 'INPUT'
      && reactProps(element)?.type === 'number').slice(-3)[index]!;
    const type = async (index: number, text: string) => {
      const target = { value: text };
      await act(() => { reactProps(field(index))!.onFocus!({ target, currentTarget: target }); });
      await act(() => { reactProps(field(index))!.onChange!({ target, currentTarget: target }); });
      await act(() => {
        reactProps(field(index))!.onBlur!({ target, currentTarget: target, relatedTarget: null });
      });
    };
    try {
      await act(() => root.render(<Host />));
      await type(0, '1');
      await type(1, '2');
      expect(committed).toEqual([[1, 0, 0], [1, 2, 0]]);

      // Only the first commit is published so far.
      await act(() => { publish([1, 0, 0]); });
      expect(reactProps(field(1))?.value).toBe('2');
      await type(2, '3');
      expect(committed.at(-1)).toEqual([1, 2, 3]);

      // Once published, a position follows the stored value again.
      await act(() => { publish([1, 2, 3]); });
      await act(() => { publish([4, 5, 6]); });
      expect([0, 1, 2].map((index) => reactProps(field(index))?.value)).toEqual(['4', '5', '6']);
    } finally { await act(() => root.unmount()); }
  });
});
