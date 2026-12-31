import { StrictMode, act, createElement } from 'react';
import { afterEach, describe, expect, it, vi } from 'vitest';
import localDeltaFixture from '../../../../manyforge_headless_api/tests/fixtures/control-v2-local-delta.json';

import { isaacJointStreamNotices } from '../state/isaacJointStreamNotices';
import type { ComposerHeadlessState } from '../types/headless';
import { parseComposerHeadlessState } from '../api/parsers/headless';
import { deriveTransportGuidance } from '../components/ProgramRuntimePanel';
import {
  HEADLESS_SHELL_PUBLICATION_MS,
  HeadlessStateSource,
  admitHeadlessState,
  getHeadlessStateQualificationSnapshot,
  parseExecutionObservationFrame,
  sameShellPublication,
  sameViewerIdentity,
  sameViewerProjection,
  useHeadlessStateSource,
  useViewerHeadlessState,
} from './useHeadlessState';

/** The application-start id `A` of the test start. */
const TEST_START_ID = '3f9a0000000000a1';
/** The `A` of a later application start. */
const NEXT_START_ID = '3f9a0000000000a2';

function componentOverview(): ComposerHeadlessState['componentOverview'] {
  return {
    schemaVersion: 'manyforge.component_overview.v3',
    overviewRevision: `sha256:${'a'.repeat(64)}`,
    readiness: 'ready',
    summaryCode: 'overview_ready',
    profileLabel: 'standard',
    authorityLabel: 'owner-issued scoped facts',
    capabilities: ['Observe / Render', 'Plan / Preview', 'Execute / Control'],
    components: [],
    maintenanceOperation: null,
    basis: {
      runtimeProjectionGeneration: null,
      logicalSceneSourceGeneration: null,
      sceneRuntimeSourceGeneration: null,
      alarmGeneration: null,
      alarmStateRevision: null,
      admissionGeneration: null,
      programCycleGeneration: null,
      appliedProgramGeneration: null,
      executionPublicationGeneration: null,
    },
  };
}

// The runtime label names the case only; no snapshot member carries it.
function state(
  _runtimeLabel: string,
  runtimeGeneration: number,
  alarmGeneration = 3,
  alarmStateRevision = alarmGeneration,
): ComposerHeadlessState {
  return {
    schemaVersion: 'manyforge.composer_headless_state.v4',
    applyCommands: { inProgress: null, ended: [] },
    complete: true,
    executionControlStatus: null,
    componentOverview: componentOverview(),
    authoringAdmission: { authoringAllowed: true, admissionGeneration: 1 },
    heldRunDraftEditAllowed: false,
    programCycle: {
      cycleGeneration: 1,
      state: 'idle_after_reset',
      programRunId: null,
      cycleClaimGeneration: null,
      terminalOrSettlementReference: null,
      runRevision: null,
      nodeStatusRevision: null,
      runtimeControlRevision: null,
      executionControlRevision: 1,
      causalRequestKey: null,
      causalDisplay: null,
      currentCommandKind: null, runnerCommands: { inProgress: null, ended: [] }, failureReleases: [],
      failure: null,
      resetPhase: null, resetOptions: null,
      resetRobotPosition: { available: false, reason: 'unsupported' },
      allowedCommands: [],
      run: null,
      runtimeControls: null,
    },
    authoringWorkspace: {
      workspaceEpoch: 'workspace.epoch.1',
      workspaceRevision: 1,
      programDraftId: 'draft-1',
      programDraftRevision: 1,
      deploymentDraftId: 'deployment-draft-1',
      deploymentDraftRevision: 1,
    },
    authoringWorkspaceContainment: null,
    applicationStartId: TEST_START_ID,
    snapshotSequence: Math.max(1, runtimeGeneration),
    runtime: {
      schemaVersion: 'manyforge.headless_runtime_snapshot.v3',
      activeConfiguration: null,
      complete: true,
      projectionGeneration: runtimeGeneration,
      projectionOwnerId: 'headless.owner',
      reasons: [],
      unavailableSections: [],
      sections: {
        manager: {
          available: true,
          freshness: 'fresh',
          knownGaps: [],
          payload: {},
          sourceGeneration: 1,
          sourceOwnerId: 'manager.owner',
          receiverAgeNs: 1,
        },
        logicalScene: {
          available: true,
          freshness: 'fresh',
          knownGaps: [],
          payload: {},
          sourceGeneration: 1,
          sourceOwnerId: 'scene.owner',
          receiverAgeNs: 1,
        },
        sceneRuntime: {
          available: true,
          freshness: 'fresh',
          knownGaps: [],
          payload: {},
          sourceGeneration: 1,
          sourceOwnerId: 'runtime.owner',
          receiverAgeNs: 1,
        },
      },
    },
    alarms: {
      schemaVersion: 'manyforge.operator_alarm_snapshot.v3',
      ownerId: 'alarm.owner',
      generation: alarmGeneration,
      stateRevision: alarmStateRevision,
      reconciled: true,
      healthState: 'healthy',
      liveCount: 0,
      unacknowledgedCount: 0,
      activeCount: 0,
      activeAcknowledgedCount: 0,
      motionAttentionCount: 0,
      motionAttentionMembership: [],
      unacknowledgedMembership: [],
      alarms: [],
      truncated: false,
      kernelAttention: null,
    },
  };
}

function scenePose(x: number) {
  return { position_m: { x, y: 0, z: 0 }, orientation_xyzw: [0, 0, 0, 1] };
}

interface TestSceneObject {
  scene_resource_id: string;
  collision_shapes: Array<Record<string, unknown>>;
  placement: Record<string, unknown>;
  provider_evidence: Record<string, unknown> | null;
}

/** A logical-scene source payload whose pose-only state follows ``sample``. */
function logicalScenePayload(sample: number) {
  const revision = { scene_id: 'scene-1', revision_id: sample, content_hash: `sha256:${sample}` };
  const objects: TestSceneObject[] = [
    {
      scene_resource_id: 'cheese', collision_shapes: [{ type: 'box' }],
      placement: { kind: 'cell_fixed', cell_id: 'cell-1', pose_in_cell: scenePose(sample) },
      provider_evidence: { provider_instance_id: 'camera', provider_source_epoch: 'camera.1' },
    },
    {
      scene_resource_id: 'table', collision_shapes: [{ type: 'box' }],
      placement: { kind: 'cell_fixed', cell_id: 'cell-1', pose_in_cell: scenePose(0) },
      provider_evidence: null,
    },
    {
      scene_resource_id: 'cup', collision_shapes: [{ type: 'box' }],
      placement: {
        kind: 'carried', carried_object_attachment_id: 'attachment-1',
        carried_object_attachment_revision: `sha256:attachment-${sample}`,
      },
      provider_evidence: null,
    },
  ];
  const attachments: Array<Record<string, unknown>> = [{
    carried_object_attachment_id: 'attachment-1',
    carried_object_attachment_revision: `sha256:attachment-${sample}`,
    scene_resource_id: 'cup', controllable_component_id: 'robot-1', command_target_id: 'arm',
    carrier_frame_ref: {
      kind: 'component', controllable_component_id: 'robot-1', model_instance_id: 'robot-1',
      frame_role_id: 'tcp',
    },
    pose_in_carrier_frame: scenePose(sample),
    touch_body_roles: [],
  }];
  return {
    api_version: 'manyforge.logical_scene_source.v1',
    access: {
      active_projection: {
        retained_bundle_id: 'bundle-1', graph_revision: 'graph-1', scene_revision: { ...revision },
      },
      phase: 'maintenance_completed', projection_leases_open: true, scene_writes_open: true,
    },
    snapshot: {
      cell_id: 'cell-1', policy_epoch: 0,
      configured_collision_policy: { policy_id: 'free_space' } as Record<string, unknown>,
      revision: { ...revision }, topology_epoch: sample, transaction_sequence: sample,
      objects,
      carried_object_attachments: attachments,
    },
  };
}

/** A Scene-runtime payload whose pose sample follows ``sample``. */
function sceneRuntimePayload(sample: number) {
  return {
    api_version: 'manyforge.scene_runtime_source.v1',
    cell_id: 'cell-1',
    state: {
      state: 'open', updated_at_ns: String(sample), counters: { buffered: 0 },
      pose_sources: [{
        object_id: 'cheese', policy_id: 'continuous_unattached', source_id: 'camera',
        source_epoch: 'camera.1', source_epoch_order: 1, source_sequence: sample,
        observed_at_ns: String(sample), expires_at_ns: String(sample + 1),
        payload_quality: 'good', fresh: true, eligible: true, buffered: false,
        payload: {
          api_version: 'manyforge.ros_pose_observation.v2', kind: 'simulation_entity_pose',
          source: { entity: '/cheese' },
          pose: {
            frame_id: 'universe', frame_kind: 'cell_frame', position_m: [sample, 0, 0],
            orientation_xyzw: [0, 0, 0, 1], source_stamp_ns: String(sample),
          },
        },
      }],
    },
  };
}

describe('Headless owner-frame admission', () => {
  it('publishes owner runtime-control revisions without invalidating the viewer', () => {
    const current = state('receiver.epoch.1', 2);
    const next = structuredClone(current);
    next.snapshotSequence += 1;
    next.programCycle.runtimeControlRevision = 2;
    expect(sameViewerProjection(current, next)).toBe(true);
  });

  it('does not invalidate the viewer for Manager observation heartbeats', () => {
    const current = state('receiver.epoch.1', 2);
    const heartbeat = structuredClone(current);
    heartbeat.snapshotSequence += 1;
    heartbeat.runtime.projectionGeneration += 1;
    heartbeat.runtime.sections.manager.sourceGeneration =
      (heartbeat.runtime.sections.manager.sourceGeneration ?? 0) + 1;
    heartbeat.runtime.sections.manager.receiverAgeNs =
      (heartbeat.runtime.sections.manager.receiverAgeNs ?? 0) + 1;
    expect(sameViewerProjection(current, heartbeat)).toBe(true);

    heartbeat.runtime.sections.logicalScene.sourceGeneration =
      (heartbeat.runtime.sections.logicalScene.sourceGeneration ?? 0) + 1;
    expect(sameViewerProjection(current, heartbeat)).toBe(false);
  });

  it.each([
    ['Apply completion', { apply: { records: [{ incomplete: false }] } }],
    ['missing Apply evidence', { apply: { records: [{}] } }],
    ['readiness loss', { manager_ready: false }],
    ['convergence loss', { runtime: { converged: false } }],
    ['composition change', { active: { retained_bundle_id: 'bundle.2', graph_revision: 'graph.2' } }],
    ['cell identity change', { cell_id: 'cell.2' }],
  ])('invalidates the viewer on %s without a Scene change', (_name, change) => {
    const current = state('receiver.epoch.1', 2);
    current.runtime.sections.manager.payload = {
      cell_id: 'cell.1',
      manager_ready: true,
      runtime: { converged: true },
      active: { retained_bundle_id: 'bundle.1', graph_revision: 'graph.1' },
      apply: { records: [{ incomplete: true }] },
    };
    const next = structuredClone(current);
    Object.assign(next.runtime.sections.manager.payload!, change);
    expect(sameViewerProjection(current, next)).toBe(false);
  });

  it('compares the Scene runtime by what it presents, not by its generation', () => {
    const poseSource = (overrides: Record<string, unknown> = {}) => ({
      object_id: 'part', policy_id: 'viewer.measured_object', source_id: 'camera',
      source_epoch: 'camera.1', source_epoch_order: 1, source_sequence: 10,
      observed_at_ns: '100', expires_at_ns: '200', payload_quality: 'good', fresh: true,
      eligible: true, buffered: false,
      payload: {
        api_version: 'manyforge.ros_pose_observation.v2',
        kind: 'simulation_entity_pose',
        source: { entity: 'part' },
        pose: {
          frame_id: 'cell', frame_kind: 'cell_frame', position_m: [1, 2, 3],
          orientation_xyzw: [0, 0, 0, 1], source_stamp_ns: '90',
        },
      },
      ...overrides,
    });
    const withRuntime = (generation: number, sources: unknown[], updatedAt = '1') => {
      const value = state('receiver.epoch.1', 2);
      value.runtime.sections.sceneRuntime.sourceGeneration = generation;
      value.runtime.sections.sceneRuntime.payload = {
        api_version: 'manyforge.scene_runtime_source.v1',
        cell_id: 'cell',
        state: {
          state: 'open', updated_at_ns: updatedAt, counters: { samples: generation },
          pose_sources: sources,
        },
      };
      return value;
    };
    const current = withRuntime(1, [poseSource()]);
    // A new pose sample with the same applied pose: delivery diagnostics only.
    expect(sameViewerProjection(current, withRuntime(2, [poseSource({
      source_sequence: 11, observed_at_ns: '110', expires_at_ns: '210',
    })], '2'))).toBe(true);
    // A freshness flip selects measured vs neutral presentation: publish.
    expect(sameViewerProjection(current, withRuntime(2, [
      poseSource({ fresh: false }),
    ]))).toBe(false);
    expect(sameViewerProjection(current, withRuntime(2, [
      poseSource({ payload_quality: 'unknown' }),
    ]))).toBe(false);
    // A changed applied pose value: publish.
    const moved = poseSource();
    (moved.payload.pose as { position_m: number[] }).position_m = [1, 2, 4];
    expect(sameViewerProjection(current, withRuntime(2, [moved]))).toBe(false);
    // Availability of the source and its generation still publish.
    const unavailable = withRuntime(1, [poseSource()]);
    unavailable.runtime.sections.sceneRuntime.freshness = 'stale';
    expect(sameViewerProjection(current, unavailable)).toBe(false);
    expect(sameViewerProjection(current, withRuntime(1, []))).toBe(false);
  });

  it('skips shell publication only for delivery diagnostics', () => {
    const current = state('receiver.epoch.1', 2);
    const diagnostic = structuredClone(current);
    diagnostic.snapshotSequence += 1;
    diagnostic.runtime.projectionGeneration += 1;
    diagnostic.runtime.sections.manager.receiverAgeNs = 99;
    diagnostic.runtime.sections.manager.sourceGeneration = 7;
    diagnostic.runtime.sections.sceneRuntime.sourceGeneration = 7;
    // Pose-only Scene commits advance the logical-scene generation.
    diagnostic.runtime.sections.logicalScene.sourceGeneration = 7;
    // Unchanged domains keep their identity in a merged delta.
    for (const name of [
      'alarms', 'componentOverview', 'programCycle', 'applyCommands', 'authoringAdmission',
      'authoringWorkspace', 'executionControlStatus',
    ] as const) {
      (diagnostic as unknown as Record<string, unknown>)[name] = current[name];
    }
    expect(sameShellPublication(current, diagnostic)).toBe(true);

    const visible = [
      (next: ComposerHeadlessState) => { next.runtime.sections.manager.freshness = 'stale'; },
      (next: ComposerHeadlessState) => { next.runtime.sections.logicalScene.sourceGeneration = null; },
      (next: ComposerHeadlessState) => {
        next.runtime.sections.logicalScene.payload = { changed: true };
      },
      (next: ComposerHeadlessState) => { next.runtime.sections.sceneRuntime.sourceGeneration = null; },
      (next: ComposerHeadlessState) => { next.runtime.reasons = ['manager_unavailable']; },
      (next: ComposerHeadlessState) => { next.alarms = { ...next.alarms, liveCount: 1 }; },
      (next: ComposerHeadlessState) => {
        next.authoringAdmission = { ...next.authoringAdmission, admissionGeneration: 2 };
      },
    ];
    for (const change of visible) {
      const next = { ...diagnostic, runtime: structuredClone(diagnostic.runtime) };
      change(next);
      expect(sameShellPublication(current, next)).toBe(false);
    }
  });

  it('compares the logical Scene by structure, so pose-only commits skip the shell', () => {
    const base = state('receiver.epoch.1', 2);
    // Unchanged domains keep their identity in a merged delta; only runtime moves.
    const withScene = (sample: number): ComposerHeadlessState => {
      const runtime = structuredClone(base.runtime);
      runtime.projectionGeneration = sample;
      runtime.sections.logicalScene.sourceGeneration = sample;
      runtime.sections.logicalScene.payload = logicalScenePayload(sample);
      runtime.sections.sceneRuntime.payload = sceneRuntimePayload(sample);
      return { ...base, runtime };
    };
    const current = withScene(1);
    // Provider-driven pose, carried pose, attachment revision, provider
    // sample, scene revision, topology epoch and pose-source values moved.
    expect(sameShellPublication(current, withScene(2))).toBe(true);
    // The viewer still follows every pose-only commit.
    expect(sameViewerProjection(current, withScene(2))).toBe(false);

    type Scene = ReturnType<typeof logicalScenePayload>;
    const structural: Array<[string, (scene: Scene) => void]> = [
      ['an object is added', (scene) => {
        scene.snapshot.objects.push({ ...scene.snapshot.objects[1], scene_resource_id: 'box' });
      }],
      ['an object is removed', (scene) => { scene.snapshot.objects.splice(1, 1); }],
      ['the carried object is detached', (scene) => {
        scene.snapshot.carried_object_attachments = [];
        scene.snapshot.objects[2].placement = {
          kind: 'cell_fixed', cell_id: 'cell-1', pose_in_cell: scenePose(2),
        };
      }],
      ['another carrier', (scene) => {
        scene.snapshot.carried_object_attachments[0].controllable_component_id = 'robot-2';
      }],
      ['a shape changes', (scene) => {
        scene.snapshot.objects[1].collision_shapes = [{ type: 'sphere', radius_m: 0.1 }];
      }],
      ['an authored pose changes', (scene) => {
        scene.snapshot.objects[1].placement.pose_in_cell = scenePose(5);
      }],
      ['provider evidence is cleared', (scene) => { scene.snapshot.objects[0].provider_evidence = null; }],
      ['another provider', (scene) => {
        scene.snapshot.objects[0].provider_evidence!.provider_instance_id = 'camera-2';
      }],
      ['another scene', (scene) => {
        scene.snapshot.revision.scene_id = 'scene-2';
        scene.access.active_projection.scene_revision.scene_id = 'scene-2';
      }],
      ['the policy changes', (scene) => { scene.snapshot.configured_collision_policy.policy_id = 'other'; }],
      ['access closes', (scene) => { scene.access.scene_writes_open = false; }],
    ];
    for (const [name, change] of structural) {
      const next = withScene(2);
      change(next.runtime.sections.logicalScene.payload as Scene);
      expect(sameShellPublication(current, next), name).toBe(false);
    }
    // A carried object becoming attached is structural too.
    expect(sameShellPublication(withScene(2), (() => {
      const detached = withScene(2);
      const scene = detached.runtime.sections.logicalScene.payload as Scene;
      structural[2][1](scene);
      return detached;
    })())).toBe(false);
    // Pose-source freshness still publishes.
    const stale = withScene(2);
    const rows = (stale.runtime.sections.sceneRuntime.payload as ReturnType<typeof sceneRuntimePayload>)
      .state.pose_sources;
    rows[0].fresh = false;
    expect(sameShellPublication(current, stale)).toBe(false);
  });

  it('keeps a retained viewer frame only while its owner and model identity holds', () => {
    const current = state('receiver.epoch.1', 2);
    const later = structuredClone(current);
    later.runtime.projectionGeneration += 3;
    later.runtime.sections.logicalScene.sourceGeneration = 5;
    expect(sameViewerIdentity(current, later)).toBe(true);
    for (const change of [
      (next: ComposerHeadlessState) => { next.applicationStartId = NEXT_START_ID; },
      (next: ComposerHeadlessState) => { next.runtime.projectionOwnerId = 'other'; },
      (next: ComposerHeadlessState) => {
        next.runtime.sections.manager.sourceOwnerId = 'manager.owner.2';
      },
      (next: ComposerHeadlessState) => {
        next.runtime.sections.manager.payload = {
          active: { retained_bundle_id: 'bundle.2', graph_revision: 'graph.2' },
        };
      },
    ]) {
      const next = structuredClone(current);
      change(next);
      expect(sameViewerIdentity(current, next)).toBe(false);
    }
  });

  it('invalidates the viewer when Manager evidence becomes unavailable', () => {
    const current = state('receiver.epoch.1', 2);
    for (const change of [
      { available: false }, { freshness: 'stale' as const },
      { knownGaps: ['lost_update'] },
      { sourceOwnerId: 'other.manager' }, { sourceGeneration: null },
    ]) {
      const next = structuredClone(current);
      Object.assign(next.runtime.sections.manager, change);
      expect(sameViewerProjection(current, next)).toBe(false);
    }
  });

  it('accepts forward stream frames and a new application start', () => {
    expect(admitHeadlessState(null, state('runtime.epoch.1', 2)).accepted).toBe(true);
    expect(admitHeadlessState(
      state('runtime.epoch.1', 2),
      state('runtime.epoch.1', 3),
    ).accepted).toBe(true);
    const nextStart = state('runtime.epoch.2', 0, 0);
    nextStart.applicationStartId = NEXT_START_ID;
    expect(admitHeadlessState(
      state('runtime.epoch.1', 20, 30),
      nextStart,
    ).accepted).toBe(true);
  });

  it('does not duplicate nested owner-generation adjudication in the browser', () => {
    const current = state('receiver.epoch.1', 2, 6, 290);
    const candidate = state('receiver.epoch.1', 1, 5, 291);
    candidate.snapshotSequence = current.snapshotSequence + 1;
    expect(admitHeadlessState(current, candidate)).toEqual({
      accepted: true,
      reason: null,
    });
  });

  it('allows owner deltas at one local sequence and checks no local order',
    () => {
      const current = state('runtime.epoch.1', 2);
      expect(admitHeadlessState(current, state('runtime.epoch.1', 2)).accepted)
        .toBe(true);
      // The ordered lossless socket owns order (C22): no regression check.
      expect(admitHeadlessState(current, state('runtime.epoch.1', 1)).accepted)
        .toBe(true);
      const changedWithoutSequence = state('runtime.epoch.1', 2);
      changedWithoutSequence.authoringWorkspace = {
        ...changedWithoutSequence.authoringWorkspace,
        programDraftRevision:
          changedWithoutSequence.authoringWorkspace.programDraftRevision + 1,
      };
      expect(admitHeadlessState(current, changedWithoutSequence).accepted)
        .toBe(false);
      expect(admitHeadlessState(current, state('runtime.epoch.2', 99)).accepted)
        .toBe(true);
    });

  it('resynchronizes on a new application start and takes snapshots of one start as they come', () => {
    const current = state('runtime.epoch.1', 5);
    // Same start: the socket is ordered, a lower snapshot sequence is no refusal.
    const older = state('runtime.epoch.1', 4);
    expect(admitHeadlessState(current, older)).toEqual({ accepted: true, reason: null });
    // A new start (different `A`) is accepted at once, whatever its sequence.
    const restarted = state('runtime.epoch.1', 1);
    restarted.applicationStartId = NEXT_START_ID;
    expect(admitHeadlessState(current, restarted)).toEqual({ accepted: true, reason: null });
    // A new start with a changed workspace at an equal sequence is accepted too.
    const sameSequence = state('runtime.epoch.1', 5);
    sameSequence.applicationStartId = NEXT_START_ID;
    sameSequence.authoringWorkspace = {
      ...sameSequence.authoringWorkspace,
      workspaceRevision: sameSequence.authoringWorkspace.workspaceRevision + 1,
    };
    expect(admitHeadlessState(current, sameSequence).accepted).toBe(true);
  });
});

