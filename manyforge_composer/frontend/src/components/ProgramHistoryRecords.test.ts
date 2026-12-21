import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';

import {
  parseHistorianEvent,
  parseProgramFlightRecorder,
  parseProgramNodeCounts,
} from '../api/parsers/historian';
import countsEvent from '../testFixtures/backendSnapshots/history-event.program-node-counts.json';
import recorderEvent from '../testFixtures/backendSnapshots/history-event.program-flight-recorder.json';
import type { HistorianDetail } from '../types/headless';
import { ExecutionHistoryPanel } from './ExecutionHistoryPanel';
import { FlightRecorderView } from './ProgramHistoryRecords';

// OD-455 test 11: History's count row and the failure capture's flight
// recorder, from History events the real producers wrote (the engine's
// History recorder and Headless's P4 reader; backend_snapshot_fixtures.py).

const SECTIONS: HistorianDetail['sections'] = {
  incident: { available: false, reason: 'not published', value: null },
  executionDigest: { available: false, reason: 'not published', value: null },
  blackboard: { available: false, reason: 'not published', value: null },
  latency: { available: false, reason: 'not published', value: null },
};

describe('OD-455 History rows', () => {
  it('parses a count row and shows its nodes as a table in the History detail', () => {
    const event = parseHistorianEvent(countsEvent, 'event');
    expect(event.eventType).toBe('program_node_counts');
    const counts = parseProgramNodeCounts(event.payload, 'event.payload');
    expect(counts.nodes.map((node) => [node.nodeInstanceId, node.nodeId, node.succeeded, node.failed])).toEqual([
      ['check_ready', 'logic.check_condition', 2, 1],
      ['count_up', 'logic.set_value', 2, 0],
    ]);
    expect([counts.succeeded, counts.failed]).toEqual([4, 1]);
    expect(event.payload.code).toBe('program_run_node_counts');
    const message = 'program node counts';
    const markup = renderToStaticMarkup(createElement(ExecutionHistoryPanel, {
      open: true,
      onClose: vi.fn(),
      events: [{
        id: event.eventId,
        sequence: 3,
        timestampNs: event.occurredAtNs,
        severity: event.severity,
        channel: event.component,
        message,
        type: event.eventType,
      }],
      selectedDetail: { schemaVersion: 'manyforge.historian_detail.v3', sequence: 3, event, sections: SECTIONS },
    }));
    expect(markup).toContain(`<strong>${message}</strong>`);
    expect(markup).toContain('<strong>Program node counts</strong>');
    expect(markup).toContain('aria-label="Instant node counts"');
    expect(markup).toContain('<td>count_up</td><td>logic.set_value</td><td>2</td><td>0</td>');
    expect(markup).toContain('<td>check_ready</td><td>logic.check_condition</td><td>2</td><td>1</td>');
  });

  it('shows a flight recorder\'s trigger, its attempts oldest first and its counts', () => {
    const event = parseHistorianEvent(recorderEvent, 'event');
    expect([event.eventType, event.severity]).toEqual(['program_flight_recorder', 'WARN']);
    const recorder = parseProgramFlightRecorder(event.payload, 'event.payload');
    expect(recorder.trigger).toMatchObject({ kind: 'stop', stopEventId: 12, nodeInstanceId: null, code: null });
    expect(recorder.attempts.map((attempt) => [attempt.nodeInstanceId, attempt.outcome, attempt.errorCode]))
      .toEqual([
        ['count_up', 'succeeded', null], ['check_ready', 'succeeded', null],
        ['count_up', 'succeeded', null], ['check_ready', 'succeeded', null],
        ['count_up', 'succeeded', null], ['check_ready', 'succeeded', null],
        ['check_ready', 'failed', 'program_node_failed'],
        ['check_ready', 'failed', 'program_node_failed'],
        ['count_up', 'succeeded', null],
        ['move_pick', 'interrupted', 'program_node_interrupted'],
      ]);
    expect(recorder.overwritten).toBe(0);
    expect([recorder.counts.succeeded, recorder.counts.failed, recorder.counts.parts]).toEqual([1, 0, 1]);
    const markup = renderToStaticMarkup(createElement(FlightRecorderView, { recorder }));
    expect(markup).toContain('<strong>Flight recorder at Stop</strong>');
    expect(markup).toContain('Stop 12');
    expect(markup).toContain('aria-label="Flight recorder attempts"');
    expect(markup).toContain('<td>move_pick</td><td>motion.move_to_pose</td><td>10</td><td>interrupted</td>');
    expect(markup).toContain('<td>program_node_interrupted</td>');
    expect(markup).toContain('1 succeeded; each node is in the count row saved with this flight recorder.');
    expect(markup).not.toContain('(cut)');
  });

  // OD-498 (e), W2-10: an error text History marked `truncated` shows "(cut)".
  it('shows "(cut)" for an error text marked truncated', () => {
    const event = parseHistorianEvent(recorderEvent, 'event');
    const payload = event.payload as { attempts: { error: Record<string, unknown> | null }[] };
    const attempts = payload.attempts.map((attempt) => (attempt.error === null
      ? attempt : { ...attempt, error: { ...attempt.error, truncated: true } }));
    const recorder = parseProgramFlightRecorder({ ...event.payload, attempts }, 'event.payload');
    expect(recorder.attempts.filter((attempt) => attempt.errorCut).map((attempt) => attempt.errorCode))
      .toEqual(['program_node_failed', 'program_node_failed', 'program_node_interrupted']);
    const markup = renderToStaticMarkup(createElement(FlightRecorderView, { recorder }));
    expect(markup).toContain('<td>program_node_interrupted <small class="muted" title="The recorded error text is cut at its byte limit.">(cut)</small></td>');
    const cut = { ...event, payload: { ...event.payload, error: { code: 'program_node_failed', message: 'x', truncated: true } } };
    const detail = renderToStaticMarkup(createElement(ExecutionHistoryPanel, {
      open: true,
      onClose: vi.fn(),
      events: [],
      selectedDetail: { schemaVersion: 'manyforge.historian_detail.v3', sequence: 3, event: cut, sections: SECTIONS },
    }));
    expect(detail).toContain('Error text <small class="muted"');
  });

  it('refuses a flight recorder of another format', () => {
    const event = parseHistorianEvent(recorderEvent, 'event');
    expect(() => parseProgramFlightRecorder({ ...event.payload, schema_version: 'manyforge.program_diagnostic.v5' }, 'p'))
      .toThrow(/manyforge.program_flight_recorder.v1/);
  });
});
