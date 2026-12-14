import { Profiler, act, useLayoutEffect } from 'react';
import { afterEach, expect, it, vi } from 'vitest';

import type {
  AppliedProgramSelection,
  ProgramRuntimeControlProjection,
  ProgramWorkspaceResponse,
} from '../types/api';
import type { ComposerHeadlessState } from '../types/headless';
import { heldRun } from '../testFixtures/heldRun';
import { useProgramRuntime, type ProgramRuntimeController } from './useProgramRuntime';
import type { HeadlessStateSource } from './useHeadlessState';

// Commit counts of the root that holds useProgramRuntime (App in the product):
// every commit there renders the whole tree below it.

const apiMock = vi.hoisted(() => ({
  programs: { currentScenario: vi.fn(), applied: vi.fn() },
  execution: { runtimeScaleControl: vi.fn() },
}));
vi.mock('../api/client', async (original) => ({
  ...await original<typeof import('../api/client')>(), api: apiMock,
}));

function domHost() {
  const document: Record<string, unknown> = { nodeType: 9, activeElement: null,
    addEventListener: () => undefined, removeEventListener: () => undefined };
  const node = (tag: string): Record<string, unknown> => ({
    nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
    namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document,
    style: {}, addEventListener: () => undefined, removeEventListener: () => undefined,
    appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
    setAttribute: () => undefined, removeAttribute: () => undefined,
  });
  document.createElement = node;
  document.documentElement = node('html');
  const window = { document, location: { href: 'http://composer.test/' },
    HTMLIFrameElement: class {}, setTimeout, clearTimeout };
  document.defaultView = window;
  vi.stubGlobal('document', document); vi.stubGlobal('window', window);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  return node('div') as unknown as Element;
}

const run = heldRun();
function controls(groupState: string, runRevision = run.runRevision): ProgramRuntimeControlProjection {
  return {
    schemaVersion: 'manyforge.program_runtime_control_projection.v11',
    ownerId: 'program-runner.development-workbench',
    programRunId: run.capture.programRunId,
    runRevision,
    runtimeControls: { runtimeControlRevision: 1 } as never,
    recoveryOffer: null,
    recoveryHolds: [],
    operatorQuestions: [],
    executionSelections: {
      holdRevision: 7,
      motionHeld: groupState === 'held',
      groups: [{
        groupId: 'all', nodeCount: 1, heldNodeCount: groupState === 'held' ? 1 : 0, state: groupState,
        stopAllowed: true, startAllowed: true, startUnavailableReason: null,
        resumeAllowed: true, resumeUnavailableReason: null,
        runtimeScaleSelector: null, runtimeScaleUnavailableReason: null,
        resourceIds: [], stoppedBy: null, stoppedByNodeInstanceId: null,
      }],
    },
  } as unknown as ProgramRuntimeControlProjection;
}

function idleSnapshot(): ComposerHeadlessState {
  const authoringWorkspace = { workspaceEpoch: 'workspace.1', workspaceRevision: 1,
    programDraftId: 'draft.1', programDraftRevision: 1,
    deploymentDraftId: 'deployment.1', deploymentDraftRevision: 1 };
  return { applicationStartId: '3f9a000000000001', authoringWorkspace,
    authoringAdmission: { authoringAllowed: true, admissionGeneration: 7 },
    heldRunDraftEditAllowed: false,
    componentOverview: { basis: { appliedProgramGeneration: 1 } },
    runtime: { activeConfiguration: { retainedBundleId: 'bundle', graphRevision: 'graph' },
      sections: { manager: { sourceOwnerId: 'manager.1', payload: { active: {
        retained_bundle_id: 'bundle', graph_revision: 'graph' } } } } },
    executionControlStatus: null,
    programCycle: { cycleGeneration: 1,
      state: 'idle_after_reset', programRunId: null, cycleClaimGeneration: null,
      terminalOrSettlementReference: null, runRevision: null, nodeStatusRevision: null,
      runtimeControlRevision: null, executionControlRevision: 1,
      causalRequestKey: null, causalDisplay: null,
      currentCommandKind: null, runnerCommands: { inProgress: null, ended: [] }, failureReleases: [],
      failure: null, resetPhase: null, resetOptions: null,
      resetRobotPosition: { available: false, reason: 'unsupported' },
      run: null, runtimeControls: null,
      allowedCommands: [{ commandKind: 'program_run', allowed: true,
        disabledReason: null, semanticTarget: {} }] } } as unknown as ComposerHeadlessState;
}

