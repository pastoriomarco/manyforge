import { describe, expect, it } from 'vitest';
import actualHeldRun from '../testFixtures/programRunHeld64.fixture.json';
import isaacSceneOwnerSections from '../testFixtures/isaacSceneOwnerSections.fixture.json';
import initialSceneFailureWithCause from '../testFixtures/backendSnapshots/initial-scene-failure.cause.json';
import { sceneOwnerFacts } from '../state/sceneAuthoring';
import type { NodeEnvironmentResponse } from '../types/api';
import {
  StructuralContractError,
  parsePreparedActivationInput,
  parseAuthoringWorkspaceSnapshot,
  parseAppliedProgramSelection,
  parseAppliedProgramStatus,
  parseCapabilityCommandPreviewResponse,
  parseCatalogResponse,
  parseCurrentScenarioResponse,
  parseDeploymentWorkspaceResponse,
  parseExecutionControlStatus,
  parseExecutionIdentity,
  parseExecutionOwnerStatus,
  parseHealthResponse,
  parseHeadlessRuntimeSnapshot,
  parseHistorianPage,
  parseHistorianDetail,
  parseHistorianDiscovery,
  parseManagerDiffProjection,
  parseManagerGraphProjection,
  parseManagerStatusProjection,
  parseOperatorAlarmSnapshot,
  parseOperationObservation,
  parseExpressionCheckResult,
  parsePersistentKeyValues,
  parseProgramRunKeyValues,
  parseProgramCommandReply,
  parseApplyCommandReply,
  parseRuntimeScaleControlAccepted,
  parseRuntimeScaleControlStatus,
  parseMotionPreviewResponse,
  parseNodeEnvironmentResponse,
  parseLogicalSceneProjection,
  parseManagerApplyResponse,
  parseManagerApplyStatus,
  parseManagerDeploymentCandidatePreviewResponse,
  parseProgramWorkspaceResponse,
  parseProgramRunStatus,
  parseApiErrorDto,
  parseKnownProgramRunOutcome,
  parseProgramCycleStatus,
  parseProgramRuntimeControlProjection,
  parseScenarioDocumentIndexResponse,
  parseScenarioDocumentExportResponse,
  parseScenarioDocumentSaveResponse,
  parseScenarioUpgradeResponse,
  parseSceneRuntimeProjection,
  parseSceneMeshAssetMetadata,
  parseProgramDraftMeshAssetMetadata,
  parseSceneTransactionResponse,
  parseSceneUrdfManifest,
  parseSourceModelProjection,
} from './parsers';

function authoringWorkspaceFixture(): Record<string, unknown> {
  const program = workspaceFixture();
  const deployment = deploymentWorkspaceFixture();
  const programDraft = program.draft as Record<string, unknown>;
  const programSaved = program.saved as Record<string, unknown>;
  const deploymentDraft = deployment.draft as Record<string, unknown>;
  return {
    schemaVersion: 'manyforge.composer_authoring_workspace_snapshot.v3',
    workspaceEpoch: 'workspace.epoch.1',
    workspaceRevision: 7,
    program: { ...programDraft, saved: programSaved },
    deployment: {
      draftId: deploymentDraft.id,
      draftRevision: deploymentDraft.revision,
      document: deploymentDraft.document,
      savedPath: '/workspace/deployment.fixture.json',
      savedDocument: deploymentDraft.document,
      differsFromSaved: false,
    },
    project: {
      document_path: '/workspace/cell',
      read_only: false,
      document_id: 'cell',
      document_name: 'Cell',
      document_description: '',
      source_diagnostics: [],
      source_document_digest: null,
      source_program_digest: null,
      source_deployment_digest: null,
    },
  };
}

describe('shared authoring workspace transport', () => {
  it('rejects the old snapshot version and removed assignment field without repair', () => {
    const old = authoringWorkspaceFixture();
    old.schemaVersion = 'manyforge.composer_authoring_workspace_snapshot.v2';
    const before = structuredClone(old);
    expect(() => parseAuthoringWorkspaceSnapshot(old)).toThrow(/snapshot\.v3/);
    expect(old).toEqual(before);

    const extra = authoringWorkspaceFixture();
    (extra.project as Record<string, unknown>).program_role_assignment = null;
    expect(() => parseAuthoringWorkspaceSnapshot(extra)).toThrow(/exactly/);
  });

  it('parses both Drafts and project facts as one closed publication', () => {
    const parsed = parseAuthoringWorkspaceSnapshot(authoringWorkspaceFixture());
    expect(parsed.workspaceRevision).toBe(7);
    expect(parsed.program.draft.draftRevision).toBe(2);
    expect(parsed.deployment.draftRevision).toBe(4);
    expect(parsed.project.documentPath).toBe('/workspace/cell');
  });

  it('parses the edited-outside-ManyForge project warning', () => {
    const edited = authoringWorkspaceFixture();
    (edited.project as Record<string, unknown>).source_diagnostics = [{
      code: 'edited_outside_manyforge',
      source_id: 'member:program.yaml',
      message: 'Edited outside ManyForge since the last Save',
    }];
    expect(parseAuthoringWorkspaceSnapshot(edited).project.sourceDiagnostics).toEqual([{
      code: 'edited_outside_manyforge',
      sourceId: 'member:program.yaml',
      message: 'Edited outside ManyForge since the last Save',
    }]);
    (edited.project as Record<string, unknown>).source_diagnostics = [{
      code: 'unknown_diagnostic', source_id: 'x', message: 'x',
    }];
    expect(() => parseAuthoringWorkspaceSnapshot(edited)).toThrow(/edited_outside_manyforge/);
  });

  it('rejects added fields and an untruthful saved comparison', () => {
    const added = authoringWorkspaceFixture();
    Object.assign(added, { applied: {} });
    expect(() => parseAuthoringWorkspaceSnapshot(added)).toThrow(/exactly/);

    const untruthful = authoringWorkspaceFixture();
    const deployment = untruthful.deployment as Record<string, unknown>;
    deployment.savedDocument = { deployment_revision: 'different' };
    expect(() => parseAuthoringWorkspaceSnapshot(untruthful)).toThrow(
      /truthful Draft\/Saved comparison/,
    );
  });
});

describe('editable Scenario document transport', () => {
  it('parses ordinary saved documents with explicit advisory state', () => {
    const parsed = parseScenarioDocumentIndexResponse({
      api_version: 'manyforge.scenario_document_index.v1',
      directory: '/workspace/examples',
      entries: [{
        source_kind: 'saved',
        path: '/workspace/examples/cell',
        scenario_id: 'cell',
        name: 'Cell',
        folder_name: 'cell',
        location: 'examples',
        description: 'Editable cell',
        saved_manyforge_version: '1.0.0',
        display_status: 'changed',
        status_detail: 'Content changed since the recorded status.',
      }],
    });

    expect(parsed.directory).toBe('/workspace/examples');
    expect(parsed.entries.map((entry) => entry.sourceKind)).toEqual(['saved']);
    expect(parsed.entries[0]?.displayStatus).toBe('changed');
    expect(parsed.entries[0]?.folderName).toBe('cell');
    expect(parsed.entries[0]?.location).toBe('examples');
  });

  it('parses a Scenario Save response', () => {
    const saved = parseScenarioDocumentSaveResponse({
      status: 'saved',
      path: '/workspace/cell',
      scenario_id: 'cell',
      last_known_status: 'unknown',
      workspace: workspaceFixture(),
    });
    expect(saved.lastKnownStatus).toBe('unknown');
  });

  it('parses a Scenario upgrade check and reply strictly (OD-391)', () => {
    const check = {
      api_version: 'manyforge.scenario_upgrade.v1',
      path: '/workspace/cell.scenario',
      status: 'available',
      conversions: [{ conversion: 'collision_rules', changes: ['program.yaml: 1 collision rule(s)'] }],
      backup_pattern: '/workspace/cell.scenario.before-0.4.0-YYYYMMDDTHHMMSSZ',
      backup_path: null,
    };
    expect(parseScenarioUpgradeResponse(check)).toEqual({
      status: 'available',
      path: '/workspace/cell.scenario',
      conversions: [{ conversion: 'collision_rules', changes: ['program.yaml: 1 collision rule(s)'] }],
      backupPattern: '/workspace/cell.scenario.before-0.4.0-YYYYMMDDTHHMMSSZ',
      backupPath: null,
    });
    const backupPath = '/workspace/cell.scenario.before-0.4.0-20261125T101500Z';
    expect(parseScenarioUpgradeResponse({ ...check, status: 'upgraded', backup_path: backupPath })
      .backupPath).toBe(backupPath);
    expect(parseScenarioUpgradeResponse({ ...check, status: 'current', conversions: [] }).status)
      .toBe('current');
    const timing = { conversion: 'execution_timing', changes: ['program.yaml: format v4 to v5'] };
    const laneBlocks = { conversion: 'lane_blocks', changes: ['deployment.yaml: format v3 to v4'] };
    expect(parseScenarioUpgradeResponse({ ...check, conversions: [timing, laneBlocks] }).conversions)
      .toEqual([timing, laneBlocks]);
    for (const patch of [
      { status: 'upgraded' },
      { backup_path: backupPath },
      { status: 'current' },
      { conversions: [{ conversion: 'unknown', changes: [] }] },
      { api_version: 'manyforge.scenario_upgrade.v2' },
      { extra: true },
    ]) {
      expect(() => parseScenarioUpgradeResponse({ ...check, ...patch })).toThrow();
    }
  });

  it('parses an explicit portable project export', () => {
    expect(parseScenarioDocumentExportResponse({
      status: 'exported',
      path: '/workspace/exports/cell',
    })).toEqual({
      status: 'exported',
      path: '/workspace/exports/cell',
    });
  });
});

it('bounds discovery by encoded bytes and requires the exact continuation', () => {
  const page = { schema_version: 'manyforge.historian_discovery.v1', kind: 'channel',
    values: ['manyforge.composer'], truncated: true, next_after: 'manyforge.composer' };
  expect(parseHistorianDiscovery(page).nextAfter).toBe('manyforge.composer');
  for (const patch of [{ next_after: 'other' }, { values: [] },
    { values: ['é'.repeat(513)], next_after: 'é'.repeat(513) },
    { values: ['e\u0301'], next_after: 'e\u0301' }]) {
    expect(() => parseHistorianDiscovery({ ...page, ...patch })).toThrow(StructuralContractError);
  }
});

function programFixture(): Record<string, unknown> {
  return {
    api_version: 'manyforge.program.v5',
    program_revision: `sha256:${'a'.repeat(64)}`,
    program_profile: 'manyforge-cell-v1',
    catalog: {
      api_version: 'manyforge.node_catalog.v4',
      content_version: '5.3.0',
    },
    parameters: [{
      parameter_id: 'duration',
      type: 'float64',
      default: 0.5,
    }],
    blackboard: { namespaces: [], keys: [] },
    tree: {
      node_id: 'timer',
      instance_id: 'wait',
      parameters: {},
      value_sources: {
        duration_s: { kind: 'program_parameter', reference: 'duration' },
      },
      children: [],
    },
  };
}

function workspaceFixture(): Record<string, unknown> {
  const program = programFixture();
  const programFields = { ...program };
  const tree = programFields.tree;
  delete programFields.program_revision;
  delete programFields.tree;
  return {
    schemaVersion: 'manyforge.composer_program_workspace.v2',
    authoringWorkspace: {
      workspaceEpoch: 'workspace.epoch.1', workspaceRevision: 7,
      programDraftId: 'draft-1', programDraftRevision: 2,
      deploymentDraftId: 'deployment-draft-1', deploymentDraftRevision: 4,
    },
    draft: {
      draftId: 'draft-1',
      draftRevision: 2,
      programLoaded: true,
      authoring: {
        schema_version: 'manyforge.composer_authoring_forest.v2',
        ...programFields,
        forest: [tree],
        positions: {},
      },
      candidateAvailable: true,
      programRevision: program.program_revision,
      program,
      diagnostics: [],
      formulaReferences: { computedKeys: {}, nodes: {} },
    },
    applicability: {
      applyReady: true,
      unavailableReason: null,
    },
    saved: {
      available: true,
      matchesDraft: false,
      path: '/workspace/fixture.program.yaml',
      programRevision: `sha256:${'b'.repeat(64)}`,
    },
    applied: {
      available: false,
      matchesDraft: null,
      programRevision: null,
      unavailableReason: {
        code: 'program_apply_unavailable',
        message: 'Apply waits for N7.',
      },
    },
    hasUnsavedChanges: true,
    hasUnappliedChanges: null,
  };
}

function deploymentWorkspaceFixture(): Record<string, unknown> {
  const digestA = `sha256:${'a'.repeat(64)}`;
  const digestB = `sha256:${'b'.repeat(64)}`;
  const digestC = `sha256:${'c'.repeat(64)}`;
  return {
    schemaVersion: 'manyforge.composer_deployment_workspace.v2',
    apply_commands: { in_progress: null, ended: [] },
    authoringWorkspace: {
      workspaceEpoch: 'workspace.epoch.1', workspaceRevision: 7,
      programDraftId: 'draft-1', programDraftRevision: 2,
      deploymentDraftId: 'deployment-draft-1', deploymentDraftRevision: 4,
    },
    draft: {
      id: 'deployment-draft-1',
      revision: 4,
      document: {
        api_version: 'manyforge.deployment.v1',
        deployment_revision: digestA,
        graph: { runtime_units: [], model_instances: [], controllable_components: [],
          control_domains: [], control_bindings: [], component_attachments: [] },
      },
      deploymentRevision: digestA,
      graphRevision: digestC,
      differsFromSaved: false,
    },
    saved: { path: '/workspace/deployment.fixture.json', deploymentRevision: digestA, differsFromApplied: null },
    laneReadiness: {},
    managerApplied: { lanes: [], activationOrder: null, deploymentRevision: digestA, scenarioId: 'fixture' },
    runAdmission: { ready: true, reason: null },
    binding: programBindingFixture(digestB, digestA),
    scenarioCandidates: [{
      scenarioId: 'fixture',
      sourceDocumentDigest: digestB,
      deploymentRevision: digestA,
      retainedBundleId: digestB,
      programRevision: digestB,
      programBindingId: digestA,
      description: 'Fixture Scenario',
    }],
    savedScenarioCandidates: [{
      scenarioId: 'fixture',
      sourceDocumentDigest: digestB,
      deploymentRevision: digestA,
      retainedBundleId: digestB,
      programRevision: digestB,
      programBindingId: digestA,
      description: 'Fixture Scenario',
    }],
    unavailableReasons: [],
  };
}

function programBindingFixture(
  programRevision: string,
  programBindingId: string,
): Record<string, unknown> {
  const digest = `sha256:${'d'.repeat(64)}`;
  // Minimal synthetic v3 document for workspace-envelope parser tests. The
  // generated transport suite separately requires the genuine native v3
  // Binding fixture; this object makes no producer or catalog claim.
  return {
    api_version: 'manyforge.program_binding.v4',
    program_binding_id: programBindingId,
    program_revision: programRevision,
    retained_bundle_id: `sha256:${'b'.repeat(64)}`,
    graph_revision: `sha256:${'c'.repeat(64)}`,
    node_environment: {
      catalog_id: 'fixture_catalog',
      content_version: '5.3.0',
      catalog_digest: digest,
      environment_digest: `sha256:${'a'.repeat(64)}`,
    },
    component_bindings: [{
      component_id: 'fixture_robot',
      component_type_id: 'fixture_robot_type',
      component_type_revision: digest,
      model_bindings: [{
        model_role_id: 'arm_model',
        model_instance_id: 'fixture_robot_model',
        model_revision: digest,
      }],
    }],
    target_bindings: [],
    frame_bindings: [],
    collision_body_bindings: [],
    signal_bindings: [],
    node_policies: [],
    collision_rule_bodies: [],
    provenance: {
      binding_compiler_contract_digest: digest,
      source_records: [],
      resolved_output_records: [],
    },
  };
}

function sourceSectionFixture(): Record<string, unknown> {
  return {
    available: true,
    freshness: 'fresh',
    known_gaps: [],
    payload: { schema_version: 'fixture.v1' },
    source_generation: 1,
    source_owner_id: 'source-owner',
    receiver_age_ns: 100,
  };
}

function runtimeSnapshotFixture(): Record<string, unknown> {
  return {
    schema_version: 'manyforge.headless_runtime_snapshot.v3',
    application_start_id: '3f9a0000000000a1',
    complete: true,
    projection_generation: 4,
    projection_owner_id: 'headless-api',
    reasons: [],
    unavailable_sections: [],
    sections: {
      manager: sourceSectionFixture(),
      logical_scene: sourceSectionFixture(),
      scene_runtime: sourceSectionFixture(),
    },
  };
}

function alarmSnapshotFixture(): Record<string, unknown> {
  const alarm = {
    condition_id: 'condition-1',
    activation_id: 'activation-1',
    record_revision: 3,
    activated_at_ns: 100,
    definition_id: 'manyforge.test.condition',
    lifecycle_state: 'active_unacknowledged',
    active: true,
    acknowledged: false,
    priority: 'high',
    alarm_class: 'runtime_health',
    title: 'Test alarm',
    message: 'A condition requires attention.',
    consequence: 'Runtime state may be incomplete.',
    operator_response: 'Inspect the source.',
    occurrence_count: 2,
    acknowledgement_required: true,
    requires_motion_attention: false,
    subject: {
      subject_kind: 'cell',
      subject_id: 'cell-1',
      resource_ids: [],
    },
    details: { source: 'fixture' },
  };
  return {
    schema_version: 'manyforge.operator_alarm_snapshot.v3',
    owner_id: 'alarm-owner',
    generation: 2,
    state_revision: 3,
    reconciled: true,
    health: { state: 'available', details: {} },
    live_count: 1,
    unacknowledged_count: 1,
    active_count: 1,
    active_acknowledged_count: 0,
    motion_attention_count: 0,
    motion_attention_membership: [],
    unacknowledged_membership: [{
      condition_id: 'condition-1',
      activation_id: 'activation-1',
      record_revision: 3,
    }],
    alarms: [alarm],
    truncated: false,
  };
}

function structuralManifestFixture(): Record<string, unknown> {
  return {
    cell_id: 'fixture-cell',
    graph_revision: 'graph-7',
    retained_bundle_id: `sha256:${'a'.repeat(64)}`,
    viewer_model_revision: `sha256:${'b'.repeat(64)}`,
    model_key: 'model-key-123',
    root_link: 'base_link',
    projection: {
      kind: 'retained_neutral',
      source: 'active_retained_viewer_model',
      root_frame: 'base_link',
      position_unit: 'm',
      angle_unit: 'rad',
      quaternion_order: 'xyzw',
      joint_coordinate_policy: 'zero_independent_with_retained_mimic',
      operational_validity: 'not_asserted',
      runtime_state_used: false,
    },
    links: [
      {
        name: 'base_link',
        neutral_transform: {
          relative_to: 'base_link',
          position_m: [0, 0, 0],
          orientation_xyzw: [0, 0, 0, 1],
        },
        visuals: [],
        collisions: [],
      },
    ],
    joints: [],
  };
}

function sourceModelFixture(): Record<string, unknown> {
  return {
    schema_version: 'manyforge.source_model_projection.v5',
    cell_id: 'cell-a',
    retained_bundle_id: 'bundle-1',
    graph_revision: 'graph-1',
    model_map_contract: null,
    model_map_product_id: null,
    components: [
      { component_id: 'lite6_robot', mounted_on: null },
      { component_id: 'lite_gripper', mounted_on: { component_id: 'lite6_robot', interface_id: 'flange' } },
    ],
    occurrences: [],
    targets: [],
    source: {
      available: true,
      freshness: 'fresh',
      known_gaps: [],
      projection_generation: 1,
      receiver_age_ns: 10,
      selection_projection_generation: 2,
      selection_source_content_digest: `sha256:${'a'.repeat(64)}`,
      selection_source_generation: 3,
      selection_source_owner_id: 'component-manager.cell-a',
      source_content_digest: `sha256:${'b'.repeat(64)}`,
      source_generation: 4,
      source_owner_id: 'headless-api.source-model',
      source_owner_kind: 'source_model_projection',
    },
  };
}

function projectionRevisionFixture(revision = 1): Record<string, unknown> {
  return {
    retained_bundle_id: 'bundle-1',
    graph_revision: 'graph-1',
    scene_revision: {
      scene_id: 'scene-1',
      revision_id: revision,
      content_hash: `sha256:${'c'.repeat(64)}`,
    },
  };
}

function managerApplyRecordFixture(): Record<string, unknown> {
  return {
    apply_generation: 3,
    apply_id: 3,
    candidate_graph_revision: 'graph-2',
    candidate_retained_bundle_id: 'bundle-2',
    committed: false,
    expected_active_projection_revision: projectionRevisionFixture(),
    fence: {
      acceptance_digest: `sha256:${'d'.repeat(64)}`,
      configuration_fence_generation: 2,
      configuration_fence_id: 'fence-2',
      fence_attempt_digest: `sha256:${'e'.repeat(64)}`,
      scope: { configurations: ['configuration-1'], resources: ['resource-1'] },
      state: 'held',
    },
    incomplete: true,
    intent_digest: `sha256:${'f'.repeat(64)}`,
    phase: 'fence_held',
    scene_initialization: 'preserve',
    prepared_activation: {
      schema_version: 'manyforge.prepared_activation_input.v8',
      prepared_activation_id: `sha256:${'a'.repeat(64)}`,
      origin: { kind: 'scenario', scenario_id: 'fixture', source_document_digest: `sha256:${'b'.repeat(64)}`, project_path: '/projects/fixture.scenario' },
      captured_input_digest: `sha256:${'c'.repeat(64)}`,
      deployment_revision: `sha256:${'d'.repeat(64)}`,
      retained_bundle_id: `sha256:${'e'.repeat(64)}`,
      graph_revision: `sha256:${'f'.repeat(64)}`,
      program_revision: `sha256:${'a'.repeat(64)}`,
      program_outcome: { kind: 'bound', program_binding_id: `sha256:${'b'.repeat(64)}` },
      node_environment_digest: `sha256:${'c'.repeat(64)}`,
      assistant_mode: 'optional',
      scene_meshes: [],
    },
    request: {
      request_key: `c0${'3'.repeat(30)}`,
      source_label: 'composer_ui',
    },
    terminal_state: null,
  };
}

function logicalSceneFixture(): Record<string, unknown> {
  return {
    api_version: 'manyforge.logical_scene_source.v1',
    access: {
      active_projection: projectionRevisionFixture(),
      phase: 'finalized',
      projection_leases_open: true,
      scene_writes_open: true,
    },
    snapshot: {
      carried_object_attachments: [],
      cell_id: 'cell-a',
      configured_collision_policy: {},
      objects: [{
        collision_shapes: [{
          type: 'box',
          dimensions_m: { x: 0.1, y: 0.2, z: 0.3 },
        }],
        placement: {
          kind: 'cell_fixed',
          cell_id: 'cell-a',
          pose_in_cell: {
            position_m: { x: 0.4, y: 0, z: 0.5 },
            orientation_xyzw: [0, 0, 0, 1],
          },
        },
        provider_evidence: null,
        scene_resource_id: 'part',
      }],
      policy_epoch: 1,
      revision: (projectionRevisionFixture().scene_revision as Record<string, unknown>),
      topology_epoch: 1,
      transaction_sequence: 1,
    },
  };
}

function sceneRuntimeFixture(): Record<string, unknown> {
  return {
    api_version: 'manyforge.scene_runtime_source.v1',
    cell_id: 'cell-a',
    state: {
      active_replay_id: null,
      api_version: 'manyforge.scene_runtime_state.v2',
      counters: {
        buffer_replaced: 0,
        buffered: 0,
        closed: 0,
        failed: 0,
        opened: 1,
        replayed: 0,
        retired: 0,
        stale_completion_rejected: 0,
      },
      deferred: false,
      error: null,
      initialization_generation: 1,
      initialization_token: 'token-1',
      pose_sources: [],
      reason: 'ready',
      runtime_identity: {
        deployment_generation: 1,
        graph_revision: 'graph-1',
        program_generation: 0,
        retained_bundle_id: 'bundle-1',
        runtime_generation: 1,
      },
      started_at_ns: 1,
      state: 'open',
      updated_at_ns: 2,
    },
  };
}

function poseSourceFixture(
  payload: Record<string, unknown>,
  overrides: Record<string, unknown> = {},
): Record<string, unknown> {
  return {
    buffered: false,
    eligible: false,
    expires_at_ns: 2_000_000_000,
    fresh: true,
    object_id: 'robot-1',
    observed_at_ns: 1_000_000_000,
    payload,
    policy_id: 'viewer.measured_robot',
    payload_quality: 'good',
    source_epoch: 'observer-epoch-1',
    source_epoch_order: 1,
    source_id: 'isaac-observer',
    source_sequence: 7,
    ...overrides,
  };
}

describe('parseSceneUrdfManifest', () => {
  it('accepts a complete authored-neutral projection', () => {
    const parsed = parseSceneUrdfManifest(structuralManifestFixture());

    expect(parsed.projection.runtime_state_used).toBe(false);
    expect(parsed.projection.operational_validity).toBe('not_asserted');
    expect(parsed.links[0]?.neutral_transform.relative_to).toBe('base_link');
  });

  it('rejects a projection that claims runtime state was used', () => {
    const fixture = structuralManifestFixture();
    const projection = fixture.projection as Record<string, unknown>;
    projection.runtime_state_used = true;

    expect(() => parseSceneUrdfManifest(fixture)).toThrowError(
      StructuralContractError,
    );
  });

  it('rejects links without explicit neutral transforms', () => {
    const fixture = structuralManifestFixture();
    const [link] = fixture.links as Record<string, unknown>[];
    delete link.neutral_transform;

    expect(() => parseSceneUrdfManifest(fixture)).toThrow(
      'manifest.links[0].neutral_transform must be an object',
    );
  });

  it('rejects historical runtime-authority fields', () => {
    const fixture = structuralManifestFixture();
    fixture.authority = { commandable_joint_names: ['joint1'] };

    expect(() => parseSceneUrdfManifest(fixture)).toThrow(
      'manifest must be free of runtime authority and live-state fields',
    );
  });
});

describe('scene mesh asset parser', () => {
  const asset = () => ({
    schema_version: 'manyforge.scene_mesh_asset.v2',
    asset_hash: '0123456789abcdef',
    mesh_asset_url: '/api/scene/object-meshes/0123456789abcdef.glb',
    mesh_asset_status: 'pending',
    last_error: null,
  });

  it('requires the exact content-addressed URL without owner identity', () => {
    expect(parseSceneMeshAssetMetadata(asset()).mesh_asset_url)
      .toBe('/api/scene/object-meshes/0123456789abcdef.glb');
    for (const url of [
      '/api/scene/object-meshes/0123456789abcdef.glb?owner_epoch=scene.epoch.1&generation=7',
      '/api/scene/object-meshes/fedcba9876543210.glb',
    ]) {
      expect(() => parseSceneMeshAssetMetadata({ ...asset(), mesh_asset_url: url }))
        .toThrow(/content-addressed/);
    }
    // The removed owner-generation fields and the v1 schema are rejected.
    expect(() => parseSceneMeshAssetMetadata({
      ...asset(), source_owner_epoch: 'scene.epoch.1', source_generation: 7,
    })).toThrow();
    expect(() => parseSceneMeshAssetMetadata({
      ...asset(), schema_version: 'manyforge.scene_mesh_asset.v1',
    })).toThrow(/scene_mesh_asset\.v2/);
  });

  it('requires the exact Program Draft-revision-bound URL', () => {
    const draftAsset = {
      schema_version: 'manyforge.program_draft_mesh_asset.v1',
      asset_hash: '0123456789abcdef',
      mesh_asset_url: '/api/program/draft/scene-meshes/0123456789abcdef.glb?draft_id=draft-1&draft_revision=9',
      mesh_asset_status: 'pending',
      draft_id: 'draft-1',
      draft_revision: 9,
      last_error: null,
    };
    expect(parseProgramDraftMeshAssetMetadata(draftAsset).draft_revision).toBe(9);
    draftAsset.mesh_asset_url = '/api/program/draft/scene-meshes/0123456789abcdef.glb?draft_id=draft-1&draft_revision=8';
    expect(() => parseProgramDraftMeshAssetMetadata(draftAsset)).toThrow(/Draft-revision/);
  });
});

