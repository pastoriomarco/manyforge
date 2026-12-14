import { act, createElement, memo, type ComponentType } from 'react';
import { afterEach, describe, expect, it, vi } from 'vitest';

import type { NodePresentationStatus } from '../store/composerStore';
import type {
  CatalogEntry,
  NodeEnvironmentResponse,
  ProgramTreeNode,
} from '../types/api';

// Render counts: every BtNode render draws its target handle once (labelled
// with the node id); every BtNode and every collapsed-list row draws one
// category icon, counted by a pass-through wrapper.
const counts = vi.hoisted(() => ({ nodes: [] as string[], icons: 0 }));

// React Flow 12's rendering contract, reduced: the node renderer is memoized
// on its handler props, and each node wrapper re-renders only when its node
// object or those handlers change identity (adoptUserNodes keeps the internal
// node of an unchanged user node; NodeWrapper is memoized).
vi.mock('@xyflow/react', async () => {
  const { memo: reactMemo, createElement: h } = await import('react');
  type FlowNode = { id: string; type: string; data: unknown; selected?: boolean };
  type RendererProps = {
    nodes: FlowNode[];
    nodeTypes: Record<string, ComponentType<Record<string, unknown>>>;
    onNodeClick?: unknown;
    onNodeContextMenu?: unknown;
    onNodeDoubleClick?: unknown;
  };
  const NodeWrapper = reactMemo(({ node, nodeTypes }: {
    node: FlowNode;
    nodeTypes: RendererProps['nodeTypes'];
    onClick?: unknown;
    onContextMenu?: unknown;
    onDoubleClick?: unknown;
  }) => h(nodeTypes[node.type], { id: node.id, data: node.data, selected: node.selected ?? false }));
  const NodeRenderer = reactMemo((props: RendererProps) => props.nodes.map((node) => h(NodeWrapper, {
    key: node.id,
    node,
    nodeTypes: props.nodeTypes,
    onClick: props.onNodeClick,
    onContextMenu: props.onNodeContextMenu,
    onDoubleClick: props.onNodeDoubleClick,
  })));
  return {
    Background: () => null,
    BaseEdge: () => null,
    Controls: () => null,
    Handle: ({ type, 'aria-label': label }: { type: string; 'aria-label': string }) => {
      if (type === 'target') counts.nodes.push(label.replace(/^Connect (.*) as child$/, '$1'));
      return null;
    },
    Position: { Top: 'top', Bottom: 'bottom', Left: 'left', Right: 'right' },
    ReactFlow: (props: RendererProps) => h(NodeRenderer, {
      nodes: props.nodes,
      nodeTypes: props.nodeTypes,
      onNodeClick: props.onNodeClick,
      onNodeContextMenu: props.onNodeContextMenu,
      onNodeDoubleClick: props.onNodeDoubleClick,
    }),
    useUpdateNodeInternals: () => () => undefined,
  };
});

vi.mock('./CanvasViewControls', () => ({ CanvasViewControls: () => null }));

vi.mock('./programNodeGlyphs', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./programNodeGlyphs')>();
  return {
    ...actual,
    ProgramCategoryIcon: (props: { category: string; catalogId?: string }) => {
      counts.icons += 1;
      return createElement(actual.ProgramCategoryIcon, props);
    },
  };
});

import { ProgramTreeCanvas } from './ProgramTreeCanvas';

afterEach(() => vi.unstubAllGlobals());

