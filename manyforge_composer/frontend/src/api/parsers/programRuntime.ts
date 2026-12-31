import type {
  ErrorDTO,
  JsonValue,
  NodeEnvironmentResponse,
  NodeImplementationAvailability,
  PersistentKeyValue,
  PersistentKeyValueEdit,
  PersistentKeyValues,
  ProgramRunKeyValue,
  ProgramRunKeyValues,
  ExpressionCheckResult,
  ExpressionDiagnostic,
  ExpressionValueType,
  ProgramBlendReason,
  ProgramBlendResult,
  ProgramBlendReasonCode,
  ProgramCycleStatus,
  ProgramFailureRelease,
  ProgramLookAheadEntry,
  ProgramLookAheadStopCode,
  ProgramMotionMark,
  ProgramNodeTiming,
  ProgramNodeWaitValue,
  ProgramRunStateName,
  ProgramRunStatus,
  FailureDetails,
  FailureOrigin,
  StructuredError,
  ProgramExecutionSelectionControls,
  CycleRecoveryAction,
  CycleRecoveryActionId,
  CycleRecoveryOffer,
  ProgramOperatorQuestion,
  ProgramOperatorQuestionOption,
  ProgramRecoveryHold,
  ProgramRuntimeControlProjection,
  ProgramRuntimeControlsSnapshot,
  RuntimeControlAuditEvent,
  MotionFailedAuditEvent,
  MotionFailedAuditFacts,
  RejectedPose,
  TakeoverFallbackAuditEvent,
  TakeoverFallbackAuditFacts,
} from '../../types/api';
import type { RuntimeScaleControlAccepted, RuntimeScaleControlStatus, ProgramRunAdmittedSpeeds } from '../../types/robotControl';
import type { JsonObject } from './shared';
import { errorReferenceText, type ErrorReference } from '../../state/errorReference';
import { isApplicationStartId, isRequestKey } from '../applicationIdentity';
import { parseIoOutputWriteDetails, parseProgramRunEnd, parseTypedError } from './components';
import { parseRunnerCommands } from './commandRows';
import {
  allowedKeysAt,
  arrayAt,
  booleanAt,
  boundedArrayAt,
  digestAt,
  exactKeysAt,
  fail,
  int64NumberOrTextAt,
  integerAt,
  jsonRecordAt,
  jsonValueAt,
  monotonicNanosecondsAt,
  nonEmptyStringAt,
  nullableNumberAt,
  nullableStringAt,
  numberAt,
  objectAt,
  positiveIntegerAt,
  projectPathAt,
  stringArrayAt,
  stringAt,
} from './shared';

export function parseProgramCycleStatus(value: unknown): ProgramCycleStatus {
  const record = objectAt(value, 'programCycleStatus');
  allowedKeysAt(record, [
    'cycle_generation', 'state', 'program_run_id',
    'cycle_claim_generation', 'terminal_or_settlement_reference',
    'run_revision', 'node_status_revision',
    'runtime_control_revision', 'recovery_offer', 'run', 'runtime_controls',
    'execution_control_revision',
    'causal_request_key', 'current_command_kind', 'runner_commands',
    'failure', 'failure_releases', 'reset_phase', 'reset_options', 'reset_robot_position',
    'allowed_commands',
  ], ['run_end', 'causal_display'], 'programCycleStatus');
  const state = stringAt(record.state, 'programCycleStatus.state');
  if (!['idle_after_reset', 'starting', 'running',
    'resetting', 'terminal_awaiting_reset'].includes(state)) {
    return fail('programCycleStatus.state', 'a supported Program cycle state');
  }
  const parsed: ProgramCycleStatus = {
    cycleGeneration: positiveIntegerAt(
      record.cycle_generation,
      'programCycleStatus.cycle_generation',
    ),
    state: state as ProgramCycleStatus['state'],
    programRunId: nullablePositiveIntegerAt(
      record.program_run_id,
      'programCycleStatus.program_run_id',
    ),
    cycleClaimGeneration: record.cycle_claim_generation === null
      ? null
      : positiveIntegerAt(
        record.cycle_claim_generation,
        'programCycleStatus.cycle_claim_generation',
      ),
    terminalOrSettlementReference:
      record.terminal_or_settlement_reference === null
        ? null
        : digestAt(
          record.terminal_or_settlement_reference,
          'programCycleStatus.terminal_or_settlement_reference',
        ),
    runRevision: record.run_revision === null
      ? null
      : positiveIntegerAt(record.run_revision, 'programCycleStatus.run_revision'),
    nodeStatusRevision: record.node_status_revision === null
      ? null
      : positiveIntegerAt(
        record.node_status_revision,
        'programCycleStatus.node_status_revision',
      ),
    runtimeControlRevision: record.runtime_control_revision === null
      ? null
      : positiveIntegerAt(
        record.runtime_control_revision,
        'programCycleStatus.runtime_control_revision',
      ),
    executionControlRevision: positiveIntegerAt(
      record.execution_control_revision,
      'programCycleStatus.execution_control_revision',
    ),
    causalRequestKey: record.causal_request_key === null
      ? null
      : requestKeyAt(record.causal_request_key, 'programCycleStatus.causal_request_key'),
    // Headless's cycle-status route adds the display (1.16.2); the
    // snapshot's cycle status carries the key only.
    causalDisplay: record.causal_display === undefined ? null : nullableStringAt(
      record.causal_display,
      'programCycleStatus.causal_display',
    ),
    currentCommandKind: nullableStringAt(
      record.current_command_kind,
      'programCycleStatus.current_command_kind',
    ),
    runnerCommands: parseRunnerCommands(record.runner_commands, 'programCycleStatus.runner_commands'),
    failure: record.failure === null
      ? null
      : jsonRecordAt(record.failure, 'programCycleStatus.failure'),
    failureReleases: boundedArrayAt(
      record.failure_releases,
      'programCycleStatus.failure_releases',
      MAXIMUM_FAILURE_RELEASES,
    ).map((value, index) => parseFailureRelease(
      value,
      `programCycleStatus.failure_releases[${index}]`,
    )),
    ...(record.run_end === undefined ? {} : {
      runEnd: record.run_end === null
        ? null : parseProgramRunEnd(record.run_end, 'programCycleStatus.run_end'),
    }),
    resetPhase: nullableStringAt(
      record.reset_phase,
      'programCycleStatus.reset_phase',
    ),
    resetOptions: record.reset_options === null
      ? null
      : (() => {
        const path = 'programCycleStatus.reset_options';
        const options = objectAt(record.reset_options, path);
        exactKeysAt(options, ['reload_initial_scene', 'reset_robot_position', 'reset_stored_values'], path);
        return {
          reloadInitialScene: booleanAt(options.reload_initial_scene, `${path}.reload_initial_scene`),
          resetRobotPosition: booleanAt(options.reset_robot_position, `${path}.reset_robot_position`),
          resetStoredValues: booleanAt(options.reset_stored_values, `${path}.reset_stored_values`),
        };
      })(),
    resetRobotPosition: (() => {
      const path = 'programCycleStatus.reset_robot_position';
      const capability = objectAt(record.reset_robot_position, path);
      exactKeysAt(capability, ['available', 'reason'], path);
      const available = booleanAt(capability.available, `${path}.available`);
      const reason = capability.reason === null
        ? null : nonEmptyStringAt(capability.reason, `${path}.reason`);
      if (available !== (reason === null)) {
        return fail(path, 'available with no reason, or unavailable with a reason');
      }
      return { available, reason };
    })(),
    allowedCommands: arrayAt(
      record.allowed_commands,
      'programCycleStatus.allowed_commands',
    ).map((value, index) => {
      const path = `programCycleStatus.allowed_commands[${index}]`;
      const command = objectAt(value, path);
      exactKeysAt(command, [
        'command_kind', 'semantic_target', 'allowed', 'disabled_reason',
      ], path);
      return {
        commandKind: stringAt(command.command_kind, `${path}.command_kind`),
        semanticTarget: jsonRecordAt(command.semantic_target, `${path}.semantic_target`),
        allowed: booleanAt(command.allowed, `${path}.allowed`),
        disabledReason: nullableStringAt(
          command.disabled_reason,
          `${path}.disabled_reason`,
        ),
      };
    }),
    run: record.run === null ? null : parseProgramRunStatus(record.run),
    runtimeControls: record.runtime_controls === null
      ? null
      : parseProgramRuntimeControlProjection(record.runtime_controls),
  };
  if (parsed.resetOptions !== null && (
    parsed.state !== 'resetting'
    || parsed.currentCommandKind !== 'program_reset'
  )) {
    return fail('programCycleStatus.reset_options', 'an accepted Reset intent');
  }
  if (parsed.state === 'resetting' && parsed.resetOptions === null) {
    return fail('programCycleStatus.reset_options', 'the accepted Reset selectors');
  }
  if (parsed.resetOptions !== null) {
    if (
      (parsed.resetPhase === 'restoring_scene' && !parsed.resetOptions.reloadInitialScene)
      || (parsed.resetPhase === 'restoring_position' && !parsed.resetOptions.resetRobotPosition)
    ) {
      return fail('programCycleStatus.reset_phase', 'a phase selected by the accepted Reset');
    }
    if (parsed.programRunId === null && (
      parsed.cycleClaimGeneration !== null
      || parsed.terminalOrSettlementReference !== null
      || !['restoring_scene', 'restoring_position', 'releasing'].includes(parsed.resetPhase ?? '')
      || !(parsed.resetOptions.reloadInitialScene || parsed.resetOptions.resetRobotPosition)
    )) {
      return fail('programCycleStatus.reset_options', 'a selected no-run Reset with no claim or terminal reference');
    }
  }
  if (parsed.run === null) {
    if (parsed.runRevision !== null || parsed.nodeStatusRevision !== null) {
      return fail('programCycleStatus.run', 'the advertised run revisions');
    }
  } else if (
    parsed.run.capture.programRunId !== parsed.programRunId
    || parsed.run.runRevision !== parsed.runRevision
    || parsed.run.nodeStatusRevision !== parsed.nodeStatusRevision
  ) {
    return fail('programCycleStatus.run', 'the exact advertised run projection');
  }
  if (parsed.runtimeControls === null) {
    if (parsed.runtimeControlRevision !== null) {
      return fail(
        'programCycleStatus.runtimeControls',
        'the advertised runtime-control revision',
      );
    }
  } else if (
    parsed.run === null
    || parsed.runtimeControls.programRunId !== parsed.programRunId
    || parsed.runtimeControls.runRevision !== parsed.runRevision
    || parsed.runtimeControls.runtimeControls.runtimeControlRevision
      !== parsed.runtimeControlRevision
  ) {
    return fail(
      'programCycleStatus.runtimeControls',
      'the exact advertised runtime-control projection',
    );
  }
  return parsed;
}

function runtimeScalePairIdentity(componentRoleId: string, targetRoleId: string): string {
  return JSON.stringify([componentRoleId, targetRoleId]);
}

const PROGRAM_RUN_STATES = new Set<ProgramRunStateName>([
  'running',
  'intervention_required',
  'halting',
  'halted',
  'stopping',
  'stopped',
  'succeeded',
  'failed',
]);

const FAILURE_DETAIL_MAX_ENTRIES = 16;
const FAILURE_DETAIL_MAX_CANONICAL_BYTES = 2048;
const FAILURE_TEXT_MAX_BYTES = 256;

function utf8Length(text: string): number {
  return new TextEncoder().encode(text).length;
}

const FAILURE_MESSAGE_MAX_BYTES = 4096;

function failureMessageAt(value: unknown, path: string): string {
  const message = stringAt(value, path);
  if (utf8Length(message) > FAILURE_MESSAGE_MAX_BYTES) {
    return fail(path, `a failure message of at most ${FAILURE_MESSAGE_MAX_BYTES} bytes`);
  }
  return message;
}

function failureIdentityAt(value: unknown, path: string): string | null {
  if (value === null) return null;
  const text = stringAt(value, path);
  if (text.length === 0 || utf8Length(text) > FAILURE_TEXT_MAX_BYTES) {
    return fail(path, `a nonempty identity of at most ${FAILURE_TEXT_MAX_BYTES} bytes`);
  }
  return text;
}

