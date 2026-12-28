import { readFileSync } from 'node:fs';
import type { ReactElement } from 'react';
import { flushSync } from 'react-dom';
import { renderToStaticMarkup } from 'react-dom/server';
import { afterEach, describe, expect, it, vi } from 'vitest';

import {
  ASSISTANT_TURN_IN_PROGRESS, PROGRAM_COMMAND_REASON, programPendingAfterProjection,
  type ProgramRuntimeController,
} from '../hooks/useProgramRuntime';
import { useProgramRunKeyValues } from '../hooks/useProgramRunKeyValues';
import type { RobotControlController } from '../hooks/useRobotControl';
import type {
  ProgramBindingDocument,
  ProgramRunStatus,
  ProgramRunKeyValues,
  MotionFailedAuditEvent,
  TakeoverFallbackAuditEvent,
  CycleRecoveryOffer,
  ProgramOperatorQuestion,
  ProgramRunStateName,
  RosDiscoveryStatus,
  RuntimeControlAuditEvent,
} from '../types/api';
import type {
  RuntimeScaleControlSelector,
  RuntimeScaleControlStatus,
} from '../types/robotControl';
import { statusFixture } from '../testFixtures/robotControl';
import { executionGroupScopes } from '../state/programExecutionGroups';
import {
  deriveTransportGuidance,
  MotionControlSettings,
  ProgramKeysPanel,
  ProgramRuntimePanel,
  ProgramTransportControls,
  takeoverFallbackText,
  ioSourceAuditText,
  ioSourceUnavailableNodes,
  simulationHeldNodes,
  simulationRefusalAuditText,
  programOperatorAuditText,
  recoveryClassLabel,
  RESET_STORED_VALUES_NOTE,
  resetKeptMessage,
  runKeyValueText,
  selectManualRecoveryTarget,
} from './ProgramRuntimePanel';
import { readStyleSource } from '../styles/readStyleSource';
import { formatStructuredError, runReason } from '../state/structuredError';
import { api } from '../api/client';
import { initialSceneNotice } from '../state/initialSceneNotice';
import type { ActivateExecuteController } from '../hooks/useActivateExecute';
import { ActivateExecuteDialog } from './ActivateExecuteDialog';

// Lets a test turn Halt confirmation off; null keeps the installation value.
// `reads` counts the settings reads: one per render of a panel that reads them.
const composerSettingsOverride = vi.hoisted(() => ({ confirmHalt: null as boolean | null, reads: 0 }));
vi.mock('../hooks/useComposerSettings', async (original) => {
  const actual = await original<typeof import('../hooks/useComposerSettings')>();
  return {
    ...actual,
    useComposerSettings: () => {
      composerSettingsOverride.reads += 1;
      const controller = actual.useComposerSettings();
      const { confirmHalt } = composerSettingsOverride;
      return confirmHalt === null ? controller : {
        ...controller,
        settings: {
          ...controller.settings,
          motionPanel: { ...controller.settings.motionPanel, confirmHalt },
        },
      };
    },
  };
});

/** A minimal Applied binding row for one direct `component/target` reference. */
function targetBinding(
  componentId: string,
  commandTargetId: string,
): ProgramBindingDocument['target_bindings'][number] {
  return {
    target: { component_id: componentId, command_target_id: commandTargetId },
    frame_references: [], frame_associations: [], collision_body_references: [],
    signal_references: [], resource_role_bindings: [], capability_bindings: [],
  };
}

function ordinaryMotionStopOffer(): CycleRecoveryOffer {
  return {
    schemaVersion: 'manyforge.cycle_recovery_offer.v7',
    offerId: `sha256:${'e'.repeat(64)}`,
    offerRevision: 1,
    generatedAtNs: 1,
    kernelAssessmentRevision: 1,
    controlCommandEpoch: 1,
    operationId: 1,
    operationRevision: 1,
    programRunId: 1,
    programBindingId: `sha256:${'c'.repeat(64)}`,
    nodeInstanceId: 'root',
    nodeAttemptId: 1,
    participants: [],
    graphRevision: `sha256:${'b'.repeat(64)}`,
    retainedBundleId: `sha256:${'a'.repeat(64)}`,
    cycleGeneration: 1,
    programGeneration: 1,
    deploymentGeneration: 1,
    sceneAdmissionEpoch: 1,
    poseSourceApplyGeneration: 1,
    status: 'retry_ready',
    recoveryClass: 'ordinary_operator_stop',
    actions: [{
      actionId: 'replan_from_stopped_state',
      requiresConfirmation: false,
      performsBackendReset: false,
      enabled: true,
      disabledReasonCode: null,
    }, {
      actionId: 'reset_cycle',
      requiresConfirmation: true,
      performsBackendReset: true,
      enabled: true,
      disabledReasonCode: null,
    }],
    manualResult: {
      enabled: false,
      disabledReasonCode: 'manual_result_not_available',
    },
    reason: {
      code: 'ordinary_operator_stop',
      details: null,
      origin: null,
    },
    evidenceRefs: [],
    policy: { allowIntervention: false, maxRetries: 0 },
    retriesUsed: 0,
  };
}

function ordinaryMotionStopControls(): NonNullable<
  ProgramRuntimeController['state']['controls']
> {
  return {
    programRunId: 1,
    recoveryOffer: ordinaryMotionStopOffer(),
    // An operator Stop is not a failure hold.
    recoveryHolds: [],
    operatorQuestions: [],
    executionSelections: {
      holdRevision: 1,
      motionHeld: true,
      groups: [{ groupId: 'all', nodeCount: 1, heldNodeCount: 1,
        state: 'held', stopAllowed: false,
        startAllowed: false, startUnavailableReason: 'selection_not_ready',
        resumeAllowed: true, resumeUnavailableReason: null,
        runtimeScaleSelector: {
          kind: 'singular',
          programBindingId: `sha256:${'c'.repeat(64)}`,
          componentId: 'robot',
          commandTargetId: 'arm',
        },
        runtimeScaleUnavailableReason: null,
        resourceIds: ['robot.joint_1'],
        stoppedBy: null,
        stoppedByNodeInstanceId: null }],
    },
  } as unknown as NonNullable<ProgramRuntimeController['state']['controls']>;
}

function robotController(): RobotControlController {
  return {
    currentStatus: statusFixture(),
    manualControlAllowed: true,
    manualControlUnavailableReason: null,
    state: {
      phase: 'ready',
      operation: null,
      status: null,
    },
    controlPending: null,
    runtimeScaleStatus: null,
    runtimeScaleError: null,
    runtimeScaleDraft: 1,
    runtimeScalePending: false,
    resume: vi.fn(),
    setRuntimeScale: vi.fn(),
    commitRuntimeScale: vi.fn(),
  } as unknown as RobotControlController;
}

function runtimeScaleStatus(
  selector: RuntimeScaleControlSelector,
  requestedScale = 0.5,
): RuntimeScaleControlStatus {
  return {
    selector,
    controlGeneration: 2,
    requestedScale,
    supported: true,
    frozen: false,
    controlDomainId: 'domain-1',
    controlDomainRevision: `sha256:${'d'.repeat(64)}`,
    controlBindingId: 'binding-1',
    controlBindingRevision: `sha256:${'e'.repeat(64)}`,
    scalingDomainId: 'scaling-1',
    activeControlConfigurationId: 'active-1',
    activeControlConfigurationGeneration: 1,
    activeOperationId: null,
    activeOperationRevision: null,
    activeOperationScaleGeneration: null,
    effectiveScale: null,
    applicationState: null,
    reason: null,
  };
}

function KeysWithViewer({ controller, open = true }: { controller: ProgramRuntimeController; open?: boolean }) {
  const values = useProgramRunKeyValues(controller, true);
  return (
    <>
      <output>{[...values.targetObjectIds].join(',')}</output>
      {open && <ProgramKeysPanel enabled controller={controller} runValues={values} />}
    </>
  );
}

function controller(
  state: ProgramRunStateName = 'running',
  cycleState: ProgramRuntimeController['cycleState'] =
    state === 'succeeded' ? 'terminal_awaiting_reset' : 'running',
): ProgramRuntimeController {
  return {
    applicationStartId: '3f9a000000000001',
    runnerAllows: vi.fn(() => true),
    runnerRefusal: vi.fn(() => null),
    // As the backend computes it: Execute only from an idle
    // cycle, Resume for a run in progress (a held group or a halted run).
    readiness: cycleState === 'idle_after_reset'
      ? { can_execute: true, can_resume: false, motion_clear: true, blocked_reasons: [] }
      : { can_execute: false,
        can_resume: ['running', 'intervention_required', 'halted'].includes(state),
        motion_clear: true,
        blocked_reasons: [{ code: 'run_in_progress' }] },
    cellLatch: null,
    composerRefusalReason: null,
    runnerBusyReason: null,
    applyInProgress: false,
    state: {
      currentScenario: null,
      applied: {
        schemaVersion: 'manyforge.applied_program_selection.v5',
        scenarioId: 'cell-pick',
        projectPath: '/projects/cell-pick.scenario',
        sourceDocumentDigest: `sha256:${'a'.repeat(64)}`,
        programRevision: `sha256:${'b'.repeat(64)}`,
        programBindingId: `sha256:${'c'.repeat(64)}`,
        retainedBundleId: `sha256:${'a'.repeat(64)}`,
        graphRevision: `sha256:${'b'.repeat(64)}`,
        nodeEnvironmentDigest: `sha256:${'c'.repeat(64)}`,
        recordDigest: `sha256:${'a'.repeat(64)}`,
        sourceOwnerId: 'headless.program-apply',
        sourceGeneration: 1,
        assistantProjection: null,
        ownerIdentities: [{
          role: 'headless_projection',
          applicationStartId: '3f9a00000000002a',
        }],
        program: {
          api_version: 'manyforge.program.v5',
          program_revision: `sha256:${'b'.repeat(64)}`,
          program_profile: 'manyforge-cell-v1',
          catalog: {
            api_version: 'manyforge.node_catalog.v4',
            content_version: '5.3.0',
          },
          tree: {
            node_id: 'logic.check_condition',
            instance_id: 'root',
            parameters: { condition: true },
            children: [],
          },
        },
        programBinding: {
          api_version: 'manyforge.program_binding.v4',
          program_binding_id: `sha256:${'c'.repeat(64)}`,
          program_revision: `sha256:${'b'.repeat(64)}`,
          retained_bundle_id: `sha256:${'a'.repeat(64)}`,
          graph_revision: `sha256:${'b'.repeat(64)}`,
          node_environment: {
            catalog_id: 'manyforge.default',
            content_version: '5.3.0',
            catalog_digest: `sha256:${'a'.repeat(64)}`,
            environment_digest: `sha256:${'c'.repeat(64)}`,
          },
          component_bindings: [],
          target_bindings: [],
          frame_bindings: [],
          collision_body_bindings: [],
          signal_bindings: [],
          node_policies: [],
          collision_rule_bodies: [],
          provenance: {
            binding_compiler_contract_digest: `sha256:${'a'.repeat(64)}`,
            source_records: [],
            resolved_output_records: [],
          },
        },
        programFrameFacts: {
          appliedRecordDigest: `sha256:${'a'.repeat(64)}`,
          programBindingId: `sha256:${'c'.repeat(64)}`,
          programRevision: `sha256:${'b'.repeat(64)}`,
          retainedBundleId: `sha256:${'a'.repeat(64)}`,
          graphRevision: `sha256:${'b'.repeat(64)}`,
          components: [],
          frames: [],
        },
      },
      run: {
        schemaVersion: 'manyforge.program_run_status.v11',
        nodeIoWriteDetails: {},
        ownerId: 'program-runner.cell-a',
        runRevision: 4,
        state,
        capture: {
          programRunId: 1,
          appliedRecordDigest: `sha256:${'d'.repeat(64)}`,
          scenarioId: 'cell-pick',
          sourceDocumentDigest: `sha256:${'a'.repeat(64)}`,
          programRevision: `sha256:${'b'.repeat(64)}`,
          programBindingId: `sha256:${'c'.repeat(64)}`,
          retainedBundleId: `sha256:${'a'.repeat(64)}`,
          graphRevision: `sha256:${'b'.repeat(64)}`,
          nodeEnvironmentDigest: `sha256:${'c'.repeat(64)}`,
          nodePolicies: [],
          nodePolicyDigest: 'sha256:4f53cda18c2baa0c0354bb5f9a3ecbe5ed12ab4d8e11ba873c2f11161202b945',
          ownerIdentities: [{
            role: 'program_runner',
            applicationStartId: '3f9a00000000002a',
          }],
        },
        treeStatus: 'running',
        nodeStatusRevision: 2,
        nodeStatuses: { root: 'running' },
        valuesRevision: 0,
        activeOperationCount: 1,
        operationFailures: [],
        error: null,
        reasonCode: null,
        origin: null,
        runEnd: null,
        halt: ['halting', 'halted'].includes(state) ? { kind: 'halt', sourceLabel: null } : null,
        lookAhead: [],
        motionMarks: {},
      },
      controls: null,
      nonExecutable: null,
      runnerAvailable: true,
      loading: false,
      observationError: null,
      pending: null,
      selectionPending: [],
      controlPending: null,
      error: null,
      errorRefusal: null,
    },
    cycleState,
    cycleFailure: null,
    resetRobotPositionAvailability: { available: true, reason: null },
    active: [
      'running', 'intervention_required', 'halting', 'halted', 'stopping',
    ]
      .includes(state),
    refresh: vi.fn(),
    dismissError: vi.fn(),
    run: vi.fn(),
    activation: { available: false, flow: null, recoveryReady: true, states: [], open: vi.fn(), confirm: vi.fn(), cancel: vi.fn() },
    stopMotion: vi.fn(),
    startMotion: vi.fn(),
    resumeMotion: vi.fn(),
    stopAll: vi.fn(async () => true),
    halt: vi.fn(async () => true),
    resumeHalt: vi.fn(),
    reset: vi.fn(),
    applyRecoveryAction: vi.fn(),
    answerOperatorQuestion: vi.fn(),
    writeRuntimeBlackboard: vi.fn(),
    persistentValues: { read: vi.fn(), edit: vi.fn(), clear: vi.fn() },
    readRunKeyValues: vi.fn(() => new Promise<never>(() => undefined)),
    stageManualResult: vi.fn(),
    groupRuntimeScales: {},
    setGroupRuntimeScale: vi.fn(),
    commitGroupRuntimeScale: vi.fn(),
  };
}

