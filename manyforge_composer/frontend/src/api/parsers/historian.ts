import type {
  HistorianEvent,
  HistorianEventSummary,
  HistorianDetail,
  HistorianPage,
  HistorianDiscovery,
  HistorianRetention,
  HistorianCapture,
  HistorianCapturePage,
  ProgramFlightRecorder,
  ProgramFlightRecorderTriggerKind,
  ProgramNodeCounts,
} from '../../types/headless';
import {
  allowedKeysAt,
  arrayAt,
  booleanAt,
  exactKeysAt,
  fail,
  integerAt,
  nonEmptyStringAt,
  nonnegativeInt64TextAt,
  nullableStringAt,
  objectAt,
  positiveIntegerAt,
  positiveIntegerTextAt,
  stringAt,
} from './shared';
import { isApplicationStartId } from '../applicationIdentity';

/** One History event (`historian_event.v3`) as a detail carries it. */
export function parseHistorianEvent(value: unknown, path: string): HistorianEvent {
  const record = objectAt(value, path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.historian_event.v3') {
    return fail(`${path}.schema_version`, 'manyforge.historian_event.v3');
  }
  return {
    schemaVersion,
    eventId: stringAt(record.event_id, `${path}.event_id`),
    component: stringAt(record.component, `${path}.component`),
    eventType: stringAt(record.event_type, `${path}.event_type`),
    severity: stringAt(record.severity, `${path}.severity`) as 'error',
    occurredAtNs: nonnegativeInt64TextAt(
      record.occurred_at_ns,
      `${path}.occurred_at_ns`,
    ),
    occurredAtWall: stringAt(
      record.occurred_at_wall,
      `${path}.occurred_at_wall`,
    ),
    payload: objectAt(record.payload, `${path}.payload`),
  };
}

const NODE_ATTEMPT_OUTCOMES = [
  'succeeded', 'failed', 'interrupted', 'stopped', 'preempted', 'stopped_by_earlier_failure', 'not_started',
] as const;

function parseHistorianEventSummary(
  value: unknown,
  path: string,
): HistorianEventSummary {
  const record = objectAt(value, path);
  allowedKeysAt(record, [
    'component',
    'condition_id',
    'event_id',
    'event_type',
    'occurred_at_ns',
    'occurred_at_wall',
    'operation_id',
    'program_run_id',
    'schema_version',
    'severity',
    'condition_severity',
    'occurred_at_utc_ns',
    'clock_owner',
    'wall_clock_regressed',
  ], ['code', 'reason', 'subject', 'outcome'], path);
  const schemaVersion = stringAt(record.schema_version, `${path}.schema_version`);
  if (schemaVersion !== 'manyforge.historian_event_summary.v4') {
    return fail(`${path}.schema_version`, 'manyforge.historian_event_summary.v4');
  }
  return {
    schemaVersion,
    eventId: stringAt(record.event_id, `${path}.event_id`),
    component: stringAt(record.component, `${path}.component`),
    eventType: stringAt(record.event_type, `${path}.event_type`),
    severity: stringAt(record.severity, `${path}.severity`),
    occurredAtNs: nonnegativeInt64TextAt(
      record.occurred_at_ns,
      `${path}.occurred_at_ns`,
    ),
    occurredAtWall: stringAt(record.occurred_at_wall, `${path}.occurred_at_wall`),
    // The summary carries both ids as decimal text (ManagerHistoryEventSummary).
    programRunId: record.program_run_id === null
      ? null : positiveIntegerTextAt(record.program_run_id, `${path}.program_run_id`),
    operationId: record.operation_id === null
      ? null : positiveIntegerTextAt(record.operation_id, `${path}.operation_id`),
    conditionId: nullableStringAt(record.condition_id, `${path}.condition_id`),
    conditionSeverity: stringAt(record.condition_severity, `${path}.condition_severity`),
    occurredAtUtcNs: record.occurred_at_utc_ns === null ? null : nonnegativeInt64TextAt(record.occurred_at_utc_ns, `${path}.occurred_at_utc_ns`),
    clockOwner: nullableStringAt(record.clock_owner, `${path}.clock_owner`),
    wallClockRegressed: booleanAt(record.wall_clock_regressed, `${path}.wall_clock_regressed`),
    ...(record.code === undefined ? {} : { code: nonEmptyStringAt(record.code, `${path}.code`) }),
    ...(record.reason === undefined ? {} : { reason: nonEmptyStringAt(record.reason, `${path}.reason`) }),
    ...(record.subject === undefined ? {} : { subject: nonEmptyStringAt(record.subject, `${path}.subject`) }),
    ...(record.outcome === undefined ? {} : { outcome: oneOf(record.outcome, NODE_ATTEMPT_OUTCOMES, `${path}.outcome`) }),
  };
}