function mountedHost() {
  const document: Record<string, unknown> = {
    nodeType: 9, activeElement: null,
    addEventListener: () => undefined, removeEventListener: () => undefined,
  };
  const node = (tag: string, namespaceURI = 'http://www.w3.org/1999/xhtml') => ({
    nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(), namespaceURI,
    ownerDocument: document, style: { setProperty: () => undefined },
    addEventListener: () => undefined, removeEventListener: () => undefined,
    appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
    setAttribute: () => undefined, removeAttribute: () => undefined,
  });
  document.createElement = (tag: string) => node(tag);
  document.createElementNS = (namespace: string, tag: string) => node(tag, namespace);
  document.createTextNode = (text: string) => ({ nodeType: 3, nodeValue: text, ownerDocument: document });
  document.documentElement = node('html');
  const window = {
    document,
    HTMLIFrameElement: class {},
    requestAnimationFrame: () => 0,
    cancelAnimationFrame: () => undefined,
  };
  document.defaultView = window;
  vi.stubGlobal('window', window);
  vi.stubGlobal('document', document);
  vi.stubGlobal('requestAnimationFrame', window.requestAnimationFrame);
  vi.stubGlobal('cancelAnimationFrame', window.cancelAnimationFrame);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  return node('div');
}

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
const timer: CatalogEntry = { ...sequence, id: 'timer', name: 'Timer', category: 'timing', kind: 'leaf', childrenMin: 0, childrenMax: 0 };
const catalogEntries = [sequence, timer];
const environment: NodeEnvironmentResponse = {
  environmentDigest: 'sha256:environment',
  implementations: catalogEntries.map((entry) => ({
    nodeId: entry.id,
    engineId: 'program_engine',
    implementationId: `${entry.id}_v1`,
    executablePackageId: 'manyforge_behavior',
    authoringAvailable: true,
    executionAvailable: true,
    reasons: [],
    reasonCodes: [],
  })),
  portableAuthoringAvailable: true,
  executionAvailable: true,
  reasonCodes: [],
  active: null,
};

/** A subtree of `size` nodes, branching by three. */
function subtree(id: string, size: number, collapsed = false): ProgramTreeNode {
  const children: ProgramTreeNode[] = [];
  let remaining = size - 1;
  const branches = Math.min(3, remaining);
  for (let index = 0; index < branches; index += 1) {
    const share = Math.ceil(remaining / (branches - index));
    children.push(subtree(`${id}_${index}`, share));
    remaining -= share;
  }
  return {
    node_id: children.length > 0 ? 'sequence' : 'timer',
    instance_id: id,
    parameters: {},
    children,
    ...(collapsed ? { metadata: { collapsed_by_default: true } } : {}),
  };
}

const branch = (id: string, children: ProgramTreeNode[]): ProgramTreeNode => ({
  node_id: 'sequence', instance_id: id, parameters: {}, children,
});

// The P05 shape: 224 nodes, 15 visible; the startup steps and the loader
// and both robot loops are collapsed by default.
const p05 = branch('p05_forever', [branch('p05_startup_then_cycle', [
  branch('startup', [5, 3, 3, 15, 7, 3, 28, 3].map((size, index) => subtree(`startup_${index}`, size, true))),
  branch('cycle', [
    subtree('loader_repeat', 19, true),
    subtree('robot_1_repeat', 51, true),
    subtree('robot_2_repeat', 77, true),
  ]),
])]);
const roots = [p05];

function nodesOf(node: ProgramTreeNode): ProgramTreeNode[] {
  return [node, ...node.children.flatMap(nodesOf)];
}
const leaves = (node: ProgramTreeNode) => nodesOf(node).filter((row) => row.children.length === 0);
/** Ids from `root` down to `id`, both included. */
function pathTo(root: ProgramTreeNode, id: string): string[] {
  if (root.instance_id === id) return [id];
  for (const child of root.children) {
    const path = pathTo(child, id);
    if (path.length > 0) return [root.instance_id, ...path];
  }
  return [];
}

const loops = p05.children[0].children[1].children;
const retainedPositions = {};
const invalidNodeIds: ReadonlySet<string> = new Set();
const noNotices: never[] = [];
const onSelect = vi.fn();
const onMutate = vi.fn(async () => null);
const onNotice = vi.fn();
const onDismiss = vi.fn();

/** Stands in for App: re-renders the canvas with the same props, or new statuses. */
const Workbench = memo(function Workbench({ statuses }: {
  statuses: Record<string, NodePresentationStatus>;
  tick: number;
}) {
  return (
    <ProgramTreeCanvas
      roots={roots}
      retainedPositions={retainedPositions}
      catalogEntries={catalogEntries}
      environment={environment}
      selectedId={null}
      invalidNodeIds={invalidNodeIds}
      nodeStatuses={statuses}
      busy
      onSelect={onSelect}
      onMutate={onMutate}
      notices={noNotices}
      onNotice={onNotice}
      onDismissNotice={onDismiss}
      onDismissAllNotices={onDismiss}
    />
  );
});

