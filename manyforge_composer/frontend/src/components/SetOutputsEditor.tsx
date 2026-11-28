import { useEffect, useRef } from 'react';

import type { JsonValue, ProgramSignalReference } from '../types/api';
import {
  outputWriteRowProblems,
  outputWriteRows,
  type OutputWriteRow,
} from '../utils/ioAuthoring';

/** One output signal a row may name, with why it cannot when it cannot. */
export interface OutputSignalChoice {
  value: JsonValue;
  label: string;
  reason?: string;
}

const MAX_OUTPUTS = 64;

function signalKey(signal: ProgramSignalReference): string {
  return JSON.stringify([signal.component_id, signal.signal_name]);
}

function choiceSignal(choice: OutputSignalChoice): ProgramSignalReference | null {
  const value = choice.value;
  return value !== null && typeof value === 'object' && !Array.isArray(value)
    && typeof value.component_id === 'string' && typeof value.signal_name === 'string'
    ? { component_id: value.component_id, signal_name: value.signal_name } : null;
}

/**
 * Set outputs' rows: each names one output signal and its level; all on one
 * I/O device, each output once, written in one request. A choice on another
 * device than the first row's is not selectable.
 */
export function SetOutputsEditor({ value, choices, disabled, onCommit, onInvalidChange }: {
  value: JsonValue | undefined;
  /** The qualified output signals of the Draft candidate; null until it is checked. */
  choices: readonly OutputSignalChoice[] | null;
  disabled: boolean;
  onCommit: (next: JsonValue) => void;
  onInvalidChange?: (message: string | null) => void;
}) {
  const rows = outputWriteRows(value);
  const problems = outputWriteRowProblems(rows);
  const signals = (choices ?? []).flatMap((choice) => {
    const signal = choiceSignal(choice);
    return signal === null ? [] : [{ ...choice, signal, key: signalKey(signal) }];
  });
  const issueOf = (row: OutputWriteRow): string | null => {
    if (choices === null) return null;
    const choice = signals.find((item) => item.key === signalKey(row.signal));
    return choice === undefined ? 'This output is unavailable in the current Draft candidate.' : choice.reason ?? null;
  };
  const firstProblem = rows.map((row, index) => problems.get(index) ?? issueOf(row)).find((item) => item) ?? null;
  // Reporting belongs to the mounted editor, not to the parent's callback identity.
  const report = useRef(onInvalidChange);
  useEffect(() => { report.current = onInvalidChange; }, [onInvalidChange]);
  useEffect(() => { report.current?.(firstProblem); }, [firstProblem]);
  useEffect(() => () => report.current?.(null), []);
  const device = rows[0]?.signal.component_id;
  const used = new Set(rows.map((row) => signalKey(row.signal)));
  const reasonFor = (choice: (typeof signals)[number], own?: ProgramSignalReference) => choice.reason
    ?? (rows.length > (own === undefined ? 0 : 1) && choice.signal.component_id !== device
      ? `Not on ${device}: one Set outputs writes outputs of one device.` : undefined)
    ?? (used.has(choice.key) && choice.key !== (own && signalKey(own)) ? 'Already in this list.' : undefined);
  const save = (next: readonly OutputWriteRow[]) => onCommit(next.map((row) => ({
    signal: { component_id: row.signal.component_id, signal_name: row.signal.signal_name },
    value: row.value,
  })));
  const pick = (key: string) => signals.find((choice) => choice.key === key && !reasonFor(choice));
  return (
    <div className="program-schema-list-rows" aria-label="Outputs">
      <p className="program-form-hint">
        Outputs of one I/O device, written in one request and applied together. A failed write is not resent.
      </p>
      {rows.map((row, index) => {
        const key = signalKey(row.signal);
        const label = `${row.signal.component_id} · ${row.signal.signal_name}`;
        const current = signals.find((choice) => choice.key === key);
        const problem = problems.get(index) ?? issueOf(row);
        return (
          <div className="program-schema-list-row" role="group" aria-label={`Output ${index + 1}`} key={`${key}:${index}`}>
            <select
              aria-label={`Output ${index + 1} signal`}
              aria-invalid={Boolean(problem) || undefined}
              title={problem ?? undefined}
              value={key}
              disabled={disabled}
              onChange={(event) => {
                const choice = pick(event.target.value);
                if (choice) save(rows.map((item, at) => (at === index ? { ...item, signal: choice.signal } : item)));
              }}
            >
              {current === undefined && (
                <option value={key} disabled>{label} · {choices === null ? 'not checked yet' : 'unavailable in the current Draft candidate'}</option>
              )}
              {signals.map((choice) => {
                const reason = choice.key === key ? choice.reason : reasonFor(choice, row.signal);
                return (
                  <option key={choice.key} value={choice.key} disabled={Boolean(reason) && choice.key !== key}>
                    {choice.label}{reason ? ` · ${reason}` : ''}
                  </option>
                );
              })}
            </select>
            <select
              aria-label={`Output ${index + 1} value`}
              value={String(row.value)}
              disabled={disabled}
              onChange={(event) => save(rows.map((item, at) => (
                at === index ? { ...item, value: event.target.value === 'true' } : item
              )))}
            >
              <option value="true">true</option>
              <option value="false">false</option>
            </select>
            <div className="program-schema-row-actions">
              <button
                type="button"
                className="text-button"
                aria-label={`Remove output ${index + 1}`}
                disabled={disabled || rows.length === 1}
                title={rows.length === 1 ? 'Set outputs writes at least one output.' : undefined}
                onClick={() => save(rows.filter((_, at) => at !== index))}
              >Remove</button>
            </div>
            {problem && <p className="program-form-error inline-message severity-error" role="alert">{problem}</p>}
          </div>
        );
      })}
      <select
        aria-label="Add output"
        value=""
        disabled={disabled || choices === null || rows.length >= MAX_OUTPUTS}
        onChange={(event) => {
          const choice = pick(event.target.value);
          if (choice) save([...rows, { signal: choice.signal, value: false }]);
        }}
      >
        <option value="" disabled>{choices === null ? 'Output choices need a checked Draft candidate' : 'Add output…'}</option>
        {signals.map((choice) => {
          const reason = reasonFor(choice);
          return (
            <option key={choice.key} value={choice.key} disabled={Boolean(reason)}>
              {choice.label}{reason ? ` · ${reason}` : ''}
            </option>
          );
        })}
      </select>
    </div>
  );
}