const RETENTION_PARTITIONS = ['routine', 'important', 'node_attempts', 'change_log', 'signal_recordings'] as const;

function parseHistorianRetention(value: unknown): HistorianRetention | null {
  if (value === null) return null;
  const path = 'history.retention';
  const record = objectAt(value, path);
  exactKeysAt(record, ['schema_version', 'partitions', 'captures', 'database_page_byte_limit', 'duration_guaranteed', 'prior_pruning_known', 'older_history_files'], path);
  if (record.schema_version !== 'manyforge.historian_retention.v6' || record.duration_guaranteed !== false) {
    return fail(path, 'the bounded local retention v6 profile');
  }
  const partitions = arrayAt(record.partitions, `${path}.partitions`);
  if (partitions.length !== RETENTION_PARTITIONS.length) return fail(path, 'routine, important, node attempt, change log and signal recording retention partitions');
  const captures = objectAt(record.captures, `${path}.captures`);
  exactKeysAt(captures, ['live_count', 'open_count', 'protected_count', 'protected_bytes', 'live_capture_limit', 'protected_byte_limit', 'retired_count', 'released_rows', 'released_bytes', 'last_retired_capture_id'], `${path}.captures`);
  const captureScalar = (key: string) => nonnegativeInt64TextAt(captures[key], `${path}.captures.${key}`);
  return {
    schemaVersion: record.schema_version,
    captures: {
      liveCount: captureScalar('live_count'),
      openCount: captureScalar('open_count'),
      protectedCount: captureScalar('protected_count'),
      protectedBytes: captureScalar('protected_bytes'),
      liveCaptureLimit: captureScalar('live_capture_limit'),
      protectedByteLimit: captureScalar('protected_byte_limit'),
      retiredCount: captureScalar('retired_count'),
      releasedRows: captureScalar('released_rows'),
      releasedBytes: captureScalar('released_bytes'),
      lastRetiredCaptureId: captures.last_retired_capture_id === null
        ? null : captureScalar('last_retired_capture_id'),
    },
    databasePageByteLimit: nonnegativeInt64TextAt(record.database_page_byte_limit, `${path}.database_page_byte_limit`),
    durationGuaranteed: false,
    priorPruningKnown: booleanAt(record.prior_pruning_known, `${path}.prior_pruning_known`),
    olderHistoryFiles: arrayAt(record.older_history_files, `${path}.older_history_files`).map((value, index) => {
      const filePath = `${path}.older_history_files[${index}]`;
      const file = objectAt(value, filePath);
      exactKeysAt(file, ['file_name', 'format'], filePath);
      return {
        fileName: stringAt(file.file_name, `${filePath}.file_name`),
        format: file.format === null ? null : nonnegativeInt64TextAt(file.format, `${filePath}.format`),
      };
    }),
    partitions: partitions.map((value, index) => {
      const partPath = `${path}.partitions[${index}]`;
      const part = objectAt(value, partPath);
      exactKeysAt(part, ['partition', 'retained_count', 'retained_bytes', 'pruned_count', 'pruned_bytes', 'record_byte_limit', 'last_pruned_sequence', 'unknown_time_count', 'regressed_time_count', 'loss_counter_saturated', 'first_recorded_utc_ns', 'last_recorded_utc_ns'], partPath);
      const partition = RETENTION_PARTITIONS[index];
      if (part.partition !== partition) return fail(partPath, partition);
      const scalar = (key: string) => nonnegativeInt64TextAt(part[key], `${partPath}.${key}`);
      const nullable = (key: string) => part[key] === null ? null : scalar(key);
      return {
        partition, retainedCount: scalar('retained_count'), retainedBytes: scalar('retained_bytes'),
        prunedCount: scalar('pruned_count'), prunedBytes: scalar('pruned_bytes'),
        recordByteLimit: scalar('record_byte_limit'),
        lastPrunedSequence: nullable('last_pruned_sequence'), unknownTimeCount: scalar('unknown_time_count'),
        regressedTimeCount: scalar('regressed_time_count'),
        lossCounterSaturated: booleanAt(part.loss_counter_saturated, `${partPath}.loss_counter_saturated`),
        firstRecordedUtcNs: nullable('first_recorded_utc_ns'), lastRecordedUtcNs: nullable('last_recorded_utc_ns'),
      };
    }),
  };
}