describe('Program product projections', () => {
  const digestA = `sha256:${'a'.repeat(64)}`;
  const digestB = `sha256:${'b'.repeat(64)}`;
  const digestC = `sha256:${'c'.repeat(64)}`;

  function runStatus(state = 'running'): Record<string, unknown> {
    return {
      schema_version: 'manyforge.program_run_status.v11',
      node_io_write_details: {},
      node_running_since_utc_ns: {},
      node_wait_values: {},
      look_ahead: [],
      motion_marks: {},
      owner_id: 'program-runner.cell-a',
      run_revision: 3,
      state,
      capture: {
        schema_version: 'manyforge.program_run_capture.v3',
        program_run_id: 1,
        applied_record_digest: digestC,
        scenario_id: 'cell-pick',
        source_document_digest: digestA,
        program_revision: digestB,
        program_binding_id: digestC,
        retained_bundle_id: digestA,
        graph_revision: digestB,
        node_environment_digest: digestC,
        node_policy_digest: digestA,
        node_policies: [],
        owner_identities: [{
          role: 'program_runner',
          application_start_id: '3f9a00000000002a',
        }],
      },
      tree_status: 'running',
      node_status_revision: 2,
      node_statuses: { root: 'running' },
      values_revision: 0,
      active_operation_count: 1,
      operation_failures: [],
      reason_code: null,
      error: null,
      origin: null,
      halt: null,
    };
  }

  function failedRunStatus(
    error: unknown,
    origin: unknown = { kind: 'owner', node_instance_id: 'move', owner_api: 'scene.frames' },
  ): Record<string, unknown> {
    return {
      ...runStatus('failed'),
      tree_status: 'failure',
      node_statuses: { root: 'failure', move: 'failure' },
      reason_code: null,
      error,
      origin,
    };
  }

  /** A recovery offer's reason, parsed from its flat `details` and `origin`. */
  function offerReason(
    details: unknown,
    origin: unknown = { kind: 'program_node', node_instance_id: 'move', owner_api: null },
  ) {
    return parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: { ...recoveryOffer(), details, origin },
    }).recoveryOffer?.reason;
  }

  function recoveryOffer(): Record<string, unknown> {
    return {
      schema_version: 'manyforge.cycle_recovery_offer.v7',
      offer_id: digestA,
      offer_revision: 1,
      generated_at_ns: 10,
      kernel_assessment_revision: 0,
      control_command_epoch: 0,
      operation_id: null,
      operation_revision: null,
      program_run_id: 1,
      program_binding_id: digestC,
      node_instance_id: 'move',
      node_attempt_id: 1,
      participants: [],
      graph_revision: digestB,
      retained_bundle_id: digestA,
      cycle_generation: 1,
      program_generation: 1,
      deployment_generation: 1,
      scene_admission_epoch: 1,
      pose_source_apply_generation: 0,
      status: 'action_required',
      recovery_class: 'node_failure_pause',
      actions: [{
        action_id: 'reset_cycle',
        requires_confirmation: true,
        performs_backend_reset: true,
        enabled: true,
        disabled_reason_code: null,
      }],
      reason_code: 'node_input_unavailable',
      details: {
        input_problem: 'missing',
        path: 'duration_s',
        source_kind: 'blackboard_key',
        source_reference: 'delay',
      },
      origin: { kind: 'program_node', node_instance_id: 'move', owner_api: null },
      evidence_refs: [],
      manual_result: { enabled: false, disabled_reason_code: 'manual_result_not_available' },
      policy: { allow_intervention: true, max_retries: 0 },
      retries_used: 300,
    };
  }

  function runtimeControlsProjection(): Record<string, unknown> {
    return {
      schema_version: 'manyforge.program_runtime_control_projection.v11',
      owner_id: 'program-runner.cell-a',
      program_run_id: 1,
      run_revision: 3,
      runtime_controls: {
        schema_version: 'manyforge.program_runtime_controls.v4',
        program_run_id: 1,
        runtime_control_revision: 1,
        recovery_fences: {
          program_generation: 1,
          deployment_generation: 1,
          scene_admission_epoch: 1,
          pose_source_apply_generation: 0,
        },
        retry_counts: {},
        audit: [],
      },
      recovery_offer: null,
      recovery_offers: [],
      operator_questions: [],
      execution_selections: {
        hold_revision: 0,
        motion_held: false,
        groups: [{ group_id: 'all', node_count: 1, held_node_count: 0,
          state: 'running', stop_allowed: true,
          start_allowed: false, start_unavailable_reason: 'selection_not_ready',
          resume_allowed: false,
          resume_unavailable_reason: 'selection_not_held',
          runtime_scale_selector: {
            program_binding_id: digestC,
            component_id: 'robot',
            command_target_id: 'arm',
          },
          runtime_scale_unavailable_reason: null,
          resource_ids: ['robot.joint_1', 'robot.joint_2'],
          stopped_by: null,
          stopped_by_node_instance_id: null }],
      },
    };
  }

  function operatorQuestion(
    node = 'ask_bin_full',
    offerId = digestA,
  ): Record<string, unknown> {
    return {
      schema_version: 'manyforge.program_operator_question.v1',
      offer_id: offerId,
      offer_revision: 3,
      program_run_id: 1,
      node_instance_id: node,
      node_attempt_id: 41,
      message: 'Bin is full. Empty it, then choose.',
      severity: 'warning',
      options: [
        { option_id: 'continue', label: 'Bin emptied, continue', result: 'success' },
        { option_id: 'abort', label: 'Abort this cycle', result: 'failure' },
      ],
      hold_motion_group_ids: ['left_arm'],
    };
  }

  it('parses open operator questions and Program Stop attribution on groups (v11)', () => {
    const input: Record<string, unknown> = {
      ...runtimeControlsProjection(),
      operator_questions: [operatorQuestion(), operatorQuestion('ask_other', digestB)],
    };
    const group = (input.execution_selections as { groups: Record<string, unknown>[] }).groups[0];
    group.stopped_by = 'program';
    group.stopped_by_node_instance_id = 'ask_bin_full';
    const parsed = parseProgramRuntimeControlProjection(input);
    expect(parsed.schemaVersion).toBe('manyforge.program_runtime_control_projection.v11');
    expect(parsed.operatorQuestions[0]).toEqual({
      schemaVersion: 'manyforge.program_operator_question.v1',
      offerId: digestA,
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
    });
    expect(parsed.operatorQuestions[1].nodeInstanceId).toBe('ask_other');
    expect(parsed.executionSelections.groups[0]).toMatchObject({
      stoppedBy: 'program', stoppedByNodeInstanceId: 'ask_bin_full',
    });
    const plain = parseProgramRuntimeControlProjection(runtimeControlsProjection());
    expect(plain.operatorQuestions).toEqual([]);
    expect(plain.executionSelections.groups[0]).toMatchObject({
      stoppedBy: null, stoppedByNodeInstanceId: null,
    });
  });

  it('refuses the v10 projection and a missing operator_questions field', () => {
    expect(() => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      schema_version: 'manyforge.program_runtime_control_projection.v10',
    })).toThrow(/projection.v11/);
    const missing = runtimeControlsProjection();
    delete missing.operator_questions;
    expect(() => parseProgramRuntimeControlProjection(missing)).toThrow(/exactly/);
  });

  it('refuses a malformed operator question', () => {
    const refuses = (question: Record<string, unknown>) => () => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(), operator_questions: [question],
    });
    const base = operatorQuestion();
    const options = base.options as Record<string, unknown>[];
    expect(refuses({ ...base, extra: 1 })).toThrow(/exactly/);
    expect(refuses({ ...base, schema_version: 'manyforge.program_operator_question.v2' }))
      .toThrow(/program_operator_question.v1/);
    expect(refuses({ ...base, severity: 'error' })).toThrow(/severity/);
    expect(refuses({ ...base, message: '' })).toThrow(/message/);
    expect(refuses({ ...base, offer_id: 'not-a-digest' })).toThrow(/offer_id/);
    expect(refuses({ ...base, offer_revision: 0 })).toThrow(/offer_revision/);
    expect(refuses({ ...base, options: [options[0]] })).toThrow(/2 to 8 options/);
    expect(refuses({ ...base, options: [options[0], options[0]] })).toThrow(/2 to 8 options/);
    expect(refuses({ ...base, options: Array.from({ length: 9 }, (_, index) => ({
      ...options[0], option_id: `o${index}`,
    })) })).toThrow(/options/);
    expect(refuses({ ...base, options: [{ ...options[0], option_id: 'Continue' }, options[1]] }))
      .toThrow(/option_id/);
    expect(refuses({ ...base, options: [{ ...options[0], label: '' }, options[1]] }))
      .toThrow(/label/);
    expect(refuses({ ...base, options: [{ ...options[0], result: 'maybe' }, options[1]] }))
      .toThrow(/result/);
    expect(refuses({ ...base, options: [{ ...options[0], extra: true }, options[1]] }))
      .toThrow(/exactly/);
    expect(refuses({ ...base, hold_motion_group_ids: ['left_arm', 'left_arm'] }))
      .toThrow(/hold_motion_group_ids/);
    expect(refuses({ ...base, program_run_id: 2 })).toThrow(/one exact Program-run identity/);
    expect(() => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      operator_questions: [operatorQuestion('a', digestA), operatorQuestion('a', digestB)],
    })).toThrow(/one question per node/);
  });

  it('refuses incoherent Program Stop attribution on a group', () => {
    for (const [stoppedBy, node] of [
      ['program', null], [null, 'ask'], ['operator', 'ask'], ['program', ''],
    ] as const) {
      const input = runtimeControlsProjection();
      const group = (input.execution_selections as { groups: Record<string, unknown>[] }).groups[0];
      group.stopped_by = stoppedBy;
      group.stopped_by_node_instance_id = node;
      expect(() => parseProgramRuntimeControlProjection(input)).toThrow(/stopped_by|Program Stop attribution/);
    }
    const missing = runtimeControlsProjection();
    delete (missing.execution_selections as { groups: Record<string, unknown>[] }).groups[0].stopped_by;
    expect(() => parseProgramRuntimeControlProjection(missing)).toThrow();
  });

  it('parses the exact Applied owner identity', () => {
    const appliedInput = {
      assistant_mode: 'optional',
      assistant_projection: null,
      simulation_scene: null,
      baseline_program_binding_id: digestA,
      deployment_revision: digestB,
      graph_revision: digestC,
      node_environment_digest: digestA,
      owner_identities: [{
        application_start_id: '3f9a00000000002a',
        role: 'headless_projection',
      }],
      preparation_digest: digestB,
      program: programFixture(),
      program_binding: programBindingFixture(digestA, digestC),
      program_frame_facts: {
        applied_record_digest: digestC,
        program_binding_id: digestC,
        program_revision: digestA,
        retained_bundle_id: digestB,
        graph_revision: digestC,
        components: ['fixture_robot'],
        frames: [{ reference: { component_id: 'fixture_robot', frame_id: 'base' }, match_count: 1 }],
      },
      program_binding_id: digestC,
      program_revision: digestA,
      retained_bundle_id: digestB,
      source_document_digest: digestA,
      scenario_id: 'cell-pick',
      project_path: '/projects/cell-pick.scenario',
      schema_version: 'manyforge.applied_program_selection.v5',
      source: {
        record_digest: digestC,
        semantic_content_digest: digestB,
        source_generation: 1,
        source_owner_id: 'headless.program-apply',
      },
    };
    const applied = parseAppliedProgramSelection(appliedInput);

    const current = parseCurrentScenarioResponse({
      schema_version: 'manyforge.current_scenario.v1',
      ready: true,
      current_scenario: {
        scenario_id: 'cell-pick',
        source_document_digest: digestA,
        deployment_revision: digestB,
        retained_bundle_id: digestC,
        graph_revision: digestB,
        program_revision: digestA,
        program_binding_id: digestC,
      },
      unavailable_reasons: [],
    });
    expect(current.currentScenario?.scenarioId).toBe('cell-pick');
    expect(() => parseCurrentScenarioResponse({
      schema_version: 'manyforge.current_scenario.v1',
      ready: false,
      current_scenario: null,
      unavailable_reasons: [],
    })).toThrow(/unavailable reasons exactly when no current Scenario exists/);
    expect(applied.recordDigest).toBe(digestC);
    expect(applied).not.toHaveProperty('sourceOwnerEpoch');
    expect(applied.program).not.toHaveProperty('program_id');
    expect(applied.programBinding.program_binding_id).toBe(digestC);
    expect(applied.programBinding.component_bindings[0].component_id).toBe('fixture_robot');
    expect(applied.programFrameFacts.frames[0]).toEqual({
      reference: { componentId: 'fixture_robot', frameId: 'base' }, matchCount: 1,
    });
    expect(() => parseAppliedProgramSelection({ ...appliedInput, schema_version: 'manyforge.applied_program_selection.v4' }))
      .toThrow(/applied_program_selection\.v5/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_frame_facts: { ...appliedInput.program_frame_facts, program_binding_id: digestB },
    })).toThrow(/captured Applied identity/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_frame_facts: { ...appliedInput.program_frame_facts, frames: [
        { reference: { component_id: 'fixture_robot', frame_id: 'base' }, match_count: 1 },
        { reference: { component_id: 'fixture_robot', frame_id: 'base' }, match_count: 2 },
      ] },
    })).toThrow(/sorted unique frame references/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_frame_facts: { ...appliedInput.program_frame_facts, frames: [
        { reference: { component_id: 'other_robot', frame_id: 'base' }, match_count: 1 },
      ] },
    })).toThrow(/declared component/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_frame_facts: { ...appliedInput.program_frame_facts, frames: [
        { reference: { component_id: 'fixture_robot', frame_id: 'base' }, match_count: 0 },
      ] },
    })).toThrow(/match count 1 or 2/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_frame_facts: { ...appliedInput.program_frame_facts, unexpected: true },
    })).toThrow(/exactly/);
    const nestedMalformed = programBindingFixture(digestA, digestC);
    (nestedMalformed.component_bindings as Record<string, unknown>[])[0]
      .model_bindings = [{ model_role_id: 'arm_model', model_instance_id: 'fixture_robot_model',
        model_revision: digestA, unknown: true }];
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_binding: nestedMalformed,
    })).toThrow(/closed record/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_binding: programBindingFixture(digestB, digestC),
    })).toThrow(/content-identical Program and Program Binding identities/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_binding: {
        ...programBindingFixture(digestA, digestC),
        retained_bundle_id: digestA,
      },
    })).toThrow(/content-identical Program and Program Binding identities/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_binding: {
        ...programBindingFixture(digestA, digestC),
        graph_revision: digestA,
      },
    })).toThrow(/content-identical Program and Program Binding identities/);
    expect(() => parseAppliedProgramSelection({
      ...appliedInput,
      program_binding: {
        ...programBindingFixture(digestA, digestC),
        node_environment: {
          ...(programBindingFixture(digestA, digestC).node_environment as Record<string, unknown>),
          unknown: true,
        },
      },
    })).toThrow(/closed record/);
  });

  // Same eight-field provenance row as the actual Runner/Headless contract.
  function operationFailureRow() {
    return { node_instance_id: 'retry_move', node_attempt_id: 1,
      operator_facing_run_revision: 3,
      operation: { operation_id: 5, operation_revision: 2 },
      resource_ids: ['lite6_robot.arm.coordinate.000000'],
      failure: { code: 'planning_failed', details: {}, producer: 'program_runner' },
      recovery_class: 'failed_validation', terminal_facts: [{ kind: 'local_failure', effect: 'no_effect' }] };
  }

  it('accepts an actual held Run with its required empty operation failures', () => {
    const run = parseProgramRunStatus(actualHeldRun);
    expect(run.capture.programRunId).toBe(1);
    expect(run.state).toBe('running');
    expect(run.nodeStatuses.start_rest).toBe('held');
    expect(run.operationFailures).toEqual([]);
    const missing = { ...actualHeldRun } as Record<string, unknown>;
    delete missing.operation_failures;
    expect(() => parseProgramRunStatus(missing)).toThrow();
  });

  it('retains exact nonempty operation failure provenance without inferring new authority', () => {
    const run = parseProgramRunStatus({ ...actualHeldRun, operation_failures: [operationFailureRow()] });
    expect(run.operationFailures).toEqual([{ nodeInstanceId: 'retry_move', nodeAttemptId: 1,
      operatorFacingRunRevision: 3,
      operation: { operationId: 5, operationRevision: 2 },
      resourceIds: ['lite6_robot.arm.coordinate.000000'],
      failure: { code: 'planning_failed', details: {}, producer: 'program_runner' },
      recoveryClass: 'failed_validation', terminalFacts: [{ kind: 'local_failure', effect: 'no_effect' }] }]);
  });

  it('accepts producer bounds and Unicode code-point resource ordering', () => {
    const row = operationFailureRow();
    row.operator_facing_run_revision = Number.MAX_SAFE_INTEGER;
    row.operation.operation_revision = Number.MAX_SAFE_INTEGER;
    row.node_instance_id = 'é'.repeat(64); // Exactly 128 UTF-8 bytes.
    row.resource_ids = ['\uE000', '\u{10000}']; // Python order differs from UTF-16 sort.
    row.terminal_facts = []; // No terminal facts are inferred.
    expect(parseProgramRunStatus({ ...runStatus(), operation_failures: [row] }).operationFailures[0])
      .toMatchObject({ nodeInstanceId: row.node_instance_id, resourceIds: row.resource_ids,
        operatorFacingRunRevision: Number.MAX_SAFE_INTEGER, failure: { producer: 'program_runner' }, terminalFacts: [] });
  });

  it.each([null, {}, Array(4097).fill(operationFailureRow())])(
    'rejects missing collection shape or over-bound operation failures (%#)', (rows) => {
      expect(() => parseProgramRunStatus({ ...runStatus(), operation_failures: rows })).toThrow();
    },
  );
  it.each([
    null,
    { ...operationFailureRow(), extra: true },
    { ...operationFailureRow(), node_attempt_id: 0 },
    { ...operationFailureRow(), node_attempt_id: 'move.attempt.1' },
    { ...operationFailureRow(), operation: { ...operationFailureRow().operation, operation_id: 'operation.1' } },
    { ...operationFailureRow(), node_instance_id: 'é'.repeat(65) },
    { ...operationFailureRow(), node_instance_id: 'e\u0301' },
    { ...operationFailureRow(), operator_facing_run_revision: 0 },
    { ...operationFailureRow(), operator_facing_run_revision: true },
    { ...operationFailureRow(), operation: { ...operationFailureRow().operation, operation_revision: 2 ** 53 } },
    { ...operationFailureRow(), operation: { ...operationFailureRow().operation, extra: true } },
    // The operation is exactly {operation_id, operation_revision}: the
    // retired owner epoch is refused and neither member may be missing.
    { ...operationFailureRow(), operation: { ...operationFailureRow().operation, source_owner_epoch: 'kernel.1' } },
    { ...operationFailureRow(), operation: { operation_id: 5 } },
    { ...operationFailureRow(), operation: { operation_revision: 2 } },
    Object.fromEntries(Object.entries(operationFailureRow()).filter(([name]) => name !== 'recovery_class')),
    { ...operationFailureRow(), resource_ids: [] },
    { ...operationFailureRow(), resource_ids: ['b', 'a'] },
    { ...operationFailureRow(), resource_ids: ['a', 'a'] },
    { ...operationFailureRow(), resource_ids: ['a'.repeat(1025)] },
    { ...operationFailureRow(), resource_ids: Array.from({ length: 4097 }, (_, index) => String(index).padStart(4, '0')) },
    { ...operationFailureRow(), failure: { code: '', details: {}, producer: 'x' } },
    { ...operationFailureRow(), failure: { code: 'failed', message: 'text', details: {}, producer: 'x' } },
    { ...operationFailureRow(), failure: { code: 'failed', details: {} } },
    { ...operationFailureRow(), failure: { code: 'failed', details: {}, producer: '' } },
    { ...operationFailureRow(), failure: { code: 'failed', details: [], producer: 'x' } },
    { ...operationFailureRow(), recovery_class: '' },
    { ...operationFailureRow(), terminal_facts: [{ kind: 'failed', effect: '', extra: true }] },
    { ...operationFailureRow(), terminal_facts: [{ kind: 'failed', effect: 1 }] },
    { ...operationFailureRow(), terminal_facts: Array(4097).fill({ kind: 'failed', effect: 'no_effect' }) },
  ])('rejects malformed or unbounded failure provenance row (%#)', (row) => {
    expect(() => parseProgramRunStatus({ ...runStatus(), operation_failures: [row] })).toThrow();
  });

  it('keeps run status tied to one exact runner owner', () => {
    const status = parseProgramRunStatus(runStatus());

    expect(status.capture.programRunId).toBe(1);
  });

  it('reads the running nodes\' start times and wait values', () => {
    const idle = parseProgramRunStatus(runStatus());
    expect(idle.nodeRunningSinceUtcNs).toEqual({});
    expect(idle.nodeWaitValues).toEqual({});
    const missing = runStatus();
    delete missing.node_wait_values;
    expect(() => parseProgramRunStatus(missing)).toThrow();
    // OD-470 (ao): the run's Program-values revision, required.
    expect(parseProgramRunStatus({ ...runStatus(), values_revision: 4 }).valuesRevision).toBe(4);
    const withoutValues = runStatus();
    delete withoutValues.values_revision;
    expect(() => parseProgramRunStatus(withoutValues)).toThrow(/values_revision/);
    expect(() => parseProgramRunStatus({ ...runStatus(), schema_version: 'manyforge.program_run_status.v5' }))
      .toThrow(/schema_version/);
    const status = parseProgramRunStatus({
      ...runStatus(),
      node_running_since_utc_ns: { wait: 1_795_514_400_000_000_000, move: '1795514400000000123' },
      node_wait_values: {
        wait: { kind: 'key', key: 'cell.count', value: 3, observed_at_utc_ns: '1795514400000000500' },
        grip: { kind: 'gripper', component_id: 'gripper', state: 'open' },
        exchange: {
          kind: 'data_exchange', component_id: 'camera', operation: 'inspect',
          observed_at_utc_ns: '1795514400000000600',
        },
      },
    });
    expect(status.schemaVersion).toBe('manyforge.program_run_status.v11');
    expect(status.nodeRunningSinceUtcNs).toEqual({ wait: '1795514400000000000', move: '1795514400000000123' });
    expect(status.nodeWaitValues).toEqual({
      wait: { kind: 'key', key: 'cell.count', value: 3, observedAtUtcNs: '1795514400000000500' },
      grip: { kind: 'gripper', componentId: 'gripper', state: 'open' },
      exchange: {
        kind: 'data_exchange', componentId: 'camera', operation: 'inspect',
        observedAtUtcNs: '1795514400000000600',
      },
    });
    expect(() => parseProgramRunStatus({ ...runStatus(), node_wait_values: { wait: { kind: 'blackboard' } } }))
      .toThrow(/node_wait_values/);
    expect(() => parseProgramRunStatus({ ...runStatus(), schema_version: 'manyforge.program_run_status.v12' }))
      .toThrow(/schema_version/);
    // OD-447: v8 adds the node status `stopping`; a v7 status is refused.
    expect(() => parseProgramRunStatus({ ...runStatus(), schema_version: 'manyforge.program_run_status.v7' }))
      .toThrow(/schema_version/);
  });

  const lookAheadEntry = () => ({
    robot: { component_id: 'arm', command_target_id: 'arm.manipulator' },
    branch: 'root',
    stops_at: 'grip',
    reason: { code: 'blocking_node', node_kind: 'gripper.command_position',
      other_timings: ['in_flow'], depends_on: 'tool_or_scene' },
  });

  it('carries both I/O details for a successful node and rejects invalid sets', () => {
    const details = ['superseded', 'effect_not_observed'];
    const status = { ...runStatus(), node_statuses: { write: 'success' }, node_io_write_details: { write: details } };
    expect(parseProgramRunStatus(status).nodeIoWriteDetails).toEqual({ write: details });
    expect(() => parseProgramRunStatus({ ...status, node_statuses: { write: 'running' } })).toThrow(/node_io_write_details/);
    expect(() => parseProgramRunStatus({ ...status, node_io_write_details: { write: ['superseded', 'superseded'] } }))
      .toThrow(/node_io_write_details/);
  });
  const motionMark = () => ({
    prepared: true,
    blend: { status: 'will_stop_exactly', reason: { code: 'look_ahead_stopped', node_instance_id: 'grip' } },
    last_blend: { joined: false, reason: { code: 'not_prepared_in_time', node_instance_id: null }, prepared: true, misses: 3,
      error_reason: 'motion_replacement_preparation_budget_expired', error: null },
  });

  it('requires a null reason for a ready blend and an exact-stop reason for a lost blend', () => {
    const withBlend = (blend: unknown) => ({
      ...runStatus(), motion_marks: { approach: { ...motionMark(), blend } },
    });
    const ready = { status: 'ready', reason: null };
    expect(parseProgramRunStatus(withBlend(ready)).motionMarks.approach?.blend).toEqual(ready);
    expect(() => parseProgramRunStatus(withBlend({ status: 'ready' }))).toThrow(/blend/);
    expect(() => parseProgramRunStatus(withBlend({ ...motionMark().blend, status: 'ready' })))
      .toThrow(/blend\.reason/);
    expect(() => parseProgramRunStatus(withBlend({ status: 'will_stop_exactly', reason: null })))
      .toThrow(/blend\.reason/);
  });

  it('carries blend loss on a motion that is not prepared', () => {
    for (const code of ['joined_path_unavailable', 'controller_rejected']) {
      const wireReason = { code, node_instance_id: null };
      const reason = { code, nodeInstanceId: null };
      const state = parseProgramRunStatus({ ...runStatus(), motion_marks: {
        approach: { prepared: false, blend: { status: 'will_stop_exactly', reason: wireReason },
          last_blend: null },
        end: { prepared: false, blend: null,
          last_blend: { joined: false, reason: wireReason, prepared: false, misses: 1, error_reason: null, error: null } },
      } });
      expect(state.motionMarks).toEqual({
        approach: { prepared: false, blend: { status: 'will_stop_exactly', reason }, lastBlend: null },
        end: { prepared: false, blend: null,
          lastBlend: { joined: false, reason, prepared: false, misses: 1, errorReason: null, error: null } },
      });
    }
  });

  it('reads v10 look-ahead, motion marks and suspended nodes', () => {
    const empty = parseProgramRunStatus(runStatus());
    expect(empty.lookAhead).toEqual([]);
    expect(empty.motionMarks).toEqual({});
    const status = parseProgramRunStatus({
      ...runStatus(),
      node_statuses: { approach: 'suspended' },
      look_ahead: [lookAheadEntry(), {
        ...lookAheadEntry(), branch: 'recovery',
        reason: { code: 'reaction_scope', node_kind: null, other_timings: null, depends_on: null },
      }],
      motion_marks: { approach: motionMark() },
    });
    expect(status.lookAhead).toEqual([{
      robot: { componentId: 'arm', commandTargetId: 'arm.manipulator' },
      branch: 'root',
      stopsAt: 'grip',
      reason: { code: 'blocking_node', nodeKind: 'gripper.command_position',
        otherTimings: ['in_flow'], dependsOn: 'tool_or_scene' },
    }, {
      robot: { componentId: 'arm', commandTargetId: 'arm.manipulator' },
      branch: 'recovery',
      stopsAt: 'grip',
      reason: { code: 'reaction_scope', nodeKind: null, otherTimings: null, dependsOn: null },
    }]);
    expect(status.nodeStatuses).toEqual({ approach: 'suspended' });
    expect(status.motionMarks).toEqual({ approach: {
      prepared: true,
      blend: { status: 'will_stop_exactly', reason: { code: 'look_ahead_stopped', nodeInstanceId: 'grip' } },
      lastBlend: { joined: false, reason: { code: 'not_prepared_in_time', nodeInstanceId: null }, prepared: true, misses: 3,
        errorReason: 'motion_replacement_preparation_budget_expired', error: null },
    } });
  });

  it('refuses a v9 status and malformed v10 look-ahead or motion marks', () => {
    expect(() => parseProgramRunStatus({ ...runStatus(), schema_version: 'manyforge.program_run_status.v10' }))
      .toThrow(/schema_version/);
    expect(() => parseProgramRunStatus({ ...runStatus(), schema_version: 'manyforge.program_run_status.v8' }))
      .toThrow(/schema_version/);
    const v6 = runStatus();
    v6.schema_version = 'manyforge.program_run_status.v6';
    delete v6.look_ahead;
    delete v6.motion_marks;
    expect(() => parseProgramRunStatus(v6)).toThrow(/schema_version/);
    const missing = runStatus();
    delete missing.look_ahead;
    expect(() => parseProgramRunStatus(missing)).toThrow();
    const badReason = lookAheadEntry();
    badReason.reason.code = 'robot_busy';
    expect(() => parseProgramRunStatus({ ...runStatus(), look_ahead: [badReason] }))
      .toThrow(/look_ahead\[0\]\.reason\.code/);
    expect(() => parseProgramRunStatus({ ...runStatus(),
      motion_marks: { approach: { prepared: false, blend: null, last_blend: null } } }))
      .toThrow(/motion_marks/);
    expect(() => parseProgramRunStatus({ ...runStatus(),
      motion_marks: { approach: { ...motionMark(), prepared: 0 } } })).toThrow(/prepared/);
    expect(() => parseProgramRunStatus({ ...runStatus(), motion_marks: { approach: {
      ...motionMark(), last_blend: { ...motionMark().last_blend, reason: { code: 'too_fast', node_instance_id: null } } } } }))
      .toThrow(/last_blend\.reason\.code/);
    const withLast = (last_blend: unknown) => ({ ...runStatus(), motion_marks: { approach: { ...motionMark(), last_blend } } });
    const joinedResult = { joined: true, reason: null, prepared: true, misses: 2, error_reason: null, error: null };
    expect(parseProgramRunStatus(withLast(joinedResult)).motionMarks.approach?.lastBlend)
      .toEqual({ joined: true, reason: null, prepared: true, misses: 2, errorReason: null, error: null });
    // The joined path's typed refusal whole, with the failing check's numbers.
    const joinError = { code: 'planning_failed', reason: 'native_moving_connector_unqualified',
      producer: 'candidate_worker', details: { join_failure: 'limit', join_part: 'approach',
        join_check: 'tcp_linear_speed', join_measured: 0.29, join_allowed: 0.196 } };
    expect(parseProgramRunStatus(withLast({ ...motionMark().last_blend, error: joinError }))
      .motionMarks.approach?.lastBlend?.error).toMatchObject({ code: 'planning_failed',
      details: { join_part: 'approach', join_measured: 0.29 } });
    expect(() => parseProgramRunStatus(withLast({ ...joinedResult, error: joinError })))
      .toThrow(/last_blend\.error/);
    const { error: _noError, ...withoutError } = motionMark().last_blend;
    expect(() => parseProgramRunStatus(withLast(withoutError))).toThrow(/last_blend/);
    expect(() => parseProgramRunStatus(withLast({ ...joinedResult, error_reason: 'confirm_value_changed' })))
      .toThrow(/last_blend\.error_reason/);
    const { error_reason: _omitted, ...withoutRefusal } = motionMark().last_blend;
    expect(() => parseProgramRunStatus(withLast(withoutRefusal))).toThrow(/last_blend/);
    expect(() => parseProgramRunStatus(withLast({ ...joinedResult, reason: { code: 'send_refused', node_instance_id: null } })))
      .toThrow(/last_blend\.reason/);
    expect(() => parseProgramRunStatus(withLast({ ...motionMark().last_blend, misses: 0 }))).toThrow(/misses/);
    expect(() => parseProgramRunStatus(withLast({ ...joinedResult, misses: -1 }))).toThrow(/misses/);
    expect(() => parseProgramRunStatus(withLast({ ...joinedResult, extra: 1 }))).toThrow(/last_blend/);
    expect(() => parseProgramRunStatus(withLast({ joined: true, reason: null, prepared: true, error_reason: null, error: null })))
      .toThrow(/last_blend/);
    const sendRefused = { ...motionMark().last_blend, reason: { code: 'send_refused', node_instance_id: 'gap' } };
    expect(parseProgramRunStatus(withLast(sendRefused)).motionMarks.approach?.lastBlend?.reason)
      .toEqual({ code: 'send_refused', nodeInstanceId: 'gap' });
  });

  it('carries the Stop that froze a halted run, kinds kept as text', () => {
    expect(parseProgramRunStatus(runStatus()).halt).toBeNull();
    expect(parseProgramRunStatus({ ...runStatus('halted'), halt: {
      kind: 'halt', source_label: 'manager.carried_object_lost',
    } }).halt).toEqual({ kind: 'halt', sourceLabel: 'manager.carried_object_lost' });
    // An unknown kind is accepted as text (it maps to no cause line).
    expect(parseProgramRunStatus({ ...runStatus('halted'), halt: {
      kind: 'some_future_kind', source_label: null,
    } }).halt).toEqual({ kind: 'some_future_kind', sourceLabel: null });
    for (const halt of [
      { kind: 'halt' }, { kind: '', source_label: null },
      { kind: 'halt', source_label: null, event_id: 3 }, 'halt',
    ]) {
      expect(() => parseProgramRunStatus({ ...runStatus('halted'), halt })).toThrow(/halt/);
    }
    const missing = runStatus();
    delete missing.halt;
    expect(() => parseProgramRunStatus(missing)).toThrow();
  });

  it('carries the run end reason once the run has ended', () => {
    expect(parseProgramRunStatus(runStatus()).runEnd).toBeNull();
    expect(parseProgramRunStatus({ ...runStatus(), run_end: null }).runEnd).toBeNull();
    expect(parseProgramRunStatus({ ...runStatus(), run_end: {
      end_reason: 'stopped', details: { stopped_by: 'rule', rule_id: 'door' },
    } }).runEnd).toEqual({ end_reason: 'stopped', details: { stopped_by: 'rule', rule_id: 'door' } });
    expect(parseProgramRunStatus({ ...runStatus(), run_end: {
      end_reason: 'cell_fault',
      details: { component_id: 'lite6_robot', error: { code: 'fault_protective_stop', details: {}, producer: 'execution_host' } },
    } }).runEnd).toEqual({ end_reason: 'cell_fault',
      details: { component_id: 'lite6_robot', error: { code: 'fault_protective_stop', details: {}, producer: 'execution_host' } } });
    expect(() => parseProgramRunStatus({ ...runStatus(), run_end: { end_reason: 'aborted', details: {} } }))
      .toThrow(/end_reason/);
  });

  it('carries a run failure as its typed error whole', () => {
    const error = {
      code: 'owner_request_failed',
      reason: 'frame_unresolved',
      details: { reference_type: 'component_frame', reference_id: 'tool0', nested: { retryable: false } },
      producer: 'scene',
      cause: { code: 'frame_missing', producer: 'scene' },
      external_text: { text: 'outside', cut: false },
    };
    const status = parseProgramRunStatus(failedRunStatus(error));

    expect(status.error).toEqual({
      code: 'owner_request_failed',
      reason: 'frame_unresolved',
      details: error.details,
      producer: 'scene',
      cause: error.cause,
      external_text: error.external_text,
    });
    expect(status.reasonCode).toBeNull();
    expect(status.origin).toEqual({ kind: 'owner', nodeInstanceId: 'move', ownerApi: 'scene.frames' });
    expect(parseProgramRunStatus(failedRunStatus({
      code: 'owner_request_failed', details: {}, producer: 'scene',
    }, null)).error).toEqual({ code: 'owner_request_failed', details: {}, producer: 'scene' });
    const idle = parseProgramRunStatus(runStatus());
    expect(idle.error).toBeNull();
    expect(idle.reasonCode).toBeNull();
    // A hold's outcome code alone: no error.
    const stopped = { ...runStatus('stopped'), reason_code: 'operator_stop' };
    expect(parseProgramRunStatus(stopped)).toMatchObject({ error: null, reasonCode: 'operator_stop', origin: null });
  });

  it('refuses a run error outside its typed shape', () => {
    const typed = { code: 'owner_request_failed', details: {}, producer: 'scene' };
    expect(() => parseProgramRunStatus(failedRunStatus({ code: typed.code, details: {} }))).toThrow(/programRun\.error must be an object/);
    expect(() => parseProgramRunStatus(failedRunStatus({ ...typed, producer: '' }))).toThrow(/error\.producer/);
    expect(() => parseProgramRunStatus(failedRunStatus({ ...typed, details: [] }))).toThrow(/error\.details must be an object/);
    expect(() => parseProgramRunStatus({ ...failedRunStatus(typed), reason_code: 'owner_request_failed' }))
      .toThrow(/null when the run has an error/);
    expect(() => parseProgramRunStatus({ ...runStatus(), message: '' })).toThrow(/programRun must be an object/);
    expect(() => parseProgramRunStatus({ ...runStatus(), details: null })).toThrow(/programRun must be an object/);
    expect(() => parseProgramRunStatus({
      ...runStatus(),
      origin: { kind: 'program_runner', node_instance_id: null, owner_api: null },
    })).toThrow(/null when the run names no reason/);
  });

  it('accepts a recovery offer without details or origin', () => {
    expect(offerReason(null, null)).toEqual({
      code: 'node_input_unavailable',
      details: null,
      origin: null,
    });
  });

  it('carries the offer details as the typed ErrorDetails whole', () => {
    const details = { sequence_id: 'pick-sequence-1', reference_type: 'signal', reference: {
      component_id: 'robot', signal_name: 'é'.repeat(256),
    } };
    expect(offerReason(details)?.details).toEqual(details);
    expect(() => offerReason([])).toThrow(/JSON object/);
    expect(() => offerReason('x')).toThrow(/JSON object/);
  });

  it('refuses failure origins outside their kinds', () => {
    const origin = (value: unknown) => offerReason(null, value)?.origin;
    expect(origin({ kind: 'program_runner', node_instance_id: null, owner_api: null }))
      .toEqual({ kind: 'program_runner', nodeInstanceId: null, ownerApi: null });
    expect(origin({ kind: 'owner', node_instance_id: 'move', owner_api: null }))
      .toEqual({ kind: 'owner', nodeInstanceId: 'move', ownerApi: null });
    for (const invalid of [
      { kind: 'program_node', node_instance_id: null, owner_api: null },
      { kind: 'program_node', node_instance_id: 'move', owner_api: 'kernel.operation' },
      { kind: 'owner', node_instance_id: null, owner_api: 'kernel.operation' },
      { kind: 'program_runner', node_instance_id: null, owner_api: 'kernel.operation' },
      { kind: 'operator', node_instance_id: 'move', owner_api: null },
    ]) {
      expect(() => origin(invalid)).toThrow(/origin must be a program_node/);
    }
    expect(() => origin({ kind: 'owner', node_instance_id: 'move' })).toThrow(/exactly/);
    expect(() => origin({ kind: 'owner', node_instance_id: '', owner_api: null }))
      .toThrow(/nonempty identity/);
    expect(() => origin({ kind: 'owner', node_instance_id: 'm'.repeat(257), owner_api: null }))
      .toThrow(/at most 256 bytes/);
  });

  it('parses one recovery offer per active failure hold, with Continue', () => {
    const offer = (node: string, offerId: string) => ({
      ...recoveryOffer(),
      offer_id: offerId,
      node_instance_id: node,
      node_attempt_id: 1,
      actions: [{
        action_id: 'retry_motion_from_current_state',
        requires_confirmation: false,
        performs_backend_reset: false,
        enabled: true,
        disabled_reason_code: null,
      }, {
        action_id: 'continue_with_failure',
        requires_confirmation: true,
        performs_backend_reset: false,
        enabled: true,
        disabled_reason_code: null,
      }],
    });
    const hold = (node: string, offerId: string, groups: string[], scope = 'all') => ({
      motion_group_ids: groups,
      intervention_stop_scope: scope,
      offer: offer(node, offerId),
    });
    const parsed = parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offers: [
        hold('left.move', digestA, ['left']),
        hold('right.move', digestB, ['right'], 'own_groups'),
      ],
    });
    expect(parsed.recoveryHolds.map((row) => [
      row.motionGroupIds, row.interventionStopScope, row.offer.nodeInstanceId, row.offer.offerId,
    ])).toEqual([
      [['left'], 'all', 'left.move', digestA],
      [['right'], 'own_groups', 'right.move', digestB],
    ]);
    expect(parsed.recoveryHolds[0].offer.actions[1]).toEqual({
      actionId: 'continue_with_failure',
      requiresConfirmation: true,
      performsBackendReset: false,
      enabled: true,
      disabledReasonCode: null,
    });
    expect(parseProgramRuntimeControlProjection(runtimeControlsProjection()).recoveryHolds)
      .toEqual([]);

    const refuses = (holds: unknown) => () => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(), recovery_offers: holds,
    });
    const projection = runtimeControlsProjection();
    delete projection.recovery_offers;
    expect(() => parseProgramRuntimeControlProjection(projection)).toThrow(/exactly/);
    expect(refuses(null)).toThrow(/recovery_offers/);
    expect(refuses([{ ...hold('a', digestA, ['left']), extra: 1 }])).toThrow(/exactly/);
    expect(refuses([hold('a', digestA, [])])).toThrow(/motion_group_ids/);
    expect(refuses([hold('a', digestA, ['left', 'left'])])).toThrow(/motion_group_ids/);
    expect(refuses([hold('a', digestA, [''])])).toThrow(/motion_group_ids/);
    expect(refuses([hold('a', digestA, ['left'], 'some')])).toThrow(/intervention_stop_scope/);
    expect(refuses([hold('a', digestA, ['left']), hold('b', digestA, ['right'])]))
      .toThrow(/one offer per held node/);
    expect(refuses([hold('a', digestA, ['left']), hold('a', digestB, ['right'])]))
      .toThrow(/one offer per held node/);
    expect(refuses([{ ...hold('a', digestA, ['left']),
      offer: { ...offer('a', digestA), program_run_id: 2 } }]))
      .toThrow(/one exact Program-run identity/);
    expect(refuses([{ ...hold('a', digestA, ['left']),
      offer: { ...offer('a', digestA), actions: [{ ...offer('a', digestA).actions[1], action_id: 'continue' }] } }]))
      .toThrow(/supported recovery action/);
  });

  it('preserves the captured recovery-offer own-group intervention scope', () => {
    const scope = 'own_groups';
    const offer = {
      ...recoveryOffer(),
      policy: { allow_intervention: true, max_retries: 0, intervention_stop_scope: scope },
    };
    const parsed = parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: offer,
      recovery_offers: [{
        motion_group_ids: ['robot'], intervention_stop_scope: scope, offer,
      }],
    });
    const expected = { allowIntervention: true, maxRetries: 0, interventionStopScope: scope };
    expect(parsed.recoveryOffer?.policy).toEqual(expected);
    expect(parsed.recoveryHolds[0].offer.policy).toEqual(expected);
  });

  it.each([null, true, 1, [], {}, 'all', 'groups', undefined])(
    'rejects malformed recovery-offer intervention scope %j',
    (scope) => {
      expect(() => parseProgramRuntimeControlProjection({
        ...runtimeControlsProjection(),
        recovery_offer: {
          ...recoveryOffer(),
          policy: { allow_intervention: true, max_retries: 0, intervention_stop_scope: scope },
        },
      })).toThrow(/intervention_stop_scope/);
    },
  );

  it('carries the held failure details and origin on the recovery offer', () => {
    const offer = parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: recoveryOffer(),
    }).recoveryOffer;

    expect(offer?.reason).toEqual({
      code: 'node_input_unavailable',
      details: {
        input_problem: 'missing',
        path: 'duration_s',
        source_kind: 'blackboard_key',
        source_reference: 'delay',
      },
      origin: { kind: 'program_node', nodeInstanceId: 'move', ownerApi: null },
    });
    // v7 carries no `message`; `reason` is optional and a non-empty token.
    expect(() => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: { ...recoveryOffer(), message: 'text' },
    })).toThrow();
    expect(() => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: { ...recoveryOffer(), reason: '' },
    })).toThrow(/reason/);
    expect(parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: { ...recoveryOffer(), reason: 'input_missing' },
    }).recoveryOffer?.reason.reason).toBe('input_missing');
    expect(() => parseProgramRuntimeControlProjection({
      ...runtimeControlsProjection(),
      recovery_offer: { ...recoveryOffer(), schema_version: 'manyforge.cycle_recovery_offer.v5' },
    })).toThrow(/cycle_recovery_offer.v7/);
    // Omitted stop scope stays omitted: zero is Unlimited and the used count
    // may exceed the finite configured range.
    expect(offer?.policy).toEqual({ allowIntervention: true, maxRetries: 0 });
    expect(offer?.retriesUsed).toBe(300);
    for (const policy of [
      {},
      { allow_intervention: true, max_retries: 256 },
      { allow_intervention: true, max_retries: 1, intervention_delegate: 'forbidden' },
      { allow_intervention: true, max_retries: 1, intervention_stop_scope: 'own_groups', extra: true },
    ]) {
      expect(() => parseProgramRuntimeControlProjection({
        ...runtimeControlsProjection(),
        recovery_offer: { ...recoveryOffer(), policy },
      })).toThrow();
    }
  });

  it('exposes a Composer ErrorDTO as a structured error without an origin', () => {
    expect(parseApiErrorDto({
      detail: {
        code: 'activation_preparation_failed',
        message: 'candidate could not be prepared',
        details: { preparer_detail: 'bad frame', attempt: 2, nested: { a: 1 } },
      },
    })).toEqual({
      code: 'activation_preparation_failed',
      message: 'candidate could not be prepared',
      details: { preparer_detail: 'bad frame', attempt: 2 },
      origin: null,
    });
    expect(parseApiErrorDto({ detail: { code: 'authoring_not_ready' } })).toEqual({
      code: 'authoring_not_ready', message: '', details: null, origin: null,
    });
    expect(parseApiErrorDto({ detail: 'upstream failed' })).toBeNull();
    expect(parseApiErrorDto({ detail: { message: 'no code' } })).toBeNull();
    expect(parseApiErrorDto(null)).toBeNull();
  });

  it('accepts a node held until Run and refuses unknown node statuses', () => {
    const held = runStatus();
    held.node_statuses = { root: 'running', move: 'held' };
    expect(parseProgramRunStatus(held).nodeStatuses.move).toBe('held');
    // OD-447: a node a Stop is ending.
    const stopping = runStatus();
    stopping.node_statuses = { root: 'running', move: 'stopping' };
    expect(parseProgramRunStatus(stopping).nodeStatuses.move).toBe('stopping');
    const unknown = runStatus();
    unknown.node_statuses = { root: 'paused' };
    expect(() => parseProgramRunStatus(unknown)).toThrow(/supported presentation status/);
  });

  it('accepts exact runtime controls when no recovery action is offered', () => {
    const projection = parseProgramRuntimeControlProjection(
      runtimeControlsProjection(),
    );

    expect(projection.recoveryOffer).toBeNull();
    expect(projection.programRunId).toBe(1);
  });

  it.each([true, false])('retains the owner\'s motion-held fact unchanged when %s', (motionHeld) => {
    const input = runtimeControlsProjection();
    (input.execution_selections as Record<string, unknown>).motion_held = motionHeld;
    expect(parseProgramRuntimeControlProjection(input).executionSelections.motionHeld).toBe(motionHeld);
  });

  it('requires the owner\'s boolean motion-held fact', () => {
    for (const value of [undefined, null, 'true', 0, 1]) {
      const invalid = runtimeControlsProjection();
      const selections = invalid.execution_selections as Record<string, unknown>;
      if (value === undefined) delete selections.motion_held;
      else selections.motion_held = value;
      expect(() => parseProgramRuntimeControlProjection(invalid)).toThrow();
    }
  });

  it('carries each selection\'s exact reserved resources, sorted and unique', () => {
    const projection = parseProgramRuntimeControlProjection(runtimeControlsProjection());
    expect(projection.executionSelections.groups[0].resourceIds)
      .toEqual(['robot.joint_1', 'robot.joint_2']);
    for (const resourceIds of [['robot.joint_2', 'robot.joint_1'], ['robot.joint_1', 'robot.joint_1'], ['']]) {
      const input = runtimeControlsProjection();
      const selections = input.execution_selections as { groups: Record<string, unknown>[] };
      selections.groups[0].resource_ids = resourceIds;
      expect(() => parseProgramRuntimeControlProjection(input)).toThrow(/sorted unique resource IDs/);
    }
  });

  it('accepts one Run/Resume eligibility for ready, held and mixed groups', () => {
    const withGroup = (patch: Record<string, unknown>) => {
      const input = runtimeControlsProjection();
      const selections = input.execution_selections as { groups: Record<string, unknown>[] };
      selections.groups[0] = { ...selections.groups[0], ...patch };
      return input;
    };
    const releasable = {
      stop_allowed: false,
      start_allowed: true, start_unavailable_reason: null,
      resume_allowed: true, resume_unavailable_reason: null,
    };
    // After Execute: never-started work waits for Run (the live shape that
    // the old Run-only-when-ready / Resume-only-when-held rule rejected).
    for (const [state, held] of [['ready', 0], ['held', 1]] as const) {
      const parsed = parseProgramRuntimeControlProjection(
        withGroup({ ...releasable, state, held_node_count: held }),
      );
      expect(parsed.executionSelections.groups[0]).toMatchObject({
        state, startAllowed: true, resumeAllowed: true,
      });
    }
    const mixed = runtimeControlsProjection();
    (mixed.execution_selections as { groups: Record<string, unknown>[] }).groups[0] = {
      ...(mixed.execution_selections as { groups: Record<string, unknown>[] }).groups[0],
      ...releasable, state: 'mixed', node_count: 2, held_node_count: 1,
    };
    expect(parseProgramRuntimeControlProjection(mixed).executionSelections.groups[0].state)
      .toBe('mixed');
    // Stop preserves never-started Ready nodes alongside Stopped nodes.
    expect(parseProgramRuntimeControlProjection(withGroup({
      ...releasable, state: 'mixed', node_count: 8, held_node_count: 8,
    })).executionSelections.groups[0].heldNodeCount).toBe(8);
    for (const held of [0, 9]) {
      expect(() => parseProgramRuntimeControlProjection(withGroup({
        ...releasable, state: 'mixed', node_count: 8, held_node_count: held,
      }))).toThrow(/coherent bounded selection status and eligibility/);
    }

    // Run and Resume can never disagree, and nothing releases running work.
    expect(() => parseProgramRuntimeControlProjection(withGroup({
      ...releasable, state: 'ready',
      resume_allowed: false, resume_unavailable_reason: 'selection_not_held',
    }))).toThrow(/coherent bounded selection status and eligibility/);
    expect(() => parseProgramRuntimeControlProjection(withGroup({
      ...releasable, state: 'running',
    }))).toThrow(/coherent bounded selection status and eligibility/);
  });

  it('accepts a bounded recent control trace after many events and rejects gaps', () => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.runtime_control_revision = 10_001;
    controls.audit = Array.from({ length: 256 }, (_, index) => ({
      event_revision: 9_745 + index, kind: 'runtime_blackboard_written', value: index,
    }));
    const parsed = parseProgramRuntimeControlProjection(input).runtimeControls;
    expect(parsed.runtimeControlRevision).toBe(10_001);
    expect(parsed.audit[0].eventRevision).toBe(9_745);
    for (const length of [0, 255, 257]) {
      controls.audit = Array.from({ length }, (_, index) => ({
        event_revision: 10_001 - length + index, kind: 'event',
      }));
      expect(() => parseProgramRuntimeControlProjection(input)).toThrow();
    }
    controls.audit = Array.from({ length: 256 }, (_, index) => ({
      event_revision: 9_744 + index, kind: 'event',
    }));
    expect(() => parseProgramRuntimeControlProjection(input)).toThrow();
    controls.schema_version = 'manyforge.program_runtime_controls.v2';
    expect(() => parseProgramRuntimeControlProjection(input)).toThrow();
  });

  const motionFailed = {
    event_revision: 1, kind: 'program_motion_failed', node_instance_id: 'pick_part.plan',
    node_attempt_id: 8, scene_resource_id: 'bin_perception.part.1.8',
    error: { code: 'ik_failed', producer: 'planner', reason: 'native_ik_no_solution',
      details: { link: 'jaw' }, cause: { code: 'joint_limit', producer: 'kernel' } },
    retry_number: 1, retry_limit: 3,
  };

  it('parses rejected motion and grasp poses, rejecting malformed joint tables', () => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.runtime_control_revision = 2;
    const parse = (pose: unknown) => {
      controls.audit = [{ ...motionFailed, rejected_pose: pose }];
      return parseProgramRuntimeControlProjection(input).runtimeControls.audit[0].facts;
    };
    const joints = { joint_names: ['arm_j1', 'arm_j2'], positions_rad: [0.2, -0.5] };
    const pose = { component_id: 'arm', joints };
    expect(parse(pose)).toMatchObject({ rejectedPose: { componentId: 'arm',
      joints: { jointNames: joints.joint_names, positionsRad: joints.positions_rad } } });
    expect(parse({ ...pose, stage: 'approach', candidate_index: 0 }))
      .toMatchObject({ rejectedPose: { stage: 'approach', candidateIndex: 0 } });
    expect(() => parse(null)).toThrow(/rejected_pose/);
    expect(() => parse({ ...pose, candidate_index: -1 })).toThrow(/candidate_index/);
    expect(() => parse({ ...pose, joints: { ...joints, positions_rad: [0.2] } })).toThrow(/joints/);
    expect(() => parse({ ...pose, joints: { ...joints, joint_names: ['j1', 'j1'] } })).toThrow(/joints/);
  });

  it('parses the complete failed attempt, with or without a resource and retry', () => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.runtime_control_revision = 3;
    controls.audit = [
      motionFailed,
      { ...motionFailed, event_revision: 2, node_attempt_id: 9, scene_resource_id: null,
        retry_number: null, retry_limit: null },
    ];
    expect(parseProgramRuntimeControlProjection(input).runtimeControls.audit).toEqual([
      { eventRevision: 1, kind: 'program_motion_failed', facts: {
        nodeInstanceId: 'pick_part.plan', nodeAttemptId: 8, sceneResourceId: 'bin_perception.part.1.8',
        error: motionFailed.error, retryNumber: 1, retryLimit: 3,
      } },
      { eventRevision: 2, kind: 'program_motion_failed', facts: {
        nodeInstanceId: 'pick_part.plan', nodeAttemptId: 9, sceneResourceId: null,
        error: motionFailed.error, retryNumber: null, retryLimit: null,
      } },
    ]);
  });

  it('accepts the io wait source transitions the Runner records as audit events', () => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.runtime_control_revision = 3;
    controls.audit = [
      { event_revision: 1, kind: 'program_node_io_source_unavailable',
        node_instance_id: 'wait_part', node_attempt_id: 'attempt.1', quality: 'stale' },
      { event_revision: 2, kind: 'program_node_io_source_available',
        node_instance_id: 'wait_part', node_attempt_id: 'attempt.1', quality: 'fresh' },
    ];
    expect(parseProgramRuntimeControlProjection(input).runtimeControls.audit).toEqual([
      { eventRevision: 1, kind: 'program_node_io_source_unavailable',
        facts: { node_instance_id: 'wait_part', node_attempt_id: 'attempt.1', quality: 'stale' } },
      { eventRevision: 2, kind: 'program_node_io_source_available',
        facts: { node_instance_id: 'wait_part', node_attempt_id: 'attempt.1', quality: 'fresh' } },
    ]);
  });

  it.each([
    { node_instance_id: '' }, { node_attempt_id: 0 }, { node_attempt_id: 2.5 },
    { scene_resource_id: '' }, { scene_resource_id: undefined },
    { error: null }, { error: { code: 'ik_failed' } }, { retry_number: null }, { retry_limit: null },
    { retry_number: 0 }, { retry_number: 4 }, { retry_number: 1.5 }, { retry_limit: '3' },
  ])('refuses malformed motion failures %j', (patch) => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.runtime_control_revision = 2;
    controls.audit = [{ ...motionFailed, ...patch }];
    expect(() => parseProgramRuntimeControlProjection(input)).toThrow();
  });

  it('parses a takeover fallback audit event into typed facts, with or without its cause', () => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.runtime_control_revision = 4;
    const fallback = {
      event_revision: 1, kind: 'program_node_takeover_fallback', node_instance_id: 'move',
      incumbent_operation_id: 3, path: 'spring_back_hold',
      code: 'takeover_preparation_late', message: 'late', preparation_ms: 40.5, budget_ms: 30,
      planning_cap_ms: 24,
    };
    controls.audit = [
      fallback,
      { ...fallback, event_revision: 2, path: 'ordinary_containment', code: null, message: null },
      { ...fallback, event_revision: 3, failure_stage: 'spring_back_planning' },
    ];
    expect(parseProgramRuntimeControlProjection(input).runtimeControls.audit).toEqual([
      {
        eventRevision: 1,
        kind: 'program_node_takeover_fallback',
        facts: {
          nodeInstanceId: 'move', incumbentOperationId: 3, path: 'spring_back_hold',
          code: 'takeover_preparation_late', message: 'late', failureStage: null,
          preparationMs: 40.5, budgetMs: 30, planningCapMs: 24,
        },
      },
      {
        eventRevision: 2,
        kind: 'program_node_takeover_fallback',
        facts: {
          nodeInstanceId: 'move', incumbentOperationId: 3, path: 'ordinary_containment',
          code: null, message: null, failureStage: null, preparationMs: 40.5, budgetMs: 30,
          planningCapMs: 24,
        },
      },
      {
        eventRevision: 3,
        kind: 'program_node_takeover_fallback',
        facts: {
          nodeInstanceId: 'move', incumbentOperationId: 3, path: 'spring_back_hold',
          code: 'takeover_preparation_late', message: 'late', failureStage: 'spring_back_planning',
          preparationMs: 40.5, budgetMs: 30, planningCapMs: 24,
        },
      },
    ]);
  });

  it('refuses a malformed takeover fallback audit event', () => {
    const valid = {
      event_revision: 1, kind: 'program_node_takeover_fallback', node_instance_id: 'move',
      incumbent_operation_id: 3, path: 'spring_back_hold',
      code: null, message: null, preparation_ms: 40.5, budget_ms: 30, planning_cap_ms: 24,
    };
    const refuses = (patch: Record<string, unknown>) => {
      const input = runtimeControlsProjection();
      const controls = input.runtime_controls as Record<string, unknown>;
      controls.runtime_control_revision = 2;
      controls.audit = [{ ...valid, ...patch }];
      return () => parseProgramRuntimeControlProjection(input);
    };
    expect(refuses({})).not.toThrow();
    expect(refuses({ node_instance_id: undefined })).toThrow(/node_instance_id/);
    expect(refuses({ incumbent_operation_id: '' })).toThrow(/incumbent_operation_id/);
    expect(refuses({ incumbent_operation_id: 'op.1' })).toThrow(/incumbent_operation_id/);
    expect(refuses({ path: 'moving_replacement' })).toThrow(/path/);
    expect(refuses({ path: undefined })).toThrow(/path/);
    expect(refuses({ code: undefined })).toThrow(/code/);
    expect(refuses({ code: 'late' })).toThrow(/both code and message, or neither/);
    expect(refuses({ message: 'late' })).toThrow(/both code and message, or neither/);
    expect(refuses({ preparation_ms: undefined })).toThrow(/preparation_ms/);
    expect(refuses({ preparation_ms: -1 })).toThrow(/preparation_ms/);
    expect(refuses({ budget_ms: 0 })).toThrow(/budget_ms/);
    expect(refuses({ budget_ms: '30' })).toThrow(/budget_ms/);
    expect(refuses({ planning_cap_ms: undefined })).toThrow(/planning_cap_ms/);
    expect(refuses({ planning_cap_ms: -1 })).toThrow(/planning_cap_ms/);
    expect(refuses({ failure_stage: '' })).toThrow(/failure_stage/);
    expect(refuses({ failure_stage: 3 })).toThrow(/failure_stage/);
  });

  it('keeps retry counts an exact wire key and refuses removed override state', () => {
    const input = runtimeControlsProjection();
    const controls = input.runtime_controls as Record<string, unknown>;
    controls.retry_counts = { move: 300 };
    expect(parseProgramRuntimeControlProjection(input).runtimeControls)
      .not.toHaveProperty('retryCounts');
    delete controls.retry_counts;
    expect(() => parseProgramRuntimeControlProjection(input)).toThrow(/exactly/);
    controls.retry_counts = {};
    controls.overrides = [];
    expect(() => parseProgramRuntimeControlProjection(input)).toThrow(/exactly/);
    delete controls.overrides;
    expect(() => parseProgramRuntimeControlProjection({
      ...input,
      observation_override_candidate: null,
    })).toThrow(/exactly/);
  });

  it('parses one coherent cycle, run, and runtime-control observation', () => {
    const input = {
      cycle_generation: 8,
      state: 'running',
      program_run_id: 1,
      cycle_claim_generation: 2,
      terminal_or_settlement_reference: null,
      execution_control_revision: 4,
      causal_request_key: null,
      current_command_kind: null,
      runner_commands: { in_progress: null, ended: [] }, failure_releases: [],
      failure: null,
      reset_phase: null, reset_options: null,
      reset_robot_position: { available: false, reason: 'unsupported' },
      allowed_commands: [],
      run_revision: 3,
      node_status_revision: 2,
      runtime_control_revision: 1,
      recovery_offer: null,
      run: runStatus(),
      runtime_controls: runtimeControlsProjection(),
    };
    const cycle = parseProgramCycleStatus(input);

    // OD-144 / OD-214: the runner command in progress and the last ended ones.
    expect(cycle.runnerCommands).toEqual({ inProgress: null, ended: [] });
    const inProgress = {
      kind: 'resume_motion', request_key: 'a'.repeat(32), step: 'admitting',
      accepted_at_ns: '1763112345678901234', end: null,
    };
    expect(parseProgramCycleStatus({ ...input, runner_commands: { in_progress: inProgress, ended: [] } })
      .runnerCommands.inProgress).toMatchObject({ kind: 'resume_motion', step: 'admitting', end: null });
    const withoutCommands: Record<string, unknown> = { ...input };
    delete withoutCommands.runner_commands;
    expect(() => parseProgramCycleStatus(withoutCommands)).toThrow();
    for (const value of [null, '', 1, {}, { in_progress: null }]) {
      expect(() => parseProgramCycleStatus({ ...input, runner_commands: value })).toThrow();
    }
    // OD-457: the failure holds operator commands released; a Reset names no node.
    expect(cycle.failureReleases).toEqual([]);
    const released = { program_run_id: 1, node_instance_id: 'move', node_attempt_id: 2, request_key: 'b'.repeat(32) };
    const reset = { ...released, node_instance_id: null, node_attempt_id: null };
    expect(parseProgramCycleStatus({ ...input, failure_releases: [released, reset] }).failureReleases).toEqual([
      { programRunId: 1, nodeInstanceId: 'move', nodeAttemptId: 2, requestKey: 'b'.repeat(32) },
      { programRunId: 1, nodeInstanceId: null, nodeAttemptId: null, requestKey: 'b'.repeat(32) },
    ]);
    for (const value of [null, [{ ...released, node_attempt_id: null }], Array(9).fill(released)]) {
      expect(() => parseProgramCycleStatus({ ...input, failure_releases: value })).toThrow();
    }
    // The removed member is refused.
    expect(() => parseProgramCycleStatus({ ...input, command_in_progress: null })).toThrow();
    expect(cycle.resetRobotPosition).toEqual({ available: false, reason: 'unsupported' });
    expect(parseProgramCycleStatus({ ...input,
      reset_robot_position: { available: true, reason: null },
    }).resetRobotPosition).toEqual({ available: true, reason: null });
    for (const capability of [undefined, null, {}, { available: true, reason: 'unsupported' },
      { available: false, reason: null }, { available: false, reason: '' },
      { available: 1, reason: null }, { available: true, reason: null, extra: false }]) {
      expect(() => parseProgramCycleStatus({ ...input, reset_robot_position: capability })).toThrow();
    }
    expect(cycle.run?.runRevision).toBe(3);
    expect(cycle.runtimeControls?.runtimeControls.runtimeControlRevision).toBe(1);
    expect(() => parseProgramCycleStatus({
      ...input,
      run_revision: 4,
    })).toThrow(/exact advertised run projection/);
    expect(() => parseProgramCycleStatus({
      ...input,
      causal_request_key: 'request.start.1',
    })).toThrow(/32 lowercase hex/);
    expect(parseProgramCycleStatus({
      ...input,
      causal_request_key: '00000000000000040000000000000076',
    }).causalRequestKey).toBe('00000000000000040000000000000076');
    // Headless's cycle-status route adds the display of the key (1.16.2).
    expect(parseProgramCycleStatus({
      ...input,
      causal_request_key: '00000000000000040000000000000076',
      causal_display: '3f9a/s4.118',
    }).causalDisplay).toBe('3f9a/s4.118');
    expect(parseProgramCycleStatus(input).causalDisplay).toBeNull();
  });

  it('strictly retains selected no-run Reset progress', () => {
    const input = {
      cycle_generation: 3,
      state: 'resetting', program_run_id: null, cycle_claim_generation: null,
      terminal_or_settlement_reference: null, run_revision: null,
      node_status_revision: null, runtime_control_revision: null,
      execution_control_revision: 4,
      causal_request_key: null,
      current_command_kind: 'program_reset', runner_commands: { in_progress: null, ended: [] }, failure_releases: [], failure: null,
      reset_phase: 'restoring_scene',
      reset_robot_position: { available: false, reason: 'unsupported' },
      reset_options: { reload_initial_scene: true, reset_robot_position: true, reset_stored_values: false },
      allowed_commands: [], recovery_offer: null, run: null, runtime_controls: null,
    };
    for (const phase of ['restoring_scene', 'restoring_position', 'releasing']) {
      expect(parseProgramCycleStatus({ ...input, reset_phase: phase }).resetOptions)
        .toEqual({ reloadInitialScene: true, resetRobotPosition: true, resetStoredValues: false });
    }
    // Control state v5 has no cycle state `recovery_required` (OD-411 R2).
    expect(() => parseProgramCycleStatus({
      ...input, state: 'recovery_required', reset_phase: 'restoring_position',
      failure: { failed_phase: 'restoring_position', code: 'position_failed' },
    })).toThrow(/supported Program cycle state/);
    expect(parseProgramCycleStatus({ ...input, reset_options: {
      reload_initial_scene: false, reset_robot_position: true, reset_stored_values: true,
    }, reset_phase: 'restoring_position' }).resetOptions)
      .toEqual({ reloadInitialScene: false, resetRobotPosition: true, resetStoredValues: true });
    for (const change of [
      { reset_options: undefined }, { reset_options: null },
      { reset_options: { reload_initial_scene: true } },
      { reset_options: { reload_initial_scene: true, reset_robot_position: false } },
      { reset_options: { reload_initial_scene: true, reset_robot_position: false, reset_stored_values: 1 } },
      { reset_options: { reload_initial_scene: true, reset_robot_position: 1, reset_stored_values: false } },
      { reset_options: { reload_initial_scene: true, reset_robot_position: false, reset_stored_values: false, extra: true } },
      { reset_options: { reload_initial_scene: true, reset_robot_position: false, keep_stop_fault: true } },
      // A no-run Reset needs a Scene or position effect; stored values alone never enter one.
      { reset_options: { reload_initial_scene: false, reset_robot_position: false, reset_stored_values: true } },
      { state: 'idle_after_reset' }, { current_command_kind: 'program_run' },
      { cycle_claim_generation: 2 }, { terminal_or_settlement_reference: digestA },
      { reset_phase: 'stopping' }, { reset_phase: null },
    ]) {
      expect(() => parseProgramCycleStatus({ ...input, ...change })).toThrow();
    }
    for (const phase of ['restoring_scene', 'restoring_position']) {
      const selected = phase === 'restoring_scene'
        ? { reload_initial_scene: true, reset_robot_position: false, reset_stored_values: false }
        : { reload_initial_scene: false, reset_robot_position: true, reset_stored_values: false };
      expect(parseProgramCycleStatus({ ...input, reset_phase: phase, reset_options: selected })
        .resetPhase).toBe(phase);
      const unselected = { reload_initial_scene: !selected.reload_initial_scene,
        reset_robot_position: !selected.reset_robot_position, reset_stored_values: true };
      expect(() => parseProgramCycleStatus({ ...input, reset_phase: phase,
        reset_options: unselected })).toThrow(/phase selected/);
    }
  });

  it('parses an ended Program Apply row naming its Manager Apply (OD-214)', () => {
    const row = {
      kind: 'program_apply', request_key: '1'.repeat(32), step: 'applying',
      step_source: { status: 'manager_apply', apply_id: 1, apply_generation: 1 },
      accepted_at_ns: '10', components: null,
      end: { outcome: 'succeeded', error: null, finished_at_ns: '20' },
    };
    const reply = { schema_version: 'manyforge.apply_command_reply.v1', command: row };
    expect(parseApplyCommandReply(reply).stepSource)
      .toEqual({ status: 'manager_apply', applyId: 1, applyGeneration: 1 });
    // The Manager Apply names the `applying` step only.
    expect(() => parseApplyCommandReply({ ...reply, command: { ...row, step: 'previewing' } }))
      .toThrow(/step_source/);
    // The former `{status, headless, workspace}` reply is refused.
    expect(() => parseApplyCommandReply({ status: 'accepted', headless: null, workspace: {} }))
      .toThrow(/exactly|required/);
  });
});