function failureOriginAt(value: unknown, path: string): FailureOrigin | null {
  if (value === null) return null;
  const record = objectAt(value, path);
  exactKeysAt(record, ['kind', 'node_instance_id', 'owner_api'], path);
  const kind = stringAt(record.kind, `${path}.kind`);
  const nodeInstanceId = failureIdentityAt(
    record.node_instance_id,
    `${path}.node_instance_id`,
  );
  const ownerApi = failureIdentityAt(record.owner_api, `${path}.owner_api`);
  if (
    !(kind === 'program_node' && nodeInstanceId !== null && ownerApi === null)
    && !(kind === 'owner' && nodeInstanceId !== null)
    && !(kind === 'program_runner' && ownerApi === null)
  ) {
    return fail(
      path,
      'a program_node (node, no owner API), owner (node) or program_runner (no owner API) origin',
    );
  }
  return { kind: kind as FailureOrigin['kind'], nodeInstanceId, ownerApi };
}

/**
 * The ErrorDTO (`{code, message, details}`) a refused Composer API request
 * returned in its `detail`, or null when the body carries none. The request
 * itself is the origin. Details are the code's own key/value payload; only
 * their scalar values are carried, nested values stay in the raw payload.
 */
export function parseApiErrorDto(payload: unknown): StructuredError | null {
  if (payload === null || typeof payload !== 'object' || Array.isArray(payload)) {
    return null;
  }
  const candidate = (payload as JsonObject).detail;
  if (
    candidate === null
    || typeof candidate !== 'object'
    || Array.isArray(candidate)
    || typeof (candidate as JsonObject).code !== 'string'
    || (candidate as JsonObject).code === ''
  ) {
    return null;
  }
  const dto = candidate as JsonObject & { code: string };
  const rawDetails = dto.details;
  let details: FailureDetails | null = null;
  if (rawDetails !== null && typeof rawDetails === 'object' && !Array.isArray(rawDetails)) {
    details = Object.fromEntries(Object.entries(rawDetails as JsonObject)
      .filter((entry): entry is [string, string | number | boolean | null] => {
        const item = entry[1];
        return item === null || typeof item === 'string' || typeof item === 'boolean'
          || (typeof item === 'number' && Number.isFinite(item));
      }));
  }
  const cause = dto.cause;
  const historyReference = errorReferenceText(dto.reference as ErrorReference | undefined)
    ?? (cause !== null && typeof cause === 'object' && !Array.isArray(cause)
      ? errorReferenceText((cause as JsonObject).reference as ErrorReference | undefined) : null);
  return {
    code: dto.code,
    message: typeof dto.message === 'string' ? dto.message : '',
    details,
    origin: null,
    ...(typeof dto.producer === 'string' && dto.producer !== '' ? { producer: dto.producer } : {}),
    ...(historyReference === null ? {} : { historyReference }),
    ...causeOf(cause),
  };
}

function causeOf(value: unknown): { cause?: { code: string } } {
  if (value === null || typeof value !== 'object' || Array.isArray(value)) return {};
  const code = (value as JsonObject).code;
  return typeof code === 'string' && code !== '' ? { cause: { code } } : {};
}

/** Known Run outcomes retain the closed ErrorDTO carrier and native flat facts. */
export function parseKnownProgramRunOutcome(payload: unknown, status: number): StructuredError {
  const path = 'programRunOutcome';
  const envelope = objectAt(payload, path);
  exactKeysAt(envelope, ['detail'], path);
  const dto = objectAt(envelope.detail, `${path}.detail`);
  allowedKeysAt(dto, ['code', 'message', 'details'], ['request_key', 'producer'], `${path}.detail`);
  const code = stringAt(dto.code, `${path}.code`);
  if (code !== 'program_run_started_then_failed' || status !== 422) {
    return fail(path, 'a known Run outcome and its matching HTTP status');
  }
  if (dto.request_key !== undefined) requestKeyAt(dto.request_key, `${path}.request_key`);
  const details = objectAt(dto.details, `${path}.details`);
  const keys = Object.keys(details);
  if (keys.length > FAILURE_DETAIL_MAX_ENTRIES) {
    return fail(path, `at most ${FAILURE_DETAIL_MAX_ENTRIES} outcome details`);
  }
  const parsed: FailureDetails = {};
  for (const key of keys) {
    const value = details[key];
    if (utf8Length(key) > 64 || key.length === 0
      || !(value === null || typeof value === 'boolean'
        || (typeof value === 'number' && Number.isFinite(value)
          && (!Number.isInteger(value) || Number.isSafeInteger(value)))
        || (typeof value === 'string'
          && utf8Length(value) <= (key === 'cause_message' ? FAILURE_MESSAGE_MAX_BYTES : FAILURE_TEXT_MAX_BYTES)))) {
      return fail(`${path}.details.${key}`, 'a bounded flat ErrorDTO detail');
    }
    parsed[key] = value as string | number | boolean | null;
  }
  positiveIntegerAt(details.program_run_id, `${path}.program_run_id`);
  if (details.needs_reset !== true) {
    return fail(path, 'the actual run identity and needs_reset:true');
  }
  positiveIntegerAt(details.claim_generation, `${path}.claim_generation`);
  if (details.no_effect !== undefined) return fail(path, 'no preclaim effect assertion');
  if (details.stopped_by_operator !== undefined) {
    return fail(path, 'no Stop discriminant');
  }
  const cause = failureIdentityAt(details.cause_code, `${path}.cause_code`);
  if (cause === null) return fail(path, 'the named owner cause');
  const causeMessage = failureMessageAt(details.cause_message, `${path}.cause_message`);
  if (causeMessage.length === 0) return fail(path, 'the owner cause message');
  const message = failureMessageAt(dto.message, `${path}.message`);
  if (message.length === 0) return fail(path, 'the owner outcome message');
  return { code, message, details: parsed, origin: null };
}

function programOperationFailuresAt(value: unknown, path: string): ProgramRunStatus['operationFailures'] {
  // Match the owner/Headless provenance contract, including UTF-8 byte bounds.
  const textAt = (value: unknown, path: string, maximumBytes: number, empty = false): string => {
    const text = stringAt(value, path);
    if ((!empty && text.length === 0) || utf8Length(text) > maximumBytes
      || text.normalize('NFC') !== text) {
      return fail(path, `NFC text within ${maximumBytes} UTF-8 bytes${empty ? '' : ', nonempty'}`);
    }
    return text;
  };
  const before = (left: string, right: string): boolean => {
    // The producer sorts Unicode code points (Python), not UTF-16 code units.
    const a = Array.from(left); const b = Array.from(right);
    for (let index = 0; index < Math.min(a.length, b.length); index += 1) {
      const difference = a[index].codePointAt(0)! - b[index].codePointAt(0)!;
      if (difference !== 0) return difference < 0;
    }
    return a.length < b.length;
  };
  return boundedArrayAt(value, path, 4096).map((value, index) => {
    const key = `${path}[${index}]`;
    const row = objectAt(value, key);
    exactKeysAt(row, ['node_instance_id', 'node_attempt_id', 'operator_facing_run_revision',
      'operation', 'resource_ids', 'failure', 'recovery_class', 'terminal_facts'], key);
    const operation = objectAt(row.operation, `${key}.operation`);
    exactKeysAt(operation, ['operation_id', 'operation_revision'], `${key}.operation`);
    const resourceIds = boundedArrayAt(row.resource_ids, `${key}.resource_ids`, 4096)
      .map((value, index) => textAt(value, `${key}.resource_ids[${index}]`, 1024));
    if (resourceIds.length === 0 || resourceIds.some((value, index) => index > 0 && !before(resourceIds[index - 1], value))) {
      return fail(`${key}.resource_ids`, 'nonempty sorted unique resource IDs');
    }
    const terminalFacts = boundedArrayAt(row.terminal_facts, `${key}.terminal_facts`, 4096)
      .map((value, index) => {
        const factPath = `${key}.terminal_facts[${index}]`;
        const fact = objectAt(value, factPath);
        exactKeysAt(fact, ['kind', 'effect'], factPath);
        return { kind: textAt(fact.kind, `${factPath}.kind`, 128),
          effect: textAt(fact.effect, `${factPath}.effect`, 128) };
      });
    return {
      nodeInstanceId: textAt(row.node_instance_id, `${key}.node_instance_id`, 128),
      nodeAttemptId: positiveIntegerAt(row.node_attempt_id, `${key}.node_attempt_id`),
      operatorFacingRunRevision: positiveIntegerAt(row.operator_facing_run_revision, `${key}.operator_facing_run_revision`),
      operation: { operationId: positiveIntegerAt(operation.operation_id, `${key}.operation.operation_id`),
        operationRevision: positiveIntegerAt(operation.operation_revision, `${key}.operation.operation_revision`) },
      resourceIds,
      failure: parseTypedError(row.failure, `${key}.failure`),
      recoveryClass: textAt(row.recovery_class, `${key}.recovery_class`, 128),
      terminalFacts,
    };
  });
}