const CAPTURE_STATES = ['open', 'closed', 'truncated', 'closed_by_restart'] as const;
const CAPTURE_CLOSE_REASONS = ['tail_rows', 'tail_duration', 'capture_bytes', 'restart'] as const;
const CAPTURE_PRECEDING_LIMITS = ['rows', 'bytes', 'history_start', 'pruned'] as const;
const CAPTURE_UNCERTAINTY = [
  'context_pruned_before_capture',
  'context_sequence_gap',
  'writer_delivery_loss_before_capture',
  'writer_delivery_loss_during_capture',
  'context_spans_writer_restart',
  'tail_interrupted_by_restart',
] as const;

function oneOf<T extends string>(value: unknown, allowed: readonly T[], path: string): T {
  const text = stringAt(value, path);
  return (allowed as readonly string[]).includes(text)
    ? text as T
    : fail(path, allowed.join(' | '));
}

function parseHistorianCapture(value: unknown, path: string): HistorianCapture {
  const record = objectAt(value, path);
  exactKeysAt(record, [
    'capture_id', 'state', 'close_reason', 'closure_recorded', 'first_sequence', 'trigger_sequence',
    'last_sequence', 'trigger_event_id', 'trigger', 'opened_at_utc_ns', 'preceding_rows',
    'preceding_limit', 'tail_rows', 'capture_bytes', 'trigger_count', 'recorded_triggers',
    'unrecorded_trigger_count', 'retained_rows', 'missing_sequences', 'writer_delivery_loss_before',
    'writer_delivery_loss_during', 'coverage', 'uncertainty', 'contents',
  ], path);
  const count = (key: string) => {
    const number = integerAt(record[key], `${path}.${key}`);
    return number < 0 ? fail(`${path}.${key}`, 'a nonnegative count') : number;
  };
  const trigger = record.trigger === null ? null : objectAt(record.trigger, `${path}.trigger`);
  const triggerText = (key: string) => trigger === null || trigger[key] === undefined || trigger[key] === null
    ? null : stringAt(trigger[key], `${path}.trigger.${key}`);
  const firstSequence = positiveIntegerAt(record.first_sequence, `${path}.first_sequence`);
  const triggerSequence = positiveIntegerAt(record.trigger_sequence, `${path}.trigger_sequence`);
  const lastSequence = positiveIntegerAt(record.last_sequence, `${path}.last_sequence`);
  if (!(firstSequence <= triggerSequence && triggerSequence <= lastSequence)) {
    return fail(path, 'first <= trigger <= last sequence');
  }
  const uncertainty = arrayAt(record.uncertainty, `${path}.uncertainty`)
    .map((item, index) => oneOf(item, CAPTURE_UNCERTAINTY, `${path}.uncertainty[${index}]`));
  const coverage = oneOf(record.coverage, ['complete', 'uncertain'] as const, `${path}.coverage`);
  if ((coverage === 'complete') !== (uncertainty.length === 0)) {
    return fail(`${path}.coverage`, 'complete only without uncertainty');
  }
  if (record.contents !== 'retained_event_context') return fail(`${path}.contents`, 'retained_event_context');
  return {
    captureId: nonnegativeInt64TextAt(record.capture_id, `${path}.capture_id`),
    state: oneOf(record.state, CAPTURE_STATES, `${path}.state`),
    closeReason: record.close_reason === null
      ? null : oneOf(record.close_reason, CAPTURE_CLOSE_REASONS, `${path}.close_reason`),
    closureRecorded: booleanAt(record.closure_recorded, `${path}.closure_recorded`),
    firstSequence,
    triggerSequence,
    lastSequence,
    triggerEventId: stringAt(record.trigger_event_id, `${path}.trigger_event_id`),
    trigger: trigger === null ? null : {
      eventType: triggerText('event_type'),
      component: triggerText('component'),
      conditionSeverity: triggerText('condition_severity'),
      message: triggerText('message'),
    },
    openedAtUtcNs: record.opened_at_utc_ns === null
      ? null : nonnegativeInt64TextAt(record.opened_at_utc_ns, `${path}.opened_at_utc_ns`),
    precedingRows: count('preceding_rows'),
    precedingLimit: oneOf(record.preceding_limit, CAPTURE_PRECEDING_LIMITS, `${path}.preceding_limit`),
    tailRows: count('tail_rows'),
    captureBytes: nonnegativeInt64TextAt(record.capture_bytes, `${path}.capture_bytes`),
    triggerCount: count('trigger_count'),
    recordedTriggers: arrayAt(record.recorded_triggers, `${path}.recorded_triggers`).map((item, index) => {
      const triggerPath = `${path}.recorded_triggers[${index}]`;
      const row = objectAt(item, triggerPath);
      exactKeysAt(row, ['sequence', 'event_id'], triggerPath);
      return {
        sequence: positiveIntegerAt(row.sequence, `${triggerPath}.sequence`),
        eventId: stringAt(row.event_id, `${triggerPath}.event_id`),
      };
    }),
    unrecordedTriggerCount: count('unrecorded_trigger_count'),
    retainedRows: count('retained_rows'),
    missingSequences: count('missing_sequences'),
    writerDeliveryLossBefore: count('writer_delivery_loss_before'),
    writerDeliveryLossDuring: count('writer_delivery_loss_during'),
    coverage,
    uncertainty,
    contents: 'retained_event_context',
  };
}

