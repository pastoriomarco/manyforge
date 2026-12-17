import { BreakableId } from './BreakableId';
import { useEffect, useMemo, useState, type KeyboardEvent } from 'react';

import type { ProgramRuntimeController } from '../hooks/useProgramRuntime';
import type {
  JsonValue,
  CatalogEntry,
  DraftMutationResponse,
  ProgramAuthoringDiagnostic,
  ProgramAuthoringDocument,
} from '../types/api';
import {
  deriveProgramMotionConfiguration,
  flattenProgramForest,
  PROGRAM_MOTION_CEILING_FIELDS,
  PROGRAM_MOTION_FIELDS,
  type ProgramMotionValues,
} from '../utils/programAuthoring';

const PORTABLE_ID = /^[a-z][a-z0-9_.-]*$/;
const DEFAULT_LOOK_AHEAD = 2;
const DEFAULT_BACKGROUND_CYCLE_S = 0.01;

interface ProgramSettingsEditorProps {
  program: ProgramAuthoringDocument;
  catalogEntries: CatalogEntry[];
  candidateRevision: string | null;
  busy: boolean;
  runtime: ProgramRuntimeController;
  onMutate: (
    mutation: string,
    args: Record<string, JsonValue>,
  ) => Promise<DraftMutationResponse | null> | DraftMutationResponse | null | void;
  onInvalidChange?: (invalid: boolean) => void;
  diagnostics?: ProgramAuthoringDiagnostic[];
}

function stringList(value: JsonValue | undefined): string[] {
  return Array.isArray(value)
    ? value.filter((item): item is string => typeof item === 'string')
    : [];
}

function parseIdentifierList(value: string, label: string): string[] {
  const entries = [...new Set(value
    .split(/[\s,]+/)
    .map((item) => item.trim())
    .filter(Boolean))].sort();
  const invalid = entries.find((entry) => !PORTABLE_ID.test(entry));
  if (invalid) throw new Error(`${label} contains invalid identifier '${invalid}'.`);
  return entries;
}

function initialCompatibility(program: ProgramAuthoringDocument) {
  const compatibility = program.compatibility ?? {};
  return {
    // A Program that names no assistant disposition is shown (and saved) as Optional.
    assistant: typeof compatibility.assistant === 'string'
      ? compatibility.assistant
      : 'optional',
    requires: stringList(compatibility.requires).join(', '),
    tags: stringList(compatibility.tags).join(', '),
  };
}

function declaredExecutionGroups(program: ProgramAuthoringDocument): string {
  return Object.keys(program.execution_groups ?? {}).sort().join(', ');
}

function executionSettings(program: ProgramAuthoringDocument) {
  return {
    look_ahead_motions: program.look_ahead_motions ?? DEFAULT_LOOK_AHEAD,
    min_background_cycle_s: program.min_background_cycle_s ?? DEFAULT_BACKGROUND_CYCLE_S,
  };
}

function parseExecutionSettings(lookAhead: string, backgroundCycle: string) {
  const look_ahead_motions = Number(lookAhead);
  if (!lookAhead.trim() || !Number.isInteger(look_ahead_motions)
    || look_ahead_motions < 0 || look_ahead_motions > 5) {
    throw new Error('Look-ahead motions must be an integer from 0 to 5.');
  }
  const min_background_cycle_s = Number(backgroundCycle);
  if (!Number.isFinite(min_background_cycle_s)
    || min_background_cycle_s < 0.001 || min_background_cycle_s > 1) {
    throw new Error('Minimum background cycle must be from 0.001 to 1 second.');
  }
  return { look_ahead_motions, min_background_cycle_s };
}

function settingsErrorTarget(message: string): string {
  if (message.startsWith('Tags')) return 'program-settings-tags';
  if (message.startsWith('Execution groups')) return 'program-settings-execution-groups';
  if (message.startsWith('Look-ahead motions')) return 'program-settings-look-ahead';
  if (message.startsWith('Minimum background cycle')) return 'program-settings-background-cycle';
  return 'program-settings-requires';
}

type MotionDefaults = Partial<ProgramMotionValues>;

interface MotionHistory {
  before: JsonValue;
  after: JsonValue;
}

