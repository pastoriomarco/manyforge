import {
  frameKey,
  frameLabel,
  frameUnchecked,
  offeredFrameChoices,
  type FrameOffer,
  type FrameScope,
  type ProgramFrameChoice,
  type ProgramPoseFrame,
} from '../../utils/programFrames';

/**
 * The one frame selector: the moving robot's own frames first, then other
 * robots' frames labelled "robot · frame", then the cell and Scene objects.
 * A current frame the field may not take (undeclared, outside a key's
 * `allowed_frames`) stays visible and is marked invalid; a component frame
 * before the Draft is validated stays visible as not checked yet.
 */
export function FrameSelector({
  scope,
  value,
  offer,
  disabled,
  ariaLabel,
  onChange,
}: {
  scope: FrameScope;
  value: ProgramPoseFrame | null;
  offer?: FrameOffer;
  disabled: boolean;
  ariaLabel: string;
  onChange: (frame: ProgramPoseFrame) => void;
}) {
  const choices = offeredFrameChoices(scope, offer);
  const current = value === null ? '' : frameKey(value);
  const unchecked = value !== null && frameUnchecked(scope, value);
  const unavailable = value !== null && !unchecked && !choices.some((choice) => choice.key === current);
  const groups = new Map<string, ProgramFrameChoice[]>();
  for (const choice of choices) groups.set(choice.group, [...(groups.get(choice.group) ?? []), choice]);
  const disabledFrames = (scope.unavailableFrames ?? []).filter(({ reference }) => {
    const key = frameKey({ kind: 'target_frame', frame: reference });
    return !choices.some((choice) => choice.key === key);
  });
  return (
    <select
      aria-label={ariaLabel}
      className={unavailable ? 'program-reference-invalid' : undefined}
      aria-invalid={unavailable || undefined}
      title={unavailable ? `${frameLabel(value!)} is not a frame this field may use.` : undefined}
      value={current}
      disabled={disabled}
      onChange={(event) => {
        const chosen = choices.find((choice) => choice.key === event.target.value);
        if (chosen) onChange(chosen.frame);
      }}
    >
      {value === null && <option value="" disabled>Select a frame</option>}
      {unchecked && <option value={current} disabled>{frameLabel(value!)} · not checked yet</option>}
      {unavailable && !disabledFrames.some(({ reference }) => frameKey({ kind: 'target_frame', frame: reference }) === current)
        && <option value={current} disabled>Not available · {frameLabel(value!)}</option>}
      {[...groups.entries()].map(([group, rows]) => (
        <optgroup key={group} label={group}>
          {rows.map((choice) => (
            <option key={choice.key} value={choice.key}>{choice.label}</option>
          ))}
        </optgroup>
      ))}
      {disabledFrames.length > 0 && <optgroup label="Unavailable component frames">
        {disabledFrames.map(({ reference, reason }) => {
          const frame: ProgramPoseFrame = { kind: 'target_frame', frame: reference };
          return <option key={frameKey(frame)} value={frameKey(frame)} disabled>{frameLabel(frame)} · {reason}</option>;
        })}
      </optgroup>}
    </select>
  );
}