export function parseHistorianCapturePage(value: unknown): HistorianCapturePage {
  const path = 'history.captures';
  const record = objectAt(value, path);
  exactKeysAt(record, ['schema_version', 'captures', 'truncated', 'next_before_capture_id', 'retention'], path);
  if (record.schema_version !== 'manyforge.historian_capture_page.v1') {
    return fail(`${path}.schema_version`, 'manyforge.historian_capture_page.v1');
  }
  const captures = arrayAt(record.captures, `${path}.captures`);
  if (captures.length > 32) return fail(`${path}.captures`, 'at most 32 captures');
  const parsed = captures.map((item, index) => parseHistorianCapture(item, `${path}.captures[${index}]`));
  const truncated = booleanAt(record.truncated, `${path}.truncated`);
  const next = record.next_before_capture_id === null
    ? null : nonnegativeInt64TextAt(record.next_before_capture_id, `${path}.next_before_capture_id`);
  if (next !== (truncated ? parsed.at(-1)?.captureId ?? null : null)) {
    return fail(`${path}.next_before_capture_id`, 'the last returned capture when truncated');
  }
  const retention = parseHistorianRetention(record.retention);
  if (retention === null) return fail(`${path}.retention`, 'retention coverage');
  return {
    schemaVersion: record.schema_version,
    captures: parsed,
    truncated,
    nextBeforeCaptureId: next,
    retention,
  };
}