describe('Composer headless state version', () => {
  it('parses the current version and refuses the receiver-epoch version 2', () => {
    expect(parseComposerHeadlessState(wireState(1)).applicationStartId).toBe(TEST_START_ID);
    const previous = { ...wireState(1), schema_version: 'manyforge.composer_headless_state.v2' };
    expect(() => parseComposerHeadlessState(previous)).toThrow();
  });
});

function wireState(generation: number): Record<string, unknown> {
  const section = {
    available: true,
    freshness: 'fresh',
    known_gaps: [],
    payload: {},
    source_generation: generation,
    source_owner_id: 'source.owner',
    receiver_age_ns: 1,
  };
  return {
    schema_version: 'manyforge.composer_headless_state.v4',
    component_overview: {
      schema_version: 'manyforge.component_overview.v3',
      overview_revision: `sha256:${'a'.repeat(64)}`,
      readiness: 'ready',
      summary_code: 'overview_ready',
      summary_label: 'Application surfaces ready',
      profile_label: 'standard',
      authority_label: 'owner-issued scoped facts',
      user_message: 'Current.',
      capabilities: ['Observe / Render', 'Plan / Preview', 'Execute / Control'],
      components: [],
      maintenance_operation: null,
      basis: {
        runtime_projection_generation: null,
        logical_scene_source_generation: null,
        scene_runtime_source_generation: null,
        alarm_generation: null,
        alarm_state_revision: null,
        admission_generation: null,
        program_cycle_generation: null,
        applied_program_generation: null,
        execution_publication_generation: null,
      },
    },
    authoring_admission: { admission_generation: 1, authoring_allowed: true },
    held_run_draft_edit_allowed: false,
    execution_targets: null,
    execution_control_state: null,
    apply_commands: { in_progress: null, ended: [] },
    program_cycle: {
      cycle_generation: 1,
      state: 'idle_after_reset',
      program_run_id: null,
      cycle_claim_generation: null,
      terminal_or_settlement_reference: null,
      run_revision: null,
      node_status_revision: null,
      runtime_control_revision: null,
      execution_control_revision: Math.max(1, generation),
      causal_request_key: null,
      current_command_kind: null,
      runner_commands: { in_progress: null, ended: [] }, failure_releases: [],
      failure: null,
      reset_phase: null, reset_options: null,
      reset_robot_position: { available: false, reason: 'unsupported' },
      allowed_commands: [],
      recovery_offer: null,
      run: null,
      runtime_controls: null,
    },
    authoring_workspace: {
      workspace_epoch: 'workspace.epoch.1',
      workspace_revision: 1,
      program_draft_id: 'draft-1',
      program_draft_revision: 1,
      deployment_draft_id: 'deployment-draft-1',
      deployment_draft_revision: 1,
    },
    authoring_workspace_containment: null,
    application_start_id: TEST_START_ID,
    snapshot_sequence: Math.max(1, generation + 1),
    complete: true,
    runtime: {
      schema_version: 'manyforge.headless_runtime_snapshot.v3',
      application_start_id: TEST_START_ID,
      complete: true,
      projection_generation: generation,
      projection_owner_id: 'headless.owner',
      reasons: [],
      unavailable_sections: [],
      sections: {
        manager: section,
        logical_scene: section,
        scene_runtime: section,
      },
    },
    alarms: {
      schema_version: 'manyforge.operator_alarm_snapshot.v3',
      owner_id: 'alarm.owner',
      generation,
      state_revision: generation,
      reconciled: true,
      health: { state: 'healthy' },
      live_count: 0,
      unacknowledged_count: 0,
      active_count: 0,
      active_acknowledged_count: 0,
      motion_attention_count: 0,
      motion_attention_membership: [],
      unacknowledged_membership: [],
      alarms: [],
      truncated: false,
    },
  };
}

type ControlTestSocket = {
  onmessage: ((message: MessageEvent) => void) | null;
  testServerSequence?: number;
};

const CONTROL_SESSION_NUMBER = 1;

function nextControlServerSequence(socket: ControlTestSocket): string {
  socket.testServerSequence = (socket.testServerSequence ?? 0) + 1;
  return String(socket.testServerSequence);
}

/**
 * The key an HTTP receipt echoes: Headless sets byte 0 (class 3, part 0)
 * and keeps the client's bytes 1-15.
 */
function echoedRequestKey(request: RequestInit | undefined): string {
  const body = JSON.parse(String(request?.body)) as {
    payload: { request_key: string };
  };
  return `c0${body.payload.request_key.slice(2)}`;
}

function receiveControl(socket: ControlTestSocket, value: unknown): void {
  socket.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
}

function controlFreshness(revision: number): Record<string, unknown> {
  return {
    context_id: `freshness.${revision}`,
    execution_control_revision: Math.max(1, revision),
    issued_server_sequence: String(Math.max(1, revision)),
    valid_for_ns: 750_000_000,
  };
}

function synchronizeControl(
  socket: ControlTestSocket,
  sessionNumber = CONTROL_SESSION_NUMBER,
): void {
  socket.testServerSequence = 0;
  receiveControl(socket, {
    schema_version: 'manyforge.execution_control.v7',
    message_kind: 'server_hello',
    application_start_id: TEST_START_ID,
    control_session_number: sessionNumber,
    heartbeat_period_ns: 250_000_000,
    heartbeat_delayed_ns: 500_000_000,
    heartbeat_stale_ns: 1_000_000_000,
    maximum_message_bytes: 65_536,
    maximum_messages_per_second: 64,
  });
  receiveControl(socket, {
    schema_version: 'manyforge.execution_control.v7',
    message_kind: 'heartbeat_challenge',
    control_session_number: sessionNumber,
    server_sequence: nextControlServerSequence(socket),
    challenge_sequence: '1',
    received_client_sequence: null,
    semantic_status: 'current',
    semantic_reason: null,
    freshness: controlFreshness(1),
  });
  receiveControl(socket, {
    schema_version: 'manyforge.execution_control.v7',
    message_kind: 'heartbeat_challenge',
    control_session_number: sessionNumber,
    server_sequence: nextControlServerSequence(socket),
    challenge_sequence: '2',
    received_client_sequence: '1',
    semantic_status: 'current',
    semantic_reason: null,
    freshness: controlFreshness(1),
  });
}

function receiveHeartbeat(
  socket: ControlTestSocket,
  challenge: number,
  receivedClientSequence: string,
  sessionNumber = CONTROL_SESSION_NUMBER,
  controlRevision = 1,
): void {
  receiveControl(socket, {
    schema_version: 'manyforge.execution_control.v7',
    message_kind: 'heartbeat_challenge',
    control_session_number: sessionNumber,
    server_sequence: nextControlServerSequence(socket),
    challenge_sequence: String(challenge),
    received_client_sequence: receivedClientSequence,
    semantic_status: 'current',
    semantic_reason: null,
    freshness: controlFreshness(controlRevision),
  });
}

function receiveControlSnapshot(
  socket: ControlTestSocket,
  shell: Record<string, unknown>,
  sessionNumber = CONTROL_SESSION_NUMBER,
  receivedClientSequence = '2',
): void {
  const cycle = shell.program_cycle as Record<string, unknown>;
  const revision = cycle.execution_control_revision as number;
  const serverSequence = nextControlServerSequence(socket);
  receiveControl(socket, {
    schema_version: 'manyforge.execution_control.v7',
    message_kind: 'snapshot',
    control_session_number: sessionNumber,
    server_sequence: serverSequence,
    state_sequence: serverSequence,
    received_client_sequence: receivedClientSequence,
    control: {
      execution_control_revision: revision,
      freshness: controlFreshness(revision),
    },
    shell,
    complete: true,
  });
}

function wireObservation(sequence: number): Record<string, unknown> {
  return {
    schema_version: 'manyforge.execution_observation_frame.v5',
    application_start_id: 'execution-owner.1',
    cell_id: 'cell-1',
    retained_bundle_id: 'bundle-1',
    graph_revision: 'graph-1',
    source_epoch: 'joint-source.1',
    source_sequence: sequence,
    delivery_sequence: sequence,
    outside_pose_sources: [],
    received_at_monotonic_us: 10_000 + sequence,
    targets: [{
      controllable_component_id: 'robot-1', command_target_id: 'arm',
      operation_capability_id: 'execution.trajectory.execute',
      source_epoch: 'arm-source.1', source_sequence: sequence,
      source_joint_names: ['joint1'], compiled_joint_names: ['robot__joint1'],
      coordinate_kinds: ['angular'], positions_si: [sequence / 100],
    }],
    measured_targets: [],
  };
}

afterEach(() => {
  vi.useRealTimers();
  vi.unstubAllGlobals();
});

