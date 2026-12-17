import { describe, expect, it } from 'vitest';
import { parseProgramRunEnd, parseSetOutputResult } from './components';
import { parseOperationObservation } from './execution';
import { runEndPresentation } from '../../state/componentPresentation';

// M1 (C19): run_end and set_output errors are LinkErrors (p2.fbs P2RunFailedDetails.error,
// shared.fbs IoOutputWriteResult.error); the retired {code, message} form is refused.
const LIVE_RUN_END = {
  end_reason: 'failed',
  details: {
    error: {
      code: 'model_audit_commit_failed',
      details: {},
      external_text: { cut: false, text: 'audit store refused the commit' },
      producer: 'model_receiver',
    },
  },
};

describe('typed wire errors', () => {
  it('parses a failed run end carrying its LinkError whole', () => {
    const end = parseProgramRunEnd(LIVE_RUN_END, 'programCycleStatus.run_end');
    expect(end.details.error).toEqual(LIVE_RUN_END.details.error);
    expect(runEndPresentation(end).text).toContain('"audit store refused the commit"');
  });

  it('parses the live run_end error whose cause is a schema ErrorCause (no details)', () => {
    const error = { code: 'model_snapshot_observer_unavailable', details: {}, producer: 'model_receiver',
      cause: { code: 'snapshot_observer_unavailable', producer: 'composer' } };
    const end = parseProgramRunEnd({ end_reason: 'failed', details: { error } }, 'run_end');
    expect(end.details.error).toEqual(error);
    const full = { ...error, cause: { ...error.cause, reason: 'x', reference: { writer_epoch: 1, sequence: 2 },
      external_text: { text: 't', cut: false } } };
    expect(parseProgramRunEnd({ end_reason: 'failed', details: { error: full } }, 'run_end').details.error)
      .toEqual(full);
  });

  it('refuses a cause carrying details or an unknown key, or missing code or producer', () => {
    const refused = (cause: unknown) => () => parseProgramRunEnd({ end_reason: 'failed', details: {
      error: { code: 'a', details: {}, producer: 'p', cause } } }, 'run_end');
    expect(refused({ code: 'c', producer: 'composer', details: {} })).toThrow(/run_end\.details\.error\.cause/);
    expect(refused({ code: 'c', producer: 'composer', cause: { code: 'd', producer: 'p' } }))
      .toThrow(/run_end\.details\.error\.cause/);
    expect(refused({ code: 'c', producer: 'composer', extra: 1 })).toThrow(/cause/);
    expect(refused({ producer: 'composer' })).toThrow(/cause/);
    expect(refused({ code: 'c' })).toThrow(/cause/);
  });

  it('refuses the retired {code, message} run end error', () => {
    expect(() => parseProgramRunEnd({ end_reason: 'failed', details: {
      error: { code: 'model_audit_commit_failed', message: 'audit failed' } } }, 'run_end'))
      .toThrow(/run_end\.details\.error/);
  });

  it('parses a typed output write error and refuses the retired form', () => {
    const error = { code: 'io_output_write_failed', reason: null, details: {}, producer: 'execution_host' };
    expect(parseSetOutputResult({ outcome: 'failed', error }).error).toEqual(error);
    expect(() => parseSetOutputResult({ outcome: 'failed', error: { code: 'io_output_write_failed', message: 'x' } }))
      .toThrow(/set_output\.error/);
  });

  it('retains the combined details of a successful I/O write', () => {
    const details = ['superseded', 'effect_not_observed'];
    expect(parseSetOutputResult({ outcome: 'succeeded', details })).toEqual({ outcome: 'succeeded', details });
    expect(() => parseSetOutputResult({ outcome: 'unknown', details })).toThrow(/details/);
    expect(() => parseSetOutputResult({ outcome: 'succeeded', details: [...details].reverse() })).toThrow(/details/);
    expect(() => parseSetOutputResult({ outcome: 'succeeded', details: [] })).toThrow(/details/);
  });

  it('parses an operation participant terminal_error as a LinkError and refuses the retired form', () => {
    const terminal = { code: 'execution_aborted', details: {}, producer: 'kernel' };
    const response = (terminalError: unknown) => ({
      ok: true, command: 'read', resident: true,
      operation: {
        operation_id: 1, operation_revision: 4, state: 'failed', stop_event_id: null,
        participants: [{
          payload_kind: 'motion', progress: 1, terminal_error: terminalError,
          control_binding_id: 'binding-1', control_binding_revision: `sha256:${'a'.repeat(64)}`,
        }],
      },
    });
    expect(parseOperationObservation(response(terminal)).terminalError).toEqual(terminal);
    expect(() => parseOperationObservation(response({ code: 'execution_aborted', message: 'aborted' })))
      .toThrow(/terminal_error/);
  });
});