describe('Applied Program status parser', () => {
  const digest = `sha256:${'a'.repeat(64)}`;
  const executable = {
    deployment_revision: digest,
    executable: true,
    graph_revision: digest,
    message: null,
    non_executable: null,
    program: null,
    program_binding_id: digest,
    program_revision: digest,
    record_digest: digest,
    retained_bundle_id: digest,
    origin: { kind: 'scenario', scenario_id: 'scenario-a', source_document_digest: digest, project_path: '/projects/scenario-a.scenario' },
    schema_version: 'manyforge.applied_program_status.v2',
  };

  it('reports an executable Program with no references', () => {
    const parsed = parseAppliedProgramStatus(executable);
    expect(parsed.executable).toBe(true);
    expect(parsed.unresolvedReferences).toEqual([]);
  });

  it('distinguishes no Program from broken references and rejects mixed identities', () => {
    const absent = {
      ...executable,
      executable: false,
      program_revision: null,
      program_binding_id: null,
      message: 'No Program is selected',
    };
    expect(parseAppliedProgramStatus(absent)).toMatchObject({
      executable: false, programRevision: null, unresolvedReferences: [],
    });
    expect(() => parseAppliedProgramStatus({ ...absent, program_binding_id: digest })).toThrow();
    expect(() => parseAppliedProgramStatus({ ...absent, program_revision: digest })).toThrow();
    expect(() => parseAppliedProgramStatus({ ...absent, schema_version: 'manyforge.applied_program_status.v1' })).toThrow();
  });

  it('names the references of a preserved non-executable Program', () => {
    const parsed = parseAppliedProgramStatus({
      ...executable,
      executable: false,
      message: 'Applied Program is not executable in the active Deployment',
      program: {},
      program_binding_id: null,
      non_executable: {
        affected_execution_groups: ['grasp'],
        affected_nodes: ['close_gripper'],
        unresolved_targets: [{
          target: { component_id: 'gripper-1', command_target_id: 'jaw' },
          detail: 'component is absent',
          reason: 'component_missing',
        }],
      },
    });
    expect(parsed.executable).toBe(false);
    expect(parsed.unresolvedReferences[0].target).toEqual({ component_id: 'gripper-1', command_target_id: 'jaw' });
    expect(parsed.affectedNodes).toEqual(['close_gripper']);
    expect(() => parseAppliedProgramStatus({
      ...executable,
      executable: false,
      program_binding_id: null,
      non_executable: {
        affected_execution_groups: [], affected_nodes: [],
        unresolved_roles: [{ component_role_id: 'gripper', target_role_id: 'jaw' }],
      },
    })).toThrow(/unresolved_targets/);
    expect(() => parseAppliedProgramStatus({
      ...executable,
      executable: false,
      program_binding_id: null,
      non_executable: {
        affected_execution_groups: [], affected_nodes: [],
        unresolved_targets: [{
          target: { component_id: 'gripper-1' }, reason: 'target_missing', detail: '',
        }],
      },
    })).toThrow(/command_target_id/);
    // A binding alongside named references is contradictory.
    expect(() => parseAppliedProgramStatus({
      ...executable,
      executable: false,
      non_executable: { affected_execution_groups: [], affected_nodes: [], unresolved_targets: [] },
    })).toThrow(/binding exactly when executable/);
  });
});

describe('Deployment workspace parser', () => {
  it('requires the nullable applied order and preserves authored order', () => {
    const fixture = deploymentWorkspaceFixture();
    const applied = fixture.managerApplied as Record<string, unknown>;
    applied.activationOrder = { retainedBundleId: 'bundle.current', graphRevision: `sha256:${'a'.repeat(64)}`, componentIds: ['z', 'a'] };
    expect(parseDeploymentWorkspaceResponse(fixture).managerApplied.activationOrder?.componentIds).toEqual(['z', 'a']);
    (applied.activationOrder as Record<string, unknown>).componentIds = ['z', 'z'];
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow('unique ordered components');
    delete applied.activationOrder;
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow();
  });

  it('requires the nullable server Saved-vs-Applied comparison', () => {
    const fixture = deploymentWorkspaceFixture();
    const saved = fixture.saved as Record<string, unknown>;
    expect(parseDeploymentWorkspaceResponse(fixture).saved.differsFromApplied).toBeNull();
    saved.differsFromApplied = false;
    expect(parseDeploymentWorkspaceResponse(fixture).saved.differsFromApplied).toBe(false);
    saved.differsFromApplied = 'no';
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow();
    delete saved.differsFromApplied;
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow();
  });

  it('binds a candidate receipt to one prepared activation identity', () => {
    const digestA = `sha256:${'a'.repeat(64)}`;
    const digestB = `sha256:${'b'.repeat(64)}`;
    const preview = {
      api_version: 'manyforge.manager_command_response.v3',
      candidate_receipt: {
        schema_version: 'manyforge.manager_deployment_candidate_receipt.v3',
        deployment_revision: digestA,
        prepared_activation_id: digestB,
        candidate_retained_bundle_id: 'bundle.next',
        candidate_graph_revision: 'graph.next',
        expected_current: {
          graph_revision: 'graph.current',
          retained_bundle_id: 'bundle.current',
        },
        expected_admission_generation: 7,
        impact_digest: digestB,
        destructive_impact: true,
        receipt_digest: digestA,
      },
      converged: false,
      diff: Object.fromEntries([
        'component_attachments',
        'controllable_components',
        'control_bindings',
        'control_domains',
        'model_instances',
        'runtime_units',
      ].map((kind) => [kind, { added: [], changed: [], removed: [] }])),
      impact: {
        attachment_changed_components: [],
        collision_rules: [],
        component_delta_digest: digestA,
        components: [
          { controllable_component_id: 'arm', disposition: 'retain', replacement_reasons: [] },
          { controllable_component_id: 'gripper', disposition: 'remove', replacement_reasons: [] },
        ],
        destructive: true,
        detached_components: ['gripper-2'],
        mesh_depth_reports: [],
        program: {
          executable: false,
          non_executable: {
            affected_execution_groups: ['grasp'],
            affected_nodes: ['close_gripper'],
            api_version: 'manyforge.program-binding-outcome.v2',
            graph_revision: digestA,
            program_revision: digestB,
            retained_bundle_id: digestA,
            unresolved_targets: [{
              target: { component_id: 'gripper', command_target_id: 'jaw' },
              detail: 'component is absent',
              reason: 'component_missing',
            }],
          },
          program_revision: digestB,
        },
        shared_scene_projection_changed: false,
      },
      ok: true,
    };

    const parsed = parseManagerDeploymentCandidatePreviewResponse(preview);
    expect(parsed.candidateReceipt.prepared_activation_id).toBe(digestB);
    expect(parsed.candidateReceipt.destructive_impact).toBe(true);
    // The Manager's impact is carried verbatim, never re-derived locally.
    expect(parsed.impact.components.map((row) => row.disposition))
      .toEqual(['retain', 'remove']);
    expect(parsed.impact.program.executable).toBe(false);
    expect(parsed.impact.program.unresolvedReferences[0].reason)
      .toBe('component_missing');
    expect(parsed.impact.program.affectedExecutionGroups).toEqual(['grasp']);
    expect(parsed.impact.detachedComponents).toEqual(['gripper-2']);
    const executableWithReasons = structuredClone(preview);
    (executableWithReasons.impact.program as Record<string, unknown>)
      .executable = true;
    expect(() => parseManagerDeploymentCandidatePreviewResponse(executableWithReasons))
      .toThrow(/non-executable/);
    const stale = structuredClone(preview);
    delete (stale.candidate_receipt as Record<string, unknown>)
      .prepared_activation_id;
    expect(() => parseManagerDeploymentCandidatePreviewResponse(stale))
      .toThrow(/exactly/);
  });

  it('accepts the authored graph without embedding its compiler-issued revision', () => {
    const parsed = parseDeploymentWorkspaceResponse(deploymentWorkspaceFixture());
    expect(parsed.draft.document?.graph).not.toHaveProperty('graph_revision');
    expect(parsed.draft.graphRevision).toBe(`sha256:${'c'.repeat(64)}`);
    expect(parsed.binding?.component_bindings[0].component_id).toBe('fixture_robot');
    expect(parsed.scenarioCandidates.map((row) => row.scenarioId)).toEqual(['fixture']);
    expect(parsed.runAdmission.ready).toBe(true);
  });

  it('reads applied lanes and typed Draft readiness independently', () => {
    const fixture = deploymentWorkspaceFixture();
    (fixture.managerApplied as Record<string, unknown>).lanes = ['mock', 'isaac'];
    fixture.laneReadiness = {
      real: [{
        code: 'lane_not_ready', producer: 'composer', reason: 'lane_setting_missing',
        details: { component_id: 'bank', lane: 'real', field: 'lanes.real.device_address_ref' },
        message: 'Not ready for Real: bank has no address.',
      }],
    };
    const workspace = parseDeploymentWorkspaceResponse(fixture);
    expect(workspace.managerApplied.lanes).toEqual(['mock', 'isaac']);
    expect(workspace.laneReadiness).toEqual(fixture.laneReadiness);
    (fixture.managerApplied as Record<string, unknown>).lanes = ['mixed'];
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow(/managerApplied.lanes/);
  });

  it('accepts source-referenced Deployment intent without inventing compiled identities', () => {
    const fixture = deploymentWorkspaceFixture();
    Object.assign(fixture.draft as Record<string, unknown>, {
      document: {
        api_version: 'manyforge.deployment_intent.v4',
        components: [], attachments: [], policies: {},
        collision_rules: [{ rule_id: 'everything', clearance_m: 0.001 }],
      },
      deploymentRevision: null, graphRevision: null,
    });
    fixture.binding = null;
    fixture.scenarioCandidates = [];
    fixture.savedScenarioCandidates = [];
    fixture.saved = { path: '/workspace/deployment.yaml', deploymentRevision: null, differsFromApplied: null };
    const parsed = parseDeploymentWorkspaceResponse(fixture);
    expect(parsed.draft.document?.api_version).toBe('manyforge.deployment_intent.v4');
    expect(parsed.draft.graphRevision).toBeNull();
    expect(parsed.saved.path).toBe('/workspace/deployment.yaml');
    expect(parsed.saved.deploymentRevision).toBeNull();
    const intent = (fixture.draft as Record<string, unknown>).document as Record<string, unknown>;
    // The cell's collision rules are a required list of the intent.
    const rules = intent.collision_rules;
    for (const refused of [undefined, {}]) {
      if (refused === undefined) delete intent.collision_rules;
      else intent.collision_rules = refused;
      expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow();
    }
    intent.collision_rules = rules;
    for (const field of ['graph', 'graph_revision', 'deployment_revision', 'deployment_artifact_id', 'name', 'description']) {
      intent[field] = `sha256:${'c'.repeat(64)}`;
      expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow();
      delete intent[field];
    }
    (fixture.draft as Record<string, unknown>).graphRevision = `sha256:${'c'.repeat(64)}`;
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow('complete identities');
  });

  it('rejects mismatched or duplicate candidate identities', () => {
    const mismatched = deploymentWorkspaceFixture();
    (mismatched.scenarioCandidates as Record<string, unknown>[])[0]
      .deploymentRevision = `sha256:${'d'.repeat(64)}`;
    expect(() => parseDeploymentWorkspaceResponse(mismatched)).toThrow(
      /exact matches/,
    );

    const duplicate = deploymentWorkspaceFixture();
    (duplicate.scenarioCandidates as unknown[]).push(
      structuredClone((duplicate.scenarioCandidates as unknown[])[0]),
    );
    expect(() => parseDeploymentWorkspaceResponse(duplicate)).toThrow(
      /unique Scenario identities/,
    );
  });

  it('rejects a Binding for another exact graph', () => {
    const fixture = deploymentWorkspaceFixture();
    (fixture.binding as Record<string, unknown>).graph_revision =
      `sha256:${'d'.repeat(64)}`;
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow(
      /graph revision/,
    );
  });

  it('rejects crossed document, Run-admission, or Applied identities', () => {
    const crossedDocument = deploymentWorkspaceFixture();
    const document = (crossedDocument.draft as Record<string, unknown>)
      .document as Record<string, unknown>;
    document.deployment_revision = `sha256:${'d'.repeat(64)}`;
    expect(() => parseDeploymentWorkspaceResponse(crossedDocument)).toThrow(
      /exact compiled Deployment identity/,
    );

    const crossedAdmission = deploymentWorkspaceFixture();
    (crossedAdmission.runAdmission as Record<string, unknown>).ready = false;
    (crossedAdmission.runAdmission as Record<string, unknown>).reason = 'crossed';
    expect(() => parseDeploymentWorkspaceResponse(crossedAdmission)).toThrow(
      /exact Deployment Draft and Manager Applied comparison/,
    );

    const crossedApplied = deploymentWorkspaceFixture();
    (crossedApplied.managerApplied as Record<string, unknown>).deploymentRevision =
      `sha256:${'d'.repeat(64)}`;
    expect(() => parseDeploymentWorkspaceResponse(crossedApplied)).toThrow(
      /exact Deployment Draft and Manager Applied comparison/,
    );
  });

  it('accepts the truthful empty workspace where Run is blocked', () => {
    // Backend response with no loaded Deployment and no Manager Applied.
    const fixture = deploymentWorkspaceFixture();
    Object.assign(fixture.draft as Record<string, unknown>, {
      document: null,
      deploymentRevision: null,
      graphRevision: null,
    });
    fixture.saved = { path: null, deploymentRevision: null, differsFromApplied: null };
    fixture.managerApplied = { lanes: [], activationOrder: null, deploymentRevision: null, scenarioId: null };
    fixture.runAdmission = {
      ready: false, reason: 'Deployment Draft differs from Manager Applied',
    };
    fixture.binding = null;
    fixture.scenarioCandidates = [];
    fixture.savedScenarioCandidates = [];
    const parsed = parseDeploymentWorkspaceResponse(fixture);
    expect(parsed.runAdmission).toEqual({
      ready: false, reason: 'Deployment Draft differs from Manager Applied',
    });

    // A ready Run must still name a Manager Applied identity.
    fixture.runAdmission = { ready: true, reason: null };
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow(
      /exact Deployment Draft and Manager Applied comparison/,
    );
  });

  it('rejects a partially populated unloaded Draft identity', () => {
    const fixture = deploymentWorkspaceFixture();
    Object.assign(fixture.draft as Record<string, unknown>, {
      document: null,
      deploymentRevision: null,
      graphRevision: `sha256:${'c'.repeat(64)}`,
    });
    expect(() => parseDeploymentWorkspaceResponse(fixture)).toThrow(
      /complete identities/,
    );
  });
});