describe('Program runtime projection', () => {
  it('shows the Scenario origin of a no-Program publication', () => {
    const view = controller();
    view.state.applied = null;
    view.state.run = null;
    view.state.nonExecutable = {
      deploymentRevision: `sha256:${'a'.repeat(64)}`,
      executable: false,
      programRevision: null,
      origin: {
        kind: 'scenario',
        scenarioId: 'authored-cell',
        sourceDocumentDigest: `sha256:${'e'.repeat(64)}`,
        projectPath: '/projects/authored-cell.scenario',
      },
      message: null,
      unresolvedReferences: [],
      affectedNodes: [],
      affectedExecutionGroups: [],
    };
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={view} />);
    expect(markup).toContain('<strong>authored-cell</strong>');
    expect(markup).toContain('no Program');
  });

  it('shows the failed node, part, typed error and any retry once in the audit', () => {
    const failed: MotionFailedAuditEvent = {
      eventRevision: 2, kind: 'program_motion_failed', facts: {
        nodeInstanceId: 'pick_part.plan', nodeAttemptId: 8, sceneResourceId: 'bin_perception.part.1.8',
        error: { code: 'test_failure', producer: 'kernel', reason: 'test_reason', details: {} },
        retryNumber: 1, retryLimit: 3,
      },
    };
    const base = controller();
    const audit = [failed, {
      ...failed, eventRevision: 3, facts: { ...failed.facts, nodeAttemptId: 9,
        sceneResourceId: 'fixture', retryNumber: null, retryLimit: null },
    }];
    type RuntimeControls = NonNullable<NonNullable<ProgramRuntimeController['state']['controls']>['runtimeControls']>;
    const withAudit: ProgramRuntimeController = {
      ...base,
      state: {
        ...base.state,
        controls: {
          ...ordinaryMotionStopControls(),
          runtimeControls: { audit } as unknown as RuntimeControls,
        },
      },
    };
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={withAudit} />);
    expect(markup).toContain('pick_part.plan · part 1.8 · retry 1 of 3: test_failure: test_reason');
    expect(markup).toContain('pick_part.plan · fixture: test_failure: test_reason');
    expect(markup.match(/test_reason/g)).toHaveLength(2);
  });

  it('names each takeover fallback in the runtime-control events', () => {
    const fallback: TakeoverFallbackAuditEvent = {
      eventRevision: 2,
      kind: 'program_node_takeover_fallback',
      facts: {
        nodeInstanceId: 'move', incumbentOperationId: 1, path: 'ordinary_containment',
        code: 'takeover_preparation_late', message: 'late', failureStage: null,
        preparationMs: 12.4, budgetMs: 30, planningCapMs: 24,
      },
    };
    expect(takeoverFallbackText(fallback))
      .toBe('Stop fallback on move · takeover preparation late (planning cap 24 ms · prep 12 of 30 ms)');
    expect(takeoverFallbackText({ eventRevision: 3, kind: 'program_node_retry', facts: {} })).toBeNull();
    expect(takeoverFallbackText({
      ...fallback,
      facts: { ...fallback.facts, code: null, message: null, failureStage: 'stop_planning' },
    })).toBe('Stop fallback on move · during stop_planning (planning cap 24 ms · prep 12 of 30 ms)');
    const base = controller();
    type RuntimeControls = NonNullable<NonNullable<ProgramRuntimeController['state']['controls']>['runtimeControls']>;
    const withAudit: ProgramRuntimeController = {
      ...base,
      state: {
        ...base.state,
        controls: {
          ...ordinaryMotionStopControls(),
          runtimeControls: { audit: [fallback] } as unknown as RuntimeControls,
        },
      },
    };
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={withAudit} />))
      .toContain('Stop fallback on move · takeover preparation late (planning cap 24 ms · prep 12 of 30 ms)');
  });

  it('shows a running io wait whose input source is unavailable in amber, and both transitions as events', () => {
    const io = (eventRevision: number, available: boolean, node = 'wait_part'): RuntimeControlAuditEvent => ({
      eventRevision,
      kind: available ? 'program_node_io_source_available' : 'program_node_io_source_unavailable',
      facts: { node_instance_id: node, node_attempt_id: `${node}.1`, quality: available ? 'fresh' : 'stale' },
    });
    expect(ioSourceAuditText(io(2, false))).toBe('Input source unavailable for wait_part (stale) · still waiting');
    expect(ioSourceAuditText(io(3, true))).toBe('Input source available again for wait_part');
    expect(ioSourceAuditText({ eventRevision: 4, kind: 'program_node_retry', facts: {} })).toBeNull();
    // Only the newest transition per node counts, and only while the node runs.
    const running = { wait_part: 'running', other: 'running', done: 'success' } as const;
    expect(ioSourceUnavailableNodes([io(2, false), io(3, true)], running)).toEqual([]);
    expect(ioSourceUnavailableNodes([io(2, false, 'done')], running)).toEqual([]);
    expect(ioSourceUnavailableNodes([io(2, true), io(3, false)], running))
      .toEqual([{ unavailable: true, nodeInstanceId: 'wait_part', quality: 'stale' }]);

    const base = controller();
    type RuntimeControls = NonNullable<NonNullable<ProgramRuntimeController['state']['controls']>['runtimeControls']>;
    const view = (audit: RuntimeControlAuditEvent[]): ProgramRuntimeController => ({
      ...base,
      state: {
        ...base.state,
        run: { ...base.state.run!, nodeStatuses: { root: 'running', wait_part: 'running' } },
        controls: {
          ...ordinaryMotionStopControls(),
          runtimeControls: { audit } as unknown as RuntimeControls,
        },
      },
    });
    const waiting = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={view([io(2, false)])} />);
    expect(waiting).toMatch(/class="inline-message severity-warning" role="status">Waiting on wait_part: input source unavailable \(stale\)/);
    expect(waiting).toContain('<span class="inline-message severity-warning">Input source unavailable for wait_part (stale) · still waiting</span>');
    const recovered = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={view([io(2, false), io(3, true)])} />,
    );
    expect(recovered).not.toContain('Waiting on wait_part');
    expect(recovered).toContain('Input source available again for wait_part');
  });

  it('shows a node a simulation-not-playing refusal stopped as waiting for Run (SIM-1)', () => {
    const refusal: RuntimeControlAuditEvent = {
      eventRevision: 2,
      kind: 'program_node_simulation_not_playing',
      facts: { node_instance_id: 'move', code: 'simulation_not_playing', message: 'the simulation is not playing' },
    };
    expect(simulationRefusalAuditText(refusal)).toBe('Simulation not playing on move · stopped, waiting for Run');
    expect(simulationRefusalAuditText({ eventRevision: 3, kind: 'program_node_retry', facts: {} })).toBeNull();
    expect(simulationHeldNodes([refusal], { move: 'held' })).toEqual(['move']);
    expect(simulationHeldNodes([refusal], { move: 'success' })).toEqual([]);

    const base = controller();
    type RuntimeControls = NonNullable<NonNullable<ProgramRuntimeController['state']['controls']>['runtimeControls']>;
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={{
      ...base,
      state: {
        ...base.state,
        run: { ...base.state.run!, nodeStatuses: { root: 'running', move: 'held' } },
        controls: {
          ...ordinaryMotionStopControls(),
          runtimeControls: { audit: [refusal] } as unknown as RuntimeControls,
        },
      },
    }} />);
    expect(markup).toContain('Waiting for Run on move: Simulation not playing. Play the simulation, then Run.');
    expect(markup).toContain('Simulation not playing on move · stopped, waiting for Run');
  });

  it('drops the simulation line once that attempt\'s hold ended, even when a later attempt is held by an ordinary Stop', () => {
    const event = (eventRevision: number, kind: string, attempt: string): RuntimeControlAuditEvent => ({
      eventRevision, kind, facts: { node_instance_id: 'move', node_attempt_id: attempt },
    });
    const refused = event(2, 'program_node_simulation_not_playing', 'move.1');
    const ended = event(3, 'program_node_simulation_hold_ended', 'move.1');
    expect(simulationRefusalAuditText(ended)).toBe('Simulation hold ended on move');
    // Run after play, then an ordinary operator Stop holds the next attempt.
    expect(simulationHeldNodes([refused, ended], { move: 'held' })).toEqual([]);
    // Refused again on the next attempt: shown for that attempt.
    expect(simulationHeldNodes(
      [refused, ended, event(4, 'program_node_simulation_not_playing', 'move.2')], { move: 'held' },
    )).toEqual(['move']);

    const base = controller();
    type RuntimeControls = NonNullable<NonNullable<ProgramRuntimeController['state']['controls']>['runtimeControls']>;
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={{
      ...base,
      state: {
        ...base.state,
        run: { ...base.state.run!, nodeStatuses: { root: 'running', move: 'held' } },
        controls: {
          ...ordinaryMotionStopControls(),
          runtimeControls: { audit: [refused, ended] } as unknown as RuntimeControls,
        },
      },
    }} />);
    expect(markup).not.toContain('Waiting for Run on move: Simulation not playing');
  });

  it('shows exact owner status without duplicating the standard commands', () => {
    const markup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={controller()} />,
    );

    expect(markup).toContain('Program execution');
    // The run number in the display form of the current start (D4).
    expect(markup).toContain('3f9a/run1 · revision 4');
    expect(markup).toContain('revision 4');
    expect(markup).toContain('cell-pick');
    expect(markup).not.toContain('Selection for the next Run');
    expect(markup).toContain('Program in this run');
    expect(markup).toContain('fixed for this run');
    // Execute, Halt and Reset live in the Program panel; Program Stop is gone.
    expect(markup).not.toContain('Program Stop');
    expect(markup).not.toContain('Execute Applied Program');
    expect(markup).not.toContain('Reset Program cycle');
    // Advanced tools exist only with run controls; no empty section otherwise.
    expect(markup).not.toContain('Advanced: runtime-control audit');
    expect(markup).not.toContain('Runtime overrides');
  });

  it('offers typed runtime writes and shows the backend reason when they are refused', () => {
    const halted = controller('halted');
    halted.state.applied!.program.blackboard = {
      namespaces: [],
      keys: [
        { key: 'flag', type: 'bool', access: 'read_write', persistence: 'run' },
        { key: 'layer', type: 'int64', access: 'read_write', persistence: 'persistent', initial: 0 },
        { key: 'limit', type: 'float64', access: 'read', persistence: 'run' },
        { key: 'reply', type: 'model_response', access: 'write', persistence: 'run' },
      ],
    };
    halted.runnerAllows = vi.fn((kind: string) => kind !== 'program_runtime_blackboard_write');
    halted.runnerRefusal = vi.fn(() => 'program_run_state_halted');
    const markup = renderToStaticMarkup(
      <KeysWithViewer controller={halted} />,
    );
    // The key editor lives in the viewer's Keys panel, not in the run details.
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={halted} />))
      .not.toContain('Write current-run value');
    // Only writable keys with a typed editor; no raw JSON entry remains.
    expect(markup).toContain('<option value="flag">flag · bool</option>');
    expect(markup).toContain('<option value="layer">layer · int64</option>');
    expect(markup).not.toContain('limit · float64');
    expect(markup).not.toContain('reply · model_response');
    expect(markup).toContain('Writes are refused now: program run state halted.');
    expect(markup).toMatch(/<button type="button" disabled="">Write current-run value<\/button>/);
    const source = readFileSync(new URL('./ProgramRuntimePanel.tsx', import.meta.url), 'utf8');
    expect(source).not.toContain('parseRuntimeValue');
    expect(source).toContain('<PersistentKeyValuesSection');
  });

  it('never turns an unavailable or unknown owner fact into idle or zero work', () => {
    const unavailable = controller();
    unavailable.state.run = null;
    unavailable.state.runnerAvailable = false;
    const unavailableMarkup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={unavailable} />,
    );
    expect(unavailableMarkup).toContain('unavailable');
    expect(unavailableMarkup).toContain('execution state is unknown');
    expect(unavailableMarkup).toContain('this never proves that robot work stopped');
    expect(unavailableMarkup).toContain('<span>Motion</span><strong>Unknown</strong>');

    // A run without a motion projection is Unknown, never "not moving".
    const unknownMotion = controller();
    unknownMotion.state.controls = null;
    const unknownMarkup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={unknownMotion} />,
    );
    expect(unknownMarkup).toContain('<span>Motion</span><strong>Unknown</strong>');
  });

  it('shows the captured retry budget, with zero as Unlimited, and where to correct', () => {
    const held = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = {
      ...controls.recoveryOffer!,
      recoveryClass: 'node_failure_pause',
      nodeInstanceId: 'move',
      policy: { allowIntervention: true, maxRetries: 0 },
      retriesUsed: 300,
    };
    held.state.controls = controls;
    const unlimited = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={held} />);
    expect(unlimited).toContain('Retry limit Unlimited · 300 used');
    expect(unlimited).toContain('change a runtime value for this run under Advanced');
    expect(unlimited).toContain('Apply then Resets the run');
    expect(unlimited).not.toContain('Retry limit 0');
    controls.recoveryOffer = {
      ...controls.recoveryOffer!,
      policy: { allowIntervention: true, maxRetries: 3 },
      retriesUsed: 1,
    };
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={held} />))
      .toContain('Retry limit 3 · 1 used');
  });

  it('distinguishes ordinary Motion Stop from whole-Program Stop', () => {
    const motionStopped = controller('running');
    motionStopped.state.controls = ordinaryMotionStopControls();
    const motionMarkup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={motionStopped} />,
    );
    expect(motionMarkup).toContain('<strong>Stopped</strong>');

    const settledMotionStop = controller('intervention_required');
    settledMotionStop.state.controls = ordinaryMotionStopControls();
    settledMotionStop.state.run!.error = {
      code: 'operation_stopped', details: {}, producer: 'kernel',
    };
    const settledMotionMarkup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={settledMotionStop} />,
    );
    expect(settledMotionMarkup).toContain('<strong>Stopped</strong>');
    expect(settledMotionMarkup).toContain('Program motion stopped and held.');
    expect(settledMotionMarkup).not.toContain('native operation was interrupted');

    const executionStopped = renderToStaticMarkup(
      <ProgramRuntimePanel
        enabled
        controller={controller('stopped', 'terminal_awaiting_reset')}
      />,
    );
    expect(executionStopped).toContain('<strong>Ended · stopped</strong>');

    const halted = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={controller('halted')} />,
    );
    expect(halted).toContain('<strong>Halted</strong>');
    // The cause of the current Halt shows while the run is halted.
    expect(halted).toMatch(/aria-label="Halt cause"[^>]*><span>Halted by the operator<\/span>/);
    const diskFull = controller('halted');
    diskFull.state.run!.halt = { kind: 'halt', sourceLabel: 'disk_cannot_keep_records' };
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={diskFull} />))
      // The static markup escapes the apostrophe.
      .toContain('Halted: the disk cannot keep ManyForge&#x27;s records<');
    // Unknown or no-text kinds show nothing; the line goes with the Halt.
    const planned = controller('halted');
    planned.state.run!.halt = { kind: 'planned_stop', sourceLabel: null };
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={planned} />))
      .not.toContain('Halt cause');
    expect(executionStopped).not.toContain('Halt cause');

    const executionStoppedWithStaleOffer = controller(
      'stopped',
      'terminal_awaiting_reset',
    );
    executionStoppedWithStaleOffer.state.controls = ordinaryMotionStopControls();
    const staleOfferMarkup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={executionStoppedWithStaleOffer} />,
    );
    expect(staleOfferMarkup).toContain('<strong>Stopped</strong>');
  });

  it('shows a run failure with its labelled details and failed node', () => {
    const failed = controller('failed', 'terminal_awaiting_reset');
    failed.state.run!.error = {
      code: 'node_input_unavailable',
      details: {
        input_problem: 'missing',
        path: 'duration_s',
        source_kind: 'blackboard_key',
        source_reference: 'delay',
      },
      producer: 'program_runner',
    };
    failed.state.run!.origin = { kind: 'program_node', nodeInstanceId: 'wait', ownerApi: null };
    const markup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={failed} />,
    );
    expect(markup).toContain('node input unavailable: Node input unavailable');
    expect(markup).toContain(
      '<small> · Input: duration_s from blackboard key &#x27;delay&#x27; (missing)</small>',
    );
    expect(markup).toContain('<small> · Origin: node &#x27;wait&#x27;</small>');
  });

  it('shows a Close without grasp evidence as a failure naming its node', () => {
    const failed = controller('failed', 'terminal_awaiting_reset');
    const run = failed.state.run!;
    run.error = { code: 'grasp_not_confirmed', details: {}, producer: 'program_runner' };
    run.origin = { kind: 'program_node', nodeInstanceId: 'close', ownerApi: null };
    const reason = runReason(run)!;
    const markup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={failed} />,
    );
    // The title is the code's display text (the error catalog's, once merged).
    expect(markup).toContain(
      `<div class="program-feedback error-state" role="status"><span><strong>${formatStructuredError(reason).title}</strong>`,
    );
    expect(markup).toContain(': Grasp not confirmed');
    expect(markup).toContain('<small> · Origin: node &#x27;close&#x27;</small>');

    // Any other failed run keeps its plain presentation.
    run.error = { code: 'io_wait_timeout', details: {}, producer: 'program_runner' };
    const other = runReason(run)!;
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={failed} />)).toContain(
      `<div class="program-feedback" role="status"><span>${formatStructuredError(other).title}: `,
    );
  });

  it('shows a retained failed run that carries no details or origin', () => {
    const failed = controller('failed', 'terminal_awaiting_reset');
    failed.state.run!.error = { code: 'program_tree_failed', details: {}, producer: 'program_runner' };
    const markup = renderToStaticMarkup(
      <ProgramRuntimePanel enabled controller={failed} />,
    );
    expect(markup).toContain('<span>program tree failed: Program failed</span>');
    expect(markup).not.toContain('Origin:');
  });

  it('edits displayed groups in the Draft and applies them to the Motion panel after Apply', () => {
    const changes: string[][] = [];
    const scopes = executionGroupScopes([{
      node_id: 'parallel', instance_id: 'root', parameters: {}, children: [
        { node_id: 'motion.move_to_pose', instance_id: 'a', parameters: { target: { component_id: 'robot', command_target_id: 'arm' } }, execution_groups: ['robot_a'], children: [] },
        { node_id: 'motion.move_to_pose', instance_id: 'b', parameters: {}, execution_groups: ['robot_b'], children: [] },
      ],
    }], ['robot_a', 'robot_b']);
    const settings = renderToStaticMarkup(
      <MotionControlSettings groups={{
        scopes,
        hidden: undefined,
        pendingApply: true,
        onChange: (hidden) => changes.push(hidden),
      }} />,
    );
    expect(settings).toMatch(/<span>Displayed groups<\/span><span class="settings-scope" data-scope="program"[^>]*>Program<\/span>/);
    expect(settings).toContain('Changed in the Draft, not applied yet.');
    expect(settings).toMatch(/<span>Layout and confirmations<\/span><span class="settings-scope" data-scope="installation"[^>]*>Installation<\/span>/);
    expect(settings).toContain('Confirm before halting the Program');
    // Default: named groups shown, "all" not.
    expect(settings).toMatch(/<input type="checkbox"\/><span title="all">All groups/);
    expect(settings).toContain('Show All, or another covering group, before hiding this group.');
    expect(settings).toContain('disabled="" checked=""/><span title="robot_a"');
    expect(settings).toContain('1 hardware node · robot/arm');

    const readOnly = renderToStaticMarkup(
      <MotionControlSettings groups={{
        scopes, hidden: ['robot_a'], pendingApply: false,
      }} />,
    );
    expect(readOnly).toContain('The Program Draft cannot be edited right now.');
    expect(readOnly).toMatch(/<fieldset aria-label="Displayed groups" disabled="">/);

    // The Applied Program's choice drives the Motion panel.
    const running = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    const group = controls.executionSelections.groups[0];
    controls.executionSelections.groups = [
      group,
      { ...group, groupId: 'robot_a' },
      { ...group, groupId: 'robot_b' },
    ];
    running.state.controls = controls;
    running.state.applied!.program.viewer = { hidden_execution_groups: ['all', 'robot_b'] };
    const transport = renderToStaticMarkup(
      <ProgramTransportControls enabled program={running} robot={robotController()} />,
    );
    expect(transport).toContain('robot_a controls');
    expect(transport).not.toContain('robot_b controls');
    expect(transport).toMatch(/aria-label="Open viewer settings; 1 command groups hidden"/);
    running.state.applied!.program.tree = {
      node_id: 'motion.move_to_pose', instance_id: 'new-move', parameters: {}, children: [],
    };
    const uncovered = renderToStaticMarkup(
      <ProgramTransportControls enabled program={running} robot={robotController()} />,
    );
    expect(uncovered).toContain('all controls');
    expect(uncovered).toContain('leave some move, gripper or I/O nodes without a visible control');
    expect(uncovered).not.toContain('membership is unavailable');
    expect(running.state.applied!.program.viewer.hidden_execution_groups).toEqual(['all', 'robot_b']);
    expect(changes).toEqual([]);
  });

  it('keeps All visible, and says why, when the run was captured from another revision', () => {
    const running = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    const group = controls.executionSelections.groups[0];
    controls.executionSelections.groups = [group, { ...group, groupId: 'robot_a' }];
    running.state.controls = controls;
    const applied = running.state.applied!;
    applied.program.viewer = { hidden_execution_groups: ['all'] };
    applied.program.execution_groups = { robot_a: {} };
    applied.program.tree = {
      node_id: 'motion.move_to_pose', instance_id: 'a',
      parameters: { target: { component_id: 'ur10e', command_target_id: 'arm' } },
      execution_groups: ['robot_a'], children: [],
    };
    applied.programBinding.target_bindings = [targetBinding('ur10e', 'arm')];
    const render = () => renderToStaticMarkup(
      <ProgramTransportControls enabled program={running} robot={robotController()} />,
    );
    const matched = render();
    expect(matched).toContain('robot_a controls');
    expect(matched).not.toContain('all controls');
    // Targets only from the Applied Program of the captured revision.
    expect(matched).toContain('title="robot_a: ur10e/arm"');

    running.state.run!.capture.programRevision = `sha256:${'9'.repeat(64)}`;
    const mismatched = render();
    expect(mismatched).toContain('all controls');
    expect(mismatched).toContain('robot_a controls');
    expect(mismatched).toContain('group membership is unavailable');
    expect(mismatched).toContain('different Program revision than the Applied Program');
    expect(mismatched).not.toContain('ur10e');
    expect(applied.program.viewer.hidden_execution_groups).toEqual(['all']);
  });

  it('labels Draft targets with their direct component/target references', () => {
    const scopes = executionGroupScopes([{
      node_id: 'gripper.command_position', instance_id: 'g',
      parameters: { target: { component_id: 'robotiq', command_target_id: 'gripper' } },
      execution_groups: ['tool'], children: [],
    }], ['tool']);
    const draft = renderToStaticMarkup(<MotionControlSettings groups={{
      scopes, hidden: undefined, pendingApply: false,
    }} />);
    expect(draft).toContain('1 hardware node · robotiq/gripper');
  });

  it('shows Retry during a failure pause, disabled until containment is confirmed', () => {
    const paused = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    const offer = controls.recoveryOffer!;
    offer.recoveryClass = 'operation_failure' as typeof offer.recoveryClass;
    offer.nodeInstanceId = 'move.1';
    offer.actions = [{
      actionId: 'retry_motion_from_current_state',
      requiresConfirmation: false,
      performsBackendReset: false,
      enabled: false,
      disabledReasonCode: 'failure_pause_containment_unconfirmed',
    }];
    controls.recoveryHolds = [{ motionGroupIds: ['all'], interventionStopScope: 'all', offer }];
    paused.state.controls = controls;
    const render = () => renderToStaticMarkup(
      <ProgramTransportControls enabled program={paused} robot={robotController()} />,
    );

    // Resume must not bypass the pause while Retry is unavailable.
    expect(render()).toMatch(
      /class="transport-group-resume"[^>]*disabled=""[^>]*title="Retry waits until stopping the Program&#x27;s other motion is confirmed."[^>]*>Retry<\/button>/,
    );
    offer.actions[0].enabled = true;
    offer.actions[0].disabledReasonCode = null;
    expect(render()).toMatch(
      /class="transport-group-resume"(?![^>]*disabled)[^>]*title="Retry move.1 and let all the Program&#x27;s motion continue."[^>]*>Retry<\/button>/,
    );
    // Retry lets held motion continue: it needs motion_clear like Run/Resume.
    paused.readiness = { ...paused.readiness!, motion_clear: false };
    expect(render()).toMatch(/class="transport-group-resume"[^>]*disabled=""[^>]*>Retry<\/button>/);
  });

  it('says a Halt blocks Retry until Execute releases it', () => {
    const paused = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    const offer = controls.recoveryOffer!;
    offer.recoveryClass = 'operation_failure' as typeof offer.recoveryClass;
    offer.nodeInstanceId = 'move.1';
    offer.actions = [{
      actionId: 'retry_motion_from_current_state',
      requiresConfirmation: false,
      performsBackendReset: false,
      enabled: false,
      disabledReasonCode: 'program_halt_active',
    }];
    controls.recoveryHolds = [{ motionGroupIds: ['all'], interventionStopScope: 'all', offer }];
    paused.state.controls = controls;
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={paused} robot={robotController()} />,
    )).toMatch(
      /class="transport-group-resume"[^>]*disabled=""[^>]*title="Halt active. Press Execute to release it."[^>]*>Retry<\/button>/,
    );
  });

  it('says a Halt blocks Continue and Resume until Execute releases it', () => {
    const paused = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    const offer = controls.recoveryOffer!;
    offer.recoveryClass = 'operation_failure' as typeof offer.recoveryClass;
    offer.nodeInstanceId = 'move.1';
    offer.actions = [{
      actionId: 'continue_with_failure',
      requiresConfirmation: true,
      performsBackendReset: false,
      enabled: false,
      disabledReasonCode: 'program_halt_active',
    }];
    controls.recoveryHolds = [{ motionGroupIds: ['all'], interventionStopScope: 'all', offer }];
    paused.state.controls = controls;
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={paused} robot={robotController()} />,
    )).toMatch(
      /disabled=""[^>]*title="Halt active. Press Execute to release it."[^>]*aria-label="Continue all: fail held node move.1"/,
    );

    const halted = controller('intervention_required');
    const stopped = ordinaryMotionStopControls();
    stopped.recoveryOffer = null;
    const group = stopped.executionSelections.groups[0];
    group.resumeAllowed = false;
    group.resumeUnavailableReason = 'program_halt_active';
    halted.state.controls = stopped;
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={halted} robot={robotController()} />,
    )).toMatch(
      /class="transport-group-resume"[^>]*disabled=""[^>]*title="Halt active. Press Execute to release it."[^>]*>Resume<\/button>/,
    );
  });

  it('shows a cleanly contained collision Stop\'s replan as Retry on its failure hold', () => {
    // OD-373 (A): the Kernel's replan from the stopped state is the Retry of a
    // failure hold; an operator Stop's replan stays its Resume.
    const operatorStop = controller('intervention_required');
    operatorStop.state.controls = ordinaryMotionStopControls();
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={operatorStop} robot={robotController()} />,
    )).toMatch(/class="transport-group-resume"(?![^>]*disabled)[^>]*>Resume<\/button>/);

    const paused = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    const offer = controls.recoveryOffer!;
    offer.recoveryClass = 'runtime_collision' as typeof offer.recoveryClass;
    offer.nodeInstanceId = 'move.1';
    offer.actions = [{
      actionId: 'replan_from_stopped_state',
      requiresConfirmation: false,
      performsBackendReset: false,
      enabled: true,
      disabledReasonCode: null,
    }, {
      actionId: 'continue_with_failure',
      requiresConfirmation: true,
      performsBackendReset: false,
      enabled: true,
      disabledReasonCode: null,
    }];
    controls.recoveryHolds = [{ motionGroupIds: ['all'], interventionStopScope: 'all', offer }];
    paused.state.controls = controls;
    const render = () => renderToStaticMarkup(
      <ProgramTransportControls enabled program={paused} robot={robotController()} />,
    );
    expect(render()).toMatch(
      /class="transport-group-resume"(?![^>]*disabled)[^>]*title="Retry move.1 and let all the Program&#x27;s motion continue."[^>]*>Retry<\/button>/,
    );
    expect(render()).toContain('>Continue</button>');
    // The retry limit reached: Retry stays, disabled with its reason.
    offer.actions[0].enabled = false;
    offer.actions[0].disabledReasonCode = 'recovery_retry_limit_reached';
    expect(render()).toMatch(/class="transport-group-resume"[^>]*disabled=""[^>]*>Retry<\/button>/);
  });

  it('labels a group with stopped and never-started work Resume', () => {
    const mixed = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    controls.executionSelections.groups[0].state = 'mixed';
    mixed.state.controls = controls;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={mixed} robot={robotController()} />,
    );
    expect(markup).toMatch(/class="transport-group-resume"(?![^>]*disabled)[^>]*>Resume<\/button>/);
  });

  it('shows a disabled Stopping until the operator Stop hold is recorded, then Resume', () => {
    // F-6a W: the engine still finishes its Stop cleanup, so the Runner has
    // not recorded the hold yet and projects the settling reason. Resume is
    // never offered enabled here only for the Runner to refuse it.
    const settling = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    const group = controls.executionSelections.groups[0];
    group.resumeAllowed = false;
    group.startAllowed = false;
    group.resumeUnavailableReason = 'selected_motion_stop_settling';
    group.startUnavailableReason = 'selected_motion_stop_settling';
    settling.state.controls = controls;
    const render = (program: ProgramRuntimeController) => renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    expect(render(settling)).toMatch(
      /class="transport-group-resume"[^>]*disabled=""[^>]*title="all is stopping: Resume is available once its Stop has settled."[^>]*>Stopping…<\/button>/,
    );
    // Even a stale enabled flag never enables it while the reason says settling.
    group.resumeAllowed = true;
    expect(render(settling)).toMatch(/class="transport-group-resume"[^>]*disabled=""[^>]*>Stopping…<\/button>/);

    // The hold is recorded: the same group offers Resume.
    const held = controller('intervention_required');
    const recorded = ordinaryMotionStopControls();
    recorded.recoveryOffer = null;
    held.state.controls = recorded;
    expect(render(held)).toMatch(/class="transport-group-resume"(?![^>]*disabled)[^>]*>Resume<\/button>/);
  });

  it('offers Resume and Reset after ordinary Motion Stop; the All column keeps Stop all', () => {
    const motionStopped = controller('intervention_required');
    motionStopped.state.controls = ordinaryMotionStopControls();

    const markup = renderToStaticMarkup(
      <ProgramTransportControls
        enabled
        program={motionStopped}
        robot={robotController()}
      />,
    );

    expect(markup).toMatch(/class="transport-group-resume"(?![^>]*disabled)[^>]*>Resume<\/button>/);
    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/,
    );
    expect(markup).toMatch(/class="transport-reset transport-unique-control meaningful"(?![^>]*disabled)[^>]*>Reset<\/button>/);
  });

  it('confirms Reset during execution only after all motion has stopped', () => {
    const motionStopped = controller('intervention_required');
    motionStopped.state.controls = ordinaryMotionStopControls();
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={motionStopped} robot={robotController()} />,
    );
    // While executing, Reset asks first instead of resetting at once.
    expect(markup).toMatch(
      /class="transport-reset[^"]*"[^>]*title="Stop all Program motion, then confirm ending this run and resetting the Program\."[^>]*>Reset<\/button>/,
    );
    const source = readFileSync(new URL('./ProgramRuntimePanel.tsx', import.meta.url), 'utf8');
    const flow = source.slice(
      source.indexOf('const requestProgramReset'),
      source.indexOf('const requestProgramHalt'),
    );
    // Not executing: reset at once. Executing: stop motion, then ask.
    // confirmReset = the preference only: an unknown write shows on its output.
    expect(source).toContain('const confirmReset = preferences.confirmReset;');
    expect(flow).toMatch(/if \(!executionActive\) \{\s*if \(endedReset && confirmReset\) setResetIntent\('confirm'\);\s*else void program\.reset\(\);/);
    expect(flow).toContain("setResetIntent(confirmReset ? 'stopping' : 'automatic');");
    expect(flow).toContain("await program.stopMotion(['all'])");
    // Halted: motion is already contained, so no refused motion Stop is sent.
    expect(source).toContain('allGroup === undefined || allMotionQuiesced || programHalted');
    expect(source).toContain('state.runnerAvailable && executionSelectionIsQuiescent(allGroup)');
    expect(flow).toContain('if (programHalting) return;');
    expect(source).toContain(
      "if (resetIntent === 'stopping' && motionSettled) setResetIntent('confirm');",
    );
    expect(source).toContain('open={resetIntent === \'confirm\'}');
  });

  it('offers the two Reset options, off by default, and states what stays', () => {
    expect(resetKeptMessage({ reloadInitialScene: false, resetRobotPosition: false }))
      .toBe('The Scene, carried objects, gripper state and robot positions stay as they are.');
    expect(resetKeptMessage({ reloadInitialScene: true, resetRobotPosition: false }))
      .toBe('Robot positions stay as they are.');
    expect(resetKeptMessage({ reloadInitialScene: false, resetRobotPosition: true }))
      .toBe('The Scene, carried objects and gripper state stay as they are.');
    expect(resetKeptMessage({ reloadInitialScene: true, resetRobotPosition: true })).toBeNull();
    const source = readFileSync(new URL('./ProgramRuntimePanel.tsx', import.meta.url), 'utf8');
    const flow = source.slice(
      source.indexOf('const requestProgramReset'),
      source.indexOf('const requestProgramHalt'),
    );
    // Every Reset request starts with both options off; idle Reset always asks.
    expect(flow).toMatch(/setResetSelection\(NO_RESET_OPTIONS\);[^;]*if \(idleReset \|\| \(stoppedManualMoves\.length > 0 && !executionActive\)\) \{\s*setResetIntent\('confirm'\);/);
    expect(source).toContain("const idleReset = cycleState === 'idle_after_reset' && !executionActive;");
    // Position reset is sent only when the backend reports it available.
    expect(source).toContain('resetRobotPosition: positionAvailable && resetSelection.resetRobotPosition,');
    expect(source).toContain('disabled={!positionAvailable}');
    expect(source).toContain('void program.reset(resetSelectionApplied);');
    // An idle Reset with nothing selected would restore nothing.
    // Never refused for an output with an unknown outcome.
    expect(source).toContain('disabled={!canReset || (!motionSettled && !endedReset && !idleReset)}');
    // An idle Reset may restore nothing.
    expect(source).not.toContain('resetNothingSelected');
    // The automatic (unconfirmed) running Reset keeps both options off.
    expect(source).toMatch(/if \(resetIntent === 'automatic' && motionSettled\) \{\s*setResetIntent\(null\);\s*void program\.reset\(\);/);
  });

  it('projects Execute as active while initial motion is Ready for deliberate Run', () => {
    const executing = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    const group = controls.executionSelections.groups[0];
    group.state = 'ready';
    group.stopAllowed = false;
    group.startAllowed = true;
    group.startUnavailableReason = null;
    // Run and Resume are one command; the owner projects them equal.
    group.resumeAllowed = true;
    group.resumeUnavailableReason = null;
    executing.state.controls = controls;
    const selector = group.runtimeScaleSelector!;
    const status = runtimeScaleStatus(selector, 0.4);
    executing.groupRuntimeScales = {
      all: { selector, status, draft: 0.4, pending: false, error: null },
    };

    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={executing} robot={robotController()} />,
    );

    expect(markup).toMatch(
      /class="transport-group-resume"(?![^>]*disabled)[^>]*>Run<\/button>/,
    );
    // The All column's Stop is Stop all: available whatever the group shows.
    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/,
    );
    expect(markup).toMatch(/type="range"[^>]*value="0.4"/);
    expect(markup).not.toMatch(/type="range"[^>]*disabled=/);
    expect(markup).toMatch(
      /class="transport-run transport-unique-control"[^>]*disabled=""[^>]*>Executing<\/button>/,
    );
    expect(markup).toMatch(
      /class="danger-button transport-full-stop transport-unique-control"(?![^>]*disabled)[^>]*>Halt<\/button>/,
    );
  });

  it('disables the speed control during an Apply and says why', () => {
    const executing = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    const group = controls.executionSelections.groups[0];
    executing.state.controls = controls;
    const selector = group.runtimeScaleSelector!;
    const status = runtimeScaleStatus(selector, 0.4);
    executing.groupRuntimeScales = {
      all: { selector, status, draft: 0.4, pending: false, error: null },
    };
    executing.applyInProgress = true;

    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={executing} robot={robotController()} />,
    );

    expect(markup).toMatch(/class="transport-group-scale" title="A Manager Apply is in progress\."/);
    expect(markup).toMatch(/type="range"[^>]*disabled=""/);
  });

  it('keeps Halt available with no Program executing', () => {
    const idle = controller('succeeded', 'idle_after_reset');
    idle.state.run = null;
    idle.state.controls = null;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()} />,
    );

    expect(markup).toMatch(
      /class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*>Execute<\/button>/,
    );
    expect(markup).toMatch(
      /class="danger-button transport-full-stop transport-unique-control"(?![^>]*disabled)[^>]*>Halt<\/button>/,
    );
  });

  it('gates a new Execute on false admission while preserving unknown and Execute after Halt behavior', () => {
    const idle = controller('succeeded', 'idle_after_reset');
    idle.state.run = null;
    idle.state.controls = null;
    const blocked = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()}
        authoringAdmissionAllowed={false} />,
    );
    expect(blocked).toMatch(
      /class="transport-run transport-unique-control" disabled="" title="The cell is finishing a background step; this is available again in a moment\."[^>]*>Execute<\/button>/,
    );

    const allowed = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()}
        authoringAdmissionAllowed={true} />,
    );
    expect(allowed).toMatch(
      /class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*>Execute<\/button>/,
    );
    const unknown = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()} />,
    );
    expect(unknown).toMatch(
      /class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*>Execute<\/button>/,
    );

    const halted = controller('halted');
    const resume = renderToStaticMarkup(
      <ProgramTransportControls enabled program={halted} robot={robotController()}
        authoringAdmissionAllowed={false} />,
    );
    expect(resume).toMatch(
      /class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*title="Resume the halted Program tree\./,
    );
  });

  it('blocks Activate and execute confirmation while admission is false', () => {
    const activation = {
      flow: { phase: 'offered', componentIds: ['lite6_robot'], failures: [], recovery: {} },
      states: [], open: vi.fn(), confirm: vi.fn(), cancel: vi.fn(), available: true, recoveryReady: true,
    } as unknown as ActivateExecuteController;
    const tooltip = 'The cell is finishing a background step; this is available again in a moment.';
    const blocked = renderToStaticMarkup(
      <ActivateExecuteDialog activation={activation} authoringAdmissionAllowed={false} />,
    );
    expect(blocked).toContain(`<button type="button" class="transport-run" disabled="" title="${tooltip}">Activate and execute</button>`);
    const allowed = renderToStaticMarkup(
      <ActivateExecuteDialog activation={activation} authoringAdmissionAllowed={true} />,
    );
    expect(allowed).toMatch(/class="transport-run"(?![^>]*disabled)[^>]*>Activate and execute<\/button>/);
  });

  it('keeps paired commands disabled through Execute; a pending Stop stays clickable', () => {
    const starting = controller('succeeded', 'idle_after_reset');
    starting.state.pending = 'run';
    const startingMarkup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={starting} robot={robotController()} />,
    );
    // The in-flight Execute shows its busy label; Reset names it.
    expect(startingMarkup).toMatch(
      /class="transport-run transport-unique-control"[^>]*disabled=""[^>]*>Executing…<\/button>/,
    );
    expect(startingMarkup).toMatch(
      /class="transport-reset transport-unique-control"[^>]*disabled=""[^>]*title="Execute is in progress."/,
    );
    // The All column's Stop (Stop all) names no run: it stays available.
    expect(startingMarkup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/,
    );

    const running = controller('running');
    const runningMarkup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={running} robot={robotController()} />,
    );
    expect(runningMarkup).toMatch(
      /class="transport-run transport-unique-control"[^>]*disabled=""[^>]*>Executing<\/button>/,
    );

    running.state.pending = 'stop-all';
    const stoppingMarkup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={running} robot={robotController()} />,
    );
    // The first press shows as Stopping; a repeated press sends another Stop.
    expect(stoppingMarkup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stopping<\/button>/,
    );
    expect(stoppingMarkup).toMatch(
      /class="transport-run transport-unique-control"[^>]*disabled=""[^>]*>Executing<\/button>/,
    );
  });

  it.each(['stopping', 'mixed'] as const)('reflects selected group %s and keeps its Stop clickable', (state) => {
    const running = controller('running');
    running.state.controls = ordinaryMotionStopControls();
    const group = running.state.controls.executionSelections!.groups[0];
    group.state = state;
    group.stopAllowed = state === 'mixed';
    group.resumeAllowed = false;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={running} robot={robotController()} />,
    );
    if (state === 'stopping') {
      expect(markup).toMatch(/class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stopping<\/button>/);
    } else {
      expect(markup).toMatch(/class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/);
    }
    expect(markup).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""/);
  });

  it.each([false, true])('shows the owner velocity scope while Run is starting (group=%s)', (group) => {
    const starting = controller('succeeded', 'idle_after_reset');
    starting.state.pending = 'run';
    starting.state.controls = ordinaryMotionStopControls();
    starting.state.controls.executionSelections.groups[0].state = 'running';
    const robot = robotController();
    const selector: RuntimeScaleControlSelector = group
      ? {
        kind: 'group', programBindingId: `sha256:${'c'.repeat(64)}`,
        groupTargets: [
          { componentId: 'left', commandTargetId: 'arm' },
          { componentId: 'right', commandTargetId: 'arm' },
        ],
      }
      : {
        kind: 'singular',
        programBindingId: `sha256:${'c'.repeat(64)}`,
        componentId: 'controlled_component',
        commandTargetId: 'command_target',
      };
    const status = runtimeScaleStatus(selector);
    starting.state.controls.executionSelections.groups[0].runtimeScaleSelector = status.selector;
    starting.groupRuntimeScales = {
      all: { selector: status.selector, status, draft: 0.5, pending: false, error: null },
    };

    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={starting} robot={robot} />,
    );

    expect(markup).toMatch(/type="range"[^>]*value="0.5"/);
    expect(markup).not.toMatch(/type="range"[^>]*disabled=/);
    expect(markup).toContain('>Velocity<');
    expect(markup).toContain('Scale current and subsequent moves for all.');
  });

  it('keeps group velocity disabled until Execute creates a captured owner target', () => {
    const idle = controller('succeeded', 'idle_after_reset');
    idle.state.run = null;
    idle.state.controls = null;
    idle.state.applied!.program.tree = {
      node_id: 'motion.move_to_joint_target',
      instance_id: 'root-motion',
      parameters: { target: { component_id: 'robot', command_target_id: 'arm' } },
      children: [],
    };
    idle.state.applied!.programBinding.target_bindings = [targetBinding('robot', 'arm')];
    const selector: RuntimeScaleControlSelector = {
      kind: 'singular',
      programBindingId: idle.state.applied!.programBindingId,
      componentId: 'robot',
      commandTargetId: 'arm',
    };
    const status = runtimeScaleStatus(selector, 0.35);
    idle.groupRuntimeScales = {
      all: { selector, status, draft: 0.35, pending: false, error: null },
    };

    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()} />,
    );

    // The idle Applied group names its robot through the direct target reference.
    expect(markup).toContain('title="all: robot/arm"');
    expect(markup).toMatch(/type="range"[^>]*value="0.35"/);
    expect(markup).toMatch(/type="range"[^>]*disabled=/);
  });

  it('disables runner commands with the reason while another Program command runs; Stop all and Halt stay', () => {
    // OD-144: the runner publishes the command in progress, so every panel
    // holds its runner commands back; Stops never pass through the runner.
    expect(PROGRAM_COMMAND_REASON).toBe('Not available while another Program command is running.');
    const title = 'title="Not available while another Program command is running\\."';
    const stopped = controller('intervention_required');
    stopped.state.controls = ordinaryMotionStopControls();
    stopped.runnerBusyReason = PROGRAM_COMMAND_REASON;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={stopped} robot={robotController()} />,
    );
    expect(markup).toMatch(new RegExp(`class="transport-group-resume" disabled="" ${title}[^>]*>Resume</button>`));
    expect(markup).toMatch(new RegExp(`class="transport-reset transport-unique-control" disabled="" ${title}`));
    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/,
    );
    expect(markup).toMatch(
      /class="danger-button transport-full-stop transport-unique-control"(?![^>]*disabled)[^>]*>Halt<\/button>/,
    );

    const idle = controller('succeeded', 'idle_after_reset');
    idle.state.run = null;
    idle.state.controls = null;
    idle.runnerBusyReason = PROGRAM_COMMAND_REASON;
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()} />,
    )).toMatch(new RegExp(`class="transport-run transport-unique-control" disabled="" ${title}[^>]*>Execute</button>`));
    // When the command ends (the member is null again) they are offered again.
    stopped.runnerBusyReason = null;
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={stopped} robot={robotController()} />,
    )).toMatch(/class="transport-group-resume"(?![^>]*disabled)[^>]*>Resume<\/button>/);
  });

  it('gates group Resume on RunReadiness alone', () => {
    const program = controller();
    program.state.controls = ordinaryMotionStopControls();
    const robot = robotController();
    // A resident manual operation is the backend's blocked reason; the GUI
    // keeps no gate of its own.
    program.readiness = { can_execute: false, can_resume: false, motion_clear: false, blocked_reasons: [
      { code: 'manual_operation_in_progress' }] };
    const blocked = renderToStaticMarkup(<ProgramTransportControls enabled program={program} robot={robot} />);
    expect(blocked).toMatch(/class="transport-group-resume"[^>]*disabled=""/);
    program.readiness = { can_execute: false, can_resume: true, motion_clear: true, blocked_reasons: [] };
    const released = renderToStaticMarkup(<ProgramTransportControls enabled program={program} robot={robot} />);
    expect(released).toMatch(/class="transport-group-resume"(?![^>]*disabled)/);
    // A rule hold gates the groups its scope meets, with its message.
    program.readiness = { can_execute: false, can_resume: false, motion_clear: true, blocked_reasons: [
      { code: 'rule_holds', rule_id: 'door',
        scope: 'everything' }] };
    expect(renderToStaticMarkup(<ProgramTransportControls enabled program={program} robot={robot} />))
      .toMatch(/class="transport-group-resume"[^>]*disabled=""[^>]*title="Global interrupt rule door holds this scope/);
    program.readiness = { can_execute: false, can_resume: true, motion_clear: true, blocked_reasons: [
      { code: 'rule_holds', rule_id: 'door',
        scope: 'execution_groups', component_ids: ['other_robot'] }] };
    expect(renderToStaticMarkup(<ProgramTransportControls enabled program={program} robot={robot} />))
      .toMatch(/class="transport-group-resume"(?![^>]*disabled)/);
  });

  it('does not delay Run while a coalesced velocity update is pending', () => {
    const idle = controller('succeeded', 'idle_after_reset');
    const robot = robotController();
    robot.runtimeScalePending = true;

    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robot} />,
    );

    expect(markup).toContain('class="transport-run transport-unique-control"');
    expect(markup).not.toMatch(
      /class="transport-run transport-unique-control"[^>]*disabled=""[^>]*>Run<\/button>/,
    );
  });

  it('keeps Stop and Halt available whenever a run is running, whatever else is in progress', () => {
    const groupStop = /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>(Stop|Stopping)<\/button>/;
    const halt = /class="danger-button transport-full-stop transport-unique-control"(?![^>]*disabled)[^>]*>(Halt|Halting)<\/button>/;
    const busy = (configure: (program: ProgramRuntimeController) => void) => {
      const program = controller('running');
      const controls = ordinaryMotionStopControls();
      controls.recoveryOffer = null;
      controls.executionSelections.groups[0].state = 'running';
      controls.executionSelections.groups[0].stopAllowed = true;
      program.state.controls = controls;
      configure(program);
      return renderToStaticMarkup(
        <ProgramTransportControls enabled={false} program={program} robot={robotController()} />,
      );
    };
    const cases: Array<[string, (program: ProgramRuntimeController) => void]> = [
      // The connection is not current (delayed, stale, synchronizing).
      ['connection not current', () => undefined],
      ['cycle still starting', (program) => { program.cycleState = 'starting'; }],
      ['runner projection not loaded', (program) => { program.state.runnerAvailable = false; }],
      ['Run pending', (program) => { program.state.pending = 'run'; }],
      ['Reset pending', (program) => { program.state.pending = 'reset'; }],
      ['Halt pending', (program) => { program.state.pending = 'halt'; }],
      ['unconfirmed speed change', (program) => { program.state.controlPending = 'runtime-scale'; }],
      ['Stop pending', (program) => {
        program.state.selectionPending = [{
          kind: 'motion-stop', groupIds: ['all'], programRunId: 1,
        }];
      }],
      ['another Program command in progress', (program) => {
        program.runnerBusyReason = PROGRAM_COMMAND_REASON;
      }],
      ['owner Stop admission not projected', (program) => {
        program.runnerAllows = vi.fn(() => false);
        program.state.controls!.executionSelections.groups[0].stopAllowed = false;
      }],
    ];
    for (const [name, configure] of cases) {
      const markup = busy(configure);
      expect(markup, name).toMatch(groupStop);
      expect(markup, name).toMatch(halt);
    }
    // The All column's Stop is Stop all: a held All is no gate.
    const held = busy((program) => {
      program.state.controls!.executionSelections.groups[0].state = 'held';
    });
    expect(held).toMatch(groupStop);
    expect(held).toMatch(halt);
  });

  it('keeps the All column Stop (Stop all) available while Program Execute is still starting', () => {
    const starting = controller('succeeded', 'starting');
    starting.state.run = null;
    starting.state.pending = 'run';

    const markup = renderToStaticMarkup(
      <ProgramTransportControls
        enabled
        program={starting}
        robot={robotController()}
      />,
    );

    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/,
    );
  });

  it('renders physically separate left group and right unique-control panels', () => {
    const idle = controller('succeeded', 'idle_after_reset');
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()} />,
    );
    expect(markup).toContain('class="transport-motion-panel"');
    expect(markup).toMatch(/class="transport-motion-panel"[^>]*>[\s\S]*class="transport-panel-title">Motion<\/h3>/);
    expect(markup).toMatch(/class="transport-unique-column"[^>]*>[\s\S]*class="transport-panel-title">Program<\/h3>/);

    const resumeIndex = markup.indexOf('class="transport-group-resume"');
    const stopIndex = markup.indexOf('class="danger-button transport-group-stop"');
    const groupNameIndex = markup.indexOf('class="transport-group-name"');
    const velocityIndex = markup.indexOf('class="transport-group-scale"');
    expect(resumeIndex).toBeGreaterThan(-1);
    expect(resumeIndex).toBeLessThan(stopIndex);
    expect(stopIndex).toBeLessThan(velocityIndex);
    expect(velocityIndex).toBeLessThan(groupNameIndex);
    expect(markup).toContain('>Halt</button>');

    const css = readStyleSource();
    const transport = css.slice(
      css.indexOf('.viewer-transport {'),
      css.indexOf('.transport-velocity {'),
    );
    expect(transport).toContain('overflow: visible;');
    expect(transport).toMatch(/\.viewer-transport \{[^}]*padding: 0;[^}]*overflow: visible;/s);
    expect(transport).not.toMatch(/\.viewer-transport \{[^}]*(?:border|background):/s);
    expect(transport).toMatch(/\.viewer-transport \{[^}]*pointer-events: none;/s);
    expect(css).toMatch(
      /\.viewer-transport \.transport-motion-panel,[\s\S]*\.transport-unique-column \{[^}]*pointer-events: auto;/s,
    );
    expect(transport).toMatch(
      /\.viewer-transport \{[^}]*grid-template-columns:[^;]*var\(--viewer-transport-motion-panel-width\)[^;]*minmax\(0, 1fr\)[^;]*var\(--viewer-transport-column-width\);[^}]*column-gap: 1\.25rem;/s,
    );
    expect(css).not.toContain('.transport-guidance');
    expect(transport).toMatch(/\.transport-control-layout \{[^}]*display: contents;/s);
    expect(transport).toMatch(
      /\.transport-motion-panel \{[^}]*border: 1px solid #365563;[^}]*background: color-mix\(in srgb, #0a1720 72%, transparent\);/s,
    );
    expect(transport).toMatch(
      /\.transport-motion-panel \{[^}]*width: var\(--viewer-transport-motion-panel-width\);/s,
    );
    expect(transport).toMatch(
      /\.transport-group-grid \{[^}]*justify-content: flex-start;[^}]*padding: 0;[^}]*overflow-x: auto;/s,
    );
    expect(transport).toMatch(
      /\.transport-group-column \{[^}]*padding: 0;[^}]*border: 0;[^}]*background: transparent;/s,
    );
    expect(transport).toMatch(
      /\.transport-group-scale \{[^}]*border: 1px solid #405764;[^}]*border-radius: 0\.45rem;/s,
    );
    expect(transport).toMatch(
      /\.transport-unique-column \{[^}]*border: 1px solid #365563;[^}]*background: color-mix\(in srgb, #0a1720 72%, transparent\);[^}]*margin-left: auto;/s,
    );
  });

  it('splits Info and group Settings when the Applied Program has a named group', () => {
    const idle = controller('succeeded', 'idle_after_reset');
    idle.state.run = null;
    idle.state.controls = null;
    idle.state.applied!.program.execution_groups = {
      robot_group: {},
    };
    idle.state.applied!.program.tree.execution_groups = ['robot_group'];

    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={idle} robot={robotController()} />,
    );

    expect(markup).toContain('aria-label="Program run information"');
    // The gear opens the 3D viewer settings, which hold these controls.
    expect(markup).toMatch(/aria-label="Open viewer settings(?:; [^"]+)?"/);
    expect(markup).toContain('class="transport-unique-icons"');
    expect(markup).toContain('robot_group controls');
    // The default layout hides only "all", which is not counted.
    expect(markup).not.toContain('transport-hidden-group-count');

    const css = readStyleSource();
    expect(css).toMatch(
      /\.transport-unique-icons \{[^}]*grid-template-columns: repeat\(2, minmax\(0, 1fr\)\);/s,
    );
    expect(css).toMatch(
      /\.transport-unique-icons > \.transport-settings-button \{[^}]*position: relative;/s,
    );
    expect(css).toMatch(
      /\.transport-group-scale \{[^}]*font-size: 0\.84rem;/s,
    );
    expect(css).toMatch(
      /\.transport-settings-glyph \{[^}]*font-size: 1\.3rem;/s,
    );
    expect(css).toMatch(
      /\.viewer-transport \.transport-run:hover:not\(:disabled\),[\s\S]*\.transport-group-resume:hover:not\(:disabled\)/,
    );
    expect(css).toMatch(
      /\.viewer-transport \.danger-button:hover:not\(:disabled\)/,
    );
    expect(css).toMatch(
      /\.transport-group-scale:has\(input:not\(:disabled\)\):hover/,
    );
    expect(css).toMatch(
      /\.transport-group-scale span \{[^}]*padding-left: 0\.18rem;/s,
    );
    expect(css).toMatch(
      /\.transport-group-scale output \{[^}]*padding-right: 0\.18rem;/s,
    );
  });

  it('exposes manual recovery from the owner projection even in another panel/mode', () => {
    const robot = robotController();
    robot.state.status = statusFixture();
    robot.currentStatus = robot.state.status;
    const operation = {
      payloadKind: 'capability_command' as const,
      operationId: 41, operationRevision: 2, resident: true,
      state: 'intervention_required' as const, progress: 0.78,
      terminalError: { code: 'execution_timeout', details: {}, producer: 'kernel' }, stopEventId: null,
    };
    robot.state.status.manualOperations = [operation];
    const idle = controller('succeeded', 'idle_after_reset');
    idle.readiness = { can_execute: false, can_resume: false, motion_clear: true, blocked_reasons: [] };
    const openRecovery = vi.fn();
    const guidance = (enabled = true) => deriveTransportGuidance({
      enabled, program: idle, robot, motionActive: false,
      onOpenManualRecovery: openRecovery, onReviewProgramRecovery: vi.fn(),
    });
    const [manual] = guidance();
    expect(manual).toMatchObject({
      id: 'recovery.manual.41',
      severity: 'error',
      domain: 'recovery',
      title: 'Manual gripper recovery required',
    });
    expect(manual.message).toContain('Motion timed out');
    expect(manual.message).toContain('Robot control → Reset operation');
    // The existing guarded action travels with its message; there is no
    // acknowledgement and no second copy beside the transport controls.
    expect(manual.actions?.map((action) => action.label)).toEqual(['Open gripper recovery']);
    expect(deriveTransportGuidance({
      enabled: true, program: idle, robot, motionActive: false,
      observationTransport: { phase: 'no_robot_loaded', message: 'No robot loaded' },
      onReviewProgramRecovery: vi.fn(),
    }).map((notice) => notice.id)).toContain('recovery.manual.41');
    manual.actions?.[0].run();
    expect(openRecovery).toHaveBeenCalledWith(operation);
    const markup = renderToStaticMarkup(<ProgramTransportControls
      enabled program={idle} robot={robot} onOpenRobotControls={vi.fn()} />);
    expect(markup).not.toContain('Open gripper recovery');
    expect(markup).not.toContain('transport-guidance');
    expect(markup).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""/);
    // Without a current control connection the connection condition reports
    // once; recovery facts are not presented as current.
    expect(guidance(false)).toEqual([]);
    robot.currentStatus = null;
    expect(guidance().map((notice) => notice.title)).toEqual(['Robot status unavailable']);
    robot.currentStatus = robot.state.status;
    operation.resident = false;
    expect(guidance()).toEqual([]);
    for (const state of ['completed', 'stopped', 'cancelled_pre_dispatch'] as const) {
      robot.state.status.manualOperations = [{ ...operation, resident: true, state, terminalError: null }];
      expect(guidance()).toEqual([]);
    }
  });

  it('opens manual recovery of a mounted tool on the tool itself, in gripper mode', () => {
    // Merge 6: a split tool owns only its gripper target; recovery selects the
    // tool, never the robot it is mounted on in Joint mode.
    const robot = Object.assign(robotController(), {
      motionTargets: [{ controllableComponentId: 'lite6_robot', commandTargetId: 'arm' }],
      gripperTargets: [{ controllableComponentId: 'lite_gripper', commandTargetId: 'gripper' }],
      selectRobot: vi.fn(), selectTool: vi.fn(), selectMode: vi.fn(),
    }) as unknown as RobotControlController;
    const operation = (target: string, command: string) => ({
      payloadKind: command === 'gripper' ? 'capability_command' as const : 'motion' as const,
      operationId: 42, operationRevision: 1,
      resident: true, state: 'intervention_required' as const, progress: 0.5,
      terminalError: { code: 'execution_timeout', details: {}, producer: 'kernel' }, stopEventId: null,
      controllableComponentId: target, commandTargetId: command,
    });
    selectManualRecoveryTarget(robot, operation('lite_gripper', 'gripper'));
    expect(robot.selectRobot).toHaveBeenCalledWith('lite_gripper', '');
    expect(robot.selectTool).toHaveBeenCalledWith('gripper');
    expect(robot.selectMode).toHaveBeenCalledWith('gripper');
    // A robot's own motion operation still opens on its motion target.
    vi.mocked(robot.selectRobot).mockClear();
    vi.mocked(robot.selectMode).mockClear();
    selectManualRecoveryTarget(robot, operation('lite6_robot', 'arm'));
    expect(robot.selectRobot).toHaveBeenCalledWith('lite6_robot', 'arm');
    expect(robot.selectMode).toHaveBeenCalledWith('joint');
  });

  it('enables Execute and Resume only from RunReadiness and shows every blocked reason', () => {
    const program = controller('succeeded', 'idle_after_reset');
    program.state.run = null;
    program.state.controls = null;
    const robot = robotController();
    const render = () => renderToStaticMarkup(<ProgramTransportControls
      enabled program={program} robot={robot} />);
    expect(render()).toMatch(/class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*>Execute<\/button>/);
    // The Runner's own Run gate applies too (e.g. a failed scene preparation).
    program.runnerAllows = vi.fn((kind: string) => kind !== 'program_run');
    program.runnerRefusal = vi.fn(() => 'program_scene_preparation_failed');
    expect(render()).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""[^>]*title="program scene preparation failed"/);
    program.runnerAllows = vi.fn(() => true);
    program.runnerRefusal = vi.fn(() => null);
    // A run's motion running is shown by the run, not as a blocked reason.
    program.readiness = { can_execute: false, can_resume: false, motion_clear: true, blocked_reasons: [
      { code: 'run_in_progress' },
      { code: 'program_motion_running' },
    ] };
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />))
      .not.toContain('Execute and Resume are blocked:');
    program.readiness = {
      can_execute: false,
      can_resume: false,
      motion_clear: false,
      blocked_reasons: [
        { code: 'component_not_enabled', component_id: 'lite6_robot' },
        { code: 'rule_holds', rule_id: 'door' },
      ],
    };
    const markup = render();
    expect(markup).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""/);
    expect(markup).toContain('lite6_robot: Component not enabled');
    expect(markup).toContain('door: A rule holds this motion');
    // The details list every reason, with the ids they name.
    const details = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />);
    expect(details).toContain('Execute and Resume are blocked:');
    expect(details).toContain('<li>lite6_robot: Component not enabled</li>');
    expect(details).toContain('<li>door: A rule holds this motion</li>');
    // Unknown readiness is never treated as ready.
    program.readiness = null;
    expect(render()).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""[^>]*title="Execute readiness unavailable: the execution host&#x27;s state can&#x27;t be read."/);
    // Resume after Halt follows can_resume.
    const halted = controller('halted');
    halted.readiness = { can_execute: false, can_resume: false, motion_clear: true, blocked_reasons: [] };
    const haltedMarkup = () => renderToStaticMarkup(<ProgramTransportControls
      enabled program={halted} robot={robot} />);
    expect(haltedMarkup()).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""/);
    halted.readiness = { can_execute: false, can_resume: true, motion_clear: true, blocked_reasons: [] };
    expect(haltedMarkup()).toMatch(/class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*title="Resume the halted Program tree/);
  });

  it('disables Execute with its reason while this page\'s assistant request runs', () => {
    const program = controller('succeeded', 'idle_after_reset');
    program.state.run = null;
    program.state.controls = null;
    program.composerRefusalReason = ASSISTANT_TURN_IN_PROGRESS;
    expect(renderToStaticMarkup(<ProgramTransportControls enabled program={program} robot={robotController()} />))
      .toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""[^>]*title="An assistant request is running: wait or cancel it"/);
  });

  it('offers "Activate components and execute?" only when components not enabled are the only blockers', () => {
    const program = controller('succeeded', 'idle_after_reset');
    program.state.run = null;
    program.state.controls = null;
    program.readiness = { can_execute: false, can_resume: false, motion_clear: false, blocked_reasons: [
      { code: 'component_not_enabled', component_id: 'lite6_robot' },
    ] };
    const robot = robotController();
    const render = () => renderToStaticMarkup(<ProgramTransportControls enabled program={program} robot={robot} />);
    // The hook says whether Activate clears every blocker (another blocker: disabled).
    expect(render()).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""/);
    program.activation = { ...program.activation, available: true };
    expect(render()).toMatch(/class="transport-run transport-unique-control"(?![^>]*disabled)[^>]*title="Activate the components that are not enabled, then execute the Program once./);
    expect(render()).not.toContain('Activate components and execute?');
    program.activation = { ...program.activation, flow: { phase: 'offered', componentIds: ['lite6_robot'], failures: [], recovery: {} } };
    const open = render();
    expect(open).toContain('Activate components and execute?');
    expect(open).toMatch(/class="transport-run transport-unique-control"[^>]*disabled=""/);
  });

  it('points Program faults to recovery and normal terminal runs to Reset', () => {
    const program = controller('intervention_required');
    program.state.controls = {
      ...ordinaryMotionStopControls(),
      recoveryOffer: {
        ...ordinaryMotionStopOffer(),
        recoveryClass: 'node_failure_pause',
        reason: {
          code: 'owner_request_failed',
          details: null,
          origin: null,
        },
      },
    };
    const robot = robotController();
    robot.currentStatus = statusFixture();
    const review = vi.fn();
    const reset = vi.fn();
    const guidance = () => deriveTransportGuidance({
      enabled: true, program, robot, motionActive: false,
      onReviewProgramRecovery: review,
      onReset: { run: reset, disabled: false },
    });
    const [recovery] = guidance();
    expect(recovery).toMatchObject({
      id: 'recovery.program', severity: 'error', title: 'Program recovery required',
      message: 'Node request failed',
    });
    // A held Program fault offers its owner recovery actions.
    expect(recovery.actions?.map((action) => action.label)).toEqual(['Review Program recovery']);
    recovery.actions?.[0].run();
    expect(review).toHaveBeenCalledOnce();
    expect(reset).not.toHaveBeenCalled();
    program.cycleState = 'terminal_awaiting_reset';
    program.state.controls = null;
    // A normal finished run is information, not a warning or error.
    program.cycleFailure = null;
    expect(guidance()).toEqual([expect.objectContaining({
      id: 'program.reset-required', severity: 'info', title: 'Program finished',
    })]);
    // The run's end reason names why it ended.
    const ended = (runEnd: NonNullable<ProgramRunStatus['runEnd']>) => {
      program.state.run!.runEnd = runEnd;
      return guidance()[0];
    };
    expect(ended({ end_reason: 'completed', details: {} }))
      .toMatchObject({ id: 'program.reset-required', severity: 'info', title: 'Completed' });
    expect(ended({ end_reason: 'failed', details: { node_instance_id: 'move',
      error: { code: 'rule_holds', details: {}, producer: 'program_runner' } } }))
      .toMatchObject({ severity: 'warning', title: 'Ended by failure at move: A rule holds this motion' });
    expect(ended({ end_reason: 'stopped', details: { stopped_by: 'rule', rule_id: 'door' } }))
      .toMatchObject({ severity: 'warning', title: 'Stopped by rule door' });
    expect(ended({ end_reason: 'stopped', details: { stopped_by: 'operator' } }))
      .toMatchObject({ severity: 'warning', title: 'Stopped by the operator' });
    expect(ended({ end_reason: 'cell_fault', details: { component_id: 'lite6_robot',
      error: { code: 'fault_protective_stop', details: {}, producer: 'execution_host' } } }))
      .toMatchObject({ severity: 'error', title: 'Ended by a cell fault: lite6_robot (Robot stopped itself)' });
  });

  it('shows the run end reason in the run status tile', () => {
    const program = controller('failed', 'terminal_awaiting_reset');
    program.state.run!.runEnd = { end_reason: 'cell_fault', details: { component_id: 'lite6_robot' } };
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />);
    expect(markup).toContain('<strong class="run-end tone-error">Ended by a cell fault</strong>');
    expect(markup).toContain('Ended by a cell fault: lite6_robot · ');
    program.state.run!.runEnd = { end_reason: 'completed', details: {} };
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />))
      .toContain('<strong class="run-end tone-neutral">Completed</strong>');
  });

  it('names the held node failure and its details in the Program recovery notice', () => {
    const program = controller('intervention_required');
    const offer = ordinaryMotionStopOffer();
    program.state.controls = {
      ...ordinaryMotionStopControls(),
      recoveryOffer: {
        ...offer,
        recoveryClass: 'node_failure_pause',
        reason: {
          code: 'owner_request_failed',
          details: { reference_type: 'component_frame', reference_id: 'tool0', component_id: 'arm' },
          origin: { kind: 'owner', nodeInstanceId: 'move', ownerApi: 'kernel.operation' },
        },
      },
    };
    // Another branch's failure in the run status does not replace the held node's own.
    program.state.run!.error = { code: 'program_tree_failed', details: {}, producer: 'program_runner' };
    program.state.run!.origin = { kind: 'program_runner', nodeInstanceId: null, ownerApi: null };
    const robot = robotController();
    robot.currentStatus = statusFixture();
    const hide = vi.fn();
    const [recovery] = deriveTransportGuidance({
      enabled: true, program, robot, motionActive: false, onReviewProgramRecovery: vi.fn(),
      onHideRejectedPose: hide,
    });
    const button = recovery.actions?.find((action) => action.id === 'hide-rejected-pose');
    expect(button?.label).toBe('Hide rejected pose');
    button?.run();
    expect(hide).toHaveBeenCalledOnce();
    expect(recovery).toMatchObject({
      id: 'recovery.program',
      message: "Node request failed (Reference: component_frame 'tool0' of component 'arm'; "
        + "Origin: kernel.operation for node 'move')",
    });
  });

  it('shows the cell latch as one error item with every cause and no recovery action', () => {
    const robot = robotController();
    robot.currentStatus = statusFixture();
    const program = controller('succeeded', 'idle_after_reset');
    const guidance = () => deriveTransportGuidance({
      enabled: true, program, robot, motionActive: false,
      onReviewProgramRecovery: vi.fn(), onReset: { run: vi.fn(), disabled: false },
    });
    expect(guidance()).toEqual([]);
    program.cellLatch = {
      latched: true,
      causes: [
        { component_id: 'lite6_robot', kind: 'fault', fault: {
          code: 'fault_protective_stop', clearable: true, operator_action: 'enable', since_ns: 1 } },
        { component_id: 'plc_io', kind: 'offline' },
        { component_id: 'gripper', kind: 'activity_unknown' },
      ],
    };
    const [latch] = guidance();
    expect(latch).toMatchObject({
      id: 'cell.latch', severity: 'error',
      title: '3 errors require attention · lite6_robot: Robot stopped itself',
    });
    expect(latch.message).toContain('plc_io: offline.');
    expect(latch.message).toContain('gripper: can\'t report whether it is still moving.');
    // Only a fault cause has a "Component fault" alarm, shown inside the item.
    expect(latch.alarmSubjects).toEqual([
      { definitionId: 'manyforge.runtime.component_fault', subjectId: 'lite6_robot' },
    ]);
    // No acknowledgement, no Recover cell: the latch clears by itself.
    expect(latch.actions).toBeUndefined();
    const details = renderToStaticMarkup(<ProgramTransportControls
      enabled program={program} robot={robot} />);
    expect(details).toMatch(/class="transport-run transport-unique-control"/);
    program.cellLatch = { latched: false, causes: [] };
    expect(guidance()).toEqual([]);
  });

  it('classifies live-view observation by what the operator can rely on', () => {
    const robot = robotController();
    robot.currentStatus = statusFixture();
    const guidance = (phase: 'synchronizing' | 'waiting' | 'reconnecting' | 'live') => (
      deriveTransportGuidance({
        enabled: true, program: controller(), robot, motionActive: false,
        observationTransport: { phase, message: null },
        onReviewProgramRecovery: vi.fn(),
      }).filter((notice) => notice.id === 'observation.live-view')
    );
    expect(guidance('synchronizing')[0]).toMatchObject({ severity: 'info', busy: true });
    expect(guidance('waiting')[0]).toMatchObject({ severity: 'info' });
    // Stale poses are an error; only a known controlled transition may
    // present them as information (see classifyWorkbenchNotices).
    expect(guidance('reconnecting')[0]).toMatchObject({
      severity: 'error',
      expectedDuringTransition: true,
      incidentKind: 'viewer_observation_stale',
    });
    expect(guidance('live')).toEqual([]);
  });

  it('presents verified empty as no robot loaded without an error or incident', () => {
    const program = controller('succeeded', 'idle_after_reset');
    const robot = robotController();
    robot.currentStatus = null;
    const observationTransport = { phase: 'no_robot_loaded' as const, message: 'No robot loaded' };
    expect(deriveTransportGuidance({
      enabled: true, program, robot, motionActive: false, observationTransport,
      onReviewProgramRecovery: vi.fn(),
    })).toEqual([]);
    const markup = renderToStaticMarkup(<ProgramTransportControls
      enabled program={program} robot={robot} observationTransport={observationTransport} />);
    expect(markup).toContain('No robot loaded');
    expect(markup).not.toContain('Robot status unavailable');
    for (const phase of ['waiting', 'reconnecting'] as const) {
      const notices = deriveTransportGuidance({
        enabled: true, program, robot, motionActive: false,
        observationTransport: { phase, message: null }, onReviewProgramRecovery: vi.fn(),
      });
      expect(notices.some((notice) => notice.id === 'recovery.robot-status')).toBe(true);
      if (phase === 'reconnecting') {
        expect(notices.some((notice) => notice.incidentKind === 'viewer_observation_stale')).toBe(true);
      }
    }
  });

  it('keeps real cell and Program recovery visible alongside verified empty', () => {
    const program = controller('intervention_required');
    program.state.controls = {
      ...ordinaryMotionStopControls(),
      recoveryOffer: { ...ordinaryMotionStopOffer(), recoveryClass: 'node_failure_pause' },
    };
    const robot = robotController();
    robot.state.status = statusFixture();
    program.cellLatch = { latched: true, causes: [{ component_id: 'lite6_robot', kind: 'offline' }] };
    robot.currentStatus = null;
    const notices = deriveTransportGuidance({
      enabled: true, program, robot, motionActive: false,
      observationTransport: { phase: 'no_robot_loaded', message: 'No robot loaded' },
      onReviewProgramRecovery: vi.fn(),
    });
    expect(notices.map((notice) => notice.id)).toEqual(['cell.latch', 'recovery.program']);
    expect(notices.every((notice) => notice.severity === 'error')).toBe(true);
  });

  it('starts fresh pose fields when the runtime blackboard switches key', async () => {
    // Minimal mounted React DOM host (see ProgramSchemaValueEditor.mounted.test.tsx).
    const created: Record<string, unknown>[] = [];
    const document: Record<string, unknown> = {
      nodeType: 9, activeElement: null, defaultView: {},
      addEventListener: () => undefined, removeEventListener: () => undefined,
      createTextNode: (text: string) => ({ nodeType: 3, nodeValue: text, ownerDocument: document }),
    };
    const node = (tag: string): Record<string, unknown> => {
      const element: Record<string, unknown> = {
        nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
        namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document, style: {}, options: [],
        addEventListener: () => undefined, removeEventListener: () => undefined,
        appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
        setAttribute: () => undefined, removeAttribute: () => undefined,
      };
      created.push(element);
      return element;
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
    type Props = Record<string, unknown> & Partial<Record<
      'onFocus' | 'onChange' | 'onBlur', (event: unknown) => void>>;
    const props = (element: Record<string, unknown>) => element[
      Object.keys(element).find((name) => name.startsWith('__reactProps$'))!] as Props;
    const control = (match: (candidate: Props) => boolean) => created
      .filter((element) => Object.keys(element).some((name) => name.startsWith('__reactProps$')))
      .filter((element) => match(props(element))).at(-1)!;
    const positionX = () => control((candidate) => candidate['aria-label'] === 'Position x');
    const writeButton = () => control((candidate) => candidate.children === 'Write current-run value');

    const program = controller('running');
    program.state.applied!.program.blackboard = {
      namespaces: [],
      keys: [
        { key: 'pick_pose', type: 'stored_pose', access: 'read_write', persistence: 'run' },
        { key: 'place_pose', type: 'stored_pose', access: 'read_write', persistence: 'run' },
      ],
    };
    const { act } = await import('react');
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(node('div') as unknown as Element);
    try {
      await act(() => { root.render(<KeysWithViewer controller={program} />); });
      const chooseKey = (key: string) => act(() => {
        const target = { value: key };
        props(control((candidate) => Array.isArray(candidate.children)
          && (candidate.children[0] as { props?: { children?: unknown } } | undefined)
            ?.props?.children === 'Choose a key')).onChange!({ target, currentTarget: target });
      });
      await chooseKey('pick_pose');
      const target = { value: 'abc' };
      await act(() => { props(positionX()).onFocus!({ target, currentTarget: target }); });
      await act(() => { props(positionX()).onChange!({ target, currentTarget: target }); });
      await act(() => { props(positionX()).onBlur!({ target, currentTarget: target }); });
      expect(props(writeButton()).disabled).toBe(true);

      await chooseKey('place_pose');

      // What Write sends is what is shown: place_pose's neutral pose.
      expect(props(positionX()).value).toBe('0');
      expect(props(writeButton()).disabled).toBe(false);
    } finally {
      await act(() => { root.unmount(); });
      vi.unstubAllGlobals();
    }
  });
});