export function parseProgramRunStatus(value: unknown): ProgramRunStatus {
  const path = 'programRun';
  const record = objectAt(value, path);
  allowedKeysAt(
    record,
    [
      'active_operation_count',
      'operation_failures',
      'capture',
      'error',
      'halt',
      'look_ahead',
      'motion_marks',
      'node_status_revision',
      'node_running_since_utc_ns',
      'node_statuses',
      'node_io_write_details',
      'node_wait_values',
      'origin',
      'owner_id',
      'reason_code',
      'run_revision',
      'schema_version',
      'state',
      'tree_status',
      'values_revision',
    ],
    // Why the run ended, once it has.
    ['run_end'],
    path,
  );
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.program_run_status.v11') {
    return fail(`${path}.schema_version`, 'manyforge.program_run_status.v11');
  }
  const state = stringAt(record.state, `${path}.state`) as ProgramRunStateName;
  if (!PROGRAM_RUN_STATES.has(state)) {
    return fail(`${path}.state`, 'a supported Program-run state');
  }
  const capture = objectAt(record.capture, `${path}.capture`);
  exactKeysAt(
    capture,
    [
      'applied_record_digest',
      'graph_revision',
      'node_environment_digest',
      'node_policies',
      'node_policy_digest',
      'owner_identities',
      'program_binding_id',
      'program_revision',
      'program_run_id',
      'retained_bundle_id',
      'source_document_digest',
      'scenario_id',
      'schema_version',
    ],
    `${path}.capture`,
  );
  if (capture.schema_version !== 'manyforge.program_run_capture.v3') {
    return fail(`${path}.capture.schema_version`, 'manyforge.program_run_capture.v3');
  }
  const ownerIdentities = boundedArrayAt(
    capture.owner_identities,
    `${path}.capture.owner_identities`,
    4096,
  ).map((value, index) => {
    const ownerPath = `${path}.capture.owner_identities[${index}]`;
    const owner = objectAt(value, ownerPath);
    exactKeysAt(owner, ['application_start_id', 'role'], ownerPath);
    return {
      role: stringAt(owner.role, `${ownerPath}.role`),
      applicationStartId: stringAt(
        owner.application_start_id,
        `${ownerPath}.application_start_id`,
      ),
    };
  });
  const nodePolicies = boundedArrayAt(
    capture.node_policies,
    `${path}.capture.node_policies`,
    100_000,
  ).map((value, index) => jsonValueAt(
    value,
    `${path}.capture.node_policies[${index}]`,
  ));
  const ownerRoles = ownerIdentities.map((owner) => owner.role);
  if (
    !ownerRoles.includes('program_runner')
    || ownerRoles.some((role, index) => index > 0 && role <= ownerRoles[index - 1])
  ) {
    return fail(
      `${path}.capture.owner_identities`,
      'strictly role-sorted unique owner identities including program_runner',
    );
  }
  const treeStatus = stringAt(record.tree_status, `${path}.tree_status`);
  if (!['invalid', 'running', 'success', 'failure'].includes(treeStatus)) {
    return fail(`${path}.tree_status`, 'a supported tree status');
  }
  const rawNodeStatuses = objectAt(record.node_statuses, `${path}.node_statuses`);
  const nodeStatusEntries = Object.entries(rawNodeStatuses);
  if (nodeStatusEntries.length > 100_000) {
    return fail(`${path}.node_statuses`, 'at most 100000 authored-node statuses');
  }
  const nodeStatuses: ProgramRunStatus['nodeStatuses'] = {};
  for (const [instanceId, rawStatus] of nodeStatusEntries) {
    const status = stringAt(rawStatus, `${path}.node_statuses.${instanceId}`);
    if (
      instanceId.length === 0
      || instanceId.length > 512
      || !['idle', 'running', 'stopping', 'held', 'success', 'failure', 'interrupted', 'suspended'].includes(status)
    ) {
      return fail(
        `${path}.node_statuses.${instanceId}`,
        'one bounded authored-node ID and supported presentation status',
      );
    }
    nodeStatuses[instanceId] = status as ProgramRunStatus['nodeStatuses'][string];
  }
  const detailsPath = `${path}.node_io_write_details`;
  const details = Object.entries(objectAt(record.node_io_write_details, detailsPath));
  if (details.length > nodeStatusEntries.length) return fail(detailsPath, 'at most one entry per node');
  const nodeIoWriteDetails = Object.fromEntries(details.map(([id, value]) => {
    const rowPath = `${detailsPath}.${id}`;
    if (nodeStatuses[id] !== 'success') return fail(rowPath, 'a successful node');
    return [id, parseIoOutputWriteDetails(value, rowPath)];
  }));
  const ownerId = stringAt(record.owner_id, `${path}.owner_id`);
  const activeOperationCount = record.active_operation_count === null
    ? null
    : integerAt(record.active_operation_count, `${path}.active_operation_count`);
  if (
    activeOperationCount !== null
    && (activeOperationCount < 0 || activeOperationCount > 4096)
  ) {
    return fail(`${path}.active_operation_count`, 'an integer from 0 through 4096');
  }
  const reasonCode = nullableStringAt(record.reason_code, `${path}.reason_code`);
  const error = record.error === null ? null : parseTypedError(record.error, `${path}.error`);
  if (error !== null && reasonCode !== null) {
    return fail(`${path}.reason_code`, 'null when the run has an error');
  }
  const origin = failureOriginAt(record.origin, `${path}.origin`);
  if (reasonCode === null && error === null && origin !== null) {
    return fail(`${path}.origin`, 'null when the run names no reason');
  }
  // The Stop that froze the run, exactly while it is halting or halted.
  let halt: ProgramRunStatus['halt'] = null;
  if (record.halt !== null) {
    const haltRecord = objectAt(record.halt, `${path}.halt`);
    exactKeysAt(haltRecord, ['kind', 'source_label'], `${path}.halt`);
    halt = {
      kind: nonEmptyStringAt(haltRecord.kind, `${path}.halt.kind`),
      sourceLabel: nullableStringAt(haltRecord.source_label, `${path}.halt.source_label`),
    };
  }
  return {
    schemaVersion,
    ownerId,
    runRevision: positiveIntegerAt(record.run_revision, `${path}.run_revision`),
    state,
    capture: {
      programRunId: positiveIntegerAt(capture.program_run_id, `${path}.capture.program_run_id`),
      appliedRecordDigest: digestAt(
        capture.applied_record_digest,
        `${path}.capture.applied_record_digest`,
      ),
      scenarioId: stringAt(capture.scenario_id, `${path}.capture.scenario_id`),
      sourceDocumentDigest: digestAt(
        capture.source_document_digest,
        `${path}.capture.source_document_digest`,
      ),
      programRevision: digestAt(
        capture.program_revision,
        `${path}.capture.program_revision`,
      ),
      programBindingId: digestAt(
        capture.program_binding_id,
        `${path}.capture.program_binding_id`,
      ),
      retainedBundleId: digestAt(
        capture.retained_bundle_id,
        `${path}.capture.retained_bundle_id`,
      ),
      graphRevision: digestAt(
        capture.graph_revision,
        `${path}.capture.graph_revision`,
      ),
      nodeEnvironmentDigest: digestAt(
        capture.node_environment_digest,
        `${path}.capture.node_environment_digest`,
      ),
      nodePolicies,
      nodePolicyDigest: digestAt(
        capture.node_policy_digest,
        `${path}.capture.node_policy_digest`,
      ),
      ownerIdentities,
    },
    treeStatus: treeStatus as ProgramRunStatus['treeStatus'],
    nodeStatusRevision: positiveIntegerAt(
      record.node_status_revision,
      `${path}.node_status_revision`,
    ),
    nodeStatuses,
    nodeIoWriteDetails,
    valuesRevision: integerAt(record.values_revision, `${path}.values_revision`),
    activeOperationCount,
    operationFailures: programOperationFailuresAt(record.operation_failures, `${path}.operation_failures`),
    error,
    reasonCode,
    origin,
    runEnd: record.run_end === undefined || record.run_end === null
      ? null : parseProgramRunEnd(record.run_end, `${path}.run_end`),
    halt,
    nodeRunningSinceUtcNs: nodeRunningSinceAt(record.node_running_since_utc_ns, `${path}.node_running_since_utc_ns`),
    nodeWaitValues: nodeWaitValuesAt(record.node_wait_values, `${path}.node_wait_values`),
    lookAhead: lookAheadAt(record.look_ahead, `${path}.look_ahead`),
    motionMarks: motionMarksAt(record.motion_marks, `${path}.motion_marks`),
  };
}

const LOOK_AHEAD_STOP_CODES = new Set<ProgramLookAheadStopCode>([
  'blocking_node', 'later_motion_depends', 'parallel_boundary',
  'reaction_scope', 'window_full', 'end_of_branch',
]);

const BLEND_REASON_CODES = new Set<ProgramBlendReasonCode>([
  'look_ahead_stopped', 'tree_not_there_yet', 'not_prepared_in_time',
  'joined_path_in_collision', 'value_changed_too_late', 'speed_changed_before_commit',
  'joined_path_unavailable', 'controller_rejected',
  'scene_changed_before_send', 'collision_monitoring_changed_before_send',
  'send_window_missed', 'controller_state_unconfirmed',
  'motion_changed_before_send', 'send_refused', 'preparation_not_started',
  'goal_moved_before_send', 'preparation_failed',
]);

const NODE_TIMINGS = new Set<ProgramNodeTiming>([
  'stop_here', 'blocking', 'in_flow', 'decide_ahead', 'confirm_at_blend',
]);

/** Where each robot's look-ahead stops per branch; bounded by the window (at most 5 per robot and branch). */
function lookAheadAt(value: unknown, path: string): ProgramLookAheadEntry[] {
  return boundedArrayAt(value, path, 4096).map((item, index) => {
    const rowPath = `${path}[${index}]`;
    const row = objectAt(item, rowPath);
    exactKeysAt(row, ['robot', 'branch', 'stops_at', 'reason'], rowPath);
    const robot = objectAt(row.robot, `${rowPath}.robot`);
    exactKeysAt(robot, ['component_id', 'command_target_id'], `${rowPath}.robot`);
    const reason = objectAt(row.reason, `${rowPath}.reason`);
    exactKeysAt(reason, ['code', 'node_kind', 'other_timings', 'depends_on'], `${rowPath}.reason`);
    const code = stringAt(reason.code, `${rowPath}.reason.code`) as ProgramLookAheadStopCode;
    if (!LOOK_AHEAD_STOP_CODES.has(code)) {
      return fail(`${rowPath}.reason.code`, 'a supported look-ahead stop reason');
    }
    const otherTimings = reason.other_timings === null
      ? null
      : boundedArrayAt(reason.other_timings, `${rowPath}.reason.other_timings`, 5).map((timing, at) => {
        const text = stringAt(timing, `${rowPath}.reason.other_timings[${at}]`) as ProgramNodeTiming;
        if (!NODE_TIMINGS.has(text)) {
          return fail(`${rowPath}.reason.other_timings[${at}]`, 'a node timing');
        }
        return text;
      });
    const dependsOn = nullableStringAt(
      reason.depends_on,
      `${rowPath}.reason.depends_on`,
    ) as ProgramLookAheadEntry['reason']['dependsOn'];
    if (dependsOn !== null && dependsOn !== 'tool_or_scene'
      && dependsOn !== 'end_position' && dependsOn !== 'value') {
      return fail(`${rowPath}.reason.depends_on`, 'tool_or_scene, end_position, value or null');
    }
    return {
      robot: {
        componentId: nonEmptyStringAt(robot.component_id, `${rowPath}.robot.component_id`),
        commandTargetId: nonEmptyStringAt(robot.command_target_id, `${rowPath}.robot.command_target_id`),
      },
      branch: nonEmptyStringAt(row.branch, `${rowPath}.branch`),
      stopsAt: nonEmptyStringAt(row.stops_at, `${rowPath}.stops_at`),
      reason: {
        code,
        nodeKind: nullableStringAt(reason.node_kind, `${rowPath}.reason.node_kind`),
        otherTimings,
        dependsOn,
      },
    };
  });
}

function blendReasonAt(value: unknown, path: string): ProgramBlendReason {
  const record = objectAt(value, path);
  exactKeysAt(record, ['code', 'node_instance_id'], path);
  const code = stringAt(record.code, `${path}.code`) as ProgramBlendReasonCode;
  if (!BLEND_REASON_CODES.has(code)) return fail(`${path}.code`, 'a supported blend reason');
  return {
    code,
    nodeInstanceId: nullableStringAt(record.node_instance_id, `${path}.node_instance_id`),
  };
}

function blendResultAt(value: unknown, path: string): ProgramBlendResult {
  const record = objectAt(value, path);
  exactKeysAt(record, ['joined', 'reason', 'prepared', 'misses', 'error_reason', 'error'], path);
  const joined = booleanAt(record.joined, `${path}.joined`);
  const prepared = booleanAt(record.prepared, `${path}.prepared`);
  const misses = integerAt(record.misses, `${path}.misses`);
  const errorReason = nullableStringAt(record.error_reason, `${path}.error_reason`);
  const error = record.error === null ? null : parseTypedError(record.error, `${path}.error`);
  if (misses < 0) return fail(`${path}.misses`, 'a non-negative count');
  if (joined) {
    if (record.reason !== null) return fail(`${path}.reason`, 'null when the blend joined');
    if (errorReason !== null) return fail(`${path}.error_reason`, 'null when the blend joined');
    if (error !== null) return fail(`${path}.error`, 'null when the blend joined');
    return { joined, reason: null, prepared, misses, errorReason: null, error: null };
  }
  if (misses < 1) return fail(`${path}.misses`, 'at least 1 when the blend did not join');
  return { joined, reason: blendReasonAt(record.reason, `${path}.reason`), prepared, misses, errorReason, error };
}

/** Motion marks by node instance. */
function motionMarksAt(value: unknown, path: string): Record<string, ProgramMotionMark> {
  const entries = Object.entries(objectAt(value, path));
  if (entries.length > 100_000) return fail(path, 'at most 100000 motion marks');
  return Object.fromEntries(entries.map(([id, item]) => {
    const rowPath = `${path}.${id}`;
    const row = objectAt(item, rowPath);
    exactKeysAt(row, ['prepared', 'blend', 'last_blend'], rowPath);
    const prepared = booleanAt(row.prepared, `${rowPath}.prepared`);
    let blend: ProgramMotionMark['blend'] = null;
    if (row.blend !== null) {
      const blendRecord = objectAt(row.blend, `${rowPath}.blend`);
      exactKeysAt(blendRecord, ['status', 'reason'], `${rowPath}.blend`);
      const status = stringAt(blendRecord.status, `${rowPath}.blend.status`);
      const reasonPath = `${rowPath}.blend.reason`;
      if (status === 'ready') {
        if (blendRecord.reason !== null) return fail(reasonPath, 'null when the blend is ready');
        blend = { status, reason: null };
      } else if (status === 'will_stop_exactly') {
        blend = { status, reason: blendReasonAt(blendRecord.reason, reasonPath) };
      } else {
        return fail(`${rowPath}.blend.status`, 'ready or will_stop_exactly');
      }
    }
    const lastBlend = row.last_blend === null ? null : blendResultAt(row.last_blend, `${rowPath}.last_blend`);
    if (!prepared && blend === null && lastBlend === null) {
      return fail(rowPath, 'a prepared motion or a blend indication');
    }
    const mark: ProgramMotionMark = { prepared, blend, lastBlend };
    return [id, mark];
  }));
}

/** When each running node started (UTC nanoseconds), at most 64 nodes. */
function nodeRunningSinceAt(value: unknown, path: string): Record<string, string> {
  const entries = Object.entries(objectAt(value, path));
  if (entries.length > 64) return fail(path, 'at most 64 running nodes');
  return Object.fromEntries(entries.map(([id, since]) => [id, int64NumberOrTextAt(since, `${path}.${id}`)]));
}

