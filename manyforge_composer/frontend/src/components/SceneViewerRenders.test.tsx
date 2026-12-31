import { act, useLayoutEffect, useMemo, useState } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import type { HeadlessStateResult, HeadlessStateSource } from '../hooks/useHeadlessState';
import type { ProgramRuntimeController } from '../hooks/useProgramRuntime';
import type { ProgramWorkspaceController } from '../hooks/useProgramWorkspace';
import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import type { RobotControlController } from '../hooks/useRobotControl';
import { initialRobotControlState } from '../state/robotControl';
import type { ComposerHeadlessState } from '../types/headless';

// Render counts of the 3D viewer below the Scene workspace. The viewer is
// replaced by a counter; the workspace and its memoized viewer bridge are real.
const counts = vi.hoisted(() => ({ viewer: 0 }));
vi.mock('./StructuralViewer', () => ({
  StructuralViewer: () => {
    counts.viewer += 1;
    return null;
  },
}));

import { SceneAuthoringWorkspace } from './SceneAuthoringWorkspace';

afterEach(() => vi.unstubAllGlobals());

function domHost() {
  const document: Record<string, unknown> = { nodeType: 9, activeElement: null,
    visibilityState: 'visible',
    addEventListener: () => undefined, removeEventListener: () => undefined };
  const node = (tag: string): Record<string, unknown> => ({
    nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
    namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document,
    style: { setProperty: () => undefined },
    addEventListener: () => undefined, removeEventListener: () => undefined,
    appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
    setAttribute: () => undefined, removeAttribute: () => undefined,
  });
  document.createElement = node;
  document.createTextNode = (text: string) => ({ nodeType: 3, nodeValue: text, ownerDocument: document });
  document.documentElement = node('html');
  const window = { document, HTMLIFrameElement: class {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    requestAnimationFrame: () => 0, cancelAnimationFrame: () => undefined,
    setTimeout, clearTimeout };
  document.defaultView = window;
  vi.stubGlobal('document', document); vi.stubGlobal('window', window);
  vi.stubGlobal('requestAnimationFrame', window.requestAnimationFrame);
  vi.stubGlobal('cancelAnimationFrame', window.cancelAnimationFrame);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  return node('div') as unknown as Element;
}

function shellSnapshot(): ComposerHeadlessState {
  return { applicationStartId: '3f9a000000000001',
    authoringAdmission: { authoringAllowed: true, admissionGeneration: 7 },
    heldRunDraftEditAllowed: false,
    snapshotSequence: 1,
    runtime: { activeConfiguration: { retainedBundleId: 'bundle', graphRevision: 'graph' },
      sections: { manager: { sourceOwnerId: 'manager.1', payload: null } } },
    executionControlStatus: null,
    programCycle: { cycleGeneration: 1, state: 'idle_after_reset', programRunId: null,
      run: null, runtimeControls: null, allowedCommands: [],
      runnerCommands: { inProgress: null, ended: [] } } } as unknown as ComposerHeadlessState;
}

function result(snapshot: ComposerHeadlessState): HeadlessStateResult {
  return { snapshot, error: null, transportStatus: 'connected', transportError: null,
    commandLatch: false, semanticStatus: 'current', semanticReason: null, reconnect: () => undefined };
}

/** A control source whose shell publishes on `publish`; every other member is a stable no-op. */
function controlSource() {
  const listeners = new Set<() => void>();
  let shell = result(shellSnapshot());
  const viewer = result(shell.snapshot!);
  const transport = { status: 'idle' };
  const known: Record<string, unknown> = {
    subscribeShell: (listener: () => void) => {
      listeners.add(listener);
      return () => listeners.delete(listener);
    },
    getShellSnapshot: () => shell,
    getViewerSnapshot: () => viewer,
    getExecutionObservationTransportStatus: () => transport,
    getLatestExecutionObservation: () => null,
    getPresentedRuntimeFrame: () => null,
  };
  const made = new Map<PropertyKey, unknown>();
  const source = new Proxy(known, {
    get: (target, name) => {
      if (name in target) return target[name as string];
      if (!made.has(name)) {
        made.set(name, String(name).startsWith('subscribe')
          ? () => () => undefined
          : () => undefined);
      }
      return made.get(name);
    },
  }) as unknown as HeadlessStateSource;
  return {
    source,
    publish: (change: (snapshot: ComposerHeadlessState) => ComposerHeadlessState) => {
      shell = result(change(shell.snapshot!));
      for (const listener of listeners) listener();
    },
  };
}

const programController = {
  state: { workspace: null, status: 'ready', pendingAction: null, transitionStatus: null },
  mutationAvailable: false,
  mutationUnavailableReason: 'Not editable in this test.',
  mutate: vi.fn(async () => null),
} as unknown as ProgramWorkspaceController;
const deploymentController = {} as DeploymentWorkspaceController;
const programRuntime = {
  cycleState: 'idle_after_reset',
  state: { applied: null, run: null },
} as unknown as ProgramRuntimeController;
const robotControl = {
  state: initialRobotControlState,
  selectedStatus: null,
  manualPanelVisible: false,
  manualControlAllowed: false,
  authoringPending: false,
  currentStatus: null,
  controlSource: null,
  beginPoseDrag: () => false,
  finishPoseDrag: () => undefined,
} as unknown as RobotControlController;
const loading = { status: 'loading' } as const;
const noop = () => undefined;

it('renders the viewer again only when what it shows changes', async () => {
  const host = domHost();
  const control = controlSource();
  let rerenderParent!: () => void;
  let setRuntimeEnabled!: (enabled: boolean) => void;
  function Parent() {
    const [, setTick] = useState(0);
    const [runtimeEnabled, setEnabled] = useState(true);
    useLayoutEffect(() => {
      rerenderParent = () => setTick((tick) => tick + 1);
      setRuntimeEnabled = setEnabled;
    }, []);
    // App memoizes the overlay element it passes down.
    const overlay = useMemo(() => <div className="overlay" />, []);
    return (
      <SceneAuthoringWorkspace
        editorTarget={null}
        environment={loading}
        headlessStateSource={control.source}
        manifest={loading}
        onRetryManifest={noop}
        onRetrySourceModel={noop}
        programController={programController}
        deploymentController={deploymentController}
        programRuntime={programRuntime}
        robotControl={robotControl}
        runtimeEnabled={runtimeEnabled}
        sourceModel={loading}
        viewerActive
        runtimeOverlay={overlay}
      />
    );
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host);
  try {
    await act(async () => { root.render(<Parent />); });
    // The viewer is loaded lazily.
    await act(async () => { await import('./StructuralViewer'); });
    await act(async () => { await Promise.resolve(); });
    expect(counts.viewer).toBeGreaterThan(0);

    // An App render that changes nothing the Scene workspace receives.
    let before = counts.viewer;
    await act(async () => { rerenderParent(); });
    await act(async () => { rerenderParent(); });
    expect(counts.viewer - before).toBe(0);

    // A shell publication that leaves the Program cycle and runtime unchanged.
    before = counts.viewer;
    await act(async () => { control.publish((snapshot) => ({ ...snapshot, snapshotSequence: 2 })); });
    await act(async () => { control.publish((snapshot) => ({ ...snapshot, snapshotSequence: 3 })); });
    expect(counts.viewer - before).toBe(0);

    // What the viewer shows changes: it renders.
    before = counts.viewer;
    await act(async () => { setRuntimeEnabled(false); });
    expect(counts.viewer - before).toBe(1);
  } finally {
    await act(async () => { root.unmount(); });
  }
});
