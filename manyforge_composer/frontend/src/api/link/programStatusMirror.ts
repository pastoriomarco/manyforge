/**
 * The browser's copy of the Program status (C8 consumer): the P2 snapshot,
 * then each P2 delta applied in order, as p2.fbs section 6 states the rules
 * (OD-470 (f), (w), (bb), (br)). The mirror holds today's `program_cycle`
 * JSON (control state v7, P2ProgramCycle's canonical-JSON view). The same
 * parseProgramCycleStatus parser reads the mirror and full cycle reads.
 *
 * Input: the snapshot and delta tables as their canonical-JSON views
 * (linkJson.ts tableJson of P2Snapshot / P2Delta).
 */

import type { JsonValue } from '../../types/api';
import type { JsonObject, ProblemKindName } from './linkJson';

/** The newest audit events a projection keeps (P2RuntimeControls.audit capacity, RO:3503). */
const AUDIT_KEPT = 256;
/** P2CycleScalars members the P2 stream carries for the Manager only: the
 * `program_cycle` views leave them out (p2.fbs P2CycleScalars). */
const MANAGER_ONLY_CYCLE_MEMBERS = ['accepted_reset', 'claimed_program_run_id'];

/**
 * A frame the mirror cannot apply: the stream is out of order or malformed.
 * The typed reason and where (`table`: the P2 frame table being applied,
 * `member`: the member it names; C19, as LinkJsonError). It carries no text.
 */
export class ProgramStatusMirrorError extends Error {
  readonly problem: ProblemKindName;
  readonly table: string;
  readonly member: string;

  constructor(problem: ProblemKindName, table: string, member: string) {
    super(`${problem} at ${table}.${member}`);
    this.problem = problem;
    this.table = table;
    this.member = member;
  }
}


export interface ProgramStatusUpdate {
  /** Today's `program_cycle` at this publication point: the mirror's own
   * object, changed in place by the next frame, so it is parsed
   * (parseProgramCycleStatus) on receipt and not kept. */
  programCycle: JsonObject;
  /** `node_progress` when only wait values changed, else `critical` (a snapshot is critical). */
  eventClass: 'critical' | 'node_progress';
}

function fail(problem: ProblemKindName, member: string): never {
  throw new ProgramStatusMirrorError(problem, '', member);
}

function object(value: JsonValue | undefined, what: string): JsonObject {
  return value !== null && typeof value === 'object' && !Array.isArray(value)
    ? value : fail('wrong_type', what);
}

function array(value: JsonValue | undefined, what: string): JsonValue[] {
  return Array.isArray(value) ? value : fail('wrong_type', what);
}

function set(target: JsonObject, key: string, value: JsonValue): void {
  Object.defineProperty(target, key, { value, enumerable: true, writable: true, configurable: true });
}

export class ProgramStatusMirror {
  private cycle: JsonObject | null = null;
  /** The run's node ids by rank (P2RunOpened.node_ids / P2Snapshot.node_ids). */
  private nodeIds: string[] = [];

  /** The state on connect: replaces everything held. */
  snapshot(snapshot: JsonObject): ProgramStatusUpdate {
    return this.within('P2Snapshot', () => this.applySnapshot(snapshot));
  }

  /** `apply`'s refusals name the P2 frame table being applied. */
  private within<T>(table: string, apply: () => T): T {
    try {
      return apply();
    } catch (error) {
      if (error instanceof ProgramStatusMirrorError && error.table === '') {
        throw new ProgramStatusMirrorError(error.problem, table, error.member);
      }
      throw error;
    }
  }

  private applySnapshot(snapshot: JsonObject): ProgramStatusUpdate {
    const cycle = object(snapshot.program_cycle, 'program_cycle');
    const nodeIds = snapshot.node_ids;
    if ((cycle.run === null) !== (nodeIds === undefined)) {
      fail('invalid_value', 'node_ids');
    }
    this.nodeIds = nodeIds === undefined ? [] : array(nodeIds, 'node_ids').map((id) => (
      typeof id === 'string' ? id : fail('wrong_type', 'node_ids')));
    for (const member of MANAGER_ONLY_CYCLE_MEMBERS) delete cycle[member];
    this.cycle = cycle;
    return { programCycle: cycle, eventClass: 'critical' };
  }

  /** One publication point's changes, after the snapshot, in order. */
  delta(delta: JsonObject): ProgramStatusUpdate {
    return this.within('P2Delta', () => this.applyDelta(delta));
  }

  private applyDelta(delta: JsonObject): ProgramStatusUpdate {
    // The stream is ordered and lossless (C22, OD-509): no sequence check.
    const cycle = this.cycle ?? fail('unavailable', 'program_cycle');
    if (delta.cycle !== undefined) {
      // Replaces the cycle section (its members sit in program_cycle).
      for (const [key, value] of Object.entries(object(delta.cycle, 'cycle'))) set(cycle, key, value);
      for (const member of MANAGER_ONLY_CYCLE_MEMBERS) delete cycle[member];
    }
    if (delta.run !== undefined) this.applyRun(cycle, object(delta.run, 'run'));
    const eventClass = delta.event_class === 'node_progress' ? 'node_progress' : 'critical';
    return { programCycle: cycle, eventClass };
  }