it('shows a failed accepted start and native comparison facts while Reset remains required', () => {
  const program = controller('failed', 'terminal_awaiting_reset');
  program.state.run = null; // Start failed before a host RunStatus existed.
  program.cycleFailure = {
    code: 'component_lifecycle_facts_stale',
    message: 'Program run 2 started, then failed. Reset the Program cycle.',
    details: { admission_changed: 'true', admission_generation_before: '36', admission_generation_after: '37',
      snapshot_changed: 'false', program_run_id: 2, claim_generation: 9, needs_reset: true },
  };
  const robot = robotController();
  robot.currentStatus = statusFixture();
  const reset = vi.fn();
  const [notice] = deriveTransportGuidance({
    enabled: true, program, robot, motionActive: false, onReviewProgramRecovery: vi.fn(),
    onReset: { run: reset, disabled: false },
  });
  expect(notice).toMatchObject({ id: 'program.reset-required', severity: 'error', title: 'Run failed' });
  // Red always carries the action that clears it: the Program-panel Reset.
  expect(notice.actions?.map((action) => [action.label, action.disabled])).toEqual([['Reset', false]]);
  notice.actions?.[0].run();
  expect(reset).toHaveBeenCalledOnce();
  expect(notice.message).toContain('Program run 2 started');
  expect(notice.message).toContain('Admission changed: true');
  expect(notice.message).toContain('Admission generation before: 36');
  expect(notice.message).toContain('Admission generation after: 37');
  expect(notice.message).toContain('Snapshot changed: false');
  expect(notice.message).toContain('Claim generation: 9');
});