describe('parseCatalogResponse', () => {
  const catalogWire = (execution: Record<string, unknown>) => ({
    apiVersion: 'manyforge.node_catalog.v4',
    contentVersion: '1.0.0',
    catalogId: 'manyforge_builtin',
    catalogDigest: 'sha256:catalog',
    environmentDigest: 'sha256:environment',
    entries: [
      {
        id: 'sequence',
        name: 'Sequence',
        category: 'Control Flow',
        description: 'Runs children in order.',
        stability: 'stable',
        kind: 'composite',
        childrenMin: 1,
        childrenMax: 64,
        parameters: [],
        requiredCapabilities: [],
        execution,
        runners: { program_engine: 'sequence_v1' },
        tags: ['control-flow'],
        minProgramProfile: null,
        blackboard: { reads: [], writes: [] },
        ownerContext: null,
        outcomes: { success: 'all children succeeded' },
        eventFamily: null,
      },
    ],
  });
  const controlFlowExecution = {
    awaitsResult: false,
    cancellable: false,
    ownerApi: 'orchestration.control_flow',
    timing: null,
    laterMotionsDepend: null,
  };

  it('accepts the v4 compiler-product identity and entry shape', () => {
    const parsed = parseCatalogResponse(catalogWire(controlFlowExecution));

    expect(parsed.apiVersion).toBe('manyforge.node_catalog.v4');
    expect(parsed.entries[0]?.execution).toEqual(controlFlowExecution);
    expect(parsed.entries[0]?.runners).toEqual({ program_engine: 'sequence_v1' });
  });

  it('keeps the accepted node timings and why later motions depend on the kind', () => {
    const execution = {
      ...controlFlowExecution,
      awaitsResult: true,
      timing: { accepted: ['blocking', 'in_flow'], default: 'blocking' },
      laterMotionsDepend: 'tool_or_scene',
    };
    expect(parseCatalogResponse(catalogWire(execution)).entries[0]?.execution).toEqual(execution);
  });

  it.each([
    ['the old blocking key', { ...controlFlowExecution, awaitsResult: undefined, blocking: false }],
    ['a default the kind does not accept', {
      ...controlFlowExecution, timing: { accepted: ['in_flow'], default: 'blocking' },
    }],
    ['an empty accepted list', { ...controlFlowExecution, timing: { accepted: [], default: 'blocking' } }],
    ['an unknown timing', { ...controlFlowExecution, timing: { accepted: ['soon'], default: 'soon' } }],
    ['an unknown dependency', { ...controlFlowExecution, laterMotionsDepend: 'value' }],
  ])('refuses a catalog entry with %s', (_name, execution) => {
    expect(() => parseCatalogResponse(JSON.parse(JSON.stringify(catalogWire(execution))))).toThrow();
  });

  it('refuses a runner other than the Program engine', () => {
    const wire = catalogWire(controlFlowExecution);
    const entries = wire.entries.map((entry) => ({ ...entry, runners: { py_trees: 'sequence_v1' } }));
    expect(() => parseCatalogResponse({ ...wire, entries })).toThrow('catalog.entries[0].runners');
  });

  it('does not accept a historical catalog version', () => {
    expect(() => parseCatalogResponse({ apiVersion: 'v1' })).toThrow(
      'catalog.apiVersion must be the literal "manyforge.node_catalog.v4"',
    );
  });

  it('retains the shared named-coordinate schema in command, pick and place catalog fields', () => {
    const schema = { type: 'object', additionalProperties: false, required: ['kind'],
      properties: {
        kind: { type: 'string', enum: ['angular_rad', 'linear_m', 'named_preset'] },
        name: { type: 'string', enum: ['open', 'closed'] },
        value_m: { type: 'number' }, value_rad: { type: 'number' },
      },
      allOf: [['angular_rad', 'value_rad'], ['linear_m', 'value_m'], ['named_preset', 'name']]
        .flatMap(([kind, field]) => [
          { if: { required: ['kind'], properties: { kind: { const: kind } } }, then: { required: [field] } },
          { if: { not: { required: ['kind'], properties: { kind: { const: kind } } } }, then: { not: { required: [field] } } },
        ]),
    };
    const fields = [
      ['gripper.command_position', 'position'],
      ['planning.plan_pick_sequence', 'tool_position'],
      ['planning.plan_place_sequence', 'tool_position'],
    ];
    const wire = { apiVersion: 'manyforge.node_catalog.v4', contentVersion: '1.0.0',
      catalogId: 'manyforge_builtin', catalogDigest: 'sha256:catalog', environmentDigest: 'sha256:environment',
      entries: fields.map(([id, field]) => ({
        id, name: id, category: 'gripper', description: '', stability: 'stable', kind: 'leaf',
        childrenMin: 0, childrenMax: 0,
        parameters: [{ id: field, required: true, schema, schemaHash: 'sha256:coordinate-position', hasDefault: false }],
        requiredCapabilities: [], execution: { awaitsResult: true, cancellable: true, ownerApi: 'execution.kernel', timing: null, laterMotionsDepend: null },
        runners: { program_engine: id }, tags: [], minProgramProfile: null, blackboard: { reads: [], writes: [] },
        ownerContext: null, outcomes: {}, eventFamily: null,
      })),
    };
    for (const response of [wire, JSON.parse(JSON.stringify(wire))]) {
      const parsed = parseCatalogResponse(response);
      expect(parsed.entries.map((entry) => [entry.id, entry.parameters[0].id])).toEqual(fields);
      for (const entry of parsed.entries) expect(entry.parameters[0].schema).toEqual(schema);
    }
  });
});

describe('Program workspace parsers', () => {
  it.each([
    ['gripper.command_position', 'position', 'open'],
    ['gripper.command_position', 'position', 'closed'],
    ['planning.plan_pick_sequence', 'tool_position', 'open'],
    ['planning.plan_pick_sequence', 'tool_position', 'closed'],
    ['planning.plan_place_sequence', 'tool_position', 'open'],
    ['planning.plan_place_sequence', 'tool_position', 'closed'],
  ])('preserves the symbolic %s.%s preset %s in Program and authoring round trips', (nodeId, field, name) => {
    const fixture = workspaceFixture();
    const draft = fixture.draft as Record<string, unknown>;
    const program = draft.program as Record<string, unknown>;
    const authoring = draft.authoring as Record<string, unknown>;
    const tree = { node_id: nodeId, instance_id: 'gripper-step',
      parameters: { [field]: { kind: 'named_preset', name } }, children: [] };
    program.tree = tree;
    authoring.forest = [tree];
    for (const wire of [fixture, JSON.parse(JSON.stringify(fixture))]) {
      const parsed = parseProgramWorkspaceResponse(wire);
      expect(parsed.draft.program?.tree.parameters[field])
        .toEqual({ kind: 'named_preset', name });
      expect(parsed.draft.authoring?.forest[0].parameters[field])
        .toEqual({ kind: 'named_preset', name });
    }
  });

  it('accepts and retains the backend workspace identity on both response contracts', () => {
    for (const [fixture, parse] of [
      [workspaceFixture(), parseProgramWorkspaceResponse],
      [deploymentWorkspaceFixture(), parseDeploymentWorkspaceResponse],
    ] as const) {
      expect(parse(fixture).authoringWorkspace).toEqual(fixture.authoringWorkspace);
      const identity = fixture.authoringWorkspace as Record<string, unknown>;
      identity.unexpected = true;
      expect(() => parse(fixture)).toThrow();
      delete identity.unexpected;
      delete fixture.authoringWorkspace;
      expect(() => parse(fixture)).toThrow();
    }
  });

  it('rejects a workspace identity that does not describe its returned draft', () => {
    const program = workspaceFixture();
    (program.authoringWorkspace as Record<string, unknown>).programDraftRevision = 3;
    expect(() => parseProgramWorkspaceResponse(program)).toThrow('exact Program Draft identity');
    const deployment = deploymentWorkspaceFixture();
    (deployment.authoringWorkspace as Record<string, unknown>).deploymentDraftId = 'other';
    expect(() => parseDeploymentWorkspaceResponse(deployment)).toThrow('exact Deployment Draft identity');
  });

  it('preserves canonical execution membership without inventing runtime group state', () => {
    const fixture = workspaceFixture();
    const program = (fixture.draft as Record<string, unknown>).program as Record<string, unknown>;
    const authoring = (fixture.draft as Record<string, unknown>).authoring as Record<string, unknown>;
    const tree = program.tree as Record<string, unknown>;
    tree.execution_groups = ['all_grippers', 'robot_a'];
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.tree.execution_groups)
      .toEqual(['all_grippers', 'robot_a']);
    tree.execution_groups = 'all';
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.tree.execution_groups).toBe('all');
    for (const malformed of [null, 'inherit', 'robot_a', [], ['all'], ['a', 'a'], ['z', 'a'], ['UPPER']]) {
      tree.execution_groups = malformed;
      expect(() => parseProgramWorkspaceResponse(fixture)).toThrow();
    }
    delete tree.execution_groups;
    program.execution_groups = { robot_group: {} };
    authoring.execution_groups = { robot_group: {} };
    const parsed = parseProgramWorkspaceResponse(fixture);
    expect(parsed.draft.program?.execution_groups).toEqual({ robot_group: {} });
    expect(parsed.draft.authoring?.execution_groups).toEqual({ robot_group: {} });
    for (const malformed of [null, 'robot_group', [], { all: {} }, { robot_group: { execution_policy: 'independent' } }]) {
      program.execution_groups = malformed;
      authoring.execution_groups = malformed;
      expect(() => parseProgramWorkspaceResponse(fixture)).toThrow();
    }
    delete program.execution_groups;
    delete authoring.execution_groups;
    program.api_version = 'manyforge.program.v1';
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('manyforge.program.v5');
  });

  it('keeps Draft, Saved, and unavailable Applied identities distinct', () => {
    const workspace = parseProgramWorkspaceResponse(workspaceFixture());

    expect(workspace.draft.program?.tree.value_sources?.duration_s).toEqual({
      kind: 'program_parameter',
      reference: 'duration',
    });
    expect(workspace.saved.matchesDraft).toBe(false);
    expect(workspace.hasUnappliedChanges).toBeNull();
    expect(workspace.applied.unavailableReason?.code).toBe('program_apply_unavailable');
  });

  it('parses the exact Program scene and viewer authoring contracts', () => {
    const fixture = workspaceFixture();
    const program = (fixture.draft as Record<string, unknown>).program as Record<string, unknown>;
    program.scene = [{
      scene_resource_id: 'part',
      shape: { type: 'sphere', sphere_radius_m: 0.02 },
      pose: {
        frame_ref: { kind: 'cell_frame' },
        position_m: [0.4, 0, 0.2],
        orientation: { xyzw: [0, 0, 0, 1] },
      },
    }];
    program.viewer = {
      frame_gizmo_size_m: 0.1,
      scene_resource_axes_visibility: { part: true },
      object_axes_gizmo_size_m: 0.15,
    };

    const parsed = parseProgramWorkspaceResponse(fixture);
    expect(parsed.draft.program?.scene?.[0]?.shape.type).toBe('sphere');
    expect(parsed.draft.program?.viewer?.object_axes_gizmo_size_m).toBe(0.15);
    expect(parsed.draft.program?.viewer?.scene_resource_axes_visibility).toEqual({
      part: true,
    });

    (program.viewer as Record<string, unknown>).scene_resource_axes_visibility = { absent: true };
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow(
      'a declared Program scene resource',
    );
    (program.viewer as Record<string, unknown>).scene_resource_axes_visibility = { part: true };

    ((program.scene as Record<string, unknown>[])[0].shape as Record<string, unknown>).radius = 1;
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow(
      'exactly [sphere_radius_m, type]',
    );
  });

  it('parses run-scoped declarations and refuses removed lifetimes', () => {
    const fixture = workspaceFixture();
    const program = (fixture.draft as Record<string, unknown>).program as Record<string, unknown>;
    const parameter = (program.parameters as Record<string, unknown>[])[0];
    const key: Record<string, unknown> = {
      key: 'count', type: 'int64', access: 'read_write', persistence: 'persistent', initial: 3,
    };
    program.blackboard = { namespaces: [], keys: [key] };
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.blackboard?.keys[0])
      .toEqual({ key: 'count', type: 'int64', access: 'read_write', persistence: 'persistent', initial: 3 });
    delete key.initial;
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.blackboard?.keys[0])
      .not.toHaveProperty('initial');

    key.initial = null;
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('omitted instead of null');
    Object.assign(key, { type: 'model_response', initial: {} });
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('model_response has no authored value');
    Object.assign(key, { type: 'int64', initial: 3, persistence: 'node' });
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('run or persistent');
    key.persistence = 'run';
    // The removed overridability field is refused, whatever its value.
    parameter.runtime_mutability = 'before_run';
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('parameters[0]');
  });

  it('parses computed keys and refuses them with initial: or persistent', () => {
    const fixture = workspaceFixture();
    const program = (fixture.draft as Record<string, unknown>).program as Record<string, unknown>;
    const key: Record<string, unknown> = {
      key: 'grasp_z', type: 'float64', access: 'read', persistence: 'run',
      expression: '-param.duration / 2',
    };
    program.blackboard = { namespaces: [], keys: [key] };
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.blackboard?.keys[0]).toEqual(key);
    key.initial = 1;
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('absent for a key with initial: or persistent');
    delete key.initial;
    key.persistence = 'persistent';
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('absent for a key with initial: or persistent');
    Object.assign(key, { persistence: 'run', expression: '' });
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('a non-empty string');
  });

  it('parses value sources keyed by canonical paths, formulas included, and refuses overlaps', () => {
    const fixture = workspaceFixture();
    const program = (fixture.draft as Record<string, unknown>).program as Record<string, unknown>;
    const tree = program.tree as Record<string, unknown>;
    tree.parameters = { goal: { position_m: [0.3, 0.1, 0], orientation: { rpy_deg: [0, 0, 0] } } };
    tree.value_sources = {
      'goal.position_m[2]': { kind: 'expression', expression: '-param.duration / 2' },
      'goal.orientation.rpy_deg[0]': { kind: 'blackboard_key', reference: 'roll' },
      duration_s: { kind: 'blackboard_field', reference: 'plan', field: 'wait' },
    };
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.tree.value_sources)
      .toEqual(tree.value_sources);
    tree.value_sources = { goal: { kind: 'blackboard_key', reference: 'pose' }, 'goal.position_m[2]': {
      kind: 'expression', expression: '1',
    } };
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('absent while goal is sourced as a whole');
    tree.value_sources = { 'goal.position_m[02]': { kind: 'expression', expression: '1' } };
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('keyed by a canonical value path');
    tree.value_sources = { goal: { kind: 'expression', expression: '1', reference: 'x' } };
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('exactly [expression, kind]');
    tree.value_sources = { goal: { kind: 'program_parameter', reference: 'x', field: 'y' } };
    expect(() => parseProgramWorkspaceResponse(fixture)).toThrow('exactly [kind, reference]');
  });

  it('parses the names each Draft formula reads and refuses formulas the Draft lacks', () => {
    const fixture = workspaceFixture();
    const draft = fixture.draft as Record<string, unknown>;
    const program = draft.program as Record<string, unknown>;
    (program.blackboard as { keys: unknown[] }).keys.push({
      key: 'half', type: 'float64', access: 'read', persistence: 'run',
      expression: 'param.duration / 2',
    });
    (program.tree as Record<string, unknown>).value_sources = {
      duration_s: { kind: 'expression', expression: 'key.half + param.duration' },
    };
    const references = {
      computedKeys: { half: ['param.duration'] },
      nodes: { wait: { duration_s: ['key.half', 'param.duration'] } },
    };
    draft.formulaReferences = references;
    expect(parseProgramWorkspaceResponse(fixture).draft.formulaReferences).toEqual(references);
    for (const [invalid, message] of [
      [{ ...references, nodes: { wait: { duration_s: ['param.duration', 'key.half'] } } }, 'sorted unique'],
      [{ ...references, nodes: { wait: { duration_s: ['duration'] } } }, 'sorted unique'],
      [{ ...references, nodes: { wait: { goal: [] } } }, 'a formula of a Draft node'],
      [{ ...references, nodes: { other: { duration_s: [] } } }, 'a formula of a Draft node'],
      [{ ...references, computedKeys: { duration: [] } }, 'a computed key of the Draft'],
      [{ computedKeys: {} }, 'exactly'],
    ] as const) {
      draft.formulaReferences = invalid;
      expect(() => parseProgramWorkspaceResponse(fixture)).toThrow(message);
    }
  });

  it('parses the two-field node policy and rejects removed or closed-shape drift', () => {
    const fixture = workspaceFixture();
    const program = (fixture.draft as Record<string, unknown>).program as Record<string, unknown>;
    const tree = program.tree as Record<string, unknown>;
    tree.recovery_policy = { allow_intervention: true, max_retries: 0 };
    tree.operator_stop_policy = 'hold';

    const parsed = parseProgramWorkspaceResponse(fixture);
    // Zero is Unlimited with intervention on: an authored non-default.
    expect(parsed.draft.program?.tree.recovery_policy).toEqual({
      allow_intervention: true,
      max_retries: 0,
    });
    expect(parsed.draft.program?.tree.operator_stop_policy).toBe('hold');

    // The optional stop scope is kept only in its non-default form.
    tree.recovery_policy = { allow_intervention: true, max_retries: 2, intervention_stop_scope: 'own_groups' };
    expect(parseProgramWorkspaceResponse(fixture).draft.program?.tree.recovery_policy).toEqual({
      allow_intervention: true,
      max_retries: 2,
      intervention_stop_scope: 'own_groups',
    });

    const cases = [
      { recovery_policy: { allow_intervention: true, max_retries: 2, intervention_stop_scope: 'all' } },
      { recovery_policy: { allow_intervention: true, max_retries: 2, intervention_stop_scope: 'groups' } },
      { recovery_policy: { allow_intervention: true, max_retries: 2, intervention_stop_scope: null } },
      { recovery_policy: { allow_intervention: true, max_retries: 2, intervention_stop_scope: 'own_groups', extra: true } },
      // Removed policy surfaces are refused, not ignored.
      {
        modification_policy: {
          runtime_override: 'forbidden',
          persistent_edit: 'forbidden',
          intervention_delegate: 'forbidden',
        },
      },
      {
        recovery_policy: {
          allow_intervention: true,
          allowed_recovery_actions: ['intervention'],
          max_retries: 2,
          allowed_skills: [],
          persistence_ceiling: 'session_only',
        },
      },
      { recovery_policy: { allow_intervention: true } },
      { recovery_policy: { allow_intervention: true, max_retries: 256 } },
      { recovery_policy: { allow_intervention: true, max_retries: -1 } },
      // The canonical default is saved by omission.
      { recovery_policy: { allow_intervention: false, max_retries: 0 } },
      { operator_stop_policy: 'pause' },
      { operator_stop_policy: 'inherit' },
    ];
    for (const change of cases) {
      const invalid = structuredClone(fixture);
      const invalidProgram = (invalid.draft as Record<string, unknown>).program as Record<string, unknown>;
      const invalidTree = invalidProgram.tree as Record<string, unknown>;
      Object.assign(invalidTree, change);
      expect(() => parseProgramWorkspaceResponse(invalid)).toThrow();
    }
  });

  it('accepts an incomplete retained forest without inventing a Program candidate', () => {
    const fixture = workspaceFixture();
    const draft = fixture.draft as Record<string, unknown>;
    const authoring = draft.authoring as Record<string, unknown>;
    authoring.forest = [];
    draft.candidateAvailable = false;
    draft.programRevision = null;
    draft.program = null;
    draft.diagnostics = [{
      code: 'authoring_forest_root_count',
      path: 'forest',
      message: 'Program requires exactly one root; found 0.',
    }];
    (fixture.saved as Record<string, unknown>).matchesDraft = false;
    fixture.hasUnsavedChanges = true;
    fixture.applicability = {
      applyReady: false,
      unavailableReason: {
        code: 'composer_authoring_draft_incomplete',
        message: 'Program requires exactly one root; found 0.',
      },
    };

    const parsed = parseProgramWorkspaceResponse(fixture);
    expect(parsed.draft.authoring?.forest).toEqual([]);
    expect(parsed.draft.program).toBeNull();
    expect(parsed.draft.diagnostics[0]?.code).toBe('authoring_forest_root_count');
  });

  it('rejects inconsistent or historical Program binding shapes', () => {
    const inconsistent = workspaceFixture();
    (inconsistent.draft as Record<string, unknown>).programRevision = 'sha256:wrong';
    expect(() => parseProgramWorkspaceResponse(inconsistent)).toThrow(
      'programWorkspace.draft must be internally consistent Program identity',
    );

    const falseSavedComparison = workspaceFixture();
    (falseSavedComparison.saved as Record<string, unknown>).matchesDraft = true;
    expect(() => parseProgramWorkspaceResponse(falseSavedComparison)).toThrow(
      'programWorkspace.saved must be a truthful Draft/Saved comparison',
    );

    const falseAppliedIdentity = workspaceFixture();
    (falseAppliedIdentity.applied as Record<string, unknown>).programRevision = (
      falseAppliedIdentity.draft as Record<string, unknown>
    ).programRevision;
    expect(() => parseProgramWorkspaceResponse(falseAppliedIdentity)).toThrow(
      'programWorkspace.applied must be internally consistent Applied identity',
    );

    const historical = workspaceFixture();
    const program = (historical.draft as Record<string, unknown>).program as Record<string, unknown>;
    const tree = program.tree as Record<string, unknown>;
    tree.parameters = { duration_s: '${param:duration}' };
    delete tree.value_sources;
    expect(() => parseProgramWorkspaceResponse(historical)).toThrow(
      'an explicit value_sources binding',
    );
  });

  it('projects authoring and execution availability independently', () => {
    const payload = {
      environmentDigest: 'sha256:environment',
      catalog: {},
      executableRegistry: [{
        node_id: 'timer',
        engine_id: 'program_engine',
        implementation_id: 'timer_v1',
        executable_package_id: 'manyforge_behavior',
      }],
      executablePackages: [],
      sourceCoverage: [],
      availability: {
        binding_context: 'unselected',
        execution_available: false,
        implementations: [{
          adapter_build_qualified: true,
          authoring_available: true,
          binding_available: false,
          engine_id: 'program_engine',
          executable_package_id: 'manyforge_behavior',
          execution_available: false,
          implementation_id: 'timer_v1',
          implementation_identity_resolved: true,
          node_id: 'timer',
          owner_health_available: true,
          reasons: [],
          reason_codes: ['program_binding_unselected'],
        }],
        manager_runtime_converged: true,
        portable_authoring_available: true,
        reason_codes: ['program_binding_unselected'],
      },
      active: { retainedBundleId: 'bundle-1', graphRevision: 'graph-1' },
      source: {},
    };
    const environment = parseNodeEnvironmentResponse(payload);

    expect(environment.implementations[0]).toMatchObject({
      authoringAvailable: true,
      executionAvailable: false,
      reasons: [],
      reasonCodes: ['program_binding_unselected'],
    });
    expect(environment.executionAvailable).toBe(false);

    const capabilityPayload = {
      ...payload,
      availability: {
        ...payload.availability,
        implementations: payload.availability.implementations.map((row) => ({
          ...row,
          binding_available: false,
          execution_available: false,
          reason_codes: ['capability_not_offered'],
          reasons: [{
            code: 'capability_not_offered',
            message: 'No component offers assistant.model.invoke',
            details: { capability: 'assistant.model.invoke' },
          }],
        })),
      },
    };
    expect(parseNodeEnvironmentResponse(capabilityPayload).implementations[0]?.reasons)
      .toEqual([{
        code: 'capability_not_offered',
        message: 'No component offers assistant.model.invoke',
        details: { capability: 'assistant.model.invoke' },
      }]);
    const malformedCapability = {
      ...capabilityPayload,
      availability: {
        ...capabilityPayload.availability,
        implementations: capabilityPayload.availability.implementations.map((row) => ({
          ...row,
          reasons: [{
            code: 'capability_not_offered',
            message: 'No component offers assistant.model.invoke',
            details: { capability: 12 },
          }],
        })),
      },
    };
    expect(() => parseNodeEnvironmentResponse(malformedCapability)).toThrow(
      'nodeEnvironment.availability.implementations[0].reasons[0].details.capability must be the missing non-empty capability ID',
    );

    payload.availability.implementations[0].owner_health_available = 'yes' as never;
    expect(() => parseNodeEnvironmentResponse(payload)).toThrow(
      'owner_health_available must be a boolean',
    );
  });
});

