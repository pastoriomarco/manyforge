import type {
  PreparedActivationInput,
  PreparedActivationOrigin,
  PreparedSceneMesh,
  ManagerActiveProjection,
  ManagerApplyAvailability,
  ManagerApplyFailure,
  ManagerApplyLifecyclePhase,
  ManagerApplyPhase,
  ManagerApplyRecord,
  ManagerApplyReplayStatus,
  ManagerApplyResponse,
  ManagerApplyStatus,
  ManagerDeploymentCandidatePreviewResponse,
  ManagerOutstandingExchange,
  ManagerDeploymentImpact,
  ManagerDeploymentImpactComponent,
  ManagerDeploymentRecordDiff,
  ProgramUnresolvedReference,
  AppliedProgramStatus,
  ManagerDiffProjection,
  ManagerFault,
  ManagerGraphProjection,
  ManagerRuntimeProjection,
  ManagerSourceMetadata,
  ManagerStatusProjection,
} from '../../types/api';
import type { JsonObject } from './shared';
import { isApplicationStartId, isRequestKey, type ApplicationStartId } from '../applicationIdentity';
import {
  allowedKeysAt,
  booleanAt,
  boundedArrayAt,
  digestAt,
  exactKeysAt,
  fail,
  integerAt,
  jsonRecordAt,
  jsonValueAt,
  nonEmptyStringAt,
  nullableNumberAt,
  nullableStringAt,
  objectAt,
  parseProjectionRevision,
  positiveIntegerAt,
  projectPathAt,
  sourceFreshnessAt,
  stringArrayAt,
  stringAt,
  stringRecordAt,
} from './shared';

/** The application-start id `A`: 16 lowercase hex characters, not all zeros. */
export function applicationStartIdAt(value: unknown, path: string): ApplicationStartId {
  return isApplicationStartId(value) ? value : fail(path, 'an application-start id (16 lowercase hex)');
}

/** A request key: exactly 32 lowercase hex characters. */
export function requestKeyAt(value: unknown, path: string): string {
  return isRequestKey(value) ? value : fail(path, 'a request key (32 lowercase hex)');
}

export function parseRuntimeAvailability(value: unknown, path: string) {
  const record = objectAt(value, path);
  exactKeysAt(record, ['code', 'message'], path);
  return {
    code: stringAt(record.code, `${path}.code`),
    message: stringAt(record.message, `${path}.message`),
  };
}

function parseManagerSourceMetadata(
  value: unknown,
  path: string,
): ManagerSourceMetadata {
  const record = objectAt(value, path);
  exactKeysAt(
    record,
    [
      'available',
      'freshness',
      'known_gaps',
      'projection_generation',
      'receiver_age_ns',
      'source_content_digest',
      'source_generation',
      'source_owner_id',
    ],
    path,
  );
  return {
    projectionGeneration: integerAt(
      record.projection_generation,
      path + '.projection_generation',
    ),
    available: booleanAt(record.available, path + '.available'),
    freshness: sourceFreshnessAt(record.freshness, path + '.freshness'),
    knownGaps: stringArrayAt(record.known_gaps, path + '.known_gaps'),
    receiverAgeNs: nullableNumberAt(
      record.receiver_age_ns,
      path + '.receiver_age_ns',
    ),
    sourceGeneration: nullableNumberAt(
      record.source_generation,
      path + '.source_generation',
    ),
    sourceOwnerId: nullableStringAt(
      record.source_owner_id,
      path + '.source_owner_id',
    ),
    sourceContentDigest: nullableStringAt(
      record.source_content_digest,
      path + '.source_content_digest',
    ),
  };
}

function parseManagerActiveProjection(
  value: unknown,
  path: string,
): ManagerActiveProjection {
  const record = objectAt(value, path);
  // The Manager's per-component simulator rows are runner-only; the GUI ignores them.
  allowedKeysAt(
    record,
    ['canonical_empty', 'cell_graph', 'graph_revision', 'publication', 'retained_bundle_id'],
    ['component_simulator_dependencies'],
    path,
  );
  return {
    canonicalEmpty: booleanAt(record.canonical_empty, path + '.canonical_empty'),
    cellGraph: jsonRecordAt(record.cell_graph, path + '.cell_graph'),
    graphRevision: stringAt(record.graph_revision, path + '.graph_revision'),
    retainedBundleId: stringAt(
      record.retained_bundle_id,
      path + '.retained_bundle_id',
    ),
    publication: jsonRecordAt(record.publication, path + '.publication'),
  };
}

export function parseManagerApplyAvailability(
  value: unknown,
  path: string,
): ManagerApplyAvailability {
  const record = objectAt(value, path);
  exactKeysAt(
    record,
    ['mutation_available', 'records', 'unavailable_reason_code'],
    path,
  );
  return {
    mutationAvailable: booleanAt(
      record.mutation_available,
      path + '.mutation_available',
    ),
    records: boundedArrayAt(record.records, path + '.records', 4096).map(
      (item, index) => parseManagerApplyRecord(
        item,
        path + '.records[' + index + ']',
      ),
    ),
    unavailableReasonCode: nullableStringAt(
      record.unavailable_reason_code,
      path + '.unavailable_reason_code',
    ),
  };
}

export const MANAGER_APPLY_PHASES = new Set<ManagerApplyPhase>([
  'intent_persisted',
  'scope_persisted',
  'fence_acquire_pending',
  'fence_held',
  'runtime_convergence_pending',
  'runtime_staged_ready',
  'scene_stage_pending',
  'scene_staged',
  'activation_selected',
  'scene_activated',
  'private_materialized',
  'command_surfaces_retired',
  'active_bundle_published',
  'scene_finalized',
  'fence_release_pending',
  'fence_released',
  'terminal',
]);