/**
 * Mounts the transport controls on a stub DOM. `press` runs the onClick of the
 * last mounted control whose props match; `mounted` says whether one was
 * mounted; `unmount` restores the globals.
 */
async function mountTransport(
  program: ProgramRuntimeController,
  robot = robotController(),
  element: ReactElement = <ProgramTransportControls enabled program={program} robot={robot} />,
) {
  const created: Record<string, unknown>[] = [];
  const texts: { nodeValue: string }[] = [];
  const document: Record<string, unknown> = {
    nodeType: 9, activeElement: null, defaultView: {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    createTextNode: (text: string) => {
      const node = { nodeType: 3, nodeValue: text, ownerDocument: document };
      texts.push(node);
      return node;
    },
  };
  const node = (tag: string): Record<string, unknown> => {
    const element: Record<string, unknown> = {
      nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
      namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document,
      style: { setProperty: () => undefined }, options: [],
      addEventListener: () => undefined, removeEventListener: () => undefined,
      appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
      setAttribute: () => undefined, removeAttribute: () => undefined,
    };
    created.push(element);
    return element;
  };
  document.createElement = node;
  document.documentElement = node('html');
  const window = {
    document, HTMLIFrameElement: class {},
    addEventListener: () => undefined, removeEventListener: () => undefined,
    setTimeout: globalThis.setTimeout, clearTimeout: globalThis.clearTimeout,
    requestAnimationFrame: () => 0,
  };
  document.defaultView = window;
  vi.stubGlobal('window', window);
  vi.stubGlobal('document', document);
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  type Props = Record<string, unknown> & { onClick?: () => void };
  const propsOf = (element: Record<string, unknown>) => element[
    Object.keys(element).find((name) => name.startsWith('__reactProps$')) ?? ''] as Props | undefined;
  const { act } = await import('react');
  const { createRoot } = await import('react-dom/client');
  const root = createRoot(node('div') as unknown as Element);
  await act(() => { root.render(element); });
  return {
    // The controllers are edited in place here; the hooks publish a new
    // controller object on each change, which re-renders the memoized panel.
    rerender: async (resetReloadRequest = 0) => { await act(() => { root.render(<ProgramTransportControls enabled program={{ ...program }} robot={{ ...robot }} resetReloadRequest={resetReloadRequest} />); }); },
    press: async (match: (props: Props) => boolean) => {
      const found = created.map(propsOf).filter((candidate): candidate is Props => (
        candidate !== undefined && match(candidate)
      )).at(-1);
      if (found === undefined) throw new Error('Mounted control not found');
      await act(() => { found.onClick!(); });
    },
    change: async (match: (props: Props) => boolean, event: unknown) => {
      const found = created.map(propsOf).filter((candidate): candidate is Props => (
        candidate !== undefined && match(candidate)
      )).at(-1);
      if (found === undefined) throw new Error('Mounted control not found');
      await act(() => { (found.onChange as (value: unknown) => void)(event); });
    },
    texts,
    renderUrgent: async (next: ReactElement, check: () => void) => {
      await act(() => {
        flushSync(() => root.render(next));
        check();
      });
    },
    /** Renders exactly this element, as a parent render does. */
    render: async (next: ReactElement) => { await act(() => { root.render(next); }); },
    /** Whether a control whose props match was ever mounted. */
    mounted: (match: (props: Props) => boolean) => created.map(propsOf).some((candidate) => (
      candidate !== undefined && match(candidate)
    )),
    unmount: async () => {
      await act(() => { root.unmount(); });
      vi.unstubAllGlobals();
    },
  };
}

describe('Transport render boundary', () => {
  it('renders again only when one of its own inputs changes', async () => {
    const program = controller('running');
    const robot = robotController();
    const transport = (value: ProgramRuntimeController) => (
      <ProgramTransportControls enabled program={value} robot={robot} />
    );
    const open = await mountTransport(program, robot, transport(program));
    try {
      const before = composerSettingsOverride.reads;
      // Parent renders with the same inputs (an unrelated App update).
      await open.render(transport(program));
      await open.render(transport(program));
      expect(composerSettingsOverride.reads - before).toBe(0);
      // The runtime hook publishes a new controller when its state changes.
      await open.render(transport({ ...program }));
      expect(composerSettingsOverride.reads - before).toBeGreaterThan(0);
    } finally { await open.unmount(); }
  });
});

describe('Reset confirmation and persistent keys', () => {
  it('notice opens Reset with reload selected without sending Reset', async () => {
    const program = controller('succeeded', 'idle_after_reset');
    const open = await mountTransport(program);
    try {
      let resetReloadRequest = 0;
      const notice = initialSceneNotice({ state: 'unknown', reason: { code: 'program_runner_unavailable', details: {}, producer: 'program_runner' } }, () => { resetReloadRequest += 1; });
      expect(notice?.title).toBe('Initial scene may be incomplete');
      notice!.actions![0].run();
      await open.rerender(resetReloadRequest);
      expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(true);
      expect(open.mounted((props) => props.name === 'reloadInitialScene' && props.checked === true)).toBe(true);
      expect(program.reset).not.toHaveBeenCalled();
    } finally { await open.unmount(); }
  });

  it('offers Reset stored values, off by default, only when the Program has persistent keys (OD-393)', async () => {
    for (const persistence of ['run', 'persistent'] as const) {
      const program = controller('intervention_required');
      program.state.controls = ordinaryMotionStopControls();
      program.state.applied!.program.blackboard = {
        namespaces: [],
        keys: [{ key: 'layer', type: 'int64', access: 'read_write', persistence, initial: 0 }],
      };
      vi.mocked(program.persistentValues.read).mockReturnValue(new Promise<never>(() => undefined));
      const open = await mountTransport(program);
      try {
        await open.press((props) => props.children === 'Reset'
          && String(props.className).startsWith('transport-reset'));
        expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(true);
        const stored = (props: Record<string, unknown>) => props.name === 'resetStoredValues';
        expect(open.mounted((props) => stored(props) && props.checked === false
          && props.disabled === (persistence !== 'persistent'))).toBe(true);
        expect(open.mounted((props) => props.children === 'Reset stored values to their initial values')).toBe(true);
        const note = (props: Record<string, unknown>) => props.className === 'transport-reset-option-note'
          && JSON.stringify(props.children ?? null).includes(RESET_STORED_VALUES_NOTE);
        expect(open.mounted(note)).toBe(persistence === 'persistent');
        const reason = 'The applied Program has no persistent keys, so there are no stored values to reset.';
        expect(open.mounted((props) => props.className === 'toggle-control' && props.title === reason))
          .toBe(persistence !== 'persistent');
        // Reload initial scene no longer resets stored values: no list.
        await open.change((props) => props.name === 'reloadInitialScene', { target: { checked: true } });
        expect(program.persistentValues.read).not.toHaveBeenCalled();
        // The stored-value list is read only once Reset stored values is checked.
        await open.change(stored, { target: { checked: true } });
        expect(vi.mocked(program.persistentValues.read).mock.calls.length > 0).toBe(persistence === 'persistent');
      } finally {
        await open.unmount();
      }
    }
  });

  it('names a stopped manual operation in the Reset window and offers its own reset', async () => {
    const robot = Object.assign(robotController(), { selectMode: vi.fn() });
    robot.state.status = statusFixture();
    robot.currentStatus = robot.state.status;
    robot.state.status.manualOperations = [{
      payloadKind: 'motion', operationId: 131, operationRevision: 2, resident: true,
      state: 'intervention_required', progress: 0.16,
      terminalError: { code: 'fault_communication', details: {}, producer: 'kernel' }, stopEventId: null,
    }];
    const program = controller('succeeded', 'idle_after_reset');
    const openRobotControls = vi.fn();
    const open = await mountTransport(program, robot, <ProgramTransportControls
      enabled program={program} robot={robot} onOpenRobotControls={openRobotControls} />);
    const pressReset = () => open.press((props) => props.children === 'Reset'
      && String(props.className).startsWith('transport-reset'));
    vi.stubGlobal('requestAnimationFrame', () => 0);
    try {
      await pressReset();
      expect(open.mounted((props) => String(props.className).includes('transport-reset-manual'))).toBe(true);
      await open.press((props) => props.children === 'Go to Reset operation');
      expect(openRobotControls).toHaveBeenCalledOnce();
      expect(program.reset).not.toHaveBeenCalled();
      await pressReset();
      await open.press((props) => props.children === 'Reset Program');
      expect(program.reset).toHaveBeenCalledOnce();
    } finally { await open.unmount(); }
  });

  it('sends Reset stored values independently of Reload initial scene', async () => {
    for (const reload of [false, true]) {
      const program = controller('succeeded', 'idle_after_reset');
      program.state.applied!.program.blackboard = {
        namespaces: [],
        keys: [{ key: 'layer', type: 'int64', access: 'read_write', persistence: 'persistent', initial: 0 }],
      };
      vi.mocked(program.persistentValues.read).mockReturnValue(new Promise<never>(() => undefined));
      const open = await mountTransport(program);
      try {
        await open.press((props) => props.children === 'Reset'
          && String(props.className).startsWith('transport-reset'));
        if (reload) {
          await open.change((props) => props.name === 'reloadInitialScene', { target: { checked: true } });
        }
        await open.change((props) => props.name === 'resetStoredValues', { target: { checked: true } });
        await open.press((props) => props.children === 'Reset Program');
        expect(program.reset).toHaveBeenCalledWith({
          reloadInitialScene: reload, resetRobotPosition: false, resetStoredValues: true,
        });
      } finally {
        await open.unmount();
      }
    }
  });

  it('disables Reload initial scene, with the reason, while no applied Program is available', async () => {
    for (const applied of [true, false]) {
      const program = controller('succeeded', 'idle_after_reset');
      if (!applied) program.state.applied = null;
      const open = await mountTransport(program);
      try {
        await open.press((props) => props.children === 'Reset'
          && String(props.className).startsWith('transport-reset'));
        expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(true);
        const reload = (props: Record<string, unknown>) => props.name === 'reloadInitialScene';
        expect(open.mounted((props) => reload(props) && props.disabled === !applied)).toBe(true);
        expect(open.mounted((props) => reload(props) && props.checked === false)).toBe(true);
        const reason = 'No applied Program is available, so there is no initial scene to reload. Load a Scenario first.';
        expect(open.mounted((props) => props.className === 'toggle-control' && props.title === reason))
          .toBe(!applied);
        // The dialog sends what it shows (`resetSelectionApplied`): without an
        // applied Program, Reload stays unselected even if a change slips through.
        if (!applied) {
          await open.change(reload, { target: { checked: true } });
          expect(open.mounted((props) => reload(props) && props.checked === true)).toBe(false);
        }
      } finally {
        await open.unmount();
      }
    }
  });
});

describe('Halt', () => {
  const runningProgram = () => {
    const program = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    controls.executionSelections.groups[0].state = 'running';
    controls.executionSelections.groups[0].stopAllowed = true;
    program.state.controls = controls;
    return program;
  };
  const haltButton = (props: Record<string, unknown>) => String(props.className)
    .startsWith('danger-button transport-full-stop');
  const dialogOpen = (props: Record<string, unknown>) => props.id === 'program-halt-confirmation-title';
  const confirmButton = (props: Record<string, unknown>) => props.children === 'Halt Program';
  const text = (props: Record<string, unknown>) => [props.children].flat()
    .filter((child) => typeof child === 'string').join('');
  const waiting = (props: Record<string, unknown>) => props.role === 'status'
    && props.children === 'Waiting for all motion groups to stop…';
  const motionStopped = (props: Record<string, unknown>) => text(props).includes('Motion is stopped. ');
  const stopNotConfirmed = (props: Record<string, unknown>) => props.className === 'inline-message severity-error'
    && props.role === 'alert' && text(props).includes('Stop all not confirmed');

  it.each([true, false])('sends Stop all at once and then asks only about halting the Program (Stop all accepted=%s)', async (accepted) => {
    const program = runningProgram();
    // Even with another command pending, Halt is not refused.
    program.state.pending = 'reset';
    program.state.controlPending = 'runtime-scale';
    vi.mocked(program.stopAll).mockResolvedValue(accepted);
    const open = await mountTransport(program);
    try {
      await open.press(haltButton);
      await open.rerender();
      expect(program.stopAll).toHaveBeenCalledTimes(1);
      expect(program.stopMotion).not.toHaveBeenCalled();
      // A refused Stop all does not end the Halt: the question follows
      // and says so in the panel's error style.
      expect(open.mounted(dialogOpen)).toBe(true);
      expect(open.mounted(stopNotConfirmed)).toBe(!accepted);
      // Motion is still moving: the dialog says it is waiting, never that it stopped.
      expect(open.mounted(waiting)).toBe(true);
      expect(open.mounted(motionStopped)).toBe(false);
      expect(program.halt).not.toHaveBeenCalled();
      // The confirm button is clickable before all motion has stopped.
      expect(open.mounted((props) => confirmButton(props) && !props.disabled)).toBe(true);
      await open.press(confirmButton);
      expect(program.halt).toHaveBeenCalledTimes(1);
    } finally { await open.unmount(); }
  });

  it('Cancel leaves the Program held after its Stop all; a repeated Halt sends another', async () => {
    const program = runningProgram();
    const open = await mountTransport(program);
    try {
      await open.press(haltButton);
      await open.press((props) => props.children === 'Cancel');
      expect(program.halt).not.toHaveBeenCalled();
      await open.press(haltButton);
      expect(program.stopAll).toHaveBeenCalledTimes(2);
      expect(program.halt).not.toHaveBeenCalled();
    } finally { await open.unmount(); }
  });

  it('sends Stop all and asks when all Program motion is already stopped', async () => {
    const program = controller('intervention_required');
    program.state.controls = ordinaryMotionStopControls();
    const open = await mountTransport(program);
    try {
      await open.press(haltButton);
      // Stop all also stops manual moves: it is sent whatever the groups show.
      expect(program.stopAll).toHaveBeenCalledTimes(1);
      expect(open.mounted(dialogOpen)).toBe(true);
      expect(open.mounted(motionStopped)).toBe(true);
      expect(open.mounted(waiting)).toBe(false);
    } finally { await open.unmount(); }
  });

  it('names the refusal of Stop all in the dialog', async () => {
    const program = runningProgram();
    program.state.error = 'Owner refused the Stop.';
    vi.mocked(program.stopAll).mockResolvedValue(false);
    const open = await mountTransport(program);
    try {
      await open.press(haltButton);
      await open.rerender();
      expect(open.mounted((props) => stopNotConfirmed(props)
        && text(props).includes('Owner refused the Stop.'))).toBe(true);
      expect(open.mounted((props) => confirmButton(props) && !props.disabled)).toBe(true);
    } finally { await open.unmount(); }
  });

  it.each(['halting', 'stopping'] as const)('repeats Stop all and Halt while the run is %s', async (runState) => {
    const program = runningProgram();
    program.state.run!.state = runState;
    program.state.controls!.executionSelections.groups[0].state = 'stopping';
    const open = await mountTransport(program);
    try {
      expect(open.mounted((props) => haltButton(props) && !props.disabled)).toBe(true);
      // The All column's Stop is Stop all.
      await open.press((props) => String(props.className) === 'danger-button transport-group-stop'
        && !props.disabled);
      expect(program.stopAll).toHaveBeenCalledTimes(1);
      expect(program.stopMotion).not.toHaveBeenCalled();
      await open.press(haltButton);
      expect(program.stopAll).toHaveBeenCalledTimes(2);
      expect(open.mounted(dialogOpen)).toBe(true);
      await open.press(confirmButton);
      expect(program.halt).toHaveBeenCalledTimes(1);
    } finally { await open.unmount(); }
  });

  it('keeps the All column Stop (Stop all) and Halt available for a held run while it is stopping', () => {
    const program = runningProgram();
    program.state.run!.state = 'stopping';
    program.state.controls!.executionSelections.groups[0].state = 'held';
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    expect(markup).toMatch(/class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*>Stop<\/button>/);
    expect(markup).toMatch(/class="danger-button transport-full-stop transport-unique-control"(?![^>]*disabled)[^>]*>Halt<\/button>/);
  });

  it('shows the All column and Halt with no Program loaded; both stop the cell', async () => {
    const program = controller('succeeded', 'idle_after_reset');
    program.state.run = null;
    program.state.controls = null;
    program.state.applied = null;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    expect(markup).toContain('>All groups</span>');
    expect(markup).toMatch(/class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*title="Stop all motion in the cell, manual moves included, without resetting the Program\. Every group stays stopped until Resume\."[^>]*>Stop<\/button>/);
    expect(markup).toMatch(/class="transport-group-resume"[^>]*disabled=""[^>]*title="No Program is running\."/);
    expect(markup).toMatch(/class="transport-group-scale"[^>]*title="No Program is running\."/);
    expect(markup).not.toContain('program_run_not_active');
    expect(markup).toMatch(/class="danger-button transport-full-stop transport-unique-control"(?![^>]*disabled)[^>]*title="Stop all motion in the cell, then halt Program execution\."[^>]*>Halt<\/button>/);
    composerSettingsOverride.confirmHalt = false;
    const open = await mountTransport(program);
    try {
      await open.press((props) => String(props.className) === 'danger-button transport-group-stop');
      expect(program.stopAll).toHaveBeenCalledTimes(1);
      await open.press(haltButton);
      expect(program.stopAll).toHaveBeenCalledTimes(2);
      expect(program.halt).toHaveBeenCalledTimes(1);
    } finally {
      composerSettingsOverride.confirmHalt = null;
      await open.unmount();
    }
  });

  describe('enabled only when there is something to stop (OD-300)', () => {
    const allStop = /class="danger-button transport-group-stop"([^>]*)>(?:Stop|Stopping)<\/button>/;
    const halt = /class="danger-button transport-full-stop transport-unique-control"([^>]*)>(?:Halt|Halting)<\/button>/;
    const attributes = (markup: string, pattern: RegExp) => markup.match(pattern)?.[1] ?? '';
    const idleCell = () => {
      const program = controller('succeeded', 'idle_after_reset');
      program.state.run = null;
      program.state.controls = null;
      program.state.applied = null;
      return program;
    };
    const liveRobot = () => ({ ...robotController(), statusFeedCurrent: true });
    const render = (program: ProgramRuntimeController, robot: RobotControlController) => renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robot} />,
    );

    it('disables Stop all and Halt with nothing moving and no run, and says why', () => {
      const markup = render(idleCell(), liveRobot());
      expect(attributes(markup, allStop)).toContain('disabled=""');
      expect(attributes(markup, allStop)).toContain('title="Nothing is moving."');
      expect(attributes(markup, halt)).toContain('disabled=""');
      expect(attributes(markup, halt)).toContain('title="Nothing is running."');
    });

    it('keeps both enabled while the status feed is not current', () => {
      const markup = render(idleCell(), { ...robotController(), statusFeedCurrent: false });
      expect(attributes(markup, allStop)).not.toContain('disabled');
      expect(attributes(markup, halt)).not.toContain('disabled');
    });

    it('enables both for a manual move in the cell; Halt with no run is Stop all, without the question', async () => {
      const robot = liveRobot();
      const status = statusFixture();
      status.manualOperations = [{
        payloadKind: 'motion', operationId: 7, operationRevision: 1, resident: true,
        state: 'executing', progress: 0.2, terminalError: null, stopEventId: null,
      }];
      robot.currentStatus = status;
      const program = idleCell();
      const markup = render(program, robot);
      expect(attributes(markup, allStop)).not.toContain('disabled');
      expect(attributes(markup, halt)).not.toContain('disabled');
      const open = await mountTransport(program, robot);
      try {
        await open.press(haltButton);
        expect(program.stopAll).toHaveBeenCalledTimes(1);
        expect(program.halt).toHaveBeenCalledTimes(1);
        expect(open.mounted(dialogOpen)).toBe(false);
      } finally { await open.unmount(); }
    });

    it('keeps Halt, not Stop all, for a held run with nothing moving', () => {
      const program = runningProgram();
      program.state.run!.state = 'intervention_required';
      program.state.controls!.executionSelections.groups[0].state = 'held';
      const markup = render(program, liveRobot());
      expect(attributes(markup, allStop)).toContain('disabled=""');
      expect(attributes(markup, halt)).not.toContain('disabled');
    });

    it('enables both while Program motion runs', () => {
      const markup = render(runningProgram(), liveRobot());
      expect(attributes(markup, allStop)).not.toContain('disabled');
      expect(attributes(markup, halt)).not.toContain('disabled');
    });
  });

  describe('without confirmation', () => {
    afterEach(() => { composerSettingsOverride.confirmHalt = null; });

    it.each([true, false])('sends Stop all and then Halt at once, without waiting (Stop all accepted=%s)', async (accepted) => {
      composerSettingsOverride.confirmHalt = false;
      const program = runningProgram();
      const order: string[] = [];
      vi.mocked(program.stopAll).mockImplementation(async () => { order.push('stop_all'); return accepted; });
      vi.mocked(program.halt).mockImplementation(async () => { order.push('halt'); return true; });
      const open = await mountTransport(program);
      try {
        await open.press(haltButton);
        expect(open.mounted(dialogOpen)).toBe(false);
        expect(order).toEqual(['stop_all', 'halt']);
        expect(program.stopMotion).not.toHaveBeenCalled();
      } finally { await open.unmount(); }
    });
  });
});

