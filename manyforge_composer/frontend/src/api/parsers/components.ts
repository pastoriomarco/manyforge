import { DEPLOYMENT_LANES, type LaneChange } from '../../types/deploymentLanes';
// Parsers for the component model v2 wire types (types/components.ts).
// They check shape only; every value is the backend's.
import {
  ACTION_OUTCOMES,
  APPLY_DISPOSITIONS,
  COMPONENT_ACTIONS,
  COMPONENT_ACTIVITIES,
  COMPONENT_CAPABILITIES,
  COMPONENT_LIFECYCLES,
  FAULT_OPERATOR_ACTIONS,
  LATCH_CAUSE_KINDS,
  RECOVERY_ELIGIBILITIES,
  RUN_END_REASONS,
  SIGNAL_SOURCES,
  STREAM_FRESHNESS,
  type ActionError,
  type ActionPhase,
  type ActionResult,
  type ApplyCollisionRuleChange,
  type ApplyCollisionRuleMember,
  type ApplyCollisionRuleState,
  type ApplyMeshDepthReport,
  type ApplyPreview,
  type ApplyResult,
  type CellLatch,
  type CodedError,
  type ComponentAction,
  type ComponentState,
  type ComponentStop,
  type EffectiveValues,
  type ExternalText,
  type Fault,
  type FaultProcessExitedDetails,
  type ProgramRunEnd,
  type RecoveryCause,
  type ReasonCode,
  type RecoveryPreflight,
  type RunBlockedReason,
  type RunReadiness,
  type SetOutputResult,
  type SignalSample,
  type TypedCause,
  type TypedError,
} from '../../types/components';
import type { ErrorReference } from '../../state/errorReference';
import {
  allowedKeysAt,
  arrayAt,
  booleanAt,
  exactKeysAt,
  fail,
  int64NumberOrTextAt,
  nonEmptyStringAt,
  nullableStringAt,
  numberAt,
  objectAt,
  oneOf,
  stringArrayAt,
  stringAt,
  type JsonObject,
} from './shared';

function optionalString(record: JsonObject, key: string, path: string): string | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : stringAt(record[key], `${path}.${key}`);
}

/** The Composer's ApplyResult rows: a code and the Composer's composed text (apply_orchestration.py run_apply). */
function parseApplyCodedError(value: unknown, path: string): CodedError {
  const record = objectAt(value, path);
  return { code: stringAt(record.code, `${path}.code`), message: stringAt(record.message, `${path}.message`) };
}

function optionalApplyCodedError(record: JsonObject, key: string, path: string): CodedError | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : parseApplyCodedError(record[key], `${path}.${key}`);
}

/** An optional typed error (LinkError) member. */
function optionalTypedError(record: JsonObject, key: string, path: string): TypedError | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : parseTypedError(record[key], `${path}.${key}`);
}

function omit<K extends string, V>(key: K, value: V | undefined): { [P in K]?: V } {
  return (value === undefined ? {} : { [key]: value }) as { [P in K]?: V };
}

function optionalBoolean(record: JsonObject, key: string, path: string): boolean | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : booleanAt(record[key], `${path}.${key}`);
}

function optionalNumber(record: JsonObject, key: string, path: string): number | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : numberAt(record[key], `${path}.${key}`);
}

function optionalStringArray(record: JsonObject, key: string, path: string): string[] | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : stringArrayAt(record[key], `${path}.${key}`);
}

function parseExternalText(value: unknown, path: string): ExternalText {
  const record = objectAt(value, path);
  return {
    text: stringAt(record.text, `${path}.text`),
    cut: booleanAt(record.cut, `${path}.cut`),
  };
}

function optionalExternalText(record: JsonObject, path: string): { external_text?: ExternalText } {
  return record.external_text === undefined || record.external_text === null
    ? {} : { external_text: parseExternalText(record.external_text, `${path}.external_text`) };
}

function parseReasonCode(value: unknown, path: string): ReasonCode {
  return { code: stringAt(objectAt(value, path).code, `${path}.code`) };
}

function optionalReasonCode(record: JsonObject, key: string, path: string): ReasonCode | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : parseReasonCode(record[key], `${path}.${key}`);
}