/** The waited value of running wait nodes, at most 32 nodes. */
function nodeWaitValuesAt(value: unknown, path: string): Record<string, ProgramNodeWaitValue> {
  const entries = Object.entries(objectAt(value, path));
  if (entries.length > 32) return fail(path, 'at most 32 wait nodes');
  return Object.fromEntries(entries.map(([id, item]) => {
    const rowPath = `${path}.${id}`;
    const row = objectAt(item, rowPath);
    const kind = stringAt(row.kind, `${rowPath}.kind`);
    if (kind === 'data_exchange') {
      exactKeysAt(row, ['kind', 'component_id', 'operation', 'observed_at_utc_ns'], rowPath);
      return [id, {
        kind,
        componentId: stringAt(row.component_id, `${rowPath}.component_id`),
        operation: stringAt(row.operation, `${rowPath}.operation`),
        observedAtUtcNs: int64NumberOrTextAt(row.observed_at_utc_ns, `${rowPath}.observed_at_utc_ns`),
      }];
    }
    if (kind !== 'key' && kind !== 'gripper') return fail(`${rowPath}.kind`, 'key, gripper or data_exchange');
    const text = (key: string) => (row[key] === undefined ? undefined : stringAt(row[key], `${rowPath}.${key}`));
    const scalar = row.value;
    if (!(scalar === undefined || scalar === null || typeof scalar === 'string' || typeof scalar === 'boolean'
      || (typeof scalar === 'number' && Number.isFinite(scalar)))) {
      return fail(`${rowPath}.value`, 'a JSON scalar');
    }
    const key = text('key');
    const componentId = text('component_id');
    const state = text('state');
    const parsed: ProgramNodeWaitValue = {
      kind,
      ...(key === undefined ? {} : { key }),
      ...(scalar === undefined ? {} : { value: scalar }),
      ...(componentId === undefined ? {} : { componentId }),
      ...(state === undefined ? {} : { state }),
      ...(row.observed_at_utc_ns === undefined ? {} : {
        observedAtUtcNs: int64NumberOrTextAt(row.observed_at_utc_ns, `${rowPath}.observed_at_utc_ns`),
      }),
    };
    return [id, parsed];
  }));
}

const RECOVERY_ACTION_IDS = new Set<CycleRecoveryActionId>([
  'retry_motion_from_current_state',
  'acknowledge_and_continue',
  'retry_after_scene_repair',
  'replan_from_stopped_state',
  'retry_runtime_step',
  'continue_with_failure',
  'reset_cycle',
]);

/** The engine's bound of kept failure-hold releases (OD-457). */
const MAXIMUM_FAILURE_RELEASES = 8;

function parseFailureRelease(value: unknown, path: string): ProgramFailureRelease {
  const release = objectAt(value, path);
  exactKeysAt(release, ['program_run_id', 'node_instance_id', 'node_attempt_id', 'request_key'], path);
  const nodeInstanceId = nullableStringAt(release.node_instance_id, `${path}.node_instance_id`);
  const nodeAttemptId = nullablePositiveIntegerAt(release.node_attempt_id, `${path}.node_attempt_id`);
  if ((nodeInstanceId === null) !== (nodeAttemptId === null)) {
    return fail(path, 'a released node with its attempt, or neither');
  }
  return {
    programRunId: positiveIntegerAt(release.program_run_id, `${path}.program_run_id`),
    nodeInstanceId,
    nodeAttemptId,
    requestKey: requestKeyAt(release.request_key, `${path}.request_key`),
  };
}

function nullablePositiveIntegerAt(value: unknown, path: string): number | null {
  return value === null ? null : positiveIntegerAt(value, path);
}

function requestKeyAt(value: unknown, path: string): string {
  return isRequestKey(value) ? value : fail(path, '32 lowercase hex characters');
}

export function isMotionFailedAuditEvent(
  event: RuntimeControlAuditEvent,
): event is MotionFailedAuditEvent {
  return event.kind === 'program_motion_failed';
}

export function parseRejectedPose(value: unknown, path: string): RejectedPose {
  const pose = objectAt(value, path);
  allowedKeysAt(pose, ['component_id', 'joints'], ['candidate_index', 'stage'], path);
  const joints = objectAt(pose.joints, `${path}.joints`);
  exactKeysAt(joints, ['joint_names', 'positions_rad'], `${path}.joints`);
  const jointNames = arrayAt(joints.joint_names, `${path}.joints.joint_names`)
    .map((name, i) => nonEmptyStringAt(name, `${path}.joints.joint_names[${i}]`));
  const positionsRad = arrayAt(joints.positions_rad, `${path}.joints.positions_rad`)
    .map((position, i) => numberAt(position, `${path}.joints.positions_rad[${i}]`));
  if (jointNames.length === 0 || jointNames.length !== positionsRad.length
    || new Set(jointNames).size !== jointNames.length) {
    return fail(`${path}.joints`, 'one position for each distinct joint');
  }
  return {
    componentId: nonEmptyStringAt(pose.component_id, `${path}.component_id`),
    joints: { jointNames, positionsRad },
    ...(pose.candidate_index === undefined ? {}
      : { candidateIndex: integerAt(pose.candidate_index, `${path}.candidate_index`) }),
    ...(pose.stage === undefined ? {} : { stage: nonEmptyStringAt(pose.stage, `${path}.stage`) }),
  };
}

function parseMotionFailedAuditFacts(
  record: JsonObject,
  path: string,
): MotionFailedAuditFacts {
  const retryNumber = nullablePositiveIntegerAt(record.retry_number, `${path}.retry_number`);
  const retryLimit = nullablePositiveIntegerAt(record.retry_limit, `${path}.retry_limit`);
  if (retryNumber === null ? retryLimit !== null : retryLimit === null || retryNumber > retryLimit) {
    return fail(path, 'retry_number from 1 through retry_limit, or both null');
  }
  return {
    nodeInstanceId: nonEmptyStringAt(record.node_instance_id, `${path}.node_instance_id`),
    nodeAttemptId: positiveIntegerAt(record.node_attempt_id, `${path}.node_attempt_id`),
    sceneResourceId: record.scene_resource_id === null
      ? null : nonEmptyStringAt(record.scene_resource_id, `${path}.scene_resource_id`),
    error: parseTypedError(record.error, `${path}.error`),
    retryNumber,
    retryLimit,
    ...(record.rejected_pose === undefined ? {}
      : { rejectedPose: parseRejectedPose(record.rejected_pose, `${path}.rejected_pose`) }),
  };
}

export function isTakeoverFallbackAuditEvent(
  event: RuntimeControlAuditEvent,
): event is TakeoverFallbackAuditEvent {
  return event.kind === 'program_node_takeover_fallback';
}

function parseTakeoverFallbackAuditFacts(
  record: JsonObject,
  path: string,
): TakeoverFallbackAuditFacts {
  const takeoverPath = stringAt(record.path, `${path}.path`);
  if (takeoverPath !== 'spring_back_hold' && takeoverPath !== 'ordinary_containment') {
    return fail(`${path}.path`, 'spring_back_hold or ordinary_containment');
  }
  const code = record.code === null
    ? null
    : nonEmptyStringAt(record.code, `${path}.code`);
  const message = record.message === null
    ? null
    : stringAt(record.message, `${path}.message`);
  if ((code === null) !== (message === null)) {
    return fail(path, 'a Kernel cause with both code and message, or neither');
  }
  const failureStage = record.failure_stage === undefined || record.failure_stage === null
    ? null
    : nonEmptyStringAt(record.failure_stage, `${path}.failure_stage`);
  const preparationMs = numberAt(record.preparation_ms, `${path}.preparation_ms`);
  if (preparationMs < 0) return fail(`${path}.preparation_ms`, 'a non-negative number');
  const budgetMs = numberAt(record.budget_ms, `${path}.budget_ms`);
  if (budgetMs <= 0) return fail(`${path}.budget_ms`, 'a positive number');
  const planningCapMs = numberAt(record.planning_cap_ms, `${path}.planning_cap_ms`);
  if (planningCapMs < 0) return fail(`${path}.planning_cap_ms`, 'a non-negative number');
  return {
    nodeInstanceId: nonEmptyStringAt(record.node_instance_id, `${path}.node_instance_id`),
    incumbentOperationId: positiveIntegerAt(
      record.incumbent_operation_id,
      `${path}.incumbent_operation_id`,
    ),
    path: takeoverPath,
    code,
    message,
    failureStage,
    preparationMs,
    budgetMs,
    planningCapMs,
  };
}

function parseRuntimeControlAuditEvent(
  value: unknown,
  path: string,
): RuntimeControlAuditEvent {
  const record = jsonRecordAt(value, path);
  const eventRevision = positiveIntegerAt(
    record.event_revision,
    `${path}.event_revision`,
  );
  const kind = stringAt(record.kind, `${path}.kind`);
  if (kind === 'program_motion_failed') {
    return {
      eventRevision,
      kind,
      facts: parseMotionFailedAuditFacts(record, path),
    };
  }
  if (kind === 'program_node_takeover_fallback') {
    return {
      eventRevision,
      kind,
      facts: parseTakeoverFallbackAuditFacts(record, path),
    };
  }
  return {
    eventRevision,
    kind,
    facts: Object.fromEntries(
      Object.entries(record).filter(([key]) => (
        key !== 'event_revision' && key !== 'kind'
      )),
    ),
  };
}

export function parseProgramRuntimeControlsSnapshot(
  value: unknown,
  path = 'programRuntimeControls',
): ProgramRuntimeControlsSnapshot {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'schema_version', 'program_run_id', 'runtime_control_revision',
    'recovery_fences', 'retry_counts', 'audit',
  ], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.program_runtime_controls.v4') {
    return fail(`${path}.schema_version`, 'manyforge.program_runtime_controls.v4');
  }
  const programRunId = positiveIntegerAt(record.program_run_id, `${path}.program_run_id`);
  const fences = objectAt(record.recovery_fences, `${path}.recovery_fences`);
  exactKeysAt(fences, [
    'program_generation', 'deployment_generation', 'scene_admission_epoch',
    'pose_source_apply_generation',
  ], `${path}.recovery_fences`);
  // retry_counts stays on the wire (exact key) but has no Composer reader.
  objectAt(record.retry_counts, `${path}.retry_counts`);
  const revision = positiveIntegerAt(
    record.runtime_control_revision,
    `${path}.runtime_control_revision`,
  );
  const audit = boundedArrayAt(record.audit, `${path}.audit`, 256)
    .map((item, index) => parseRuntimeControlAuditEvent(
      item,
      `${path}.audit[${index}]`,
    ));
  if (
    audit.length !== Math.min(revision - 1, 256)
    || audit.some((event, index) => event.eventRevision !== revision - audit.length + index)
  ) {
    return fail(path, 'internally consistent run-scoped controls');
  }
  return {
    schemaVersion,
    programRunId,
    runtimeControlRevision: revision,
    recoveryFences: {
      programGeneration: integerAt(
        fences.program_generation,
        `${path}.recovery_fences.program_generation`,
      ),
      deploymentGeneration: integerAt(
        fences.deployment_generation,
        `${path}.recovery_fences.deployment_generation`,
      ),
      sceneAdmissionEpoch: integerAt(
        fences.scene_admission_epoch,
        `${path}.recovery_fences.scene_admission_epoch`,
      ),
      poseSourceApplyGeneration: integerAt(
        fences.pose_source_apply_generation,
        `${path}.recovery_fences.pose_source_apply_generation`,
      ),
    },
    audit,
  };
}

function parseCycleRecoveryAction(
  value: unknown,
  path: string,
): CycleRecoveryAction {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'action_id', 'requires_confirmation',
    'performs_backend_reset', 'enabled', 'disabled_reason_code',
  ], path);
  const actionId = stringAt(
    record.action_id,
    `${path}.action_id`,
  ) as CycleRecoveryActionId;
  if (!RECOVERY_ACTION_IDS.has(actionId)) {
    return fail(`${path}.action_id`, 'a supported recovery action');
  }
  const enabled = booleanAt(record.enabled, `${path}.enabled`);
  const disabledReasonCode = nullableStringAt(
    record.disabled_reason_code,
    `${path}.disabled_reason_code`,
  );
  if ((enabled && disabledReasonCode !== null) || (!enabled && disabledReasonCode === null)) {
    return fail(path, 'an enabled action or an explicit disabled reason');
  }
  return {
    actionId,
    requiresConfirmation: booleanAt(
      record.requires_confirmation,
      `${path}.requires_confirmation`,
    ),
    performsBackendReset: booleanAt(
      record.performs_backend_reset,
      `${path}.performs_backend_reset`,
    ),
    enabled,
    disabledReasonCode,
  };
}