  private applyRun(cycle: JsonObject, change: JsonObject): void {
    switch (change.kind) {
      case 'opened':
        this.nodeIds = array(change.node_ids, 'node_ids').map((id) => (
          typeof id === 'string' ? id : fail('wrong_type', 'node_ids')));
        set(cycle, 'run', object(change.run, 'run'));
        set(cycle, 'runtime_controls', object(change.runtime_controls, 'runtime_controls'));
        break;
      case 'closed':
        this.nodeIds = [];
        set(cycle, 'run', null);
        set(cycle, 'runtime_controls', null);
        break;
      case 'changed':
        this.applyChanges(
          object(cycle.run, 'run'),
          object(cycle.runtime_controls, 'runtime_controls'),
          change,
        );
        break;
      default:
        fail('invalid_value', 'kind');
    }
    // The five copies equal their sources (CO:2331-2343).
    const run = cycle.run as JsonObject | null;
    const projection = cycle.runtime_controls as JsonObject | null;
    set(cycle, 'run_revision', run === null ? null : run.run_revision ?? null);
    set(cycle, 'node_status_revision', run === null ? null : run.node_status_revision ?? null);
    set(cycle, 'run_end', run === null ? null : run.run_end ?? null);
    set(cycle, 'runtime_control_revision', projection === null ? null
      : object(projection.runtime_controls, 'runtime_controls').runtime_control_revision ?? null);
    set(cycle, 'recovery_offer', projection === null ? null : projection.recovery_offer ?? null);
  }

  private node(rank: JsonValue | undefined): string {
    return typeof rank === 'number' && this.nodeIds[rank] !== undefined
      ? this.nodeIds[rank]! : fail('unknown_reference', 'node_ids');
  }

  /** P2RunChanges: every member absent when unchanged. */
  private applyChanges(run: JsonObject, projection: JsonObject, changes: JsonObject): void {
    const controls = object(projection.runtime_controls, 'runtime_controls');
    if (changes.scalars !== undefined) {
      // Replaces the run's scalars; the projection keeps a copy of run_revision.
      for (const [key, value] of Object.entries(object(changes.scalars, 'scalars'))) set(run, key, value);
      set(projection, 'run_revision', run.run_revision ?? null);
    }
    if (changes.outcome !== undefined) {
      for (const [key, value] of Object.entries(object(changes.outcome, 'outcome'))) set(run, key, value);
    }
    if (changes.node_statuses !== undefined) {
      const statuses = object(run.node_statuses, 'node_statuses');
      const details = object(run.node_io_write_details, 'node_io_write_details');
      for (const row of array(changes.node_statuses, 'node_statuses')) {
        const entry = object(row, 'node_statuses');
        const node = this.node(entry.node);
        set(statuses, node, entry.status ?? null);
        if (entry.io_write_details === undefined) delete details[node];
        else set(details, node, array(entry.io_write_details, 'io_write_details'));
      }
    }
    // Sets, then removes.
    const keyed = (member: string, sets: string, removed: string, valueOf: (entry: JsonObject) => JsonValue) => {
      const target = object(run[member], member);
      for (const row of changes[sets] === undefined ? [] : array(changes[sets], sets)) {
        const entry = object(row, sets);
        set(target, this.node(entry.node), valueOf(entry));
      }
      for (const rank of changes[removed] === undefined ? [] : array(changes[removed], removed)) {
        delete target[this.node(rank)];
      }
    };
    keyed('node_running_since_utc_ns', 'running_since', 'running_since_removed', (entry) => entry.utc_ns ?? null);
    keyed('node_wait_values', 'wait_values', 'wait_values_removed', (entry) => entry.value ?? null);
    if (changes.look_ahead !== undefined) set(run, 'look_ahead', array(changes.look_ahead, 'look_ahead'));
    if (changes.motion_marks !== undefined) set(run, 'motion_marks', object(changes.motion_marks, 'motion_marks'));
    if (changes.runtime_control_revision !== undefined) {
      set(controls, 'runtime_control_revision', changes.runtime_control_revision);
    }
    if (changes.retry_counts !== undefined) {
      const counts = object(controls.retry_counts, 'retry_counts');
      for (const row of array(changes.retry_counts, 'retry_counts')) {
        const entry = object(row, 'retry_counts');
        set(counts, this.node(entry.node), entry.count ?? null);
      }
    }
    if (changes.audit_appended !== undefined) {
      const audit = [...array(controls.audit, 'audit'), ...array(changes.audit_appended, 'audit_appended')];
      set(controls, 'audit', audit.slice(Math.max(0, audit.length - AUDIT_KEPT)));
    }
    if (changes.offers !== undefined) {
      // Replaces the projection's offers and questions (inline members).
      for (const [key, value] of Object.entries(object(changes.offers, 'offers'))) set(projection, key, value);
    }
    if (changes.execution_selections !== undefined) {
      set(projection, 'execution_selections', object(changes.execution_selections, 'execution_selections'));
    }
  }
}