/** One ErrorCause (C18): code and producer, optional reason, external_text and reference; no details. */
export function parseTypedCause(value: unknown, path: string): TypedCause {
  const record = objectAt(value, path);
  allowedKeysAt(record, ['code', 'producer'], ['reason', 'external_text', 'reference'], path);
  return {
    code: nonEmptyStringAt(record.code, `${path}.code`),
    ...(record.reason === undefined ? {} : { reason: nullableStringAt(record.reason, `${path}.reason`) }),
    producer: nonEmptyStringAt(record.producer, `${path}.producer`),
    ...optionalExternalText(record, path),
    ...(record.reference === undefined || record.reference === null
      ? {} : { reference: parseErrorReference(record.reference, `${path}.reference`) }),
  };
}

function parseErrorReference(value: unknown, path: string): ErrorReference {
  const record = objectAt(value, path);
  allowedKeysAt(record, ['writer_epoch', 'sequence'], [], path);
  // A JSON number up to 2^53 - 1, decimal text beyond (the link JSON writer's integer rule).
  const integer = (key: 'writer_epoch' | 'sequence'): number | string => {
    const item = record[key];
    if (typeof item === 'string' && /^(0|[1-9]\d*)$/.test(item)) return item;
    return numberAt(item, `${path}.${key}`);
  };
  return { writer_epoch: integer('writer_epoch'), sequence: integer('sequence') };
}

/** One LinkError: an ErrorCause's members plus its typed details and an optional cause. */
export function parseTypedError(value: unknown, path: string): TypedError {
  const record = objectAt(value, path);
  allowedKeysAt(record, ['code', 'details', 'producer'], ['reason', 'external_text', 'reference', 'cause'], path);
  const { details, cause, ...members } = record;
  return {
    ...parseTypedCause(members, path),
    details: objectAt(details, `${path}.details`),
    ...optionalTypedCause({ cause }, path),
  };
}

function optionalTypedCause(record: JsonObject, path: string): { cause?: TypedCause } {
  return record.cause === undefined || record.cause === null
    ? {} : { cause: parseTypedCause(record.cause, `${path}.cause`) };
}

/** The UTC time of `since_ns`, when the owner sends it. */
function sinceUtc(record: JsonObject, path: string): { since_utc_ns?: string } {
  return record.since_utc_ns === undefined || record.since_utc_ns === null
    ? {} : { since_utc_ns: int64NumberOrTextAt(record.since_utc_ns, `${path}.since_utc_ns`) };
}

function parseFaultProcessExitedDetails(value: unknown, path: string): FaultProcessExitedDetails {
  const record = objectAt(value, path);
  return {
    ...omit('component_id', optionalString(record, 'component_id', path)),
    ...omit('controllers_sha256', optionalString(record, 'controllers_sha256', path)),
    ...omit('core_dumped', optionalBoolean(record, 'core_dumped', path)),
    ...omit('exit_status', optionalNumber(record, 'exit_status', path)),
    ...omit('fault_code', optionalString(record, 'fault_code', path)),
    ...omit('fault_reason', optionalString(record, 'fault_reason', path)),
    ...omit('missing_services', optionalStringArray(record, 'missing_services', path)),
    ...omit('missing_topic_samples', optionalStringArray(record, 'missing_topic_samples', path)),
    ...omit('pid', optionalNumber(record, 'pid', path)),
    ...omit('robot_description_sha256', optionalString(record, 'robot_description_sha256', path)),
  };
}

export function parseFault(value: unknown, path: string): Fault {
  const record = objectAt(value, path);
  return {
    code: stringAt(record.code, `${path}.code`),
    ...omit('reason', optionalString(record, 'reason', path)),
    clearable: booleanAt(record.clearable, `${path}.clearable`),
    operator_action: oneOf(FAULT_OPERATOR_ACTIONS, record.operator_action, `${path}.operator_action`),
    ...omit('vendor_code', optionalString(record, 'vendor_code', path)),
    ...optionalExternalText(record, path),
    ...omit('concerns', optionalStringArray(record, 'concerns', path)),
    // An integer, or its decimal text above 2^53 - 1 (kept as a number).
    since_ns: Number(int64NumberOrTextAt(record.since_ns, `${path}.since_ns`)),
    ...sinceUtc(record, path),
    ...(record.details === undefined || record.details === null ? {}
      : { details: parseFaultProcessExitedDetails(record.details, `${path}.details`) }),
    ...optionalTypedCause(record, path),
  };
}