function parseCycleRecoveryOffer(
  value: unknown,
  path: string,
): CycleRecoveryOffer {
  const record = objectAt(value, path);
  allowedKeysAt(record, [
    'schema_version', 'offer_id', 'offer_revision', 'generated_at_ns',
    'kernel_assessment_revision', 'control_command_epoch',
    'operation_id', 'operation_revision', 'program_run_id',
    'program_binding_id', 'node_instance_id', 'node_attempt_id',
    'participants', 'graph_revision', 'retained_bundle_id', 'cycle_generation',
    'program_generation', 'deployment_generation', 'scene_admission_epoch',
    'pose_source_apply_generation', 'status',
    'recovery_class', 'actions', 'reason_code',
    'details', 'origin', 'evidence_refs', 'manual_result', 'policy',
    'retries_used',
  ], ['reason'], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.cycle_recovery_offer.v7') {
    return fail(`${path}.schema_version`, 'manyforge.cycle_recovery_offer.v7');
  }
  const policy = objectAt(record.policy, `${path}.policy`);
  allowedKeysAt(policy, ['allow_intervention', 'max_retries'], ['intervention_stop_scope'], `${path}.policy`);
  const interventionStopScope = Object.hasOwn(policy, 'intervention_stop_scope')
    ? stringAt(policy.intervention_stop_scope, `${path}.policy.intervention_stop_scope`)
    : undefined;
  if (interventionStopScope !== undefined && interventionStopScope !== 'own_groups') {
    return fail(`${path}.policy.intervention_stop_scope`, 'own_groups or omission (all)');
  }
  const maxRetries = integerAt(policy.max_retries, `${path}.policy.max_retries`);
  if (maxRetries < 0 || maxRetries > 255) {
    return fail(`${path}.policy.max_retries`, 'an integer in 0..255 (0 is Unlimited)');
  }
  const retriesUsed = integerAt(record.retries_used, `${path}.retries_used`);
  if (retriesUsed < 0) return fail(`${path}.retries_used`, 'a nonnegative count');
  const actions = boundedArrayAt(record.actions, `${path}.actions`, 32)
    .map((item, index) => parseCycleRecoveryAction(
      item,
      `${path}.actions[${index}]`,
    ));
  if (new Set(actions.map((action) => action.actionId)).size !== actions.length) {
    return fail(`${path}.actions`, 'unique recovery action identities');
  }
  const manualResult = objectAt(record.manual_result, `${path}.manual_result`);
  exactKeysAt(
    manualResult,
    ['enabled', 'disabled_reason_code'],
    `${path}.manual_result`,
  );
  const manualResultEnabled = booleanAt(
    manualResult.enabled,
    `${path}.manual_result.enabled`,
  );
  const manualResultDisabledReasonCode = nullableStringAt(
    manualResult.disabled_reason_code,
    `${path}.manual_result.disabled_reason_code`,
  );
  if (
    (manualResultEnabled && manualResultDisabledReasonCode !== null)
    || (!manualResultEnabled && manualResultDisabledReasonCode === null)
  ) {
    return fail(
      `${path}.manual_result`,
      'enabled availability or an explicit disabled reason',
    );
  }
  return {
    schemaVersion,
    offerId: digestAt(record.offer_id, `${path}.offer_id`),
    offerRevision: positiveIntegerAt(record.offer_revision, `${path}.offer_revision`),
    generatedAtNs: monotonicNanosecondsAt(
      record.generated_at_ns,
      `${path}.generated_at_ns`,
    ),
    kernelAssessmentRevision: integerAt(
      record.kernel_assessment_revision,
      `${path}.kernel_assessment_revision`,
    ),
    controlCommandEpoch: integerAt(
      record.control_command_epoch,
      `${path}.control_command_epoch`,
    ),
    operationId: nullablePositiveIntegerAt(record.operation_id, `${path}.operation_id`),
    operationRevision: nullablePositiveIntegerAt(
      record.operation_revision,
      `${path}.operation_revision`,
    ),
    programRunId: positiveIntegerAt(record.program_run_id, `${path}.program_run_id`),
    programBindingId: digestAt(
      record.program_binding_id,
      `${path}.program_binding_id`,
    ),
    nodeInstanceId: stringAt(record.node_instance_id, `${path}.node_instance_id`),
    nodeAttemptId: positiveIntegerAt(record.node_attempt_id, `${path}.node_attempt_id`),
    participants: boundedArrayAt(record.participants, `${path}.participants`, 4096)
      .map((item, index) => jsonValueAt(item, `${path}.participants[${index}]`)),
    graphRevision: digestAt(record.graph_revision, `${path}.graph_revision`),
    retainedBundleId: digestAt(
      record.retained_bundle_id,
      `${path}.retained_bundle_id`,
    ),
    cycleGeneration: positiveIntegerAt(
      record.cycle_generation,
      `${path}.cycle_generation`,
    ),
    programGeneration: integerAt(
      record.program_generation,
      `${path}.program_generation`,
    ),
    deploymentGeneration: integerAt(
      record.deployment_generation,
      `${path}.deployment_generation`,
    ),
    sceneAdmissionEpoch: integerAt(
      record.scene_admission_epoch,
      `${path}.scene_admission_epoch`,
    ),
    poseSourceApplyGeneration: integerAt(
      record.pose_source_apply_generation,
      `${path}.pose_source_apply_generation`,
    ),
    status: stringAt(record.status, `${path}.status`),
    recoveryClass: stringAt(record.recovery_class, `${path}.recovery_class`),
    actions,
    manualResult: {
      enabled: manualResultEnabled,
      disabledReasonCode: manualResultDisabledReasonCode,
    },
    reason: {
      code: stringAt(record.reason_code, `${path}.reason_code`),
      ...(record.reason === undefined ? {} : { reason: nonEmptyStringAt(record.reason, `${path}.reason`) }),
      details: record.details === null ? null : jsonRecordAt(record.details, `${path}.details`),
      origin: failureOriginAt(record.origin, `${path}.origin`),
    },
    evidenceRefs: stringArrayAt(record.evidence_refs, `${path}.evidence_refs`),
    policy: {
      allowIntervention: booleanAt(
        policy.allow_intervention,
        `${path}.policy.allow_intervention`,
      ),
      maxRetries,
      ...(interventionStopScope === undefined ? {} : { interventionStopScope }),
    },
    retriesUsed,
  };
}

function parseExecutionSelectionControls(value: unknown, path: string): ProgramExecutionSelectionControls {
  const record = objectAt(value, path);
  exactKeysAt(record, ['hold_revision', 'motion_held', 'groups'], path);
  const holdRevision = integerAt(record.hold_revision, `${path}.hold_revision`);
  if (holdRevision < 0) return fail(path, 'a nonnegative hold revision');
  const motionHeld = booleanAt(record.motion_held, `${path}.motion_held`);
  let previous = '';
  const groups = boundedArrayAt(record.groups, `${path}.groups`, 4097).map((raw, index) => {
    const key = `${path}.groups[${index}]`;
    const row = objectAt(raw, key);
    allowedKeysAt(row, ['group_id', 'node_count', 'held_node_count', 'state',
      'stop_allowed', 'start_allowed', 'start_unavailable_reason',
      'resume_allowed', 'resume_unavailable_reason',
      'runtime_scale_selector', 'runtime_scale_unavailable_reason',
      'resource_ids', 'stopped_by', 'stopped_by_node_instance_id'],
    ['ordinary_held_node_count'], key);
    const groupId = stringAt(row.group_id, `${key}.group_id`);
    if (!/^[a-z][a-z0-9_.-]{0,127}$/.test(groupId) || groupId === 'inherit' || groupId <= previous) {
      return fail(key, 'canonical unique captured group IDs');
    }
    previous = groupId;
    const nodeCount = positiveIntegerAt(row.node_count, `${key}.node_count`);
    const heldNodeCount = integerAt(row.held_node_count, `${key}.held_node_count`);
    const ordinaryHeldNodeCount = row.ordinary_held_node_count == null ? null
      : integerAt(row.ordinary_held_node_count, `${key}.ordinary_held_node_count`);
    const state = stringAt(row.state, `${key}.state`);
    if (!['ready', 'running', 'held', 'mixed', 'stopping', 'faulted', 'unavailable'].includes(state)) {
      return fail(key, 'an owner selection state');
    }
    const stopAllowed = booleanAt(row.stop_allowed, `${key}.stop_allowed`);
    const startAllowed = booleanAt(row.start_allowed, `${key}.start_allowed`);
    const startUnavailableReason = nullableStringAt(
      row.start_unavailable_reason,
      `${key}.start_unavailable_reason`,
    );
    const resumeAllowed = booleanAt(row.resume_allowed, `${key}.resume_allowed`);
    const resumeUnavailableReason = nullableStringAt(row.resume_unavailable_reason, `${key}.resume_unavailable_reason`);
    const runtimeScaleSelector = row.runtime_scale_selector === null
      ? null
      : runtimeScaleControlSelectorAt(
        row.runtime_scale_selector,
        `${key}.runtime_scale_selector`,
      );
    const runtimeScaleUnavailableReason = nullableStringAt(
      row.runtime_scale_unavailable_reason,
      `${key}.runtime_scale_unavailable_reason`,
    );
    if ((runtimeScaleSelector === null)
      !== (runtimeScaleUnavailableReason !== null)) {
      return fail(
        key,
        'a complete runtime-scale selector or an owner unavailability reason',
      );
    }
    const resourceIds = boundedArrayAt(row.resource_ids, `${key}.resource_ids`, 4096)
      .map((item, resourceIndex) => stringAt(item, `${key}.resource_ids[${resourceIndex}]`));
    if (resourceIds.some((resource, resourceIndex) => (
      resource.length === 0 || (resourceIndex > 0 && resource <= resourceIds[resourceIndex - 1])
    ))) {
      return fail(`${key}.resource_ids`, 'sorted unique resource IDs');
    }
    const stoppedBy = nullableStringAt(row.stopped_by, `${key}.stopped_by`);
    const stoppedByNodeInstanceId = nullableStringAt(
      row.stopped_by_node_instance_id,
      `${key}.stopped_by_node_instance_id`,
    );
    if (stoppedBy !== null && stoppedBy !== 'program') {
      return fail(`${key}.stopped_by`, 'program or null');
    }
    if ((stoppedBy === null) !== (stoppedByNodeInstanceId === null)
      || stoppedByNodeInstanceId === '') {
      return fail(key, 'a Program Stop attribution with its node, or neither');
    }
    if (nodeCount > 100_000 || heldNodeCount < 0 || heldNodeCount > nodeCount
      || (ordinaryHeldNodeCount !== null && (ordinaryHeldNodeCount < 0 || ordinaryHeldNodeCount > heldNodeCount))
      || (state === 'running' && heldNodeCount !== 0)
      || (state === 'held' && heldNodeCount !== nodeCount)
      // Ready and stopped nodes may be mixed even when every node is held.
      || (state === 'mixed' && heldNodeCount === 0)
      // Run and Resume are one release of never-started and stopped work:
      // the owner projects one eligibility for both.
      || startAllowed !== resumeAllowed
      || (startAllowed && !['ready', 'held', 'mixed'].includes(state))
      || startAllowed !== (startUnavailableReason === null)
      || resumeAllowed !== (resumeUnavailableReason === null)) {
      return fail(key, 'coherent bounded selection status and eligibility');
    }
    return { groupId, nodeCount, heldNodeCount,
      ...(row.ordinary_held_node_count === undefined ? {} : { ordinaryHeldNodeCount }),
      state: state as ProgramExecutionSelectionControls['groups'][number]['state'],
      stopAllowed, startAllowed, startUnavailableReason,
      resumeAllowed, resumeUnavailableReason,
      runtimeScaleSelector, runtimeScaleUnavailableReason, resourceIds,
      stoppedBy: stoppedBy as 'program' | null, stoppedByNodeInstanceId };
  });
  if (!groups.some((group) => group.groupId === 'all')) return fail(path, 'the built-in all selection');
  return { holdRevision, motionHeld, groups };
}

function parseProgramRecoveryHold(value: unknown, path: string): ProgramRecoveryHold {
  const record = objectAt(value, path);
  exactKeysAt(record, ['motion_group_ids', 'intervention_stop_scope', 'offer'], path);
  const motionGroupIds = boundedArrayAt(record.motion_group_ids, `${path}.motion_group_ids`, 4097)
    .map((item, index) => nonEmptyStringAt(item, `${path}.motion_group_ids[${index}]`));
  if (motionGroupIds.length === 0 || new Set(motionGroupIds).size !== motionGroupIds.length) {
    return fail(`${path}.motion_group_ids`, 'at least one unique motion group ID');
  }
  const scope = stringAt(record.intervention_stop_scope, `${path}.intervention_stop_scope`);
  if (scope !== 'all' && scope !== 'own_groups') {
    return fail(`${path}.intervention_stop_scope`, 'all or own_groups');
  }
  return {
    motionGroupIds,
    interventionStopScope: scope,
    offer: parseCycleRecoveryOffer(record.offer, `${path}.offer`),
  };
}