const MANAGER_FENCE_STATES = new Set<ManagerApplyRecord['fence']['state']>([
  'not_requested',
  'scope_persisted',
  'acquire_pending',
  'held',
  'release_pending',
  'released',
]);

function parseSceneInitialization(value: unknown, path: string): 'preserve' | 'initialize' {
  if (value !== 'preserve' && value !== 'initialize') {
    return fail(path, 'preserve or initialize');
  }
  return value;
}

function parseManagerApplyRecord(
  value: unknown,
  path: string,
): ManagerApplyRecord {
  const record = objectAt(value, path);
  exactKeysAt(
    record,
    [
      'apply_generation',
      'apply_id',
      'candidate_graph_revision',
      'candidate_retained_bundle_id',
      'committed',
      'expected_active_projection_revision',
      'fence',
      'incomplete',
      'intent_digest',
      'phase',
      'prepared_activation',
      'scene_initialization',
      'request',
      'terminal_state',
    ],
    path,
  );
  // Only the record of the Apply that installed the active configuration
  // carries its preparation receipt; every other record carries null (OD-281).
  // This view only projects Apply progress; validate a present receipt.
  if (record.prepared_activation !== null) {
    parsePreparedActivationInput(record.prepared_activation, path + '.prepared_activation');
  }
  const phase = stringAt(record.phase, path + '.phase');
  if (!MANAGER_APPLY_PHASES.has(phase as ManagerApplyPhase)) {
    return fail(path + '.phase', 'a supported Manager Apply phase');
  }
  const fence = objectAt(record.fence, path + '.fence');
  exactKeysAt(
    fence,
    [
      'acceptance_digest',
      'configuration_fence_generation',
      'configuration_fence_id',
      'fence_attempt_digest',
      'scope',
      'state',
    ],
    path + '.fence',
  );
  const fenceState = stringAt(fence.state, path + '.fence.state');
  if (
    !MANAGER_FENCE_STATES.has(
      fenceState as ManagerApplyRecord['fence']['state'],
    )
  ) {
    return fail(path + '.fence.state', 'a supported Manager fence state');
  }
  const fenceGeneration = fence.configuration_fence_generation === null
    ? null
    : positiveIntegerAt(
        fence.configuration_fence_generation,
        path + '.fence.configuration_fence_generation',
      );
  const scope = fence.scope === null
    ? null
    : jsonRecordAt(fence.scope, path + '.fence.scope');
  const request = objectAt(record.request, path + '.request');
  exactKeysAt(
    request,
    ['request_key', 'source_label'],
    path + '.request',
  );
  const terminalState = nullableStringAt(
    record.terminal_state,
    path + '.terminal_state',
  );
  if (
    terminalState !== null
    && !['succeeded', 'failed', 'unknown_effect'].includes(terminalState)
  ) {
    return fail(
      path + '.terminal_state',
      'succeeded, failed, unknown_effect, or null',
    );
  }
  const incomplete = booleanAt(record.incomplete, path + '.incomplete');
  if (incomplete !== (terminalState === null)) {
    return fail(
      path + '.incomplete',
      'true exactly while the operation has no terminal state',
    );
  }
  return {
    applyGeneration: positiveIntegerAt(
      record.apply_generation,
      path + '.apply_generation',
    ),
    applyId: positiveIntegerAt(record.apply_id, path + '.apply_id'),
    sceneInitialization: parseSceneInitialization(record.scene_initialization, path + '.scene_initialization'),
    candidateGraphRevision: stringAt(
      record.candidate_graph_revision,
      path + '.candidate_graph_revision',
    ),
    candidateRetainedBundleId: stringAt(
      record.candidate_retained_bundle_id,
      path + '.candidate_retained_bundle_id',
    ),
    committed: booleanAt(record.committed, path + '.committed'),
    expectedActiveProjectionRevision: parseProjectionRevision(
      record.expected_active_projection_revision,
      path + '.expected_active_projection_revision',
    ),
    fence: {
      acceptanceDigest: nullableStringAt(
        fence.acceptance_digest,
        path + '.fence.acceptance_digest',
      ),
      configurationFenceGeneration: fenceGeneration,
      configurationFenceId: nullableStringAt(
        fence.configuration_fence_id,
        path + '.fence.configuration_fence_id',
      ),
      fenceAttemptDigest: nullableStringAt(
        fence.fence_attempt_digest,
        path + '.fence.fence_attempt_digest',
      ),
      scope,
      state: fenceState as ManagerApplyRecord['fence']['state'],
    },
    incomplete,
    intentDigest: stringAt(record.intent_digest, path + '.intent_digest'),
    phase: phase as ManagerApplyPhase,
    request: {
      requestKey: requestKeyAt(request.request_key, path + '.request.request_key'),
      sourceLabel: stringAt(request.source_label, path + '.request.source_label'),
    },
    terminalState: terminalState as ManagerApplyRecord['terminalState'],
  };
}

function parseManagerOutstandingExchange(
  value: unknown,
  path: string,
): ManagerOutstandingExchange {
  const record = objectAt(value, path);
  exactKeysAt(record, ['channel', 'exchange', 'peer', 'since_ns'], path);
  const peer = nonEmptyStringAt(record.peer, path + '.peer');
  if (peer !== 'execution_host' && peer !== 'program_runner') {
    return fail(path + '.peer', 'execution_host or program_runner');
  }
  return {
    peer,
    channel: nonEmptyStringAt(record.channel, path + '.channel'),
    exchange: nonEmptyStringAt(record.exchange, path + '.exchange'),
    sinceNs: integerAt(record.since_ns, path + '.since_ns'),
  };
}

/**
 * The live Manager section's outstanding exchanges (OD-295, OD-298):
 * information only; empty when nothing is outstanding or no payload is held.
 */
