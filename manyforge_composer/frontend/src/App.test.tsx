import { readFileSync } from 'node:fs';

import { renderToStaticMarkup } from 'react-dom/server';
import { afterEach, describe, expect, it, vi } from 'vitest';

import App from './App';
import { api } from './api/client';
import type { DeploymentWorkspaceResponse, HealthResponse } from './types/api';
import type { CellState, ComponentState } from './types/components';
import { readStyleSource } from './styles/readStyleSource';

const healthProjection = vi.hoisted(() => ({ value: null as HealthResponse | null }));
const cellStateOverride = vi.hoisted(() => ({ value: null as CellState | null }));

const deploymentProjection = vi.hoisted(() => ({ value: null as DeploymentWorkspaceResponse | null }));

vi.mock('./hooks/useDeploymentWorkspace', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./hooks/useDeploymentWorkspace')>();
  return {
    ...actual,
    useDeploymentWorkspace: (...args: Parameters<typeof actual.useDeploymentWorkspace>) => {
      const controller = actual.useDeploymentWorkspace(...args);
      return deploymentProjection.value === null ? controller : { ...controller, workspace: deploymentProjection.value };
    },
  };
});

vi.mock('./hooks/useHeadlessState', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./hooks/useHeadlessState')>();
  return {
    ...actual,
    useCellState: (...args: Parameters<typeof actual.useCellState>) => {
      const state = actual.useCellState(...args);
      return cellStateOverride.value ?? state;
    },
  };
});

vi.mock('./state/structuralResource', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./state/structuralResource')>();
  // `api` is read at render time: importing './api/client' here would wait on
  // this very mock (the client imports structuralResource) and never settle.
  return {
    ...actual,
    useStructuralResource: (...args: Parameters<typeof actual.useStructuralResource>) => {
      const resource = actual.useStructuralResource(...args);
      return args[0] === api.health.get && healthProjection.value !== null
        ? [{ status: 'ready', data: healthProjection.value }, () => 0]
        : resource;
    },
  };
});

afterEach(() => {
  healthProjection.value = null;
  cellStateOverride.value = null;
  deploymentProjection.value = null;
});

it('shows the resolved ROS discovery scope as a read-only badge', () => {
  healthProjection.value = {
    status: 'ready', mode: 'headless_client', components: {},
    runtimeAvailability: null, headless: null, timestamp: 0,
    rosDiscovery: {
      discovery: 'listed_hosts', rmw: 'rmw_zenoh_cpp', domainId: 7, hosts: ['isaac-laptop'],
      interface: 'eth0', peers: ['192.168.10.7', '2001:db8::7'],
      shm: 'off', duplicatesCollapsed: false, peerKits: ['isaac-laptop'],
    },
  };
  const markup = renderToStaticMarkup(<App />);
  expect(markup).toContain('class="ros-discovery-badge"');
  expect(markup).toContain('Zenoh · domain 7 · isaac-laptop on eth0');
  expect(markup).toContain('(192.168.10.7, 2001:db8::7)');
});

it('shows only the Applied Deployment lane in the header', () => {
  expect(renderToStaticMarkup(<App />)).not.toContain('applied-lane-badge');
  deploymentProjection.value = {
    schemaVersion: 'manyforge.composer_deployment_workspace.v2',
    authoringWorkspace: {
      workspaceEpoch: 'workspace.1', workspaceRevision: 1,
      programDraftId: 'program.1', programDraftRevision: 1,
      deploymentDraftId: 'deployment.1', deploymentDraftRevision: 1,
    },
    applyCommands: { inProgress: null, ended: [] },
    draft: {
      id: 'deployment.1', revision: 1, deploymentRevision: null, graphRevision: null, differsFromSaved: true,
      document: { api_version: 'manyforge.deployment_intent.v4', components: [{ component_id: 'lite6', lane: 'real' }] },
    },
    saved: { path: null, deploymentRevision: null, differsFromApplied: null },
    managerApplied: { activationOrder: null, deploymentRevision: `sha256:${'a'.repeat(64)}`, scenarioId: 'cell', lanes: ['mock'] },
    laneReadiness: { real: [] },
    runAdmission: { ready: false, reason: 'Deployment Draft differs from Manager Applied' },
    binding: null, scenarioCandidates: [], savedScenarioCandidates: [], unavailableReasons: [],
  };
  expect(renderToStaticMarkup(<App />)).toContain('aria-label="Applied lane: Mock"');
  deploymentProjection.value.managerApplied.lanes = ['mock', 'isaac'];
  expect(renderToStaticMarkup(<App />)).toContain('aria-label="Applied lane: Mixed"');
});