/** A run through the three loops in parallel: one leaf step per update. */
function runSteps(count: number): Record<string, NodePresentationStatus>[] {
  let statuses: Record<string, NodePresentationStatus> = Object.fromEntries(
    ['p05_forever', 'p05_startup_then_cycle', 'cycle', ...loops.map((loop) => loop.instance_id)]
      .map((id) => [id, 'running' as const]),
  );
  const cursors = loops.map(() => 0);
  const steps = [];
  for (let step = 0; step < count; step += 1) {
    const loop = step % loops.length;
    const loopLeaves = leaves(loops[loop]);
    const previous = loopLeaves[cursors[loop] % loopLeaves.length];
    cursors[loop] += 1;
    const next = loopLeaves[cursors[loop] % loopLeaves.length];
    statuses = { ...statuses, [previous.instance_id]: 'success', [next.instance_id]: 'running' };
    steps.push(statuses);
  }
  return steps;
}

async function mountCanvas(statuses: Record<string, NodePresentationStatus>) {
  const host = mountedHost();
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host as unknown as Element);
  let tick = 0;
  const render = (next: Record<string, NodePresentationStatus>) => act(() => {
    tick += 1;
    root.render(<Workbench statuses={next} tick={tick} />);
  });
  await render(statuses);
  const measure = async (next: Record<string, NodePresentationStatus>) => {
    counts.nodes = [];
    counts.icons = 0;
    await render(next);
    return { nodes: [...counts.nodes].sort(), icons: counts.icons };
  };
  return { measure, unmount: () => act(() => root.unmount()) };
}

describe('Program tree canvas runtime updates', () => {
  it('re-renders only the node whose displayed status changed', async () => {
    const initial = runSteps(1)[0];
    const canvas = await mountCanvas(initial);
    expect(new Set(counts.nodes).size).toBe(15);

    // App re-renders (snapshot deltas, notices) without a status change.
    expect(await canvas.measure(initial)).toEqual({ nodes: [], icons: 0 });
    expect(await canvas.measure({ ...initial })).toEqual({ nodes: [], icons: 0 });

    // One hidden leaf inside robot 2's collapsed loop changes: its holder
    // re-renders, and in its list only the rows on the path to that leaf.
    const leaf = leaves(loops[2])[5].instance_id;
    const path = pathTo(loops[2], leaf);
    expect(await canvas.measure({ ...initial, [leaf]: 'running' }))
      .toEqual({ nodes: ['robot_2_repeat'], icons: path.length });

    // A visible node changes: only that node re-renders.
    expect(await canvas.measure({ ...initial, [leaf]: 'running', cycle: 'success' }))
      .toEqual({ nodes: ['cycle'], icons: 1 });
    await canvas.unmount();
  });

  it('benchmarks status updates and unchanged re-renders on a P05-sized tree', async () => {
    const steps = runSteps(61);
    const canvas = await mountCanvas(steps[0]);
    let statusMs = 0;
    let unchangedMs = 0;
    let statusRenders = 0;
    let unchangedRenders = 0;
    for (const statuses of steps.slice(1)) {
      let start = performance.now();
      const changed = await canvas.measure(statuses);
      statusMs += performance.now() - start;
      statusRenders += changed.nodes.length + changed.icons;
      start = performance.now();
      const unchanged = await canvas.measure(statuses);
      unchangedMs += performance.now() - start;
      unchangedRenders += unchanged.nodes.length + unchanged.icons;
    }
    await canvas.unmount();
    console.info(
      `P05-sized tree, 60 status updates: ${statusMs.toFixed(1)} ms (${(statusMs / 60).toFixed(2)} ms each, `
      + `${statusRenders} node+row renders); 60 unchanged re-renders: ${unchangedMs.toFixed(1)} ms `
      + `(${(unchangedMs / 60).toFixed(2)} ms each, ${unchangedRenders} node+row renders)`,
    );
    expect(unchangedRenders).toBe(0);
  });
});