export function parseComponentStop(value: unknown, path: string): ComponentStop {
  const record = objectAt(value, path);
  return {
    code: oneOf(['estop'] as const, record.code, `${path}.code`),
    ...omit('vendor_code', optionalString(record, 'vendor_code', path)),
    ...optionalExternalText(record, path),
    // An integer, or its decimal text above 2^53 - 1 (kept as a number).
    since_ns: Number(int64NumberOrTextAt(record.since_ns, `${path}.since_ns`)),
    ...sinceUtc(record, path),
  };
}

function optionalStop(record: JsonObject, key: string, path: string): ComponentStop | undefined {
  return record[key] === undefined || record[key] === null
    ? undefined : parseComponentStop(record[key], `${path}.${key}`);
}

function parseActionError(value: unknown, path: string): ActionError {
  const record = objectAt(value, path);
  return {
    code: stringAt(record.code, `${path}.code`),
    ...omit('reason', optionalString(record, 'reason', path)),
    ...omit('vendor_code', optionalString(record, 'vendor_code', path)),
    ...optionalExternalText(record, path),
    ...optionalTypedCause(record, path),
  };
}

function parseActionPhase(value: unknown, path: string): ActionPhase {
  const record = objectAt(value, path);
  return {
    component_id: stringAt(record.component_id, `${path}.component_id`),
    action: oneOf(['recover', 'enable'] as const, record.action, `${path}.action`),
    outcome: oneOf(ACTION_OUTCOMES, record.outcome, `${path}.outcome`),
    ...(record.error === undefined || record.error === null
      ? {} : { error: parseActionError(record.error, `${path}.error`) }),
  };
}

export function parseComponentAction(value: unknown, path: string): ComponentAction {
  return oneOf(COMPONENT_ACTIONS, value, path);
}

export function parseActionResult(value: unknown, path: string): ActionResult {
  const record = objectAt(value, path);
  return {
    action: parseComponentAction(record.action, `${path}.action`),
    outcome: oneOf(ACTION_OUTCOMES, record.outcome, `${path}.outcome`),
    ...(record.error === undefined || record.error === null
      ? {} : { error: parseActionError(record.error, `${path}.error`) }),
    started_at_ns: numberAt(record.started_at_ns, `${path}.started_at_ns`),
    finished_at_ns: numberAt(record.finished_at_ns, `${path}.finished_at_ns`),
    ...(record.phases === undefined || record.phases === null ? {} : {
      phases: arrayAt(record.phases, `${path}.phases`)
        .map((item, index) => parseActionPhase(item, `${path}.phases[${index}]`)),
    }),
  };
}

export function parseComponentState(value: unknown, path: string): ComponentState {
  const record = objectAt(value, path);
  const lifecycle = oneOf(COMPONENT_LIFECYCLES, record.lifecycle, `${path}.lifecycle`);
  const fault = record.fault === undefined || record.fault === null
    ? undefined : parseFault(record.fault, `${path}.fault`);
  const stop = optionalStop(record, 'stop', path);
  const reason = optionalReasonCode(record, 'reason', path);
  const action = record.action === undefined || record.action === null ? undefined : (() => {
    const row = objectAt(record.action, `${path}.action`);
    return {
      action: parseComponentAction(row.action, `${path}.action.action`),
      started_at_ns: numberAt(row.started_at_ns, `${path}.action.started_at_ns`),
    };
  })();
  const ownerId = optionalString(record, 'owner_id', path);
  const role = optionalString(record, 'role', path);
  return {
    component_id: stringAt(record.component_id, `${path}.component_id`),
    ...(ownerId === undefined ? {} : { owner_id: ownerId }),
    ...(role === undefined ? {} : { role }),
    ...(record.launch_restart_required === undefined ? {} : {
      launch_restart_required: booleanAt(record.launch_restart_required, `${path}.launch_restart_required`),
    }),
    lifecycle,
    ...(fault === undefined ? {} : { fault }),
    ...(stop === undefined ? {} : { stop }),
    ...(reason === undefined ? {} : { reason }),
    activity: oneOf(COMPONENT_ACTIVITIES, record.activity, `${path}.activity`),
    streams: arrayAt(record.streams, `${path}.streams`).map((item, index) => {
      const row = objectAt(item, `${path}.streams[${index}]`);
      return {
        stream_id: stringAt(row.stream_id, `${path}.streams[${index}].stream_id`),
        freshness: oneOf(STREAM_FRESHNESS, row.freshness, `${path}.streams[${index}].freshness`),
        ...(row.age_ns === undefined || row.age_ns === null
          ? {} : { age_ns: numberAt(row.age_ns, `${path}.streams[${index}].age_ns`) }),
      };
    }),
    capabilities: arrayAt(record.capabilities, `${path}.capabilities`).map((capability, index) =>
      oneOf(COMPONENT_CAPABILITIES, capability, `${path}.capabilities[${index}]`)),
    ...(action === undefined ? {} : { action }),
    ...(record.last_action === undefined || record.last_action === null
      ? {} : { last_action: parseActionResult(record.last_action, `${path}.last_action`) }),
    ...(record.details === undefined || record.details === null ? {} : {
      details: arrayAt(record.details, `${path}.details`).map((item, index) => {
        const row = objectAt(item, `${path}.details[${index}]`);
        return {
          name: stringAt(row.name, `${path}.details[${index}].name`),
          value: stringAt(row.value, `${path}.details[${index}].value`),
        };
      }),
    }),
    ...(record.endpoints === undefined || record.endpoints === null ? {} : {
      endpoints: arrayAt(record.endpoints, `${path}.endpoints`).map((item, index) => {
        const row = objectAt(item, `${path}.endpoints[${index}]`);
        return {
          role_id: stringAt(row.role_id, `${path}.endpoints[${index}].role_id`),
          url: stringAt(row.url, `${path}.endpoints[${index}].url`),
        };
      }),
    }),
    observed_at_ns: numberAt(record.observed_at_ns, `${path}.observed_at_ns`),
  };
}