describe('Composer shell continuity', () => {
  it('shows a refused startup project in the warning rail until it is cleared', async () => {
    const health: HealthResponse = {
      status: 'ok', mode: 'headless_client', components: {},
      runtimeAvailability: null, headless: null, timestamp: 1,
    };
    // Resolve the existing lazy viewport so its real runtime overlay is rendered.
    healthProjection.value = health;
    renderToStaticMarkup(<App />);
    await import('./components/StructuralViewer');
    await Promise.resolve();
    const message = 'A Scenario is still applied. Start a New Scenario, then Load. Startup project: /p/cell.scenario';
    healthProjection.value = { ...health, startupScenarioNotice: {
      path: '/p/cell.scenario', code: 'scenario_new_required', reason: null,
    } };
    const markup = renderToStaticMarkup(<App />);
    expect(markup).toContain('Startup project was not opened.');
    expect(markup).toContain(message);
    expect(markup).toContain('workbench-notice-row severity-warning');
    // The refreshed health after a successful Load no longer has it.
    healthProjection.value = { ...health, startupScenarioNotice: null };
    expect(renderToStaticMarkup(<App />)).not.toContain('Startup project was not opened.');
    // A restarted backend reports a new refusal: nothing earlier hides it.
    healthProjection.value = { ...health, startupScenarioNotice: {
      path: '/p/cell.scenario', code: 'scenario_new_required', reason: null,
    } };
    expect(renderToStaticMarkup(<App />)).toContain(message);
  });

  it('renders one compact application spine without duplicate authority surfaces', () => {
    const started = performance.now();
    const markup = renderToStaticMarkup(<App />);
    const elapsedMs = performance.now() - started;

    const workspace = markup.indexOf('aria-label="Program authoring workspace"');
    const commands = markup.indexOf('aria-label="3D viewer and live controls"');
    const viewer = markup.indexOf('id="viewer-title"');

    expect(markup).toContain('aria-label="ManyForge Composer"');
    expect(markup).toContain('aria-label="ManyForge sections"');
    expect(markup).toContain('>Program</button>');
    expect(markup).toContain('>Scene</button>');
    // Components sits with Program, Scene and Deployment, before Deployment.
    expect(markup).toContain('data-workspace="components"');
    expect(markup.indexOf('data-workspace="scene"')).toBeLessThan(markup.indexOf('data-workspace="components"'));
    expect(markup.indexOf('data-workspace="components"')).toBeLessThan(markup.indexOf('data-workspace="deployment"'));
    expect(markup).toContain('data-workspace="deployment"');
    expect(markup).toContain('data-backend-connected="false"');
    expect(markup).toContain('Live status feed unavailable');
    expect(markup).toContain('>Deployment</span>');
    expect(markup).toContain('aria-label="Program document controls"');
    expect(markup).toContain('deployment-status-button readiness-waiting');
    expect(workspace).toBeGreaterThan(0);
    expect(commands).toBeGreaterThan(workspace);
    expect(viewer).toBeGreaterThan(commands);
    expect(markup).not.toContain('id="program-runtime-title"');
    expect(markup).toContain('Runtime / history');
    expect(markup).toContain('>AI</button>');
    expect(markup).not.toContain('class="live-controls-scroll"');
    expect(markup).not.toContain('Catalog and artifact library');
    expect(markup).not.toContain('Artifacts · Program / Deployment');
    expect(markup).not.toContain('Headless runtime truth is connected');
    expect(markup).not.toContain('class="app-footer"');
    expect(markup.match(/data-workspace="deployment"/g)).toHaveLength(1);
    expect(markup).not.toContain('runtime-status-overlay');
    expect(markup.match(/role="separator"/g)).toHaveLength(3);
    expect(elapsedMs).toBeLessThan(2000);
  });

  it('tints the Components tab by the worst active component, with Deployment\'s classes', () => {
    const state = (component_id: string, lifecycle: ComponentState['lifecycle'], values: Partial<ComponentState> = {}): ComponentState => ({
      component_id, lifecycle, activity: 'idle', streams: [], capabilities: [], observed_at_ns: 1, ...values,
    });
    const cell = (components: ComponentState[], latched = false): CellState => ({
      components,
      latch: latched ? { latched: true, causes: [{ component_id: 'lite6_robot', kind: 'fault' }] } : { latched: false, causes: [] },
      io: null,
      readiness: null,
    });
    const healthy = [
      state('lite6', 'prepared'),
      state('lite6_robot', 'enabled', { owner_id: 'lite6', role: 'arm' }),
      state('plc_io', 'enabled'),
    ];
    expect(renderToStaticMarkup(<App />)).toContain('class="components-status-button readiness-waiting"');
    cellStateOverride.value = cell(healthy);
    let markup = renderToStaticMarkup(<App />);
    expect(markup).toContain('class="components-status-button readiness-ready"');
    expect(markup).toContain('title="All active components ready"');
    expect(markup).toContain('aria-label="Components · All active components ready"');
    expect(markup).toContain('>Components</button>');
    cellStateOverride.value = cell([...healthy.slice(0, 2), state('plc_io', 'prepared')]);
    markup = renderToStaticMarkup(<App />);
    expect(markup).toContain('class="components-status-button readiness-degraded"');
    expect(markup).toContain('title="plc_io: Prepared"');
    cellStateOverride.value = cell([healthy[0]!, state('lite6_robot', 'fault', {
      owner_id: 'lite6',
      fault: { code: 'fault_stream_stale', clearable: true, operator_action: 'recover', since_ns: 1 },
    }), healthy[2]!], true);
    markup = renderToStaticMarkup(<App />);
    expect(markup).toContain('class="components-status-button readiness-fault"');
    expect(markup).toContain('title="lite6_robot: Fault · Device stopped reporting"');
    // One palette: the Components tab takes Deployment's tints, no colours of its own.
    const shell = readStyleSource();
    for (const readiness of ['ready', 'degraded', 'fault', 'waiting']) {
      expect(shell).toContain(`.workspace-switcher .deployment-status-button.readiness-${readiness},\n.workspace-switcher .components-status-button.readiness-${readiness} {`);
    }
  });

  it('titles a latch on an open control connection apart from a connection fault', () => {
    const source = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    const notice = source.slice(source.indexOf('const controlNotices'), source.indexOf("id: 'control.state'"));
    // Both keep the latch or fault sentence as the body and offer Reconnect.
    expect(notice).toMatch(/title: headlessState\.commandLatch\s*\? 'Control commands unavailable' : 'Control connection unavailable',\s*message: headlessState\.transportError,\s*actions: \[\{\s*id: 'reconnect',/);
  });

  it('keeps the canvas fixed and gives scrolling to bounded side surfaces', () => {
    const markup = renderToStaticMarkup(<App />);
    const css = readStyleSource();
    const source = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    const workspaceSource = readFileSync(
      new URL('./components/ProgramWorkspace.tsx', import.meta.url),
      'utf8',
    );
    const sceneSource = readFileSync(
      new URL('./components/SceneAuthoringWorkspace.tsx', import.meta.url),
      'utf8',
    );
    const treeSource = readFileSync(
      new URL('./components/ProgramTreeCanvas.tsx', import.meta.url),
      'utf8',
    );
    const dividerSource = readFileSync(
      new URL('./components/PaneDivider.tsx', import.meta.url),
      'utf8',
    );
    const overlaySource = readFileSync(
      new URL('./components/OverlayPanel.tsx', import.meta.url),
      'utf8',
    );

    expect(markup).not.toContain('aria-label="Collapse viewer and operations pane"');
    expect(markup).not.toContain('aria-label="Expand Operations pane"');
    expect(markup).toContain('aria-label="Resize central inspector (viewer side) pane"');
    expect(markup).toContain('aria-label="Resize central inspector pane"');
    expect(markup).toContain('aria-label="Resize Program tools pane"');
    expect(markup).toContain('aria-label="Collapse node palette"');
    expect(workspaceSource).toContain('Minimize Program inspector');
    expect(workspaceSource).toContain('Maximize Program inspector');
    expect(workspaceSource).toContain('<header className="central-inspector-header">');
    expect(workspaceSource).not.toContain('program-inspector-tabs');
    expect(source).toContain('viewer-inspector-slot');
    expect(source).not.toContain('central-inspector-slot viewer-slot');
    expect(source).toContain('setViewerInspectorMinimized(!alreadyMaximized)');
    expect(source).toContain('setProgramInspectorMinimized(!alreadyMaximized)');
    expect(source).toContain('axis="y"');
    expect(source).toContain('className="central-inspector-divider"');
    expect(css).toContain('.program-inspector-scroll');
    expect(css).toContain('.program-palette-list');
    expect(css).toContain('.program-tree-react-flow');
    expect(css).toMatch(/\.program-tree-react-flow\s*\{[\s\S]*?height: 100%;[\s\S]*?min-height: 0;/);
    expect(css).toMatch(/\.program-inspector-scroll\s*\{[\s\S]*?overflow-y: auto;/);
    expect(css).toContain('.workbench-inspector');
    expect(css).toContain('.central-inspector-slot');
    // The inspector stays centered: editor and viewer share the rest equally.
    expect(source).toContain('scale={2}');
    expect(css).toMatch(/minmax\(0, var\(--inspector-width\)\)\s*0\.45rem\s*minmax\(0, 1fr\)/);
    expect(css).toMatch(/\.viewer-transport\s*\{[\s\S]*?display: grid;/);
    expect(css).toMatch(
      /\.viewer-transport\s*\{[\s\S]*?width: min\(58rem, calc\(100% - 2 \* 0\.45rem\)\);/,
    );
    expect(css).toMatch(/\.transport-control-layout\s*\{[\s\S]*?justify-content: space-between;/);
    expect(css).toContain('--inspector-control-height: 1.9rem');
    expect(css).toContain('.central-inspector-header > strong');
    expect(css).toContain("input:not([type='checkbox']):not([type='range'])");
    expect(source).toContain('<PaneDivider');
    expect(dividerSource).toContain('role="separator"');
    expect(dividerSource).toContain('setPointerCapture');
    expect(dividerSource).toContain("axis === 'x' ? 'ArrowLeft' : 'ArrowUp'");
    expect(dividerSource).toContain("axis === 'x' ? 'ArrowRight' : 'ArrowDown'");
    expect(dividerSource).toContain("'ArrowUp'");
    expect(dividerSource).toContain("'ArrowDown'");
    expect(dividerSource).toContain("event.key === 'Home'");
    expect(dividerSource).toContain("event.key === 'End'");
    expect(overlaySource).toContain("event.key !== 'Escape'");
    expect(overlaySource).toContain('returnFocusRef?.current?.focus()');
    expect(overlaySource).toMatch(/event\.preventDefault\(\);\s*close\(\);/);
    expect(treeSource).toContain('<ProgramNoticeRail');
    expect(workspaceSource).toContain('PROGRAM_INFO_NOTICE_TIMEOUT_MS = 4_000');
    expect(workspaceSource).toContain('onDismissAllNotices={dismissAllNotices}');
    expect(source.match(/<SceneAuthoringWorkspace/g)).toHaveLength(1);
    expect(source.match(/useHeadlessStateSource\(headlessEnabled\)/g)).toHaveLength(1);
    expect(source).toContain('runtimeEnabled={connectedProjection}');
    expect(source).not.toContain('runtimeEnabled={headlessEnabled}');
    expect(sceneSource.match(/<StructuralViewer/g)).toHaveLength(1);
    expect(sceneSource).toContain('createPortal(editorSurface, editorTarget)');
    expect(workspaceSource).toContain("'params'");
    expect(workspaceSource).toContain('<ProgramDeclarationsNavigator');
    expect(workspaceSource).toContain('<ProgramDeclarationsEditor');
    expect(source).not.toContain('<CatalogPanel');
    expect(source).not.toContain('<ArtifactBrowser');
    expect(source).not.toContain('<UnavailableBanner');
    expect(source).not.toContain('type="range"');
  });

  it('shows a submission outcome in the notice rail, never as an extra header slot', () => {
    const appSource = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    const header = appSource.slice(
      appSource.indexOf('<header className="app-header">'),
      appSource.indexOf('</header>'),
    );
    // The header grid has four fixed slots; a fifth child wraps and hides
    // the document actions.
    expect(header).not.toContain('Submission');
    expect(appSource).toContain("title: 'Submission unconfirmed'");
    expect(appSource).toContain("title: 'Submission verified'");
    expect(appSource).toContain('...submissionNotices,');
    // A verified outcome is brief Activity, like other results: no action.
    expect(appSource).toContain("id: 'authoring.submission.verified'");
    expect(appSource).not.toContain('dismissRecheckMessage');
  });

  it('counts warnings apart from errors, never auto-opens for them, and clears them at Reset and Close', () => {
    const appSource = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    expect(appSource).toContain('<span className="global-attention-count warning" title="Warnings">');
    expect(appSource).toContain('{warningNotices.length}');
    const autoOpen = appSource.slice(
      appSource.indexOf('const runtimeAttentionItems'),
      appSource.indexOf('const openRuntimeAttention'),
    );
    expect(autoOpen).toContain('errorConditions.map');
    expect(autoOpen).toContain('errorAlarms(headlessSnapshot?.alarms)');
    expect(autoOpen).not.toMatch(/clientErrors|warning/i);
    expect(appSource).toContain('if (resetReachedIdle(previous, cycleStateNow)) setWarningClearEpoch(');
    expect(appSource).toContain("if (kind === 'new') setWarningClearEpoch(");
    // The red row holds only conditions and error alarms.
    expect(appSource).not.toContain('clientErrors={clientErrors}');
  });

  it('opens global rules on Deployment Cell settings, where the rules section mounts and reveals itself', () => {
    const appSource = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    const editorSource = readFileSync(new URL('./components/DeploymentFocusedEditor.tsx', import.meta.url), 'utf8');
    const handler = appSource.slice(
      appSource.indexOf('useEffect(() => onOpenGlobalRulesRequest('),
      appSource.indexOf('[openDeploymentTab, programInvalidEdit]);'),
    );
    expect(handler).toContain("else openDeploymentTab('cell');");
    // Refused, like the Deployment button, while a Program field edit is invalid.
    expect(handler).toContain('if (programInvalidEdit) takeOpenGlobalRulesRequest();');
    expect(handler).not.toContain("setActiveWorkspace('deployment')");
    // The rules mount only on Cell settings and take the pending request when they mount.
    expect(editorSource).toMatch(/\{intent && cell && \(\s*<GlobalInterruptRulesSection/);
    expect(editorSource).toMatch(/if \(!takeOpenGlobalRulesRequest\(\) \|\| section\.current === null\) return;\s*section\.current\.open = true;/);
  });

  it('classifies robot-control errors by type and hides a failed Apply notice only when nothing is held', () => {
    const appSource = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    // Item 19 extended: no message-text classification of what reaches the warning row.
    expect(appSource).toContain('robotControl.state.errorLocal || robotPreviewRefusal !== null');
    expect(appSource).toContain('manualPreviewRefusalNotice(robotControl.state)');
    expect(appSource).not.toMatch(/state\.error\.startsWith\(/);
    // Item 21: hidden only on positive evidence (pre-fence refusal, or no failed Apply).
    const notices = appSource.slice(
      appSource.indexOf('const activationNotices = useMemo'),
      appSource.indexOf('const activationCompleted = useBriefNotice'),
    );
    expect(notices).toContain('if (dismissedActivationNotice === id) return [];');
    expect(notices).toContain('outcomeUnknown: applyAcknowledgementOutcomeUnknown,');
    expect(notices).toContain('dismiss: () => setDismissedActivationNotice(id),');
    const handler = appSource.slice(
      appSource.indexOf('const acknowledgeFailedApply = useCallback'),
      appSource.indexOf('const acknowledgingApply ='),
    );
    expect(handler).toContain('await acknowledgeFailure();');
    expect(handler).toMatch(/if \(result\.noFailedApply\) \{\s*setDismissedActivationNotice\(`activation\.\$\{acknowledgementKey\}`\);/);
  });

  it('keeps document, deployment, status, and artifact workflows in their owned locations', () => {
    const appSource = readFileSync(new URL('./App.tsx', import.meta.url), 'utf8');
    const controlsSource = readFileSync(
      new URL('./components/ScenarioActionControls.tsx', import.meta.url),
      'utf8',
    );

    // One header component type for every tab: switching tabs never remounts
    // the Scenario actions or an Apply/Revert confirmation in progress.
    expect(appSource).toContain('<DocumentControls');
    expect(appSource).not.toContain('<ProgramDocumentControls');
    expect(appSource).not.toContain('<DeploymentDocumentControls');
    expect(appSource).toContain('<DeploymentCompositionPanel');
    expect(appSource).toContain('<ComponentsWorkspace');
    // One component catalog for both; Components edits the Deployment Draft, so its header is Deployment's.
    expect(appSource.match(/useComponentCatalog\(/g)).toHaveLength(1);
    expect(appSource).toContain("activeWorkspace === 'deployment' || activeWorkspace === 'components'");
    // Robot Control stays in the viewer: a Components page only opens it.
    expect(appSource).toContain("requestOpenSettings('robot')");
    expect(appSource).toContain('viewerModelRefreshKey(headlessSnapshot)');
    expect(appSource).toMatch(
      /refreshViewerModelsOnManagerChange\([\s\S]*?retrySourceModel,\s*retryManifest,/,
    );
    expect(appSource).toMatch(
      /refreshOnManagerActivationSettled\([\s\S]*?managerActivationSettlementKey\(headlessSnapshot\),\s*\[retryCatalogTracked, refreshDeploymentWorkspace\],/,
    );
    expect(appSource.match(/retryableWhen: isTransientManagerReadinessError/g)).toHaveLength(2);
    expect(appSource).toContain('retryCatalogTracked');
    expect(appSource).toContain('retryNodeEnvironmentTracked');
    expect(appSource).toContain('managerReadinessTransientRetryKey(headlessSnapshot, {');
    expect(appSource).toContain('refreshTransientResourcesOnManagerReadiness(');
    expect(appSource).toContain("catalog.status === 'error' && catalog.retryable === true");
    expect(appSource).toContain("nodeEnvironment.status === 'error' && nodeEnvironment.retryable === true");
    expect(appSource).toContain('runtimeStatusPresentation({');
    expect(appSource).toContain('className={`deployment-status-button readiness-');
    expect(appSource).not.toContain('<RuntimeStatusOverlay');
    expect(appSource).toContain('error: headlessState.error');
    expect(appSource).not.toContain("source: 'composer.headless_projection'");
    expect(appSource).toContain('expanded={runtimePanelExpanded}');
    expect(appSource).toMatch(
      /const openRuntimeAttention[\s\S]*if \(globalPanel !== 'runtime'\)[\s\S]*setRuntimePanelExpanded\(false\)[\s\S]*setGlobalPanel\('runtime'\)/,
    );
    expect(appSource).not.toContain('panelClassName="runtime-observability-overlay"');
    expect(controlsSource).not.toContain('<ArtifactBrowser');
    expect(appSource).toContain('<ScenarioDocumentCommands');
    expect(controlsSource).toContain('Its Deployment will not change.');
    expect(controlsSource).not.toContain('Update Draft');
  });
});
