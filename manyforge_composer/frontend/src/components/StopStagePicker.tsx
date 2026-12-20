import { useEffect, useRef } from 'react';
import {
  STOP_STAGE_LABELS,
  STOP_STAGES_UNAVAILABLE_HINT,
  type QualifiedStopStage,
} from '../utils/interruptAuthoring';

/**
 * One rule's Stop stage choice: the robot's qualified stages (their sealed row
 * ids) when known; otherwise the three stage labels, not selectable, with the
 * unavailable hint. A stored id is never invented, and an existing
 * one is kept and can be cleared.
 *
 * Only stages the I/O-rule Stop accepts as the entry are offered (each
 * stage's published `entry`). When the omitted entry (the chain's first
 * stage) is not accepted (`defaultAccepted` false, e.g. a positional
 * gripper's chain that only a software hard stop may enter), the omitted
 * choice is not offered and the first accepted stage is preselected: stored
 * at once, so Apply sees what the picker shows.
 */
export function StopStagePicker({ label, value, stages, omittedLabel, defaultAccepted = true, disabled, onChange }: {
  label: string;
  value: string | undefined;
  /** Null when the GUI has no qualified stage ids for this robot. */
  stages: readonly QualifiedStopStage[] | null;
  omittedLabel: string;
  /** Whether the omitted choice is an accepted entry. */
  defaultAccepted?: boolean;
  disabled: boolean;
  onChange: (next: string | undefined) => void;
}) {
  const offered = stages?.filter((stage) => stage.entry) ?? [];
  const preselect = stages !== null && !defaultAccepted && value === undefined ? offered[0]?.id : undefined;
  const change = useRef(onChange);
  useEffect(() => { change.current = onChange; }, [onChange]);
  useEffect(() => {
    if (preselect !== undefined && !disabled) change.current(preselect);
  }, [preselect, disabled]);
  if (stages === null) {
    return (
      <div className="stop-stage-picker" aria-label={label}>
        <ol className="stop-stage-labels" aria-label={`${label} stages`}>
          {STOP_STAGE_LABELS.map((stage) => <li key={stage} aria-disabled="true">{stage}</li>)}
        </ol>
        <p className="program-form-hint">{STOP_STAGES_UNAVAILABLE_HINT}</p>
        {value !== undefined && (
          <p className="program-form-hint">
            Stored stage id <code>{value}</code> is kept.{' '}
            <button type="button" className="text-button" disabled={disabled}
              onClick={() => onChange(undefined)}>Clear</button>
          </p>
        )}
      </div>
    );
  }
  const known = value === undefined || offered.some((stage) => stage.id === value);
  const inChain = value !== undefined && stages.some((stage) => stage.id === value);
  return (
    <select aria-label={label} value={value ?? preselect ?? ''} disabled={disabled}
      onChange={(event) => {
        const next = event.target.value;
        if ((next === '' && defaultAccepted) || offered.some((stage) => stage.id === next)) {
          onChange(next === '' ? undefined : next);
        }
      }}>
      {defaultAccepted && <option value="">{omittedLabel}</option>}
      {!defaultAccepted && offered.length === 0 && (
        <option value="" disabled>No stage of this chain is accepted as the entry</option>
      )}
      {!known && (
        <option value={value} disabled title={inChain
          ? 'An I/O-rule Stop cannot enter the chain at this stage.'
          : 'This stage is not qualified for the selected route.'}>
          {inChain ? `Not accepted as the entry: ${value}` : `Not in this robot's chain: ${value}`}
        </option>
      )}
      {offered.map((stage) => <option key={stage.id} value={stage.id}>{stage.label}</option>)}
    </select>
  );
}