export function managerSectionOutstandingExchanges(
  payload: Record<string, unknown> | null,
): ManagerOutstandingExchange[] {
  const runtime = payload === null ? undefined : objectAt(payload.runtime, 'manager.runtime');
  if (runtime?.outstanding_exchanges === undefined) return [];
  return boundedArrayAt(runtime.outstanding_exchanges, 'manager.runtime.outstanding_exchanges', 8)
    .map((item, index) => parseManagerOutstandingExchange(
      item, 'manager.runtime.outstanding_exchanges[' + index + ']'));
}

function parseManagerRuntimeProjection(
  value: unknown,
  path: string,
): ManagerRuntimeProjection {
  const record = objectAt(value, path);
  allowedKeysAt(
    record,
    ['converged', 'desired_units', 'observed_units'],
    ['outstanding_exchanges'],
    path,
  );
  const outstanding = record.outstanding_exchanges === undefined
    ? undefined
    : boundedArrayAt(record.outstanding_exchanges, path + '.outstanding_exchanges', 8)
      .map((item, index) => parseManagerOutstandingExchange(
        item, path + '.outstanding_exchanges[' + index + ']'));
  return {
    ...(outstanding === undefined ? {} : { outstandingExchanges: outstanding }),
    converged: booleanAt(record.converged, path + '.converged'),
    desiredUnits: boundedArrayAt(
      record.desired_units,
      path + '.desired_units',
      4096,
    ).map((item, index) => jsonValueAt(item, path + '.desired_units[' + index + ']')),
    observedUnits: boundedArrayAt(
      record.observed_units,
      path + '.observed_units',
      4096,
    ).map((item, index) => jsonValueAt(item, path + '.observed_units[' + index + ']')),
  };
}

export function parseManagerStatusProjection(
  value: unknown,
): ManagerStatusProjection {
  const record = objectAt(value, 'managerStatus');
  exactKeysAt(record, ['schema_version', 'source', 'status'], 'managerStatus');
  const schemaVersion = stringAt(
    record.schema_version,
    'managerStatus.schema_version',
  );
  if (schemaVersion !== 'manyforge.manager_status_projection.v2') {
    return fail(
      'managerStatus.schema_version',
      'manyforge.manager_status_projection.v2',
    );
  }
  const status = objectAt(record.status, 'managerStatus.status');
  allowedKeysAt(
    status,
    ['active', 'api_version', 'apply', 'cell_id', 'manager_ready', 'runtime'],
    ['fault'],
    'managerStatus.status',
  );
  const apiVersion = stringAt(
    status.api_version,
    'managerStatus.status.api_version',
  );
  if (apiVersion !== 'manyforge.manager_source.v2') {
    return fail(
      'managerStatus.status.api_version',
      'manyforge.manager_source.v2',
    );
  }
  return {
    schemaVersion,
    source: parseManagerSourceMetadata(record.source, 'managerStatus.source'),
    status: {
      apiVersion,
      active: parseManagerActiveProjection(
        status.active,
        'managerStatus.status.active',
      ),
      apply: parseManagerApplyAvailability(
        status.apply,
        'managerStatus.status.apply',
      ),
      cellId: stringAt(status.cell_id, 'managerStatus.status.cell_id'),
      managerReady: booleanAt(
        status.manager_ready,
        'managerStatus.status.manager_ready',
      ),
      runtime: parseManagerRuntimeProjection(
        status.runtime,
        'managerStatus.status.runtime',
      ),
      ...(status.fault === undefined
        ? {}
        : { fault: parseManagerFault(status.fault, 'managerStatus.status.fault') }),
    },
  };
}

/** OD-529: the Manager's own fault, raised once (its operator alarm shows it). */
function parseManagerFault(value: unknown, path: string): ManagerFault {
  const record = objectAt(value, path);
  exactKeysAt(record, ['code', 'details'], path);
  return {
    code: stringAt(record.code, path + '.code'),
    details: stringRecordAt(record.details, path + '.details'),
  };
}

export function parseManagerGraphProjection(
  value: unknown,
): ManagerGraphProjection {
  const record = objectAt(value, 'managerGraph');
  allowedKeysAt(
    record,
    ['cell_graph', 'graph_revision', 'retained_bundle_id', 'schema_version', 'source'],
    ['component_simulator_dependencies'],
    'managerGraph',
  );
  const schemaVersion = stringAt(
    record.schema_version,
    'managerGraph.schema_version',
  );
  if (schemaVersion !== 'manyforge.manager_graph_projection.v2') {
    return fail(
      'managerGraph.schema_version',
      'manyforge.manager_graph_projection.v2',
    );
  }
  return {
    schemaVersion,
    source: parseManagerSourceMetadata(record.source, 'managerGraph.source'),
    graphRevision: stringAt(record.graph_revision, 'managerGraph.graph_revision'),
    retainedBundleId: stringAt(
      record.retained_bundle_id,
      'managerGraph.retained_bundle_id',
    ),
    cellGraph: jsonRecordAt(record.cell_graph, 'managerGraph.cell_graph'),
  };
}

export function parseManagerDiffProjection(
  value: unknown,
): ManagerDiffProjection {
  const record = objectAt(value, 'managerDiff');
  exactKeysAt(
    record,
    ['converged', 'desired_units', 'observed_units', 'schema_version', 'source'],
    'managerDiff',
  );
  const schemaVersion = stringAt(
    record.schema_version,
    'managerDiff.schema_version',
  );
  if (schemaVersion !== 'manyforge.manager_diff_projection.v2') {
    return fail(
      'managerDiff.schema_version',
      'manyforge.manager_diff_projection.v2',
    );
  }
  return {
    schemaVersion,
    source: parseManagerSourceMetadata(record.source, 'managerDiff.source'),
    converged: booleanAt(record.converged, 'managerDiff.converged'),
    desiredUnits: boundedArrayAt(
      record.desired_units,
      'managerDiff.desired_units',
      4096,
    ).map((item, index) => jsonValueAt(item, 'managerDiff.desired_units[' + index + ']')),
    observedUnits: boundedArrayAt(
      record.observed_units,
      'managerDiff.observed_units',
      4096,
    ).map((item, index) => jsonValueAt(item, 'managerDiff.observed_units[' + index + ']')),
  };
}