describe('headless projection parsers', () => {
  it('accepts exact source-model, logical-scene, and scene-runtime facts', () => {
    expect(parseSourceModelProjection(sourceModelFixture()).cell_id).toBe('cell-a');
    expect(parseLogicalSceneProjection(logicalSceneFixture()).snapshot?.objects[0]
      ?.scene_resource_id).toBe('part');
    expect(parseSceneRuntimeProjection(sceneRuntimeFixture()).state.state).toBe('open');
  });

  it('accepts an empty source model that names its empty model map (after New)', () => {
    const sourceModel = {
      ...sourceModelFixture(),
      components: [],
      model_map_contract: { contract_id: 'manyforge.composed_model_symbol_role_map', contract_revision: 'sha256:abc' },
      model_map_product_id: 'cell_composed_model_symbol_role_map',
    };
    const parsed = parseSourceModelProjection(sourceModel);
    expect(parsed.occurrences).toEqual([]);
    expect(parsed.model_map_product_id).toBe('cell_composed_model_symbol_role_map');
  });

  it('rejects an empty source model that names only half of its model map', () => {
    expect(() => parseSourceModelProjection({
      ...sourceModelFixture(),
      model_map_product_id: 'cell_composed_model_symbol_role_map',
    })).toThrow();
  });

  it('accepts an optional positive scene object mass', () => {
    const objectOf = (fixture: Record<string, unknown>) =>
      ((fixture.snapshot as Record<string, unknown>).objects as Array<Record<string, unknown>>)[0]!;
    expect(parseLogicalSceneProjection(logicalSceneFixture()).snapshot?.objects[0]?.mass_kg)
      .toBeUndefined();
    const heavy = logicalSceneFixture();
    objectOf(heavy).mass_kg = 1.5;
    expect(parseLogicalSceneProjection(heavy).snapshot?.objects[0]?.mass_kg).toBe(1.5);
    const zero = logicalSceneFixture();
    objectOf(zero).mass_kg = 0;
    expect(() => parseLogicalSceneProjection(zero)).toThrow();
  });

  it('accepts a workpiece mesh index in an observed-set membership', () => {
    const membership = (meshIndex?: unknown) => {
      const fixture = logicalSceneFixture();
      const snapshot = fixture.snapshot as Record<string, unknown>;
      const objects = snapshot.objects as Array<Record<string, unknown>>;
      objects[0]!.observed_set = {
        perception_component_id: 'camera',
        ...(meshIndex === undefined ? {} : { mesh_index: meshIndex }),
      };
      return parseLogicalSceneProjection(fixture).snapshot?.objects[0]?.observed_set;
    };
    expect(membership()).toEqual({ perception_component_id: 'camera' });
    expect(membership(1)).toEqual({ perception_component_id: 'camera', mesh_index: 1 });
    for (const invalid of [-1, 0.5, 2 ** 32, null]) {
      expect(() => membership(invalid)).toThrow(/mesh_index/);
    }
  });

  it('accepts the closed configured_joint_states member and keeps the legacy shape valid', () => {
    const configured = {
      object_id: 'robot-1',
      policy_id: 'viewer.measured_robot',
      source_id: 'isaac-observer',
      topic: '/isaac_joint_states',
    };
    const fixture = sceneRuntimeFixture();
    fixture.configured_joint_states = [configured];
    expect(parseSceneRuntimeProjection(fixture).configured_joint_states).toEqual([configured]);

    const empty = sceneRuntimeFixture();
    empty.configured_joint_states = [];
    expect(parseSceneRuntimeProjection(empty).configured_joint_states).toEqual([]);
    expect(parseSceneRuntimeProjection(sceneRuntimeFixture()).configured_joint_states)
      .toBeUndefined();
  });

  it('rejects malformed configured_joint_states rows and the retired cell_observer member', () => {
    const extraField = sceneRuntimeFixture();
    extraField.configured_joint_states = [{
      object_id: 'robot-1',
      policy_id: 'viewer.measured_robot',
      source_id: 'isaac-observer',
      topic: '/isaac_joint_states',
      unexpected: true,
    }];
    expect(() => parseSceneRuntimeProjection(extraField)).toThrow(/exactly/);

    const emptyTopic = sceneRuntimeFixture();
    emptyTopic.configured_joint_states = [{
      object_id: 'robot-1', policy_id: 'viewer.measured_robot', source_id: 'isaac-observer', topic: '',
    }];
    expect(() => parseSceneRuntimeProjection(emptyTopic)).toThrow('must be a non-empty string');

    const notArray = sceneRuntimeFixture();
    notArray.configured_joint_states = {};
    expect(() => parseSceneRuntimeProjection(notArray)).toThrow();

    const retired = sceneRuntimeFixture();
    retired.cell_observer = {};
    expect(() => parseSceneRuntimeProjection(retired)).toThrow(/exactly/);
  });

  it('accepts the complete captured live owner sections and all five current objects', () => {
    const captured = structuredClone(isaacSceneOwnerSections) as Record<string, unknown>;
    const runtimeWire = runtimeSnapshotFixture();
    runtimeWire.projection_generation = captured.projection_generation;
    runtimeWire.application_start_id = captured.application_start_id;
    runtimeWire.projection_owner_id = captured.projection_owner_id;
    const runtimeSections = runtimeWire.sections as Record<string, unknown>;
    const capturedSections = captured.sections as Record<string, unknown>;
    runtimeSections.logical_scene = capturedSections.logical_scene;
    runtimeSections.scene_runtime = capturedSections.scene_runtime;

    const logicalSection = capturedSections.logical_scene as Record<string, unknown>;
    const logicalPayload = logicalSection.payload as Record<string, unknown>;
    const activeProjection = (logicalPayload.access as Record<string, unknown>)
      .active_projection as Record<string, string>;
    const sourceModel = sourceModelFixture();
    sourceModel.cell_id = (logicalPayload.snapshot as Record<string, unknown>).cell_id;
    sourceModel.retained_bundle_id = activeProjection.retained_bundle_id;
    sourceModel.graph_revision = activeProjection.graph_revision;
    const environment = {
      active: {
        retainedBundleId: activeProjection.retained_bundle_id,
        graphRevision: activeProjection.graph_revision,
      },
    } as NodeEnvironmentResponse;
    const facts = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(runtimeWire),
      parseSourceModelProjection(sourceModel),
      environment,
    );

    expect(facts.available, facts.available ? undefined : facts.reason).toBe(true);
    if (facts.available) {
      expect(facts.facts.logicalScene.snapshot?.objects.map((object) => object.scene_resource_id))
        .toEqual([
          'isaac_cheese_box',
          'isaac_small_klt',
          'isaac_small_klt_01',
          'isaac_soup_can',
          'isaac_table_low_327',
        ]);
      expect(facts.facts.sceneRuntime.configured_joint_states?.[0]?.source_id)
        .toBe('isaac_scene_objects');
    }

    const malformedRuntime = structuredClone(runtimeWire);
    const malformedSections = malformedRuntime.sections as Record<string, Record<string, unknown>>;
    const sceneRuntimeSection = malformedSections.scene_runtime;
    const sceneRuntimePayload = sceneRuntimeSection.payload as Record<string, unknown>;
    const configuredJointStates = sceneRuntimePayload.configured_joint_states as Record<string, unknown>[];
    configuredJointStates[0]!.unexpected = true;
    const malformed = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(malformedRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(malformed.available).toBe(false);
    if (!malformed.available) {
      expect(malformed.reason).toContain(
        'sceneRuntime.configured_joint_states[0] must be an object with exactly',
      );
    }

    const lostRuntime = structuredClone(runtimeWire);
    const lostState = ((lostRuntime.sections as Record<string, Record<string, unknown>>)
      .scene_runtime.payload as Record<string, unknown>).state as Record<string, unknown>;
    // SceneRuntimeStateValue from the projector's pose and finger loss tests.
    const loss = {
      'carried_object_attachment_id': 'attachment.1',
      'code': 'scene.carried_object_lost',
      'command_target_id': 'arm',
      'controllable_component_id': 'robot',
      'error': {
        'code': 'carried_object_lost',
        'details': {
          'bound_rotation_rad': 0.26,
          'bound_translation_m': 0.03,
          'carried_object_attachment_id': 'attachment.1',
          'command_target_id': 'arm',
          'controllable_component_id': 'robot',
          'detach': true,
          'rotation_rad': 0,
          'scene_resource_id': 'box',
          'stop_motion': true,
          'translation_m': 0.10000000000000003
        },
        'producer': 'component_manager',
        'reason': 'carried_object_lost'
      },
      'event_id': '40000000000000010000000000000002',
      'on_grasp_lost': {
        'detach': true,
        'raise_alarm': true,
        'set_key': null,
        'stop_motion': true
      },
      'scene_resource_id': 'box',
      'signal': 'sent'
    };
    const openingLoss = {
      'carried_object_attachment_id': 'attachment.1',
      'code': 'scene.carried_object_lost',
      'command_target_id': 'arm',
      'controllable_component_id': 'robot',
      'error': {
        'code': 'carried_object_lost',
        'details': {
          'actual_position': 0.18,
          'carried_object_attachment_id': 'attachment.1',
          'command_target_id': 'arm',
          'controllable_component_id': 'robot',
          'detach': false,
          'max_position': 0.17,
          'min_position': 0.11,
          'scene_resource_id': 'box',
          'stop_motion': true
        },
        'producer': 'component_manager',
        'reason': 'gripper_left_held_range'
      },
      'event_id': '40000000000000010000000000000001',
      'on_grasp_lost': {
        'detach': false,
        'raise_alarm': true,
        'set_key': null,
        'stop_motion': true
      },
      'scene_resource_id': 'box',
      'signal': 'sent'
    };
    lostState.carried_object_losses = [loss, openingLoss];
    const lost = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(lost.available, lost.available ? undefined : lost.reason).toBe(true);
    if (lost.available) expect(lost.facts.sceneRuntime.state.carried_object_losses).toEqual([loss, openingLoss]);
    lostState.carried_object_losses = [{ ...loss, error: 'untyped' }];
    expect(sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime), parseSourceModelProjection(sourceModel), environment,
    ).available).toBe(false);
    lostState.carried_object_losses = [{ ...loss, code: 'carried_object_lost' }];
    const wrongCode = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(wrongCode.available).toBe(false);
    lostState.carried_object_losses = [{ ...loss, on_grasp_lost: { ...loss.on_grasp_lost, set_key: 'loss_flag' } }];
    const keyed = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(keyed.available).toBe(true);
    const signalError = 'carried_object_lost_signal_unavailable';
    lostState.carried_object_losses = [{ ...loss, signal_error: signalError }];
    const failedPublication = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(failedPublication.available).toBe(true);
    if (failedPublication.available) {
      expect(failedPublication.facts.sceneRuntime.state.carried_object_losses).toEqual([
        { ...loss, signal_error: signalError },
      ]);
    }
    lostState.carried_object_losses = [{ ...loss, signal_error: { code: signalError } }];
    const errorObject = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(errorObject.available).toBe(false);
    lostState.carried_object_losses = [{ ...loss, signal_error: '' }];
    const emptySignalError = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(emptySignalError.available).toBe(false);
    lostState.carried_object_losses = [{
      ...loss,
      on_grasp_lost: { ...loss.on_grasp_lost, raise_alarm: false, stop_motion: false },
      signal_error: signalError,
    }];
    const signalErrorWithoutFailClosedPolicy = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(signalErrorWithoutFailClosedPolicy.available).toBe(false);
    lostState.carried_object_losses = [{
      ...loss,
      on_grasp_lost: { ...loss.on_grasp_lost, stop_motion: false },
    }];
    const alarmWithoutStop = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(alarmWithoutStop.available).toBe(false);
    lostState.carried_object_losses = [{ ...loss, on_grasp_lost: { ...loss.on_grasp_lost, unexpected: true } }];
    const extraPolicyField = sceneOwnerFacts(
      parseHeadlessRuntimeSnapshot(lostRuntime),
      parseSourceModelProjection(sourceModel),
      environment,
    );
    expect(extraPolicyField.available).toBe(false);
  });

  it('strictly parses carried-object attachment hierarchy metadata', () => {
    const fixture = logicalSceneFixture();
    const snapshot = fixture.snapshot as Record<string, unknown>;
    snapshot.carried_object_attachments = [{
      carried_object_attachment_id: 'attachment.1',
      carried_object_attachment_revision: `sha256:${'a'.repeat(64)}`,
      scene_resource_id: 'part',
      controllable_component_id: 'robot',
      command_target_id: 'arm',
      carrier_frame_ref: {
        kind: 'component',
        controllable_component_id: 'robot',
        model_instance_id: 'robot.model',
        frame_role_id: 'tcp',
      },
      pose_in_carrier_frame: {
        position_m: { x: 0, y: 0, z: 0.1 },
        orientation_xyzw: [0, 0, 0, 1],
      },
      touch_body_roles: ['tool_collision'],
    }];
    expect(parseLogicalSceneProjection(fixture).snapshot
      ?.carried_object_attachments[0].carrier_frame_ref.frame_role_id).toBe('tcp');
    (snapshot.carried_object_attachments as Record<string, unknown>[])[0]
      .unexpected = true;
    expect(() => parseLogicalSceneProjection(fixture)).toThrow(/exactly/);
  });

  it('parses exact good and unknown ROS observation payloads', () => {
    const fixture = sceneRuntimeFixture();
    const state = fixture.state as Record<string, unknown>;
    state.pose_sources = [
      poseSourceFixture({
        api_version: 'manyforge.ros_pose_observation.v2',
        joint_names: ['joint_1', 'joint_2'],
        kind: 'joint_state',
        positions: [0.1, -0.2],
        source_stamp_ns: 12500000000,
        topic: '/isaac_joint_states',
      }),
      poseSourceFixture({
        api_version: 'manyforge.ros_pose_observation.v2',
        kind: 'simulation_entity_pose',
        pose: {
          frame_id: 'universe',
          frame_kind: 'cell_frame',
          orientation_xyzw: [0, 0, 0, 1],
          position_m: [0.4, -0.2, 0.1],
          source_stamp_ns: 13000000000,
        },
        source: { entity: '/mac_n_cheese_centered' },
      }, {
        eligible: true,
        object_id: 'isaac_cheese_box',
        policy_id: 'continuous_unattached',
        source_sequence: 8,
      }),
      poseSourceFixture({
        api_version: 'manyforge.ros_pose_observation.v2',
        kind: 'detection3d_pose',
        source_error: {
          code: 'detection_not_found',
          detail: 'no detection matched',
          source_key: '/output',
        },
      }, {
        fresh: false,
        object_id: 'graspable',
        policy_id: 'before_planning',
        payload_quality: 'unknown',
        source_sequence: 9,
      }),
    ];

    const parsed = parseSceneRuntimeProjection(fixture).state.pose_sources;
    expect(parsed[0]?.payload.kind).toBe('joint_state');
    expect(parsed[1]?.payload.kind).toBe('simulation_entity_pose');
    expect(parsed[2]?.payload_quality).toBe('unknown');
  });

  it('parses the versioned gripper-referenced simulation pose payload', () => {
    const reference = {
      controllable_component_id: 'robot-1',
      command_target_id: 'gripper-target',
      gripper_link: 'tcp',
      coherent: true,
      entity: '/World/gripper',
      link: 'robotiq_base_link',
      source_header_frame_id: 'robotiq_base_link',
      pose_in_reference: { orientation_xyzw: [0, 0, 0, 1], position_m: [0.02, 0, 0.25] },
    };
    const payload = {
      api_version: 'manyforge.ros_pose_observation.v2',
      kind: 'simulation_entity_pose_with_references.v1',
      pose: {
        frame_id: 'universe',
        frame_kind: 'cell_frame',
        orientation_xyzw: [0, 0, 0, 1],
        position_m: [0.4, -0.2, 0.1],
        source_stamp_ns: null,
      },
      references: [reference],
      source: { entity: '/mac_n_cheese_centered' },
    };
    const fixture = sceneRuntimeFixture();
    (fixture.state as Record<string, unknown>).pose_sources = [
      poseSourceFixture(payload, { eligible: true, object_id: 'isaac_cheese_box' }),
      poseSourceFixture(
        {
          ...payload,
          references: [{ ...reference, coherent: false, pose_in_reference: null }],
        },
        { eligible: true, object_id: 'isaac_other_box', source_sequence: 8 },
      ),
    ];
    const parsed = parseSceneRuntimeProjection(fixture).state.pose_sources;
    expect(parsed[0]?.payload).toMatchObject({
      kind: 'simulation_entity_pose_with_references.v1',
      references: [{
        controllable_component_id: 'robot-1',
        command_target_id: 'gripper-target',
        gripper_link: 'tcp',
        entity: '/World/gripper',
        link: 'robotiq_base_link',
        source_header_frame_id: 'robotiq_base_link',
        coherent: true,
        pose_in_reference: { position_m: [0.02, 0, 0.25] },
      }],
    });
    expect(parsed[1]?.payload).toMatchObject({ references: [{ coherent: false, pose_in_reference: null }] });

    const multipleReferences = sceneRuntimeFixture();
    (multipleReferences.state as Record<string, unknown>).pose_sources = [poseSourceFixture({
      ...payload,
      references: [reference, {
        ...reference,
        command_target_id: 'second-gripper',
        gripper_link: 'parallel_jaw',
      }],
    })];
    expect(parseSceneRuntimeProjection(multipleReferences).state.pose_sources[0]?.payload)
      .toMatchObject({ references: [{ command_target_id: 'gripper-target' }, { command_target_id: 'second-gripper' }] });

    const duplicateTarget = sceneRuntimeFixture();
    (duplicateTarget.state as Record<string, unknown>).pose_sources = [poseSourceFixture({
      ...payload,
      references: [reference, { ...reference, gripper_link: 'parallel_jaw' }],
    })];
    expect(() => parseSceneRuntimeProjection(duplicateTarget)).toThrow(
      /unique controllable_component_id and command_target_id pairs/,
    );

    const extra = sceneRuntimeFixture();
    (extra.state as Record<string, unknown>).pose_sources = [
      poseSourceFixture({ ...payload, kind: 'simulation_entity_pose' }),
    ];
    expect(() => parseSceneRuntimeProjection(extra)).toThrow();
  });

  it('parses complete attached-reference measurements and optional grasp baseline', () => {
    const payload = {
      api_version: 'manyforge.ros_pose_observation.v2',
      kind: 'simulation_entity_pose_with_references.v1',
      pose: {
        frame_id: 'universe',
        frame_kind: 'cell_frame',
        orientation_xyzw: [0, 0, 0, 1],
        position_m: [0.4, -0.2, 0.1],
        source_stamp_ns: null,
      },
      references: [{
        controllable_component_id: 'arm',
        command_target_id: 'gripper',
        gripper_link: 'tcp',
        entity: '/World/gripper',
        link: 'robotiq_base_link',
        source_header_frame_id: 'robotiq_header',
        coherent: true,
        pose_in_reference: { orientation_xyzw: [0, 0, 0, 1], position_m: [0.02, 0, 0.25] },
      }],
      source: { entity: '/mac_n_cheese_centered' },
    };
    const holder = {
      controllable_component_id: 'arm', command_target_id: 'gripper', gripper_link: 'tcp',
    };
    const measuredAgainst = { entity: '/World/gripper', link: 'robotiq_base_link' };
    const frame = {
      kind: 'component',
      controllable_component_id: 'arm',
      model_instance_id: 'arm.model',
      frame_role_id: 'tcp',
    };
    const currentOffset = {
      position_m: { x: 0.02, y: 0, z: 0.25 },
      orientation_xyzw: [0, 0, 0, 1],
    };
    const baselineOffset = {
      position_m: { x: 0.01, y: 0, z: 0.24 },
      orientation_xyzw: [0, 0, 0, 1],
    };
    const full = {
      holder,
      measured_against: measuredAgainst,
      source_header_frame_id: 'robotiq_header',
      frame,
      current_offset: currentOffset,
      baseline_offset: baselineOffset,
      drift: { translation_m: 0.0141, rotation_rad: 0.02 },
    };
    const currentOnly = { ...full };
    delete (currentOnly as Partial<typeof full>).baseline_offset;
    delete (currentOnly as Partial<typeof full>).drift;
    delete (currentOnly as Partial<typeof full>).source_header_frame_id;

    const fixture = sceneRuntimeFixture();
    (fixture.state as Record<string, unknown>).pose_sources = [
      poseSourceFixture(payload, {
        ...full,
        eligible: true,
        object_id: 'isaac_cheese_box',
        policy_id: 'continuous_relative_to_attached',
      }),
      poseSourceFixture(payload, {
        ...currentOnly,
        eligible: true,
        object_id: 'isaac_other_box',
        policy_id: 'continuous_relative_to_attached',
        source_sequence: 8,
      }),
    ];
    const parsed = parseSceneRuntimeProjection(fixture).state.pose_sources;
    expect(parsed[0]).toMatchObject(full);
    expect(parsed[1]).toMatchObject({ holder, measured_against: measuredAgainst, current_offset: currentOffset });
    expect(parsed[1]).not.toHaveProperty('baseline_offset');
    expect(parsed[1]).not.toHaveProperty('drift');

    const partial = sceneRuntimeFixture();
    (partial.state as Record<string, unknown>).pose_sources = [poseSourceFixture(payload, {
      holder,
      eligible: true,
      object_id: 'isaac_cheese_box',
    })];
    expect(() => parseSceneRuntimeProjection(partial)).toThrow(
      /measured_against must be present with the pose measurement/,
    );

    const unpairedBaseline = sceneRuntimeFixture();
    (unpairedBaseline.state as Record<string, unknown>).pose_sources = [poseSourceFixture(payload, {
      ...currentOnly,
      baseline_offset: baselineOffset,
      eligible: true,
      object_id: 'isaac_cheese_box',
    })];
    expect(() => parseSceneRuntimeProjection(unpairedBaseline)).toThrow(
      /baseline_offset and drift to be present together/,
    );

    // Night change 9: the live row carries its observer binding id ("scene").
    const binding = sceneRuntimeFixture();
    (binding.state as Record<string, unknown>).pose_sources = [poseSourceFixture(payload, {
      ...full,
      eligible: true,
      object_id: 'isaac_cheese_box',
      policy_id: 'scene',
    })];
    expect(parseSceneRuntimeProjection(binding).state.pose_sources[0])
      .toMatchObject({ ...full, policy_id: 'scene' });

    const unreferenced = sceneRuntimeFixture();
    (unreferenced.state as Record<string, unknown>).pose_sources = [poseSourceFixture({
      api_version: payload.api_version,
      kind: 'simulation_entity_pose',
      pose: payload.pose,
      source: payload.source,
    }, {
      ...full,
      eligible: true,
      object_id: 'isaac_cheese_box',
      policy_id: 'scene',
    })];
    expect(() => parseSceneRuntimeProjection(unreferenced)).toThrow(
      /gripper-relative pose measurements only on referenced-pose rows/,
    );

    const wrongReference = sceneRuntimeFixture();
    (wrongReference.state as Record<string, unknown>).pose_sources = [poseSourceFixture({
      ...payload,
      references: [{
        controllable_component_id: 'arm',
        command_target_id: 'gripper',
        gripper_link: 'tcp',
        entity: '/World/gripper',
        link: 'robotiq_left_finger',
        source_header_frame_id: 'robotiq_base_link',
        coherent: true,
        pose_in_reference: {
          orientation_xyzw: [0, 0, 0, 1],
          position_m: [0.02, 0, 0.25],
        },
      }],
    }, {
      ...full,
      eligible: true,
      object_id: 'isaac_cheese_box',
      policy_id: 'continuous_relative_to_attached',
    })];
    expect(() => parseSceneRuntimeProjection(wrongReference)).toThrow(
      /gripper-relative pose measurements to match a coherent reference in the same observation/,
    );
  });

  it('parses a continuous grasp-loss measurement against the cell frame', () => {
    const fixture = sceneRuntimeFixture();
    const payload = {
      api_version: 'manyforge.ros_pose_observation.v2',
      kind: 'simulation_entity_pose',
      pose: {
        frame_id: 'cell',
        frame_kind: 'cell_frame',
        orientation_xyzw: [0, 0, 0, 1],
        position_m: [0.4, -0.2, 0.1],
        source_stamp_ns: null,
      },
      source: { entity: '/part' },
    };
    (fixture.state as Record<string, unknown>).pose_sources = [poseSourceFixture(payload, {
      eligible: true,
      object_id: 'part',
      policy_id: 'continuous',
      measured_against: 'cell frame',
      frame: {
        kind: 'component',
        controllable_component_id: 'arm',
        model_instance_id: 'arm.model',
        frame_role_id: 'tcp',
      },
      current_offset: {
        position_m: { x: 0.02, y: 0, z: 0.25 },
        orientation_xyzw: [0, 0, 0, 1],
      },
      baseline_offset: {
        position_m: { x: 0.01, y: 0, z: 0.24 },
        orientation_xyzw: [0, 0, 0, 1],
      },
      drift: { translation_m: 0.0141, rotation_rad: 0.02 },
    })];

    const parsed = parseSceneRuntimeProjection(fixture).state.pose_sources[0];
    expect(parsed).toMatchObject({
      measured_against: 'cell frame',
      current_offset: { position_m: { x: 0.02, y: 0, z: 0.25 } },
      baseline_offset: { position_m: { x: 0.01, y: 0, z: 0.24 } },
      drift: { translation_m: 0.0141, rotation_rad: 0.02 },
    });
    expect(parsed).not.toHaveProperty('holder');
    expect(parsed).not.toHaveProperty('source_header_frame_id');

    // Night change 9: the live row carries its observer binding id ("scene").
    const binding = sceneRuntimeFixture();
    (binding.state as Record<string, unknown>).pose_sources = [poseSourceFixture(payload, {
      eligible: true,
      object_id: 'part',
      policy_id: 'scene',
      measured_against: 'cell frame',
      frame: {
        kind: 'component',
        controllable_component_id: 'arm',
        model_instance_id: 'arm.model',
        frame_role_id: 'tcp',
      },
      current_offset: {
        position_m: { x: 0.02, y: 0, z: 0.25 },
        orientation_xyzw: [0, 0, 0, 1],
      },
    })];
    expect(parseSceneRuntimeProjection(binding).state.pose_sources[0]).toMatchObject({
      policy_id: 'scene',
      measured_against: 'cell frame',
    });
  });

  it('rejects ambiguous or dishonest ROS observation shapes', () => {
    const invalidFrame = sceneRuntimeFixture();
    (invalidFrame.state as Record<string, unknown>).pose_sources = [
      poseSourceFixture({
        api_version: 'manyforge.ros_pose_observation.v2',
        kind: 'simulation_entity_pose',
        pose: {
          frame_id: 'world',
          frame_kind: 'unmapped_frame',
          orientation_xyzw: [0, 0, 0, 1],
          position_m: [0, 0, 0],
          source_stamp_ns: null,
        },
        source: { entity: '/part' },
      }),
    ];
    expect(() => parseSceneRuntimeProjection(invalidFrame)).toThrow(
      'frame_kind must be the literal "cell_frame"',
    );

    const duplicateJoint = sceneRuntimeFixture();
    (duplicateJoint.state as Record<string, unknown>).pose_sources = [
      poseSourceFixture({
        api_version: 'manyforge.ros_pose_observation.v2',
        joint_names: ['joint_1', 'joint_1'],
        kind: 'joint_state',
        positions: [0.1, 0.2],
        source_stamp_ns: null,
        topic: '/isaac_joint_states',
      }),
    ];
    expect(() => parseSceneRuntimeProjection(duplicateJoint)).toThrow(
      'equal non-empty unique joint_names',
    );

    const dishonestUnknown = sceneRuntimeFixture();
    (dishonestUnknown.state as Record<string, unknown>).pose_sources = [
      poseSourceFixture({
        api_version: 'manyforge.ros_pose_observation.v2',
        kind: 'joint_state',
        source_error: {
          code: 'source_error',
          detail: 'offline',
          source_key: '/isaac_joint_states',
        },
      }, { payload_quality: 'unknown' }),
    ];
    expect(() => parseSceneRuntimeProjection(dishonestUnknown)).toThrow(
      'unknown quality to be unbuffered, ineligible, and stale',
    );

    // Hard switch: the superseded pose-source `quality` key is refused.
    const superseded = sceneRuntimeFixture();
    const joint = {
      api_version: 'manyforge.ros_pose_observation.v2', joint_names: ['joint_1'],
      kind: 'joint_state', positions: [0.1], source_stamp_ns: null, topic: '/isaac_joint_states',
    };
    const { payload_quality: quality, ...rest } = poseSourceFixture(joint);
    (superseded.state as Record<string, unknown>).pose_sources = [{ ...rest, quality }];
    expect(() => parseSceneRuntimeProjection(superseded)).toThrow();
    (superseded.state as Record<string, unknown>).pose_sources = [poseSourceFixture(joint)];
    expect(parseSceneRuntimeProjection(superseded).state.pose_sources).toHaveLength(1);
    (superseded.state as Record<string, unknown>).api_version = 'manyforge.scene_runtime_state.v1';
    expect(() => parseSceneRuntimeProjection(superseded)).toThrow('manyforge.scene_runtime_state.v2');
  });

  it('parses the v3 component rows and refuses v2 or crossed mounts', () => {
    expect(parseSourceModelProjection(sourceModelFixture()).components).toEqual([
      { component_id: 'lite6_robot', mounted_on: null },
      { component_id: 'lite_gripper', mounted_on: { component_id: 'lite6_robot', interface_id: 'flange' } },
    ]);

    const v2 = sourceModelFixture();
    v2.schema_version = 'manyforge.source_model_projection.v3';
    expect(() => parseSourceModelProjection(v2)).toThrow('manyforge.source_model_projection.v5');

    const withoutComponents = sourceModelFixture();
    delete withoutComponents.components;
    expect(() => parseSourceModelProjection(withoutComponents)).toThrow();

    const extraMountField = sourceModelFixture();
    (extraMountField.components as Array<Record<string, unknown>>)[1].mounted_on = {
      component_id: 'lite6_robot', interface_id: 'flange', primary: true,
    };
    expect(() => parseSourceModelProjection(extraMountField)).toThrow();

    const unknownParent = sourceModelFixture();
    (unknownParent.components as Array<Record<string, unknown>>)[1].mounted_on = {
      component_id: 'ur10e_robot', interface_id: 'flange',
    };
    expect(() => parseSourceModelProjection(unknownParent)).toThrow('mounts on listed components');

    const duplicate = sourceModelFixture();
    (duplicate.components as unknown[]).push({ component_id: 'lite6_robot', mounted_on: null });
    expect(() => parseSourceModelProjection(duplicate)).toThrow('unique component_id values');
  });

  it('rejects stale shapes and cross-owner scene revisions', () => {
    const stale = sourceModelFixture();
    (stale.source as Record<string, unknown>).freshness = 'stale';
    expect(() => parseSourceModelProjection(stale)).toThrow('available and fresh');

    const scene = logicalSceneFixture();
    const snapshot = scene.snapshot as Record<string, unknown>;
    (snapshot.revision as Record<string, unknown>).revision_id = 2;
    expect(() => parseLogicalSceneProjection(scene)).toThrow(
      'the active projection scene revision',
    );
  });

  it('accepts only an exact successful scene transaction receipt', () => {
    const parsed = parseSceneTransactionResponse({
      api_version: 'manyforge.manager_command_response.v3',
      committed_projection_revision: projectionRevisionFixture(2),
      error: null,
      ok: true,
      projection_status: 'committed',
      replay_status: 'accepted_new',
      request_key: 'a'.repeat(32),
      transaction_sequence: 1,
      update_status: 'pose_changed',
    });
    expect(parsed.committed_projection_revision.scene_revision.revision_id).toBe(2);
    expect(parsed.request_key).toBe('a'.repeat(32));
  });

  it('parses exact pending and succeeded Manager Apply receipts', () => {
    const pending = parseManagerApplyResponse({
      api_version: 'manyforge.manager_command_response.v3',
      apply_generation: 1,
      apply_id: 1,
      candidate_projection_revision: null,
      error: null,
      ok: true,
      replay_status: 'accepted_new',
      request_key: '1'.repeat(32),
      state: 'pending',
    });
    expect(pending.state).toBe('pending');
    expect(pending.candidateProjectionRevision).toBeNull();

    const succeeded = parseManagerApplyResponse({
      api_version: 'manyforge.manager_command_response.v3',
      apply_generation: 1,
      apply_id: 1,
      candidate_projection_revision: projectionRevisionFixture(2),
      error: null,
      ok: true,
      replay_status: 'replayed_exact',
      request_key: '1'.repeat(32),
      state: 'succeeded',
    });
    expect(succeeded.state).toBe('succeeded');
    expect(succeeded.applyId).toBe(1);
    if (succeeded.state !== 'succeeded') {
      throw new Error('expected a succeeded Manager Apply receipt');
    }
    expect(succeeded.candidateProjectionRevision.scene_revision.revision_id)
      .toBe(2);
    expect(succeeded.requestKey).toBe('1'.repeat(32));
    // The request is named by its 32-hex key; the v1 request id and owner
    // epoch are refused.
    expect(() => parseManagerApplyResponse({
      ...succeededFixtureWithout(),
      request_key: 'request-1',
    })).toThrow(/request_key/);
    expect(() => parseManagerApplyResponse({
      ...succeededFixtureWithout(),
      request_id: 'request-1',
      request_owner_epoch: 'manager-owner-1',
    })).toThrow(/exactly/);
    function succeededFixtureWithout() {
      return {
        api_version: 'manyforge.manager_command_response.v3',
        apply_generation: 1,
        apply_id: 1,
        candidate_projection_revision: null,
        error: null,
        ok: true,
        replay_status: 'accepted_new',
        state: 'pending',
      };
    }
  });

  it('rejects obsolete, extra-field, and inconsistent Manager Apply receipts', () => {
    const obsolete = {
      api_version: 'manyforge.manager_command_response.v3',
      error: null,
      ok: true,
      request_key: '1'.repeat(32),
    };
    expect(() => parseManagerApplyResponse(obsolete)).toThrow(/exactly/);

    const extra = {
      api_version: 'manyforge.manager_command_response.v3',
      apply_generation: 1,
      apply_id: 1,
      candidate_projection_revision: null,
      error: null,
      ok: true,
      replay_status: 'accepted_new',
      request_key: '1'.repeat(32),
      state: 'pending',
      projection_status: 'pending',
    };
    expect(() => parseManagerApplyResponse(extra)).toThrow(/exactly/);

    const pendingWithCandidate = {
      ...extra,
      projection_status: undefined,
      candidate_projection_revision: projectionRevisionFixture(),
    };
    delete pendingWithCandidate.projection_status;
    expect(() => parseManagerApplyResponse(pendingWithCandidate)).toThrow(
      /null unless Apply succeeded/,
    );

    const succeededWithoutCandidate = {
      ...extra,
      projection_status: undefined,
      candidate_projection_revision: null,
      state: 'succeeded',
    };
    delete succeededWithoutCandidate.projection_status;
    expect(() => parseManagerApplyResponse(succeededWithoutCandidate)).toThrow(
      /projection revision while Apply has succeeded/,
    );

    const failedReceipt = {
      ...extra,
      projection_status: undefined,
      state: 'unknown_effect',
    };
    delete failedReceipt.projection_status;
    const failed = parseManagerApplyResponse(failedReceipt);
    expect(failed.state).toBe('unknown_effect');
  });

  it('parses durable Manager Apply progress and terminal failure exactly', () => {
    const base = {
      api_version: 'manyforge.manager_command_response.v3',
      apply_generation: 4,
      apply_id: 4,
      candidate_projection_revision: null,
      failure_acknowledgement: 'unavailable',
      error: null,
      failure: null,
      last_progress: {
        phase: 'runtime_converged',
        record_digest: `sha256:${'1'.repeat(64)}`,
      },
      ok: true,
      phase: 'runtime_converged',
      scene_initialization: 'preserve',
      prepared_activation: {
        captured_input_digest: `sha256:${'2'.repeat(64)}`,
        deployment_revision: `sha256:${'3'.repeat(64)}`,
        program_binding_id: `sha256:${'4'.repeat(64)}`,
        prepared_activation_id: `sha256:${'5'.repeat(64)}`,
      },
      request_key: '4'.repeat(32),
      state: 'pending',
    };
    expect(parseManagerApplyStatus(base).phase).toBe('runtime_converged');
    expect(parseManagerApplyStatus(base).failureAcknowledgement).toBe('unavailable');
    expect(() => parseManagerApplyStatus({
      ...base,
      failure_acknowledgement: 'available',
    })).toThrow(/before-effect failure/);
    const failedBeforeEffectRecord = {
      ...base,
      failure_acknowledgement: 'available',
      failure: {
        error: { code: 'apply_admission_failed', reason: null, details: {}, producer: 'kernel',
          cause: { code: 'stale_generation', reason: null, producer: 'kernel' } },
        effect_boundary: 'before_effect',
        effect_disposition: 'known',
        phase: 'runtime_converged',
      },
      state: 'failed',
    };
    const failedBeforeEffect = parseManagerApplyStatus(failedBeforeEffectRecord);
    expect(failedBeforeEffect.failureAcknowledgement).toBe('available');
    expect(parseManagerApplyStatus({
      ...failedBeforeEffectRecord,
      failure_acknowledgement: 'acknowledged',
    }).failureAcknowledgement).toBe('acknowledged');
    const missingAcknowledgementState = { ...base } as Record<string, unknown>;
    delete missingAcknowledgementState.failure_acknowledgement;
    expect(() => parseManagerApplyStatus(missingAcknowledgementState)).toThrow(/exactly/);
    expect(() => parseManagerApplyStatus({
      ...base,
      failure_acknowledgement: 'maybe',
    })).toThrow(/available, acknowledged, or unavailable/);
    expect(parseManagerApplyStatus({ ...base, scene_initialization: 'initialize' }).sceneInitialization).toBe('initialize');
    for (const purpose of [undefined, true, 'initialize_once']) {
      expect(() => parseManagerApplyStatus({ ...base, scene_initialization: purpose })).toThrow();
    }
    // A non-executable Program is reported by a null binding, not a failure.
    expect(parseManagerApplyStatus({
      ...base,
      prepared_activation: { ...base.prepared_activation, program_binding_id: null },
    }).preparedActivation.programBindingId).toBeNull();

    const failed = parseManagerApplyStatus({
      ...base,
      failure: {
        error: { code: 'runtime_initialization_failed', reason: null, details: {}, producer: 'kernel',
          cause: { code: 'stale_generation', reason: null, producer: 'kernel' } },
        effect_boundary: 'unknown',
        effect_disposition: 'unknown',
        phase: 'runtime_converged',
      },
      state: 'unknown_effect',
    });
    expect(failed.state).toBe('unknown_effect');
    // OD-188: the Manager ends an Apply with its own code in the existing
    // terminal state; no new state value.
    for (const code of ['apply_progression_failed']) {
      const ended = parseManagerApplyStatus({
        ...base,
        failure: {
          error: { code, reason: null, details: {}, producer: 'component_manager' },
          effect_boundary: 'unknown',
          effect_disposition: 'unknown',
          phase: 'runtime_converged',
        },
        state: 'unknown_effect',
      });
      expect(ended.state).toBe('unknown_effect');
      expect(ended.failure).toMatchObject({ error: { code }, effectDisposition: 'unknown' });
    }
    expect(failed.failure?.effectDisposition).toBe('unknown');
    expect(failed.failure).toMatchObject({
      error: { code: 'runtime_initialization_failed', producer: 'kernel',
        cause: { code: 'stale_generation', producer: 'kernel' } },
      effectBoundary: 'unknown',
    });
    expect(() => parseManagerApplyStatus({
      ...base,
      failure_acknowledgement: 'acknowledged',
      failure: {
        error: { code: 'runtime_initialization_failed', reason: null, details: {}, producer: 'kernel',
          cause: { code: 'stale_generation', reason: null, producer: 'kernel' } },
        effect_boundary: 'unknown',
        effect_disposition: 'unknown',
        phase: 'runtime_converged',
      },
      state: 'unknown_effect',
    })).toThrow(/available or acknowledged only/);
    expect(() => parseManagerApplyStatus({
      ...base,
      failure_acknowledgement: 'available',
      failure: {
        error: { code: 'planned_maintenance_initialization_failed', reason: null, details: {}, producer: 'component_manager' },
        effect_boundary: 'unknown',
        effect_disposition: 'known',
        phase: 'runtime_converged',
      },
      state: 'failed',
    })).toThrow(/available or acknowledged only/);
    expect(() => parseManagerApplyStatus({
      ...base,
      failure_acknowledgement: 'acknowledged',
      failure: {
        error: { code: 'planned_maintenance_initialization_failed', reason: null, details: {}, producer: 'component_manager' },
        effect_boundary: 'unknown',
        effect_disposition: 'known',
        phase: 'runtime_converged',
      },
      state: 'failed',
    })).toThrow(/available or acknowledged only/);
    // The typed cause is part of the closed failure record.
    expect(() => parseManagerApplyStatus({
      ...base,
      failure: {
        code: 'runtime_initialization_failed',
        effect_disposition: 'unknown',
        message: 'no typed cause',
        phase: 'runtime_converged',
      },
      state: 'unknown_effect',
    })).toThrow(/failure/);

    expect(() => parseManagerApplyStatus({
      ...base,
      failure: {
        error: { code: 'runtime_initialization_failed', reason: null, details: {}, producer: 'component_manager' },
        effect_boundary: 'unknown',
        effect_disposition: 'known',
        phase: 'runtime_converged',
      },
      state: 'unknown_effect',
    })).toThrow(/unknown/);
  });

  it('keeps the maximum visible scene projection parse bounded', () => {
    const scene = logicalSceneFixture();
    const snapshot = scene.snapshot as Record<string, unknown>;
    const fixture = (snapshot.objects as Record<string, unknown>[])[0];
    snapshot.objects = Array.from({ length: 4096 }, (_, index) => ({
      ...fixture,
      scene_resource_id: `part-${index.toString().padStart(4, '0')}`,
    }));

    const started = performance.now();
    const parsed = parseLogicalSceneProjection(scene);
    const elapsedMs = performance.now() - started;

    expect(parsed.snapshot?.objects).toHaveLength(4096);
    expect(elapsedMs).toBeLessThan(1500);
  });

  it('accepts structural and headless Composer health without inventing state', () => {
    const structural = parseHealthResponse({
      status: 'degraded',
      mode: 'structural_only',
      components: { runtime: 'unavailable' },
      runtimeAvailability: {
        code: 'runtime_unavailable',
        message: 'Runtime is unavailable.',
      },
      timestamp: 1,
    });
    const headless = parseHealthResponse({
      status: 'degraded',
      mode: 'headless_client',
      components: { runtime: 'degraded' },
      runtimeAvailability: null,
      headless: { schema_version: 'manyforge.headless_health.v1' },
      timestamp: 2,
    });

    expect(structural.runtimeAvailability).toEqual({
      code: 'runtime_unavailable',
      message: 'Runtime is unavailable.',
    });
    expect(structural.headless).toBeNull();
    expect(headless.mode).toBe('headless_client');
    expect(headless.runtimeAvailability).toBeNull();
  });

  it('parses the optional startup-project notice', () => {
    const health = {
      status: 'ok', mode: 'headless_client', components: {}, runtimeAvailability: null, timestamp: 1,
    };
    const notice = { path: '/p/cell.scenario', code: 'scenario_new_required', reason: null };
    expect(parseHealthResponse(health).startupScenarioNotice).toBeNull();
    expect(parseHealthResponse({ ...health, startup_scenario_notice: notice }).startupScenarioNotice).toEqual(notice);
    expect(parseHealthResponse({ ...health, startup_scenario_notice: { ...notice, reason: 'x' } })
      .startupScenarioNotice?.reason).toBe('x');
    expect(() => parseHealthResponse({ ...health, startup_scenario_notice: { ...notice, extra: 1 } }))
      .toThrow('health.startup_scenario_notice');
  });

  it('parses exact Manager status, graph, and diff identities', () => {
    const source = {
      available: true,
      freshness: 'fresh',
      known_gaps: [],
      projection_generation: 4,
      receiver_age_ns: 10,
      source_content_digest: 'sha256:' + 'a'.repeat(64),
      source_generation: 2,
      source_owner_id: 'component-manager.cell-a',
    };
    const statusWire = {
      schema_version: 'manyforge.manager_status_projection.v2',
      source,
      status: {
        api_version: 'manyforge.manager_source.v3',
        active: { alarm_resources: { resource_ids: ['robot-a.arm'] },
          canonical_empty: false,
          cell_graph: { cell_id: 'cell-a', components: [] },
          graph_revision: 'graph.1',
          retained_bundle_id: 'bundle.1',
          publication: {},
        },
        apply: {
          mutation_available: true,
          records: [managerApplyRecordFixture()],
          unavailable_reason_code: null,
        },
        cell_id: 'cell-a',
        manager_ready: true,
        runtime: {
          converged: true,
          desired_units: [],
          observed_units: [],
        },
      },
    };
    const status = parseManagerStatusProjection(statusWire);
    const graph = parseManagerGraphProjection({
      schema_version: 'manyforge.manager_graph_projection.v2',
      source,
      graph_revision: 'graph.1',
      retained_bundle_id: 'bundle.1',
      cell_graph: { cell_id: 'cell-a', components: [] },
    });
    const diff = parseManagerDiffProjection({
      schema_version: 'manyforge.manager_diff_projection.v2',
      source,
      converged: true,
      desired_units: [],
      observed_units: [],
    });

    expect(status.status.active.graphRevision).toBe('graph.1');
    expect(status.status.apply.records[0]?.request.requestKey).toBe(`c0${'3'.repeat(30)}`);
    expect(status.status.apply.records[0]?.phase).toBe('fence_held');
    expect(graph.retainedBundleId).toBe('bundle.1');
    expect(diff.converged).toBe(true);
    expect(status.status.runtime.outstandingExchanges).toBeUndefined();

    // OD-296 (a), OD-298 (a): what the Manager waits for, information only.
    const waiting = structuredClone(statusWire);
    (waiting.status.runtime as Record<string, unknown>).outstanding_exchanges = [
      { channel: 'management', exchange: 'scene_frame', peer: 'execution_host', since_ns: 1200 },
    ];
    expect(parseManagerStatusProjection(waiting).status.runtime.outstandingExchanges).toEqual([
      { peer: 'execution_host', channel: 'management', exchange: 'scene_frame', sinceNs: 1200 },
    ]);
    (waiting.status.runtime as Record<string, unknown>).outstanding_exchanges = [
      { channel: 'liveness', exchange: 'probe', peer: 'kernel', since_ns: 1 },
    ];
    expect(() => parseManagerStatusProjection(waiting)).toThrow();

    // OD-529: the Manager's own fault, omittable.
    expect(status.status.fault).toBeUndefined();
    const faulted = structuredClone(statusWire);
    (faulted.status as Record<string, unknown>).fault = {
      code: 'manager_descriptors_exhausted',
      details: {},
      producer: '',
      reason: 'process_descriptor_limit',
    };
    expect(parseManagerStatusProjection(faulted).status.fault).toEqual({
      code: 'manager_descriptors_exhausted',
      reason: 'process_descriptor_limit',
    });
    (faulted.status as Record<string, unknown>).fault = { code: 'manager_descriptors_exhausted' };
    expect(() => parseManagerStatusProjection(faulted)).toThrow();

    // OD-281: only the active configuration's record carries the receipt;
    // every other record carries null.
    const withoutReceipt = managerApplyRecordFixture();
    withoutReceipt.prepared_activation = null;
    statusWire.status.apply.records = [withoutReceipt];
    expect(parseManagerStatusProjection(statusWire).status.apply.records[0]?.phase)
      .toBe('fence_held');

    for (const receipt of [undefined, {}, {
      ...(managerApplyRecordFixture().prepared_activation as Record<string, unknown>),
      unexpected_field: true,
    }]) {
      const invalid = managerApplyRecordFixture();
      if (receipt === undefined) delete invalid.prepared_activation;
      else invalid.prepared_activation = receipt;
      statusWire.status.apply.records = [invalid];
      expect(() => parseManagerStatusProjection(statusWire)).toThrow();
    }

    const terminal = managerApplyRecordFixture();
    terminal.incomplete = false;
    terminal.phase = 'terminal';
    terminal.terminal_state = 'unknown_effect';
    statusWire.status.apply.records = [terminal];
    expect(
      parseManagerStatusProjection(statusWire).status.apply.records[0]
        ?.terminalState,
    ).toBe('unknown_effect');

    const malformed = managerApplyRecordFixture();
    malformed.phase = 'browser_waiting';
    statusWire.status.apply.records = [malformed];
    expect(() => parseManagerStatusProjection(statusWire)).toThrow(
      'a supported Manager Apply phase',
    );
  });

  it('accepts optional Manager component simulator rows and still rejects unknown keys', () => {
    const source = {
      available: true,
      freshness: 'fresh',
      known_gaps: [],
      projection_generation: 4,
      receiver_age_ns: 10,
      source_content_digest: 'sha256:' + 'a'.repeat(64),
      source_generation: 2,
      source_owner_id: 'component-manager.cell-a',
    };
    const rows = [{ controllable_component_id: 'arm', simulator: 'none' }];
    const active = {
      alarm_resources: { resource_ids: [] },
      canonical_empty: false,
      cell_graph: { cell_id: 'cell-a', components: [] },
      graph_revision: 'graph.1',
      retained_bundle_id: 'bundle.1',
      publication: {},
    };
    const status = (activeWire: Record<string, unknown>) => ({
      schema_version: 'manyforge.manager_status_projection.v2',
      source,
      status: {
        api_version: 'manyforge.manager_source.v3',
        active: activeWire,
        apply: { mutation_available: true, records: [], unavailable_reason_code: null },
        cell_id: 'cell-a',
        manager_ready: true,
        runtime: { converged: true, desired_units: [], observed_units: [] },
      },
    });
    const graph = {
      schema_version: 'manyforge.manager_graph_projection.v2',
      source,
      graph_revision: 'graph.1',
      retained_bundle_id: 'bundle.1',
      cell_graph: { cell_id: 'cell-a', components: [] },
    };

    for (const activeWire of [active, { ...active, component_simulator_dependencies: rows }]) {
      expect(parseManagerStatusProjection(status(activeWire)).status.active.graphRevision)
        .toBe('graph.1');
    }
    for (const graphWire of [graph, { ...graph, component_simulator_dependencies: rows }]) {
      expect(parseManagerGraphProjection(graphWire).retainedBundleId).toBe('bundle.1');
    }
    expect(() => parseManagerStatusProjection(status({ ...active, unexpected: true })))
      .toThrow('managerStatus.status.active');
    expect(() => parseManagerGraphProjection({ ...graph, unexpected: true }))
      .toThrow('managerGraph');
  });

  it('accepts exact runtime and four-state alarm snapshots', () => {
    const runtime = parseHeadlessRuntimeSnapshot(runtimeSnapshotFixture());
    const alarms = parseOperatorAlarmSnapshot(alarmSnapshotFixture());

    expect(runtime.sections.logicalScene.sourceOwnerId).toBe('source-owner');
    expect(alarms.alarms[0]?.lifecycleState).toBe('active_unacknowledged');
    expect(alarms.unacknowledgedMembership[0]?.recordRevision).toBe(3);
    expect(alarms.motionAttentionMembership).toEqual([]);
  });

  it('parses the complete motion-attention membership with each canonical subject', () => {
    const wire = alarmSnapshotFixture();
    wire.motion_attention_membership = [{
      activation_id: 'activation-2',
      condition_id: 'condition-2',
      definition_id: 'manyforge.motion.runtime_collision',
      lifecycle_state: 'returned_unacknowledged',
      record_revision: 4,
      subject: {
        resource_ids: ['robot.joint_1'],
        subject_id: 'operation-1',
        subject_kind: 'operation',
      },
    }];
    expect(parseOperatorAlarmSnapshot(wire).motionAttentionMembership).toEqual([{
      conditionId: 'condition-2',
      activationId: 'activation-2',
      recordRevision: 4,
      lifecycleState: 'returned_unacknowledged',
      definitionId: 'manyforge.motion.runtime_collision',
      subject: { subjectKind: 'operation', subjectId: 'operation-1', resourceIds: ['robot.joint_1'] },
    }]);
    delete wire.motion_attention_membership;
    expect(() => parseOperatorAlarmSnapshot(wire)).toThrow(/motion_attention_membership/);
  });

  it('rejects unsafe fence numbers and unknown alarm lifecycle values', () => {
    const runtime = runtimeSnapshotFixture();
    runtime.projection_generation = Number.MAX_SAFE_INTEGER + 1;
    expect(() => parseHeadlessRuntimeSnapshot(runtime)).toThrow(
      'runtime.projection_generation must be a non-negative safe integer',
    );

    const alarms = alarmSnapshotFixture();
    const [record] = alarms.alarms as Record<string, unknown>[];
    record.lifecycle_state = 'cleared';
    expect(() => parseOperatorAlarmSnapshot(alarms)).toThrow(
      'a supported four-state alarm lifecycle value',
    );
  });

  it('accepts the bounded historian page and validates event schema identity', () => {
    const wire = {
      schema_version: 'manyforge.historian_summary_page.v3',
      time_window: { start_utc_ns: null, end_utc_ns: null },
      retention: null,
      events: [{
        sequence: 7,
        application_start_id: '3f9a0000000000a1',
        event: {
          schema_version: 'manyforge.historian_event_summary.v4',
          condition_severity: 'ERROR',
          occurred_at_utc_ns: '1785931200000000000',
          clock_owner: 'headless:test-epoch',
          wall_clock_regressed: false,
          event_id: 'event-1',
          component: 'manyforge.alarm',
          event_type: 'operator_alarm_activated',
          severity: 'INFO',
          occurred_at_ns: '9007199254740992',
          occurred_at_wall: '2026-08-05T12:00:00Z',
          program_run_id: null,
          operation_id: null,
          condition_id: 'condition-1',
        },
      }],
      next_before_sequence: null,
      oldest_kept_sequence: null, next_after_sequence: null, gap: null,
      truncated: false,
    };
    const page = parseHistorianPage(wire);
    expect(parseHistorianPage({ ...wire, events: [], truncated: true,
      oldest_kept_sequence: 4, next_after_sequence: 12, gap: "history_cursor_expired",
    })).toMatchObject({ oldestKeptSequence: 4, nextAfterSequence: 12, gap: "history_cursor_expired" });
    expect(() => parseHistorianPage({ ...wire, gap: "unknown" })).toThrow();

    expect(page.events[0]?.event.eventType).toBe('operator_alarm_activated');
    expect(page.events[0]?.sequence).toBe(7);
    // Each row names the start it belongs to.
    expect(page.events[0]?.applicationStartId).toBe('3f9a0000000000a1');
    const attempt = structuredClone(wire);
    const event = attempt.events[0]!.event;
    Object.assign(event, { event_type: 'program_node_attempt_finished', program_run_id: '3' });
    const older = parseHistorianPage(attempt).events[0]!.event;
    expect(older).not.toHaveProperty('subject');
    expect(older).not.toHaveProperty('outcome');
    const failed = { subject: 'planning.plan_pick_sequence', outcome: 'failed' };
    Object.assign(event, failed);
    expect(parseHistorianPage(attempt).events[0]!.event).toMatchObject(failed);
    for (const invalid of [{ subject: null }, { subject: '' }, { outcome: null }, { outcome: 'refused' }]) {
      Object.assign(event, failed, invalid);
      expect(() => parseHistorianPage(attempt)).toThrow(/subject|outcome/);
    }
    for (const start of [undefined, 'start.1', '0000000000000000']) {
      const row = structuredClone(wire);
      (row.events[0] as Record<string, unknown>).application_start_id = start;
      expect(() => parseHistorianPage(row)).toThrow();
    }
    expect(() => parseHistorianPage({ ...wire, payload: {} })).toThrow();
    const eventWithPayload = structuredClone(wire);
    (eventWithPayload.events[0]!.event as Record<string, unknown>).payload = {};
    expect(() => parseHistorianPage(eventWithPayload)).toThrow();
    const numericTimestamp = structuredClone(wire);
    (numericTimestamp.events[0]!.event as Record<string, unknown>).occurred_at_ns = 123;
    expect(() => parseHistorianPage(numericTimestamp)).toThrow(
      'must be a string',
    );
    const noncanonicalTimestamp = structuredClone(wire);
    (noncanonicalTimestamp.events[0]!.event as Record<string, unknown>)
      .occurred_at_ns = '0123';
    expect(() => parseHistorianPage(noncanonicalTimestamp)).toThrow(
      'a canonical nonnegative int64 decimal string',
    );
    const operationEvent = structuredClone(wire);
    // The summary sends both ids as decimal text, as the live History does.
    Object.assign(operationEvent.events[0]!.event, { program_run_id: '3', operation_id: '62' });
    expect(parseHistorianPage(operationEvent).events[0]?.event).toMatchObject({
      programRunId: 3, operationId: 62,
    });
    for (const id of [3, '03', '0', '9007199254740993']) {
      const invalid = structuredClone(wire);
      Object.assign(invalid.events[0]!.event, { program_run_id: id });
      expect(() => parseHistorianPage(invalid)).toThrow(/program_run_id/);
    }
    const textIds = structuredClone(wire);
    Object.assign(textIds.events[0]!.event, { operation_id: 'operation.1.7' });
    expect(() => parseHistorianPage(textIds)).toThrow();
    // The record's typed error: code and reason are omittable, never null.
    expect(page.events[0]?.event).not.toHaveProperty('code');
    expect(page.events[0]?.event).not.toHaveProperty('reason');
    const typed = structuredClone(wire);
    Object.assign(typed.events[0]!.event, { code: 'planning_failed', reason: 'no_solution' });
    expect(parseHistorianPage(typed).events[0]?.event).toMatchObject({
      code: 'planning_failed', reason: 'no_solution',
    });
    const codeOnly = structuredClone(wire);
    Object.assign(codeOnly.events[0]!.event, { code: 'planning_failed' });
    expect(parseHistorianPage(codeOnly).events[0]?.event).not.toHaveProperty('reason');
    for (const absent of [{ code: null }, { reason: null }, { code: '' }, { code: 7 }]) {
      const invalid = structuredClone(wire);
      Object.assign(invalid.events[0]!.event, absent);
      expect(() => parseHistorianPage(invalid)).toThrow();
    }
  });

  it('accepts typed exact historian detail availability unions', () => {
    const detail = parseHistorianDetail({
      schema_version: 'manyforge.historian_detail.v3',
      sequence: 7,
      event: {
        schema_version: 'manyforge.historian_event.v3',
        event_id: 'event-1',
        component: 'manyforge.execution',
        event_type: 'operation_updated',
        severity: 'INFO',
        occurred_at_ns: '9007199254740992',
        occurred_at_wall: '2026-08-05T12:00:00Z',
        payload: {},
      },
      sections: {
        incident: { available: false, reason: 'not an incident', value: null },
        execution_digest: { available: true, reason: null, value: { operation_id: 'op.1' } },
        blackboard: { available: false, reason: 'not published', value: null },
        latency: { available: false, reason: 'not published', value: null },
      },
    });
    expect(detail.sequence).toBe(7);
    expect(detail.sections.executionDigest.available).toBe(true);
    expect(() => parseHistorianDetail({
      ...detail,
      schema_version: 'manyforge.historian_detail.v3',
    })).toThrow();
  });
});