const OPERATOR_OPTION_ID = /^[a-z][a-z0-9_.-]*$/;

function parseProgramOperatorQuestionOption(
  value: unknown,
  path: string,
): ProgramOperatorQuestionOption {
  const record = objectAt(value, path);
  exactKeysAt(record, ['option_id', 'label', 'result'], path);
  const optionId = stringAt(record.option_id, `${path}.option_id`);
  if (!OPERATOR_OPTION_ID.test(optionId) || optionId.length > 128) {
    return fail(`${path}.option_id`, 'an option identifier of at most 128 bytes');
  }
  const result = stringAt(record.result, `${path}.result`);
  if (result !== 'success' && result !== 'failure') {
    return fail(`${path}.result`, 'success or failure');
  }
  return {
    optionId,
    label: nonEmptyStringAt(record.label, `${path}.label`),
    result,
  };
}

function parseProgramOperatorQuestion(value: unknown, path: string): ProgramOperatorQuestion {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'schema_version', 'offer_id', 'offer_revision', 'program_run_id',
    'node_instance_id', 'node_attempt_id', 'message', 'severity', 'options',
    'hold_motion_group_ids',
  ], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.program_operator_question.v1') {
    return fail(`${path}.schema_version`, 'manyforge.program_operator_question.v1');
  }
  const severity = stringAt(record.severity, `${path}.severity`);
  if (severity !== 'info' && severity !== 'warning' && severity !== 'fault') {
    return fail(`${path}.severity`, 'info, warning or fault');
  }
  const options = boundedArrayAt(record.options, `${path}.options`, 8)
    .map((item, index) => parseProgramOperatorQuestionOption(item, `${path}.options[${index}]`));
  if (options.length < 2 || new Set(options.map((option) => option.optionId)).size !== options.length) {
    return fail(`${path}.options`, '2 to 8 options with unique identifiers');
  }
  const holdMotionGroupIds = boundedArrayAt(
    record.hold_motion_group_ids,
    `${path}.hold_motion_group_ids`,
    4097,
  ).map((item, index) => nonEmptyStringAt(item, `${path}.hold_motion_group_ids[${index}]`));
  if (new Set(holdMotionGroupIds).size !== holdMotionGroupIds.length) {
    return fail(`${path}.hold_motion_group_ids`, 'unique motion group IDs');
  }
  return {
    schemaVersion,
    offerId: digestAt(record.offer_id, `${path}.offer_id`),
    offerRevision: positiveIntegerAt(record.offer_revision, `${path}.offer_revision`),
    programRunId: positiveIntegerAt(record.program_run_id, `${path}.program_run_id`),
    nodeInstanceId: nonEmptyStringAt(record.node_instance_id, `${path}.node_instance_id`),
    nodeAttemptId: positiveIntegerAt(record.node_attempt_id, `${path}.node_attempt_id`),
    message: nonEmptyStringAt(record.message, `${path}.message`),
    severity,
    options,
    holdMotionGroupIds,
  };
}

export function parseProgramRuntimeControlProjection(
  value: unknown,
): ProgramRuntimeControlProjection {
  const path = 'programRuntimeControlProjection';
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'schema_version', 'owner_id', 'program_run_id',
    'run_revision', 'runtime_controls', 'recovery_offer', 'recovery_offers',
    'operator_questions', 'execution_selections',
  ], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.program_runtime_control_projection.v11') {
    return fail(
      `${path}.schema_version`,
      'manyforge.program_runtime_control_projection.v11',
    );
  }
  const programRunId = positiveIntegerAt(record.program_run_id, `${path}.program_run_id`);
  const runtimeControls = parseProgramRuntimeControlsSnapshot(
    record.runtime_controls,
    `${path}.runtime_controls`,
  );
  const recoveryOffer = record.recovery_offer === null
    ? null
    : parseCycleRecoveryOffer(record.recovery_offer, `${path}.recovery_offer`);
  const recoveryHolds = boundedArrayAt(record.recovery_offers, `${path}.recovery_offers`, 4096)
    .map((item, index) => parseProgramRecoveryHold(item, `${path}.recovery_offers[${index}]`));
  const operatorQuestions = boundedArrayAt(record.operator_questions, `${path}.operator_questions`, 4096)
    .map((item, index) => parseProgramOperatorQuestion(item, `${path}.operator_questions[${index}]`));
  if (
    runtimeControls.programRunId !== programRunId
    || (recoveryOffer !== null && recoveryOffer.programRunId !== programRunId)
    || recoveryHolds.some((hold) => hold.offer.programRunId !== programRunId)
    || operatorQuestions.some((question) => question.programRunId !== programRunId)
  ) {
    return fail(path, 'one exact Program-run identity');
  }
  if (
    new Set(recoveryHolds.map((hold) => hold.offer.offerId)).size !== recoveryHolds.length
    || new Set(recoveryHolds.map((hold) => hold.offer.nodeInstanceId)).size !== recoveryHolds.length
  ) {
    return fail(`${path}.recovery_offers`, 'one offer per held node');
  }
  if (
    new Set(operatorQuestions.map((question) => question.offerId)).size !== operatorQuestions.length
    || new Set(operatorQuestions.map((question) => question.nodeInstanceId)).size
      !== operatorQuestions.length
  ) {
    return fail(`${path}.operator_questions`, 'one question per node');
  }
  return {
    schemaVersion,
    ownerId: stringAt(record.owner_id, `${path}.owner_id`),
    programRunId,
    runRevision: positiveIntegerAt(record.run_revision, `${path}.run_revision`),
    runtimeControls,
    recoveryOffer,
    recoveryHolds,
    operatorQuestions,
    executionSelections: parseExecutionSelectionControls(record.execution_selections, `${path}.execution_selections`),
  };
}

function persistentKeyValueAt(value: unknown, path: string): PersistentKeyValue {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'access', 'has_initial', 'initial', 'key', 'sequence', 'stored', 'type', 'value',
  ], path);
  const access = stringAt(record.access, `${path}.access`);
  if (access !== 'read' && access !== 'write' && access !== 'read_write') {
    return fail(`${path}.access`, 'a supported access mode');
  }
  const hasInitial = booleanAt(record.has_initial, `${path}.has_initial`);
  const initial = jsonValueAt(record.initial, `${path}.initial`);
  if (hasInitial === (initial === null)) {
    return fail(`${path}.initial`, 'a value exactly when has_initial is true');
  }
  const stored = booleanAt(record.stored, `${path}.stored`);
  if (!stored && (record.value !== null || record.sequence !== null)) {
    return fail(path, 'without a value or sequence when nothing is stored');
  }
  return {
    key: stringAt(record.key, `${path}.key`),
    type: stringAt(record.type, `${path}.type`),
    access,
    initial: initial === null ? undefined : initial,
    stored,
    value: jsonValueAt(record.value, `${path}.value`),
    sequence: stored ? positiveIntegerAt(record.sequence, `${path}.sequence`) : null,
  };
}

function persistentKeyValueEditAt(value: unknown, path: string): PersistentKeyValueEdit {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'action', 'application_start_id', 'detail', 'key', 'node_attempt_id', 'node_instance_id',
    'program_run_id', 'project_path', 'reason', 'request_key', 'sequence', 'source_label',
  ], path);
  const action = stringAt(record.action, `${path}.action`);
  if (action !== 'set' && action !== 'reset' && action !== 'clear' && action !== 'dropped') {
    return fail(`${path}.action`, 'set, reset, clear or dropped');
  }
  const reason = nullableStringAt(record.reason, `${path}.reason`);
  if ((reason !== null) !== (action === 'dropped')) {
    return fail(`${path}.reason`, 'a reason exactly for a dropped value');
  }
  return {
    sequence: positiveIntegerAt(record.sequence, `${path}.sequence`),
    key: nullableStringAt(record.key, `${path}.key`),
    action,
    applicationStartId: isApplicationStartId(record.application_start_id)
      ? record.application_start_id
      : fail(`${path}.application_start_id`, '16 lowercase hex characters'),
    requestKey: record.request_key === null
      ? null : requestKeyAt(record.request_key, `${path}.request_key`),
    sourceLabel: stringAt(record.source_label, `${path}.source_label`),
    programRunId: nullablePositiveIntegerAt(record.program_run_id, `${path}.program_run_id`),
    nodeInstanceId: nullableStringAt(record.node_instance_id, `${path}.node_instance_id`),
    nodeAttemptId: nullablePositiveIntegerAt(record.node_attempt_id, `${path}.node_attempt_id`),
    reason,
    detail: nullableStringAt(record.detail, `${path}.detail`),
  };
}

function programRunKeyValueAt(value: unknown, path: string): ProgramRunKeyValue {
  const record = objectAt(value, path);
  const key = nonEmptyStringAt(record.key, `${path}.key`);
  const type = nonEmptyStringAt(record.type, `${path}.type`);
  const valueState = stringAt(record.value_state, `${path}.value_state`);
  if (valueState === 'value') {
    exactKeysAt(record, ['key', 'type', 'value', 'value_state'], path);
    return { key, type, valueState, value: jsonValueAt(record.value, `${path}.value`) };
  }
  if (valueState !== 'no_value' && valueState !== 'omitted') {
    return fail(`${path}.value_state`, 'value, no_value or omitted');
  }
  exactKeysAt(record, ['key', 'type', 'value_state'], path);
  return { key, type, valueState };
}

/** A run's current key values (GET /api/program/runs/{id}/blackboard-values). */
export function parseProgramRunKeyValues(
  value: unknown,
  path = 'programRunKeyValues',
): ProgramRunKeyValues {
  const record = objectAt(value, path);
  // Headless adds the run's start identity and display form (1.5).
  exactKeysAt(record, [
    'application_start_id', 'display', 'keys', 'node_status_revision', 'owner_id',
    'program_run_id', 'run_revision', 'schema_version',
  ], path);
  if (record.schema_version !== 'manyforge.program_runtime_blackboard_values.v1') {
    return fail(`${path}.schema_version`, 'manyforge.program_runtime_blackboard_values.v1');
  }
  if (!isApplicationStartId(record.application_start_id)) {
    return fail(`${path}.application_start_id`, '16 lowercase hex characters');
  }
  nonEmptyStringAt(record.display, `${path}.display`);
  nonEmptyStringAt(record.owner_id, `${path}.owner_id`);
  return {
    programRunId: positiveIntegerAt(record.program_run_id, `${path}.program_run_id`),
    runRevision: positiveIntegerAt(record.run_revision, `${path}.run_revision`),
    nodeStatusRevision: integerAt(record.node_status_revision, `${path}.node_status_revision`),
    keys: arrayAt(record.keys, `${path}.keys`)
      .map((row, index) => programRunKeyValueAt(row, `${path}.keys[${index}]`)),
  };
}

export function parsePersistentKeyValues(
  value: unknown,
  path = 'persistentKeyValues',
): PersistentKeyValues {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'edits', 'keys', 'program_revision', 'program_run_id',
    'project_path', 'scenario_id', 'schema_version', 'sequence',
  ], path);
  if (record.schema_version !== 'manyforge.persistent_key_values.v3') {
    return fail(`${path}.schema_version`, 'manyforge.persistent_key_values.v3');
  }
  return {
    scenarioId: stringAt(record.scenario_id, `${path}.scenario_id`),
    projectPath: projectPathAt(record.project_path, `${path}.project_path`),
    programRevision: digestAt(record.program_revision, `${path}.program_revision`),
    programRunId: nullablePositiveIntegerAt(record.program_run_id, `${path}.program_run_id`),
    sequence: integerAt(record.sequence, `${path}.sequence`),
    keys: arrayAt(record.keys, `${path}.keys`)
      .map((row, index) => persistentKeyValueAt(row, `${path}.keys[${index}]`)),
    edits: arrayAt(record.edits, `${path}.edits`)
      .map((row, index) => persistentKeyValueEditAt(row, `${path}.edits[${index}]`)),
  };
}

const EXPRESSION_VALUE_TYPES: ReadonlySet<string> = new Set(['bool', 'int64', 'float64', 'string']);

function expressionValueTypeAt(value: unknown, path: string): ExpressionValueType {
  const type = stringAt(value, path);
  if (!EXPRESSION_VALUE_TYPES.has(type)) return fail(path, 'bool, int64, float64 or string');
  return type as ExpressionValueType;
}