export function parseComponentStates(value: unknown, path = 'components'): ComponentState[] {
  return arrayAt(value, path).map((item, index) => parseComponentState(item, `${path}[${index}]`));
}

export function parseCellLatch(value: unknown, path = 'cell_latch'): CellLatch {
  const record = objectAt(value, path);
  return {
    latched: booleanAt(record.latched, `${path}.latched`),
    causes: arrayAt(record.causes, `${path}.causes`).map((item, index) => {
      const row = objectAt(item, `${path}.causes[${index}]`);
      const stop = optionalStop(row, 'stop', `${path}.causes[${index}]`);
      const reason = optionalReasonCode(row, 'reason', `${path}.causes[${index}]`);
      return {
        component_id: stringAt(row.component_id, `${path}.causes[${index}].component_id`),
        kind: oneOf(LATCH_CAUSE_KINDS, row.kind, `${path}.causes[${index}].kind`),
        ...(row.fault === undefined || row.fault === null
          ? {} : { fault: parseFault(row.fault, `${path}.causes[${index}].fault`) }),
        ...(stop === undefined ? {} : { stop }),
        ...(reason === undefined ? {} : { reason }),
      };
    }),
  };
}

function nullableOwner(record: JsonObject, key: string, path: string): string | null {
  return record[key] === undefined || record[key] === null ? null : stringAt(record[key], `${path}.${key}`);
}

function parseRecoveryCause(value: unknown, path: string): RecoveryCause {
  const record = objectAt(value, path);
  return {
    code: stringAt(record.code, `${path}.code`),
    clearable: booleanAt(record.clearable, `${path}.clearable`),
    operator_action: oneOf(FAULT_OPERATOR_ACTIONS, record.operator_action, `${path}.operator_action`),
    concerns: stringArrayAt(record.concerns, `${path}.concerns`),
    ...omit('vendor_code', optionalString(record, 'vendor_code', path)),
    ...optionalExternalText(record, path),
  };
}

export function parseRecoveryPreflight(value: unknown, path = 'recovery_preflight'): RecoveryPreflight {
  const record = objectAt(value, path);
  const components = arrayAt(record.components, `${path}.components`).map((item, index) => {
    const at = `${path}.components[${index}]`;
    const row = objectAt(item, at);
    return {
      component_id: stringAt(row.component_id, `${at}.component_id`),
      owner_id: nullableOwner(row, 'owner_id', at),
      cause: row.cause === null || row.cause === undefined ? null : parseRecoveryCause(row.cause, `${at}.cause`),
      stop: optionalStop(row, 'stop', at) ?? null,
      eligibility: oneOf(RECOVERY_ELIGIBILITIES, row.eligibility, `${at}.eligibility`),
    };
  });
  if (components.length < 1 || components.length > 2) fail(`${path}.components`, 'one or two components');
  return { snapshot_id: stringAt(record.snapshot_id, `${path}.snapshot_id`), components };
}