export function parseManagerDeploymentCandidatePreviewResponse(
  value: unknown,
): ManagerDeploymentCandidatePreviewResponse {
  const record = objectAt(value, 'managerDeploymentCandidatePreview');
  exactKeysAt(
    record,
    ['api_version', 'candidate_receipt', 'converged', 'diff', 'impact', 'ok'],
    'managerDeploymentCandidatePreview',
  );
  if (record.ok !== true) {
    return fail('managerDeploymentCandidatePreview.ok', 'true');
  }
  const apiVersion = stringAt(
    record.api_version,
    'managerDeploymentCandidatePreview.api_version',
  );
  if (apiVersion !== 'manyforge.manager_command_response.v3') {
    return fail(
      'managerDeploymentCandidatePreview.api_version',
      'manyforge.manager_command_response.v3',
    );
  }
  const receipt = objectAt(
    record.candidate_receipt,
    'managerDeploymentCandidatePreview.candidate_receipt',
  );
  exactKeysAt(
    receipt,
    [
      'candidate_graph_revision',
      'candidate_retained_bundle_id',
      'deployment_revision',
      'expected_admission_generation',
      'destructive_impact',
      'expected_current',
      'impact_digest',
      'prepared_activation_id',
      'receipt_digest',
      'schema_version',
    ],
    'managerDeploymentCandidatePreview.candidate_receipt',
  );
  const schemaVersion = stringAt(
    receipt.schema_version,
    'managerDeploymentCandidatePreview.candidate_receipt.schema_version',
  );
  if (schemaVersion !== 'manyforge.manager_deployment_candidate_receipt.v3') {
    return fail(
      'managerDeploymentCandidatePreview.candidate_receipt.schema_version',
      'manyforge.manager_deployment_candidate_receipt.v3',
    );
  }
  const expected = objectAt(
    receipt.expected_current,
    'managerDeploymentCandidatePreview.candidate_receipt.expected_current',
  );
  exactKeysAt(
    expected,
    ['graph_revision', 'retained_bundle_id'],
    'managerDeploymentCandidatePreview.candidate_receipt.expected_current',
  );
  const diff = objectAt(record.diff, 'managerDeploymentCandidatePreview.diff');
  const recordKinds = [
    'component_attachments',
    'controllable_components',
    'control_bindings',
    'control_domains',
    'model_instances',
    'runtime_units',
  ] as const;
  exactKeysAt(diff, [...recordKinds], 'managerDeploymentCandidatePreview.diff');
  const parsedDiff: Record<string, ManagerDeploymentRecordDiff> = {};
  for (const kind of recordKinds) {
    const row = objectAt(diff[kind], `managerDeploymentCandidatePreview.diff.${kind}`);
    exactKeysAt(
      row,
      ['added', 'changed', 'removed'],
      `managerDeploymentCandidatePreview.diff.${kind}`,
    );
    const strings = (field: 'added' | 'changed' | 'removed') => boundedArrayAt(
      row[field],
      `managerDeploymentCandidatePreview.diff.${kind}.${field}`,
      4096,
    ).map((item, index) => stringAt(
      item,
      `managerDeploymentCandidatePreview.diff.${kind}.${field}[${index}]`,
    ));
    parsedDiff[kind] = {
      added: strings('added'),
      changed: strings('changed'),
      removed: strings('removed'),
    };
  }
  return {
    apiVersion,
    candidateReceipt: {
      schema_version: schemaVersion,
      deployment_revision: digestAt(receipt.deployment_revision, 'candidateReceipt.deployment_revision'),
      prepared_activation_id: digestAt(receipt.prepared_activation_id, 'candidateReceipt.prepared_activation_id'),
      candidate_retained_bundle_id: stringAt(receipt.candidate_retained_bundle_id, 'candidateReceipt.candidate_retained_bundle_id'),
      candidate_graph_revision: stringAt(receipt.candidate_graph_revision, 'candidateReceipt.candidate_graph_revision'),
      expected_current: {
        graph_revision: stringAt(expected.graph_revision, 'candidateReceipt.expected_current.graph_revision'),
        retained_bundle_id: stringAt(expected.retained_bundle_id, 'candidateReceipt.expected_current.retained_bundle_id'),
      },
      expected_admission_generation: positiveIntegerAt(receipt.expected_admission_generation, 'candidateReceipt.expected_admission_generation'),
      impact_digest: digestAt(receipt.impact_digest, 'candidateReceipt.impact_digest'),
      destructive_impact: booleanAt(receipt.destructive_impact, 'candidateReceipt.destructive_impact'),
      receipt_digest: digestAt(receipt.receipt_digest, 'candidateReceipt.receipt_digest'),
    },
    converged: booleanAt(record.converged, 'managerDeploymentCandidatePreview.converged'),
    diff: parsedDiff,
    impact: parseManagerDeploymentImpact(record.impact, 'managerDeploymentCandidatePreview.impact'),
  };
}