function expressionDiagnosticAt(value: unknown, path: string): ExpressionDiagnostic {
  const record = objectAt(value, path);
  exactKeysAt(record, ['code', 'length', 'message', 'name', 'position'], path);
  const position = record.position === null ? null : integerAt(record.position, `${path}.position`);
  const length = record.length === null ? null : integerAt(record.length, `${path}.length`);
  if ((position === null) !== (length === null)) {
    return fail(path, 'a position and a length together, or neither');
  }
  return {
    code: nonEmptyStringAt(record.code, `${path}.code`),
    message: nonEmptyStringAt(record.message, `${path}.message`),
    position,
    length,
    name: nullableStringAt(record.name, `${path}.name`),
  };
}

function expressionPreviewMatches(type: ExpressionValueType, value: JsonValue): boolean {
  if (type === 'bool') return typeof value === 'boolean';
  if (type === 'string') return typeof value === 'string';
  if (type === 'int64') return typeof value === 'number' && Number.isInteger(value);
  return typeof value === 'number' && Number.isFinite(value);
}

/** The backend's check of one formula (POST /api/program/draft/expression-check). */
export function parseExpressionCheckResult(value: unknown): ExpressionCheckResult {
  const path = 'expressionCheck';
  const record = objectAt(value, path);
  exactKeysAt(record, ['diagnostics', 'names', 'preview', 'result_type', 'schema_version'], path);
  if (record.schema_version !== 'manyforge.expression_check.v1') {
    return fail(`${path}.schema_version`, 'manyforge.expression_check.v1');
  }
  const resultType = record.result_type === null
    ? null
    : expressionValueTypeAt(record.result_type, `${path}.result_type`);
  const diagnostics = arrayAt(record.diagnostics, `${path}.diagnostics`)
    .map((row, index) => expressionDiagnosticAt(row, `${path}.diagnostics[${index}]`));
  const previewRecord = objectAt(record.preview, `${path}.preview`);
  exactKeysAt(previewRecord, ['unavailable_reason', 'value'], `${path}.preview`);
  const previewValue = jsonValueAt(previewRecord.value, `${path}.preview.value`);
  const reason = nullableStringAt(
    previewRecord.unavailable_reason,
    `${path}.preview.unavailable_reason`,
  );
  let preview: ExpressionCheckResult['preview'];
  if (previewValue !== null && reason === null) {
    if (resultType === null || !expressionPreviewMatches(resultType, previewValue)) {
      return fail(`${path}.preview.value`, 'a value of the result type');
    }
    preview = { value: previewValue };
  } else if (previewValue === null && reason !== null && reason !== '') {
    preview = { unavailableReason: reason };
  } else {
    return fail(`${path}.preview`, 'either a value or a non-empty unavailable_reason');
  }
  const names = arrayAt(record.names, `${path}.names`).map((row, index) => {
    const namePath = `${path}.names[${index}]`;
    const name = objectAt(row, namePath);
    exactKeysAt(name, ['name', 'type'], namePath);
    const text = stringAt(name.name, `${namePath}.name`);
    if (!/^(param|key)\.\S+$/.test(text)) return fail(`${namePath}.name`, 'a param. or key. name');
    return { name: text, type: nonEmptyStringAt(name.type, `${namePath}.type`) };
  });
  return { resultType, diagnostics, preview, names };
}

function parseImplementationAvailability(
  value: unknown,
  path: string,
): NodeImplementationAvailability {
  const record = objectAt(value, path);
  exactKeysAt(
    record,
    [
      'adapter_build_qualified',
      'authoring_available',
      'binding_available',
      'engine_id',
      'executable_package_id',
      'execution_available',
      'implementation_id',
      'implementation_identity_resolved',
      'node_id',
      'owner_health_available',
      'reasons',
      'reason_codes',
    ],
    path,
  );
  for (const field of [
    'adapter_build_qualified',
    'binding_available',
    'implementation_identity_resolved',
    'owner_health_available',
  ]) {
    booleanAt(record[field], `${path}.${field}`);
  }
  return {
    nodeId: stringAt(record.node_id, `${path}.node_id`),
    engineId: stringAt(record.engine_id, `${path}.engine_id`),
    implementationId: stringAt(record.implementation_id, `${path}.implementation_id`),
    executablePackageId: stringAt(
      record.executable_package_id,
      `${path}.executable_package_id`,
    ),
    authoringAvailable: booleanAt(record.authoring_available, `${path}.authoring_available`),
    executionAvailable: booleanAt(record.execution_available, `${path}.execution_available`),
    reasons: arrayAt(record.reasons, `${path}.reasons`).map((reason, index) => (
      parseNodeAvailabilityErrorDTO(reason, `${path}.reasons[${index}]`)
    )),
    reasonCodes: stringArrayAt(record.reason_codes, `${path}.reason_codes`),
  };
}

function availabilityErrorDetailsAt(
  value: unknown,
  path: string,
): FailureDetails | null {
  if (value === null) return null;
  const record = objectAt(value, path);
  const entries = Object.entries(record);
  if (entries.length > FAILURE_DETAIL_MAX_ENTRIES) {
    return fail(path, `at most ${FAILURE_DETAIL_MAX_ENTRIES} error details`);
  }
  const details: FailureDetails = {};
  for (const [key, item] of entries) {
    if (key.length === 0 || utf8Length(key) > 64) {
      return fail(`${path}.${key}`, 'a bounded detail key');
    }
    if (
      !(item === null || typeof item === 'boolean'
        || (typeof item === 'number' && Number.isFinite(item)
          && (!Number.isInteger(item) || Number.isSafeInteger(item)))
        || (typeof item === 'string' && utf8Length(item) <= FAILURE_TEXT_MAX_BYTES))
    ) {
      return fail(`${path}.${key}`, 'a bounded scalar error detail');
    }
    details[key] = item;
  }
  if (utf8Length(JSON.stringify(details)) > FAILURE_DETAIL_MAX_CANONICAL_BYTES) {
    return fail(path, `error details of at most ${FAILURE_DETAIL_MAX_CANONICAL_BYTES} bytes`);
  }
  return details;
}

function parseNodeAvailabilityErrorDTO(value: unknown, path: string): ErrorDTO {
  const record = objectAt(value, path);
  exactKeysAt(record, ['code', 'message', 'details'], path);
  const code = nonEmptyStringAt(record.code, `${path}.code`);
  const message = failureMessageAt(record.message, `${path}.message`);
  if (message.length === 0) return fail(`${path}.message`, 'a non-empty message');
  const details = availabilityErrorDetailsAt(record.details, `${path}.details`);
  if (code === 'capability_not_offered' && (
    details === null || typeof details.capability !== 'string' || details.capability.length === 0
  )) {
    return fail(`${path}.details.capability`, 'the missing non-empty capability ID');
  }
  return { code, message, details };
}

export function parseNodeEnvironmentResponse(value: unknown): NodeEnvironmentResponse {
  const record = objectAt(value, 'nodeEnvironment');
  allowedKeysAt(
    record,
    [
      'environmentDigest',
      'catalog',
      'executableRegistry',
      'executablePackages',
      'sourceCoverage',
    ],
    ['availability', 'active', 'source'],
    'nodeEnvironment',
  );
  arrayAt(record.executablePackages, 'nodeEnvironment.executablePackages');
  arrayAt(record.sourceCoverage, 'nodeEnvironment.sourceCoverage');
  objectAt(record.catalog, 'nodeEnvironment.catalog');
  const registry = arrayAt(record.executableRegistry, 'nodeEnvironment.executableRegistry');
  const fallbackImplementations = registry.map((item, index) => {
    const path = `nodeEnvironment.executableRegistry[${index}]`;
    const row = objectAt(item, path);
    exactKeysAt(
      row,
      ['node_id', 'engine_id', 'implementation_id', 'executable_package_id'],
      path,
    );
    return {
      nodeId: stringAt(row.node_id, `${path}.node_id`),
      engineId: stringAt(row.engine_id, `${path}.engine_id`),
      implementationId: stringAt(row.implementation_id, `${path}.implementation_id`),
      executablePackageId: stringAt(
        row.executable_package_id,
        `${path}.executable_package_id`,
      ),
      authoringAvailable: true,
      executionAvailable: false,
      reasons: [],
      reasonCodes: ['active_node_environment_unavailable'],
    };
  });
  if (record.availability === undefined) {
    return {
      environmentDigest: stringAt(record.environmentDigest, 'nodeEnvironment.environmentDigest'),
      implementations: fallbackImplementations,
      portableAuthoringAvailable: true,
      executionAvailable: false,
      reasonCodes: ['active_node_environment_unavailable'],
      active: null,
    };
  }
  const availability = objectAt(record.availability, 'nodeEnvironment.availability');
  exactKeysAt(
    availability,
    [
      'binding_context',
      'execution_available',
      'implementations',
      'manager_runtime_converged',
      'portable_authoring_available',
      'reason_codes',
    ],
    'nodeEnvironment.availability',
  );
  const active = objectAt(record.active, 'nodeEnvironment.active');
  exactKeysAt(active, ['retainedBundleId', 'graphRevision'], 'nodeEnvironment.active');
  return {
    environmentDigest: stringAt(record.environmentDigest, 'nodeEnvironment.environmentDigest'),
    implementations: arrayAt(
      availability.implementations,
      'nodeEnvironment.availability.implementations',
    ).map((item, index) => parseImplementationAvailability(
      item,
      `nodeEnvironment.availability.implementations[${index}]`,
    )),
    portableAuthoringAvailable: booleanAt(
      availability.portable_authoring_available,
      'nodeEnvironment.availability.portable_authoring_available',
    ),
    executionAvailable: booleanAt(
      availability.execution_available,
      'nodeEnvironment.availability.execution_available',
    ),
    reasonCodes: stringArrayAt(
      availability.reason_codes,
      'nodeEnvironment.availability.reason_codes',
    ),
    active: {
      retainedBundleId: stringAt(
        active.retainedBundleId,
        'nodeEnvironment.active.retainedBundleId',
      ),
      graphRevision: stringAt(
        active.graphRevision,
        'nodeEnvironment.active.graphRevision',
      ),
    },
  };
}

const RUNTIME_SCALE_STATES = new Set([
  'pending',
  'applied',
  'rejected',
  'failed',
]);

function runtimeScalePortableAt(value: unknown, field: string): string {
  const result = stringAt(value, field);
  if (result.length === 0 || result !== result.normalize('NFC')
    || new TextEncoder().encode(result).length > 256) {
    return fail(field, 'a non-empty NFC-normalized identifier within 256 UTF-8 bytes');
  }
  return result;
}

function runtimeScaleControlSelectorAt(
  value: unknown,
  path: string,
): RuntimeScaleControlStatus['selector'] {
  const selector = objectAt(value, path);
  const binding = runtimeScalePortableAt(selector.program_binding_id, `${path}.program_binding_id`);
  if (Object.prototype.hasOwnProperty.call(selector, 'group_targets')) {
    exactKeysAt(selector, ['group_targets', 'program_binding_id'], path);
    const rows = arrayAt(selector.group_targets, `${path}.group_targets`);
    if (rows.length < 2 || rows.length > 4096) {
      return fail(`${path}.group_targets`, 'between 2 and 4096 targets');
    }
    const targets = rows.map((row, index) => {
      const member = objectAt(row, `${path}.group_targets[${index}]`);
      exactKeysAt(member, ['component_id', 'command_target_id'], `${path}.group_targets[${index}]`);
      return {
        componentId: runtimeScalePortableAt(member.component_id, `${path}.group_targets[${index}].component_id`),
        commandTargetId: runtimeScalePortableAt(member.command_target_id, `${path}.group_targets[${index}].command_target_id`),
      };
    });
    const identities = targets.map((target) => runtimeScalePairIdentity(
      target.componentId,
      target.commandTargetId,
    ));
    if (new Set(identities).size !== identities.length) {
      return fail(`${path}.group_targets`, 'unique target pairs');
    }
    return { kind: 'group', programBindingId: binding, groupTargets: targets };
  }
  exactKeysAt(selector, ['component_id', 'program_binding_id', 'command_target_id'], path);
  return {
    kind: 'singular',
    componentId: runtimeScalePortableAt(selector.component_id, `${path}.component_id`),
    programBindingId: binding,
    commandTargetId: runtimeScalePortableAt(selector.command_target_id, `${path}.command_target_id`),
  };
}

function nullableNonnegativeIntegerAt(
  value: unknown,
  path: string,
): number | null {
  if (value === null) return null;
  const result = integerAt(value, path);
  return result >= 0 ? result : fail(path, 'a nonnegative integer or null');
}

function nonnegativeIntegerAt(value: unknown, path: string): number {
  const result = nullableNonnegativeIntegerAt(value, path);
  return result === null ? fail(path, 'a nonnegative integer') : result;
}