export function ProgramSettingsEditor({
  program,
  catalogEntries,
  candidateRevision,
  busy,
  runtime,
  onMutate,
  onInvalidChange,
  diagnostics = [],
}: ProgramSettingsEditorProps) {
  const motionConfiguration = useMemo(
    () => deriveProgramMotionConfiguration(program, catalogEntries),
    [catalogEntries, program],
  );
  const appliedMotion = motionConfiguration.available
    ? motionConfiguration.configuration.values
    : null;
  const [compatibility, setCompatibility] = useState(() => initialCompatibility(program));
  const [executionGroups, setExecutionGroups] = useState(
    () => declaredExecutionGroups(program),
  );
  const execution = executionSettings(program);
  const [lookAhead, setLookAhead] = useState(() => String(execution.look_ahead_motions));
  const [backgroundCycle, setBackgroundCycle] = useState(() => String(execution.min_background_cycle_s));
  const [error, setError] = useState<string | null>(null);
  const [errorTarget, setErrorTarget] = useState('program-settings-requires');
  const [motion, setMotion] = useState<MotionDefaults | null>(appliedMotion);
  const [motionHistory, setMotionHistory] = useState<MotionHistory | null>(null);
  const [motionRedo, setMotionRedo] = useState<MotionHistory | null>(null);
  const [motionConflict, setMotionConflict] = useState<{
    values: MotionDefaults;
    count: number;
  } | null>(null);
  const [motionError, setMotionError] = useState<string | null>(null);

  useEffect(() => {
    setCompatibility(initialCompatibility(program));
    setExecutionGroups(declaredExecutionGroups(program));
    const execution = executionSettings(program);
    setLookAhead(String(execution.look_ahead_motions));
    setBackgroundCycle(String(execution.min_background_cycle_s));
    setError(null);
    setErrorTarget('program-settings-requires');
    setMotion(appliedMotion);
    setMotionConflict(null);
    setMotionError(null);
  }, [appliedMotion, program]);
  useEffect(() => {
    onInvalidChange?.(error !== null);
    return () => onInvalidChange?.(false);
  }, [error, onInvalidChange]);

  const currentScenario = runtime.state.currentScenario?.currentScenario ?? null;
  const appliedBinding = runtime.state.applied?.programBinding ?? null;
  const exactBinding = currentScenario !== null
    && appliedBinding !== null
    && candidateRevision !== null
    && currentScenario.programRevision === candidateRevision
    && currentScenario.programBindingId === appliedBinding.program_binding_id
    && appliedBinding.program_revision === candidateRevision
    ? appliedBinding
    : null;
  const original = useMemo(() => initialCompatibility(program), [program]);
  const compatibilityDirty = compatibility.assistant !== original.assistant
    || compatibility.requires !== original.requires
    || compatibility.tags !== original.tags;
  const dirty = compatibilityDirty || executionGroups !== declaredExecutionGroups(program)
    || lookAhead !== String(execution.look_ahead_motions)
    || backgroundCycle !== String(execution.min_background_cycle_s);
  const settingsDiagnostics = diagnostics.filter((diagnostic) =>
    diagnostic.path.startsWith('program')
    && !diagnostic.path.startsWith('program.parameters')
    && !diagnostic.path.startsWith('program.blackboard'));
  const compatibilityDiagnostic = settingsDiagnostics.find((diagnostic) =>
    diagnostic.path.startsWith('program.compatibility'));
  const identityDiagnostic = settingsDiagnostics.find((diagnostic) =>
    !diagnostic.path.startsWith('program.compatibility'));

  const submit = () => {
    if (busy || !dirty) return;
    try {
      const requires = parseIdentifierList(compatibility.requires, 'Requirements');
      const tags = parseIdentifierList(compatibility.tags, 'Tags');
      const groups = parseIdentifierList(
        executionGroups,
        'Execution groups',
      );
      const timing = parseExecutionSettings(lookAhead, backgroundCycle);
      const nextCompatibility: Record<string, JsonValue> = {};
      nextCompatibility.assistant = compatibility.assistant;
      if (requires.length > 0) nextCompatibility.requires = requires;
      if (tags.length > 0) nextCompatibility.tags = tags;
      onMutate('program_draft_update_settings', {
        program_profile: program.program_profile,
        compatibility: compatibilityDirty ? nextCompatibility : program.compatibility ?? {},
        execution_groups: Object.fromEntries(groups.map((group) => [group, {}])),
        ...(timing.look_ahead_motions === execution.look_ahead_motions
          ? {} : { look_ahead_motions: timing.look_ahead_motions }),
        ...(timing.min_background_cycle_s === execution.min_background_cycle_s
          ? {} : { min_background_cycle_s: timing.min_background_cycle_s }),
      });
      setError(null);
    } catch (caught) {
      const message = caught instanceof Error ? caught.message : 'Program settings are invalid.';
      setError(message);
      setErrorTarget(settingsErrorTarget(message));
    }
  };
  const guardInvalidTab = (event: KeyboardEvent<HTMLFormElement>) => {
    if (event.key !== 'Tab') return;
    try {
      parseIdentifierList(compatibility.requires, 'Requirements');
      parseIdentifierList(compatibility.tags, 'Tags');
      parseIdentifierList(executionGroups, 'Execution groups');
      parseExecutionSettings(lookAhead, backgroundCycle);
    } catch (caught) {
      const message = caught instanceof Error ? caught.message : 'Program settings are invalid.';
      const target = settingsErrorTarget(message);
      event.preventDefault();
      setError(message);
      setErrorTarget(target);
      document.getElementById(target)?.focus();
    }
  };
  const motionDirty = motion !== null && appliedMotion !== null
    && PROGRAM_MOTION_FIELDS.some((field) => {
      const edited = motion[field];
      const applied = appliedMotion[field];
      return edited !== undefined && applied !== undefined
        && Math.abs(edited - applied) > 1e-12;
    });
  // Only literals conflict; a node reading another source is checked when
  // its move starts.
  const motionConflictCount = (values: MotionDefaults): number => (
    flattenProgramForest(program.forest).reduce((count, { node }) => (
      count + PROGRAM_MOTION_CEILING_FIELDS.filter((field) => {
        const value = node.parameters[field];
        const ceiling = values[field];
        return typeof value === 'number'
          && node.value_sources?.[field] === undefined
          && ceiling !== undefined
          && value > ceiling;
      }).length
    ), 0)
  );
  const performMotionUpdate = async (
    values: MotionDefaults,
    conflictResolution: 'reject' | 'reduce',
  ) => {
    if (!motionConfiguration.available) {
      setMotionError(motionConfiguration.reason);
      return;
    }
    // Each declared field updates the Program parameter of the same name.
    const declared = Object.fromEntries(PROGRAM_MOTION_FIELDS.flatMap((field) => {
      const value = values[field];
      return value === undefined ? [] : [[field, value]];
    }));
    const response = await onMutate('program_draft_update_motion_defaults', {
      mode: 'update',
      ...declared,
      conflict_resolution: conflictResolution,
    });
    if (!response) return;
    const before = response.details.previous_config;
    const after = response.details.current_config;
    if (before !== undefined && after !== undefined) {
      setMotionHistory({ before, after });
      setMotionRedo(null);
    }
    setMotionConflict(null);
    setMotionError(null);
  };
  const submitMotion = () => {
    if (busy || !motionDirty || motion === null) return;
    const outside = (value: number | undefined, valid: (value: number) => boolean) => (
      value !== undefined && (!Number.isFinite(value) || !valid(value))
    );
    if (
      outside(motion.velocity_scale, (value) => value > 0 && value <= 1)
      || outside(motion.acceleration_scale, (value) => value > 0 && value <= 1)
      || outside(motion.translation_tol_m, (value) => value > 0)
      || outside(motion.blend_radius_m, (value) => value >= 0)
    ) {
      setMotionError('Scales must be in (0, 1], translation tolerance must be positive, and corner blend radius must be non-negative.');
      return;
    }
    const count = motionConflictCount(motion);
    if (count > 0) {
      setMotionConflict({ values: motion, count });
      return;
    }
    void performMotionUpdate(motion, 'reject');
  };
  const restoreMotion = async (history: MotionHistory, direction: 'undo' | 'redo') => {
    const response = await onMutate('program_draft_update_motion_defaults', {
      mode: 'restore',
      config: direction === 'undo' ? history.before : history.after,
    });
    if (!response) return;
    if (direction === 'undo') {
      setMotionHistory(null);
      setMotionRedo(history);
    } else {
      setMotionHistory(history);
      setMotionRedo(null);
    }
  };

  return (
    <form className="program-settings-editor" onSubmit={(event) => {
      event.preventDefault();
      submit();
    }} onKeyDown={guardInvalidTab} onBlur={submit}>
      {error && (
        <div className="program-invalid-edit-strip" role="alert">
          <span>{error}</span>
          <button type="button" onClick={() => document.getElementById(errorTarget)?.focus()}>
            Review
          </button>
          <button
            type="button"
            onClick={() => {
              setCompatibility(initialCompatibility(program));
              setExecutionGroups(declaredExecutionGroups(program));
              setLookAhead(String(execution.look_ahead_motions));
              setBackgroundCycle(String(execution.min_background_cycle_s));
              setError(null);
              setErrorTarget('program-settings-requires');
            }}
          >
            Discard edit
          </button>
        </div>
      )}
      {settingsDiagnostics.length > 0 && (
        <div className="program-authoring-diagnostics" role="status">
          <strong>Complete Program settings</strong>
          {settingsDiagnostics.slice(0, 6).map((diagnostic) => (
            <span key={`${diagnostic.code}:${diagnostic.path}`}>{diagnostic.message}</span>
          ))}
        </div>
      )}
      <section className={`dcard${identityDiagnostic ? ' backend-invalid' : ''}`} title={identityDiagnostic?.message}>
        <h3>Identity</h3>
        <dl>
          <div><dt>Profile</dt><dd><code>{program.program_profile}</code></dd></div>
          <div><dt>Catalog</dt><dd><code>{program.catalog.content_version}</code></dd></div>
        </dl>
      </section>

      <section className="dcard">
        <h3>Execution timing</h3>
        <label>
          Look-ahead motions
          <input
            id="program-settings-look-ahead"
            type="number"
            min="0"
            max="5"
            step="1"
            value={lookAhead}
            disabled={busy}
            title="Number of motions to prepare ahead per robot and branch. Zero turns preparation ahead off."
            onChange={(event) => setLookAhead(event.target.value)}
          />
        </label>
        <label>
          Minimum background cycle (s)
          <input
            id="program-settings-background-cycle"
            type="number"
            min="0.001"
            max="1"
            step="any"
            value={backgroundCycle}
            disabled={busy}
            title="Shortest time between iterations of a background loop."
            onChange={(event) => setBackgroundCycle(event.target.value)}
          />
        </label>
        <label>
          Control groups
          <input
            id="program-settings-execution-groups"
            value={executionGroups}
            disabled={busy}
            placeholder="group_a, group_b"
            title="Named groups for Run, Stop, Resume and velocity scaling. Members plan and execute independently."
            onChange={(event) => setExecutionGroups(event.target.value)}
          />
        </label>
      </section>

      <section className="dcard program-motion-defaults">
        <h3>Motion defaults</h3>
        <p>
          These are portable Program defaults: a motion node field left unset
          inherits the Program parameter of the same name. Velocity, acceleration and TCP
          speed remain ceilings; Cartesian nodes may override the inherited
          path tolerance and corner blend radius. The live command-bar Velocity
          control further scales current and subsequent compatible moves for
          the addressed target without changing these Program values.
        </p>
        {motionError && <p className="inline-message severity-error" role="alert">{motionError}</p>}
        {!motionConfiguration.available || motion === null ? (
          <p className="inline-message severity-error" role="status">
            Program-wide motion controls are unavailable. {motionConfiguration.available
              ? 'The current values could not be read.'
              : motionConfiguration.reason}
          </p>
        ) : (
          <>
            <dl className="program-motion-bindings">
              {PROGRAM_MOTION_FIELDS.map((field) => {
                const configuration = motionConfiguration.configuration;
                const binding = configuration.bindings[field];
                const dynamic = configuration.dynamicCounts[field];
                return (
                  <div key={field}>
                    <dt><BreakableId text={field} /></dt>
                    <dd>
                      {binding === undefined ? (
                        'No Program parameter of this name; nodes use their own or catalog values'
                      ) : (
                        <>
                          <code><BreakableId text={binding} /></code>
                          {' · '}{configuration.usageCounts[field]}
                          /{configuration.applicableCounts[field]} bound nodes
                          {dynamic > 0 && (
                            <span title="These nodes read another value source; the value is checked against this Program value when the move starts.">
                              {' · '}{dynamic} dynamic
                            </span>
                          )}
                        </>
                      )}
                    </dd>
                  </div>
                );
              })}
            </dl>
            <div className="drows">
              {motion.velocity_scale !== undefined && (
                <label>
                  Velocity scale
                  <input
                    aria-label="Program global velocity scale"
                    type="number"
                    min="0.01"
                    max="1"
                    step="0.01"
                    value={motion.velocity_scale}
                    disabled={busy}
                    onChange={(event) => setMotion((current) => current === null ? null : ({
                      ...current,
                      velocity_scale: event.currentTarget.valueAsNumber,
                    }))}
                  />
                </label>
              )}
              {motion.acceleration_scale !== undefined && (
                <label>
                  Acceleration scale
                  <input
                    aria-label="Program global acceleration scale"
                    type="number"
                    min="0.01"
                    max="1"
                    step="0.01"
                    value={motion.acceleration_scale}
                    disabled={busy}
                    onChange={(event) => setMotion((current) => current === null ? null : ({
                      ...current,
                      acceleration_scale: event.currentTarget.valueAsNumber,
                    }))}
                  />
                </label>
              )}
              {motion.translation_tol_m !== undefined && (
                <label>
                  Translation tolerance
                  <span className="dunit">
                    <input
                      aria-label="Program Cartesian translation tolerance"
                      type="number"
                      min="0.000001"
                      step="0.001"
                      value={motion.translation_tol_m}
                      disabled={busy}
                      onChange={(event) => setMotion((current) => current === null ? null : ({
                        ...current,
                        translation_tol_m: event.currentTarget.valueAsNumber,
                      }))}
                    />
                    <span>m</span>
                  </span>
                </label>
              )}
              {motion.blend_radius_m !== undefined && (
                <label title="0 keeps exact corners; the tool stops at sharp corners.">
                  Corner blend radius
                  <span className="dunit">
                    <input
                      aria-label="Program Cartesian corner blend radius"
                      type="number"
                      min="0"
                      step="0.001"
                      value={motion.blend_radius_m}
                      disabled={busy}
                      onChange={(event) => setMotion((current) => current === null ? null : ({
                        ...current,
                        blend_radius_m: event.currentTarget.valueAsNumber,
                      }))}
                    />
                    <span>m</span>
                  </span>
                </label>
              )}
            </div>
            <div className="dactions">
              <button type="button" disabled={busy || !motionDirty} onClick={submitMotion}>
                Update motion defaults
              </button>
              <button
                type="button"
                disabled={busy || motionHistory === null}
                onClick={() => motionHistory && void restoreMotion(motionHistory, 'undo')}
              >Undo</button>
              <button
                type="button"
                disabled={busy || motionRedo === null}
                onClick={() => motionRedo && void restoreMotion(motionRedo, 'redo')}
              >Redo</button>
            </div>
          </>
        )}
      </section>

      <section className={`dcard${compatibilityDiagnostic ? ' backend-invalid' : ''}`} title={compatibilityDiagnostic?.message}>
        <h3>Portable compatibility</h3>
        <label>
          Assistant
          <select
            value={compatibility.assistant}
            disabled={busy}
            onChange={(event) => setCompatibility((current) => ({
              ...current,
              assistant: event.target.value,
            }))}
          >
            <option value="required">Required</option>
            <option value="optional">Optional</option>
            <option value="forbidden">Forbidden</option>
          </select>
        </label>
        <label>
          Requirements
          <input
            id="program-settings-requires"
            value={compatibility.requires}
            disabled={busy}
            aria-invalid={error !== null && errorTarget === 'program-settings-requires'}
            title={errorTarget === 'program-settings-requires' ? error ?? undefined : undefined}
            placeholder="requirement.one, requirement.two"
            onChange={(event) => setCompatibility((current) => ({
              ...current,
              requires: event.target.value,
            }))}
          />
        </label>
        <label>
          Tags
          <input
            id="program-settings-tags"
            value={compatibility.tags}
            disabled={busy}
            aria-invalid={error !== null && errorTarget === 'program-settings-tags'}
            title={errorTarget === 'program-settings-tags' ? error ?? undefined : undefined}
            placeholder="pick, inspection"
            onChange={(event) => setCompatibility((current) => ({
              ...current,
              tags: event.target.value,
            }))}
          />
        </label>
      </section>

      <section className="dcard">
        <h3>Current Binding</h3>
        {exactBinding ? (
          <dl>
            <div><dt>Scenario</dt><dd><code>{currentScenario?.scenarioId}</code></dd></div>
            <div><dt>Binding</dt><dd><code>{exactBinding.program_binding_id}</code></dd></div>
            <div><dt>Components</dt><dd>{exactBinding.component_bindings.length}</dd></div>
            <div><dt>Targets</dt><dd>{exactBinding.target_bindings.length}</dd></div>
          </dl>
        ) : (
          <p>
            This Draft has no exact current owner-issued Binding projection.
            Program settings do not infer compatibility in the browser.
          </p>
        )}
      </section>

      {motionConflict && (
        <div className="program-motion-conflict-backdrop" role="presentation">
          <section
            className="program-motion-conflict"
            role="dialog"
            aria-modal="true"
            aria-labelledby="program-motion-conflict-title"
          >
            <h3 id="program-motion-conflict-title">Node limits exceed the new Program ceiling</h3>
            <p>
              {motionConflict.count} node {motionConflict.count === 1 ? 'value is' : 'values are'}
              {' '}higher than the proposed global limit.
            </p>
            <div className="dialog-actions">
              <button
                type="button"
                className="primary-action"
                onClick={() => void performMotionUpdate(motionConflict.values, 'reduce')}
              >Reduce node limits</button>
              <button
                type="button"
                onClick={() => {
                  setMotion(appliedMotion);
                  setMotionConflict(null);
                }}
              >Discard new setting</button>
            </div>
          </section>
        </div>
      )}

    </form>
  );
}