describe('zero-physical-component viewer demand', () => {
  class Socket {
    static readonly OPEN = 1;
    static instances: Socket[] = [];
    readonly url: string;
    readonly sent: string[] = [];
    readyState = Socket.OPEN;
    onopen: (() => void) | null = null;
    onmessage: ((message: MessageEvent) => void) | null = null;
    onerror: (() => void) | null = null;
    onclose: (() => void) | null = null;
    constructor(url: string) { this.url = url; Socket.instances.push(this); }
    send(value: string): void { this.sent.push(value); }
    close(): void { this.readyState = 3; this.onclose?.(); }
    receive(value: unknown): void {
      this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
    }
  }

  function publication(generation: number, empty: boolean, canonicalEmpty = empty): Record<string, unknown> {
    const shell = wireState(generation);
    (shell.program_cycle as Record<string, unknown>).execution_control_revision = 1;
    const runtime = shell.runtime as Record<string, unknown>;
    const bundle = empty ? 'bundle.empty' : 'bundle-1';
    const graph = empty ? 'graph.empty' : 'graph-1';
    runtime.active_retained_bundle_id = bundle;
    runtime.active_graph_revision = graph;
    const sections = runtime.sections as Record<string, Record<string, unknown>>;
    // wireState deliberately shares its three generic source sections.
    sections.manager = { ...sections.manager, payload: {
      cell_id: 'cell-1', manager_ready: true, runtime: { converged: true },
      apply: { records: [] },
      active: {
        canonical_empty: canonicalEmpty, retained_bundle_id: bundle, graph_revision: graph,
        publication: { publication_generation: generation,
          projection_revision: { retained_bundle_id: bundle, graph_revision: graph } },
        cell_graph: { cell_id: 'cell-1', graph_revision: graph,
          model_instances: [], controllable_components: empty ? [] : [{ controllable_component_id: 'robot-1' }],
          control_bindings: [], control_domains: [],
          runtime_units: [{ runtime_unit_id: 'robot_cell.ros2_control_execution' }],
        },
      },
    } };
    return shell;
  }

  function setup(demand = true, initialRate: number | null = 30) {
    vi.useFakeTimers();
    Socket.instances = [];
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(() => 1), cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', Socket);
    const source = new HeadlessStateSource();
    if (initialRate !== null) source.setViewerPoseRateHz(initialRate);
    if (demand) source.setViewerDemand(true);
    source.setEnabled(true);
    const control = Socket.instances.find((socket) => new URL(socket.url).pathname === '/ws/control')!;
    synchronizeControl(control);
    const viewers = () => Socket.instances.filter((socket) => new URL(socket.url).pathname === '/ws/scene/viewer');
    let challenge = 2;
    const advanceConnected = (milliseconds: number) => {
      for (let elapsed = 0; elapsed < milliseconds; elapsed += 250) {
        vi.advanceTimersByTime(Math.min(250, milliseconds - elapsed));
        const echoes = control.sent.map((value) => JSON.parse(value) as Record<string, unknown>)
          .filter((value) => value.message_kind === 'heartbeat_echo');
        receiveHeartbeat(control, ++challenge, echoes.at(-1)!.client_sequence as string);
      }
    };
    return { source, control, viewers, advanceConnected };
  }

  it('updates feedback warnings from component-only deltas on one open session without a viewer', () => {
    const { source, control, viewers } = setup(false);
    receiveControlSnapshot(control, publication(1, false));
    for (const freshness of ['none', 'fresh', 'stale', 'fresh']) {
      receiveControl(control, {
        schema_version: 'manyforge.execution_control.v7', message_kind: 'delta',
        control_session_number: CONTROL_SESSION_NUMBER,
        server_sequence: nextControlServerSequence(control),
        state_sequence: '2', received_client_sequence: '2', event_class: 'cold',
        control: { execution_control_revision: 1, freshness: controlFreshness(1) },
        shell: { complete: false, component_state: [{
          component_id: 'robot-1', lifecycle: 'prepared', activity: 'idle', capabilities: [],
          observed_at_ns: 1, streams: [{ stream_id: 'measured_joints', freshness }],
        }] },
      });
      vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
      const states = source.getCellState().components;
      expect(states?.[0]?.streams[0]?.freshness).toBe(freshness);
      expect(isaacJointStreamNotices(states, ['isaac'])).toHaveLength(freshness === 'fresh' ? 0 : 1);
    }
    expect(viewers()).toHaveLength(0);
    source.dispose();
  });

  it.each([true, false])('starts no physical feed or history churn with positive empty facts, canonical=%s', (canonicalEmpty) => {
    const { source, control, viewers, advanceConnected } = setup(false);
    receiveControlSnapshot(control, publication(1, true, canonicalEmpty));
    source.setViewerDemand(true);
    expect(viewers()).toHaveLength(0);
    expect(source.getExecutionObservationTransportStatus().phase).toBe('no_robot_loaded');
    const shellFrames = control.sent.length;
    advanceConnected(45_000);
    expect(viewers()).toHaveLength(0);
    expect(source.getLatestExecutionObservation()).toBeNull();
    // Empty observation produces no browser incident transitions for history.
    expect(control.sent.slice(shellFrames).some((frame) => JSON.parse(frame).message_kind === 'client_incident')).toBe(false);
    expect(source.getShellSnapshot().snapshot!.alarms.unacknowledgedCount).toBe(0);
    source.dispose();
  });

  it.each([false, true])('quiets Close after its fresh fact with viewer-close-first=%s', (closeFirst) => {
    const { source, control, viewers, advanceConnected } = setup();
    receiveControlSnapshot(control, publication(1, false));
    const viewer = viewers()[0]!;
    viewer.onopen?.();
    viewer.receive(wireObservation(1));
    source.markExecutionObservationApplied(source.getLatestExecutionObservation()!);
    expect(source.getLatestExecutionObservation()).not.toBeNull();
    if (closeFirst) {
      viewer.onclose?.();
      expect(source.getExecutionObservationTransportStatus().phase).toBe('reconnecting');
      vi.advanceTimersByTime(100);
    }
    receiveControlSnapshot(control, publication(2, true));
    expect(source.getExecutionObservationTransportStatus().phase).toBe('no_robot_loaded');
    expect(source.getLatestExecutionObservation()).toBeNull();
    const creditCount = viewer.sent.length;
    // Queued callbacks from the retired socket cannot undo the empty barrier.
    viewer.onopen?.(); viewer.onerror?.(); viewer.onclose?.(); viewer.receive(wireObservation(2));
    advanceConnected(31_000);
    expect(viewers()).toHaveLength(1);
    expect(viewer.sent).toHaveLength(creditCount);
    expect(source.getLatestExecutionObservation()).toBeNull();
    expect(source.getExecutionObservationTransportStatus().phase).toBe('no_robot_loaded');
    source.dispose();
  });

  it('credits the configured pose rate on initial, applied, renewal, and live changes', () => {
    const { source, control, viewers, advanceConnected } = setup(false, null);
    receiveControlSnapshot(control, publication(1, false));
    source.setViewerDemand(true);
    const viewer = viewers()[0]!;
    viewer.onopen?.();
    expect(viewer.sent).toEqual([]); // wait for the active graphics profile
    for (const rate of [0, 4, 61, 5.5, NaN, Infinity]) {
      expect(() => source.setViewerPoseRateHz(rate)).toThrow();
    }
    expect(viewer.sent).toEqual([]);
    source.setViewerPoseRateHz(20);
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: null, pose_rate_hz: 20 });
    source.setViewerPoseRateHz(25);
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: null, pose_rate_hz: 25 });
    const creditCount = viewer.sent.length;
    source.setViewerPoseRateHz(25);
    expect(viewer.sent).toHaveLength(creditCount);
    viewer.receive(wireObservation(1));
    source.markExecutionObservationApplied(source.getLatestExecutionObservation()!);
    const applied = {
      source_epoch: 'joint-source.1', source_sequence: 1, delivery_sequence: 1,
    };
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: applied, pose_rate_hz: 25 });
    source.setViewerPoseRateHz(5);
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: applied, pose_rate_hz: 5 });
    source.setViewerPoseRateHz(60);
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: applied, pose_rate_hz: 60 });
    const beforeRenewal = viewer.sent.length;
    advanceConnected(15_000);
    expect(viewer.sent.length).toBeGreaterThan(beforeRenewal);
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: applied, pose_rate_hz: 60 });
    // A rate update while frame 2 is unapplied must credit frame 1, not frame 2.
    viewer.receive(wireObservation(2));
    source.setViewerPoseRateHz(30);
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({ last_applied: applied, pose_rate_hz: 30 });
    viewer.onerror?.(); viewer.onclose?.();
    advanceConnected(1_000);
    const replacement = viewers().at(-1)!;
    expect(replacement).not.toBe(viewer);
    replacement.onopen?.();
    expect(JSON.parse(replacement.sent[0]!)).toMatchObject({ last_applied: null, pose_rate_hz: 30 });
    source.setViewerPoseRateHz(20);
    expect(JSON.parse(replacement.sent.at(-1)!)).toMatchObject({ last_applied: null, pose_rate_hz: 20 });
    replacement.receive(wireObservation(3));
    source.markExecutionObservationApplied(source.getLatestExecutionObservation()!);
    expect(JSON.parse(replacement.sent.at(-1)!)).toMatchObject({
      last_applied: { ...applied, source_sequence: 3, delivery_sequence: 3 }, pose_rate_hz: 20,
    });
    source.dispose();
  });

  it('uses a profile initialized before the viewer opens', () => {
    const { source, control, viewers } = setup(false, 12);
    receiveControlSnapshot(control, publication(1, false));
    source.setViewerDemand(true);
    const viewer = viewers()[0]!;
    viewer.onopen?.();
    expect(JSON.parse(viewer.sent[0]!)).toMatchObject({ last_applied: null, pose_rate_hz: 12 });
    source.dispose();
  });

  it('expires outside samples without another frame and removes them on disconnect', () => {
    const { source, control, viewers } = setup(false);
    receiveControlSnapshot(control, publication(1, false));
    source.setViewerDemand(true);
    const viewer = viewers()[0]!;
    viewer.onopen?.();
    const frame = wireObservation(1);
    frame.outside_pose_sources = [{
      source: {
        buffered: false, eligible: false, expires_at_ns: 2_000_000_000,
        fresh: true, object_id: 'robot-1', observed_at_ns: 1_000_000_000,
        payload: { api_version: 'manyforge.ros_pose_observation.v2', kind: 'joint_state',
          joint_names: ['joint1'], positions: [0.5], source_stamp_ns: null, topic: '/joints' },
        payload_quality: 'good', policy_id: 'viewer.measured_robot', source_epoch: 'epoch-1',
        source_epoch_order: 1, source_id: 'observer-1', source_sequence: 1,
      },
      age_at_delivery_ns: 250_000_000, freshness_budget_ns: 1_000_000_000,
    }];
    const listener = vi.fn();
    source.subscribeExecutionObservation(listener);
    viewer.receive(frame);
    expect(source.getLatestExecutionObservation()?.outsidePoseSources).toHaveLength(1);
    vi.advanceTimersByTime(751);
    expect(source.getLatestExecutionObservation()?.outsidePoseSources).toEqual([]);
    expect(listener).toHaveBeenCalled();

    const next = { ...frame, delivery_sequence: 2 };
    viewer.receive(next);
    expect(source.getLatestExecutionObservation()?.outsidePoseSources).toHaveLength(1);
    viewer.onerror?.();
    expect(source.getLatestExecutionObservation()?.outsidePoseSources).toEqual([]);
    viewer.onclose?.();
    expect(source.getLatestExecutionObservation()?.outsidePoseSources ?? []).toEqual([]);
    source.dispose();
  });

  it.each([true, false])('resumes loaded demand and preserves real failure from empty canonical=%s', (canonicalEmpty) => {
    const { source, control, viewers } = setup(false);
    receiveControlSnapshot(control, publication(1, true, canonicalEmpty));
    source.setViewerDemand(true);
    receiveControlSnapshot(control, publication(2, false));
    expect(viewers()).toHaveLength(1);
    const viewer = viewers()[0]!;
    viewer.onopen?.();
    expect(JSON.parse(viewer.sent[0]!)).toMatchObject({ last_applied: null });
    viewer.receive(wireObservation(1));
    expect(source.getExecutionObservationTransportStatus().phase).toBe('live');
    expect(source.getLatestExecutionObservation()!.targets[0]!.positionsSi).toEqual([0.01]);
    viewer.onerror?.(); viewer.onclose?.();
    expect(source.getExecutionObservationTransportStatus().phase).toBe('reconnecting');
    vi.advanceTimersByTime(1000);
    expect(viewers()).toHaveLength(2);
    source.dispose();
  });

  it('keeps one reconnecting condition while the source keeps closing the viewer', () => {
    const { source, control, viewers } = setup(false);
    receiveControlSnapshot(control, publication(1, false));
    source.setViewerDemand(true);
    const phases: string[] = [];
    source.subscribeExecutionObservationTransport(() => {
      phases.push(source.getExecutionObservationTransportStatus().phase);
    });
    viewers()[0]!.onopen?.();
    expect(source.getExecutionObservationTransportStatus().phase).toBe('waiting');
    viewers()[0]!.onclose?.();
    for (let attempt = 1; attempt <= 3; attempt += 1) {
      vi.advanceTimersByTime(1000);
      const viewer = viewers()[attempt]!;
      viewer.onopen?.();
      expect(source.getExecutionObservationTransportStatus().phase).toBe('reconnecting');
      viewer.onclose?.();
    }
    vi.advanceTimersByTime(1000);
    viewers()[4]!.onopen?.();
    viewers()[4]!.receive(wireObservation(1));
    expect(phases).toEqual(['waiting', 'reconnecting', 'live']);
    source.dispose();
  });

  it('sends a resolution that found no session once on the next session', () => {
    const { source, control } = setup(false);
    const transitions = (socket: Socket) => socket.sent
      .map((value) => JSON.parse(value) as Record<string, unknown>)
      .filter((value) => value.message_kind === 'client_incident'
        && value.incident_kind === 'viewer_observation_stale');
    source.reportClientIncident('viewer_observation_stale', true, 'viewer_observation_stale');
    expect(transitions(control).map((value) => value.phase)).toEqual(['activated']);
    const incidentId = transitions(control)[0]!.incident_id;
    control.close();
    source.reportClientIncident('viewer_observation_stale', false, 'viewer_observation_stale');
    vi.advanceTimersByTime(1000);
    const replacement = Socket.instances
      .filter((socket) => new URL(socket.url).pathname === '/ws/control')[1]!;
    synchronizeControl(replacement, 2);
    expect(transitions(replacement)).toEqual([
      expect.objectContaining({ phase: 'resolved', incident_id: incidentId }),
    ]);
    // Sent once: a further session does not repeat it.
    replacement.close();
    vi.advanceTimersByTime(1000);
    const third = Socket.instances
      .filter((socket) => new URL(socket.url).pathname === '/ws/control')[2]!;
    synchronizeControl(third, 3);
    expect(transitions(third)).toEqual([]);
    source.dispose();
  });

  it.each([true, false])('removes quiet absence when the Manager proof becomes stale, canonical=%s', (canonicalEmpty) => {
    const { source, control, viewers } = setup(false);
    receiveControlSnapshot(control, publication(1, true, canonicalEmpty));
    source.setViewerDemand(true);
    const stale = publication(2, true, canonicalEmpty);
    const runtime = stale.runtime as Record<string, unknown>;
    const sections = runtime.sections as Record<string, Record<string, unknown>>;
    sections.manager.freshness = 'stale';
    receiveControlSnapshot(control, stale);
    expect(source.getExecutionObservationTransportStatus().phase).toBe('connecting');
    expect(viewers()).toHaveLength(1);
    viewers()[0]!.onerror?.();
    expect(source.getExecutionObservationTransportStatus().phase).toBe('reconnecting');
    source.dispose();
  });

  it('keeps hidden viewer notices quiet and resumes visibility or reconnect with fresh facts', async () => {
    const { source, control, viewers, advanceConnected } = setup(false);
    receiveControlSnapshot(control, publication(1, true));
    source.setViewerDemand(true);
    source.setViewerDemand(false);
    await Promise.resolve();
    expect(source.getExecutionObservationTransportStatus().phase).toBe('no_robot_loaded');
    advanceConnected(31_000);
    // The controls remain mounted while document visibility releases demand.
    // Their absent robot status must not become a new error/incident then.
    const guidance = deriveTransportGuidance({
      enabled: true,
      program: { state: { controls: null, run: null }, cycleState: 'idle_after_reset',
        cycleFailure: null, resetRobotPositionAvailability: null, runnerRefusal: () => null },
      robot: { currentStatus: null, state: { status: null } },
      motionActive: false, onReviewProgramRecovery: vi.fn(),
      observationTransport: source.getExecutionObservationTransportStatus(),
    } as unknown as Parameters<typeof deriveTransportGuidance>[0]);
    expect(guidance).toEqual([]);
    expect(viewers()).toHaveLength(0);
    source.setViewerDemand(true);
    expect(source.getExecutionObservationTransportStatus().phase).toBe('no_robot_loaded');
    expect(viewers()).toHaveLength(0);
    source.reconnect();
    const replacement = Socket.instances.filter((socket) => new URL(socket.url).pathname === '/ws/control')[1]!;
    synchronizeControl(replacement);
    receiveControlSnapshot(replacement, publication(2, true));
    expect(source.getExecutionObservationTransportStatus().phase).toBe('no_robot_loaded');
    expect(viewers().every((socket) => socket.readyState === 3)).toBe(true);
    source.dispose();
  });
});

