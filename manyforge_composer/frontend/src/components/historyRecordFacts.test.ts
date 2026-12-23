import { describe, expect, it } from 'vitest';
import { historyRecordLines } from './historyRecordFacts';

const command = (subject: string, outcome: string, facts: object, more: object = {}) => historyRecordLines({
  component: 'manyforge.activity', eventType: 'command_finished',
  payload: { kind: 'command_finished', subject, outcome, error: null, command: { repeat_count: 1, ...facts }, ...more },
});

describe('what a History record says', () => {
  it('names a refused command, what it was for, why, and who asked', () => {
    expect(command('blackboard_write', 'refused', { key: 'speed', value: '0.5' }, {
      error: { code: 'unlisted_code', external_text: { text: 'no', cut: false } },
      caller: { transport: 'http', source_label: 'operator_ui', client_address: '192.168.1.7' },
    })).toEqual([
      'Set Program value: refused',
      'Key: speed · Value: 0.5',
      'unlisted_code · "no"',
      'Asked by operator ui (http, 192.168.1.7)',
    ]);
  });

  it('counts a run of identical refusals in its closing row', () => {
    expect(command('execute', 'refused', { repeat_count: 500, duration_ms: 2500 }))
      .toEqual(['Execute: refused 500 times more within 2.5 s']);
    expect(command('execute', 'refused', { duration_ms: 40 })).toEqual(['Execute: refused once more within 40 ms']);
  });

  it('says what happened to stored values', () => {
    expect(command('stored_values_dropped', 'succeeded', { keys: 'count, speed', key_count: 2 }))
      .toEqual(['Stored values not used: succeeded', 'Keys: count, speed']);
    expect(command('stored_values_save', 'succeeded', { failed_writes: 3, duration_ms: 4000 }))
      .toEqual(['Save stored values: succeeded after 4.0 s', 'Failed saves: 3']);
  });

  it('reads the rejected requests of a client and the refusals the Manager counted', () => {
    const payload = {
      source: '192.168.1.7', count: 12, window_start_ns: '1000000000', window_end_ns: '11000000000',
      first_rejection: { code: 'unlisted_code', producer: 'headless_api' },
    };
    expect(historyRecordLines({ component: 'manyforge.headless', eventType: 'requests_rejected', payload }))
      .toEqual(['12 requests rejected from 192.168.1.7 within 10.0 s', 'First: unlisted_code']);
    expect(historyRecordLines({
      component: 'manyforge.manager', eventType: 'requests_rejected', payload: { ...payload, source: 'observe_apply' },
    })[0]).toBe('Observe apply refused 12 times more within 10.0 s');
  });

  it('reads a cell latch and its end', () => {
    const latch = (journal: object) => historyRecordLines({
      component: 'manyforge.execution', eventType: 'cell_latch_changed', payload: { journal_payload: journal },
    });
    const causes = [{ component_id: 'arm', kind: 'offline', code: null }];
    expect(latch({ latched: true, causes, duration_ns: null })).toEqual(['Cell latched: arm offline']);
    expect(latch({ latched: false, causes, duration_ns: 3_200_000_000 }))
      .toEqual(['Cell latch cleared after 3.2 s: arm offline']);
  });

  it("reads the launcher's facts of the previous session", () => {
    expect(historyRecordLines({
      component: 'manyforge.workbench', eventType: 'previous_session_report', payload: {
        manager_exit: { exit_status: null, signal: 9 },
        launch_failure: { code: 'unlisted_code', external_text: { text: 'router', cut: false } },
        removed_files: { items: ['previous-runs/a'], count: 2 },
      },
    })).toEqual([
      'The Manager was ended by signal 9',
      'Launcher: unlisted_code · "router"',
      '2 earlier runs or History files removed for room: previous-runs/a, …',
    ]);
  });

  it('reads late Program ticks, a replanned path and a Manager failure with its process', () => {
    expect(historyRecordLines({
      component: 'manyforge.activity', eventType: 'program_run_event',
      payload: { run_event: { late_ticks: 3, longest_tick_ms: 31.4 }, error: null },
    })).toEqual(['3 Program ticks took longer than planned, the longest 31 ms']);
    expect(historyRecordLines({
      component: 'manyforge.execution', eventType: 'operation_prepared',
      payload: { journal_payload: { intent: { prepared_motion_diagnostics: [
        { replan_error: { code: 'unlisted_code', producer: 'kernel', details: {} } }, {},
      ] } } },
    })).toEqual(['First path rejected, planned again: unlisted_code']);
    expect(historyRecordLines({
      component: 'manyforge.manager', eventType: 'application_stop_incomplete',
      payload: { component_id: 'headless', pid: 42, error: { code: 'unlisted_code' } },
    })).toEqual(['Component headless · Process 42: unlisted_code']);
  });

  it('says nothing for a record it does not know', () => {
    expect(historyRecordLines({ component: 'x', eventType: 'new_kind', payload: { causes: 1, caller: 'y' } })).toEqual([]);
  });
});