describe('addressed Robot Control parsers', () => {
  const sceneRevision = {
    scene_id: 'scene-1',
    revision_id: 3,
    content_hash: 'sha256:scene',
  };

  it('requires the backend-owned operation residency fact', () => {
    const response = {
      ok: true,
      command: 'read',
      resident: true,
      operation: {
        operation_id: 1,
        operation_revision: 4,
        state: 'completed',
        participants: [{
          payload_kind: 'motion', progress: 1, terminal_error: null,
          control_binding_id: 'binding-1', control_binding_revision: `sha256:${'a'.repeat(64)}`,
        }],
        stop_event_id: null,
      },
    };
    expect(parseOperationObservation(response).resident).toBe(true);
    expect(parseOperationObservation({
      ...response, operation: { ...response.operation, stop_event_id: 7 },
    }).stopEventId).toBe(7);

    const missing = structuredClone(response) as Record<string, unknown>;
    delete missing.resident;
    expect(() => parseOperationObservation(missing)).toThrow();

    for (const binding of [
      { control_binding_id: null, control_binding_revision: null },
      { control_binding_id: 'binding-1', control_binding_revision: null },
      { control_binding_id: undefined, control_binding_revision: undefined },
    ]) {
      const participant = { ...response.operation.participants[0], ...binding };
      expect(() => parseOperationObservation({
        ...response, operation: { ...response.operation, participants: [participant] },
      })).toThrow();
    }
  });

  it('parses a runtime-scale reason as the owner\'s typed error (live regression)', () => {
    const control = {
      active_control_configuration_generation: null,
      active_control_configuration_id: null,
      active_operation_id: null,
      active_operation_revision: null,
      active_operation_scale_generation: null,
      application_state: null,
      control_binding_id: null,
      control_binding_revision: null,
      control_domain_id: null,
      control_domain_revision: null,
      control_generation: 0,
      effective_scale: null,
      frozen: false,
      reason: {
        code: 'invalid_state_transition', details: {}, producer: 'kernel',
        reason: 'runtime_route_configuration_not_ready',
      },
      requested_scale: 1,
      scaling_domain_id: null,
      selector: { component_id: 'robot', program_binding_id: 'binding-program-1', command_target_id: 'arm' },
      supported: false,
    };
    const status = parseRuntimeScaleControlStatus({
      api_version: 'manyforge.execution_command_response.v8',
      command: 'get_runtime_scale_control', ok: true, runtime_scale_control: control,
    });
    expect(status.reason).toMatchObject({
      code: 'invalid_state_transition', producer: 'kernel',
      reason: 'runtime_route_configuration_not_ready',
    });
    // The retired {code, details, message} form is refused.
    expect(() => parseRuntimeScaleControlStatus({
      api_version: 'manyforge.execution_command_response.v8',
      command: 'get_runtime_scale_control', ok: true,
      runtime_scale_control: { ...control, reason: { code: 'x', details: {}, message: 'text' } },
    })).toThrow();
  });

  it('parses the persistent runtime-scale control without making its operation evidence routable', () => {
    const selector = {
      component_id: 'robot',
      program_binding_id: 'binding-program-1',
      command_target_id: 'arm',
    };
    const status = parseRuntimeScaleControlStatus({
      api_version: 'manyforge.execution_command_response.v8',
      command: 'get_runtime_scale_control',
      ok: true,
      runtime_scale_control: {
        active_control_configuration_generation: 1,
        active_control_configuration_id: 'active-1',
        active_operation_id: 1,
        active_operation_revision: 5,
        active_operation_scale_generation: 2,
        application_state: 'applied',
        control_binding_id: 'binding-1',
        control_binding_revision: 'revision-1',
        control_domain_id: 'domain-1',
        control_domain_revision: 'revision-1',
        control_generation: 3,
        effective_scale: 0.45,
        frozen: false,
        reason: null,
        requested_scale: 0.5,
        scaling_domain_id: 'scale-1',
        selector,
        supported: true,
      },
    });
    expect(status).toMatchObject({
      selector: {
        componentId: 'robot',
        programBindingId: 'binding-program-1',
        commandTargetId: 'arm',
      },
      controlGeneration: 3,
      requestedScale: 0.5,
      activeOperationId: 1,
      activeOperationScaleGeneration: 2,
    });

    const accepted = parseRuntimeScaleControlAccepted({
      accepted: {
        accepted_at_ns: 123,
        active_operation_id: 1,
        active_operation_revision: 5,
        active_operation_scale_generation: 3,
        control_generation: 4,
        replay_status: 'accepted_new',
        request_key: 'b'.repeat(32),
        requested_scale: 0.25,
        selector,
      },
      api_version: 'manyforge.execution_command_response.v8',
      command: 'set_runtime_scale_control',
      ok: true,
    });
    expect(accepted).toMatchObject({
      controlGeneration: 4,
      requestedScale: 0.25,
      activeOperationId: 1,
    });
  });

  it('parses synchronized runtime-scale status only when its member set and scopes agree', () => {
    const selector = {
      program_binding_id: 'binding-program-1',
      group_targets: [
        { component_id: 'robot', command_target_id: 'arm' },
        { component_id: 'robot', command_target_id: 'gripper' },
      ],
    };
    const member = (command_target_id: string) => ({
      active_control_configuration_generation: 1,
      active_control_configuration_id: `active-${command_target_id}`,
      control_binding_id: `binding-${command_target_id}`,
      control_binding_revision: 'revision-1',
      control_domain_id: `domain-${command_target_id}`,
      control_domain_revision: 'revision-1',
      scaling_domain_id: `scale-${command_target_id}`,
      component_id: 'robot', command_target_id,
    });
    const memberFor = (component_id: string, command_target_id: string) => ({
      ...member(command_target_id), component_id, command_target_id,
    });
    const response = {
      api_version: 'manyforge.execution_command_response.v8', command: 'get_runtime_scale_control', ok: true,
      runtime_scale_control: {
        active_control_configuration_generation: null, active_control_configuration_id: null,
        active_operation_id: null, active_operation_revision: null, active_operation_scale_generation: null,
        application_state: null, control_binding_id: null, control_binding_revision: null,
        control_domain_id: null, control_domain_revision: null, control_generation: 1,
        effective_scale: null, frozen: false, reason: null, requested_scale: 0.5,
        scaling_domain_id: null, selector, supported: true,
        group_members: [
          member('arm'), member('gripper'),
        ],
      },
    };
    expect(parseRuntimeScaleControlStatus(response).selector).toEqual({
      kind: 'group', programBindingId: 'binding-program-1',
      groupTargets: [
        { componentId: 'robot', commandTargetId: 'arm' },
        { componentId: 'robot', commandTargetId: 'gripper' },
      ],
    });
    expect(parseRuntimeScaleControlAccepted({
      accepted: {
        accepted_at_ns: 123, active_operation_id: null, active_operation_revision: null,
        active_operation_scale_generation: null, control_generation: 2,
        replay_status: 'accepted_new', request_key: 'c'.repeat(32), requested_scale: 0.25,
        selector,
      },
      api_version: 'manyforge.execution_command_response.v8',
      command: 'set_runtime_scale_control', ok: true,
    }).selector).toMatchObject({ kind: 'group', programBindingId: 'binding-program-1' });
    expect(() => parseRuntimeScaleControlStatus({
      ...response,
      runtime_scale_control: {
        ...response.runtime_scale_control,
        group_members: [member('arm'), member('arm')],
      },
    })).toThrow();
    expect(() => parseRuntimeScaleControlStatus({
      ...response,
      runtime_scale_control: {
        ...response.runtime_scale_control,
        group_members: [member('arm'), member('other')],
      },
    })).toThrow();
    expect(() => parseRuntimeScaleControlStatus({
      ...response,
      runtime_scale_control: {
        ...response.runtime_scale_control,
        selector: {
          program_binding_id: 'binding-program-1',
          group_targets: [
            { component_id: 'a', command_target_id: 'bc' },
            { component_id: 'ab', command_target_id: 'c' },
          ],
        },
        group_members: [
          memberFor('a', 'bc'), memberFor('ab', 'c'),
        ],
      },
    })).not.toThrow();
    expect(() => parseRuntimeScaleControlStatus({
      ...response,
      runtime_scale_control: {
        ...response.runtime_scale_control,
        selector: {
          ...selector,
          program_binding_id: 'x'.repeat(257),
        },
      },
    })).toThrow();
    expect(() => parseRuntimeScaleControlStatus({
      ...response,
      runtime_scale_control: {
        ...response.runtime_scale_control,
        group_members: [{
          ...member('arm'), active_control_configuration_generation: -1,
        }, member('gripper')],
      },
    })).toThrow();
    expect(() => parseRuntimeScaleControlStatus({
      ...response,
      runtime_scale_control: {
        ...response.runtime_scale_control,
        group_members: [{
          ...member('arm'), control_domain_id: '',
        }, member('gripper')],
      },
    })).toThrow();
  });

  it('accepts source-local limits and exactly one matching observation', () => {
    const exactRevision = `sha256:${'a'.repeat(64)}`;
    // This parser fixture uses direct identities throughout; it does not assert
    // that either direct frame ID corresponds to a legacy frame role.
    const directFrame = (frameId: string) => ({ component_id: 'robot-a', frame_id: frameId });
    const directTarget = (commandTargetId: string, componentId = 'robot-a') => ({
      component_id: componentId, command_target_id: commandTargetId,
    });
    const directEntry = (commandTargetId: string, frameId: string) => ({
      target: directTarget(commandTargetId), frame: directFrame(frameId),
    });
    const contracts = {
      command_schema: null,
      control_path: {
        control_binding_id: 'binding-1',
        control_binding_revision: exactRevision,
        control_interface_contract_id: 'interface-1',
        control_interface_revision: exactRevision,
        controller_topology_id: 'topology-1',
        stop_evidence_policy_id: 'stop-policy-1',
        stop_evidence_policy_revision: exactRevision,
        topology_revision: exactRevision,
      },
      operation_capability_definition_revision: exactRevision,
      operation_capability_id: 'execution.trajectory.execute',
      supporting_providers: [{
        capability_definition_revision: exactRevision,
        capability_id: 'planning.motion.joint_goal',
        capability_provider_binding_id: 'provider-binding-1',
        capability_provider_binding_revision: exactRevision,
        provider_manifest_id: 'provider-1',
        provider_manifest_revision: exactRevision,
      }],
    };
    const response = {
      ok: true,
      command: 'status',
      status: {
        application_start_id: 'owner-1',
        cell_id: 'cell-1',
        active_publication_generation: 1,
        cell_stop_action: {
          available: true,
          last_completed: null,
          last_event_id: 4,
          unavailable_reason: null,
        },
        graph_revision: 'sha256:graph',
        retained_bundle_id: 'sha256:bundle',
        direct_control: {
          controllable_component_id: 'robot-a',
          command_target_id: 'arm',
          base_frame: directFrame('direct.base-frame'),
          frames: [directFrame('direct.base-frame'), directFrame('direct.tcp-frame')],
          target: directTarget('arm'),
          tcp_frame: directFrame('direct.tcp-frame'),
          active_tcp: { entry: directEntry('arm', 'direct.tcp-frame'), display: 'robot-a.tcp',
            registration_generation: 1, sequence: 0 },
          operation_capability_id: 'execution.trajectory.execute',
          planning_capability_ids: ['planning.motion.joint_goal'],
          program_revision: 'sha256:program',
          program_binding_id: 'sha256:binding',
          observed_state: {
            complete: true,
            current_tcp_pose: {
              position_m: { x_m: 0, y_m: 0, z_m: 0.4 },
              orientation: { x: 0, y: 0, z: 0, w: 1 },
            },
            positions_rad: [0.2],
            sequence: 7,
            source_epoch: 'source-1',
            source_joint_names: ['joint1'],
            tcp_poses: [{
              entry: directEntry('arm', 'direct.tcp-frame'),
              pose: {
                position_m: { x_m: 0.1, y_m: 0.2, z_m: 0.3 },
                orientation: { x: 0, y: 0, z: 0, w: 1 },
              },
            }],
          },
          joints: [{
            source_joint_name: 'joint1',
            min_position_rad: -1,
            max_position_rad: 1,
            max_velocity_rad_s: 2,
            max_acceleration_rad_s2: null,
          }],
          target_descriptor: {
            schema_version: 'manyforge.manual_control_motion_descriptor.v8',
            ordinary_jerk: null,
            controllable_component_id: 'robot-a',
            end_effector_component_id: null,
            command_target_id: 'arm',
            target: directTarget('arm'),
            frames: [
              { reference: directFrame('direct.base-frame'), compiled_frame_name: 'base_link', model_instance_id: 'robot-model', model_revision: exactRevision },
              { reference: directFrame('direct.tcp-frame'), compiled_frame_name: 'tool0', model_instance_id: 'robot-model', model_revision: exactRevision },
            ],
            tcps: [{
              entry: directEntry('arm', 'direct.tcp-frame'),
              display: 'robot-a.tcp', default: true,
              mounted_here: true, mounted_elsewhere: false,
              frame: { reference: directFrame('direct.tcp-frame'), compiled_frame_name: 'tool0',
                model_instance_id: 'robot-model', model_revision: exactRevision },
              contact_body_role_ids: [],
            }],
            joints: [{
              compiled_joint_name: 'robot-a__joint1',
              source_joint_name: 'joint1',
              min_position_rad: -1,
              max_position_rad: 1,
              max_velocity_rad_s: 2,
              max_acceleration_rad_s2: null,
              unit: 'rad',
            }],
            operational_joint_limits: [{
              source_joint_name: 'joint1',
              model_max_velocity_rad_s: 2,
              model_max_acceleration_rad_s2: null,
              deployment_max_velocity_rad_s: 1.5,
              deployment_max_acceleration_rad_s2: 2.5,
              deployment_max_jerk_rad_s3: 10,
              effective_max_velocity_rad_s: 1.5,
              effective_max_acceleration_rad_s2: 2.5,
              effective_max_jerk_rad_s3: 10,
            }],
            operational_limit: null,
            contracts,
          },
        },
        direct_control_gripper: {
          command_schema_id: 'gripper.command_position',
          command_schema_revision: exactRevision,
          command_target_id: 'gripper',
          controllable_component_id: 'robot-a',
          target: directTarget('gripper'),
          observed_state: {
            complete: true,
            position: { kind: 'linear_m', value_m: 0.02 },
            sequence: 8,
            source_coordinate_name: 'finger_joint',
            source_epoch: 'gripper-source-1',
          },
          operation_capability_id: 'tool.gripper.command',
          program_binding_id: 'sha256:gripper-binding',
          program_revision: 'sha256:gripper-program',
          resource: {
            coordinate_kind: 'linear_m',
            max_position: 0.04,
            min_position: 0,
            source_coordinate_name: 'finger_joint',
            source_kind: 'model_role',
          },
          target_descriptor: {
            schema_version: 'manyforge.manual_control_gripper_descriptor.v5',
            controllable_component_id: 'robot-a',
            command_target_id: 'gripper',
            target: directTarget('gripper'),
            description: 'Test gripper',
            command_kind: 'gripper_position',
            actuation_kind: 'position_commanded',
            output_mode: 'commanded',
            transport_kind: 'resolved_binding',
            control_interface_contract_id: 'interface-1',
            state_authority_id: 'state.gripper',
            state_authority_class: 'measured',
            completion_policy: 'goal_fenced_target_reached',
            grasp_confirmation_policy: 'binding_feedback_required',
            source_group_name: 'gripper',
            source_coordinate_name: 'finger_joint',
            source_kind: 'model_role',
            coordinate_kind: 'linear_m',
            unit: 'm',
            min_position: 0,
            max_position: 0.04,
            open_state_ref: 'open',
            closed_state_ref: 'closed',
            command_duration_s: 0.5,
            grip_body_links: ['finger_link'],
            mount_frame: 'tool0',
            attach_frame: 'tool0',
            tcp_frame: 'tool0',
            auxiliary_frames: [],
            mimic_followers: [],
            named_presets: [{
              name: 'open',
              master_position: 0.04,
              coordinates: [{ source_coordinate_name: 'finger_joint', position: 0.04 }],
            }, {
              name: 'closed',
              master_position: 0,
              coordinates: [{ source_coordinate_name: 'finger_joint', position: 0 }],
            }],
            contracts: {
              ...contracts,
              command_schema: {
                command_schema_id: 'gripper.command_position',
                command_schema_revision: exactRevision,
              },
              operation_capability_id: 'tool.gripper.command',
              supporting_providers: [],
            },
          },
        },
        observed_targets: [],
      },
    };
    // execution_identity.v3: runtime identity only.
    const identity = {
      active_publication_generation: 1,
      cell_id: 'cell-1',
      control_management_mode: 'component_lifecycle',
      graph_revision: 'sha256:graph',
      application_start_id: 'owner-1',
      retained_bundle_id: 'sha256:bundle',
      schema_version: 'manyforge.execution_identity.v3',
    };
    const parsedIdentity = parseExecutionIdentity({
      command: 'identity', identity, ok: true,
      api_version: 'manyforge.execution_command_response.v8',
    });
    expect(parsedIdentity.applicationStartId).toBe('owner-1');
    expect(parsedIdentity.controlManagementMode).toBe('component_lifecycle');
    // The Scene revision is not part of the execution identity.
    expect(parsedIdentity).not.toHaveProperty('sceneRevision');
    // v1's primary-target and Program fields are gone, not nulled.
    expect(() => parseExecutionIdentity({
      command: 'identity',
      identity: { ...identity, motion_target_role_id: 'command_target' },
      ok: true,
      api_version: 'manyforge.execution_command_response.v8',
    })).toThrow(/exactly/);
    expect(() => parseExecutionIdentity({
      command: 'identity',
      identity: { ...identity, schema_version: 'manyforge.execution_identity.v2' },
      ok: true,
      api_version: 'manyforge.execution_command_response.v8',
    })).toThrow(/execution_identity.v3/);

    const {
      observed_state: observedMotion,
      ...motionTarget
    } = structuredClone(response.status.direct_control);
    const {
      observed_state: observedGripper,
      ...gripperTarget
    } = structuredClone(response.status.direct_control_gripper);
    // One wire target row: key fields out, binding fields in manual_control.
    const wireTarget = (target: Record<string, unknown>, presentation: string) => {
      const fields = { ...target };
      delete fields.controllable_component_id;
      delete fields.active_tcp;
      const {
        command_target_id: commandTargetId,
        operation_capability_id: operationCapabilityId,
        program_binding_id: programBindingId,
        program_revision: programRevision,
        ...command
      } = fields;
      return {
        command: {
          ...command,
          manual_control: {
            program_binding_id: programBindingId,
            program_revision: programRevision,
          },
        },
        command_target_id: commandTargetId,
        operation_capability_id: operationCapabilityId,
        presentation,
      };
    };
    const byTargetKey = (rows: Array<Record<string, unknown>>) => [...rows].sort((left, right) => (
      JSON.stringify([left.command_target_id, left.operation_capability_id])
        < JSON.stringify([right.command_target_id, right.operation_capability_id]) ? -1 : 1));
    const eligible = { command_eligible: true, reason: null };
    const targetsV4 = (components: unknown[]) => ({
      api_version: 'manyforge.execution_command_response.v8',
      command: 'targets',
      identity,
      ok: true,
      targets: { components, schema_version: 'manyforge.execution_targets.v5' },
    });
    const observedRow = (
      target: Record<string, unknown>,
      kind: string,
      observed: unknown,
    ) => ({
      command_target_id: target.command_target_id,
      controllable_component_id: target.controllable_component_id,
      observed: observed === null ? null : { kind, ...(observed as Record<string, unknown>) },
      operation_capability_id: target.operation_capability_id,
      ...(kind === 'joint_positions' ? { active_tcp: target.active_tcp } : {}),
    });
    const runtimeScale = {
      active_control_configuration_generation: 1,
      active_control_configuration_id: 'active-1',
      active_operation_id: null,
      active_operation_revision: null,
      active_operation_scale_generation: null,
      application_state: null,
      control_binding_id: 'binding-1',
      control_binding_revision: exactRevision,
      control_domain_id: 'domain-1',
      control_domain_revision: exactRevision,
      control_generation: 0,
      effective_scale: null,
      frozen: false,
      reason: null,
      requested_scale: 1,
      scaling_domain_id: 'scale-1',
      selector: {
        component_id: 'robot-a',
        program_binding_id: 'sha256:binding',
        command_target_id: 'arm',
      },
      supported: true,
    };
    const controlV8 = (
      observedTargets: unknown[],
      runtimeScaleControl: unknown = runtimeScale,
    ): { control_state: Record<string, unknown> } & Record<string, unknown> => ({
      api_version: 'manyforge.execution_command_response.v8',
      command: 'control_state',
      control_state: {
        cell_stop_action: response.status.cell_stop_action,
        manual_operations: [] as unknown[],
        observed_targets: observedTargets,
        runtime_scale_control: runtimeScaleControl,
        schema_version: 'manyforge.execution_control_state.v8',
      },
      identity,
      ok: true,
    });
    type WireRow = Record<string, unknown>;
    // The execution_status.v4 wire composition (identity, targets.v5,
    // control_state.v8 of one owner snapshot, and the per-robot check
    // counts) of a fixture that lists its addressed targets in the internal
    // layout.
    const composed = (fixture: { status: WireRow }) => {
      const source = fixture.status;
      const rowsAt = (list: unknown, single: unknown) => (
        list === undefined ? (single === null ? [] : [single]) : list) as WireRow[];
      const motions = rowsAt(source.direct_control_targets, source.direct_control);
      const grippers = rowsAt(
        source.direct_control_gripper_targets,
        source.direct_control_gripper,
      );
      const withoutObservation = (source: WireRow) => {
        const row = { ...source };
        delete row.observed_state;
        delete row.active_tcp;
        return row;
      };
      const componentIds = [...new Set([...motions, ...grippers]
        .map((row) => row.controllable_component_id as string))].sort();
      return {
        api_version: 'manyforge.execution_command_response.v8',
        command: 'status',
        ok: true,
        status: {
          control_state: {
            cell_stop_action: source.cell_stop_action,
            manual_operations: [] as unknown[],
            observed_targets: [
              ...motions.map((row) => observedRow(row, 'joint_positions', row.observed_state)),
              ...grippers.map((row) => observedRow(row, 'coordinate', row.observed_state)),
            ],
            runtime_scale_control: motions.length === 0 ? null : runtimeScale,
            schema_version: 'manyforge.execution_control_state.v8',
          },
          identity,
          runtime_collision_checks: componentIds.map((componentId) => ({
            check_period_ns: 50_000_000,
            checks_late: 0,
            checks_run: 0,
            controllable_component_id: componentId,
            periods_skipped: 0,
          })),
          schema_version: 'manyforge.execution_status.v4',
          targets: {
            components: componentIds.map((componentId) => ({
              availability: eligible,
              controllable_component_id: componentId,
              targets: byTargetKey([
                ...motions
                  .filter((row) => row.controllable_component_id === componentId)
                  .map((row) => wireTarget(withoutObservation(row), 'motion')),
                ...grippers
                  .filter((row) => row.controllable_component_id === componentId)
                  .map((row) => wireTarget(withoutObservation(row), 'gripper')),
              ]),
            })),
            schema_version: 'manyforge.execution_targets.v5',
          },
        },
      };
    };
    const status = parseExecutionOwnerStatus(composed(response));
    expect(status.directControl!.baseFrameRoleId).toBe('direct.base-frame');
    expect(status.directControl!.targetDescriptor.endEffectorComponentId).toBeNull();
    const selectedTool = structuredClone(response);
    Object.assign(selectedTool.status.direct_control, {
      tcp_frame: null,
      active_tcp: { entry: null, display: null, registration_generation: 1, sequence: 0 },
    });
    Object.assign(selectedTool.status.direct_control.observed_state, { current_tcp_pose: null });
    selectedTool.status.direct_control.target_descriptor.tcps[0].default = false;
    // The fixture's inferred row type has a null End-effector component.
    Object.assign(selectedTool.status.direct_control.target_descriptor, { end_effector_component_id: 'lite_gripper' });
    expect(parseExecutionOwnerStatus(composed(selectedTool)).directControl!
      .targetDescriptor.endEffectorComponentId).toBe('lite_gripper');
    expect(status.observedMotion!.sourceJointNames).toEqual(['joint1']);
    expect(status.observedMotion!.positionsRad).toEqual([0.2]);
    expect(status.observedMotion!.currentTcpPose!.position_m.z_m).toBe(0.4);
    expect(status.observedGripper?.position).toBe(0.02);
    expect(status.cellStopAction.lastEventId).toBe(4);
    expect(status.cellStopAction.lastCompleted).toBeNull();
    expect(status.directControl!.targetDescriptor.operationalJointLimits[0])
      .toMatchObject({
        deploymentMaxVelocityRadS: 1.5,
        effectiveMaxVelocityRadS: 1.5,
        effectiveMaxAccelerationRadS2: 2.5,
        effectiveMaxJerkRadS3: 10,
      });
    // A missing Active TCP owner stays unavailable even if the descriptor
    // contains an End-effector TCP; it is not a fabricated active value.
    const unavailableTcp = structuredClone(response);
    Object.assign(unavailableTcp.status.direct_control, { active_tcp: null });
    expect(parseExecutionOwnerStatus(composed(unavailableTcp)).directControl!.activeTcp).toBeNull();
    // A robot without an end-effector TCP has null TCP fields and no
    // default row; joint jog still works.
    const noTcp = structuredClone(response);
    Object.assign(noTcp.status.direct_control, { tcp_frame: null,
      active_tcp: { entry: null, display: null, registration_generation: 1, sequence: 0 } });
    Object.assign(noTcp.status.direct_control.observed_state, { current_tcp_pose: null });
    noTcp.status.direct_control.target_descriptor.tcps[0].default = false;
    const withoutTcp = parseExecutionOwnerStatus(composed(noTcp));
    expect(withoutTcp.directControl!.activeTcp).toMatchObject({ entry: null, display: null,
      applicationStartId: 'owner-1', registrationGeneration: 1, sequence: 0 });
    expect(withoutTcp.directControl!.tcpFrameRoleId).toBeNull();
    expect(withoutTcp.observedMotion!.currentTcpPose).toBeNull();
    expect(withoutTcp.directControl!.targetDescriptor.tcps.map((tcp) => tcp.isDefault)).toEqual([false]);
    // A default, when there is one, still leads.
    const trailingDefault = structuredClone(noTcp);
    const trailingTcps = trailingDefault.status.direct_control.target_descriptor.tcps;
    trailingTcps.push({ ...trailingTcps[0],
      entry: directEntry('arm', 'direct.base-frame'), display: 'robot-a.base',
      frame: { ...trailingTcps[0].frame,
        reference: directFrame('direct.base-frame'), compiled_frame_name: 'base_link' },
      default: true });
    trailingDefault.status.direct_control.observed_state.tcp_poses.push({
      entry: directEntry('arm', 'direct.base-frame'),
      pose: trailingDefault.status.direct_control.observed_state.tcp_poses[0].pose,
    });
    expect(() => parseExecutionOwnerStatus(composed(trailingDefault))).toThrow(/tcps/);

    // TCP-C: a full Deployment list may exceed the old 256-row GUI cap.
    // Unmounted rows have no pose entry, while the carried row still does.
    const fullDeploymentList = structuredClone(response);
    const baseRow = fullDeploymentList.status.direct_control.target_descriptor.tcps[0];
    const unmountedTemplate = baseRow;
    for (let index = 0; index < 256; index += 1) {
      const componentId = `tool_component_${index}`;
      const entry = {
        target: { component_id: componentId, command_target_id: 'tool' },
        frame: { component_id: componentId, frame_id: 'direct.tool-frame' },
      };
      fullDeploymentList.status.direct_control.target_descriptor.tcps.push({
        ...unmountedTemplate,
        entry,
        display: `${componentId}.tcp`,
        frame: { ...unmountedTemplate.frame,
          reference: { component_id: componentId, frame_id: 'direct.tool-frame' } },
        default: false,
        mounted_here: false,
        mounted_elsewhere: true,
      } as typeof baseRow);
    }
    const manyTcpStatus = parseExecutionOwnerStatus(composed(fullDeploymentList));
    expect(manyTcpStatus.directControl!.targetDescriptor.tcps).toHaveLength(257);
    expect(Object.keys(manyTcpStatus.observedMotion!.tcpPoses)).toHaveLength(1);

    const missingCarriedPose = structuredClone(response);
    missingCarriedPose.status.direct_control.observed_state.tcp_poses = [];
    expect(() => parseExecutionOwnerStatus(composed(missingCarriedPose)))
      .toThrow(/a pose for every carried TCP/);

    const poseForUnmounted = structuredClone(fullDeploymentList);
    poseForUnmounted.status.direct_control.observed_state.tcp_poses.push({
      entry: poseForUnmounted.status.direct_control.target_descriptor.tcps[1].entry,
      pose: poseForUnmounted.status.direct_control.observed_state.tcp_poses[0].pose,
    });
    expect(() => parseExecutionOwnerStatus(composed(poseForUnmounted)))
      .toThrow(/one unique pose row for a carried TCP entry/);

    // Status is the composition only: no primary aliases, no old version.
    const aliased = composed(response) as { status: WireRow };
    aliased.status.direct_control = response.status.direct_control;
    expect(() => parseExecutionOwnerStatus(aliased)).toThrow(/exactly/);
    const oldStatus = composed(response) as { status: WireRow };
    oldStatus.status.schema_version = 'manyforge.execution_status.v1';
    expect(() => parseExecutionOwnerStatus(oldStatus)).toThrow(/execution_status.v4/);
    // The released v3 is refused next to v4, with or without the new member.
    const releasedStatus = composed(response) as { status: WireRow };
    releasedStatus.status.schema_version = 'manyforge.execution_status.v3';
    expect(() => parseExecutionOwnerStatus(releasedStatus)).toThrow(/execution_status.v4/);
    delete releasedStatus.status.runtime_collision_checks;
    expect(() => parseExecutionOwnerStatus(releasedStatus)).toThrow(/exactly/);
    // OD-217 check rows: exact keys and non-negative integer counts.
    const lateChecks = composed(response) as { status: WireRow };
    lateChecks.status.runtime_collision_checks = [{
      check_period_ns: 10_000_000, checks_late: 3, checks_run: 4,
      controllable_component_id: 'robot-a', periods_skipped: 4,
    }];
    expect(() => parseExecutionOwnerStatus(lateChecks)).not.toThrow();
    const extraCount = structuredClone(lateChecks);
    (extraCount.status.runtime_collision_checks as WireRow[])[0].late_episodes = 2;
    expect(() => parseExecutionOwnerStatus(extraCount))
      .toThrow(/runtime_collision_checks\[0\]/);
    const negativeCount = structuredClone(lateChecks);
    (negativeCount.status.runtime_collision_checks as WireRow[])[0].checks_late = -1;
    expect(() => parseExecutionOwnerStatus(negativeCount)).toThrow(/checks_late/);
    const tornStatus = composed(response) as { status: WireRow };
    tornStatus.status.targets = { components: [], schema_version: 'manyforge.execution_targets.v2' };
    expect(() => parseExecutionOwnerStatus(tornStatus)).toThrow(/execution_targets.v5/);

    const armRow = wireTarget(motionTarget, 'motion');
    const gripperRow = wireTarget(gripperTarget, 'gripper');
    const armObserved = observedRow(motionTarget, 'joint_positions', observedMotion);
    const gripperObserved = observedRow(gripperTarget, 'coordinate', observedGripper);

    // Arm and gripper owned by one component (the fixture's layout).
    const targetsResponse = targetsV4([{
      availability: eligible,
      controllable_component_id: motionTarget.controllable_component_id,
      targets: byTargetKey([armRow, gripperRow]),
    }]);
    const controlResponse = controlV8([armObserved, gripperObserved]);
    const scoped = parseExecutionControlStatus(targetsResponse, controlResponse);
    expect(scoped.directControlTargets).toHaveLength(1);
    expect(scoped.directControlGripperTargets).toHaveLength(1);
    expect(scoped.components).toEqual([{
      controllableComponentId: motionTarget.controllable_component_id,
      commandEligible: true,
      unavailableReason: null,
      unsupportedTargets: [],
    }]);
    // The direct-control binding is per target, never a runtime identity.
    expect(scoped.directControl!.programBindingId).toBe(motionTarget.program_binding_id);
    expect(scoped.directControlTargets[0].stopResponse).toBeUndefined();

    // The optional qualified Stop chain of a motion target.
    const stopResponse = {
      control_binding_id: 'arm.control',
      control_binding_revision: 'r1',
      control_route_id: 'arm.route',
      nominal_stop_mode: null,
      stages: [
        { stage_id: 'stage.nominal', stage_kind: 'nominal', command_kind: 'controlled_stop', entry: true },
        { stage_id: 'stage.cancel', stage_kind: 'controlled_fallback', command_kind: 'controller_goal_cancel', entry: false },
        { stage_id: 'stage.hard', stage_kind: 'software_hard', command_kind: 'software_hard_stop', entry: true },
      ],
    };
    const withStop = (patch: unknown, error?: unknown) => {
      const wire = structuredClone(targetsResponse) as {
        targets: { components: Array<{ targets: Array<{ presentation: string; command: Record<string, unknown> }> }> };
      };
      const command = wire.targets.components[0].targets
        .find((row) => row.presentation === 'motion')!.command;
      command.stop_response = patch;
      if (error !== undefined) command.stop_response_error = error;
      return parseExecutionControlStatus(wire, controlResponse);
    };
    const chained = withStop(stopResponse);
    expect(chained.directControlTargets[0].stopResponse).toEqual({
      controlBindingId: 'arm.control',
      controlBindingRevision: 'r1',
      controlRouteId: 'arm.route',
      nominalStopMode: null,
      stages: [
        { stageId: 'stage.nominal', stageKind: 'nominal', commandKind: 'controlled_stop', entry: true },
        { stageId: 'stage.cancel', stageKind: 'controlled_fallback', commandKind: 'controller_goal_cancel', entry: false },
        { stageId: 'stage.hard', stageKind: 'software_hard', commandKind: 'software_hard_stop', entry: true },
      ],
    });
    expect(chained.directControl!.stopResponse?.controlRouteId).toBe('arm.route');
    expect(withStop({ ...stopResponse, nominal_stop_mode: 'soft_on_path' }).directControlTargets[0]
      .stopResponse?.nominalStopMode).toBe('soft_on_path');
    for (const malformed of [
      null,
      { ...stopResponse, extra: 1 },
      { ...stopResponse, control_route_id: '' },
      { ...stopResponse, stages: [] },
      { ...stopResponse, stages: [stopResponse.stages[0], stopResponse.stages[0]] },
      { ...stopResponse, stages: [{ ...stopResponse.stages[0], stage_index: 0 }] },
      { ...stopResponse, nominal_stop_mode: 3 },
    ]) {
      expect(() => withStop(malformed)).toThrow();
    }
    // An unreadable Stop metadata source is published as null plus the
    // owner's error: a fact about the target, not a malformed snapshot.
    const unreadable = {
      code: 'invalid_request', details: {}, producer: 'execution_host',
    };
    expect(withStop(null, unreadable).directControlTargets[0].stopResponse).toBeUndefined();
    expect(() => withStop(stopResponse, unreadable)).toThrow(/only without a Stop response/);
    expect(() => withStop(null, { code: 'x' })).toThrow();
    // The retired {code, message} form is refused.
    expect(() => withStop(null, { code: 'invalid_request', message: 'text', details: {} })).toThrow();

    // Pneumatic dwell may be zero; position duration stays strictly positive.
    // The snapshot and paired targets/control delta use the same descriptor rule.
    for (const [actuationKind, outputMode] of [
      ['position_commanded', 'commanded'], ['pneumatic', 'commanded'], ['pneumatic', 'none'],
    ] as const) {
      for (const duration of [0, 0.5, 60, -0.1, 60.1, NaN, Infinity, -Infinity, null]) {
        const configuredDuration = structuredClone(response);
        Object.assign(configuredDuration.status.direct_control_gripper.target_descriptor, {
          actuation_kind: actuationKind,
          output_mode: outputMode,
          command_duration_s: duration,
          completion_policy: actuationKind === 'pneumatic'
            ? outputMode === 'none' ? 'no_output' : 'output_delivery'
            : 'goal_fenced_target_reached',
          grasp_confirmation_policy: actuationKind === 'pneumatic' ? 'not_required' : 'binding_feedback_required',
        });
        const durationWire = composed(configuredDuration);
        const parseSnapshot = () => parseExecutionOwnerStatus(durationWire);
        const parseDelta = () => parseExecutionControlStatus(
          { ...targetsResponse, targets: durationWire.status.targets },
          { ...controlResponse, control_state: durationWire.status.control_state },
        );
        const valid = duration !== null && Number.isFinite(duration)
          && duration >= 0 && duration <= 60
          && (actuationKind === 'pneumatic' || duration > 0);
        for (const parse of [parseSnapshot, parseDelta]) {
          const label = `${actuationKind} ${outputMode} duration ${String(duration)}`;
          if (valid) {
            expect(parse().directControlGripper!.targetDescriptor.commandDurationS, label)
              .toBe(duration);
          } else {
            expect(parse, label).toThrow(StructuralContractError);
          }
        }
      }
    }

    const incompleteZeroDwell = structuredClone(response);
    Object.assign(incompleteZeroDwell.status.direct_control_gripper.target_descriptor, {
      actuation_kind: 'pneumatic', command_duration_s: 0, source_group_name: null,
      completion_policy: 'output_delivery', grasp_confirmation_policy: 'not_required',
    });
    expect(() => parseExecutionOwnerStatus(composed(incompleteZeroDwell)))
      .toThrow(/one complete, internally consistent gripper configuration/);

    // Output mode and policies are exact actuation-dependent facts, not a
    // generic extension of the descriptor's qualified semantics.
    for (const [actuation, output, completion, grasp, valid] of [
      ['position_commanded', 'commanded', 'goal_fenced_target_reached', 'binding_feedback_required', true],
      ['pneumatic', 'commanded', 'output_delivery', 'not_required', true],
      ['pneumatic', 'commanded', 'delivered_then_dwell', 'not_required', false],
      ['pneumatic', 'none', 'dwell_elapsed', 'not_required', false],
      ['pneumatic', 'none', 'no_output', 'not_required', true],
      ['position_commanded', 'none', 'no_output', 'not_required', false],
      ['position_commanded', 'commanded', 'output_delivery', 'not_required', false],
      ['pneumatic', 'none', 'output_delivery', 'not_required', false],
      ['pneumatic', 'commanded', 'no_output', 'not_required', false],
      ['pneumatic', 'commanded', 'goal_fenced_target_reached', 'binding_feedback_required', false],
      ['pneumatic', 'none', 'no_output', 'binding_feedback_required', false],
      ['pneumatic', 'default', 'output_delivery', 'not_required', false],
      ['pneumatic', false, 'output_delivery', 'not_required', false],
      ['pneumatic', null, 'output_delivery', 'not_required', false],
    ] as const) {
      const outputFixture = structuredClone(response);
      Object.assign(outputFixture.status.direct_control_gripper.target_descriptor, {
        actuation_kind: actuation, output_mode: output,
        completion_policy: completion, grasp_confirmation_policy: grasp,
      });
      const outputWire = composed(outputFixture);
      for (const parse of [
        () => parseExecutionOwnerStatus(outputWire),
        () => parseExecutionControlStatus(
          { ...targetsResponse, targets: outputWire.status.targets },
          { ...controlResponse, control_state: outputWire.status.control_state },
        ),
      ]) {
        if (valid) {
          const descriptor = parse().directControlGripper!.targetDescriptor;
          expect(descriptor.outputMode).toBe(output);
          expect(descriptor.completionPolicy).toBe(completion);
          expect(descriptor.graspConfirmationPolicy).toBe(grasp);
          expect(descriptor.transportKind).toBe('resolved_binding');
          expect(descriptor.controlInterfaceContractId).toBe('interface-1');
        } else {
          expect(parse).toThrow(StructuralContractError);
        }
      }
    }
    // Opt-in grasp confirmation: absent by default, `required` when present.
    expect(parseExecutionOwnerStatus(composed(response)).directControlGripper!.targetDescriptor)
      .not.toHaveProperty('graspConfirmation');
    for (const [grasp, valid] of [['required', true], ['not_required', false], [true, false]] as const) {
      const graspFixture = structuredClone(response);
      Object.assign(graspFixture.status.direct_control_gripper.target_descriptor, {
        grasp_confirmation: grasp,
      });
      const parse = () => parseExecutionOwnerStatus(composed(graspFixture));
      if (valid) expect(parse().directControlGripper!.targetDescriptor.graspConfirmation).toBe('required');
      else expect(parse).toThrow(StructuralContractError);
    }
    const missingOutput = structuredClone(response);
    delete (missingOutput.status.direct_control_gripper.target_descriptor as Record<string, unknown>).output_mode;
    expect(() => parseExecutionOwnerStatus(composed(missingOutput))).toThrow(StructuralContractError);
    const oldDescriptor = structuredClone(response);
    oldDescriptor.status.direct_control_gripper.target_descriptor.schema_version
      = 'manyforge.manual_control_gripper_descriptor.v2';
    expect(() => parseExecutionOwnerStatus(composed(oldDescriptor)))
      .toThrow(/supported gripper descriptor/);

    // Retained ROS targets can derive an SRDF group and presets without an
    // optional authored tool configuration, in both snapshots and deltas.
    const modelOnly = structuredClone(response);
    Object.assign(modelOnly.status.direct_control_gripper.target_descriptor, {
      description: null,
      actuation_kind: null,
      output_mode: null,
      command_duration_s: null,
      open_state_ref: null,
      closed_state_ref: null,
      mount_frame: null,
      attach_frame: null,
      tcp_frame: null,
      auxiliary_frames: [],
    });
    const modelOnlyWire = composed(modelOnly);
    const modelOnlyStatus = parseExecutionOwnerStatus(modelOnlyWire);
    expect(modelOnlyStatus.directControlGripper!.targetDescriptor.outputMode).toBeNull();
    expect(modelOnlyStatus.directControlGripper!.targetDescriptor.sourceGroupName)
      .toBe('gripper');
    expect(modelOnlyStatus.directControlGripper!.targetDescriptor.namedPresets)
      .toHaveLength(2);
    expect(parseExecutionControlStatus(
      { ...targetsResponse, targets: modelOnlyWire.status.targets },
      { ...controlResponse, control_state: modelOnlyWire.status.control_state },
    ).directControlGripper!.targetDescriptor.sourceGroupName).toBe('gripper');

    const partialToolConfiguration = structuredClone(modelOnly);
    partialToolConfiguration.status.direct_control_gripper.target_descriptor.description
      = 'Incomplete authored tool';
    expect(() => parseExecutionOwnerStatus(composed(partialToolConfiguration)))
      .toThrow(/one complete, internally consistent gripper configuration/);
    const configuredWithoutGroup = structuredClone(response);
    Object.assign(configuredWithoutGroup.status.direct_control_gripper.target_descriptor, {
      source_group_name: null,
    });
    expect(() => parseExecutionOwnerStatus(composed(configuredWithoutGroup)))
      .toThrow(/one complete, internally consistent gripper configuration/);

    // Arm-only: one motion row, no gripper row and no null gripper fields.
    const armOnly = parseExecutionControlStatus(
      targetsV4([{
        availability: eligible,
        controllable_component_id: motionTarget.controllable_component_id,
        targets: [armRow],
      }]),
      controlV8([armObserved]),
    );
    expect(armOnly.directControlGripper).toBeNull();
    expect(armOnly.directControlGripperTargets).toEqual([]);
    expect(armOnly.directControlTargets).toHaveLength(1);

    // Independent arm and gripper components; the Disabled gripper stays
    // listed with its manual-control details (the backend refuses commands).
    const independentGripper = {
      ...gripperTarget,
      controllable_component_id: 'gripper-1',
      target: directTarget('gripper', 'gripper-1'),
      target_descriptor: {
        ...(gripperTarget.target_descriptor as Record<string, unknown>),
        controllable_component_id: 'gripper-1',
        target: directTarget('gripper', 'gripper-1'),
      },
    };
    const independent = parseExecutionControlStatus(
      targetsV4([
        {
          availability: { command_eligible: false, reason: 'component_disabled' },
          controllable_component_id: 'gripper-1',
          targets: [wireTarget(independentGripper, 'gripper')],
        },
        {
          availability: eligible,
          controllable_component_id: motionTarget.controllable_component_id,
          targets: [armRow],
        },
      ].sort((left, right) => (
        left.controllable_component_id < right.controllable_component_id ? -1 : 1))),
      controlV8([armObserved, observedRow(independentGripper, 'coordinate', observedGripper)]),
    );
    expect(independent.directControlGripperTargets[0].controllableComponentId).toBe('gripper-1');
    expect(independent.components.find((row) => row.controllableComponentId === 'gripper-1'))
      .toMatchObject({ commandEligible: false, unavailableReason: 'component_disabled' });

    // Gripper-only: no motion identity anywhere and no runtime scaling.
    const gripperOnly = parseExecutionControlStatus(
      targetsV4([{
        availability: eligible,
        controllable_component_id: 'gripper-1',
        targets: [wireTarget(independentGripper, 'gripper')],
      }]),
      controlV8([observedRow(independentGripper, 'coordinate', observedGripper)], null),
    );
    expect(gripperOnly.directControl).toBeNull();
    expect(gripperOnly.observedMotion).toBeNull();
    expect(gripperOnly.directControlTargets).toEqual([]);
    expect(gripperOnly.directControlGripper!.controllableComponentId).toBe('gripper-1');
    expect(gripperOnly.runtimeScaleControl).toBeNull();

    // An unsupported capability is listed, never commandable or observed.
    const withUnsupported = parseExecutionControlStatus(
      targetsV4([{
        availability: eligible,
        controllable_component_id: 'gripper-1',
        targets: byTargetKey([
          wireTarget(independentGripper, 'gripper'),
          {
            command: null,
            command_target_id: 'vacuum',
            operation_capability_id: 'tool.vacuum.command',
            presentation: 'unsupported',
          },
        ]),
      }]),
      controlV8([observedRow(independentGripper, 'coordinate', observedGripper)], null),
    );
    expect(withUnsupported.components[0].unsupportedTargets).toEqual([
      { commandTargetId: 'vacuum', operationCapabilityId: 'tool.vacuum.command' },
    ]);
    expect(() => parseExecutionControlStatus(
      targetsV4([{
        availability: eligible,
        controllable_component_id: 'gripper-1',
        targets: [{
          command: null,
          command_target_id: 'vacuum',
          operation_capability_id: 'tool.vacuum.command',
          presentation: 'unsupported',
        }],
      }]),
      controlV8([{
        command_target_id: 'vacuum', controllable_component_id: 'gripper-1',
        observed: null, operation_capability_id: 'tool.vacuum.command',
      }], null),
    )).toThrow(/observations only for commandable addressed targets/);

    // An observation without its target, or a missing observation, is refused.
    expect(() => parseExecutionControlStatus(targetsResponse, controlV8([armObserved])))
      .toThrow(/one observation row for the exact addressed target/);
    // Ineligibility needs an existing refusal reason, and vice versa.
    expect(() => parseExecutionControlStatus(
      targetsV4([{
        availability: { command_eligible: false, reason: null },
        controllable_component_id: motionTarget.controllable_component_id,
        targets: [armRow],
      }]),
      controlV8([armObserved]),
    )).toThrow(/refusal reason exactly when ineligible/);
    // Old wire versions are not accepted (one clean cutover).
    const legacyTargets = structuredClone(targetsResponse) as { targets: Record<string, unknown> };
    for (const legacy of ['manyforge.execution_targets.v2', 'manyforge.execution_targets.v4']) {
      legacyTargets.targets.schema_version = legacy;
      expect(() => parseExecutionControlStatus(legacyTargets, controlResponse))
        .toThrow(/execution_targets.v5/);
    }
    const groupedControlResponse: { control_state: Record<string, unknown> } = structuredClone(controlResponse);
    groupedControlResponse.control_state.runtime_scale_control = {
      ...runtimeScale,
      active_control_configuration_generation: null,
      active_control_configuration_id: null,
      control_binding_id: null,
      control_binding_revision: null,
      control_domain_id: null,
      control_domain_revision: null,
      scaling_domain_id: null,
      selector: {
        program_binding_id: 'sha256:binding',
        group_targets: [
          { component_id: 'robot-a', command_target_id: 'arm' },
          { component_id: 'robot-a', command_target_id: 'gripper' },
        ],
      },
      group_members: [
        {
          active_control_configuration_generation: 1,
          active_control_configuration_id: 'active-motion',
          control_binding_id: 'binding-motion', control_binding_revision: exactRevision,
          control_domain_id: 'domain-motion', control_domain_revision: exactRevision,
          scaling_domain_id: 'scale-motion', component_id: 'robot-a',
          command_target_id: 'arm',
        },
        {
          active_control_configuration_generation: 1,
          active_control_configuration_id: 'active-gripper',
          control_binding_id: 'binding-gripper', control_binding_revision: exactRevision,
          control_domain_id: 'domain-gripper', control_domain_revision: exactRevision,
          scaling_domain_id: 'scale-gripper', component_id: 'robot-a',
          command_target_id: 'gripper',
        },
      ],
    };
    expect(
      parseExecutionControlStatus(targetsResponse, groupedControlResponse)
        .runtimeScaleControl?.selector,
    ).toMatchObject({ kind: 'group', programBindingId: 'sha256:binding' });
    const retired = {
      resident: false, operation: {
        program_run_id: null, operation_id: 11, operation_revision: 2,
        state: 'completed', participants: [{
          payload_kind: 'motion', progress: 1, terminal_error: null,
          controllable_component_id: motionTarget.controllable_component_id,
          command_target_id: motionTarget.command_target_id,
          control_binding_id: 'binding-arm', control_binding_revision: exactRevision,
        }],
        stop_event_id: null,
      },
    };
    controlResponse.control_state.manual_operations = [retired];
    expect(parseExecutionControlStatus(targetsResponse, controlResponse).manualOperations[0])
      .toMatchObject({operationId: 11, resident: false, state: 'completed'});
    for (const rows of [
      [{...retired, operation: {...retired.operation, program_run_id: 99}}],
      [{...retired, operation: {...retired.operation, state: 'executing'}}],
      [retired, {...retired, operation: {...retired.operation, operation_id: 12}}],
      [retired, retired, retired],
    ]) {
      controlResponse.control_state.manual_operations = rows;
      expect(() => parseExecutionControlStatus(targetsResponse, controlResponse)).toThrow();
    }
    // Manual results are kept per target: two arms in one cell each keep
    // their own latest result; two results for one target are refused.
    const secondArm = <T,>(row: T): T => JSON.parse(
      JSON.stringify(row).replaceAll('"robot-a"', '"robot-b"'),
    ) as T;
    const armB = secondArm(motionTarget);
    const twoArmTargets = targetsV4([{
      availability: eligible,
      controllable_component_id: motionTarget.controllable_component_id,
      targets: [armRow],
    }, {
      availability: eligible,
      controllable_component_id: armB.controllable_component_id,
      targets: [wireTarget(armB, 'motion')],
    }]);
    const twoArmControl = controlV8([
      armObserved,
      observedRow(armB, 'joint_positions', secondArm(observedMotion)),
    ]);
    const manualOn = (target: typeof motionTarget, operationId: number) => ({
      ...retired,
      operation: {
        ...retired.operation,
        operation_id: operationId,
        participants: [{
          ...retired.operation.participants[0],
          controllable_component_id: target.controllable_component_id,
          command_target_id: target.command_target_id,
        }],
      },
    });
    twoArmControl.control_state.manual_operations = [manualOn(motionTarget, 11), manualOn(armB, 12)];
    expect(parseExecutionControlStatus(twoArmTargets, twoArmControl).manualOperations
      .map((operation) => [operation.operationId, operation.controllableComponentId, operation.commandTargetId]))
      .toEqual([[11, 'robot-a', 'arm'], [12, 'robot-b', 'arm']]);
    twoArmControl.control_state.manual_operations = [manualOn(armB, 11), manualOn(armB, 12)];
    expect(() => parseExecutionControlStatus(twoArmTargets, twoArmControl)).toThrow(/manual-target/);
    expect(scoped.directControl!.targetDescriptor).toEqual(
      status.directControl!.targetDescriptor,
    );
    expect(scoped.observedMotion!.positionsRad).toEqual([0.2]);

    const stopped = structuredClone(response);
    Object.assign(stopped.status.cell_stop_action, {
      last_completed: {
        applied: 'stop_all',
        completed_at_ns: 9_000,
        escalated: true,
        event_id: 4,
        result: 'stopped_escalated',
      },
    });
    const stoppedStatus = parseExecutionOwnerStatus(composed(stopped));
    expect(stoppedStatus.cellStopAction.lastCompleted).toEqual({
      eventId: 4, applied: 'stop_all', result: 'stopped_escalated', escalated: true, completedAtNs: 9_000,
    });
    // A completed event never is newer than the last accepted one, never
    // `pending`, and names a Stop kind; the certificate shape is refused.
    for (const completed of [
      { event_id: 5 }, { result: 'pending' }, { applied: 'full_stop' },
      { certificate: null },
    ]) {
      const wrong = structuredClone(stopped);
      Object.assign(wrong.status.cell_stop_action.last_completed as unknown as object, completed);
      expect(() => parseExecutionOwnerStatus(composed(wrong))).toThrow(/last_completed/);
    }
    const certificate = structuredClone(response);
    Object.assign(certificate.status.cell_stop_action, { latest_terminal: null });
    expect(() => parseExecutionOwnerStatus(composed(certificate))).toThrow(/cell_stop_action/);
    // The stop-fault latch is gone; a `fault` field is refused.
    const latched = structuredClone(stopped);
    Object.assign(latched.status.cell_stop_action, { fault: null });
    expect(() => parseExecutionOwnerStatus(composed(latched))).toThrow(/cell_stop_action/);

    // Strict pneumatic targets expose a model coordinate for display, without
    // claiming an authoritative finger observation. The control shell must
    // accept that typed absence while preserving position-gripper validation.
    const pneumaticAbsent = structuredClone(response);
    Object.assign(pneumaticAbsent.status.direct_control_gripper.target_descriptor, {
      actuation_kind: 'pneumatic', completion_policy: 'output_delivery',
      grasp_confirmation_policy: 'not_required', state_authority_class: 'commanded',
    });
    Object.assign(pneumaticAbsent.status.direct_control_gripper, { observed_state: null });
    const pneumaticWire = composed(pneumaticAbsent);
    for (const parsed of [
      parseExecutionOwnerStatus(pneumaticWire),
      parseExecutionControlStatus(
        { ...targetsResponse, targets: pneumaticWire.status.targets },
        { ...controlResponse, control_state: pneumaticWire.status.control_state },
      ),
    ]) {
      expect(parsed.directControlGripper?.targetDescriptor.actuationKind).toBe('pneumatic');
      expect(parsed.directControlGripper?.sourceKind).toBe('model_role');
      expect(parsed.observedGripper).toBeNull();
      expect(parsed.observedMotion?.positionsRad).toEqual(observedMotion.positions_rad);
    }
    const mappedPneumatic = structuredClone(pneumaticAbsent);
    Object.assign(mappedPneumatic.status.direct_control_gripper.target_descriptor, {
      output_mode: 'commanded', completion_policy: 'no_output',
      pneumatic_outputs: [{ controllable_component_id: 'valve_io', signal_name: 'clamp', open_value: false, close_value: true }],
    });
    const mappedDescriptor = parseExecutionOwnerStatus(composed(mappedPneumatic)).directControlGripper!.targetDescriptor;
    expect(mappedDescriptor.pneumaticOutputs).toEqual([{ controllableComponentId: 'valve_io', signalName: 'clamp', openValue: false, closeValue: true }]);
    const unmappedNoOutput = structuredClone(mappedPneumatic);
    delete (unmappedNoOutput.status.direct_control_gripper.target_descriptor as Record<string, unknown>).pneumatic_outputs;
    expect(() => parseExecutionOwnerStatus(composed(unmappedNoOutput))).toThrow();
    const duplicateOutputs = structuredClone(mappedPneumatic);
    const duplicate = { controllable_component_id: 'valve_io', signal_name: 'clamp', open_value: false, close_value: true };
    Object.assign(duplicateOutputs.status.direct_control_gripper.target_descriptor, { pneumatic_outputs: [duplicate, duplicate] });
    expect(() => parseExecutionOwnerStatus(composed(duplicateOutputs))).toThrow();
    const positionAbsent = structuredClone(response);
    Object.assign(positionAbsent.status.direct_control_gripper, { observed_state: null });
    expect(() => parseExecutionOwnerStatus(composed(positionAbsent)))
      .toThrow(/a model-backed observation/);
    const invalidPneumaticObservation = structuredClone(pneumaticAbsent);
    Object.assign(invalidPneumaticObservation.status.direct_control_gripper, {
      observed_state: { ...observedGripper, source_coordinate_name: 'another_finger' },
    });
    expect(() => parseExecutionOwnerStatus(composed(invalidPneumaticObservation)))
      .toThrow(StructuralContractError);

    const componentLocal = structuredClone(response);
    Object.assign(componentLocal.status.direct_control_gripper.resource, {
      source_kind: 'component_local',
      min_position: null,
      max_position: null,
    });
    Object.assign(componentLocal.status.direct_control_gripper.target_descriptor, {
      source_kind: 'component_local',
      min_position: null,
      max_position: null,
    });
    Object.assign(componentLocal.status.direct_control_gripper, {
      observed_state: null,
    });
    const localStatus = parseExecutionOwnerStatus(composed(componentLocal));
    expect(localStatus.directControlGripper?.sourceKind).toBe('component_local');
    expect(localStatus.directControlGripper?.minPosition).toBeNull();
    expect(localStatus.observedGripper).toBeNull();

    // An arm-only native component publishes no gripper at all.
    const armOnlyStatus = structuredClone(response) as { status: Record<string, unknown> };
    armOnlyStatus.status.direct_control_gripper = null;
    const armOnlyComposed = parseExecutionOwnerStatus(composed(armOnlyStatus));
    expect(armOnlyComposed.directControlGripper).toBeNull();
    expect(armOnlyComposed.observedGripper).toBeNull();
    const armOnlyInventory = structuredClone(armOnlyStatus);
    Object.assign(armOnlyInventory.status, {
      direct_control_targets: [response.status.direct_control],
      direct_control_gripper_targets: [],
    });
    const armOnlyParsed = parseExecutionOwnerStatus(composed(armOnlyInventory));
    expect(armOnlyParsed.directControlTargets).toHaveLength(1);
    expect(armOnlyParsed.directControlGripperTargets).toEqual([]);
    expect(armOnlyParsed.observedGrippers).toEqual([]);
    // A present gripper still pairs exactly with its component.
    const paired = structuredClone(response) as { status: Record<string, unknown> };
    Object.assign(paired.status, {
      direct_control_targets: [response.status.direct_control],
      direct_control_gripper_targets: [response.status.direct_control_gripper],
    });
    expect(parseExecutionOwnerStatus(composed(paired)).directControlGripperTargets).toHaveLength(1);
    // A gripper need not share a motion component; targets nest
    // in their component on the wire, and keys are unique.
    const independentStatus = structuredClone(paired);
    const independentGripperTarget = {
      ...response.status.direct_control_gripper,
      controllable_component_id: 'gripper-without-motion',
      target: {
        component_id: 'gripper-without-motion',
        command_target_id: 'gripper',
      },
      target_descriptor: {
        ...response.status.direct_control_gripper.target_descriptor,
        controllable_component_id: 'gripper-without-motion',
        target: {
          component_id: 'gripper-without-motion',
          command_target_id: 'gripper',
        },
      },
    };
    independentStatus.status.direct_control_gripper_targets = [{
      ...independentGripperTarget,
    }];
    independentStatus.status.direct_control_gripper = null;
    expect(parseExecutionOwnerStatus(composed(independentStatus))
      .directControlGripperTargets[0].controllableComponentId).toBe('gripper-without-motion');
    const ambiguous = structuredClone(paired);
    ambiguous.status.direct_control_gripper_targets = [
      response.status.direct_control_gripper,
      response.status.direct_control_gripper,
    ];
    expect(() => parseExecutionOwnerStatus(composed(ambiguous)))
      .toThrow(/one observation row/);

    const leaked = structuredClone(response);
    Object.assign(leaked.status.direct_control, {
      compiled_joint_names: ['robot-a__joint1'],
    });
    // The motion command allows only its fields (and the optional stop_response).
    expect(() => parseExecutionOwnerStatus(composed(leaked))).toThrow(/optional \[stop_response, stop_response_error\]/);

    const crossedDescriptor = structuredClone(response);
    crossedDescriptor.status.direct_control.target_descriptor.frames.reverse();
    expect(() => parseExecutionOwnerStatus(composed(crossedDescriptor))).toThrow(
      /exact addressed targets/,
    );

    const dishonestLimit = structuredClone(response);
    dishonestLimit.status.direct_control.target_descriptor
      .operational_joint_limits[0].effective_max_velocity_rad_s = 2;
    expect(() => parseExecutionOwnerStatus(composed(dishonestLimit))).toThrow(
      /exact conservative Deployment\/model minimum/,
    );

    const ordinary = structuredClone(response);
    const jerkRow: Record<string, unknown> = {
      source_joint_name: 'joint1', source: 'override', maximum_rad_s3: 6,
      preset_rad_s3: null,
    };
    Object.assign(ordinary.status.direct_control.target_descriptor, {
      ordinary_jerk: { enabled: true, preset_reference_time_s: 1, joint_limits: [jerkRow] },
    });
    Object.assign(ordinary.status.direct_control.target_descriptor.operational_joint_limits[0], {
      deployment_max_jerk_rad_s3: null, effective_max_jerk_rad_s3: 6,
    });
    expect(parseExecutionOwnerStatus(composed(ordinary)).directControl!.targetDescriptor.ordinaryJerk)
      .toMatchObject({ enabled: true, jointLimits: [{ maximumRadS3: 6, source: 'override' }] });
    // The imported jerk source is gone.
    jerkRow.source = 'imported';
    expect(() => parseExecutionOwnerStatus(composed(ordinary))).toThrow(/known jerk-limit source/);
    jerkRow.source = 'preset';
    expect(() => parseExecutionOwnerStatus(composed(ordinary))).toThrow(/effective jerk limits/);
    jerkRow.source = 'override';
    jerkRow.imported = null;
    expect(() => parseExecutionOwnerStatus(composed(ordinary))).toThrow();
    delete jerkRow.imported;
    jerkRow.source_joint_name = 'foreign-joint';
    expect(() => parseExecutionOwnerStatus(composed(ordinary))).toThrow(/exact ordered model joints/);
  });

  it('accepts only a no-motion receipt with equal source arrays', () => {
    const response = {
      ok: true,
      command: 'preview_motion',
      preview_receipt: {
        schema_version: 'manyforge.direct_control_motion_preview.v5',
        receipt_digest: 'sha256:receipt',
        intent_digest: 'sha256:intent',
        request_key: 'c0112233445566778899aabbccddeeff',
        program_revision: 'sha256:program',
        program_binding_id: 'sha256:binding',
        program_run_id: null,
        graph_revision: 'sha256:graph',
        retained_bundle_id: 'sha256:bundle',
        scene_revision: sceneRevision,
        target: { component_id: 'robot', command_target_id: 'arm' },
        resolved_tcp: {
          entry: {
            target: { component_id: 'robot', command_target_id: 'arm' },
            frame: { component_id: 'tool', frame_id: 'tool-tip' },
          },
          source: 'active_tcp',
          registration_generation: 2,
          sequence: 0,
        },
        required_capability_id: 'execution.trajectory.execute',
        source_joint_names: ['joint1'],
        start_positions_rad: [0],
        final_positions_rad: [0.4],
        final_tcp_pose: {
          position_m: { x_m: 0, y_m: 0, z_m: 0.4 },
          orientation: { x: 0, y: 0, z: 0, w: 1 },
        },
        collision_world_revision: {
          revision_id: 2,
          content_hash: 'collision-2',
        },
        path_preview: { source_joint_names: ['joint1'], pairs: [], samples: [
          { time_from_start_s: 0, positions_rad: [0], contacts: [], status: 'checked' },
        ] },
        commit_eligible: true,
      },
    };
    const receipt = parseMotionPreviewResponse(response);

    expect(receipt.finalPositionsRad).toEqual([0.4]);
    expect(receipt.commitEligible).toBe(true);
    expect(receipt.pathPreview.samples).toHaveLength(1);
    expect(receipt.resolvedTcp).toEqual({
      entry: {
        target: { componentId: 'robot', commandTargetId: 'arm' },
        frame: { componentId: 'tool', frameId: 'tool-tip' },
      },
      source: 'active_tcp',
      registrationGeneration: 2,
      sequence: 0,
    });

    const flangeFallback = structuredClone(response);
    flangeFallback.preview_receipt.resolved_tcp.source = 'joint_flange_fallback';
    flangeFallback.preview_receipt.resolved_tcp.entry.frame = {
      component_id: 'robot', frame_id: 'flange',
    };
    expect(parseMotionPreviewResponse(flangeFallback).resolvedTcp).toMatchObject({
      source: 'joint_flange_fallback',
      entry: { frame: { componentId: 'robot', frameId: 'flange' } },
    });

    const explicitEntry = structuredClone(response);
    explicitEntry.preview_receipt.resolved_tcp.source = 'explicit_entry';
    expect(parseMotionPreviewResponse(explicitEntry).resolvedTcp.source).toBe('explicit_entry');

    const badJoint = structuredClone(response);
    badJoint.preview_receipt.path_preview.source_joint_names = ['other'];
    expect(() => parseMotionPreviewResponse(badJoint)).toThrow();

    const oldReceipt = structuredClone(response);
    oldReceipt.preview_receipt.schema_version = 'manyforge.direct_control_motion_preview.v3';
    expect(() => parseMotionPreviewResponse(oldReceipt)).toThrow(/v4 motion preview/);

    const missingResolution = structuredClone(response);
    delete (missingResolution.preview_receipt as Record<string, unknown>).resolved_tcp;
    expect(() => parseMotionPreviewResponse(missingResolution)).toThrow(/exactly/);

    const undeclaredResolutionField = structuredClone(response);
    Object.assign(undeclaredResolutionField.preview_receipt.resolved_tcp, { active: true });
    expect(() => parseMotionPreviewResponse(undeclaredResolutionField)).toThrow(/exactly/);

    const unknownResolutionSource = structuredClone(response);
    unknownResolutionSource.preview_receipt.resolved_tcp.source = 'deployment_default';
    expect(() => parseMotionPreviewResponse(unknownResolutionSource)).toThrow(
      /active_tcp, joint_flange_fallback, or explicit_entry/,
    );

    const retiredOwner = structuredClone(response);
    Object.assign(retiredOwner.preview_receipt.resolved_tcp, { owner_epoch: 'owner-1' });
    expect(() => parseMotionPreviewResponse(retiredOwner)).toThrow(/exactly/);

    const textKey = structuredClone(response);
    textKey.preview_receipt.request_key = 'request-1';
    expect(() => parseMotionPreviewResponse(textKey)).toThrow(/request_key/);

    const ownerFence = structuredClone(response);
    Object.assign(ownerFence.preview_receipt, { request_owner_epoch: 'owner-1' });
    expect(() => parseMotionPreviewResponse(ownerFence)).toThrow(/exactly/);

    const zeroRegistration = structuredClone(response);
    zeroRegistration.preview_receipt.resolved_tcp.registration_generation = 0;
    expect(() => parseMotionPreviewResponse(zeroRegistration)).toThrow(/positive safe integer/);

    const negativeSequence = structuredClone(response);
    negativeSequence.preview_receipt.resolved_tcp.sequence = -1;
    expect(() => parseMotionPreviewResponse(negativeSequence)).toThrow(/non-negative safe integer/);

    const undeclared = structuredClone(response);
    Object.assign(undeclared.preview_receipt, { trajectory: [] });
    expect(() => parseMotionPreviewResponse(undeclared)).toThrow(
      /exactly/,
    );
  });

  it('accepts an exact unit-tagged capability-command preview', () => {
    const response = {
      ok: true,
      command: 'preview_capability_command',
      preview_receipt: {
        schema_version:
          'manyforge.direct_control_capability_command_preview.v3',
        receipt_digest: 'sha256:receipt',
        intent_digest: 'sha256:intent',
        request_key: 'c0112233445566778899aabbccddeeff',
        program_revision: 'sha256:gripper-program',
        program_binding_id: 'sha256:gripper-binding',
        program_run_id: null,
        graph_revision: 'sha256:graph',
        retained_bundle_id: 'sha256:bundle',
        target: { component_id: 'robot', command_target_id: 'gripper' },
        required_capability_id: 'tool.gripper.command',
        command_schema_id: 'gripper.command_position',
        command_schema_revision: 'sha256:gripper-schema',
        source_coordinate_name: 'finger_joint',
        source_kind: 'model_role',
        coordinate_kind: 'linear_m',
        target_position: 0.03,
        min_position: 0,
        max_position: 0.04,
        commit_eligible: true,
      },
    };
    const receipt = parseCapabilityCommandPreviewResponse(response);

    expect(receipt.targetPosition).toBe(0.03);
    expect(receipt.coordinateKind).toBe('linear_m');

    const componentLocal = structuredClone(response);
    Object.assign(componentLocal.preview_receipt, {
      source_kind: 'component_local',
      min_position: null,
      max_position: null,
    });
    expect(parseCapabilityCommandPreviewResponse(componentLocal).sourceKind)
      .toBe('component_local');

    // The capability preview does not involve the Scene and echoes no revision.
    const withScene = structuredClone(response);
    Object.assign(withScene.preview_receipt, { scene_revision: sceneRevision });
    expect(() => parseCapabilityCommandPreviewResponse(withScene))
      .toThrow(/exactly/);

    // The request-id/owner-epoch version 2 is refused.
    const previous = structuredClone(response);
    previous.preview_receipt.schema_version =
      'manyforge.direct_control_capability_command_preview.v2';
    expect(() => parseCapabilityCommandPreviewResponse(previous)).toThrow();
  });
});