describe('HeadlessStateSource delivery scheduling', () => {
  // Execute answers at acceptance (OD-214): a failure after it is the row's
  // end, never the reply; a refusal before it is a known outcome.
  it.each([
    [409, 'execution_control_ingress_busy', 'Another command in progress', true],
    [503, 'program_cycle_reconciliation_required', 'Command delivery is unconfirmed', false],
    [500, 'program_runner_internal_error', 'Command delivery is unconfirmed', false],
  ] as const)('distinguishes known refusals from unknown delivery for HTTP %s/%s', async (
    status, code, message, confirmed,
  ) => {
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const fetch = vi.fn().mockResolvedValue({
      ok: false, status,
      json: async () => ({ detail: {
        code, message: 'Required component changed after claim',
        details: { program_run_id: 2, claim_generation: 9,
          needs_reset: true, component_id: 'arm.1',
          cause_code: 'component_not_enabled',
          cause_message: 'Required component changed after claim',
        },
      } }),
    });
    vi.stubGlobal('fetch', fetch);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    try {
      const failure = await source.sendExecutionCommand(
        'program_run', { scenario_id: 'lite6' },
      ).catch((error: unknown) => error);
      expect(failure).toBeInstanceOf(Error);
      expect((failure as Error).message).toContain(message);
      if (confirmed) expect((failure as Error).message).toContain('Program run id: 2');
      // An unknown outcome keeps the connection open; it is recorded with the
      // command kind and the HTTP status, and blocks commands other than Stop.
      expect(FakeWebSocket.shell.readyState).toBe(FakeWebSocket.OPEN);
      expect(FakeWebSocket.shell.sent.some((frame) => {
        const value = JSON.parse(frame) as Record<string, unknown>;
        return value.incident_kind === 'command_delivery_unconfirmed'
          && value.reason_code === `http_response_unconfirmed:program_run:http_${status}`;
      })).toBe(!confirmed);
      expect(source.getShellSnapshot().transportError).toBe(confirmed ? null
        : 'Command delivery is unconfirmed; commands other than Stop are disabled.');
      expect(fetch).toHaveBeenCalledTimes(1);
    } finally {
      source.dispose();
    }
  });

  it('sends new execution through Composer admission without consuming a WS command sequence', async () => {
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const sent = vi.fn<(url: string, request: RequestInit) => Promise<
      Pick<Response, 'ok' | 'json'>
    >>(async (_url, request) => ({
      ok: true,
      json: async () => ({
        receipt: {
          schema_version: 'manyforge.execution_command_receipt.v3',
          request_key: echoedRequestKey(request),
          command: null,
          control_session_number: null,
          client_sequence: null,
          received_server_sequence: '10',
          received_monotonic_ns: '100',
          disposition: 'received',
          code: 'program_run_received',
          execution_control_revision: 1,
        },
        result: { accepted: true },
      }),
    }));
    vi.stubGlobal('fetch', sent);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    await expect(source.sendExecutionCommand(
      'program_run', { scenario_id: 'lite6' },
    )).resolves.toMatchObject({ disposition: 'received', code: 'program_run_received' });
    const [url, request] = sent.mock.calls[0]!;
    expect(new URL(url, 'http://composer.test/').pathname).toBe('/api/control/commands');
    const body = JSON.parse(String(request.body)) as {
      command_envelope: Record<string, unknown>;
      payload: Record<string, unknown>;
    };
    // An HTTP-admitted command is named by a fresh 32-hex request key and
    // carries the application start `A`, both in its payload (Headless reads
    // them there); it has no session or sequence.
    expect(body.command_envelope).toEqual({
      schema_version: 'manyforge.execution_command.v2',
      command_kind: 'program_run',
      source_label: 'operator_ui',
      control_session_number: null,
      client_sequence: null,
      freshness: controlFreshness(1),
      expected_execution_control_revision: 1,
    });
    expect(body.payload).toEqual({
      scenario_id: 'lite6',
      request_key: expect.stringMatching(/^[0-9a-f]{32}$/),
      application_start_id: TEST_START_ID,
    });
    expect(FakeWebSocket.shell.sent.every((frame) =>
      (JSON.parse(frame) as { message_kind: string }).message_kind !== 'command',
    )).toBe(true);
    vi.stubGlobal('fetch', vi.fn().mockRejectedValue(new Error('connection lost')));
    await expect(source.sendExecutionCommand(
      'program_run', { scenario_id: 'lite6' },
    )).rejects.toThrow('Command delivery is unconfirmed; commands other than Stop are disabled.');
    expect(FakeWebSocket.shell.readyState).toBe(FakeWebSocket.OPEN);
    expect(FakeWebSocket.shell.sent.some((frame) => (
      JSON.parse(frame).reason_code === 'http_response_unconfirmed:program_run:network'
    ))).toBe(true);
    source.dispose();
  });

  it('shows the owner refusal details on the HTTP, REST receipt and WS receipt paths', async () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    try {
      // A Kernel admission Reject refusal (HTTP 409).
      vi.stubGlobal('fetch', vi.fn(async () => ({
        ok: false,
        status: 409,
        json: async () => ({
          detail: {
            code: 'request_ledger_full',
            details: { reason: 'claim_capacity_exhausted' },
            message: 'cell-admission request rejected',
          },
        }),
      })));
      await expect(source.sendExecutionCommand(
        'program_run', { scenario_id: 'lite6' },
      )).rejects.toThrow(
        /^Too many retained requests: .*cell-admission request rejected \(Reason: claim_capacity_exhausted\)$/,
      );

      vi.stubGlobal('fetch', vi.fn(async (_url: string, request?: RequestInit) => ({
        ok: true,
        status: 200,
        json: async () => ({
          receipt: {
            schema_version: 'manyforge.execution_command_receipt.v3',
            request_key: echoedRequestKey(request),
            command: null,
            control_session_number: null,
            client_sequence: null,
            received_server_sequence: '11',
            received_monotonic_ns: '101',
            disposition: 'rejected',
            code: 'invalid_request',
            execution_control_revision: 1,
          },
          result: {
            ok: false,
            error: {
              code: 'invalid_request',
              message: 'cell-admission request rejected',
              details: { reason: 'claim_capacity_exhausted' },
            },
          },
        }),
      })));
      const rejection = await source.sendExecutionCommand(
        'program_run', { scenario_id: 'lite6' },
      ).catch((error: unknown) => error);
      expect(rejection).toMatchObject({ executionResult: { ok: false, error: {
        code: 'invalid_request', details: { reason: 'claim_capacity_exhausted' },
      } } });
      expect((rejection as Error).message).toMatch(
        /^invalid_request: Request is invalid: .*cell-admission request rejected \(Reason: claim_capacity_exhausted\)$/,
      );

      const pending = source.sendExecutionCommand('program_reset', {});
      const command = JSON.parse(FakeWebSocket.shell.sent.at(-1)!) as { client_sequence: string };
      receiveControl(FakeWebSocket.shell, {
        schema_version: 'manyforge.execution_control.v7',
        message_kind: 'command_receipt',
        control_session_number: CONTROL_SESSION_NUMBER,
        server_sequence: nextControlServerSequence(FakeWebSocket.shell),
        received_client_sequence: command.client_sequence,
        emitted_monotonic_ns: '200',
        receipt: {
          schema_version: 'manyforge.execution_command_receipt.v3',
          request_key: null,
          command: null,
          control_session_number: CONTROL_SESSION_NUMBER,
          client_sequence: command.client_sequence,
          received_server_sequence: '12',
          received_monotonic_ns: '102',
          disposition: 'rejected',
          code: 'request_ledger_full',
          execution_control_revision: 1,
          current_identity: null,
        },
        // The real producer's failed-command result (control_session.py
        // `_receipt_done`): code, message, details; no client sequence.
        result: {
          code: 'request_ledger_full',
          message: 'cell-admission request rejected',
          details: { reason: 'claim_capacity_exhausted' },
        },
      });
      await expect(pending).rejects.toThrow(
        /^request_ledger_full: Too many retained requests: .*cell-admission request rejected \(Reason: claim_capacity_exhausted\)$/,
      );
    } finally {
      source.dispose();
    }
  });

  it('sends a refused motion command once: no re-arm loop, no Recover', async () => {
    // The robot's own adapter re-engages it inside the admitted
    // motion; Composer neither re-arms nor re-sends a refused command.
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    try {
      const fetch = vi.fn(async (_url: string, request?: RequestInit) => ({
        ok: true,
        status: 200,
        json: async () => ({
          receipt: {
            schema_version: 'manyforge.execution_command_receipt.v3',
            request_key: echoedRequestKey(request),
            command: null,
            control_session_number: null,
            client_sequence: null,
            received_server_sequence: '21',
            received_monotonic_ns: '121',
            disposition: 'rejected',
            code: 'cell_latched',
            execution_control_revision: 1,
          },
          result: {
            ok: false,
            error: {
              code: 'cell_latched',
              message: 'the cell is latched',
              details: {},
            },
          },
        }),
      }));
      vi.stubGlobal('fetch', fetch);
      await expect(source.sendExecutionCommand(
        'program_run', { scenario_id: 'lite6' },
      )).rejects.toThrow(/^cell_latched: Cell latched: a component needs attention/);
      await vi.advanceTimersByTimeAsync(20_000);
      expect(fetch).toHaveBeenCalledTimes(1);
      expect(String((fetch.mock.calls[0] as unknown[])[0])).not.toContain('/cclc/');
    } finally {
      source.dispose();
    }
  });

  it('strictly parses compact execution observations', () => {
    expect(parseExecutionObservationFrame(wireObservation(2))).toMatchObject({
      sourceSequence: 2,
      targets: [{ positionsSi: [0.02] }],
    });
    const crossed = wireObservation(3);
    (crossed.targets as Record<string, unknown>[])[0].compiled_joint_names = ['a', 'b'];
    expect(() => parseExecutionObservationFrame(crossed)).toThrow(
      /joint vectors/,
    );
    // A cell may have no observable coordinate (for example only
    // an unsupported capability); each target names its capability.
    const empty = wireObservation(4);
    empty.targets = [];
    expect(parseExecutionObservationFrame(empty).targets).toEqual([]);
    expect(parseExecutionObservationFrame(wireObservation(5)).targets[0].operationCapabilityId)
      .toBe('execution.trajectory.execute');
    // Measured comparison rows use the target shape and validation.
    const measured = wireObservation(6);
    const row = { ...(measured.targets as Record<string, unknown>[])[0], positions_si: [0.5] };
    measured.measured_targets = [row];
    expect(parseExecutionObservationFrame(measured).measuredTargets).toMatchObject([
      { commandTargetId: 'arm', positionsSi: [0.5] },
    ]);
    measured.measured_targets = [row, row];
    expect(() => parseExecutionObservationFrame(measured)).toThrow(/overlap/);
    delete measured.measured_targets;
    expect(() => parseExecutionObservationFrame(measured)).toThrow(/shape/);
  });

  it('parses compressed spring pairs, absent when none is compressed', () => {
    expect(parseExecutionObservationFrame(wireObservation(2)).springCompressions).toBeUndefined();
    const frame = wireObservation(3);
    const tube = { kind: 'scene_object', scene_resource_id: 'tube' };
    const rod = { kind: 'component_link', component_id: 'tool', link: 'tool__tool_stylus' };
    frame.spring_compressions = [
      { rule_id: 'tube_into_endplate', a: tube, depth_m: 0.002, push_direction: [0, 0, 1] },
      { rule_id: 'probe', a: rod, depth_m: 0.001, push_direction: [1, 0, 0] },
    ];
    expect(parseExecutionObservationFrame(frame).springCompressions).toEqual([
      { ruleId: 'tube_into_endplate', a: { kind: 'scene_object', sceneResourceId: 'tube' },
        depthM: 0.002, pushDirection: [0, 0, 1] },
      { ruleId: 'probe', a: { kind: 'component_link', componentId: 'tool', link: 'tool__tool_stylus' },
        depthM: 0.001, pushDirection: [1, 0, 0] },
    ]);
    for (const bad of [
      [],
      [{ rule_id: 'r', a: tube, depth_m: 0, push_direction: [0, 0, 1] }],
      [{ rule_id: 'r', a: tube, depth_m: 0.001, push_direction: [0, 0, 2] }],
      [{ rule_id: 'r', a: { kind: 'link', link: 'x' }, depth_m: 0.001, push_direction: [0, 0, 1] }],
      [{ rule_id: 'r', a: tube, depth_m: 0.001, push_direction: [0, 0, 1], extra: 1 }],
    ]) {
      frame.spring_compressions = bad;
      expect(() => parseExecutionObservationFrame(frame)).toThrow();
    }
  });

  it('uses the same UTF-8 identity byte bounds as the owner and proxy', () => {
    const frame = wireObservation(2);
    frame.source_epoch = '界'.repeat(682);
    expect(parseExecutionObservationFrame(frame).sourceEpoch).toBe(frame.source_epoch);
    frame.source_epoch = '界'.repeat(683);
    expect(() => parseExecutionObservationFrame(frame)).toThrow(/source_epoch/);
    frame.source_epoch = 'source';
    (frame.targets as Record<string, unknown>[])[0].source_joint_names = ['界'.repeat(683)];
    expect(() => parseExecutionObservationFrame(frame)).toThrow(/source_joint_names/);
  });

  it('delivers observations immediately without publishing React state lanes', () => {
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static instance: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) { void url; FakeWebSocket.instance = this; }
      close(): void {}
      send(value: unknown): void {
        this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    let shellNotifications = 0;
    let viewerNotifications = 0;
    let observationNotifications = 0;
    source.subscribeShell(() => { shellNotifications += 1; });
    source.subscribeViewer(() => { viewerNotifications += 1; });
    source.subscribeExecutionObservation(() => { observationNotifications += 1; });
    source.setViewerDemand(true);
    source.setEnabled(true);
    const shellBaseline = shellNotifications;
    const viewerBaseline = viewerNotifications;
    const observationBaseline = observationNotifications;
    for (let sequence = 1; sequence <= 100; sequence += 1) {
      FakeWebSocket.instance.send(wireObservation(sequence));
    }
    expect(source.getExecutionObservationTransportStatus()).toEqual({
      phase: 'live', message: null,
    });
    expect(animationFrames).toHaveLength(0);
    expect(source.getLatestExecutionObservation()?.sourceSequence).toBe(100);
    expect(observationNotifications).toBe(observationBaseline + 100);
    expect(shellNotifications).toBe(shellBaseline);
    expect(viewerNotifications).toBe(viewerBaseline);
    source.dispose();
  });

  it('replaces a restarted owner epoch and ignores frames from the retired socket', () => {
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static instances: FakeWebSocket[] = [];
      readonly url: string;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) { this.url = url; FakeWebSocket.instances.push(this); }
      close(): void {}
      send(value: unknown): void {
        this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setViewerDemand(true);
    source.setEnabled(true);
    const firstSocket = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
    )!;
    firstSocket.send(wireObservation(50));
    expect(animationFrames).toHaveLength(0);
    expect(source.getLatestExecutionObservation()?.sourceSequence).toBe(50);

    source.reconnect();
    expect(FakeWebSocket.instances).toHaveLength(4);
    const restarted = wireObservation(1);
    restarted.application_start_id = 'execution-owner.2';
    restarted.source_epoch = 'joint-source.2';
    FakeWebSocket.instances.filter(
      (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
    )[1]!.send(restarted);
    expect(animationFrames).toHaveLength(0);
    expect(source.getLatestExecutionObservation()).toMatchObject({
      applicationStartId: 'execution-owner.2',
      sourceEpoch: 'joint-source.2',
      sourceSequence: 1,
    });

    firstSocket.send(wireObservation(51));
    expect(animationFrames).toHaveLength(0);
    expect(source.getLatestExecutionObservation()?.applicationStartId)
      .toBe('execution-owner.2');
    source.dispose();
  });

  it('uses separate read-only shell and viewer endpoints without client authority', () => {
    vi.useFakeTimers();
    const urls: string[] = [];
    class FakeWebSocket {
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) { urls.push(url); }
      close(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(), cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setViewerDemand(true);
    source.setEnabled(true);
    source.reconnect();
    expect(urls).toHaveLength(4);
    expect(new URL(urls[0]!).pathname).toBe('/ws/control');
    expect(new URL(urls[0]!).search).toBe('');
    expect(new URL(urls[1]!).pathname).toBe('/ws/scene/viewer');
    expect(new URL(urls[1]!).search).toBe('');
    expect(urls[2]).toBe(urls[0]);
    expect(urls[3]).toBe(urls[1]);
    source.dispose();
  });

  it('publishes admission changes to the shell without waking the viewer', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    const first = wireState(1);
    const second = structuredClone(first);
    second.snapshot_sequence = 3;
    second.authoring_admission = {
      admission_generation: 2, authoring_allowed: true,
    };
    receiveControlSnapshot(FakeWebSocket.shell, first);
    expect(source.getShellSnapshot().error).toBeNull();
    expect(animationFrames).toHaveLength(1);
    animationFrames[0]!(16);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    const viewerBaseline = source.getViewerSnapshot();
    receiveControlSnapshot(FakeWebSocket.shell, second);
    expect(animationFrames).toHaveLength(1);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getViewerSnapshot()).toBe(viewerBaseline);
    expect(source.getShellSnapshot().snapshot?.snapshotSequence).toBe(3);
    expect(source.getShellSnapshot().snapshot?.authoringAdmission.admissionGeneration)
      .toBe(2);
    const changed = vi.fn();
    source.subscribeShell(changed);
    // An ordinary publication is pending when a critical owner delta arrives.
    receiveControlSnapshot(FakeWebSocket.shell, second);
    changed.mockClear();
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: '4',
      received_client_sequence: '2',
      event_class: 'critical',
      control: {
        execution_control_revision: 1,
        freshness: controlFreshness(1),
      },
      shell: {
        complete: false,
        authoring_admission: { admission_generation: 3, authoring_allowed: false },
      },
    });
    expect(source.getShellSnapshot().error).toBeNull();
    expect(source.getShellSnapshot().snapshot?.authoringAdmission.admissionGeneration)
      .toBe(3);
    expect(changed).toHaveBeenCalledTimes(1);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(changed).toHaveBeenCalledTimes(1);
    expect(source.getViewerSnapshot()).toBe(viewerBaseline);
    source.dispose();
  });

  it('keeps the shell on pose-only Scene commits while latest and the viewer follow them', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    const runtimeAt = (sample: number, scene = logicalScenePayload(sample)) => {
      const runtime = structuredClone(wireState(sample).runtime) as Record<string, unknown>;
      const sections = runtime.sections as Record<string, Record<string, unknown>>;
      sections.logical_scene = { ...sections.logical_scene, payload: scene };
      sections.scene_runtime = { ...sections.scene_runtime, payload: sceneRuntimePayload(sample) };
      return runtime;
    };
    const first = wireState(1);
    first.runtime = runtimeAt(1);
    receiveControlSnapshot(FakeWebSocket.shell, first);
    animationFrames.splice(0)[0]!(16);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    const shellBaseline = source.getShellSnapshot();
    const shellChanged = vi.fn();
    source.subscribeShell(shellChanged);
    const delta = (runtime: Record<string, unknown>) => {
      const sequence = nextControlServerSequence(FakeWebSocket.shell);
      receiveControl(FakeWebSocket.shell, {
        schema_version: 'manyforge.execution_control.v7',
        message_kind: 'delta',
        control_session_number: CONTROL_SESSION_NUMBER,
        server_sequence: sequence,
        state_sequence: sequence,
        received_client_sequence: '2',
        control: {
          execution_control_revision: 1,
          freshness: controlFreshness(1),
        },
        shell: { complete: false, runtime },
      });
    };
    const cheeseX = (snapshot: ComposerHeadlessState | null) => (
      (snapshot?.runtime.sections.logicalScene.payload as ReturnType<typeof logicalScenePayload>)
        .snapshot.objects[0].placement.pose_in_cell as ReturnType<typeof scenePose>
    ).position_m.x;

    delta(runtimeAt(2));
    expect(source.getShellSnapshot().error).toBeNull();
    expect(cheeseX(source.getLatestSnapshot())).toBe(2);
    expect(animationFrames).toHaveLength(1);
    animationFrames.splice(0)[0]!(32);
    expect(cheeseX(source.getViewerSnapshot().snapshot)).toBe(2);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(shellChanged).not.toHaveBeenCalled();
    expect(source.getShellSnapshot()).toBe(shellBaseline);

    // Detaching the carried object is structural: the shell publishes the latest.
    const detached = logicalScenePayload(3);
    detached.snapshot.carried_object_attachments = [];
    detached.snapshot.objects[2].placement = {
      kind: 'cell_fixed', cell_id: 'cell-1', pose_in_cell: scenePose(3),
    };
    delta(runtimeAt(3, detached));
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(shellChanged).toHaveBeenCalledTimes(1);
    expect(source.getShellSnapshot().snapshot).toBe(source.getLatestSnapshot());
    expect(cheeseX(source.getShellSnapshot().snapshot)).toBe(3);
    source.dispose();
  });

  it.each([null, ...localDeltaFixture.invalid_overlays])(
    'shares the local Draft-delta contract with Python: %j', (invalidOverlay) => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    const initial = wireState(1);
    receiveControlSnapshot(FakeWebSocket.shell, initial);
    animationFrames[0]!(16);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);

    receiveControl(FakeWebSocket.shell, {
      ...localDeltaFixture.local_delta,
      ...(invalidOverlay ?? {}),
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
    });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);

    if (invalidOverlay !== null) {
      expect(source.getShellSnapshot().error).not.toBeNull();
      source.dispose();
      return;
    }
    expect(source.getShellSnapshot().error).toBeNull();
    expect(source.getShellSnapshot().snapshot?.authoringWorkspace).toEqual({
      workspaceEpoch: 'workspace.epoch.1',
      workspaceRevision: 7,
      programDraftId: 'draft-1',
      programDraftRevision: 2,
      deploymentDraftId: 'deployment-draft-1',
      deploymentDraftRevision: 4,
    });
    expect(
      source.getViewerSnapshot().snapshot?.authoringWorkspace.programDraftRevision,
    ).toBe(1);
    source.dispose();
  });

  it('merges a typed owner delta without retransmitting unchanged domains', ({ onTestFinished }) => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', { location: { href: 'http://composer.test/' } });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    onTestFinished(() => source.dispose());
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    const initial = wireState(1);
    receiveControlSnapshot(FakeWebSocket.shell, initial);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);

    const shellChanged = vi.fn();
    const viewerChanged = vi.fn();
    const progressChanged = vi.fn();
    source.subscribeShell(shellChanged);
    source.subscribeViewer(viewerChanged);
    source.subscribeOperationProgress(progressChanged);
    const progress = [{ operation_id: 1, operation_revision: 1, progress: 0.6 }];
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7', message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: '2', received_client_sequence: '2', event_class: 'cold',
      control: {
        execution_control_revision: 1, freshness: controlFreshness(1),
      },
      shell: { complete: false, operation_progress: progress },
    });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getOperationProgress()).toEqual(progress);
    expect(progressChanged).toHaveBeenCalledTimes(1);
    expect(shellChanged).not.toHaveBeenCalled();
    expect(viewerChanged).not.toHaveBeenCalled();

    // Global rule states ride the same pump-only delta path; progress stays.
    expect(source.getGlobalRules()).toBeNull();
    const rules = [{ rule_id: 'door', state: 'tripped', keys: [] }];
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7', message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: '2', received_client_sequence: '2', event_class: 'cold',
      control: {
        execution_control_revision: 1, freshness: controlFreshness(1),
      },
      shell: { complete: false, global_rules: rules },
    });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getGlobalRules()).toEqual([{ ruleId: 'door', state: 'tripped', keys: [] }]);
    expect(source.getOperationProgress()).toEqual(progress);
    expect(progressChanged).toHaveBeenCalledTimes(2);
    expect(shellChanged).not.toHaveBeenCalled();
    expect(viewerChanged).not.toHaveBeenCalled();

    // Cell facts: pushed values replace the last ones; null (the backend
    // can't read the host's model) clears them, so the GUI shows
    // "unavailable" rather than last values.
    let receivedClientSequence = '2';
    const cellDelta = (shell: Record<string, unknown>) => receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7', message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: '2', received_client_sequence: receivedClientSequence, event_class: 'cold',
      control: {
        execution_control_revision: 1, freshness: controlFreshness(1),
      },
      shell: { complete: false, ...shell },
    });
    cellDelta({
      component_state: [], cell_latch: { latched: false, causes: [] }, io_signals: [],
      run_readiness: { can_execute: true, can_resume: false, motion_clear: true, blocked_reasons: [] },
    });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getCellState().readiness?.can_execute).toBe(true);
    expect(source.getCellState().latch).toEqual({ latched: false, causes: [] });
    // Identical facts keep the cell state object; a changed fact replaces it.
    const heldCellState = source.getCellState();
    cellDelta({
      component_state: [], cell_latch: { latched: false, causes: [] }, io_signals: [],
      run_readiness: { can_execute: true, can_resume: false, motion_clear: true, blocked_reasons: [] },
    });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getCellState()).toBe(heldCellState);
    // The scenario now spans the 500 ms delay threshold. Keep the fixture's
    // session current with the owner's next 250 ms heartbeat.
    receiveHeartbeat(FakeWebSocket.shell, 3, '2');
    receivedClientSequence = '3';
    cellDelta({ cell_latch: { latched: false, causes: [] }, io_signals: [] });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getCellState()).toBe(heldCellState);
    cellDelta({ cell_latch: { latched: true, causes: [] } });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getCellState()).not.toBe(heldCellState);
    expect(source.getCellState().latch?.latched).toBe(true);
    cellDelta({ cell_latch: { latched: false, causes: [] } });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    cellDelta({ component_state: null, cell_latch: null, io_signals: null, run_readiness: null });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getCellState()).toEqual({ components: null, latch: null, io: null, readiness: null });

    cellDelta({ history: { application_start_id: TEST_START_ID, last_sequence: 27 } });
    expect(source.getHistoryMark()).toEqual({ applicationStartId: TEST_START_ID, lastSequence: 27 });
    cellDelta({ history: { application_start_id: TEST_START_ID, last_sequence: 44 } });
    expect(source.getHistoryMark()?.lastSequence).toBe(44);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(shellChanged).not.toHaveBeenCalled();
    expect(viewerChanged).not.toHaveBeenCalled();

    const cycle = structuredClone(initial.program_cycle) as Record<string, unknown>;
    cycle.execution_control_revision = 2;
    cycle.state = 'starting';
    const local = {
      complete: false,
      program_cycle: cycle,
      authoring_admission: {
        admission_generation: 2,
        authoring_allowed: false,
      },
      held_run_draft_edit_allowed: true,
    };
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: '2',
      received_client_sequence: '3',
      event_class: 'critical',
      control: {
        execution_control_revision: 2,
        freshness: controlFreshness(2),
      },
      shell: local,
    });
    receiveHeartbeat(FakeWebSocket.shell, 4, '3', CONTROL_SESSION_NUMBER, 2);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);

    const merged = source.getShellSnapshot().snapshot!;
    expect(source.getShellSnapshot().error).toBeNull();
    expect(merged.programCycle.state).toBe('starting');
    expect(merged.authoringAdmission).toEqual({
      admissionGeneration: 2, authoringAllowed: false,
    });
    // The backend's held-run Draft rule travels beside the admission.
    expect(merged.heldRunDraftEditAllowed).toBe(true);
    expect(merged.authoringWorkspace).toEqual({
      workspaceEpoch: 'workspace.epoch.1',
      workspaceRevision: 1,
      programDraftId: 'draft-1',
      programDraftRevision: 1,
      deploymentDraftId: 'deployment-draft-1',
      deploymentDraftRevision: 1,
    });
    expect(merged.snapshotSequence).toBe(initial.snapshot_sequence);
    expect(merged.runtime).toBe(source.getViewerSnapshot().snapshot?.runtime);
    expect(merged.alarms.ownerId).toBe('alarm.owner');
  });

  it('advances exact capture identity across visually equivalent heartbeats', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    const first = wireState(1);
    const manager = (first.runtime as {
      sections: { manager: { payload: Record<string, unknown> } };
    }).sections.manager;
    manager.payload = { apply: { records: [{ incomplete: true }] } };
    receiveControlSnapshot(FakeWebSocket.shell, first);
    animationFrames[0]!(16);
    const presented = source.getViewerSnapshot().snapshot;
    source.markViewerPresented(presented);
    expect(source.getPresentedRuntimeFrame()).toEqual({
      applicationStartId: TEST_START_ID, generation: 1,
    });

    const heartbeat = structuredClone(first);
    heartbeat.snapshot_sequence = 3;
    const heartbeatRuntime = heartbeat.runtime as Record<string, unknown>;
    heartbeatRuntime.projection_generation = 2;
    const sections = heartbeatRuntime.sections as Record<string, Record<string, unknown>>;
    sections.manager = { ...sections.manager, source_generation: 2 };
    receiveControlSnapshot(FakeWebSocket.shell, heartbeat);
    expect(animationFrames).toHaveLength(1);
    expect(source.getPresentedRuntimeFrame()).toEqual({
      applicationStartId: TEST_START_ID, generation: 2,
    });

    const sceneChange = structuredClone(heartbeat);
    sceneChange.snapshot_sequence = 4;
    const sceneRuntime = sceneChange.runtime as Record<string, unknown>;
    sceneRuntime.projection_generation = 3;
    const sceneSections = sceneRuntime.sections as Record<
      string, Record<string, unknown>
    >;
    sceneSections.logical_scene = {
      ...sceneSections.logical_scene,
      source_generation: 2,
    };
    receiveControlSnapshot(FakeWebSocket.shell, sceneChange);
    expect(animationFrames).toHaveLength(2);
    expect(source.getPresentedRuntimeFrame()?.generation).toBe(2);
    animationFrames[1]!(32);
    source.markViewerPresented(source.getViewerSnapshot().snapshot);
    expect(source.getPresentedRuntimeFrame()).toEqual({
      applicationStartId: TEST_START_ID, generation: 3,
    });

    // The Scene has already published. Apply completion must independently
    // reach the viewer rather than leave it holding the pending snapshot.
    const completed = structuredClone(sceneChange);
    completed.snapshot_sequence = 5;
    const completedRuntime = completed.runtime as typeof sceneRuntime;
    completedRuntime.projection_generation = 4;
    const completedSections = completedRuntime.sections as typeof sceneSections;
    completedSections.manager = {
      ...completedSections.manager,
      payload: { apply: { records: [{ incomplete: false }] } },
    };
    receiveControlSnapshot(FakeWebSocket.shell, completed);
    expect(animationFrames).toHaveLength(3);
    animationFrames[2]!(48);
    expect(source.getViewerSnapshot().snapshot?.runtime.sections.manager.payload)
      .toEqual({ apply: { records: [{ incomplete: false }] } });
    source.dispose();
  });

  it('keeps one socket per plane and coalesces a shell burst by delivery lane', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static instances: FakeWebSocket[] = [];
      readonly url: string;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        this.url = url;
        FakeWebSocket.instances.push(this);
      }

      close(): void {}

      open(): void {
        this.onopen?.();
      }

      send(): void {}

      sendFrame(value: unknown): void {
        this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback);
        return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    let viewerNotifications = 0;
    let shellNotifications = 0;
    source.subscribeViewer(() => { viewerNotifications += 1; });
    source.subscribeShell(() => { shellNotifications += 1; });
    source.setViewerDemand(true);
    source.setEnabled(true);

    expect(FakeWebSocket.instances).toHaveLength(2);
    expect(getHeadlessStateQualificationSnapshot()).toEqual(
      expect.objectContaining({
        sourceCount: 1,
        activeSockets: 0,
      }),
    );
    const shellSocket = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/control',
    )!;
    const viewerSocket = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
    )!;
    viewerSocket.open();
    expect(getHeadlessStateQualificationSnapshot()).toEqual(
      expect.objectContaining({
        activeSockets: 1,
        maxActiveSockets: 1,
      }),
    );
    synchronizeControl(shellSocket);
    const initialShell = wireState(1);
    (initialShell.program_cycle as Record<string, unknown>)
      .execution_control_revision = 1;
    receiveControlSnapshot(shellSocket, initialShell);
    const viewerBaseline = viewerNotifications;
    const shellBaseline = shellNotifications;
    for (let generation = 2; generation <= 100; generation += 1) {
      const shell = wireState(generation);
      (shell.program_cycle as Record<string, unknown>).execution_control_revision = 1;
      receiveControlSnapshot(shellSocket, shell);
    }
    expect(animationFrames).toHaveLength(1);
    expect(source.getViewerSnapshot().error).toBeNull();
    expect(viewerNotifications).toBe(viewerBaseline);
    expect(shellNotifications).toBe(shellBaseline);

    animationFrames[0]!(16);
    expect(viewerNotifications).toBe(viewerBaseline + 1);
    expect(source.getViewerSnapshot().snapshot?.runtime.projectionGeneration).toBe(100);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS - 1);
    expect(shellNotifications).toBe(shellBaseline);
    vi.advanceTimersByTime(1);
    expect(shellNotifications).toBe(shellBaseline + 1);
    expect(source.getShellSnapshot().snapshot?.runtime.projectionGeneration).toBe(100);
    expect(FakeWebSocket.instances).toHaveLength(2);
    source.dispose();
    expect(getHeadlessStateQualificationSnapshot().activeSockets).toBe(0);
  });

  it('counts only opened sockets through a failed transport reconnect', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static instances: FakeWebSocket[] = [];
      readonly url: string;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        this.url = url;
        FakeWebSocket.instances.push(this);
      }

      open(): void {
        this.onopen?.();
      }

      fail(): void {
        this.onerror?.();
        this.onclose?.();
      }

      close(): void {
        this.onclose?.();
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    const initialCreations = getHeadlessStateQualificationSnapshot().socketCreations;
    source.setViewerDemand(true);
    source.setEnabled(true);
    expect(source.getExecutionObservationTransportStatus()).toMatchObject({
      phase: 'connecting',
    });
    expect(FakeWebSocket.instances).toHaveLength(2);
    expect(getHeadlessStateQualificationSnapshot()).toEqual(
      expect.objectContaining({
        activeSockets: 0,
        socketCreations: initialCreations + 1,
      }),
    );

    const firstViewer = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
    )!;
    firstViewer.open();
    expect(source.getExecutionObservationTransportStatus()).toMatchObject({
      phase: 'waiting',
    });
    expect(getHeadlessStateQualificationSnapshot().activeSockets).toBe(1);
    firstViewer.fail();
    expect(source.getExecutionObservationTransportStatus()).toMatchObject({
      phase: 'reconnecting',
    });
    expect(getHeadlessStateQualificationSnapshot().activeSockets).toBe(0);

    vi.advanceTimersByTime(1000);
    expect(FakeWebSocket.instances).toHaveLength(3);
    expect(getHeadlessStateQualificationSnapshot().activeSockets).toBe(0);
    FakeWebSocket.instances[2]!.open();
    // A reopened socket is not a recovered view; only its first sample is.
    expect(source.getExecutionObservationTransportStatus()).toMatchObject({
      phase: 'reconnecting',
    });
    expect(getHeadlessStateQualificationSnapshot()).toEqual(
      expect.objectContaining({
        activeSockets: 1,
        maxActiveSockets: 1,
      }),
    );
    source.dispose();
    expect(source.getExecutionObservationTransportStatus()).toEqual({
      phase: 'disabled', message: null,
    });
    expect(getHeadlessStateQualificationSnapshot().activeSockets).toBe(0);
  });

  it.each(['disconnect', 'model rejection', 'explicit reconnect'])(
    'keeps viewer delivery independent of control health and drops unapplied frames on %s', (recovery) => {
    vi.useFakeTimers();
    const animationFrames = new Map<number, FrameRequestCallback>();
    let nextAnimationFrame = 0;
    class FakeWebSocket {
      static readonly OPEN = 1;
      static instances: FakeWebSocket[] = [];
      readonly url: string;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        this.url = url;
        FakeWebSocket.instances.push(this);
      }

      open(): void { this.onopen?.(); }
      send(value: string): void { this.sent.push(value); }
      sendFrame(value: unknown): void {
        this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
      }
      fail(): void {
        this.readyState = 3;
        this.onerror?.();
        this.onclose?.();
      }
      close(code = 1000): void {
        if (code !== 1000 && (code < 3000 || code > 4999)) {
          throw new Error('browser WebSocket.close rejects reserved protocol codes');
        }
        if (this.readyState !== FakeWebSocket.OPEN) return;
        this.readyState = 3;
        this.onclose?.();
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        nextAnimationFrame += 1;
        animationFrames.set(nextAnimationFrame, callback);
        return nextAnimationFrame;
      },
      cancelAnimationFrame: (id: number) => { animationFrames.delete(id); },
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    const applied: number[] = [];
    const received: number[] = [];
    source.subscribeExecutionObservation(() => {
      const frame = source.getLatestExecutionObservation();
      if (frame !== null) received.push(frame.sourceSequence);
    });
    const render = () => {
      const frame = source.getLatestExecutionObservation()!;
      applied.push(frame.sourceSequence);
      source.markExecutionObservationApplied(frame);
    };
    source.setViewerDemand(true);
    source.setEnabled(true);
    const viewer = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
    )!;
    viewer.open();
    viewer.sendFrame(wireObservation(1));
    expect(received).toEqual([1]);
    expect(animationFrames.size).toBe(0);
    render();
    expect(applied).toEqual([1]);

    viewer.sendFrame(wireObservation(2));
    expect(received).toEqual([1, 2]);
    const control = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/control',
    )!;
    control.onerror?.();
    expect(source.getShellSnapshot().transportStatus).toBe('disconnected');
    expect(animationFrames.size).toBe(0);
    render();
    expect(applied).toEqual([1, 2]);

    viewer.sendFrame(wireObservation(3));
    if (recovery === 'disconnect') viewer.fail();
    else if (recovery === 'model rejection') {
      source.rejectExecutionObservation(source.getLatestExecutionObservation()!);
      // A model transition discards the incompatible frame in place. It must
      // not replace the socket and create reconnect churn while the structural
      // model refreshes.
      expect(source.getExecutionObservationTransportStatus()).toMatchObject({
        phase: 'synchronizing',
      });
      expect(viewer.readyState).toBe(FakeWebSocket.OPEN);
      expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({
        last_applied: { source_sequence: 3 },
      });
      source.markExecutionObservationApplied(source.getLatestExecutionObservation()!);
      expect(source.getExecutionObservationTransportStatus()).toMatchObject({
        phase: 'live',
      });
    } else source.reconnect();
    expect(animationFrames.size).toBe(0);
    expect(source.getLatestExecutionObservation()?.sourceSequence).toBe(
      recovery === 'model rejection' ? 3 : 2,
    );

    let replacement = viewer;
    if (recovery !== 'model rejection') {
      vi.advanceTimersByTime(1_000);
      replacement = FakeWebSocket.instances.filter(
        (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
      ).at(-1)!;
      replacement.open();
    }
    replacement.sendFrame(wireObservation(4));
    // A repeated unrendered frame is not an applied acknowledgement.
    replacement.sendFrame(wireObservation(4));
    expect(replacement.sent.length).toBeGreaterThanOrEqual(
      recovery === 'model rejection' ? 2 : 1,
    );
    expect(animationFrames.size).toBe(0);
    expect(received.at(-1)).toBe(4);
    expect(JSON.parse(replacement.sent.at(-1)!).last_applied?.source_sequence).not.toBe(4);
    render();

    expect(applied).toEqual([1, 2, 4]);
    expect(source.getLatestExecutionObservation()?.sourceSequence).toBe(4);
    expect(JSON.parse(replacement.sent.at(-1)!)).toMatchObject({
      last_applied: { source_sequence: 4 },
    });
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('renews one visible static demand for more than 24 hours without frame work', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static readonly OPEN = 1;
      static instances: FakeWebSocket[] = [];
      readonly url: string;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        this.url = url;
        FakeWebSocket.instances.push(this);
      }

      close(): void {
        this.readyState = 3;
      }

      open(): void {
        this.onopen?.();
      }

      send(message: string): void {
        this.sent.push(message);
      }

      sendFrame(value: unknown): void {
        this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback);
        return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    let observationNotifications = 0;
    source.subscribeExecutionObservation(() => { observationNotifications += 1; });
    source.setViewerDemand(true);
    source.setEnabled(true);
    const viewer = FakeWebSocket.instances.find(
      (socket) => new URL(socket.url).pathname === '/ws/scene/viewer',
    )!;
    viewer.open();
    viewer.sendFrame(wireObservation(1));
    expect(animationFrames).toHaveLength(0);
    expect(observationNotifications).toBe(1);
    const frame = source.getLatestExecutionObservation();
    expect(frame).not.toBeNull();
    source.markExecutionObservationApplied(frame!);
    const appliedNotifications = observationNotifications;

    vi.advanceTimersByTime(25 * 60 * 60 * 1000);

    expect(FakeWebSocket.instances).toHaveLength(2);
    expect(animationFrames).toHaveLength(0);
    expect(observationNotifications).toBe(appliedNotifications);
    expect(source.getLatestExecutionObservation()).toBe(frame);
    expect(viewer.sent.length).toBeGreaterThan(6_000);
    expect(viewer.sent.every((message) => {
      const credit = JSON.parse(message) as Record<string, unknown>;
      return credit.schema_version
          === 'manyforge.execution_observation_credit.v2';
    })).toBe(true);
    expect(JSON.parse(viewer.sent.at(-1)!).last_applied).not.toHaveProperty('application_start_id');
    expect(JSON.parse(viewer.sent.at(-1)!)).toMatchObject({
      last_applied: {
        source_epoch: 'joint-source.1',
        source_sequence: 1,
      },
    });
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('fails shell authority closed while retaining coherent viewer structure', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void {}

      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback);
        return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(7));
    animationFrames.shift()!(16);
    const coherent = source.getViewerSnapshot().snapshot;
    expect(coherent?.runtime.projectionGeneration).toBe(7);
    source.markViewerPresented(coherent);

    FakeWebSocket.shell.onerror?.();

    expect(source.getShellSnapshot()).toMatchObject({
      snapshot: coherent,
      error: 'Headless WebSocket transport failed.',
    });
    expect(source.getViewerSnapshot()).toMatchObject({
      snapshot: coherent,
      error: 'Headless WebSocket transport failed.',
    });
    expect(source.getPresentedRuntimeFrame()).toEqual({
      applicationStartId: TEST_START_ID, generation: 7,
    });
    source.dispose();
  });

  it('disables control while delayed or stale and recovers without reconnect churn', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readyState = FakeWebSocket.OPEN;
      closed = false;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void {
        this.closed = true;
        this.readyState = 3;
        this.onclose?.();
      }

      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getShellSnapshot().error).toBeNull();

    vi.advanceTimersByTime(450);
    expect(source.getShellSnapshot()).toMatchObject({
      snapshot: expect.any(Object),
      error: 'Control connection is delayed; commands other than Stop are disabled.',
      transportStatus: 'delayed',
      semanticStatus: 'current',
    });

    receiveHeartbeat(FakeWebSocket.shell, 3, '2');
    expect(source.getShellSnapshot().error).toContain('delayed');
    receiveHeartbeat(FakeWebSocket.shell, 4, '3');
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getShellSnapshot().error).toBeNull();

    vi.advanceTimersByTime(500);
    expect(source.getShellSnapshot().error).toContain('delayed');
    vi.advanceTimersByTime(500);
    expect(FakeWebSocket.shell.closed).toBe(false);
    expect(source.getShellSnapshot()).toMatchObject({
      snapshot: expect.any(Object),
      error: 'Control connection is stale; commands other than Stop are disabled.',
      transportStatus: 'stale',
      semanticStatus: 'current',
    });

    const retainedSocket = FakeWebSocket.shell;
    // The first delayed challenge is echoed but cannot itself prove recovery.
    receiveHeartbeat(retainedSocket, 5, '4');
    expect(source.getShellSnapshot().error).toContain('stale');
    // The following challenge confirms that post-delay echo and restores the
    // exact same session without a cold snapshot or a replacement socket.
    receiveHeartbeat(retainedSocket, 6, '5');
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(FakeWebSocket.shell).toBe(retainedSocket);
    expect(retainedSocket.closed).toBe(false);
    expect(source.getShellSnapshot()).toMatchObject({
      snapshot: expect.any(Object),
      error: null,
    });
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('marks retained global rules not current while delayed, stale or unavailable', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; this.onclose?.(); }
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    const rulesChanged = vi.fn();
    source.subscribeGlobalRules(rulesChanged);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, {
      ...wireState(1), global_rules: [{ rule_id: 'door', state: 'clear', keys: [] }],
    });
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    const rows = source.getGlobalRules();
    expect(rows).toEqual([{ ruleId: 'door', state: 'clear', keys: [] }]);
    expect(source.getGlobalRulesCurrent()).toBe(true);

    // Delayed: same session, rows retained, not current; subscribers woken.
    rulesChanged.mockClear();
    vi.advanceTimersByTime(450);
    expect(source.getShellSnapshot().transportStatus).toBe('delayed');
    expect(source.getGlobalRulesCurrent()).toBe(false);
    expect(source.getGlobalRules()).toBe(rows);
    expect(rulesChanged).toHaveBeenCalledTimes(1);

    // Stale: still not current, rows still retained.
    vi.advanceTimersByTime(500);
    expect(source.getShellSnapshot().transportStatus).toBe('stale');
    expect(source.getGlobalRulesCurrent()).toBe(false);
    expect(source.getGlobalRules()).toBe(rows);

    // Recovery in the same session: current again, subscribers woken.
    rulesChanged.mockClear();
    receiveHeartbeat(FakeWebSocket.shell, 3, '2');
    receiveHeartbeat(FakeWebSocket.shell, 4, '3');
    expect(source.getShellSnapshot().transportStatus).toBe('connected');
    expect(source.getGlobalRulesCurrent()).toBe(true);
    expect(rulesChanged).toHaveBeenCalledTimes(1);

    // Semantic unavailable on a connected transport: not current.
    rulesChanged.mockClear();
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'heartbeat_challenge',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      challenge_sequence: '5',
      received_client_sequence: '4',
      semantic_status: 'unavailable',
      semantic_reason: 'owner_unavailable',
      freshness: null,
    });
    expect(source.getShellSnapshot()).toMatchObject({
      transportStatus: 'connected', semanticStatus: 'unavailable',
      error: 'Control state is unavailable (owner_unavailable); commands other than Stop are disabled.',
    });
    expect(source.getGlobalRulesCurrent()).toBe(false);
    expect(source.getGlobalRules()).toBe(rows);
    expect(rulesChanged).toHaveBeenCalledTimes(1);

    rulesChanged.mockClear();
    receiveHeartbeat(FakeWebSocket.shell, 6, '5');
    expect(source.getGlobalRulesCurrent()).toBe(true);
    expect(rulesChanged).toHaveBeenCalledTimes(1);
    source.dispose();
  });

  it('marks global rules not current as soon as a projection error revokes control', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      static closeRequests = 0;
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      // The browser delivers the close event asynchronously.
      close(): void { FakeWebSocket.closeRequests += 1; }
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    const rulesChanged = vi.fn();
    source.subscribeGlobalRules(rulesChanged);
    source.setEnabled(true);
    const withRules = { ...wireState(1), global_rules: [{ rule_id: 'door', state: 'clear', keys: [] }] };
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, withRules);
    const rows = source.getGlobalRules();
    expect(source.getGlobalRulesCurrent()).toBe(true);

    // An invalid projection revokes control before its close arrives.
    rulesChanged.mockClear();
    const failing = FakeWebSocket.shell;
    failing.onmessage?.({ data: '{"not":"a control message"' } as MessageEvent);
    expect(FakeWebSocket.closeRequests).toBe(1);
    expect(source.getShellSnapshot().transportStatus).toBe('connected');
    expect(source.getGlobalRulesCurrent()).toBe(false);
    expect(source.getGlobalRules()).toBe(rows);
    expect(rulesChanged).toHaveBeenCalledTimes(1);

    // The close clears the session's rows.
    rulesChanged.mockClear();
    failing.readyState = 3;
    failing.onclose?.();
    expect(source.getGlobalRules()).toBeNull();
    expect(source.getGlobalRulesCurrent()).toBe(false);
    expect(rulesChanged).toHaveBeenCalledTimes(1);

    // Reconnect and recovery: a new session's snapshot is current again.
    vi.advanceTimersByTime(1000); // RECONNECT_DELAY_MS
    expect(FakeWebSocket.shell).not.toBe(failing);
    synchronizeControl(FakeWebSocket.shell, 2);
    receiveControlSnapshot(FakeWebSocket.shell, withRules, 2);
    expect(source.getGlobalRules()).toEqual([{ ruleId: 'door', state: 'clear', keys: [] }]);
    // The re-sent disconnect and invalid-projection incidents, and the
    // latter's resolution, took client sequences: rows stay not current until
    // the heartbeat confirms the latest echo.
    expect(source.getGlobalRulesCurrent()).toBe(false);
    const latestClientSequence = (source as unknown as { controlClientSequence: number })
      .controlClientSequence;
    receiveHeartbeat(FakeWebSocket.shell, 3, String(latestClientSequence), 2);
    expect(source.getShellSnapshot().transportStatus).toBe('connected');
    expect(source.getGlobalRulesCurrent()).toBe(true);
    source.dispose();
  });

  it('freezes the viewer frame while delayed or stale until identity changes', () => {
    vi.useFakeTimers();
    const animationFrames: FrameRequestCallback[] = [];
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: (callback: FrameRequestCallback) => {
        animationFrames.push(callback); return animationFrames.length;
      },
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    let stateSequence = 1;
    const runtimeDelta = (runtime: unknown) => receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: String(++stateSequence),
      received_client_sequence: '2',
      event_class: 'cold',
      control: {
        execution_control_revision: 1,
        freshness: controlFreshness(1),
      },
      shell: { complete: false, runtime },
    });

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    animationFrames.shift()!(16);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    const coherent = source.getViewerSnapshot().snapshot;

    vi.advanceTimersByTime(500);
    expect(source.getViewerSnapshot()).toMatchObject({
      transportStatus: 'delayed', snapshot: coherent,
    });
    // An unverified Scene update in the same identity does not move the
    // retained frame, neither on arrival nor at the stale classification.
    const sceneUpdate = wireState(1).runtime as Record<string, unknown>;
    const sections = sceneUpdate.sections as Record<string, Record<string, unknown>>;
    sections.logical_scene = { ...sections.logical_scene, source_generation: 2 };
    runtimeDelta(sceneUpdate);
    expect(animationFrames).toHaveLength(0);
    vi.advanceTimersByTime(500);
    expect(source.getViewerSnapshot()).toMatchObject({
      transportStatus: 'stale', snapshot: coherent,
    });
    expect(source.getShellSnapshot().snapshot?.runtime.sections.logicalScene.sourceGeneration)
      .toBe(2);

    // A new owner identity crosses the barrier: the frozen frame is dropped.
    const ownerChange = structuredClone(sceneUpdate);
    (ownerChange.sections as Record<string, Record<string, unknown>>).manager.source_owner_id =
      'source.owner.2';
    runtimeDelta(ownerChange);
    expect(animationFrames).toHaveLength(1);
    animationFrames.shift()!(32);
    expect(source.getViewerSnapshot().snapshot?.runtime.sections.manager.sourceOwnerId)
      .toBe('source.owner.2');
    source.dispose();
  });

  it('does not publish the shell for deltas that change only delivery diagnostics', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static shell: FakeWebSocket;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;
      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void {}
      send(): void {}
    }
    vi.stubGlobal('window', { location: { href: 'http://composer.test/' } });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    let stateSequence = 1;
    const runtimeDelta = (runtime: unknown) => receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'delta',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      state_sequence: String(++stateSequence),
      received_client_sequence: '2',
      event_class: 'cold',
      control: {
        execution_control_revision: 1,
        freshness: controlFreshness(1),
      },
      shell: { complete: false, runtime },
    });
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    const shellChanged = vi.fn();
    source.subscribeShell(shellChanged);
    const published = source.getShellSnapshot();

    const diagnosticRuntime = (projectionGeneration: number, ageNs: number) => {
      const runtime = wireState(1).runtime as Record<string, unknown>;
      runtime.projection_generation = projectionGeneration;
      const sections = runtime.sections as Record<string, Record<string, unknown>>;
      sections.manager = {
        ...sections.manager, source_generation: projectionGeneration, receiver_age_ns: ageNs,
      };
      sections.scene_runtime = {
        ...sections.scene_runtime, source_generation: projectionGeneration, receiver_age_ns: ageNs,
      };
      return runtime;
    };
    runtimeDelta(diagnosticRuntime(2, 5));
    runtimeDelta(diagnosticRuntime(3, 9));
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(shellChanged).not.toHaveBeenCalled();
    expect(source.getShellSnapshot()).toBe(published);

    // A visible change still publishes, carrying the newest data.
    const visible = diagnosticRuntime(4, 11);
    (visible.sections as Record<string, Record<string, unknown>>).manager.freshness = 'stale';
    runtimeDelta(visible);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(shellChanged).toHaveBeenCalledTimes(1);
    expect(source.getShellSnapshot().snapshot?.runtime.projectionGeneration).toBe(4);
    source.dispose();
  });

  it('echoes a newer semantic heartbeat while its replaceable projection catches up', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      closed = false;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void {
        this.closed = true;
        this.readyState = 3;
      }

      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getShellSnapshot().error).toBeNull();

    receiveHeartbeat(FakeWebSocket.shell, 3, '2', CONTROL_SESSION_NUMBER, 2);

    expect(FakeWebSocket.shell.closed).toBe(false);
    expect(JSON.parse(FakeWebSocket.shell.sent.at(-1)!)).toMatchObject({
      message_kind: 'heartbeat_echo',
      challenge_sequence: '3',
    });
    expect(source.getShellSnapshot().error).toBe(
      'Control state is synchronizing; commands other than Stop are disabled.',
    );
    expect(source.getShellSnapshot()).toMatchObject({
      transportStatus: 'connected',
      transportError: null,
      semanticStatus: 'synchronizing',
      semanticReason: 'control_projection_synchronizing',
    });

    receiveControlSnapshot(FakeWebSocket.shell, wireState(2));

    expect(FakeWebSocket.shell.closed).toBe(false);
    expect(source.getShellSnapshot().error).toBeNull();
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('classifies missing heartbeat independently during initial synchronization', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readyState = FakeWebSocket.OPEN;
      closed = false;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void {
        this.closed = true;
        this.readyState = 3;
        this.onclose?.();
      }

      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'server_hello',
      application_start_id: TEST_START_ID,
      control_session_number: CONTROL_SESSION_NUMBER,
      heartbeat_period_ns: 250_000_000,
      heartbeat_delayed_ns: 500_000_000,
      heartbeat_stale_ns: 1_000_000_000,
      maximum_message_bytes: 65_536,
      maximum_messages_per_second: 64,
    });

    vi.advanceTimersByTime(10_000);
    expect(FakeWebSocket.shell.closed).toBe(false);
    expect(source.getShellSnapshot()).toMatchObject({
      snapshot: null,
      error: 'Control connection is stale; commands other than Stop are disabled.',
    });
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('sends a client hello without a client incarnation and reads the server hello session number and A', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static instances: FakeWebSocket[] = [];
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      closed: number | null = null;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.instances.push(this);
      }
      close(code?: number): void { this.closed = code ?? 1000; this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    const socket = FakeWebSocket.instances[0]!;
    socket.onopen?.();
    // Headless requires the browser's identity in the hello (it refuses the
    // session without it).
    expect(JSON.parse(socket.sent[0]!)).toEqual({
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'client_hello',
      supported_versions: ['manyforge.execution_control.v7'],
      client_incarnation: expect.stringMatching(/^control-client\.[A-Za-z0-9_-]{8,256}$/),
      source_label: 'operator_ui',
    });
    const hello = (override: Record<string, unknown>) => ({
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'server_hello',
      application_start_id: TEST_START_ID,
      control_session_number: 7,
      heartbeat_period_ns: 250_000_000,
      heartbeat_delayed_ns: 500_000_000,
      heartbeat_stale_ns: 1_000_000_000,
      maximum_message_bytes: 65_536,
      maximum_messages_per_second: 64,
      ...override,
    });
    // A text session id, a missing or all-zero `A` and a v2 receiver
    // incarnation in place of `A` are invalid hellos.
    for (const invalid of [
      hello({ control_session_number: 'control-session.1' }),
      hello({ control_session_number: 0 }),
      hello({ application_start_id: undefined }),
      hello({ application_start_id: '0000000000000000' }),
      hello({ application_start_id: 'receiver.1' }),
    ]) {
      receiveControl(socket, invalid);
      expect(socket.closed).toBe(4002);
      socket.closed = null;
      socket.readyState = FakeWebSocket.OPEN;
    }
    receiveControl(socket, hello({}));
    receiveControl(socket, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'heartbeat_challenge',
      control_session_number: 7,
      server_sequence: '1',
      challenge_sequence: '1',
      received_client_sequence: null,
      semantic_status: 'current',
      semantic_reason: null,
      freshness: controlFreshness(1),
    });
    expect(socket.closed).toBeNull();
    const echo = socket.sent.map((value) => JSON.parse(value) as Record<string, unknown>)
      .find((value) => value.message_kind === 'heartbeat_echo');
    expect(echo).toMatchObject({ control_session_number: 7, challenge_sequence: '1' });
    expect(echo).not.toHaveProperty('control_session_id');
    // A typed error frame is shown; the close that follows reconnects.
    receiveControl(socket, {
      message_kind: 'error',
      error: { code: 'control_link_closed', message: 'Control connection closed' },
    });
    expect(socket.closed).toBeNull();
    // A frame of another session number is invalid.
    receiveControl(socket, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'heartbeat_challenge',
      control_session_number: 8,
      server_sequence: '2',
      challenge_sequence: '2',
      received_client_sequence: '1',
      semantic_status: 'current',
      semantic_reason: null,
      freshness: controlFreshness(1),
    });
    expect(socket.closed).toBe(4002);
    source.dispose();
  });

  it('reports one durable disconnect episode after the same browser reconnects', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static instances: FakeWebSocket[] = [];
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor() { FakeWebSocket.instances.push(this); }
      send(value: string): void { this.sent.push(value); }
      close(): void { this.readyState = 3; }
      fail(): void {
        this.readyState = 3;
        this.onclose?.();
      }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    const first = FakeWebSocket.instances[0]!;
    synchronizeControl(first);
    receiveControlSnapshot(first, wireState(1));
    first.fail();
    expect(source.getShellSnapshot().error).toContain('disconnected');

    vi.advanceTimersByTime(1_000);
    const replacement = FakeWebSocket.instances[1]!;
    replacement.onopen?.();
    synchronizeControl(replacement, 2);
    receiveHeartbeat(replacement, 3, '3', 2);
    receiveControlSnapshot(replacement, wireState(1), 2, '3');
    const transitions = replacement.sent
      .map((value) => JSON.parse(value) as Record<string, unknown>)
      .filter((value) => value.message_kind === 'client_incident');
    expect(transitions.map((value) => ({
      kind: value.incident_kind,
      phase: value.phase,
    }))).toEqual([
      { kind: 'control_disconnected', phase: 'activated' },
      { kind: 'control_disconnected', phase: 'resolved' },
    ]);
    expect(source.getShellSnapshot().error).toBeNull();
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('does not renew readiness from unconfirmed one-way heartbeat traffic', () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void { this.readyState = 3; }
      send(): void {}
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    vi.advanceTimersByTime(250);
    receiveHeartbeat(FakeWebSocket.shell, 3, '2');
    vi.advanceTimersByTime(250);
    receiveHeartbeat(FakeWebSocket.shell, 4, '2');
    vi.advanceTimersByTime(249);
    receiveHeartbeat(FakeWebSocket.shell, 5, '2');
    expect(source.getShellSnapshot().error).toBeNull();
    vi.advanceTimersByTime(1);
    expect(source.getShellSnapshot().error).toContain('delayed');
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('matches a receipt by its client sequence under a newer cumulative watermark without inventing lifecycle state', async () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    const before = source.getShellSnapshot().snapshot?.programCycle.state;
    const receiptPromise = source.sendExecutionCommand(
      'program_reset',
      { program_run_id: 3 },
    );
    const command = JSON.parse(FakeWebSocket.shell.sent.at(-1)!) as {
      client_sequence: string;
    };
    // A WebSocket command carries no request id, request key, correlation id
    // or `A`: the session number and client sequence name it.
    expect(command).toEqual({
      message_kind: 'command',
      control_session_number: CONTROL_SESSION_NUMBER,
      client_sequence: command.client_sequence,
      command: {
        command_envelope: {
          schema_version: 'manyforge.execution_command.v2',
          command_kind: 'program_reset',
          source_label: 'operator_ui',
          control_session_number: CONTROL_SESSION_NUMBER,
          client_sequence: command.client_sequence,
          freshness: controlFreshness(1),
          expected_execution_control_revision: 1,
        },
        payload: { program_run_id: 3 },
      },
    });
    expect(command.client_sequence).toMatch(/^[1-9][0-9]*$/);
    for (const draftRevision of [2, 3]) {
      receiveControl(FakeWebSocket.shell, {
        schema_version: 'manyforge.execution_control.v7',
        message_kind: 'delta',
        control_session_number: CONTROL_SESSION_NUMBER,
        server_sequence: nextControlServerSequence(FakeWebSocket.shell),
        event_class: 'cold',
        control: null,
        shell: {
          schema_version: 'manyforge.composer_headless_state.v4',
          complete: false,
          authoring_workspace_containment: null,
          application_start_id: TEST_START_ID,
          snapshot_sequence: draftRevision + 1,
          authoring_workspace: {
            workspace_epoch: 'workspace.epoch.1',
            workspace_revision: draftRevision,
            program_draft_id: 'draft-1',
            program_draft_revision: draftRevision,
            deployment_draft_id: 'deployment-draft-1',
            deployment_draft_revision: 1,
          },
        },
      });
    }
    expect(
      source.getShellSnapshot().snapshot?.authoringWorkspace.programDraftRevision,
    ).toBe(1);
    receiveControl(FakeWebSocket.shell, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'command_receipt',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(FakeWebSocket.shell),
      received_client_sequence: String(BigInt(command.client_sequence) + 2n),
      emitted_monotonic_ns: '200',
      receipt: {
        schema_version: 'manyforge.execution_command_receipt.v3',
        request_key: null,
        command: null,
        control_session_number: CONTROL_SESSION_NUMBER,
        client_sequence: command.client_sequence,
        received_server_sequence: '10',
        received_monotonic_ns: '100',
        disposition: 'received',
        code: 'program_reset_received',
        execution_control_revision: 1,
        current_identity: { cycle_generation: 1 },
      },
      result: { accepted: true },
    });

    await expect(receiptPromise).resolves.toMatchObject({
      controlSessionNumber: CONTROL_SESSION_NUMBER,
      clientSequence: command.client_sequence,
      disposition: 'received',
      receivedServerSequence: '10',
      receivedMonotonicNs: '100',
      emittedMonotonicNs: '200',
    });
    await Promise.resolve();
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getShellSnapshot().snapshot?.programCycle.state).toBe(before);
    expect(
      source.getShellSnapshot().snapshot?.authoringWorkspace.programDraftRevision,
    ).toBe(3);
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('keeps the connection after an unconfirmed command and clears its latch on the watermark', async () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static instances: FakeWebSocket[] = [];
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor() { FakeWebSocket.instances.push(this); }

      close(): void {
        if (this.readyState !== FakeWebSocket.OPEN) return;
        this.readyState = 3;
        this.onclose?.();
      }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    const first = FakeWebSocket.instances[0]!;
    synchronizeControl(first);
    receiveControlSnapshot(first, wireState(1));
    (source as unknown as { clearControlHeartbeatWatch: () => void })
      .clearControlHeartbeatWatch();
    const frames = () => first.sent.map((value) => JSON.parse(value) as Record<string, unknown>);
    const commands = () => frames().filter((value) => value.message_kind === 'command') as Array<{
      client_sequence: string; command: { command_envelope: { command_kind: string } };
    }>;
    const pending = source.sendExecutionCommand(
      'program_reset', {},
    );
    const rejection = expect(pending).rejects.toThrow(
      'Command delivery is unconfirmed',
    );
    const resetSequence = commands()[0]!.client_sequence;

    vi.advanceTimersByTime(1_000);
    await rejection;
    // The lost receipt names the WebSocket command it belongs to.
    await expect(pending).rejects.toMatchObject({
      command: { controlSessionNumber: CONTROL_SESSION_NUMBER, clientSequence: resetSequence },
    });
    // The socket stays open; the event is recorded with kind and sequence.
    expect(first.readyState).toBe(FakeWebSocket.OPEN);
    expect(FakeWebSocket.instances).toHaveLength(1);
    expect(frames().find((value) => value.message_kind === 'client_incident')).toMatchObject({
      incident_kind: 'command_delivery_unconfirmed',
      phase: 'activated',
      reason_code: `command_watermark_missing:program_reset:${resetSequence}`,
    });
    expect(source.getShellSnapshot().transportError)
      .toBe('Command delivery is unconfirmed; commands other than Stop are disabled.');
    expect(source.getShellSnapshot().commandLatch).toBe(true);
    // Commands other than Stop stay disabled; a Stop goes out.
    await expect(source.sendExecutionCommand('program_reset', {}))
      .rejects.toThrow('Control connection is not synchronized.');
    const stop = source.sendExecutionCommand('program_motion_stop', {});
    void stop.catch(() => undefined);
    expect(commands().map((value) => value.command.command_envelope.command_kind))
      .toEqual(['program_reset', 'program_motion_stop']);

    // The owner's watermark reaches the late command: the latch clears.
    receiveHeartbeat(first, 3, resetSequence);
    expect(source.getShellSnapshot().transportError).toBeNull();
    expect(frames()).toEqual(expect.arrayContaining([
      expect.objectContaining({
        incident_kind: 'command_delivery_unconfirmed',
        phase: 'resolved',
        reason_code: 'client_incident_recovered',
      }),
    ]));
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('keeps a watermarked command pending while applying backend lifecycle', async () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    const socket = FakeWebSocket.shell;
    synchronizeControl(socket);
    receiveControlSnapshot(socket, wireState(1));
    const pending = source.sendExecutionCommand(
      'program_reset', {},
    );
    const command = JSON.parse(socket.sent.at(-1)!) as { client_sequence: string };
    receiveHeartbeat(socket, 3, command.client_sequence);
    (source as unknown as { clearControlHeartbeatWatch: () => void })
      .clearControlHeartbeatWatch();
    let settled = false;
    void pending.finally(() => { settled = true; });

    vi.advanceTimersByTime(1_000);
    await Promise.resolve();
    expect(settled).toBe(false);
    expect(socket.readyState).toBe(FakeWebSocket.OPEN);
    expect(source.getShellSnapshot().error).toBeNull();

    const resetting = wireState(2);
    (resetting.program_cycle as Record<string, unknown>).state = 'resetting';
    Object.assign(resetting.program_cycle as Record<string, unknown>, {
      current_command_kind: 'program_reset', reset_phase: 'restoring_scene',
      reset_options: { reload_initial_scene: true, reset_robot_position: false, reset_stored_values: false },
    });
    receiveControlSnapshot(socket, resetting, CONTROL_SESSION_NUMBER, command.client_sequence);
    vi.advanceTimersByTime(HEADLESS_SHELL_PUBLICATION_MS);
    expect(source.getShellSnapshot().snapshot?.programCycle.state).toBe('resetting');
    expect(settled).toBe(false);

    receiveControl(socket, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'command_receipt',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(socket),
      received_client_sequence: command.client_sequence,
      emitted_monotonic_ns: '200',
      receipt: {
        schema_version: 'manyforge.execution_command_receipt.v3',
        request_key: null,
        command: null,
        control_session_number: CONTROL_SESSION_NUMBER,
        client_sequence: command.client_sequence,
        received_server_sequence: '10',
        received_monotonic_ns: '100',
        disposition: 'received',
        code: 'program_reset_received',
        execution_control_revision: 2,
        current_identity: { cycle_generation: 1 },
      },
      result: null,
    });
    await expect(pending).resolves.toMatchObject({
      clientSequence: command.client_sequence,
      disposition: 'received',
    });
    source.dispose();
    expect(vi.getTimerCount()).toBe(0);
  });

  it('does not couple a coalesced velocity update to one discrete command', async () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);

    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    const internal = source as unknown as {
      latest: { executionControlStatus: { applicationStartId: string } | null } | null;
    };
    expect(internal.latest).not.toBeNull();
    internal.latest!.executionControlStatus = { applicationStartId: TEST_START_ID };

    const scale = source.sendExecutionCommand(
      'runtime_scale', { scale: 0.5 },
    );
    const reset = source.sendExecutionCommand(
      'program_reset', {},
    );
    const commands = FakeWebSocket.shell.sent
      .map((value) => JSON.parse(value) as Record<string, unknown>)
      .filter((value) => value.message_kind === 'command') as Array<{
        command: { command_envelope: { command_kind: string } };
      }>;
    expect(commands.map((value) => value.command.command_envelope.command_kind))
      .toEqual(['runtime_scale', 'program_reset']);
    await expect(source.sendExecutionCommand(
      'runtime_scale', { scale: 0.6 },
    )).rejects.toThrow('runtime velocity update is pending');
    await expect(source.sendExecutionCommand(
      'program_reset', {},
    )).rejects.toThrow('ordinary control command is pending');

    const scaleRejected = expect(scale).rejects.toThrow(
      'Command delivery unconfirmed',
    );
    const resetRejected = expect(reset).rejects.toThrow(
      'Command delivery unconfirmed',
    );
    source.dispose();
    await scaleRejected;
    await resetRejected;
    expect(vi.getTimerCount()).toBe(0);
  });
});