/** The cycle of a running run at `revision`, its one group in `groupState`. */
function runningCycle(
  snapshot: ComposerHeadlessState,
  revision: number,
  groupState: string,
): ComposerHeadlessState['programCycle'] {
  const current = { ...run, state: 'running' as const, runRevision: revision, nodeStatusRevision: revision };
  return {
    ...snapshot.programCycle,
    state: 'running',
    programRunId: run.capture.programRunId,
    cycleClaimGeneration: 4,
    runRevision: revision,
    nodeStatusRevision: revision,
    runtimeControlRevision: 1,
    run: current,
    runtimeControls: controls(groupState, revision),
  } as ComposerHeadlessState['programCycle'];
}

let cleanup: (() => Promise<void>) | null = null;
afterEach(async () => { await cleanup?.(); cleanup = null; vi.unstubAllGlobals(); });

async function mount() {
  apiMock.programs.currentScenario.mockResolvedValue({ ready: false,
    unavailableReasons: ['scenario_not_ready'], currentScenario: null });
  apiMock.programs.applied.mockResolvedValue({ scenarioId: 'scenario', sourceDocumentDigest: 'source',
    programRevision: 'program.revision', retainedBundleId: 'bundle', graphRevision: 'graph',
    recordDigest: 'record.1', sourceGeneration: 1 } as AppliedProgramSelection);
  const workspace = { authoringWorkspace: idleSnapshot().authoringWorkspace,
    draft: { draftId: 'draft.1', draftRevision: 1, programLoaded: true,
      programRevision: 'program.revision' } } as unknown as ProgramWorkspaceResponse;
  const source = { sendExecutionCommand: vi.fn() } as unknown as HeadlessStateSource;
  const host = domHost();
  let snapshot = idleSnapshot();
  let runtime!: ProgramRuntimeController;
  let commits = 0;
  function Harness({ value }: { value: ComposerHeadlessState }) {
    const controller = useProgramRuntime(true, value, workspace, source);
    useLayoutEffect(() => { runtime = controller; }, [controller]);
    return null;
  }
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(host);
  const render = async () => {
    await act(async () => {
      root.render(
        <Profiler id="app" onRender={() => { commits += 1; }}>
          <Harness value={snapshot} />
        </Profiler>,
      );
    });
  };
  await render();
  cleanup = async () => { await act(async () => { root.unmount(); }); };
  return {
    get runtime() { return runtime; },
    /** Publishes `next` and returns the commits it took. */
    publish: async (next: ComposerHeadlessState) => {
      const before = commits;
      snapshot = next;
      await render();
      return commits - before;
    },
    get snapshot() { return snapshot; },
  };
}

it('commits once per Program cycle publication', async () => {
  const test = await mount();
  expect(test.runtime.state.loading).toBe(false);

  // A run appears: its velocity row is created after commit (one more).
  const first = test.snapshot;
  expect(await test.publish({ ...first, programCycle: runningCycle(first, 5, 'running') })).toBe(2);
  expect(test.runtime.state.run?.runRevision).toBe(5);
  // Ordinary tree ticks: one commit each.
  for (const revision of [6, 7]) {
    const current = test.snapshot;
    expect(await test.publish({ ...current, programCycle: runningCycle(current, revision, 'running') }))
      .toBe(1);
    expect(test.runtime.state.run?.runRevision).toBe(revision);
  }

  // A group changes state: the velocity rows are re-read, and their unchanged
  // values add no commit.
  const scales = test.runtime.groupRuntimeScales;
  const current = test.snapshot;
  expect(await test.publish({ ...current, programCycle: runningCycle(current, 8, 'held') })).toBe(1);
  expect(test.runtime.state.controls?.executionSelections.groups[0].state).toBe('held');
  expect(test.runtime.groupRuntimeScales).toBe(scales);
});

it('keeps the controller across a publication that leaves the Program cycle unchanged', async () => {
  const test = await mount();
  const first = test.snapshot;
  await test.publish({ ...first, programCycle: runningCycle(first, 5, 'running') });
  const controller = test.runtime;

  // Another shell section changes; the Program cycle object is the same.
  const current = test.snapshot;
  const commits = await test.publish({ ...current, heldRunDraftEditAllowed: true });
  expect(commits).toBe(1);
  expect(test.runtime).toBe(controller);
  expect(test.runtime.runnerAllows('program_run')).toBe(true);
});