/** The non-executable outcome's named references (shared by impact/status). */
function programUnresolvedReferencesAt(
  outcome: JsonObject,
  outcomePath: string,
): {
  unresolvedReferences: ProgramUnresolvedReference[];
  affectedNodes: string[];
  affectedExecutionGroups: string[];
} {
  const strings = (item: unknown, itemPath: string) => boundedArrayAt(item, itemPath, 4096)
    .map((entry, index) => stringAt(entry, `${itemPath}[${index}]`));
  const unresolvedReferences = boundedArrayAt(
    outcome.unresolved_targets,
    `${outcomePath}.unresolved_targets`,
    256,
  ).map((entry, index) => {
    const rowPath = `${outcomePath}.unresolved_targets[${index}]`;
    const row = objectAt(entry, rowPath);
    exactKeysAt(row, ['target', 'detail', 'reason'], rowPath);
    const target = objectAt(row.target, `${rowPath}.target`);
    exactKeysAt(target, ['component_id', 'command_target_id'], `${rowPath}.target`);
    return {
      target: {
        component_id: stringAt(target.component_id, `${rowPath}.target.component_id`),
        command_target_id: stringAt(target.command_target_id, `${rowPath}.target.command_target_id`),
      },
      reason: stringAt(row.reason, `${rowPath}.reason`),
      detail: stringAt(row.detail, `${rowPath}.detail`),
    };
  });
  if (unresolvedReferences.length === 0) {
    return fail(`${outcomePath}.unresolved_targets`, 'at least one named reference');
  }
  return {
    unresolvedReferences,
    affectedNodes: strings(outcome.affected_nodes, `${outcomePath}.affected_nodes`),
    affectedExecutionGroups: strings(
      outcome.affected_execution_groups,
      `${outcomePath}.affected_execution_groups`,
    ),
  };
}

export function parseAppliedProgramStatus(value: unknown): AppliedProgramStatus {
  const path = 'appliedProgramStatus';
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'deployment_revision', 'executable',
    'graph_revision', 'message', 'non_executable', 'program',
    'program_binding_id', 'program_revision', 'record_digest',
    'retained_bundle_id', 'origin', 'schema_version',
  ], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.applied_program_status.v2') {
    return fail(`${path}.schema_version`, 'manyforge.applied_program_status.v2');
  }
  const origin = parsePreparedActivationOrigin(record.origin, `${path}.origin`);
  const executable = booleanAt(record.executable, `${path}.executable`);
  const noProgram = record.program_revision === null;
  if ((noProgram && (schemaVersion !== 'manyforge.applied_program_status.v2'
      || executable || record.non_executable !== null
      || record.program !== null))
    || (!noProgram && executable !== (record.non_executable === null))
    || executable !== (record.program_binding_id !== null)) {
    return fail(path, 'a binding exactly when executable, named references otherwise');
  }
  const references = record.non_executable === null
    ? { unresolvedReferences: [], affectedNodes: [], affectedExecutionGroups: [] }
    : programUnresolvedReferencesAt(
      objectAt(record.non_executable, `${path}.non_executable`),
      `${path}.non_executable`,
    );
  return {
    deploymentRevision: digestAt(
      record.deployment_revision,
      `${path}.deployment_revision`,
    ),
    executable,
    programRevision: noProgram ? null : digestAt(record.program_revision, `${path}.program_revision`),
    origin,
    message: nullableStringAt(record.message, `${path}.message`),
    ...references,
  };
}

const IMPACT_DISPOSITIONS = ['retain', 'add', 'remove', 'replace'] as const;

function parseManagerDeploymentImpact(
  value: unknown,
  path: string,
): ManagerDeploymentImpact {
  const record = objectAt(value, path);
  exactKeysAt(
    record,
    [
      'attachment_changed_components', 'collision_rules', 'component_delta_digest', 'components',
      'destructive', 'detached_components', 'mesh_depth_reports', 'program',
      'shared_scene_projection_changed',
    ],
    path,
  );
  const strings = (item: unknown, itemPath: string) => boundedArrayAt(item, itemPath, 4096)
    .map((entry, index) => stringAt(entry, `${itemPath}[${index}]`));
  const components = boundedArrayAt(record.components, `${path}.components`, 128)
    .map((entry, index) => {
      const rowPath = `${path}.components[${index}]`;
      const row = objectAt(entry, rowPath);
      exactKeysAt(
        row,
        ['controllable_component_id', 'disposition', 'replacement_reasons'],
        rowPath,
      );
      const disposition = stringAt(row.disposition, `${rowPath}.disposition`);
      if (!(IMPACT_DISPOSITIONS as readonly string[]).includes(disposition)) {
        return fail(`${rowPath}.disposition`, 'retain, add, remove, or replace');
      }
      return {
        controllable_component_id: stringAt(
          row.controllable_component_id,
          `${rowPath}.controllable_component_id`,
        ),
        disposition: disposition as ManagerDeploymentImpactComponent['disposition'],
        replacement_reasons: strings(row.replacement_reasons, `${rowPath}.replacement_reasons`),
      };
    });
  const program = objectAt(record.program, `${path}.program`);
  exactKeysAt(
    program,
    ['executable', 'non_executable', 'program_revision'],
    `${path}.program`,
  );
  const executable = booleanAt(program.executable, `${path}.program.executable`);
  let unresolvedReferences: ProgramUnresolvedReference[] = [];
  let affectedNodes: string[] = [];
  let affectedExecutionGroups: string[] = [];
  const noProgram = program.program_revision === null;
  if ((noProgram && (executable || program.non_executable !== null))
    || (!noProgram && executable !== (program.non_executable === null))) {
    return fail(`${path}.program.non_executable`, 'present exactly for a non-executable Program');
  }
  if (program.non_executable !== null) {
    const outcomePath = `${path}.program.non_executable`;
    ({ unresolvedReferences, affectedNodes, affectedExecutionGroups } =
      programUnresolvedReferencesAt(objectAt(program.non_executable, outcomePath), outcomePath));
  }
  return {
    destructive: booleanAt(record.destructive, `${path}.destructive`),
    components,
    attachmentChangedComponents: strings(
      record.attachment_changed_components,
      `${path}.attachment_changed_components`,
    ),
    detachedComponents: strings(record.detached_components, `${path}.detached_components`),
    sharedSceneProjectionChanged: booleanAt(
      record.shared_scene_projection_changed,
      `${path}.shared_scene_projection_changed`,
    ),
    componentDeltaDigest: digestAt(record.component_delta_digest, `${path}.component_delta_digest`),
    program: {
      executable,
      programRevision: noProgram ? null : digestAt(program.program_revision, `${path}.program.program_revision`),
      unresolvedReferences,
      affectedNodes,
      affectedExecutionGroups,
    },
  };
}