describe('Stop is never refused on an open control socket', () => {
  function mountOpenSession() {
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }

      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    synchronizeControl(FakeWebSocket.shell);
    receiveControlSnapshot(FakeWebSocket.shell, wireState(1));
    const socket = FakeWebSocket.shell;
    const sentCommands = () => socket.sent
      .map((value) => JSON.parse(value) as Record<string, unknown>)
      .filter((value) => value.message_kind === 'command') as Array<{
        command: {
          command_envelope: Record<string, unknown> & { command_kind: string };
          payload: Record<string, unknown>;
        };
      }>;
    const sentKinds = () => sentCommands().map((value) => value.command.command_envelope.command_kind);
    const internal = source as unknown as {
      latest: unknown;
      controlTransportError: string | null;
    };
    const pending: Array<Promise<unknown>> = [];
    const send = (kind: Parameters<HeadlessStateSource['sendExecutionCommand']>[0], id: string) => {
      const promise = source.sendExecutionCommand(kind, { reason: id });
      pending.push(promise.catch(() => undefined));
      return promise;
    };
    const dispose = async () => {
      source.dispose();
      await Promise.all(pending);
    };
    return { source, socket, sentCommands, sentKinds, internal, send, dispose };
  }

  it('sends every Stop kind while the heartbeat is delayed or stale; other commands stay refused', async () => {
    vi.useFakeTimers();
    const session = mountOpenSession();
    vi.advanceTimersByTime(500);
    expect(session.source.getShellSnapshot().transportStatus).toBe('delayed');
    await expect(session.send('program_reset', 'reset.delayed')).rejects
      .toThrow('Control connection is not synchronized.');
    session.send('program_motion_stop', 'motion-stop.delayed');
    session.send('operation_stop', 'operation-stop.delayed');
    vi.advanceTimersByTime(500);
    expect(session.source.getShellSnapshot().transportStatus).toBe('stale');
    await expect(session.send('runtime_scale', 'scale.stale')).rejects
      .toThrow('Control connection is not synchronized.');
    session.send('stop_all', 'stop-all.stale');
    session.send('halt', 'halt.stale');
    expect(session.sentKinds()).toEqual([
      'program_motion_stop', 'operation_stop', 'stop_all', 'halt',
    ]);
    await session.dispose();
  });

  it('sends a Stop despite a latched transport error or another pending command', async () => {
    vi.useFakeTimers();
    const session = mountOpenSession();
    session.send('program_reset', 'reset.pending');
    session.send('program_motion_stop', 'motion-stop.during-reset');
    // A repeated press sends another Stop; the owner joins it.
    session.send('program_motion_stop', 'motion-stop.repeated');
    session.internal.controlTransportError = 'Command delivery is unconfirmed; commands other than Stop are disabled.';
    await expect(session.send('program_resume_halt', 'resume.latched')).rejects
      .toThrow('Control connection is not synchronized.');
    session.send('halt', 'halt.latched');
    expect(session.sentKinds()).toEqual([
      'program_reset', 'program_motion_stop', 'program_motion_stop', 'halt',
    ]);
    await session.dispose();
  });

  it('leaves a latched transport error untouched when a Stop goes through it', async () => {
    vi.useFakeTimers();
    const session = mountOpenSession();
    const latched = 'Command delivery is unconfirmed; commands other than Stop are disabled.';
    session.internal.controlTransportError = latched;
    const before = session.source.getShellSnapshot();
    session.send('program_motion_stop', 'motion-stop.through-latch');
    session.send('operation_stop', 'operation-stop.through-latch');
    expect(session.sentKinds()).toEqual(['program_motion_stop', 'operation_stop']);
    // The Stop neither clears nor changes the latch or the published condition.
    expect(session.internal.controlTransportError).toBe(latched);
    expect(session.source.getShellSnapshot()).toBe(before);
    // The latch still gates every other command afterwards.
    await expect(session.send('program_reset', 'reset.after-stop')).rejects
      .toThrow('Control connection is not synchronized.');
    await expect(session.send('runtime_scale', 'scale.after-stop')).rejects
      .toThrow('Control connection is not synchronized.');
    expect(session.sentKinds()).toEqual(['program_motion_stop', 'operation_stop']);
    expect(session.internal.controlTransportError).toBe(latched);
    await session.dispose();
  });

  it('sends a Stop without `A` or any request id; an HTTP command without `A` is refused locally', async () => {
    vi.useFakeTimers();
    const fetch = vi.fn();
    vi.stubGlobal('fetch', fetch);
    const session = mountOpenSession();
    session.internal.latest = null;
    session.send('operation_stop', 'operation-stop.no-start');
    await expect(session.send('program_run', 'run.no-start')).rejects
      .toThrow('Execution owner identity is unavailable.');
    expect(fetch).not.toHaveBeenCalled();
    const [stop] = session.sentCommands();
    expect(stop.command.command_envelope.command_kind).toBe('operation_stop');
    expect(stop.command.payload).toEqual({ reason: 'operation-stop.no-start' });
    for (const name of ['correlation_id', 'request_id', 'request_key', 'application_start_id',
      'expected_semantic_owner_epoch']) {
      expect(stop.command.command_envelope).not.toHaveProperty(name);
      expect(stop.command.payload).not.toHaveProperty(name);
    }
    expect(stop.command.payload).not.toHaveProperty('expected_execution_owner_epoch');
    await session.dispose();
  });

  it('refuses a Stop only when the control socket is not open', async () => {
    vi.useFakeTimers();
    const session = mountOpenSession();
    session.socket.readyState = 3;
    await expect(session.send('program_motion_stop', 'motion-stop.closed')).rejects
      .toThrow('Control connection is not synchronized.');
    expect(session.sentKinds()).toEqual([]);
    await session.dispose();
  });
});

