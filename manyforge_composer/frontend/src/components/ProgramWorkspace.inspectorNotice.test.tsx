import { act } from 'react';
import { createRoot } from 'react-dom/client';
import { afterEach, describe, expect, it, vi } from 'vitest';

import type { ProgramRuntimeController } from '../hooks/useProgramRuntime';
import type { ProgramWorkspaceController } from '../hooks/useProgramWorkspace';
import type {
  NodeEnvironmentResponse,
  ProgramAuthoringDocument,
  ProgramWorkspaceResponse,
} from '../types/api';
import { reactPropsHost } from '../test/reactPropsHost';
import { ProgramWorkspace } from './ProgramWorkspace';

vi.mock('./ProgramTreeCanvas', () => ({ ProgramTreeCanvas: () => null }));
const propertyEditor = vi.hoisted(() => ({ busy: [] as boolean[] }));
vi.mock('./ProgramPropertyEditor', () => ({
  ProgramPropertyEditor: ({ busy }: { busy: boolean }) => {
    propertyEditor.busy.push(busy);
    return null;
  },
}));

const environment: NodeEnvironmentResponse = {
  environmentDigest: 'sha256:environment',
  implementations: [],
  portableAuthoringAvailable: true,
  executionAvailable: false,
  reasonCodes: [],
  active: null,
};

function workspaceWithDraft(): ProgramWorkspaceResponse {
  const authoring: ProgramAuthoringDocument = {
    api_version: 'manyforge.program.v5',
    program_profile: 'manyforge-cell-v1',
    catalog: { api_version: 'manyforge.node_catalog.v4', content_version: '2.4.0' },
    parameters: [],
    blackboard: { namespaces: [], keys: [] },
    schema_version: 'manyforge.composer_authoring_forest.v2',
    forest: [{
      node_id: 'test.leaf',
      instance_id: 'late_root',
      parameters: {},
      children: [],
    }],
    positions: {},
  };

  return {
    schemaVersion: 'manyforge.composer_program_workspace.v2',
    authoringWorkspace: {
      workspaceEpoch: 'workspace.epoch.1',
      workspaceRevision: 1,
      programDraftId: 'draft-appeared',
      programDraftRevision: 1,
      deploymentDraftId: 'deployment-draft-1',
      deploymentDraftRevision: 1,
    },
    draft: {
      draftId: 'draft-appeared',
      draftRevision: 1,
      programLoaded: true,
      authoring,
      candidateAvailable: true,
      programRevision: null,
      program: null,
      diagnostics: [],
      formulaReferences: { computedKeys: {}, nodes: {} },
    },
    applicability: { applyReady: true, unavailableReason: null },
    saved: { available: false, matchesDraft: false, path: null, programRevision: null },
    applied: { available: false, matchesDraft: null, programRevision: null, unavailableReason: null },
    hasUnsavedChanges: false,
    hasUnappliedChanges: null,
  };
}

function controllerFor(
  workspace: ProgramWorkspaceResponse | null,
  pendingAction: string | null,
  mutationAvailable = true,
  fieldEditsSettling = false,
): ProgramWorkspaceController {
  return {
    state: {
      status: 'ready',
      requestGeneration: 1,
      pendingAction,
      workspace,
      message: null,
      transitionStatus: null,
      error: null,
    },
    mutationAvailable,
    mutationUnavailableReason: mutationAvailable ? null : 'The Draft is not editable here.',
    fieldEditsSettling,
    refresh: vi.fn(),
    mutate: vi.fn().mockResolvedValue(null),
    updateNodePolicies: vi.fn(),
    updateNodePresentation: vi.fn(),
  } as unknown as ProgramWorkspaceController;
}

const runtime = {
  state: { run: null, applied: null },
  cycleState: null,
  active: false,
} as unknown as ProgramRuntimeController;

afterEach(() => vi.unstubAllGlobals());

async function inspectorNotice(pendingAction: string | null, mutationAvailable = true, fieldEditsSettling = false) {
  propertyEditor.busy = [];
  vi.stubGlobal('requestAnimationFrame', () => 1);
  vi.stubGlobal('cancelAnimationFrame', () => undefined);
  vi.stubGlobal('ResizeObserver', class { observe() {} disconnect() {} });
  vi.stubGlobal('MutationObserver', class { observe() {} disconnect() {} });
  const { host, all } = reactPropsHost();
  const inspector = document.createElement('div') as unknown as HTMLElement;
  const root = createRoot(host as unknown as Element);
  await act(() => root.render(
    <ProgramWorkspace
      selectedNodeId="late_root"
      onSelectedNodeIdChange={vi.fn()}
      controller={controllerFor(workspaceWithDraft(), pendingAction, mutationAvailable, fieldEditsSettling)}
      runtime={runtime}
      catalog={{
        status: 'ready',
        data: {
          apiVersion: 'manyforge.node_catalog.v4',
          contentVersion: '2.4.0',
          catalogId: 'notice-test',
          entries: [],
          catalogDigest: 'sha256:catalog',
          environmentDigest: environment.environmentDigest,
        },
      }}
      environment={{ status: 'ready', data: environment }}
      sourceModel={{ status: 'absent', message: 'Not needed for notices.' }}
      inspectorTarget={inspector}
      onRetryCatalog={vi.fn()}
      onRetryEnvironment={vi.fn()}
    />,
  ));
  const classes = (match: string) => all((props) => typeof props.className === 'string'
    && props.className.split(' ').includes(match)).map((props) => props.className as string);
  const result = {
    notices: classes('central-inspector-notice'),
    anchors: classes('program-inspector-overlay-anchor'),
    propertiesBusy: propertyEditor.busy.at(-1),
  };
  await act(() => root.unmount());
  return result;
}

describe('Program inspector read-only notice', () => {
  it('floats an operation in progress over the fields, so a field commit never moves the next field', async () => {
    const { notices, anchors } = await inspectorNotice('tree_draft_update_node_params');
    expect(notices).toHaveLength(1);
    expect(notices[0]).toContain('notice-floating');
    expect(notices[0]).not.toContain('notice-strip');
    expect(anchors).toHaveLength(1);
  });

  it('keeps a lasting read-only reason as a strip', async () => {
    const { notices, anchors } = await inspectorNotice(null, false);
    expect(notices).toHaveLength(1);
    expect(notices[0]).toContain('notice-strip');
    expect(anchors).toHaveLength(0);
  });

  it('keeps the Properties fields editable while only field edits save, so Tab keeps focus', async () => {
    // A disabled field drops the focus Tab just gave it; an enabled one keeps it.
    const saving = await inspectorNotice('mutate', false, true);
    expect(saving.propertiesBusy).toBe(false);
    expect(saving.notices).toHaveLength(0);
    const structural = await inspectorNotice('mutate');
    expect(structural.propertiesBusy).toBe(true);
  });

  it('shows no notice while the inspector is editable', async () => {
    expect((await inspectorNotice(null)).notices).toHaveLength(0);
  });
});