describe('persistent key value parsers', () => {
  const listing = {
    schema_version: 'manyforge.persistent_key_values.v3',
    scenario_id: 'cell-pick',
    project_path: '/projects/cell-pick.scenario',
    program_revision: `sha256:${'a'.repeat(64)}`,
    program_run_id: null,
    sequence: 3,
    keys: [
      {
        key: 'layer', type: 'int64', access: 'read_write',
        has_initial: true, initial: 0, stored: true, value: 3, sequence: 2,
      },
      {
        key: 'part', type: 'string', access: 'read',
        has_initial: false, initial: null, stored: false, value: null, sequence: null,
      },
    ],
    edits: [{
      sequence: 2, project_path: '/projects/cell-pick.scenario', key: 'layer', action: 'set',
      application_start_id: '3f9a000000000001', request_key: '1'.repeat(32), source_label: 'operator_ui',
      program_run_id: null, node_instance_id: null, node_attempt_id: null,
      reason: null, detail: null,
    }, {
      sequence: 3, project_path: '/projects/cell-pick.scenario', key: 'layer', action: 'set',
      // Written under an earlier application start than the first edit.
      application_start_id: 'b07c000000000002', request_key: null, source_label: 'program_node',
      program_run_id: 1, node_instance_id: 'set_layer', node_attempt_id: 4,
      reason: null, detail: null,
    }],
  };

  it('parses stored values, their starting values and the audited edits', () => {
    const parsed = parsePersistentKeyValues(listing);
    expect(parsed.keys).toEqual([
      {
        key: 'layer', type: 'int64', access: 'read_write',
        initial: 0, stored: true, value: 3, sequence: 2,
      },
      {
        key: 'part', type: 'string', access: 'read',
        initial: undefined, stored: false, value: null, sequence: null,
      },
    ]);
    expect(parsed.sequence).toBe(3);
    expect(parsed.edits).toEqual([{
      sequence: 2, key: 'layer', action: 'set', applicationStartId: '3f9a000000000001',
      requestKey: '1'.repeat(32), sourceLabel: 'operator_ui',
      programRunId: null, nodeInstanceId: null, nodeAttemptId: null,
      reason: null, detail: null,
    }, {
      // A run's node write names the run and node instead of a request, and
      // keeps the start that wrote it.
      sequence: 3, key: 'layer', action: 'set', applicationStartId: 'b07c000000000002',
      requestKey: null, sourceLabel: 'program_node',
      programRunId: 1, nodeInstanceId: 'set_layer', nodeAttemptId: 4,
      reason: null, detail: null,
    }]);
    // A stored-value edit answers at acceptance with its runner row (OD-214).
    expect(parseProgramCommandReply({
      schema_version: 'manyforge.program_command_reply.v1',
      command: {
        kind: 'persistent_value_reset', request_key: '2'.repeat(32), step: 'applying',
        accepted_at_ns: 5, end: null,
      },
    })).toEqual({
      kind: 'persistent_value_reset', requestKey: '2'.repeat(32), step: 'applying',
      acceptedAtNs: 5, end: null,
    });
  });

  it('refuses inconsistent rows instead of guessing', () => {
    const row = listing.keys[1];
    expect(() => parsePersistentKeyValues({
      ...listing, keys: [{ ...row, value: 'ghost' }],
    })).toThrow(StructuralContractError);
    expect(() => parsePersistentKeyValues({
      ...listing, keys: [{ ...row, has_initial: true }],
    })).toThrow(/has_initial/);
    expect(() => parsePersistentKeyValues({
      ...listing, keys: [{ ...row, access: 'owner' }],
    })).toThrow(/access/);
    expect(() => parsePersistentKeyValues({ ...listing, extra: true })).toThrow(/exactly/);
    expect(() => parsePersistentKeyValues({ ...listing, sequence: null })).toThrow(/sequence/);
    for (const projectPath of [
      'projects/cell.scenario', '/projects/../cell.scenario', '/projects/./cell.scenario',
      '/projects//cell.scenario', '/projects/cell.scenario/', '/projects/\0cell',
      `/${'p'.repeat(4096)}`,
    ]) {
      expect(() => parsePersistentKeyValues({ ...listing, project_path: projectPath }))
        .toThrow(/project_path/);
    }
    expect(() => parseProgramCommandReply({
      schema_version: 'manyforge.persistent_key_edit.v2',
      command: {
        kind: 'persistent_values_clear', request_key: '2'.repeat(32), step: 'applying',
        accepted_at_ns: 5, end: null,
      },
    })).toThrow(/schema_version/);
    // Ids are integers and request keys 32 hex characters (contracts 1.4, 1.5).
    expect(() => parsePersistentKeyValues({
      ...listing, edits: [{ ...listing.edits[1], program_run_id: 'program-cycle.1' }],
    })).toThrow(/program_run_id/);
    expect(() => parsePersistentKeyValues({
      ...listing, edits: [{ ...listing.edits[0], request_key: 'request.1' }],
    })).toThrow(/request_key/);
    // Every edit names the start that wrote it, in its 16-hex form.
    for (const start of [undefined, null, '3F9A000000000001', '3f9a', '0000000000000000']) {
      expect(() => parsePersistentKeyValues({
        ...listing, edits: [{ ...listing.edits[0], application_start_id: start }],
      })).toThrow(/application_start_id|exactly/);
    }
    expect(() => parsePersistentKeyValues({
      ...listing, schema_version: 'manyforge.persistent_key_values.v2',
    })).toThrow(/schema_version/);
    expect(() => parseProgramCommandReply({
      schema_version: 'manyforge.program_command_reply.v1',
      command: {
        kind: 'persistent_values_clear', request_id: 'request.3', step: 'applying',
        accepted_at_ns: 5, end: null,
      },
    })).toThrow(/exactly/);
  });

  it('parses dropped values with their reason', () => {
    const dropped = {
      sequence: 4, project_path: '/projects/cell-pick.scenario', key: null, action: 'dropped',
      application_start_id: '3f9a000000000001', request_key: null, source_label: 'committed_apply',
      program_run_id: null, node_instance_id: null, node_attempt_id: null,
      reason: 'key_not_declared_persistent', detail: null,
    };
    const parsed = parsePersistentKeyValues({
      ...listing,
      edits: [dropped],
    });
    expect(parsed.edits[0]).toMatchObject({
      action: 'dropped', key: null, reason: 'key_not_declared_persistent',
    });
    // A drop always names why; nothing else does.
    expect(() => parsePersistentKeyValues({
      ...listing, edits: [{ ...dropped, reason: null }],
    })).toThrow(/reason/);
    expect(() => parsePersistentKeyValues({
      ...listing, edits: [{ ...listing.edits[0], reason: 'key_declaration_changed' }],
    })).toThrow(/reason/);
  });

  it('refuses the removed Apply-observation fault', () => {
    expect(() => parsePersistentKeyValues({ ...listing, apply_observation_fault: null }))
      .toThrow(/exactly/);
    expect(() => parsePersistentKeyValues({
      ...listing, edits: [{ ...listing.edits[0], action: 'fault', reason: 'x' }],
    })).toThrow(/action/);
  });
});