describe('Stop all and Halt without a usable control session go over the HTTP Stop route', () => {
  type StopReply = Pick<Response, 'ok' | 'status' | 'json'>;
  function mountUnsynchronizedSession(reply: StopReply | Error = {
    ok: true, status: 200, json: async () => ({ ok: true, stopped: true }),
  }) {
    class FakeWebSocket {
      static readonly OPEN = 1;
      static shell: FakeWebSocket;
      readonly sent: string[] = [];
      readyState = FakeWebSocket.OPEN;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        if (new URL(url).pathname === '/ws/control') FakeWebSocket.shell = this;
      }
      close(): void { this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const fetch = vi.fn<(url: string, request: RequestInit) => Promise<StopReply>>(async () => {
      if (reply instanceof Error) throw reply;
      return reply;
    });
    vi.stubGlobal('fetch', fetch);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    const socket = FakeWebSocket.shell;
    const commandKinds = () => socket.sent
      .map((value) => JSON.parse(value) as Record<string, unknown>)
      .filter((value) => value.message_kind === 'command')
      .map((value) => (value.command as { command_envelope: { command_kind: string } })
        .command_envelope.command_kind);
    const posted = () => fetch.mock.calls.map(([url, request]) => ({
      path: new URL(url, 'http://composer.test/').pathname,
      method: request.method,
      signal: request.signal,
      body: JSON.parse(String(request.body)) as unknown,
    }));
    return { source, socket, fetch, commandKinds, posted };
  }

  it.each([
    ['stop_all', '/api/execution/stop-all'],
    ['halt', '/api/execution/halt'],
  ] as const)('sends %s before the first snapshot to %s and resolves from the reply', async (kind, path) => {
    const session = mountUnsynchronizedSession();
    // The hello and heartbeats have arrived; the first snapshot has not.
    synchronizeControl(session.socket);
    await expect(session.source.sendExecutionCommand(kind, {})).resolves.toEqual({
      controlSessionNumber: null,
      clientSequence: null,
      disposition: null,
      code: null,
      result: { ok: true, stopped: true },
      receivedServerSequence: null,
      receivedMonotonicNs: null,
      emittedMonotonicNs: null,
      requestKey: null,
      command: null,
    });
    // The body carries only the request context; no time limit is attached.
    expect(session.posted()).toEqual([{
      path, method: 'POST', signal: undefined,
      body: { request_context: { source_label: 'operator_ui' } },
    }]);
    expect(session.commandKinds()).toEqual([]);
    session.source.dispose();
  });

  it.each([
    ['stop_all', '/api/execution/stop-all'],
    ['halt', '/api/execution/halt'],
  ] as const)('sends %s to %s while the control socket is closed', async (kind, path) => {
    const session = mountUnsynchronizedSession();
    synchronizeControl(session.socket);
    receiveControlSnapshot(session.socket, wireState(1));
    session.socket.readyState = 3;
    await expect(session.source.sendExecutionCommand(kind, {}))
      .resolves.toMatchObject({ result: { ok: true, stopped: true } });
    expect(session.posted()).toEqual([expect.objectContaining({
      path, body: { request_context: { source_label: 'operator_ui' } },
    })]);
    expect(session.commandKinds()).toEqual([]);
    session.source.dispose();
  });

  it('sends Stop all and Halt as frames, not over HTTP, on a usable control session', async () => {
    vi.useFakeTimers();
    const session = mountUnsynchronizedSession();
    synchronizeControl(session.socket);
    receiveControlSnapshot(session.socket, wireState(1));
    const stopAll = session.source.sendExecutionCommand('stop_all', {});
    const halt = session.source.sendExecutionCommand('halt', {});
    expect(session.commandKinds()).toEqual(['stop_all', 'halt']);
    expect(session.fetch).not.toHaveBeenCalled();
    session.source.dispose();
    await Promise.all([stopAll, halt].map((pending) => pending.catch(() => undefined)));
  });

  it('surfaces a refused or failed HTTP Stop as a failed Stop', async () => {
    const refused = mountUnsynchronizedSession({
      ok: false,
      status: 409,
      json: async () => ({
        detail: {
          code: 'request_ledger_full',
          details: { reason: 'claim_capacity_exhausted' },
          message: 'cell-admission request rejected',
        },
      }),
    });
    await expect(refused.source.sendExecutionCommand('stop_all', {})).rejects.toThrow(
      /^Too many retained requests: .*cell-admission request rejected \(Reason: claim_capacity_exhausted\)$/,
    );
    refused.source.dispose();

    const failed = mountUnsynchronizedSession({
      ok: false, status: 500, json: async () => ({}),
    });
    await expect(failed.source.sendExecutionCommand('halt', {}))
      .rejects.toThrow('Execution command rejected (HTTP 500).');
    failed.source.dispose();

    const lost = mountUnsynchronizedSession(new Error('connection lost'));
    await expect(lost.source.sendExecutionCommand('stop_all', {}))
      .rejects.toThrow('The Composer did not answer, so the Stop is not confirmed.');
    lost.source.dispose();
  });

  it('still refuses a Stop naming a run or an operation before the first snapshot', async () => {
    const session = mountUnsynchronizedSession();
    synchronizeControl(session.socket);
    await expect(session.source.sendExecutionCommand('program_motion_stop', {}))
      .rejects.toThrow('Control connection is not synchronized.');
    await expect(session.source.sendExecutionCommand('operation_stop', {}))
      .rejects.toThrow('Control connection is not synchronized.');
    expect(session.fetch).not.toHaveBeenCalled();
    expect(session.commandKinds()).toEqual([]);
    session.source.dispose();
  });
});

describe('The control connection stays open for Stop', () => {
  function mountSession(cycleState: string) {
    class FakeWebSocket {
      static readonly OPEN = 1;
      static instances: FakeWebSocket[] = [];
      readonly sent: string[] = [];
      readonly url: string;
      readyState = FakeWebSocket.OPEN;
      closed: number | null = null;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        this.url = url;
        FakeWebSocket.instances.push(this);
      }
      close(code?: number): void { this.closed = code ?? 1000; this.readyState = 3; }
      send(value: string): void { this.sent.push(value); }
    }
    vi.stubGlobal('window', {
      location: { href: 'http://composer.test/' },
      requestAnimationFrame: vi.fn(),
      cancelAnimationFrame: vi.fn(),
    });
    vi.stubGlobal('WebSocket', FakeWebSocket);
    const source = new HeadlessStateSource();
    source.setViewerPoseRateHz(30);
    source.setEnabled(true);
    const controls = () => FakeWebSocket.instances
      .filter((socket) => new URL(socket.url).pathname === '/ws/control');
    const socket = controls()[0]!;
    synchronizeControl(socket);
    const shell = wireState(1);
    (shell.program_cycle as Record<string, unknown>).state = cycleState;
    receiveControlSnapshot(socket, shell);
    const commandKinds = () => socket.sent
      .map((value) => JSON.parse(value) as Record<string, unknown>)
      .filter((value) => value.message_kind === 'command')
      .map((value) => (value.command as { command_envelope: { command_kind: string } })
        .command_envelope.command_kind);
    const pending: Array<Promise<unknown>> = [];
    const send = (kind: Parameters<HeadlessStateSource['sendExecutionCommand']>[0]) => {
      const promise = source.sendExecutionCommand(kind, {});
      pending.push(promise.catch(() => undefined));
      return promise;
    };
    const dispose = async () => {
      source.dispose();
      await Promise.all(pending);
    };
    return { source, socket, controls, commandKinds, send, dispose };
  }
  const invalidDelta = (socket: ControlTestSocket) => receiveControl(socket, {
    schema_version: 'manyforge.execution_control.v7',
    message_kind: 'delta',
    control_session_number: CONTROL_SESSION_NUMBER,
    server_sequence: nextControlServerSequence(socket),
    event_class: 'cold',
    control: null,
    shell: null,
  });

  it('latches an invalid control message during a run, keeps the socket and still sends Stop', async () => {
    vi.useFakeTimers();
    const session = mountSession('starting');
    expect(session.source.getShellSnapshot().snapshot?.programCycle.state).toBe('starting');
    invalidDelta(session.socket);
    expect(session.socket.closed).toBeNull();
    // Recorded with what was invalid, the message kind and its sequence.
    expect(session.socket.sent.map((value) => JSON.parse(value) as Record<string, unknown>)
      .find((value) => value.message_kind === 'client_incident')).toMatchObject({
      incident_kind: 'control_projection_invalid',
      phase: 'activated',
      reason_code: 'invalid_projection:delta:4',
    });
    expect(session.source.getShellSnapshot().commandLatch).toBe(true);
    expect(session.source.getShellSnapshot().transportError)
      .toBe('Control state is invalid; commands other than Stop are disabled. Reconnect when motion has stopped.');
    await expect(session.send('program_reset')).rejects
      .toThrow('Control connection is not synchronized.');
    session.send('halt');
    expect(session.commandKinds()).toEqual(['halt']);
    // Owner state is no longer applied; heartbeats are still answered.
    const shell = wireState(2);
    (shell.program_cycle as Record<string, unknown>).state = 'idle_after_reset';
    receiveControlSnapshot(session.socket, shell);
    expect(session.source.getShellSnapshot().snapshot?.programCycle.state).toBe('starting');
    const echoes = session.socket.sent.filter((value) => JSON.parse(value).message_kind === 'heartbeat_echo').length;
    receiveHeartbeat(session.socket, 3, '2');
    expect(session.socket.sent.filter((value) => JSON.parse(value).message_kind === 'heartbeat_echo'))
      .toHaveLength(echoes + 1);
    expect(session.source.getShellSnapshot().transportError)
      .toBe('Control state is invalid; commands other than Stop are disabled. Reconnect when motion has stopped.');
    expect(session.socket.closed).toBeNull();
    await session.dispose();
  });

  it('settles a Stop whose receipt watermark falls below it, latches, and recovers on Reconnect', async () => {
    // Live 2026-12-17: Headless emitted the Stop's receipt before it admitted
    // the Stop's sequence (received 162 for client sequence 163).
    vi.useFakeTimers();
    const session = mountSession('starting');
    const stop = session.send('stop_all');
    const sent = session.socket.sent.map((value) => JSON.parse(value) as Record<string, unknown>)
      .find((value) => value.message_kind === 'command')!;
    const clientSequence = sent.client_sequence as string;
    receiveControl(session.socket, {
      schema_version: 'manyforge.execution_control.v7',
      message_kind: 'command_receipt',
      control_session_number: CONTROL_SESSION_NUMBER,
      server_sequence: nextControlServerSequence(session.socket),
      received_client_sequence: String(BigInt(clientSequence) - 1n),
      emitted_monotonic_ns: '200',
      receipt: {
        schema_version: 'manyforge.execution_command_receipt.v3',
        request_key: '000000000000000100000000000000a3',
        command: null,
        control_session_number: CONTROL_SESSION_NUMBER,
        client_sequence: clientSequence,
        received_server_sequence: '10',
        received_monotonic_ns: '100',
        disposition: 'received',
        code: 'stop_all_received',
        execution_control_revision: 1,
        current_identity: null,
      },
      result: null,
    });
    // The Stop is not left pending (no Stopping forever).
    await expect(stop).rejects.toThrow('Command delivery is unconfirmed');
    expect(session.socket.sent.map((value) => JSON.parse(value) as Record<string, unknown>)
      .find((value) => value.message_kind === 'client_incident')).toMatchObject({
      incident_kind: 'control_projection_invalid',
      phase: 'activated',
      reason_code: expect.stringMatching(/^parse_error:command_receipt:\d+$/),
    });
    expect(session.socket.closed).toBeNull();
    expect(session.source.getShellSnapshot().transportError)
      .toBe('Control state is invalid; commands other than Stop are disabled. Reconnect when motion has stopped.');
    // Reconnect is never blocked: it opens a new session that applies state
    // and clears the latch while the run is still active.
    session.source.reconnect();
    const replacement = session.controls().at(-1)!;
    expect(replacement).not.toBe(session.socket);
    synchronizeControl(replacement, 2);
    receiveControlSnapshot(replacement, wireState(1), 2);
    expect(session.source.getShellSnapshot().transportError).toBeNull();
    expect(replacement.sent.map((value) => JSON.parse(value) as Record<string, unknown>))
      .toEqual(expect.arrayContaining([expect.objectContaining({
        incident_kind: 'control_projection_invalid',
        phase: 'resolved',
      })]));
    await session.dispose();
  });

  it('closes on an invalid control message, as before, when nothing is active, and resolves its record after the reconnect', async () => {
    vi.useFakeTimers();
    const session = mountSession('idle_after_reset');
    invalidDelta(session.socket);
    expect(session.socket.closed).toBe(4002);
    expect(session.source.getShellSnapshot().commandLatch).toBe(false);
    expect(session.socket.sent.some((value) => (
      JSON.parse(value).incident_kind === 'control_projection_invalid'
      && JSON.parse(value).phase === 'activated'
    ))).toBe(true);
    // The fake close does not report the close; the replacement is opened
    // as the reconnect path does.
    session.source.reconnect();
    const replacement = session.controls().at(-1)!;
    synchronizeControl(replacement, 2);
    receiveControlSnapshot(replacement, wireState(1), 2);
    expect(replacement.sent.map((value) => JSON.parse(value) as Record<string, unknown>))
      .toEqual(expect.arrayContaining([expect.objectContaining({
        incident_kind: 'control_projection_invalid',
        phase: 'resolved',
      })]));
    await session.dispose();
  });

  it.each([
    ['intervention_required', 'running'],
    ['halting', 'running'],
    ['halted', 'running'],
  ] as const)('treats a run that is %s as active', async (runState, cycleState) => {
    vi.useFakeTimers();
    const session = mountSession(cycleState);
    const internal = session.source as unknown as {
      latest: { programCycle: { state: string; run: { state: string } | null } };
      executionActive: () => boolean;
    };
    internal.latest.programCycle.state = 'terminal_awaiting_reset';
    internal.latest.programCycle.run = { state: runState };
    expect(internal.executionActive()).toBe(true);
    internal.latest.programCycle.run = { state: 'succeeded' };
    expect(internal.executionActive()).toBe(false);
    await session.dispose();
  });

  it('replaces a connection stale for 30 s only while no run or operation is active', async () => {
    vi.useFakeTimers();
    const session = mountSession('starting');
    vi.advanceTimersByTime(1_000);
    expect(session.source.getShellSnapshot().transportStatus).toBe('stale');
    vi.advanceTimersByTime(30_000);
    // A run is active: the stale connection is kept for Stop.
    expect(session.socket.closed).toBeNull();
    expect(session.controls()).toHaveLength(1);
    session.send('program_motion_stop');
    expect(session.commandKinds()).toEqual(['program_motion_stop']);
    const internal = session.source as unknown as {
      latest: { programCycle: { state: string } };
    };
    internal.latest.programCycle.state = 'idle_after_reset';
    vi.advanceTimersByTime(1_000);
    expect(session.socket.closed).toBe(1000);
    expect(session.socket.sent.some((value) => (
      JSON.parse(value).incident_kind === 'control_disconnected'
      && JSON.parse(value).reason_code === 'control_stale_reconnect'
    ))).toBe(true);
    vi.advanceTimersByTime(1_000);
    expect(session.controls()).toHaveLength(2);
    await session.dispose();
  });

  // OD-214: a runner command answers at its acceptance with its row.
  const acceptedReceipt = (request: RequestInit | undefined, step: string) => ({
    ok: true,
    status: 200,
    json: async () => ({
      receipt: {
        schema_version: 'manyforge.execution_command_receipt.v3',
        request_key: echoedRequestKey(request),
        command: {
          kind: 'start', request_key: echoedRequestKey(request), step,
          accepted_at_ns: '1763112345678901234', end: null,
        },
        control_session_number: null,
        client_sequence: null,
        received_server_sequence: '10',
        received_monotonic_ns: '100',
        disposition: 'received',
        code: 'program_run_received',
        execution_control_revision: 1,
      },
      result: null,
    }),
  });

  it('waits for an HTTP command\'s acceptance without a time limit and returns its row', async () => {
    vi.useFakeTimers();
    let answer!: (value: unknown) => void;
    const fetch = vi.fn((_url: string, _request?: RequestInit) => {
      void _url; void _request;
      return new Promise((resolve) => { answer = resolve; });
    });
    vi.stubGlobal('fetch', fetch);
    const session = mountSession('idle_after_reset');
    let settled = false;
    const receipt = session.send('program_run');
    void receipt.then(() => { settled = true; }, () => { settled = true; });
    // The request carries no abort signal and nothing gives up on it.
    expect(fetch.mock.calls[0]![1]).not.toHaveProperty('signal');
    await vi.advanceTimersByTimeAsync(10_000);
    expect(settled).toBe(false);
    expect(session.socket.sent.some((frame) => (
      String(JSON.parse(frame).reason_code ?? '').startsWith('http_response_unconfirmed')
    ))).toBe(false);
    answer(acceptedReceipt(fetch.mock.calls[0]![1], 'admitting'));
    const accepted = await receipt;
    expect(accepted.requestKey).toBe(echoedRequestKey(fetch.mock.calls[0]![1]));
    expect(accepted.command).toMatchObject({ kind: 'start', step: 'admitting', end: null });
    await session.dispose();
  });

  it('refuses a v3 receipt without its command row and a v2 receipt', async () => {
    for (const change of [
      (receipt: Record<string, unknown>) => { delete receipt.command; },
      (receipt: Record<string, unknown>) => { receipt.schema_version = 'manyforge.execution_command_receipt.v2'; },
      (receipt: Record<string, unknown>) => { receipt.command = { kind: 'start' }; },
    ]) {
      vi.stubGlobal('fetch', vi.fn(async (_url: string, request?: RequestInit) => {
        const reply = acceptedReceipt(request, 'admitting');
        const body = await reply.json() as { receipt: Record<string, unknown> };
        change(body.receipt);
        return { ...reply, json: async () => body };
      }));
      const session = mountSession('idle_after_reset');
      await expect(session.send('program_run')).rejects.toThrow('Command delivery is unconfirmed');
      await session.dispose();
    }
  });

  it('resends an HTTP command whose reply was lost with its key; any other command gets a new one', async () => {
    vi.useFakeTimers();
    const lost = vi.fn().mockRejectedValue(new TypeError('Failed to fetch'));
    vi.stubGlobal('fetch', lost);
    const session = mountSession('idle_after_reset');
    await expect(session.send('program_run')).rejects.toThrow('Command delivery is unconfirmed');
    const sentKey = (call: unknown[]) => (
      JSON.parse(String((call[1] as RequestInit).body)) as { payload: { request_key: string } }
    ).payload.request_key;
    const lostKey = sentKey(lost.mock.calls[0]!);
    // The owner state moved past it (the latch clears); the operator sends
    // the same command again.
    receiveControlSnapshot(session.socket, wireState(2));
    receiveHeartbeat(session.socket, 3, '2', CONTROL_SESSION_NUMBER, 2);
    expect(session.source.getShellSnapshot().transportError).toBeNull();
    const answered = vi.fn(async (_url: string, request?: RequestInit) => {
      const reply = acceptedReceipt(request, 'claiming');
      const body = await reply.json() as { receipt: Record<string, unknown> };
      body.receipt.execution_control_revision = 2;
      return { ...reply, json: async () => body };
    });
    vi.stubGlobal('fetch', answered);
    await expect(session.send('program_run')).resolves.toMatchObject({
      requestKey: `c0${lostKey.slice(2)}`, command: { step: 'claiming' },
    });
    expect(sentKey(answered.mock.calls[0]!)).toBe(lostKey);
    // Answered: the next command is a new one.
    await session.send('program_run');
    expect(sentKey(answered.mock.calls[1]!)).not.toBe(lostKey);
    await session.dispose();
  });

  it('clears an unconfirmed HTTP command once the owner state moves past it', async () => {
    vi.useFakeTimers();
    vi.stubGlobal('fetch', vi.fn().mockResolvedValue({
      ok: false, status: 503, json: async () => ({}),
    }));
    const session = mountSession('idle_after_reset');
    await expect(session.send('program_run')).rejects
      .toThrow('Command delivery is unconfirmed');
    expect(session.socket.closed).toBeNull();
    expect(session.source.getShellSnapshot().transportError)
      .toBe('Command delivery is unconfirmed; commands other than Stop are disabled.');
    receiveControlSnapshot(session.socket, wireState(2));
    expect(session.source.getShellSnapshot().transportError).toBeNull();
    await session.dispose();
  });
});