export function parseHistorianDiscovery(value: unknown): HistorianDiscovery {
  const record = objectAt(value, 'history.discovery');
  exactKeysAt(record, ['schema_version', 'kind', 'values', 'truncated', 'next_after'], 'history.discovery');
  if (record.schema_version !== 'manyforge.historian_discovery.v1') return fail('history.discovery.schema_version', 'manyforge.historian_discovery.v1');
  const kind = stringAt(record.kind, 'history.discovery.kind');
  if (kind !== 'program_run_id' && kind !== 'component' && kind !== 'channel' && kind !== 'event_type'
    && kind !== 'application_start_id') return fail('history.discovery.kind', 'a declared discovery kind');
  const values = arrayAt(record.values, 'history.discovery.values').map((value) => stringAt(value, 'history.discovery.value'));
  if (values.length > 32 || new Set(values).size !== values.length || values.some((value) => !value || new TextEncoder().encode(value).length > 1024 || value !== value.normalize('NFC'))) return fail('history.discovery.values', 'at most 32 unique nonempty NFC values of at most 1024 bytes');
  const truncated = booleanAt(record.truncated, 'history.discovery.truncated');
  const nextAfter = record.next_after === null ? null : stringAt(record.next_after, 'history.discovery.next_after');
  if ((truncated && values.length === 0) || nextAfter !== (truncated ? values.at(-1) : null)) return fail('history.discovery.next_after', 'an advancing exact cursor');
  return { schemaVersion: record.schema_version, kind, values, truncated, nextAfter };
}

export function parseHistorianPage(value: unknown): HistorianPage {
  const record = objectAt(value, 'history');
  exactKeysAt(record, [
    'events',
    'next_before_sequence', 'next_after_sequence', 'oldest_kept_sequence', 'gap',
    'schema_version',
    'truncated',
    'time_window',
    'retention',
  ], 'history');
  const schemaVersion = stringAt(record.schema_version, 'history.schema_version');
  if (schemaVersion !== 'manyforge.historian_summary_page.v3') {
    return fail('history.schema_version', 'manyforge.historian_summary_page.v3');
  }
  const window = objectAt(record.time_window, 'history.time_window');
  exactKeysAt(window, ['start_utc_ns', 'end_utc_ns'], 'history.time_window');
  if (record.gap !== null && record.gap !== 'history_cursor_expired') {
    return fail('history.gap', 'history_cursor_expired or null');
  }
  const events = arrayAt(record.events, 'history.events');
  if (events.length > 32) return fail('history.events', 'at most 32 summary rows');
  return {
    schemaVersion,
    events: events.map((value, index) => {
      const stored = objectAt(value, `history.events[${index}]`);
      exactKeysAt(stored, ['application_start_id', 'event', 'sequence'], `history.events[${index}]`);
      const applicationStartId = stringAt(
        stored.application_start_id,
        `history.events[${index}].application_start_id`,
      );
      if (!isApplicationStartId(applicationStartId)) {
        return fail(`history.events[${index}].application_start_id`, '16 lowercase hexadecimal characters');
      }
      return {
        applicationStartId,
        sequence: positiveIntegerAt(
          stored.sequence,
          `history.events[${index}].sequence`,
        ),
        event: parseHistorianEventSummary(
          stored.event,
          `history.events[${index}].event`,
        ),
      };
    }),
    gap: record.gap,
    oldestKeptSequence: record.oldest_kept_sequence === null ? null
      : positiveIntegerAt(record.oldest_kept_sequence, 'history.oldest_kept_sequence'),
    nextAfterSequence: record.next_after_sequence === null ? null
      : positiveIntegerAt(record.next_after_sequence, 'history.next_after_sequence'),
    nextBeforeSequence: record.next_before_sequence === null
      ? null
      : positiveIntegerAt(
          record.next_before_sequence,
          'history.next_before_sequence',
        ),
    truncated: booleanAt(record.truncated, 'history.truncated'),
    timeWindow: {
      startUtcNs: window.start_utc_ns === null ? null : nonnegativeInt64TextAt(window.start_utc_ns, 'history.time_window.start_utc_ns'),
      endUtcNs: window.end_utc_ns === null ? null : nonnegativeInt64TextAt(window.end_utc_ns, 'history.time_window.end_utc_ns'),
    },
    retention: parseHistorianRetention(record.retention),
  };
}