export function parseManagerApplyResponse(value: unknown): ManagerApplyResponse {
  const record = objectAt(value, 'managerApply');
  exactKeysAt(
    record,
    [
      'api_version',
      'apply_generation',
      'apply_id',
      'candidate_projection_revision',
      'error',
      'ok',
      'replay_status',
      'request_key',
      'state',
    ],
    'managerApply',
  );
  const apiVersion = stringAt(record.api_version, 'managerApply.api_version');
  if (apiVersion !== 'manyforge.manager_command_response.v3') {
    return fail(
      'managerApply.api_version',
      'manyforge.manager_command_response.v3',
    );
  }
  const ok = booleanAt(record.ok, 'managerApply.ok');
  if (!ok) {
    return fail('managerApply.ok', 'true for an accepted Apply');
  }
  if (record.error !== null) {
    return fail('managerApply.error', 'null for an accepted Apply');
  }
  const replayStatus = stringAt(
    record.replay_status,
    'managerApply.replay_status',
  );
  if (replayStatus !== 'accepted_new' && replayStatus !== 'replayed_exact') {
    return fail(
      'managerApply.replay_status',
      'accepted_new or replayed_exact',
    );
  }
  const state = stringAt(record.state, 'managerApply.state');
  if (!['pending', 'succeeded', 'failed', 'unknown_effect'].includes(state)) {
    return fail(
      'managerApply.state',
      'pending, succeeded, failed, or unknown_effect',
    );
  }
  const applyId = positiveIntegerAt(record.apply_id, 'managerApply.apply_id');
  const requestKey = requestKeyAt(record.request_key, 'managerApply.request_key');
  const base = {
    apiVersion: 'manyforge.manager_command_response.v3' as const,
    applyGeneration: positiveIntegerAt(
      record.apply_generation,
      'managerApply.apply_generation',
    ),
    applyId,
    error: null,
    ok: true as const,
    replayStatus: replayStatus as ManagerApplyReplayStatus,
    requestKey,
  };
  if (state !== 'succeeded') {
    if (record.candidate_projection_revision !== null) {
      return fail(
        'managerApply.candidate_projection_revision',
        'null unless Apply succeeded',
      );
    }
    return {
      ...base,
      candidateProjectionRevision: null,
      state: state as 'pending' | 'failed' | 'unknown_effect',
    };
  }
  if (record.candidate_projection_revision === null) {
    return fail(
      'managerApply.candidate_projection_revision',
      'a projection revision while Apply has succeeded',
    );
  }
  return {
    ...base,
    candidateProjectionRevision: parseProjectionRevision(
      record.candidate_projection_revision,
      'managerApply.candidate_projection_revision',
    ),
    state: 'succeeded',
  };
}

const MANAGER_APPLY_LIFECYCLE_PHASES = new Set<ManagerApplyLifecyclePhase>([
  'accepted',
  'fence_acquired',
  'fence_accepted',
  'runtime_converged',
  'scene_staged',
  'scene_activated',
  'composed',
  'published',
  'settled',
]);

function managerApplyLifecyclePhaseAt(
  value: unknown,
  path: string,
): ManagerApplyLifecyclePhase {
  const phase = stringAt(value, path) as ManagerApplyLifecyclePhase;
  if (!MANAGER_APPLY_LIFECYCLE_PHASES.has(phase)) {
    return fail(path, 'a supported Manager Apply lifecycle phase');
  }
  return phase;
}