describe('useHeadlessStateSource lifecycle', () => {
  it('keeps one live socket per plane through StrictMode and none after unmount', async () => {
    vi.useFakeTimers();
    class FakeWebSocket {
      static instances: FakeWebSocket[] = [];
      readonly url: string;
      active = true;
      onopen: (() => void) | null = null;
      onmessage: ((message: MessageEvent) => void) | null = null;
      onerror: (() => void) | null = null;
      onclose: (() => void) | null = null;

      constructor(url: string) {
        this.url = url;
        FakeWebSocket.instances.push(this);
      }

      close(): void {
        this.active = false;
        this.onclose?.();
      }

      open(): void {
        this.onopen?.();
      }

      send(): void {}

      sendFrame(value: unknown): void {
        this.onmessage?.({ data: JSON.stringify(value) } as MessageEvent);
      }
    }

    type FakeNode = {
      nodeType: number;
      nodeName: string;
      tagName: string;
      namespaceURI: string;
      ownerDocument: FakeDocument;
      style: Record<string, string>;
      addEventListener: () => void;
      removeEventListener: () => void;
      appendChild: () => void;
      insertBefore: () => void;
      removeChild: () => void;
      setAttribute: () => void;
      removeAttribute: () => void;
    };
    type FakeDocument = {
      nodeType: number;
      documentElement: FakeNode | null;
      activeElement: null;
      visibilityState: 'visible';
      defaultView: Record<string, unknown>;
      addEventListener: () => void;
      removeEventListener: () => void;
      createElement: (tagName: string) => FakeNode;
    };
    const document = {
      nodeType: 9,
      documentElement: null,
      activeElement: null,
      visibilityState: 'visible',
      defaultView: {},
      addEventListener: () => undefined,
      removeEventListener: () => undefined,
    } as FakeDocument;
    const makeNode = (tagName: string): FakeNode => ({
      nodeType: 1,
      nodeName: tagName.toUpperCase(),
      tagName: tagName.toUpperCase(),
      namespaceURI: 'http://www.w3.org/1999/xhtml',
      ownerDocument: document,
      style: {},
      addEventListener: () => undefined,
      removeEventListener: () => undefined,
      appendChild: () => undefined,
      insertBefore: () => undefined,
      removeChild: () => undefined,
      setAttribute: () => undefined,
      removeAttribute: () => undefined,
    });
    document.createElement = makeNode;
    document.documentElement = makeNode('html');
    const window = {
      document,
      location: { href: 'http://composer.test/' },
      HTMLIFrameElement: class {},
      addEventListener: () => undefined,
      removeEventListener: () => undefined,
    };
    document.defaultView = window;
    vi.stubGlobal('window', window);
    vi.stubGlobal('document', document);
    vi.stubGlobal('WebSocket', FakeWebSocket);
    vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);

    const { createRoot } = await import('react-dom/client');
    const root = createRoot(makeNode('div') as unknown as Element);
    function Harness() {
      const source = useHeadlessStateSource(true);
      useViewerHeadlessState(source, true);
      return null;
    }

    await act(async () => {
      root.render(createElement(StrictMode, null, createElement(Harness)));
    });

    expect(FakeWebSocket.instances).toHaveLength(2);
    expect(FakeWebSocket.instances.filter((socket) => socket.active)).toHaveLength(2);
    expect(new Set(FakeWebSocket.instances.filter((socket) => socket.active).map(
      (socket) => new URL(socket.url).pathname,
    ))).toEqual(new Set(['/ws/control', '/ws/scene/viewer']));
    const activeShell = FakeWebSocket.instances.find(
      (socket) => socket.active && new URL(socket.url).pathname === '/ws/control',
    );
    activeShell?.open();
    if (activeShell !== undefined) {
      synchronizeControl(activeShell);
      receiveControlSnapshot(activeShell, wireState(1));
    }
    // Shell publication, viewer credit renewal, and one control-heartbeat
    // watchdog are the only live timers.
    expect(vi.getTimerCount()).toBe(3);

    await act(async () => root.unmount());
    expect(FakeWebSocket.instances.filter((socket) => socket.active)).toHaveLength(0);
    expect(vi.getTimerCount()).toBe(0);

    vi.advanceTimersByTime(10_000);
    expect(FakeWebSocket.instances.filter((socket) => socket.active)).toHaveLength(0);
  });
});