describe('expression check parser', () => {
  const valid = {
    schema_version: 'manyforge.expression_check.v1',
    result_type: 'float64',
    diagnostics: [],
    preview: { value: -0.05, unavailable_reason: null },
    names: [{ name: 'param.tube_length', type: 'float64' }, { name: 'key.part_pose', type: 'stored_pose' }],
  };

  it('parses a checked formula with its preview and names', () => {
    expect(parseExpressionCheckResult(valid)).toEqual({
      resultType: 'float64',
      diagnostics: [],
      preview: { value: -0.05 },
      names: valid.names,
    });
    expect(parseExpressionCheckResult({
      ...valid,
      result_type: null,
      diagnostics: [
        { code: 'unknown_name', message: 'Unknown name param.tube', position: 1, length: 10, name: 'param.tube' },
        { code: 'cycle', message: 'Computed keys a and b use each other', position: null, length: null, name: null },
      ],
      preview: { value: null, unavailable_reason: 'The formula has errors.' },
    })).toMatchObject({
      resultType: null,
      diagnostics: [{ position: 1, length: 10 }, { position: null, length: null }],
      preview: { unavailableReason: 'The formula has errors.' },
    });
  });

  it('refuses a drifted or inconsistent check', () => {
    expect(() => parseExpressionCheckResult({ ...valid, schema_version: 'v0' })).toThrow('manyforge.expression_check.v1');
    expect(() => parseExpressionCheckResult({ ...valid, result_type: 'pose' })).toThrow('bool, int64, float64 or string');
    expect(() => parseExpressionCheckResult({ ...valid, preview: { value: 'x', unavailable_reason: null } }))
      .toThrow('a value of the result type');
    expect(() => parseExpressionCheckResult({ ...valid, preview: { value: 1, unavailable_reason: 'both' } }))
      .toThrow('either a value or a non-empty unavailable_reason');
    expect(() => parseExpressionCheckResult({ ...valid, preview: { value: null, unavailable_reason: null } }))
      .toThrow('either a value or a non-empty unavailable_reason');
    expect(() => parseExpressionCheckResult({ ...valid, names: [{ name: 'tube_length', type: 'float64' }] }))
      .toThrow('a param. or key. name');
    expect(() => parseExpressionCheckResult({
      ...valid,
      diagnostics: [{ code: 'x', message: 'm', position: 1, length: null, name: null }],
    })).toThrow('a position and a length together, or neither');
    expect(() => parseExpressionCheckResult({ ...valid, extra: true })).toThrow('exactly');
  });
});

describe('typed prepared activation origin v6', () => {
  const digest = `sha256:${'a'.repeat(64)}`;
  const receipt = () => ({ schema_version: 'manyforge.prepared_activation_input.v8',
    origin: { kind: 'scenario', scenario_id: 'cell_a', source_document_digest: digest,
      project_path: '/projects/cell_a' },
    prepared_activation_id: digest, captured_input_digest: digest,
    deployment_revision: digest, retained_bundle_id: digest, graph_revision: digest,
    program_revision: null, program_outcome: { kind: 'no_program' },
    node_environment_digest: digest, assistant_mode: 'optional', scene_meshes: [] as unknown[] });

  it('keeps the Scenario origin of an empty-cell preparation without a Program', () => {
    const parsed = parsePreparedActivationInput(receipt(), 'prepared');
    expect(parsed.origin).toEqual({ kind: 'scenario', scenarioId: 'cell_a', sourceDocumentDigest: digest,
      projectPath: '/projects/cell_a' });
    expect(parsed.programRevision).toBeNull();
  });

  it.each(['v3', 'v4', 'v5', 'v7'])('refuses obsolete prepared schema %s', (version) => {
    expect(() => parsePreparedActivationInput({ ...receipt(), schema_version: `manyforge.prepared_activation_input.${version}` }, 'prepared')).toThrow();
  });

  it('parses the captured scene meshes of a Program (OD-335)', () => {
    const meshes = [
      { byte_size: 7, content_digest: digest, resource_uri: '../shared/meshes/a.stl' },
      { byte_size: 9, content_digest: `sha256:${'b'.repeat(64)}`, resource_uri: 'meshes/b.obj' },
    ];
    const parsed = parsePreparedActivationInput({ ...receipt(),
      program_revision: digest, program_outcome: { kind: 'bound', program_binding_id: digest },
      scene_meshes: meshes }, 'prepared');
    expect(parsed.schemaVersion).toBe('manyforge.prepared_activation_input.v8');
    expect(parsed.sceneMeshes).toEqual([
      { byteSize: 7, contentDigest: digest, resourceUri: '../shared/meshes/a.stl' },
      { byteSize: 9, contentDigest: `sha256:${'b'.repeat(64)}`, resourceUri: 'meshes/b.obj' },
    ]);
    const bound = { ...receipt(), program_revision: digest,
      program_outcome: { kind: 'bound', program_binding_id: digest } };
    for (const scene_meshes of [
      [meshes[1], meshes[0]],
      [meshes[0], meshes[0]],
      [{ ...meshes[0], byte_size: 0 }],
      [{ ...meshes[0], content_digest: 'sha256:short' }],
      [{ ...meshes[0], resource_uri: '' }],
      [{ ...meshes[0], extra: true }],
      undefined,
    ]) {
      expect(() => parsePreparedActivationInput({ ...bound, scene_meshes }, 'prepared')).toThrow();
    }
    // No Program carries no scene meshes.
    expect(() => parsePreparedActivationInput({ ...receipt(), scene_meshes: meshes }, 'prepared')).toThrow();
  });

  it.each([
    { scenario_id: 'fake' }, { program_id: 'fake' }, { deployment_artifact_id: 'fake' }, { program_revision: digest }, { assistant_mode: 'required' },
  ])('refuses branch-inconsistent receipt %j', (change) => {
    expect(() => parsePreparedActivationInput({ ...receipt(), ...change }, 'prepared')).toThrow();
  });

  it.each([{ kind: 'future' }, { scenario_id: null }, { source_document_digest: 'not-a-digest' },
    { project_path: 'projects/cell_a' }, { cell_id: 'cell_a' }])(
    'refuses mixed or invalid origin %j', (change) => {
      const value = receipt();
      expect(() => parsePreparedActivationInput({ ...value, origin: { ...value.origin, ...change } }, 'prepared')).toThrow();
    });
});

it('projects a no-Program status with its Scenario origin', () => {
  const digest = `sha256:${'a'.repeat(64)}`;
  const status = { schema_version: 'manyforge.applied_program_status.v2',
    deployment_revision: digest, retained_bundle_id: digest, graph_revision: digest, record_digest: digest,
    executable: false, program_revision: null, program_binding_id: null, program: null,
    non_executable: null, message: 'No Program is selected',
    origin: { kind: 'scenario', scenario_id: 'cell_a', source_document_digest: digest, project_path: '/projects/cell_a' } };
  expect(parseAppliedProgramStatus(status).origin.kind).toBe('scenario');
  for (const change of [{ scenario_id: 'fake' }, { program_id: 'fake' }]) {
    expect(() => parseAppliedProgramStatus({ ...status, ...change })).toThrow();
  }
});


describe('closed known Program Run outcomes', () => {
  function outcome() {
    return { detail: { code: 'program_run_started_then_failed', message: 'Component became inactive',
      details: { program_run_id: 2, claim_generation: 9,
        needs_reset: true, cause_code: 'component_not_enabled',
        cause_message: 'Component became inactive',
        actual_native_comparison: 'preserved',
      } } };
  }
  it('reads the actual typed program_run_started_then_failed and native facts', () => {
    const parsed = parseKnownProgramRunOutcome(outcome(), 422);
    expect(parsed.code).toBe('program_run_started_then_failed');
    expect(parsed.details?.actual_native_comparison).toBe('preserved');
    expect(parsed.details?.needs_reset).toBe(true);
  });
  it.each(['envelope-extra', 'dto-extra', 'unknown-kind', 'missing-run', 'run-text', 'reset-string',
    'claim-string', 'nested-native', 'foreign-stop-field', 'wrong-status'])('rejects %s', (caseName) => {
    const value = outcome() as unknown as { detail: Record<string, unknown>; [key: string]: unknown };
    const details = value.detail.details as Record<string, unknown>;
    if (caseName === 'envelope-extra') value.extra = true;
    if (caseName === 'dto-extra') value.detail.kind = 'failed';
    if (caseName === 'unknown-kind') value.detail.code = 'program_outcome_other';
    if (caseName === 'missing-run') delete details.program_run_id;
    if (caseName === 'run-text') details.program_run_id = 'program-cycle.2';
    if (caseName === 'reset-string') details.needs_reset = 'true';
    if (caseName === 'claim-string') details.claim_generation = '9';
    if (caseName === 'nested-native') details.actual_native_comparison = { changed: true };
    if (caseName === 'foreign-stop-field') details.stopped_by_operator = true;
    expect(() => parseKnownProgramRunOutcome(value, caseName === 'wrong-status' ? 409 : 422)).toThrow();
  });
});

describe('motion path preview', () => {
  const path = () => ({
    source_joint_names: ['joint-a'],
    pairs: [{ body_a: 'component/arm/model/model/body/arm/collision/0', body_b: 'scene/part/shape/0' }],
    samples: [{ time_from_start_s: 0, positions_rad: [0], contacts: [{ pair_index: 0, disposition: 'allowed' }], status: 'checked' }],
  });
  it('parses bounded data and rejects tokens, invalid indices and nonfinite values', async () => {
    const { parseMotionPreviewPath } = await import('./parsers/execution');
    expect(parseMotionPreviewPath(path()).samples[0].contacts[0].disposition).toBe('allowed');
    const token = { ...path(), token: 'not-allowed' };
    expect(() => parseMotionPreviewPath(token)).toThrow();
    const invalidIndex = path(); invalidIndex.samples[0].contacts[0].pair_index = 1;
    expect(() => parseMotionPreviewPath(invalidIndex)).toThrow();
    const invalidNumber = path(); invalidNumber.samples[0].positions_rad[0] = Number.NaN;
    expect(() => parseMotionPreviewPath(invalidNumber)).toThrow();
    const excessiveSamples = path(); excessiveSamples.samples = Array.from({ length: 33 }, (_, i) => ({
      time_from_start_s: i, positions_rad: [0], contacts: [], status: 'checked',
    }));
    expect(() => parseMotionPreviewPath(excessiveSamples)).toThrow();
    const excessivePairs = path(); excessivePairs.pairs = Array.from({ length: 65 }, (_, i) => ({
      body_a: `component/${i}`, body_b: 'scene/part',
    }));
    expect(() => parseMotionPreviewPath(excessivePairs)).toThrow();
    const rawIdentity = path(); rawIdentity.pairs = [{ body_a: 'custom body', body_b: 'scene/part/shape/0' }];
    expect(parseMotionPreviewPath(rawIdentity).pairs[0].bodyA).toBe('custom body');
  });
  it('keeps the single IK pose shape and accepts only 2 to 32 IK path samples', async () => {
    const { parseMotionPreviewPath } = await import('./parsers/execution');
    const diagnosticSample = (time_from_start_s: number) => ({
      time_from_start_s, positions_rad: [0], contacts: [], status: 'unknown', clearance_violations: [],
    });
    const ikPose = {
      ...path(), schema_version: 'manyforge.motion_preview_diagnostic.v2',
      kind: 'collision_disabled_ik_pose', reason: 'ik_pose_collision',
      samples: [diagnosticSample(0)],
    };
    expect(parseMotionPreviewPath(ikPose, true).kind).toBe('collision_disabled_ik_pose');
    expect(() => parseMotionPreviewPath({ ...ikPose, samples: [diagnosticSample(0), diagnosticSample(1)] }, true)).toThrow();

    const ikPath = {
      ...ikPose, kind: 'collision_disabled_ik_path',
      samples: [diagnosticSample(0), diagnosticSample(1)],
    };
    expect(parseMotionPreviewPath(ikPath, true).kind).toBe('collision_disabled_ik_path');
    expect(() => parseMotionPreviewPath({ ...ikPath, samples: [diagnosticSample(0)] }, true)).toThrow();
    const maxIkPath = { ...ikPath, samples: Array.from({ length: 32 }, (_, index) => diagnosticSample(index)) };
    expect(parseMotionPreviewPath(maxIkPath, true).samples).toHaveLength(32);
    expect(() => parseMotionPreviewPath({ ...maxIkPath, samples: [...maxIkPath.samples, diagnosticSample(32)] }, true)).toThrow();
  });
});

describe('failure diagnostic boundary', () => {
  it('drops malformed or authority-bearing evidence without altering the refusal', async () => {
    const { parseMotionPreviewDiagnostic } = await import('./parsers/execution');
    const diagnostic = { schema_version: 'manyforge.motion_preview_diagnostic.v2', kind: 'validated_path', reason: 'collision', source_joint_names: ['joint'], pairs: [], samples: [
      { time_from_start_s: 0, positions_rad: [0], contacts: [], status: 'unknown', clearance_violations: [] },
    ] };
    const envelope = { detail: { code: 'collision', message: 'refused', details: {}, diagnostic_preview: diagnostic } };
    expect(parseMotionPreviewDiagnostic(envelope)?.sourceJointNames).toEqual(['joint']);
    const ikPath = { ...diagnostic, kind: 'collision_disabled_ik_path', samples: [
      { ...diagnostic.samples[0], time_from_start_s: 0 },
      { ...diagnostic.samples[0], time_from_start_s: 1 },
    ] };
    const ikPathEnvelope = { detail: { ...envelope.detail, diagnostic_preview: ikPath } };
    expect(parseMotionPreviewDiagnostic(ikPathEnvelope)?.kind).toBe('collision_disabled_ik_path');
    expect(parseMotionPreviewDiagnostic({ detail: { ...ikPathEnvelope.detail,
      diagnostic_preview: { ...ikPath, samples: [ikPath.samples[0]] },
    } })).toBeNull();
    expect(parseMotionPreviewDiagnostic({ detail: { ...envelope.detail, diagnostic_preview: { ...diagnostic, schema_version: 'v3' } } })).toBeNull();
    expect(parseMotionPreviewDiagnostic({ detail: { ...envelope.detail, diagnostic_preview: { ...diagnostic, kind: 'unknown' } } })).toBeNull();
    expect(parseMotionPreviewDiagnostic({ detail: { ...envelope.detail, diagnostic_preview: { ...diagnostic, samples: [{ ...diagnostic.samples[0], clearance_violations: [{ pair_index: 0, distance_m: 0.001, required_clearance_m: 0.002 }] }] } } })).toBeNull();
    expect(parseMotionPreviewDiagnostic({ ...envelope, receipt: {} })).toBeNull();
    expect(parseMotionPreviewDiagnostic({ detail: { ...envelope.detail, token: 'x' } })).toBeNull();
    expect(parseMotionPreviewDiagnostic({ detail: { ...envelope.detail, diagnostic_preview: { ...diagnostic, receipt_digest: 'x' } } })).toBeNull();
    expect(envelope.detail.message).toBe('refused');
  });
});

describe('parseProgramRunKeyValues', () => {
  const values = () => ({
    schema_version: 'manyforge.program_runtime_blackboard_values.v1',
    owner_id: 'runner.1',
    application_start_id: '3f9a0000000000a1',
    display: '3f9a/run3',
    program_run_id: 3,
    run_revision: 4,
    node_status_revision: 5,
    keys: [
      { key: 'count', type: 'int64', value_state: 'value', value: 2 },
      { key: 'label', type: 'string', value_state: 'no_value' },
      { key: 'reply', type: 'model_response', value_state: 'omitted' },
    ],
  });

  it('reads every declared key with its value state', () => {
    expect(parseProgramRunKeyValues(values())).toEqual({
      programRunId: 3,
      runRevision: 4,
      nodeStatusRevision: 5,
      keys: [
        { key: 'count', type: 'int64', valueState: 'value', value: 2 },
        { key: 'label', type: 'string', valueState: 'no_value' },
        { key: 'reply', type: 'model_response', valueState: 'omitted' },
      ],
    });
  });

  it('refuses another schema, an unknown state and a value without one', () => {
    expect(() => parseProgramRunKeyValues({
      ...values(), schema_version: 'manyforge.program_runtime_blackboard_values.v0',
    })).toThrow(StructuralContractError);
    const unknown = values();
    unknown.keys[1] = { key: 'label', type: 'string', value_state: 'hidden' };
    expect(() => parseProgramRunKeyValues(unknown)).toThrow(StructuralContractError);
    const stray = values();
    (stray.keys[1] as Record<string, unknown>).value = 'x';
    expect(() => parseProgramRunKeyValues(stray)).toThrow(StructuralContractError);
  });
});

describe('initial scene failure', () => {
  it('parses the whole typed error of the failure', () => {
    const wire = runtimeSnapshotFixture();
    const reason = {
      code: 'program_scene_preparation_failed', reason: 'link_lost', producer: 'program_runner',
      details: { attempt: 2 }, external_text: { text: 'peer closed', cut: false },
    };
    wire.initial_scene_failure = { state: 'unknown', reason };
    expect(parseHeadlessRuntimeSnapshot(wire).initialSceneFailure).toEqual({ state: 'unknown', reason });
    wire.initial_scene_failure = { state: 'failed', reason: { code: 'program_scene_preparation_failed' } };
    expect(() => parseHeadlessRuntimeSnapshot(wire)).toThrow('runtime.initial_scene_failure.reason');
  });

  it('parses the failure Headless produces, with its cause and references', () => {
    const wire = runtimeSnapshotFixture();
    wire.initial_scene_failure = structuredClone(initialSceneFailureWithCause);
    const failure = parseHeadlessRuntimeSnapshot(wire).initialSceneFailure;
    expect(failure?.state).toBe(initialSceneFailureWithCause.state);
    expect(failure?.reason).toEqual(initialSceneFailureWithCause.reason);
    expect(failure?.reason.cause?.reference).toEqual({ writer_epoch: 3, sequence: 17 });
    expect(failure?.reason.reference).toEqual({ writer_epoch: 3, sequence: 18 });
  });
});