describe('Pending flags after fast owner transitions', () => {
  it('offers Resume and Reset after Halt then Execute on a run whose motion is held', () => {
    // Execute after Halt: the resumed run is held again by its first tree
    // tick, so the projection goes from halted straight back to
    // intervention_required.
    const program = controller('intervention_required');
    program.state.controls = ordinaryMotionStopControls();
    program.state.controls.recoveryOffer = null;
    const resumed = program.state.run!;
    const halted = { ...resumed, state: 'halted' as const, runRevision: resumed.runRevision - 2 };
    program.state.pending = programPendingAfterProjection(
      'resume-halt', resumed, program.state.controls,
      { cycleGeneration: 1, state: 'running',
        programRunId: resumed.capture.programRunId, cycleClaimGeneration: 1 },
      halted,
      { cycleGeneration: 1, programRunId: halted.capture.programRunId,
        runRevision: halted.runRevision },
    );
    expect(program.state.pending).toBeNull();
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    expect(markup).toMatch(/class="transport-run transport-unique-control"[^>]*>Executing<\/button>/);
    expect(markup).not.toContain('Executing…');
    expect(markup).toMatch(/class="transport-group-resume"(?![^>]*disabled)[^>]*>Resume<\/button>/);
    expect(markup).toMatch(/class="transport-reset[^"]*"(?![^>]*disabled)[^>]*>Reset<\/button>/);
  });

  it('asks the Reset question once the run ends while Reset waits for motion to stop', async () => {
    const program = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    controls.executionSelections.groups[0].state = 'running';
    program.state.controls = controls;
    vi.mocked(program.stopMotion).mockResolvedValue(true);
    const open = await mountTransport(program);
    try {
      await open.press((props) => props.children === 'Reset'
        && String(props.className).startsWith('transport-reset'));
      await open.rerender();
      expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(false);
      // The run ended before its group was seen held.
      program.state.run = { ...program.state.run!, state: 'stopped' };
      program.cycleState = 'terminal_awaiting_reset';
      controls.executionSelections.groups[0].state = 'unavailable';
      await open.rerender();
      await open.rerender();
      expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(true);
    } finally { await open.unmount(); }
  });
});