function signalValue(value: unknown, path: string): boolean | number | null {
  if (value === null || typeof value === 'boolean') return value;
  return numberAt(value, path);
}

export function parseSignalSample(value: unknown, path: string): SignalSample {
  const record = objectAt(value, path);
  return {
    signal_id: stringAt(record.signal_id, `${path}.signal_id`),
    value: signalValue(record.value, `${path}.value`),
    source: oneOf(SIGNAL_SOURCES, record.source, `${path}.source`),
    age_ns: numberAt(record.age_ns, `${path}.age_ns`),
    fresh: booleanAt(record.fresh, `${path}.fresh`),
    ...(record.controller_owned === undefined
      ? {} : { controller_owned: booleanAt(record.controller_owned, `${path}.controller_owned`) }),
  };
}

export function parseSignalSamples(value: unknown, path = 'io_signals'): SignalSample[] {
  return arrayAt(value, path).map((item, index) => parseSignalSample(item, `${path}[${index}]`));
}

export function parseIoOutputWriteDetails(value: unknown, path: string): NonNullable<SetOutputResult['details']> {
  const details = arrayAt(value, path);
  if (details.length === 1 && (details[0] === 'superseded' || details[0] === 'effect_not_observed')) {
    return [details[0]];
  }
  if (details.length === 2 && details[0] === 'superseded' && details[1] === 'effect_not_observed') {
    return ['superseded', 'effect_not_observed'];
  }
  return fail(path, 'one or both I/O write details in schema order');
}

export function parseSetOutputResult(value: unknown, path = 'set_output'): SetOutputResult {
  const record = objectAt(value, path);
  allowedKeysAt(record, ['outcome'], ['details', 'error'], path);
  const error = optionalTypedError(record, 'error', path);
  const outcome = oneOf(ACTION_OUTCOMES, record.outcome, `${path}.outcome`);
  const details = record.details === undefined ? undefined : parseIoOutputWriteDetails(record.details, `${path}.details`);
  if (details !== undefined && outcome !== 'succeeded') return fail(`${path}.details`, 'a successful write');
  return {
    outcome,
    ...(error === undefined ? {} : { error }),
    ...(details === undefined ? {} : { details }),
  };
}

export function parseRunReadiness(value: unknown, path = 'run_readiness'): RunReadiness {
  const record = objectAt(value, path);
  return {
    can_execute: booleanAt(record.can_execute, `${path}.can_execute`),
    can_resume: booleanAt(record.can_resume, `${path}.can_resume`),
    motion_clear: booleanAt(record.motion_clear, `${path}.motion_clear`),
    blocked_reasons: arrayAt(record.blocked_reasons, `${path}.blocked_reasons`).map((item, index) => {
      const at = `${path}.blocked_reasons[${index}]`;
      const row = objectAt(item, at);
      // The REST rendering's `message` is not read: the GUI renders from the catalogue.
      const reason: RunBlockedReason = { code: stringAt(row.code, `${at}.code`), ...optionalTypedCause(row, at) };
      for (const key of ['component_id', 'rule_id', 'signal_id', 'scope'] as const) {
        const id = optionalString(row, key, at);
        if (id !== undefined) reason[key] = id;
      }
      if (row.component_ids !== undefined) {
        reason.component_ids = arrayAt(row.component_ids, `${at}.component_ids`)
          .map((id, idIndex) => stringAt(id, `${at}.component_ids[${idIndex}]`));
      }
      return reason;
    }),
  };
}

export function parseProgramRunEnd(value: unknown, path = 'run_end'): ProgramRunEnd {
  const record = objectAt(value, path);
  const details = objectAt(record.details, `${path}.details`);
  const error = optionalTypedError(details, 'error', `${path}.details`);
  const stoppedBy = details.stopped_by === undefined || details.stopped_by === null
    ? undefined : oneOf(['operator', 'rule'] as const, details.stopped_by, `${path}.details.stopped_by`);
  const parsed: ProgramRunEnd['details'] = {
    ...(error === undefined ? {} : { error }),
    ...(stoppedBy === undefined ? {} : { stopped_by: stoppedBy }),
  };
  for (const key of ['node_instance_id', 'rule_id', 'component_id'] as const) {
    const id = optionalString(details, key, `${path}.details`);
    if (id !== undefined) parsed[key] = id;
  }
  return { end_reason: oneOf(RUN_END_REASONS, record.end_reason, `${path}.end_reason`), details: parsed };
}

