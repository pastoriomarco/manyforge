import { act } from 'react';
import { createRoot } from 'react-dom/client';
import { afterEach, describe, expect, it, vi } from 'vitest';

import type {
  CatalogEntry,
  NodeEnvironmentResponse,
  ProgramTreeNode,
} from '../types/api';
import { reactPropsHost } from '../test/reactPropsHost';

const captured = vi.hoisted(() => ({
  flow: null as Record<string, unknown> | null,
  controls: null as Record<string, unknown> | null,
}));

vi.mock('@xyflow/react', () => ({
  Background: () => null,
  BaseEdge: () => null,
  Controls: () => null,
  Handle: () => null,
  Position: { Top: 'top', Bottom: 'bottom', Left: 'left', Right: 'right' },
  useUpdateNodeInternals: () => () => undefined,
  ReactFlow: (props: Record<string, unknown>) => {
    captured.flow = props;
    return null;
  },
}));

vi.mock('./CanvasViewControls', () => ({
  CanvasViewControls: (props: Record<string, unknown>) => {
    captured.controls = props;
    return null;
  },
}));

import { ProgramTreeCanvas } from './ProgramTreeCanvas';

const sequence: CatalogEntry = {
  id: 'sequence',
  name: 'Sequence',
  category: 'control_flow',
  description: '',
  stability: 'stable',
  kind: 'composite',
  childrenMin: 1,
  childrenMax: -1,
  parameters: [],
  requiredCapabilities: [],
  execution: { awaitsResult: true, cancellable: true, ownerApi: 'program', timing: null, laterMotionsDepend: null },
  runners: { program_engine: 'sequence_v1' },
  tags: [],
  minProgramProfile: 'manyforge-cell-v1',
  blackboard: { reads: [], writes: [] },
  ownerContext: null,
  outcomes: {},
  eventFamily: null,
};

const timer: CatalogEntry = {
  ...sequence,
  id: 'timer',
  name: 'Timer',
  kind: 'leaf',
  childrenMin: 0,
  childrenMax: 0,
};

const tree: ProgramTreeNode = {
  node_id: 'sequence',
  instance_id: 'root',
  parameters: {},
  children: [{
    node_id: 'timer',
    instance_id: 'settle',
    parameters: {},
    children: [],
  }],
};

const environment: NodeEnvironmentResponse = {
  environmentDigest: 'sha256:environment',
  implementations: [sequence, timer].map((entry) => ({
    nodeId: entry.id,
    engineId: 'program_engine',
    implementationId: `${entry.id}_v1`,
    executablePackageId: 'manyforge_behavior',
    authoringAvailable: true,
    executionAvailable: false,
    reasons: [],
    reasonCodes: ['native_program_product_unavailable'],
  })),
  portableAuthoringAvailable: true,
  executionAvailable: false,
  reasonCodes: ['native_program_product_unavailable'],
  active: null,
};

afterEach(() => vi.unstubAllGlobals());

type FlowNode = { id: string; position: { x: number; y: number } };

describe('Program tree canvas alignment of compact nodes', () => {
  it('aligns a compact (collapsed) node that was dragged in the collapsed view', async () => {
    const { host } = reactPropsHost();
    vi.stubGlobal('requestAnimationFrame', () => 1);
    vi.stubGlobal('cancelAnimationFrame', () => undefined);
    const collapsedTree: ProgramTreeNode = {
      node_id: 'sequence',
      instance_id: 'outer',
      parameters: {},
      children: [{ ...tree, metadata: { collapsed_by_default: true } }],
    };
    const root = createRoot(host as unknown as Element);
    const flow = () => captured.flow as {
      nodes: FlowNode[];
      onNodeDragStop: (event: unknown, node: FlowNode) => void;
    };
    const position = (id: string) => flow().nodes.find((node) => node.id === id)?.position;
    await act(() => root.render(
      <ProgramTreeCanvas
        roots={[collapsedTree]}
        retainedPositions={{}}
        catalogEntries={[sequence, timer]}
        environment={environment}
        selectedId={null}
        invalidNodeIds={new Set()}
        busy={false}
        onSelect={vi.fn()}
        onMutate={vi.fn()}
      />,
    ));
    try {
      // The compact node is shown; its child is listed inside it, not on the canvas.
      expect(flow().nodes.map((node) => node.id)).toEqual(['outer', 'root']);
      const aligned = position('root');
      const dragged = { x: (aligned?.x ?? 0) + 137, y: (aligned?.y ?? 0) + 59 };
      await act(() => flow().onNodeDragStop({}, { id: 'root', position: dragged }));
      expect(position('root')).toEqual(dragged);

      await act(() => (captured.controls as { onAutoLayout: () => void }).onAutoLayout());

      expect(position('root')).toEqual(aligned);
    } finally {
      await act(() => root.unmount());
    }
  });
});