describe('Per-hold Retry and Continue', () => {
  /** Two failure holds, left and right, each owning its own group; middle is owned by none. */
  function twoHolds(): ProgramRuntimeController {
    const program = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    const base = controls.executionSelections.groups[0];
    controls.executionSelections.groups = ['all', 'left', 'middle', 'right'].map((groupId) => ({
      ...base, groupId, resumeAllowed: true, resumeUnavailableReason: null,
    }));
    const holdOffer = (node: string, digit: string): CycleRecoveryOffer => ({
      ...ordinaryMotionStopOffer(),
      offerId: `sha256:${digit.repeat(64)}`,
      offerRevision: Number(digit),
      nodeInstanceId: node,
      recoveryClass: 'node_failure_pause',
      actions: [{
        actionId: 'retry_motion_from_current_state',
        requiresConfirmation: false, performsBackendReset: false,
        enabled: true, disabledReasonCode: null,
      }, {
        actionId: 'continue_with_failure',
        requiresConfirmation: true, performsBackendReset: false,
        enabled: true, disabledReasonCode: null,
      }],
    });
    controls.recoveryOffer = holdOffer('left.move', '1');
    controls.recoveryHolds = [
      { motionGroupIds: ['left'], interventionStopScope: 'own_groups', offer: holdOffer('left.move', '1') },
      { motionGroupIds: ['right'], interventionStopScope: 'own_groups', offer: holdOffer('right.move', '2') },
    ];
    program.state.controls = controls;
    return program;
  }

  it('renders Retry and a red Continue per owning hold and disables groups owned by none', () => {
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={twoHolds()} robot={robotController()} />,
    );
    expect(markup).toMatch(
      /class="transport-group-resume"(?![^>]*disabled)[^>]*title="Retry left.move and let its groups continue."[^>]*>Retry<\/button>/,
    );
    expect(markup).toMatch(
      /class="transport-group-resume"(?![^>]*disabled)[^>]*title="Retry right.move and let its groups continue."[^>]*>Retry<\/button>/,
    );
    expect(markup).toMatch(
      /class="transport-group-resume"[^>]*disabled=""[^>]*title="middle waits for held nodes left.move, right.move: Retry or Continue them first."[^>]*>Resume<\/button>/,
    );
    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*title="Continuing fails the node"[^>]*aria-label="Continue left: fail held node left.move"[^>]*>Continue<\/button>/,
    );
    expect(markup).toContain('aria-label="Continue right: fail held node right.move"');
    // Groups no hold owns keep their ordinary Stop.
    expect(markup.match(/>Continue<\/button>/g)).toHaveLength(2);
    expect(markup).toMatch(/class="danger-button transport-group-stop"[^>]*disabled=""[^>]*>Stop<\/button>/);

    // Continue the backend does not offer, or disables, keeps Stop or shows why.
    const noContinue = twoHolds();
    for (const hold of noContinue.state.controls!.recoveryHolds) {
      hold.offer.actions = hold.offer.actions.slice(0, 1);
    }
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={noContinue} robot={robotController()} />,
    )).not.toContain('>Continue</button>');
    const disabled = twoHolds();
    disabled.state.controls!.recoveryHolds[0].offer.actions[1] = {
      ...disabled.state.controls!.recoveryHolds[0].offer.actions[1],
      enabled: false, disabledReasonCode: 'recovery_close_not_eligible',
    };
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={disabled} robot={robotController()} />,
    )).toMatch(/class="danger-button transport-group-stop"[^>]*disabled=""[^>]*title="Continuing fails the node"[^>]*aria-label="Continue left/);
  });

  it('lets a hold in no named group own every group no other hold names (item 43)', () => {
    const program = twoHolds();
    const [left, right] = program.state.controls!.recoveryHolds;
    program.state.controls!.recoveryHolds = [
      { ...right, motionGroupIds: ['all'], interventionStopScope: 'all' },
      left,
    ];
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    // left stays with its own hold; middle and right go to the unnamed hold.
    expect(markup).toContain('aria-label="Continue left: fail held node left.move"');
    expect(markup).toContain('aria-label="Continue middle: fail held node right.move"');
    expect(markup).toContain('aria-label="Continue right: fail held node right.move"');
    expect(markup).not.toContain('waits for held');
    expect(markup.match(
      /title="Retry right.move and let the Program&#x27;s motion continue, except groups other held nodes own."[^>]*>Retry<\/button>/g,
    )?.length).toBeGreaterThanOrEqual(2);
  });

  it('gives a running group under a hold its ordinary Stop, without the waiting tooltip', () => {
    const program = twoHolds();
    const middle = program.state.controls!.executionSelections.groups
      .find((group) => group.groupId === 'middle')!;
    middle.state = 'running';
    middle.stopAllowed = true;
    middle.resumeAllowed = false;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    expect(markup).toMatch(
      /class="transport-group-resume"[^>]*disabled=""[^>]*title="middle motion is running\."[^>]*>Running<\/button>/,
    );
    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*title="Stop motion in middle without resetting the Program\."[^>]*>Stop<\/button>/,
    );
    expect(markup).not.toContain('middle waits for held');
  });

  it('keeps an operator Stop Retry on the group button, as before the per-hold change', () => {
    const stopped = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer!.actions = [{
      actionId: 'retry_motion_from_current_state', requiresConfirmation: false,
      performsBackendReset: false, enabled: true, disabledReasonCode: null,
    }, {
      actionId: 'reset_cycle', requiresConfirmation: true,
      performsBackendReset: true, enabled: true, disabledReasonCode: null,
    }];
    stopped.state.controls = controls;
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={stopped} robot={robotController()} />,
    );
    expect(markup).toMatch(
      /class="transport-group-resume"(?![^>]*disabled)[^>]*title="Retry root and let all the Program&#x27;s motion continue."[^>]*>Retry<\/button>/,
    );
    expect(markup).not.toContain('>Continue</button>');
    expect(markup).not.toContain('waits for held');
  });

  it('sends an operator Stop Retry for its own offer from the group button', async () => {
    const stopped = controller('intervention_required');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer!.actions = [{
      actionId: 'retry_motion_from_current_state', requiresConfirmation: false,
      performsBackendReset: false, enabled: true, disabledReasonCode: null,
    }];
    stopped.state.controls = controls;
    const transport = await mountTransport(stopped);
    try {
      await transport.press((props) => props.title === 'Retry root and let all the Program\'s motion continue.');
      expect(stopped.applyRecoveryAction).toHaveBeenCalledExactlyOnceWith(
        controls.recoveryOffer, 'retry_motion_from_current_state',
      );
    } finally {
      await transport.unmount();
    }
  });

  it('sends each group its own hold offer, and Continue only after confirmation', async () => {
    const program = twoHolds();
    const [left, right] = program.state.controls!.recoveryHolds;
    const transport = await mountTransport(program);
    try {
      await transport.press((props) => props.title === 'Retry right.move and let its groups continue.');
      await transport.press((props) => props.title === 'Retry left.move and let its groups continue.');
      expect(program.applyRecoveryAction).toHaveBeenNthCalledWith(1, right.offer, 'retry_motion_from_current_state');
      expect(program.applyRecoveryAction).toHaveBeenNthCalledWith(2, left.offer, 'retry_motion_from_current_state');

      // Continue asks first; Cancel sends nothing.
      await transport.press((props) => props['aria-label'] === 'Continue right: fail held node right.move');
      expect(program.applyRecoveryAction).toHaveBeenCalledTimes(2);
      await transport.press((props) => props.children === 'Cancel');
      expect(program.applyRecoveryAction).toHaveBeenCalledTimes(2);
      await transport.press((props) => props['aria-label'] === 'Continue right: fail held node right.move');
      await transport.press((props) => props.className === 'danger-button' && props.children === 'Continue');
      expect(program.applyRecoveryAction).toHaveBeenCalledTimes(3);
      expect(program.applyRecoveryAction).toHaveBeenLastCalledWith(right.offer, 'continue_with_failure');
    } finally {
      await transport.unmount();
    }
  });

  /** Both holds reserve robot.joint_1. */
  function heldWithAlarms(): ProgramRuntimeController {
    const program = twoHolds();
    const controls = program.state.controls!;
    for (const offer of [controls.recoveryOffer!, ...controls.recoveryHolds.map((hold) => hold.offer)]) {
      offer.participants = [{ operation_participant_id: 'p1', resource_ids: ['robot.joint_1'] }];
    }
    return program;
  }

  it('publishes the held failure and controls before the deferred progress count', async () => {
    const running = controller();
    const held = heldWithAlarms();
    held.state.run!.nodeStatuses = { root: 'held' };
    const offer = held.state.controls!.recoveryOffer!;
    offer.recoveryClass = 'failed_validation';
    offer.reason = { code: 'ik_failed', reason: 'native_ik_no_solution', details: null, origin: null };
    const robot = robotController();
    const view = (program: ProgramRuntimeController) => (
      <>
        <ProgramTransportControls enabled program={program} robot={robot} />
        <ProgramRuntimePanel enabled controller={program} recovery={{
          retry: { label: 'Retry', enabled: true, reason: null, run: vi.fn() },
          continue: null, reset: { label: 'Reset', enabled: true, reason: null, run: vi.fn() },
        }} />
      </>
    );
    const panel = await mountTransport(running, robot, view(running));
    try {
      const count = panel.texts.find((text) => text.nodeValue === '1 node running · 0 stopped');
      expect(count).toBeDefined();
      await panel.renderUrgent(view(held), () => {
        expect(panel.mounted((props) => props.className === 'program-recovery-cause'
          && props.children === 'Target unreachable: No IK solution found')).toBe(true);
        expect(panel.mounted((props) => props['aria-label'] === 'Continue left: fail held node left.move'
          && !props.disabled)).toBe(true);
        expect(count!.nodeValue).toBe('1 node running · 0 stopped');
      });
      expect(count!.nodeValue).toBe('0 nodes running · 1 stopped');
    } finally { await panel.unmount(); }
  });

  it('never gates Continue or Retry on alarm acknowledgement', () => {
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={heldWithAlarms()} robot={robotController()} />,
    );
    expect(markup).toMatch(
      /class="danger-button transport-group-stop"(?![^>]*disabled)[^>]*title="Continuing fails the node"[^>]*aria-label="Continue left/,
    );
  });

  it('shows the Recovery block cause first, with each command\'s reason', () => {
    const program = heldWithAlarms();
    const offer = program.state.controls!.recoveryOffer!;
    offer.recoveryClass = 'failed_validation' as typeof offer.recoveryClass;
    offer.reason = { code: 'ik_failed', details: null, origin: null };
    const command = (label: string, reason: string | null = null) => ({
      label, enabled: reason === null, reason, run: vi.fn(),
    });
    const markup = renderToStaticMarkup(
      <ProgramRuntimePanel
        enabled
        controller={program}
        recovery={{
          retry: command('Retry', 'Retry is unavailable: not allowed.'),
          continue: command('Continue'),
          reset: command('Reset'),
        }}
      />,
    );
    expect(markup).toContain('class="runtime-control-section program-recovery-failed"');
    expect(markup).toMatch(/<h3 id="runtime-recovery-title">Recovery<\/h3>.*<p class="program-recovery-cause">Target unreachable<\/p>/);
    const order = [
      'Fix the cause.',
      'Apply then Resets the run',
      '>Retry</button><span>Re-run the node.</span><span class="inline-message severity-error">Retry is unavailable: not allowed.',
      '>Continue</button><span>Fail the node; the Program tree handles the FAILURE.</span></div>',
      '>Reset</button><span>End the run.</span></div>',
      'Retry limit',
      'Stage a manual result (not available yet)',
    ].map((text) => markup.indexOf(text));
    expect(order.every((index) => index >= 0)).toBe(true);
    expect([...order].sort((left, right) => left - right)).toEqual(order);
    expect(markup).not.toContain('Acknowledge');
  });

  it('takes a held failure\'s cause from its offer while the cycle is still running', () => {
    // The live hold shape: the run waits for intervention, the cycle has no failure.
    const render = (recoveryClass: string) => {
      const program = heldWithAlarms();
      program.cycleState = 'running';
      program.cycleFailure = null;
      const offer = program.state.controls!.recoveryOffer!;
      offer.recoveryClass = recoveryClass;
      offer.reason = {
        code: 'ik_failed',
        reason: 'native_ik_no_solution',
        details: null,
        origin: null,
      };
      const command = (label: string) => ({ label, enabled: true, reason: null, run: vi.fn() });
      return renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} recovery={{
        retry: command('Retry'), continue: null, reset: command('Reset'),
      }} />);
    };
    const failed = render('failed_validation');
    expect(failed).toContain('class="runtime-control-section program-recovery-failed"');
    expect(failed).toContain(
      '<p class="program-recovery-cause">Target unreachable: No IK solution found</p>',
    );
    const stopped = render('ordinary_operator_stop');
    expect(stopped).toContain('class="runtime-control-section" aria-labelledby="runtime-recovery-title"');
    expect(stopped).not.toContain('program-recovery-cause');
  });

  it('shows the ROS network in the run information when it is known', async () => {
    vi.spyOn(api.execution, 'admittedSpeeds').mockReturnValue(new Promise(() => undefined));
    const program = controller('running');
    const robot = robotController();
    const rosDiscovery: RosDiscoveryStatus = {
      discovery: 'this_host', rmw: 'rmw_fastrtps_cpp', domainId: 0, hosts: [], peers: [],
      interface: null, shm: 'off', duplicatesCollapsed: false, peerKits: [],
    };
    for (const known of [rosDiscovery, undefined]) {
      const open = await mountTransport(program, robot, (
        <ProgramTransportControls enabled program={program} robot={robot} rosDiscovery={known} />
      ));
      try {
        const shown = () => open.mounted((props) => props.id === 'ros-network-title');
        expect(shown()).toBe(false);
        await open.press((props) => props['aria-label'] === 'Program run information');
        expect(shown()).toBe(known !== undefined);
      } finally { await open.unmount(); }
    }
    vi.restoreAllMocks();
  });

  it('runs the Recovery block commands through the Motion and Program panel handlers', async () => {
    vi.spyOn(api.execution, 'admittedSpeeds').mockReturnValue(new Promise(() => undefined));
    const program = heldWithAlarms();
    const [left] = program.state.controls!.recoveryHolds;
    const open = await mountTransport(program);
    try {
      await open.press((props) => props['aria-label'] === 'Program run information');
      await open.press((props) => props.type === 'button' && props.children === 'Retry'
        && props.title === undefined);
      expect(program.applyRecoveryAction).toHaveBeenLastCalledWith(
        program.state.controls!.recoveryOffer, 'retry_motion_from_current_state',
      );
      // Retry closes Program run details so the execution can be followed.
      const detailsShown = () => open.mounted((props) => props.id === 'program-run-details-title');
      expect(detailsShown()).toBe(false);
      await open.press((props) => props['aria-label'] === 'Program run information');
      // Continue asks with the Motion panel's confirmation; only confirming closes the details.
      await open.press((props) => props.type === 'button' && props.children === 'Continue'
        && props.title === undefined && props.className === 'danger-button');
      expect(program.applyRecoveryAction).toHaveBeenCalledTimes(1);
      expect(detailsShown()).toBe(true);
      await open.press((props) => props.className === 'danger-button' && props.children === 'Continue');
      expect(program.applyRecoveryAction).toHaveBeenLastCalledWith(left.offer, 'continue_with_failure');
      expect(detailsShown()).toBe(false);
      await open.press((props) => props['aria-label'] === 'Program run information');
      // Reset opens the Program panel's Reset confirmation.
      expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(false);
      await open.press((props) => props.children === 'Reset' && props.className === 'transport-reset');
      expect(open.mounted((props) => props.id === 'program-reset-confirmation-title')).toBe(true);
    } finally {
      await open.unmount();
      vi.restoreAllMocks();
    }
  });
});