function parseLaneChange(value: unknown, path: string): LaneChange {
  const change = objectAt(value, path);
  exactKeysAt(change, ['from', 'to'], path);
  return {
    from: oneOf(DEPLOYMENT_LANES, change.from, `${path}.from`),
    to: oneOf(DEPLOYMENT_LANES, change.to, `${path}.to`),
  };
}

export function parseApplyPreview(value: unknown, path = 'apply_preview'): ApplyPreview {
  const record = objectAt(value, path);
  const program = objectAt(record.program, `${path}.program`);
  return {
    components: arrayAt(record.components, `${path}.components`).map((item, index) => {
      const at = `${path}.components[${index}]`;
      const row = objectAt(item, at);
      return {
        component_id: stringAt(row.component_id, `${at}.component_id`),
        disposition: oneOf(APPLY_DISPOSITIONS, row.disposition, `${at}.disposition`),
        reasons: stringArrayAt(row.reasons, `${at}.reasons`),
        restarts: booleanAt(row.restarts, `${at}.restarts`),
        ...(row.lane === undefined ? {} : { lane: parseLaneChange(row.lane, `${at}.lane`) }),
      };
    }),
    scope: objectAt(record.scope, `${path}.scope`),
    program: {
      executable: booleanAt(program.executable, `${path}.program.executable`),
      unresolved_references: arrayAt(program.unresolved_references, `${path}.program.unresolved_references`)
        .map((item, index) => {
          const at = `${path}.program.unresolved_references[${index}]`;
          const row = objectAt(item, at);
          exactKeysAt(row, ['target', 'reason', 'detail'], at);
          const target = objectAt(row.target, `${at}.target`);
          exactKeysAt(target, ['component_id', 'command_target_id'], `${at}.target`);
          return {
            target: {
              component_id: stringAt(target.component_id, `${at}.target.component_id`),
              command_target_id: stringAt(target.command_target_id, `${at}.target.command_target_id`),
            },
            reason: oneOf(['component_missing', 'component_incompatible', 'target_missing',
              'target_incompatible', 'capability_unavailable'] as const, row.reason, `${at}.reason`),
            detail: stringAt(row.detail, `${at}.detail`),
          };
        }),
      affected_nodes: stringArrayAt(program.affected_nodes, `${path}.program.affected_nodes`),
      affected_execution_groups: stringArrayAt(
        program.affected_execution_groups, `${path}.program.affected_execution_groups`,
      ),
    },
    attachment_changed_components: stringArrayAt(
      record.attachment_changed_components, `${path}.attachment_changed_components`,
    ),
    detached_components: stringArrayAt(record.detached_components, `${path}.detached_components`),
    collision_rules: arrayAt(record.collision_rules, `${path}.collision_rules`)
      .map((item, index) => parseCollisionRuleChange(item, `${path}.collision_rules[${index}]`)),
    mesh_depth_reports: arrayAt(record.mesh_depth_reports, `${path}.mesh_depth_reports`)
      .map((item, index) => parseMeshDepthReport(item, `${path}.mesh_depth_reports[${index}]`)),
  };
}

function parseMeshDepthReport(value: unknown, path: string): ApplyMeshDepthReport {
  const row = objectAt(value, path);
  const byRule = row.collision_rule_id !== undefined;
  exactKeysAt(row, ['code', byRule ? 'collision_rule_id' : 'signal_id', 'member', 'mesh_uri'], path);
  const at = `${path}.member`;
  const member = objectAt(row.member, at);
  const kind = oneOf(['link', 'scene_object'] as const, member.kind, `${at}.kind`);
  exactKeysAt(member, kind === 'link' ? ['kind', 'component_id', 'link'] : ['kind', 'scene_resource_id'], at);
  return {
    code: oneOf(['mesh_not_closed'] as const, row.code, `${path}.code`),
    ...(byRule
      ? { collision_rule_id: stringAt(row.collision_rule_id, `${path}.collision_rule_id`) }
      : { signal_id: stringAt(row.signal_id, `${path}.signal_id`) }),
    member: kind === 'link'
      ? {
        kind, component_id: stringAt(member.component_id, `${at}.component_id`),
        link: stringAt(member.link, `${at}.link`),
      }
      : { kind, scene_resource_id: stringAt(member.scene_resource_id, `${at}.scene_resource_id`) },
    mesh_uri: stringAt(row.mesh_uri, `${path}.mesh_uri`),
  };
}

