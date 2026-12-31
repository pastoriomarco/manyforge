import { typedErrorText } from '../state/componentPresentation';
import { describe, expect, it } from 'vitest';
import { failedMoveLines, historyRecordLines } from './historyRecordFacts';

const command = (subject: string, outcome: string, facts: object, more: object = {}) => historyRecordLines({
  component: 'manyforge.activity', eventType: 'command_finished',
  payload: { kind: 'command_finished', subject, outcome, error: null, command: { repeat_count: 1, ...facts }, ...more },
});

describe('what a History record says', () => {
  it('uses the same candidate pair in the recorded attempt as in the live notice', () => {
    expect(historyRecordLines({
      component: 'manyforge.program_runner', eventType: 'program_node_attempt_finished',
      payload: { error: { code: 'no_feasible_candidate',
        cause: { code: 'ik_failed', producer: 'planner', reason: 'native_ik_collision' },
        details: { collision_body_a: 'right jaw', collision_body_b: 'the occupancy map',
          classification: 'contact' } } },
    })).toEqual(['right jaw touches the occupancy map']);
  });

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

describe('failed motion detail', () => {
  const event = (attempt: object, subject = 'planning.plan_pick_sequence') => ({
    eventType: 'program_node_attempt_finished',
    payload: { outcome: 'failed', subject, attempt: { node_instance_id: 'pick.plan', ...attempt } },
  });

  it('uses the same recorded rule and path position in the warning and History', () => {
    const move = event({}, 'planning.plan_pick_sequence');
    const render = (details: Record<string, unknown>) => {
      const error = { code: 'no_feasible_candidate', details };
      const row = { component: 'manyforge.program_runner', ...move, payload: { ...move.payload, error } };
      expect(historyRecordLines(row)).toEqual([typedErrorText(error)]);
      return typedErrorText(error);
    };
    const contact = { classification: 'contact', collision_body_a: 'pad', collision_body_b: 'bin' };
    expect(render({ ...contact, contact_rule_violation: 'contact_before_terminal_window',
      collision_rule_id: 'pads_on_scene', checked_sample_index: '0', sample_fraction: 0.6187 }))
      .toBe('pad touches bin · contact before the allowed window · at 62% of the move · rule pads_on_scene');
    expect(render({ ...contact, contact_rule_violation: 'new_active_contact_after_clear_start' }))
      .toBe('pad touches bin · new contact during release');
    expect(render({ ...contact, contact_rule_violation: 'final_sample_not_separated', sample_fraction: 1 }))
      .toBe('pad touches bin · still touching at the end · at 100% of the move');
    expect(render({ contact_rule_violation: 'collision_validation_inconclusive', checked_sample_index: 2 }))
      .toBe('Collision check incomplete');
    for (const [reason, description] of [
      ['missing_signed_clearance', 'signed'], ['missing_contact_release_clearance', 'release'],
      ['missing_grasp_contact_clearance', 'grasp'],
    ]) {
      expect(render({ ...contact, contact_rule_violation: reason }))
        .toBe(`Collision check incomplete · ${description} clearance unavailable`);
    }
    expect(render({ ...contact, classification: 'clearance', checked_sample_index: 4 }))
      .toBe('pad is too close to bin');
    expect(render(contact)).toBe('pad touches bin');
  });

  it('explains the timed-out stage separately from the whole attempt and keeps pick numbering', () => {
    const timeout = (subject: string, details: Record<string, unknown>) => {
      const move = event({ duration_ms: 7500 }, subject);
      return { component: 'manyforge.program_runner', ...move, payload: { ...move.payload,
        error: { code: 'no_feasible_candidate', cause: { code: 'planning_timeout', producer: 'planner' }, details } } };
    };
    const place = timeout('planning.plan_place_sequence', {
      failure_stage: 'approach', planning_budget_ns: '2000000000', planning_elapsed_ns: 2100000000,
    });
    expect(historyRecordLines(place)).toEqual(['Planning above the drop point reached its 2.0 s limit (2.1 s elapsed)']);
    expect(typedErrorText(place.payload.error)).toBe(historyRecordLines(place)[0]);
    expect(typedErrorText({ ...place.payload.error, details: { failure_stage: 'approach', candidate_index: 0 } }))
      .toBe('Planning above the part timed out');
    expect(failedMoveLines(place)).toEqual(['pick.plan · attempt duration 7.5 s', 'approach']);
    const pick = timeout('planning.plan_pick_sequence', {
      failure_stage: 'descend', candidate_index: 3, planning_elapsed_ns: '850000000',
    });
    expect(historyRecordLines(pick)).toEqual(['Planning the descent to the part timed out (850 ms elapsed)']);
    expect(failedMoveLines(pick)).toContain('Candidate 3 · descend');
    expect(historyRecordLines(timeout('planning.plan_place_sequence', { failure_stage: 'retreat' })))
      .toEqual(['Planning the retreat from the drop point timed out']);
  });

  it('distinguishes the rejected candidate from the number searched and keeps the saved objects', () => {
    const pose = { position_m: { x_m: 0.3, y_m: -0.02, z_m: 0 } };
    expect(failedMoveLines(event({
      rejected_pose: { candidate_index: 1, stage: 'descend' },
      pick_evidence: { candidate_count: 8, attempted_count: 7, roll_deg: 0,
        target: { scene_resource_id: 'part.2', pose_in_cell: pose },
        blocker: { scene_resource_id: 'part.4', pose_in_cell: pose } },
    }))).toEqual(['pick.plan', 'Tried 7 of 8 candidates', 'Candidate 1 · descend · Slope matched',
      'Target part.2 · cell XYZ 300.0, -20.0, 0.0 mm', 'Blocked by part.4 · cell XYZ 300.0, -20.0, 0.0 mm']);
  });

  it('keeps model hashes and unitless positions out of the row and accepts a recorded zero', () => {
    const recorded = (positions: number[]) => failedMoveLines(event({
      applied_model: { graph_revision: 'graph-A', retained_bundle_id: 'bundle-B' },
      rejected_pose: { joints: {}, gripper_joints: { joint_names: ['drive'], positions_si: positions } },
    }));
    expect(recorded([0])).toEqual(['pick.plan']);
    expect(recorded([])).toContain('Gripper positions not recorded');
  });

  it('keeps older rows readable without guessing a direction or object position', () => {
    expect(failedMoveLines(event({ rejected_pose: { joints: {} } }, 'motion.move_to_pose')))
      .toEqual(['pick.plan', 'Gripper positions not recorded']);
    const move = event({ rejected_pose: { candidate_index: 0 } }, 'motion.move_to_pose');
    const withPair = (b: string) => failedMoveLines({ ...move, payload: { ...move.payload,
      error: { code: 'planning_failed', details: { collision_body_a: 'component/arm', collision_body_b: b } } } });
    expect(withPair('component/tool')).toEqual(['pick.plan']);
    expect(withPair('scene/part.5/shape/0')).toEqual(['pick.plan', 'Object position not recorded']);
    expect(failedMoveLines(event({}, 'motion.set_tcp'))).toEqual([]);
    expect(failedMoveLines(event({ pick_evidence: { straight_down: true } }))).toContain('Straight down');
    expect(failedMoveLines(event({ pick_evidence: { roll_deg: -5 } }))).toContain('Roll -5°');
  });
});