describe('Recovery class label', () => {
  const offer = (recoveryClass: string, code: string, reason: string | null = null) => ({
    recoveryClass,
    reason: {
      code,
      ...(reason === null ? {} : { reason }),
      details: null,
      origin: null,
    },
  });

  it('names a lost-feedback runtime-monitor Stop by its reason, not as a collision', () => {
    // Live incident 2026-10-29: the class stays runtime_collision; only the label differs.
    expect(recoveryClassLabel(offer('runtime_collision', 'runtime_monitor_observation_lost')))
      .toBe('Robot position feedback lost');
    expect(recoveryClassLabel(
      offer('runtime_collision', 'operation_failed', 'runtime_monitor_observation_lost'),
    )).toBe('Robot position feedback lost');
  });

  it('names a checks-stopped runtime-monitor Stop by its reason, not as a collision', () => {
    // OD-217: the deadman's Stop keeps the runtime_collision class.
    expect(recoveryClassLabel(offer('runtime_collision', 'runtime_monitor_checks_stopped')))
      .toBe('Collision checks stopped');
    expect(recoveryClassLabel(
      offer('runtime_collision', 'operation_failed', 'runtime_monitor_checks_stopped'),
    )).toBe('Collision checks stopped');
  });

  it('names a component fault Stop by its reason, not as a collision', () => {
    // OD-379: the fault Stop keeps the runtime_collision class.
    expect(recoveryClassLabel(offer('runtime_collision', 'component_fault', 'component_fault')))
      .toBe('A component fault stopped motion');
  });

  it('keeps the class label for an actual collision and other classes', () => {
    expect(recoveryClassLabel(offer('runtime_collision', 'execution_aborted', 'runtime_collision_fault')))
      .toBe('Runtime collision');
    expect(recoveryClassLabel(offer('node_failure_pause', 'runtime_monitor_observation_lost')))
      .toBe('Node failure pause');
  });
});


describe('Active TCP Resume confirmation', () => {
  function setup() {
    const program = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    controls.runRevision = program.state.run!.runRevision;
    const group = controls.executionSelections.groups[0];
    group.state = 'running';
    group.heldNodeCount = 0;
    group.ordinaryHeldNodeCount = 0;
    program.state.controls = controls;
    const binding = program.state.applied!.programBinding;
    binding.target_bindings.push({ ...targetBinding('robot-a', 'arm'), robot_tcps: [] });
    const robot = robotController();
    const status = robot.currentStatus!;
    robot.tcpResumeConnectionLost = false; robot.tcpResumeFresh = true; robot.tcpResumeStatus = status;
    robot.tcpResumeCycle = { run: program.state.run, runtimeControls: controls } as unknown as
      NonNullable<RobotControlController['tcpResumeCycle']>;
    status.graphRevision = program.state.run!.capture.graphRevision;
    status.retainedBundleId = program.state.run!.capture.retainedBundleId;
    return { program, robot, group, status };
  }

  it('offers Cancel and Resume after a held robot TCP changes', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      const motion = status.directControlTargets[0];
      motion.activeTcp = { ...motion.activeTcp!, entry: {
        componentId: 'robot-a', targetId: 'arm', frameComponentId: 'robot-a', frameRoleId: 'flange',
      }, display: 'robot-a.flange', sequence: 2 };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      await transport.press((p) => p.children === 'Cancel');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      await transport.press((p) => p.className === 'transport-group-resume');
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });

  it('updates the dialog when a displayed TCP changes and another robot changes', async () => {
    const { program, robot, group, status } = setup();
    const second = structuredClone(status.directControlTargets[0]);
    second.controllableComponentId = 'robot-b';
    second.activeTcp!.entry!.componentId = 'robot-b';
    second.activeTcp!.display = 'robot-b.tcp';
    status.directControlTargets.push(second);
    program.state.applied!.programBinding.target_bindings.push({ ...targetBinding('robot-b', 'arm'), robot_tcps: [] });
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      const first = status.directControlTargets[0];
      first.activeTcp = { ...first.activeTcp!, entry: null, display: null, sequence: 1 };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      first.activeTcp = { ...first.activeTcp!, entry: {
        componentId: 'robot-a', targetId: 'arm', frameComponentId: 'robot-a', frameRoleId: 'flange',
      }, display: 'robot-a.flange', sequence: 2 };
      second.activeTcp = { ...second.activeTcp!, entry: null, display: null, sequence: 1 };
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      expect(transport.mounted((p) => Array.isArray(p.children)
        && p.children.every((child) => typeof child === 'string')
        && JSON.stringify(p.children) === JSON.stringify([
        'robot-a', ': Active TCP is now ', 'robot-a.flange', ' (was ', 'robot-a.tcp', ').',
      ]))).toBe(true);
      expect(transport.mounted((p) => Array.isArray(p.children)
        && p.children.every((child) => typeof child === 'string')
        && JSON.stringify(p.children) === JSON.stringify([
        'robot-b', ': Active TCP is now ', 'No TCP', ' (was ', 'robot-b.tcp', ').',
      ]))).toBe(true);
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('updates a multi-robot dialog when one current value becomes unavailable', async () => {
    const { program, robot, group, status } = setup();
    const second = structuredClone(status.directControlTargets[0]);
    second.controllableComponentId = 'robot-b';
    second.activeTcp!.entry!.componentId = 'robot-b';
    second.activeTcp!.display = 'robot-b.tcp';
    status.directControlTargets.push(second);
    program.state.applied!.programBinding.target_bindings.push({ ...targetBinding('robot-b', 'arm'), robot_tcps: [] });
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      const first = status.directControlTargets[0];
      first.activeTcp = { ...first.activeTcp!, entry: null, display: null, sequence: 1 };
      second.activeTcp = { ...second.activeTcp!, entry: null, display: null, sequence: 1 };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      second.activeTcp = null;
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      expect(transport.mounted((p) => Array.isArray(p.children)
        && p.children.every((child) => typeof child === 'string')
        && JSON.stringify(p.children) === JSON.stringify([
        'robot-a', ': Active TCP is now ', 'No TCP', ' (was ', 'robot-a.tcp', ').',
      ]))).toBe(true);
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('keeps the dialog and explains when Resume is no longer available', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 1,
      };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      group.resumeAllowed = false;
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      expect(transport.mounted((p) => p.children === 'Resume is no longer available.')).toBe(true);
      group.resumeAllowed = true;
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeMotion).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('does not mistake mixed Ready and running work for an ordinary hold', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'mixed'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 0;
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });

  it('retains a held TCP baseline while the held count is unknown', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      group.ordinaryHeldNodeCount = null;
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      expect(transport.mounted((p) => p.children === 'Cancel')).toBe(true);
    } finally { await transport.unmount(); }
  });

  it('does not infer a current hold from retained controls when the current cycle is unavailable', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      robot.tcpResumeCycle = null;
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });

  it('does not reuse a hold baseline after the connection is lost', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      robot.tcpResumeConnectionLost = true; robot.tcpResumeFresh = false;
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      robot.tcpResumeConnectionLost = false; robot.tcpResumeFresh = true;
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });

  it('discards the baseline if loss and reconnection occur between renders', async () => {
    const { program, robot, group, status } = setup();
    let transportStatus = 'connected';
    let onShellChange = () => {};
    robot.controlSource = {
      getShellSnapshot: () => ({ transportStatus }),
      subscribeShell: (listener: () => void) => { onShellChange = listener; return () => {}; },
      getCellState: () => ({ components: null, latch: null, io: null, readiness: null }),
      subscribeCellState: () => () => {},
    } as unknown as RobotControlController['controlSource'];
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      const { act } = await import('react');
      await act(() => {
        transportStatus = 'disconnected'; onShellChange();
        transportStatus = 'connected'; onShellChange();
      });
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });

  it('keeps the first hold baseline for a locally pending Run', async () => {
    const { program, robot, group, status } = setup();
    const run = program.state.run;
    program.state.run = null;
    program.state.pending = 'run';
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      program.state.run = run;
      program.state.pending = null;
      await transport.rerender();
      const motion = status.directControlTargets[0];
      motion.activeTcp = { ...motion.activeTcp!, entry: {
        componentId: 'robot-a', targetId: 'arm', frameComponentId: 'robot-a', frameRoleId: 'flange',
      }, display: 'robot-a.flange', sequence: 2 };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).not.toHaveBeenCalled();
      expect(transport.mounted((p) => p.children === 'Cancel')).toBe(true);
    } finally { await transport.unmount(); }
  });

  it('does not prompt when the page first observes an already-held run', async () => {
    const { program, robot, group, status } = setup();
    group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
    const transport = await mountTransport(program, robot);
    try {
      const motion = status.directControlTargets[0];
      motion.activeTcp = { ...motion.activeTcp!, entry: {
        componentId: 'robot-a', targetId: 'arm', frameComponentId: 'robot-a', frameRoleId: 'flange',
      }, display: 'robot-a.flange', sequence: 2 };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });
});