function parseCollisionRuleMember(value: unknown, path: string): ApplyCollisionRuleMember {
  const row = objectAt(value, path);
  const kind = oneOf(['link', 'attached_object', 'scene_objects'] as const, row.kind, `${path}.kind`);
  if (kind === 'scene_objects') {
    exactKeysAt(row, ['kind'], path);
    return { kind };
  }
  if (kind === 'attached_object') {
    exactKeysAt(row, ['kind', 'component_id'], path);
    return { kind, component_id: stringAt(row.component_id, `${path}.component_id`) };
  }
  exactKeysAt(row, ['kind', 'component_id', 'link'], path);
  return {
    kind, component_id: stringAt(row.component_id, `${path}.component_id`),
    link: stringAt(row.link, `${path}.link`),
  };
}

function parseCollisionRuleState(value: unknown, path: string): ApplyCollisionRuleState | null {
  if (value === null) return null;
  const row = objectAt(value, path);
  exactKeysAt(row, ['rule', 'a', 'b'], path);
  return {
    rule: objectAt(row.rule, `${path}.rule`),
    a: arrayAt(row.a, `${path}.a`).map((item, index) => parseCollisionRuleMember(item, `${path}.a[${index}]`)),
    b: arrayAt(row.b, `${path}.b`).map((item, index) => parseCollisionRuleMember(item, `${path}.b[${index}]`)),
  };
}

function parseCollisionRuleChange(value: unknown, path: string): ApplyCollisionRuleChange {
  const row = objectAt(value, path);
  exactKeysAt(row, ['rule_id', 'change', 'now', 'was'], path);
  const change = oneOf(['added', 'removed', 'changed'] as const, row.change, `${path}.change`);
  const now = parseCollisionRuleState(row.now, `${path}.now`);
  const was = parseCollisionRuleState(row.was, `${path}.was`);
  if ((now === null) !== (change === 'removed') || (was === null) !== (change === 'added')) {
    return fail(path, 'now absent exactly when removed and was absent exactly when added');
  }
  return { rule_id: stringAt(row.rule_id, `${path}.rule_id`), change, now, was };
}

export function parseApplyResult(value: unknown, path = 'apply_result'): ApplyResult {
  const record = objectAt(value, path);
  const error = optionalApplyCodedError(record, 'error', path);
  return {
    outcome: oneOf(['succeeded', 'failed'] as const, record.outcome, `${path}.outcome`),
    components: parseApplyResultComponents(record.components, `${path}.components`),
    ...(error === undefined ? {} : { error }),
  };
}

/** An Apply's component rows: each affected component's state after it, or its failed step. */
export function parseApplyResultComponents(value: unknown, path: string): ApplyResult['components'] {
  return arrayAt(value, path).map((item, index) => {
    const at = `${path}[${index}]`;
    const row = objectAt(item, at);
    const rowError = optionalApplyCodedError(row, 'error', at);
    return {
      component_id: stringAt(row.component_id, `${at}.component_id`),
      disposition: oneOf(APPLY_DISPOSITIONS, row.disposition, `${at}.disposition`),
      ...(row.lane === undefined ? {} : { lane: parseLaneChange(row.lane, `${at}.lane`) }),
      // A removed component has no lifecycle after the Apply.
      ...(row.lifecycle_after === undefined || row.lifecycle_after === null ? {} : {
        lifecycle_after: oneOf(COMPONENT_LIFECYCLES, row.lifecycle_after, `${at}.lifecycle_after`),
      }),
      // This component's failed step (the Apply continued with the others).
      ...(rowError === undefined ? {} : { error: rowError }),
    };
  });
}

export function parseEffectiveValues(value: unknown, path = 'effective'): EffectiveValues {
  const record = objectAt(value, path);
  const fields = objectAt(record.fields, `${path}.fields`);
  return {
    fields: Object.fromEntries(Object.entries(fields).map(([key, item]) => {
      const row = objectAt(item, `${path}.fields.${key}`);
      if (!('value' in row) || !('default' in row)) fail(`${path}.fields.${key}`, 'an object with value and default');
      return [key, { value: row.value, default: row.default, set: booleanAt(row.set, `${path}.fields.${key}.set`) }];
    })),
  };
}
