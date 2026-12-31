import { useEffect, useMemo, useState } from 'react';
import { errorMessage } from '../state/structuralResource';
import type { ProgramRunKeyValues } from '../types/api';
import { programRunProjectionKey, type ProgramRuntimeController } from './useProgramRuntime';

interface ReadResult {
  start: string;
  runId: number;
  values: ProgramRunKeyValues | null;
  error: string | null;
}

const NO_TARGETS: ReadonlySet<string> = new Set();

/** One current-values read for the Keys panel and the authoritative viewer.
 * OD-470 (ao) includes value-only writes in the run projection. */
export function useProgramRunKeyValues(controller: ProgramRuntimeController, enabled: boolean) {
  const { applicationStartId: start, state: { applied, run }, readRunKeyValues } = controller;
  const [panelOpen, setPanelOpen] = useState(false);
  const [result, setResult] = useState<ReadResult | null>(null);
  const hasTargets = applied?.program.blackboard?.keys.some((key) => key.type === 'scene_resource');
  const runId = run?.capture.programRunId ?? null;
  const needed = enabled && applied !== null && (panelOpen || hasTargets);
  const projection = programRunProjectionKey(run);

  useEffect(() => {
    if (!needed || start == null || runId === null) {
      setResult(null);
      return;
    }
    const request = new AbortController();
    const { signal } = request;
    readRunKeyValues(runId, signal).then((values) => {
      if (!signal.aborted && values.programRunId === runId) {
        setResult({ start, runId, values, error: null });
      }
    }).catch((reason: unknown) => {
      if (!signal.aborted) {
        setResult({ start, runId, values: null, error: errorMessage(reason, 'Current values are unavailable.') });
      }
    });
    return () => request.abort();
  }, [needed, projection, readRunKeyValues, runId, start]);

  // Keep the last complete values during a refresh, never across runs or starts.
  const current = needed && result?.start === start && result?.runId === runId ? result : null;
  const values = current?.values ?? null;
  const targetObjectIds = useMemo((): ReadonlySet<string> => {
    if (!hasTargets || values === null) return NO_TARGETS;
    const ids = new Set<string>();
    for (const row of values.keys) {
      if (row.type === 'scene_resource' && row.valueState === 'value' && typeof row.value === 'string') {
        ids.add(row.value);
      }
    }
    return ids.size ? ids : NO_TARGETS;
  }, [hasTargets, values]);
  return { runId, values, error: current?.error ?? null, setPanelOpen, targetObjectIds };
}

export type RunKeyValuesView = ReturnType<typeof useProgramRunKeyValues>;