function historianDetailSectionAt(
  value: unknown,
  path: string,
): HistorianDetail['sections']['incident'] {
  const record = objectAt(value, path);
  exactKeysAt(record, ['available', 'reason', 'value'], path);
  const available = booleanAt(record.available, `${path}.available`);
  const reason = record.reason === null ? null : stringAt(record.reason, `${path}.reason`);
  if (available === (reason !== null) || available === (record.value === null)) {
    return fail(path, 'one consistent available/reason/value union');
  }
  return { available, reason, value: record.value };
}

export function parseHistorianDetail(value: unknown): HistorianDetail {
  const record = objectAt(value, 'historyDetail');
  exactKeysAt(record, ['event', 'schema_version', 'sections', 'sequence'], 'historyDetail');
  const schemaVersion = stringAt(record.schema_version, 'historyDetail.schema_version');
  if (schemaVersion !== 'manyforge.historian_detail.v3') {
    return fail('historyDetail.schema_version', 'manyforge.historian_detail.v3');
  }
  const sections = objectAt(record.sections, 'historyDetail.sections');
  exactKeysAt(
    sections,
    ['blackboard', 'execution_digest', 'incident', 'latency'],
    'historyDetail.sections',
  );
  return {
    schemaVersion,
    sequence: positiveIntegerAt(record.sequence, 'historyDetail.sequence'),
    event: parseHistorianEvent(record.event, 'historyDetail.event'),
    sections: {
      incident: historianDetailSectionAt(sections.incident, 'historyDetail.sections.incident'),
      executionDigest: historianDetailSectionAt(
        sections.execution_digest,
        'historyDetail.sections.execution_digest',
      ),
      blackboard: historianDetailSectionAt(
        sections.blackboard,
        'historyDetail.sections.blackboard',
      ),
      latency: historianDetailSectionAt(sections.latency, 'historyDetail.sections.latency'),
    },
  };
}

/** An RFC 3339 wall time (`2026-11-24T10:01:02.100000+00:00`) as UTC nanoseconds text. */
function wallUtcNsAt(value: unknown, path: string): string {
  const text = stringAt(value, path);
  const match = /^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(?:\.(\d{1,9}))?(Z|[+-]\d{2}:\d{2})$/.exec(text);
  const ms = match === null ? Number.NaN : Date.parse(`${match[1]}${match[3]}`);
  if (match === null || !Number.isFinite(ms)) return fail(path, 'an RFC 3339 time');
  return String(BigInt(ms) * 1_000_000n + BigInt((match[2] ?? '').padEnd(9, '0')));
}

/** The `window`, `nodes` and `totals` of OD-455's counts (a count row's payload or a flight recorder's `counts`). */
export function parseProgramNodeCounts(value: unknown, path: string): ProgramNodeCounts {
  const record = objectAt(value, path);
  const window = objectAt(record.window, `${path}.window`);
  const totals = objectAt(record.totals, `${path}.totals`);
  return {
    fromUtcNs: wallUtcNsAt(window.from_wall, `${path}.window.from_wall`),
    toUtcNs: wallUtcNsAt(window.to_wall, `${path}.window.to_wall`),
    nodes: arrayAt(record.nodes, `${path}.nodes`).map((item, index) => {
      const nodePath = `${path}.nodes[${index}]`;
      const node = objectAt(item, nodePath);
      return {
        nodeInstanceId: stringAt(node.node_instance_id, `${nodePath}.node_instance_id`),
        nodeId: stringAt(node.node_id, `${nodePath}.node_id`),
        succeeded: integerAt(node.succeeded, `${nodePath}.succeeded`),
        failed: integerAt(node.failed, `${nodePath}.failed`),
        firstFinishedUtcNs: wallUtcNsAt(node.first_finished_wall, `${nodePath}.first_finished_wall`),
        lastFinishedUtcNs: wallUtcNsAt(node.last_finished_wall, `${nodePath}.last_finished_wall`),
      };
    }),
    succeeded: integerAt(totals.succeeded, `${path}.totals.succeeded`),
    failed: integerAt(totals.failed, `${path}.totals.failed`),
  };
}