export function parseManagerApplyStatus(value: unknown): ManagerApplyStatus {
  const boundedText = (
    text: unknown,
    path: string,
    maximumBytes: number,
  ): string => {
    const parsed = nonEmptyStringAt(text, path);
    if (
      parsed !== parsed.normalize('NFC')
      || new TextEncoder().encode(parsed).length > maximumBytes
    ) {
      return fail(path, `nonempty NFC text of at most ${maximumBytes} bytes`);
    }
    return parsed;
  };
  const record = objectAt(value, 'managerApplyStatus');
  exactKeysAt(record, [
    'api_version', 'apply_generation', 'apply_id',
    'candidate_projection_revision', 'error', 'failure', 'last_progress',
    'ok', 'phase', 'prepared_activation', 'request_key',
    'state', 'scene_initialization',
    'failure_acknowledgement',
  ], 'managerApplyStatus');
  const apiVersion = stringAt(
    record.api_version,
    'managerApplyStatus.api_version',
  );
  if (apiVersion !== 'manyforge.manager_command_response.v3') {
    return fail(
      'managerApplyStatus.api_version',
      'manyforge.manager_command_response.v3',
    );
  }
  if (!booleanAt(record.ok, 'managerApplyStatus.ok')) {
    return fail('managerApplyStatus.ok', 'true for an observed operation');
  }
  if (record.error !== null) {
    return fail('managerApplyStatus.error', 'null for an observed operation');
  }
  const phase = managerApplyLifecyclePhaseAt(
    record.phase,
    'managerApplyStatus.phase',
  );
  const progress = objectAt(
    record.last_progress,
    'managerApplyStatus.last_progress',
  );
  exactKeysAt(
    progress,
    ['phase', 'record_digest'],
    'managerApplyStatus.last_progress',
  );
  const progressPhase = managerApplyLifecyclePhaseAt(
    progress.phase,
    'managerApplyStatus.last_progress.phase',
  );
  if (progressPhase !== phase) {
    return fail(
      'managerApplyStatus.last_progress.phase',
      'the reported operation phase',
    );
  }
  const activation = objectAt(
    record.prepared_activation,
    'managerApplyStatus.prepared_activation',
  );
  exactKeysAt(activation, [
    'captured_input_digest', 'deployment_revision',
    'program_binding_id', 'prepared_activation_id',
  ], 'managerApplyStatus.prepared_activation');
  const state = stringAt(record.state, 'managerApplyStatus.state');
  if (!['pending', 'succeeded', 'failed', 'unknown_effect'].includes(state)) {
    return fail(
      'managerApplyStatus.state',
      'pending, succeeded, failed, or unknown_effect',
    );
  }
  const candidate = record.candidate_projection_revision === null
    ? null
    : parseProjectionRevision(
      record.candidate_projection_revision,
      'managerApplyStatus.candidate_projection_revision',
    );
  const failure = record.failure === null
    ? null
    : (() => {
      const failureRecord = objectAt(record.failure, 'managerApplyStatus.failure');
      exactKeysAt(failureRecord, [
        'cause_code', 'cause_details', 'code', 'effect_boundary',
        'effect_disposition', 'message', 'phase', 'producer',
      ], 'managerApplyStatus.failure');
      const causeDetailsRecord = objectAt(
        failureRecord.cause_details,
        'managerApplyStatus.failure.cause_details',
      );
      const causeDetails: Record<string, string> = {};
      for (const [key, item] of Object.entries(causeDetailsRecord)) {
        if (typeof item !== 'string') {
          return fail(`managerApplyStatus.failure.cause_details.${key}`, 'a string');
        }
        causeDetails[key] = item;
      }
      // `before_effect`: no configuration, runtime, component or Scene change;
      // a claim, a fence and closed readiness may still exist.
      const effectBoundary = stringAt(
        failureRecord.effect_boundary,
        'managerApplyStatus.failure.effect_boundary',
      );
      if (effectBoundary !== 'before_effect' && effectBoundary !== 'unknown') {
        return fail('managerApplyStatus.failure.effect_boundary', 'before_effect or unknown');
      }
      const failurePhase = managerApplyLifecyclePhaseAt(
        failureRecord.phase,
        'managerApplyStatus.failure.phase',
      );
      const effectDisposition = stringAt(
        failureRecord.effect_disposition,
        'managerApplyStatus.failure.effect_disposition',
      );
      if (effectDisposition !== 'known' && effectDisposition !== 'unknown') {
        return fail(
          'managerApplyStatus.failure.effect_disposition',
          'known or unknown',
        );
      }
      return {
        code: boundedText(
          failureRecord.code,
          'managerApplyStatus.failure.code',
          128,
        ),
        message: boundedText(
          failureRecord.message,
          'managerApplyStatus.failure.message',
          1024,
        ),
        phase: failurePhase,
        effectDisposition: effectDisposition as ManagerApplyFailure['effectDisposition'],
        causeCode: boundedText(
          failureRecord.cause_code,
          'managerApplyStatus.failure.cause_code',
          128,
        ),
        causeDetails,
        producer: boundedText(
          failureRecord.producer,
          'managerApplyStatus.failure.producer',
          64,
        ),
        effectBoundary: effectBoundary as ManagerApplyFailure['effectBoundary'],
      };
    })();
  if ((state === 'succeeded') !== (candidate !== null)) {
    return fail(
      'managerApplyStatus.candidate_projection_revision',
      'present only for a terminal success',
    );
  }
  const failed = state === 'failed' || state === 'unknown_effect';
  if (failed !== (failure !== null)) {
    return fail(
      'managerApplyStatus.failure',
      'present only for a terminal failure',
    );
  }
  if (state === 'succeeded' && phase !== 'settled') {
    return fail('managerApplyStatus.phase', 'settled for terminal success');
  }
  if (failure !== null) {
    if (failure.phase !== phase) {
      return fail(
        'managerApplyStatus.failure.phase',
        'the reported operation phase',
      );
    }
    const expected = state === 'failed' ? 'known' : 'unknown';
    if (failure.effectDisposition !== expected) {
      return fail(
        'managerApplyStatus.failure.effect_disposition',
        expected,
      );
    }
    if (failure.effectBoundary === 'before_effect'
      && failure.effectDisposition !== 'known') {
      return fail(
        'managerApplyStatus.failure.effect_disposition',
        'known when effect_boundary is before_effect',
      );
    }
  }
  const failureAcknowledgement = stringAt(
    record.failure_acknowledgement,
    'managerApplyStatus.failure_acknowledgement',
  );
  if (!['available', 'acknowledged', 'unavailable'].includes(failureAcknowledgement)) {
    return fail(
      'managerApplyStatus.failure_acknowledgement',
      'available, acknowledged, or unavailable',
    );
  }
  if (failureAcknowledgement !== 'unavailable'
    && (state !== 'failed' || failure === null
      || failure.effectBoundary !== 'before_effect')) {
    return fail(
      'managerApplyStatus.failure_acknowledgement',
      'available or acknowledged only for a failed Apply with a retained before-effect failure',
    );
  }
  return {
    apiVersion,
    applyGeneration: positiveIntegerAt(
      record.apply_generation,
      'managerApplyStatus.apply_generation',
    ),
    applyId: positiveIntegerAt(record.apply_id, 'managerApplyStatus.apply_id'),
    sceneInitialization: parseSceneInitialization(record.scene_initialization, 'managerApplyStatus.scene_initialization'),
    candidateProjectionRevision: candidate,
    error: null,
    failure,
    lastProgress: {
      phase: progressPhase,
      recordDigest: digestAt(
        progress.record_digest,
        'managerApplyStatus.last_progress.record_digest',
      ),
    },
    ok: true,
    phase,
    preparedActivation: {
      capturedInputDigest: digestAt(
        activation.captured_input_digest,
        'managerApplyStatus.prepared_activation.captured_input_digest',
      ),
      deploymentRevision: digestAt(
        activation.deployment_revision,
        'managerApplyStatus.prepared_activation.deployment_revision',
      ),
      programBindingId: activation.program_binding_id === null
        ? null
        : digestAt(
          activation.program_binding_id,
          'managerApplyStatus.prepared_activation.program_binding_id',
        ),
      preparedActivationId: digestAt(
        activation.prepared_activation_id,
        'managerApplyStatus.prepared_activation.prepared_activation_id',
      ),
    },
    requestKey: requestKeyAt(record.request_key, 'managerApplyStatus.request_key'),
    state: state as ManagerApplyStatus['state'],
    failureAcknowledgement: failureAcknowledgement as ManagerApplyStatus['failureAcknowledgement'],
  };
}