export function runtimeScaleControlStatusAt(
  value: unknown,
  path: string,
): RuntimeScaleControlStatus {
  const status = objectAt(value, path);
  const selector = runtimeScaleControlSelectorAt(status.selector, `${path}.selector`);
  exactKeysAt(status, [
    'active_control_configuration_generation',
    'active_control_configuration_id',
    'active_operation_id',
    'active_operation_revision',
    'active_operation_scale_generation',
    'application_state',
    'control_binding_id',
    'control_binding_revision',
    'control_domain_id',
    'control_domain_revision',
    'control_generation',
    'effective_scale',
    'frozen',
    'reason',
    'requested_scale',
    'scaling_domain_id',
    'selector',
    'supported',
    ...(selector.kind === 'group' ? ['group_members'] : []),
  ], path);
  const controlGeneration = integerAt(
    status.control_generation,
    `${path}.control_generation`,
  );
  const requestedScale = numberAt(status.requested_scale, `${path}.requested_scale`);
  const effectiveScale = nullableNumberAt(status.effective_scale, `${path}.effective_scale`);
  if (
    controlGeneration < 0
    || requestedScale < 0 || requestedScale > 1
    || (effectiveScale !== null && (effectiveScale < 0 || effectiveScale > 1))
  ) {
    return fail(path, 'nonnegative generations and scales within [0, 1]');
  }
  const applicationState = nullableStringAt(
    status.application_state,
    `${path}.application_state`,
  );
  if (applicationState !== null && !RUNTIME_SCALE_STATES.has(applicationState)) {
    return fail(`${path}.application_state`, 'a known runtime-scale state or null');
  }
  // The owner's typed error (C19); its text is rendered at presentation.
  const reason = status.reason === null ? null : parseTypedError(status.reason, `${path}.reason`);
  const controlDomainId = nullableStringAt(
    status.control_domain_id,
    `${path}.control_domain_id`,
  );
  const controlDomainRevision = nullableStringAt(
    status.control_domain_revision,
    `${path}.control_domain_revision`,
  );
  const controlBindingId = nullableStringAt(
    status.control_binding_id,
    `${path}.control_binding_id`,
  );
  const controlBindingRevision = nullableStringAt(
    status.control_binding_revision,
    `${path}.control_binding_revision`,
  );
  const scalingDomainId = nullableStringAt(
    status.scaling_domain_id,
    `${path}.scaling_domain_id`,
  );
  const activeControlConfigurationId = nullableStringAt(
    status.active_control_configuration_id,
    `${path}.active_control_configuration_id`,
  );
  const activeControlConfigurationGeneration = nullableNonnegativeIntegerAt(
    status.active_control_configuration_generation,
    `${path}.active_control_configuration_generation`,
  );
  const resolvedScope = [
    controlDomainId,
    controlDomainRevision,
    controlBindingId,
    controlBindingRevision,
    scalingDomainId,
    activeControlConfigurationId,
    activeControlConfigurationGeneration,
  ];
  const supported = booleanAt(status.supported, `${path}.supported`);
  if (selector.kind === 'singular' && supported !== resolvedScope.every((item) => item !== null)) {
    return fail(path, 'support truth consistent with one complete resolved control scope');
  }
  let groupMembers: RuntimeScaleControlStatus['groupMembers'];
  if (selector.kind === 'group') {
    const rows = arrayAt(status.group_members, `${path}.group_members`);
    if (rows.length < 2 || rows.length > 4096) {
      return fail(`${path}.group_members`, 'between 2 and 4096 members');
    }
    const expected = new Set(selector.groupTargets.map((target) => (
      runtimeScalePairIdentity(target.componentId, target.commandTargetId)
    )));
    const seen = new Set<string>();
    if (!supported) return fail(path, 'a group must be supported');
    groupMembers = rows.map((row, index) => {
      const member = objectAt(row, `${path}.group_members[${index}]`);
      exactKeysAt(member, [
        'active_control_configuration_generation', 'active_control_configuration_id',
        'control_binding_id', 'control_binding_revision', 'control_domain_id',
        'control_domain_revision', 'scaling_domain_id', 'component_id', 'command_target_id',
      ], `${path}.group_members[${index}]`);
      const componentId = runtimeScalePortableAt(member.component_id, `${path}.group_members[${index}].component_id`);
      const commandTargetId = runtimeScalePortableAt(member.command_target_id, `${path}.group_members[${index}].command_target_id`);
      const identity = runtimeScalePairIdentity(componentId, commandTargetId);
      if (!expected.has(identity) || seen.has(identity)) return fail(`${path}.group_members[${index}]`, 'exactly one selected target');
      seen.add(identity);
      const fields = [
        'control_domain_id', 'control_domain_revision', 'control_binding_id',
        'control_binding_revision', 'scaling_domain_id', 'active_control_configuration_id',
      ].map((field) => runtimeScalePortableAt(member[field], `${path}.group_members[${index}].${field}`));
      return {
        componentId, commandTargetId,
        controlDomainId: fields[0], controlDomainRevision: fields[1], controlBindingId: fields[2],
        controlBindingRevision: fields[3], scalingDomainId: fields[4], activeControlConfigurationId: fields[5],
        activeControlConfigurationGeneration: nonnegativeIntegerAt(
          member.active_control_configuration_generation,
          `${path}.group_members[${index}].active_control_configuration_generation`,
        ),
      };
    });
    if (seen.size !== expected.size || resolvedScope.some((item) => item !== null)) {
      return fail(path, 'group members must exactly resolve the selected scope while group scope stays null');
    }
  }
  return {
    selector,
    controlGeneration,
    requestedScale,
    supported,
    frozen: booleanAt(status.frozen, `${path}.frozen`),
    controlDomainId,
    controlDomainRevision,
    controlBindingId,
    controlBindingRevision,
    scalingDomainId,
    activeControlConfigurationId,
    activeControlConfigurationGeneration,
    activeOperationId: nullablePositiveIntegerAt(
      status.active_operation_id,
      `${path}.active_operation_id`,
    ),
    activeOperationRevision: nullableNonnegativeIntegerAt(
      status.active_operation_revision,
      `${path}.active_operation_revision`,
    ),
    activeOperationScaleGeneration: nullableNonnegativeIntegerAt(
      status.active_operation_scale_generation,
      `${path}.active_operation_scale_generation`,
    ),
    effectiveScale,
    applicationState: applicationState as RuntimeScaleControlStatus['applicationState'],
    reason,
    ...(groupMembers === undefined ? {} : { groupMembers }),
  };
}

export function parseRuntimeScaleControlStatus(
  value: unknown,
): RuntimeScaleControlStatus {
  const envelope = objectAt(value, 'runtimeScaleControl');
  exactKeysAt(
    envelope,
    ['api_version', 'command', 'ok', 'runtime_scale_control'],
    'runtimeScaleControl',
  );
  if (
    booleanAt(envelope.ok, 'runtimeScaleControl.ok') !== true
    || stringAt(envelope.command, 'runtimeScaleControl.command')
      !== 'get_runtime_scale_control'
  ) {
    return fail('runtimeScaleControl', 'a successful control-scope response');
  }
  return runtimeScaleControlStatusAt(
    envelope.runtime_scale_control,
    'runtimeScaleControl.runtime_scale_control',
  );
}

export function parseRuntimeScaleControlAccepted(
  value: unknown,
): RuntimeScaleControlAccepted {
  const envelope = objectAt(value, 'runtimeScaleControlAcceptance');
  exactKeysAt(
    envelope,
    ['accepted', 'api_version', 'command', 'ok'],
    'runtimeScaleControlAcceptance',
  );
  if (
    booleanAt(envelope.ok, 'runtimeScaleControlAcceptance.ok') !== true
    || stringAt(envelope.command, 'runtimeScaleControlAcceptance.command')
      !== 'set_runtime_scale_control'
  ) {
    return fail(
      'runtimeScaleControlAcceptance',
      'a successful control-scope acceptance',
    );
  }
  const accepted = objectAt(
    envelope.accepted,
    'runtimeScaleControlAcceptance.accepted',
  );
  exactKeysAt(accepted, [
    'accepted_at_ns',
    'active_operation_id',
    'active_operation_revision',
    'active_operation_scale_generation',
    'control_generation',
    'replay_status',
    'request_key',
    'requested_scale',
    'selector',
  ], 'runtimeScaleControlAcceptance.accepted');
  const controlGeneration = integerAt(
    accepted.control_generation,
    'runtimeScaleControlAcceptance.accepted.control_generation',
  );
  const requestedScale = numberAt(
    accepted.requested_scale,
    'runtimeScaleControlAcceptance.accepted.requested_scale',
  );
  if (controlGeneration < 1 || requestedScale < 0 || requestedScale > 1) {
    return fail(
      'runtimeScaleControlAcceptance.accepted',
      'a positive generation and scale within [0, 1]',
    );
  }
  stringAt(
    accepted.replay_status,
    'runtimeScaleControlAcceptance.accepted.replay_status',
  );
  monotonicNanosecondsAt(
    accepted.accepted_at_ns,
    'runtimeScaleControlAcceptance.accepted.accepted_at_ns',
  );
  requestKeyAt(accepted.request_key, 'runtimeScaleControlAcceptance.accepted.request_key');
  return {
    selector: runtimeScaleControlSelectorAt(
      accepted.selector,
      'runtimeScaleControlAcceptance.accepted.selector',
    ),
    requestedScale,
    controlGeneration,
    activeOperationId: nullablePositiveIntegerAt(
      accepted.active_operation_id,
      'runtimeScaleControlAcceptance.accepted.active_operation_id',
    ),
    activeOperationRevision: nullableNonnegativeIntegerAt(
      accepted.active_operation_revision,
      'runtimeScaleControlAcceptance.accepted.active_operation_revision',
    ),
    activeOperationScaleGeneration: nullableNonnegativeIntegerAt(
      accepted.active_operation_scale_generation,
      'runtimeScaleControlAcceptance.accepted.active_operation_scale_generation',
    ),
  };
}

export function parseProgramRunAdmittedSpeeds(value: unknown): ProgramRunAdmittedSpeeds {
  const path = 'programRunAdmittedSpeeds';
  const root = objectAt(value, path);
  exactKeysAt(root, [
    'schema_version', 'application_start_id', 'display', 'program_run_id', 'targets',
    'truncated', 'next_before_sequence',
  ], path);
  if (root.schema_version !== 'manyforge.program_run_admitted_speeds.v3') {
    return fail(`${path}.schema_version`, 'manyforge.program_run_admitted_speeds.v3');
  }
  if (!isApplicationStartId(root.application_start_id)) {
    return fail(`${path}.application_start_id`, '16 lowercase hex characters');
  }
  nonEmptyStringAt(root.display, `${path}.display`);
  const targets = arrayAt(root.targets, `${path}.targets`).map((item, index) => {
    const at = `${path}.targets[${index}]`;
    const row = objectAt(item, at);
    exactKeysAt(row, [
      'controllable_component_id', 'command_target_id', 'operation_id', 'occurred_at_wall',
      'requested_tcp_linear_speed_mps', 'deployment_maximum_tcp_linear_speed_mps',
      'admitted_tcp_linear_speed_mps',
    ], at);
    const admitted = numberAt(row.admitted_tcp_linear_speed_mps, `${at}.admitted_tcp_linear_speed_mps`);
    if (admitted <= 0) return fail(`${at}.admitted_tcp_linear_speed_mps`, 'positive');
    return {
      controllableComponentId: stringAt(row.controllable_component_id, `${at}.controllable_component_id`),
      commandTargetId: stringAt(row.command_target_id, `${at}.command_target_id`),
      operationId: positiveIntegerAt(row.operation_id, `${at}.operation_id`),
      occurredAtWall: stringAt(row.occurred_at_wall, `${at}.occurred_at_wall`),
      requestedTcpLinearSpeedMps: row.requested_tcp_linear_speed_mps === null
        ? null
        : numberAt(row.requested_tcp_linear_speed_mps, `${at}.requested_tcp_linear_speed_mps`),
      deploymentMaximumTcpLinearSpeedMps: numberAt(
        row.deployment_maximum_tcp_linear_speed_mps,
        `${at}.deployment_maximum_tcp_linear_speed_mps`,
      ),
      admittedTcpLinearSpeedMps: admitted,
    };
  });
  return {
    programRunId: positiveIntegerAt(root.program_run_id, `${path}.program_run_id`),
    targets,
    truncated: booleanAt(root.truncated, `${path}.truncated`),
    nextBeforeSequence: root.next_before_sequence === null
      ? null
      : positiveIntegerAt(root.next_before_sequence, `${path}.next_before_sequence`),
  };
}