const FLIGHT_RECORDER_TRIGGERS: readonly ProgramFlightRecorderTriggerKind[] = [
  'run_failed', 'failure_pause', 'stop', 'halt', 'cell_latched',
];

/** A `program_flight_recorder` event's payload (OD-455). */
export function parseProgramFlightRecorder(value: unknown, path: string): ProgramFlightRecorder {
  const record = objectAt(value, path);
  if (record.schema_version !== 'manyforge.program_flight_recorder.v1') {
    return fail(`${path}.schema_version`, 'manyforge.program_flight_recorder.v1');
  }
  const trigger = objectAt(record.trigger, `${path}.trigger`);
  const nullableInteger = (item: unknown, itemPath: string) => (
    item === null ? null : positiveIntegerAt(item, itemPath));
  return {
    programRunId: positiveIntegerAt(record.program_run_id, `${path}.program_run_id`),
    trigger: {
      kind: oneOf(trigger.kind, FLIGHT_RECORDER_TRIGGERS, `${path}.trigger.kind`),
      atUtcNs: wallUtcNsAt(trigger.at_wall, `${path}.trigger.at_wall`),
      nodeInstanceId: nullableStringAt(trigger.node_instance_id, `${path}.trigger.node_instance_id`),
      nodeAttemptId: nullableInteger(trigger.node_attempt_id, `${path}.trigger.node_attempt_id`),
      stopEventId: nullableInteger(trigger.stop_event_id, `${path}.trigger.stop_event_id`),
      code: nullableStringAt(trigger.code, `${path}.trigger.code`),
    },
    attempts: arrayAt(record.attempts, `${path}.attempts`).map((item, index) => {
      const attemptPath = `${path}.attempts[${index}]`;
      const attempt = objectAt(item, attemptPath);
      const error = attempt.error === null ? null : objectAt(attempt.error, `${attemptPath}.error`);
      return {
        nodeInstanceId: stringAt(attempt.node_instance_id, `${attemptPath}.node_instance_id`),
        nodeId: stringAt(attempt.node_id, `${attemptPath}.node_id`),
        nodeAttemptId: positiveIntegerAt(attempt.node_attempt_id, `${attemptPath}.node_attempt_id`),
        outcome: stringAt(attempt.outcome, `${attemptPath}.outcome`),
        startedUtcNs: wallUtcNsAt(attempt.started_at_wall, `${attemptPath}.started_at_wall`),
        finishedUtcNs: wallUtcNsAt(attempt.finished_at_wall, `${attemptPath}.finished_at_wall`),
        errorCode: error === null ? null : stringAt(error.code, `${attemptPath}.error.code`),
        // OD-498 (e): History marks a cut error text `truncated: true`.
        errorCut: error !== null && error.truncated === true,
      };
    }),
    overwritten: integerAt(record.overwritten, `${path}.overwritten`),
    counts: (() => {
      const counts = objectAt(record.counts, `${path}.counts`);
      exactKeysAt(counts, ['window', 'totals', 'parts'], `${path}.counts`);
      const window = objectAt(counts.window, `${path}.counts.window`);
      const totals = objectAt(counts.totals, `${path}.counts.totals`);
      return {
        fromUtcNs: wallUtcNsAt(window.from_wall, `${path}.counts.window.from_wall`),
        toUtcNs: wallUtcNsAt(window.to_wall, `${path}.counts.window.to_wall`),
        succeeded: integerAt(totals.succeeded, `${path}.counts.totals.succeeded`),
        failed: integerAt(totals.failed, `${path}.counts.totals.failed`),
        parts: integerAt(counts.parts, `${path}.counts.parts`),
      };
    })(),
  };
}