export function parsePreparedActivationOrigin(value: unknown, path: string): PreparedActivationOrigin {
  const row = objectAt(value, path);
  if (row.kind !== 'scenario') return fail(`${path}.kind`, 'scenario');
  exactKeysAt(row, ['kind', 'scenario_id', 'source_document_digest', 'project_path'], path);
  return { kind: 'scenario', scenarioId: stringAt(row.scenario_id, `${path}.scenario_id`),
    sourceDocumentDigest: digestAt(row.source_document_digest, `${path}.source_document_digest`),
    projectPath: projectPathAt(row.project_path, `${path}.project_path`) };
}

export function parsePreparedActivationInput(
  value: unknown,
  path: string,
): PreparedActivationInput {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'schema_version', 'prepared_activation_id', 'origin',
    'captured_input_digest',
    'deployment_revision', 'retained_bundle_id', 'graph_revision',
    'program_revision', 'program_outcome',
    'node_environment_digest', 'assistant_mode', 'scene_meshes',
  ], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.prepared_activation_input.v8') {
    return fail(
      `${path}.schema_version`,
      'manyforge.prepared_activation_input.v8',
    );
  }
  const sceneMeshes = parsePreparedSceneMeshes(record.scene_meshes, `${path}.scene_meshes`);
  const outcome = objectAt(record.program_outcome, `${path}.program_outcome`);
  const origin = parsePreparedActivationOrigin(record.origin, `${path}.origin`);
  const outcomeKind = stringAt(outcome.kind, `${path}.program_outcome.kind`);
  let programBindingId: string | null;
  if (outcomeKind === 'no_program') {
    exactKeysAt(outcome, ['kind'], `${path}.program_outcome`);
    if (record.program_revision !== null
      || record.assistant_mode !== 'optional' || sceneMeshes.length > 0) {
      return fail(path, 'no_program with no Program identities');
    }
    programBindingId = null;
  } else if (outcomeKind === 'bound') {
    exactKeysAt(outcome, ['kind', 'program_binding_id'], `${path}.program_outcome`);
    programBindingId = digestAt(
      outcome.program_binding_id,
      `${path}.program_outcome.program_binding_id`,
    );
  } else if (outcomeKind === 'non_executable') {
    exactKeysAt(outcome, ['kind', 'outcome'], `${path}.program_outcome`);
    objectAt(outcome.outcome, `${path}.program_outcome.outcome`);
    programBindingId = null;
  } else {
    return fail(`${path}.program_outcome.kind`, 'bound, non_executable, or no_program');
  }
  return {
    schemaVersion,
    preparedActivationId: digestAt(record.prepared_activation_id,
      `${path}.prepared_activation_id`),
    origin,
    capturedInputDigest: digestAt(record.captured_input_digest,
      `${path}.captured_input_digest`),
    deploymentRevision: digestAt(
      record.deployment_revision,
      `${path}.deployment_revision`,
    ),
    retainedBundleId: digestAt(
      record.retained_bundle_id,
      `${path}.retained_bundle_id`,
    ),
    graphRevision: digestAt(record.graph_revision, `${path}.graph_revision`),
    programRevision: outcomeKind === 'no_program' ? null : digestAt(
      record.program_revision,
      `${path}.program_revision`,
    ),
    programBindingId,
    nodeEnvironmentDigest: digestAt(record.node_environment_digest,
      `${path}.node_environment_digest`),
    assistantMode: (() => {
      const mode = stringAt(record.assistant_mode, `${path}.assistant_mode`);
      if (mode !== 'required' && mode !== 'optional' && mode !== 'forbidden') {
        return fail(`${path}.assistant_mode`, 'required, optional, or forbidden');
      }
      return mode;
    })(),
    sceneMeshes,
  };
}

/** Code-point order, as the native side sorts the UTF-8 URIs. */
function codePointLess(left: string, right: string): boolean {
  const a = Array.from(left, (character) => character.codePointAt(0) as number);
  const b = Array.from(right, (character) => character.codePointAt(0) as number);
  for (let index = 0; index < Math.min(a.length, b.length); index += 1) {
    if (a[index] !== b[index]) return a[index] < b[index];
  }
  return a.length < b.length;
}

/** The captured Program scene meshes: sorted by URI, unique (OD-335). */
function parsePreparedSceneMeshes(value: unknown, path: string): PreparedSceneMesh[] {
  const rows = boundedArrayAt(value, path, 4096).map((raw, index) => {
    const row = objectAt(raw, `${path}[${index}]`);
    exactKeysAt(row, ['byte_size', 'content_digest', 'resource_uri'], `${path}[${index}]`);
    return {
      byteSize: positiveIntegerAt(row.byte_size, `${path}[${index}].byte_size`),
      contentDigest: digestAt(row.content_digest, `${path}[${index}].content_digest`),
      resourceUri: nonEmptyStringAt(row.resource_uri, `${path}[${index}].resource_uri`),
    };
  });
  rows.forEach((row, index) => {
    if (index > 0 && !codePointLess(rows[index - 1].resourceUri, row.resourceUri)) {
      fail(`${path}[${index}].resource_uri`, 'sorted unique scene mesh URIs');
    }
  });
  return rows;
}