describe('Active TCP confirmation for halted Program and ready group', () => {
  function markHalted(program: ProgramRuntimeController) {
    program.state.run!.state = 'halted';
    // The backend's readiness for a halted run.
    program.readiness = { can_execute: false, can_resume: true, motion_clear: true, blocked_reasons: [] };
    for (const group of program.state.controls!.executionSelections.groups) {
      group.state = 'unavailable';
      group.ordinaryHeldNodeCount = null;
    }
  }

  function setup() {
    const program = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    controls.runRevision = program.state.run!.runRevision;
    controls.executionSelections.groups[0].state = 'running';
    controls.executionSelections.groups[0].heldNodeCount = 0;
    controls.executionSelections.groups[0].ordinaryHeldNodeCount = 0;
    program.state.controls = controls;
    program.state.applied!.programBinding.target_bindings.push({ ...targetBinding('robot-a', 'arm'), robot_tcps: [] });
    const robot = robotController();
    const status = robot.currentStatus!;
    robot.tcpResumeConnectionLost = false; robot.tcpResumeFresh = true; robot.tcpResumeStatus = status;
    robot.tcpResumeCycle = { run: program.state.run, runtimeControls: controls } as unknown as
      NonNullable<RobotControlController['tcpResumeCycle']>;
    status.graphRevision = program.state.run!.capture.graphRevision;
    status.retainedBundleId = program.state.run!.capture.retainedBundleId;
    return { program, robot, group: controls.executionSelections.groups[0], status };
  }

  it('confirms before resuming a halted Program', async () => {
    const { program, robot, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      markHalted(program);
      await transport.rerender();
      const motion = status.directControlTargets[0];
      motion.activeTcp = { ...motion.activeTcp!, entry: null, display: null, sequence: 2 };
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      expect(program.resumeHalt).not.toHaveBeenCalled();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('refreshes changed Halt TCP values before resuming', async () => {
    const { program, robot, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      markHalted(program);
      await transport.rerender();
      const motion = status.directControlTargets[0];
      motion.activeTcp = { ...motion.activeTcp!, entry: null, display: null, sequence: 1 };
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      motion.activeTcp = { ...motion.activeTcp!, entry: {
        componentId: 'robot-a', targetId: 'arm', frameComponentId: 'robot-a', frameRoleId: 'flange',
      }, display: 'robot-a.flange', sequence: 2 };
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeHalt).not.toHaveBeenCalled();
      expect(transport.mounted((p) => Array.isArray(p.children)
        && p.children.every((child) => typeof child === 'string')
        && JSON.stringify(p.children) === JSON.stringify([
        'robot-a', ': Active TCP is now ', 'robot-a.flange', ' (was ', 'robot-a.tcp', ').',
      ]))).toBe(true);
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('resumes normally if the TCP returns to its hold baseline while the dialog is open', async () => {
    const { program, robot, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      markHalted(program);
      await transport.rerender();
      const motion = status.directControlTargets[0];
      const initial = structuredClone(motion.activeTcp!);
      motion.activeTcp = { ...initial, entry: null, display: null, sequence: 1 };
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      motion.activeTcp = { ...initial, sequence: 2 };
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('skips the Halt TCP dialog when the current TCP becomes unavailable', async () => {
    const { program, robot, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      markHalted(program);
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      robot.tcpResumeStatus = null;
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('skips the Halt TCP dialog after an execution owner replacement', async () => {
    const { program, robot, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      markHalted(program);
      await transport.rerender();
      status.applicationStartId = 'new-owner';
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null,
        applicationStartId: 'new-owner', sequence: 2,
      };
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('skips the Halt TCP dialog when the page first observes an already halted run', async () => {
    const { program, robot, status } = setup();
    markHalted(program);
    const transport = await mountTransport(program, robot);
    try {
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('resumes normally if the TCP becomes unavailable after the dialog opens', async () => {
    const { program, robot, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      markHalted(program);
      await transport.rerender();
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      await transport.rerender();
      await transport.press((p) => typeof p.className === 'string' && p.className.includes('transport-run'));
      expect(program.resumeHalt).not.toHaveBeenCalled();
      robot.tcpResumeStatus = null;
      await transport.rerender();
      await transport.press((p) => p.children === 'Resume' && p.className === 'primary-action');
      expect(program.resumeHalt).toHaveBeenCalledOnce();
    } finally { await transport.unmount(); }
  });

  it('does not prompt when Run releases an unheld ready group', async () => {
    const { program, robot, group, status } = setup();
    const transport = await mountTransport(program, robot);
    try {
      group.state = 'held'; group.heldNodeCount = 1; group.ordinaryHeldNodeCount = 1;
      await transport.rerender();
      group.state = 'ready'; group.heldNodeCount = 0; group.ordinaryHeldNodeCount = 0;
      status.directControlTargets[0].activeTcp = {
        ...status.directControlTargets[0].activeTcp!, entry: null, display: null, sequence: 2,
      };
      await transport.rerender();
      await transport.press((p) => p.className === 'transport-group-resume');
      expect(program.resumeMotion).toHaveBeenCalledWith(['all']);
    } finally { await transport.unmount(); }
  });
});

describe('Operator questions (OD-342)', () => {
  function question(patch: Partial<ProgramOperatorQuestion> = {}): ProgramOperatorQuestion {
    return {
      schemaVersion: 'manyforge.program_operator_question.v1',
      offerId: `sha256:${'7'.repeat(64)}`,
      offerRevision: 3,
      programRunId: 1,
      nodeInstanceId: 'ask_bin_full',
      nodeAttemptId: 41,
      message: 'Bin is full. Empty it, then choose.',
      severity: 'warning',
      options: [
        { optionId: 'continue', label: 'Bin emptied, continue', result: 'success' },
        { optionId: 'abort', label: 'Abort this cycle', result: 'failure' },
      ],
      holdMotionGroupIds: ['left_arm'],
      ...patch,
    };
  }

  function asking(questions: ProgramOperatorQuestion[]): ProgramRuntimeController {
    const program = controller('running');
    const controls = ordinaryMotionStopControls();
    controls.recoveryOffer = null;
    controls.operatorQuestions = questions;
    program.state.controls = controls;
    return program;
  }

  it('shows each open question with its message, severity, node, held groups and options', () => {
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={asking([
      question(),
      question({
        offerId: `sha256:${'8'.repeat(64)}`, nodeInstanceId: 'ask_tool', severity: 'fault',
        message: 'Tool lost.', holdMotionGroupIds: [],
      }),
    ])} />);
    expect(markup).toContain('<p class="inline-message severity-warning">Bin is full. Empty it, then choose.</p>');
    expect(markup).toContain('<p class="inline-message severity-error">Tool lost.</p>');
    expect(markup).toContain('Warning · node <code>ask_bin_full</code>');
    expect(markup).toContain('Fault · node <code>ask_tool</code>');
    expect(markup).toContain('Holds motion left_arm: stopped until Run, also after the answer.');
    expect(markup.match(/Holds motion/g)).toHaveLength(1);
    expect(markup).toMatch(/<button type="button">Bin emptied, continue<\/button>/);
    expect(markup).toMatch(/<button type="button" class="danger-button"[^>]*>Abort this cycle<\/button>/);
    expect(markup.match(/>Question<\/h3>/g)).toHaveLength(2);
  });

  it('raises each open question as a notice answered from its actions', () => {
    const program = asking([question()]);
    const notices = deriveTransportGuidance({
      enabled: true, program, robot: robotController(), motionActive: false, onReviewProgramRecovery: vi.fn(),
    });
    const notice = notices.find((row) => row.id === `program.question.${question().offerId}`);
    expect(notice).toMatchObject({ severity: 'warning', title: 'Question from ask_bin_full' });
    expect(notice?.message).toContain('Holds motion left_arm until Run.');
    expect(notice?.actions?.map((action) => action.label)).toEqual(['Bin emptied, continue', 'Abort this cycle']);
    notice?.actions?.[0].run();
    expect(program.answerOperatorQuestion).toHaveBeenCalledWith(question(), 'continue');
  });

  it('disables the options while a control command is pending', () => {
    const program = asking([question()]);
    program.state.controlPending = `recovery:${question().offerId}:continue`;
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />);
    expect(markup).toMatch(/<button type="button" disabled="">Bin emptied, continue…<\/button>/);
    expect(markup).toMatch(/class="danger-button" disabled=""[^>]*>Abort this cycle<\/button>/);
  });

  it('disables the options with the Composer refusal, as for Retry', () => {
    const program = asking([question()]);
    program.composerRefusalReason = 'Apply or Discard first: unapplied changes in Program.';
    const markup = renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />);
    expect(markup).toMatch(
      /<button type="button" disabled="" title="Apply or Discard first: unapplied changes in Program\.">Bin emptied, continue<\/button>/,
    );
    expect(markup).toMatch(/class="danger-button" disabled="" title="Apply or Discard first[^"]*">Abort this cycle<\/button>/);
  });

  it('answers with the option as the action of the question offer', async () => {
    const asked = question();
    const program = asking([asked]);
    const panel = await mountTransport(program, robotController(),
      <ProgramRuntimePanel enabled controller={program} />);
    try {
      await panel.press((props) => props.children === 'Abort this cycle');
      expect(program.answerOperatorQuestion).toHaveBeenCalledExactlyOnceWith(asked, 'abort');
      expect(program.applyRecoveryAction).not.toHaveBeenCalled();
    } finally {
      await panel.unmount();
    }
  });

  it('names the open exchange only while the Program is stopping', () => {
    const program = controller('running');
    program.state.run!.nodeWaitValues = {
      exchange: { kind: 'data_exchange', componentId: 'camera', operation: 'inspect', observedAtUtcNs: '1795514400000000500' },
    };
    const notice = () => deriveTransportGuidance({
      enabled: true, program, robot: robotController(), motionActive: false, onReviewProgramRecovery: vi.fn(),
    }).find((row) => row.id === 'program.waiting');
    expect(notice()).toBeUndefined();
    program.state.run!.state = 'stopping';
    expect(notice()).toMatchObject({ title: 'Stopping', pinnedLines: ['Waiting for camera inspect'] });
    program.state.run!.nodeWaitValues = {};
    expect(notice()).toBeUndefined();
  });

  it('names what the running Program waits for (OD-354)', () => {
    const program = controller('running');
    program.state.applied!.program.tree = {
      node_id: 'control.parallel', instance_id: 'root', parameters: {}, children: [
        { node_id: 'logic.wait_for_value', instance_id: 'robot_1_wait_cycle_on', children: [],
          parameters: { key: 'cell.cycle_on', operator: '==', value: true } },
        { node_id: 'logic.wait_for_value', instance_id: 'loader_wait_cycle_on', children: [],
          parameters: { key: 'cell.cycle_on', operator: '==', value: true } },
      ],
    };
    program.state.run!.nodeStatuses = { root: 'running', robot_1_wait_cycle_on: 'running', loader_wait_cycle_on: 'running' };
    const notices = deriveTransportGuidance({
      enabled: true, program, robot: robotController(), motionActive: false, onReviewProgramRecovery: vi.fn(),
    });
    expect(notices.find((notice) => notice.id === 'program.waiting')).toMatchObject({
      severity: 'info',
      title: 'Waiting',
      pinnedLines: ['cell.cycle_on == true — robot_1_wait_cycle_on, loader_wait_cycle_on'],
    });
    // An input wait shows its input's pushed value.
    program.state.applied!.program.tree.children.push({ node_id: 'io.wait_for_input', instance_id: 'wait_part',
      children: [], parameters: { signal: { component_id: 'io', signal_name: 'DI1' }, expected_value: true } });
    program.state.run!.nodeStatuses = { ...program.state.run!.nodeStatuses, wait_part: 'running' };
    expect(deriveTransportGuidance({
      enabled: true, program, robot: robotController(), motionActive: false, onReviewProgramRecovery: vi.fn(),
      io: [{ signal_id: 'io/DI1', value: false, source: 'device', age_ns: 4e10, fresh: false }],
    }).find((notice) => notice.id === 'program.waiting')?.pinnedLines).toEqual([
      'cell.cycle_on == true — robot_1_wait_cycle_on, loader_wait_cycle_on',
      'input io/DI1 = true · now false (stale) — wait_part',
    ]);
    // A v6 status: how long each wait has run and the key value the runner read.
    program.state.run!.nodeRunningSinceUtcNs = { loader_wait_cycle_on: '1795514400000000000', wait_part: '1795514430000000000' };
    program.state.run!.nodeWaitValues = { loader_wait_cycle_on: { kind: 'key', key: 'cell.cycle_on', value: false } };
    expect(deriveTransportGuidance({
      enabled: true, program, robot: robotController(), motionActive: false, onReviewProgramRecovery: vi.fn(),
      nowMs: 1_795_514_440_500,
    }).find((notice) => notice.id === 'program.waiting')?.pinnedLines).toEqual([
      'cell.cycle_on == true · now false · 40 s — robot_1_wait_cycle_on, loader_wait_cycle_on',
      'input io/DI1 = true · 10 s — wait_part',
    ]);
    program.state.run!.nodeStatuses = { root: 'running', robot_1_wait_cycle_on: 'success', loader_wait_cycle_on: 'success' };
    expect(deriveTransportGuidance({
      enabled: true, program, robot: robotController(), motionActive: false, onReviewProgramRecovery: vi.fn(),
    }).some((notice) => notice.id === 'program.waiting')).toBe(false);
  });

  it('shows a group a Program node stopped as waiting for Run', () => {
    const program = asking([]);
    const group = program.state.controls!.executionSelections.groups[0];
    group.stoppedBy = 'program';
    group.stoppedByNodeInstanceId = 'stop_left';
    const markup = renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    );
    expect(markup).toContain('Stopped by Program node stop_left · waits for Run');
    expect(markup).toContain(`${group.groupId} · by Program`);
    group.stoppedBy = null;
    group.stoppedByNodeInstanceId = null;
    expect(renderToStaticMarkup(
      <ProgramTransportControls enabled program={program} robot={robotController()} />,
    )).not.toContain('Stopped by Program node');
  });

  it('names the question, answer and group-Stop events in the runtime-control history', () => {
    expect(programOperatorAuditText({
      eventRevision: 5,
      kind: 'program_operator_choice_requested',
      facts: {
        node_instance_id: 'ask_bin_full', node_attempt_id: 41, severity: 'warning',
        message: 'Bin is full.', option_ids: ['continue', 'abort'], hold_motion_group_ids: ['left_arm'],
      },
    })).toBe('Question on ask_bin_full (warning): Bin is full. · options continue, abort · holds motion left_arm');
    expect(programOperatorAuditText({
      eventRevision: 6,
      kind: 'program_operator_choice_requested',
      facts: {
        node_instance_id: 'ask', node_attempt_id: 1, severity: 'info',
        message: 'Go?', option_ids: ['yes', 'no'], hold_motion_group_ids: [],
      },
    })).toBe('Question on ask (info): Go? · options yes, no');
    expect(programOperatorAuditText({
      eventRevision: 7,
      kind: 'program_operator_choice_answered',
      facts: {
        node_instance_id: 'ask_bin_full', node_attempt_id: 41, option_id: 'abort',
        label: 'Abort this cycle', result: 'failure', request_key: 'ab'.repeat(16), source_label: 'operator_ui',
      },
    })).toBe('Answer on ask_bin_full: Abort this cycle (failure)');
    expect(programOperatorAuditText({
      eventRevision: 8,
      kind: 'program_operator_choice_answered',
      facts: {
        node_instance_id: 'ask', node_attempt_id: 1, option_id: 'yes',
        label: 'Yes', result: 'success', request_key: 'cd'.repeat(16), source_label: 'operator_ui',
      },
    })).toBe('Answer on ask: Yes');
    expect(programOperatorAuditText({
      eventRevision: 9,
      kind: 'program_motion_groups_stopped',
      facts: { node_instance_id: 'stop_left', node_attempt_id: 2, group_ids: ['left_arm', 'right_arm'] },
    })).toBe('Program node stop_left stopped motion left_arm, right_arm · waits for Run');
    expect(programOperatorAuditText({
      eventRevision: 10, kind: 'program_node_simulation_not_playing', facts: { node_instance_id: 'move' },
    })).toBeNull();
  });

  it('renders the operator events in the runtime-control events list', () => {
    const program = asking([]);
    const controls = program.state.controls!;
    controls.runtimeControls = {
      audit: [{
        eventRevision: 1,
        kind: 'program_motion_groups_stopped',
        facts: { node_instance_id: 'stop_left', node_attempt_id: 2, group_ids: ['left_arm'] },
      }],
    } as unknown as typeof controls.runtimeControls;
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={program} />))
      .toContain('Program node stop_left stopped motion left_arm · waits for Run');
  });
});


describe('Program keys: current run values (OD-353)', () => {
  it('formats each value per type and names a missing or omitted one', () => {
    expect(runKeyValueText({ key: 'count', type: 'int64', valueState: 'value', value: 2 })).toBe('2');
    expect(runKeyValueText({
      key: 'pick', type: 'stored_pose', valueState: 'value',
      value: {
        frame_ref: { kind: 'cell' }, position_m: [0.1, 0.2, 0.3],
        orientation: { xyzw: [0, 0, 0, 1] },
      },
    })).toBe('cell · [0.1, 0.2, 0.3] m');
    expect(runKeyValueText({ key: 'label', type: 'string', valueState: 'no_value' })).toBe('no value');
    expect(runKeyValueText({ key: 'reply', type: 'model_response', valueState: 'omitted' }))
      .toBe('too large to show');
  });

  it('shows the values section in the Keys panel and says when no run is active', () => {
    const idle = controller('running');
    idle.state.run = null;
    const markup = renderToStaticMarkup(<KeysWithViewer controller={idle} />);
    expect(markup).toContain('Key values');
    expect(markup).toContain('No run is active.');
    expect(idle.readRunKeyValues).not.toHaveBeenCalled();
    // The values belong to the Keys panel, not to the run details.
    expect(renderToStaticMarkup(<ProgramRuntimePanel enabled controller={controller('running')} />))
      .not.toContain('Key values');
  });

  it('shares reads across Keys and viewer, tracks value-only changes and clears targets between runs', async () => {
    const created: Record<string, unknown>[] = [];
    const document: Record<string, unknown> = {
      nodeType: 9, activeElement: null, defaultView: {},
      addEventListener: () => undefined, removeEventListener: () => undefined,
      createTextNode: (text: string) => ({ nodeType: 3, nodeValue: text, ownerDocument: document }),
    };
    const node = (tag: string): Record<string, unknown> => {
      const element: Record<string, unknown> = {
        nodeType: 1, nodeName: tag.toUpperCase(), tagName: tag.toUpperCase(),
        namespaceURI: 'http://www.w3.org/1999/xhtml', ownerDocument: document, style: {}, options: [],
        addEventListener: () => undefined, removeEventListener: () => undefined,
        appendChild: () => undefined, insertBefore: () => undefined, removeChild: () => undefined,
        setAttribute: () => undefined, removeAttribute: () => undefined,
      };
      created.push(element);
      return element;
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
    const props = (element: Record<string, unknown>) => element[
      Object.keys(element).find((name) => name.startsWith('__reactProps$'))!] as Record<string, unknown>;
    const cells = () => created
      .filter((element) => element.tagName === 'TD')
      .filter((element) => Object.keys(element).some((name) => name.startsWith('__reactProps$')))
      .map((element) => props(element).children);

    const targets = () => props(created.find((el) => el.tagName === 'OUTPUT')!).children;
    const program = controller();
    const run = program.state.run!;
    const reads: { signal?: AbortSignal; finish: (keys: ProgramRunKeyValues['keys']) => void }[] = [];
    program.readRunKeyValues = (programRunId, signal) => new Promise((resolve) => {
      reads.push({
        signal,
        finish: (keys) => resolve({ programRunId, runRevision: 4, nodeStatusRevision: 2, keys }),
      });
    });
    const target = (key: string, value: string) => ({
      key, type: 'scene_resource', valueState: 'value' as const, value,
    });
    const { act } = await import('react');
    const { createRoot } = await import('react-dom/client');
    const root = createRoot(node('div') as unknown as Element);
    const render = (open: boolean) => act(() => {
      root.render(<KeysWithViewer controller={program} open={open} />);
    });
    try {
      await render(false);
      expect(reads).toHaveLength(0);
      await render(true);
      expect(reads).toHaveLength(1);
      await act(async () => reads[0]!.finish([{ key: 'count', type: 'int64', valueState: 'value', value: 2 }]));
      expect(cells()).toContain('2');
      await render(false);
      program.state.applied!.program.blackboard = {
        namespaces: [],
        keys: [{ key: 'part', type: 'scene_resource', access: 'read_write', persistence: 'run' }],
      };
      await render(false);
      expect(reads).toHaveLength(2);
      await render(true);
      expect(reads).toHaveLength(2);
      await act(async () => reads[1]!.finish([
        target('part', 'green'), target('other', 'red'), target('duplicate', 'green'),
        { key: 'label', type: 'string', valueState: 'value', value: 'blue' },
        { key: 'unset', type: 'scene_resource', valueState: 'no_value' },
        { key: 'large', type: 'scene_resource', valueState: 'omitted' },
      ]));
      expect(targets()).toBe('green,red');
      expect(cells()).toContain('green');
      run.valuesRevision++;
      await render(true);
      expect(reads).toHaveLength(3);
      expect(targets()).toBe('green,red');
      await act(async () => reads[2]!.finish([target('part', 'blue')]));
      expect(targets()).toBe('blue');
      expect(cells()).toContain('blue');

      for (const state of ['failed', 'stopped', 'succeeded'] as const) {
        run.state = state;
        run.runRevision++;
        await render(false);
        expect(targets()).toBe('blue');
        await act(async () => reads.at(-1)!.finish([target('part', 'blue')]));
        expect(targets()).toBe('blue');
      }
      run.nodeStatusRevision++;
      await render(false);
      const old = reads.at(-1)!;
      program.state.run = { ...run, capture: { ...run.capture, programRunId: 2 } };
      await render(false);
      expect(targets()).toBe('');
      expect(old.signal?.aborted).toBe(true);
      await act(async () => old.finish([target('part', 'green')]));
      expect(targets()).toBe('');
      await act(async () => reads.at(-1)!.finish([target('part', 'orange')]));
      expect(targets()).toBe('orange');
      const count = reads.length;
      program.state.run = null;
      await render(false);
      expect(targets()).toBe('');
      expect(reads).toHaveLength(count);
    } finally {
      await act(() => { root.unmount(); });
      vi.unstubAllGlobals();
    }
  });
});
