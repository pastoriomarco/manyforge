import { alignedReference, type VerticalAlignment } from '../../utils/moveTo';
import type { PoseTuple } from '../../utils/poseTransforms';
import { DraftTextInput } from './DraftInputs';

export function VerticalAlignmentFields({ value, disabled, source, onChange }: {
  value?: VerticalAlignment;
  disabled: boolean;
  source?: PoseTuple;
  onChange: (alignment?: VerticalAlignment) => void;
}) {
  const modes = ['slope_matched', 'straight_down'] as const;
  const axes = ['x', 'y'] as const;
  const choices = axes.flatMap((axis) => modes.map((mode) => ({ axis, mode })));
  const upright = (choice: VerticalAlignment) => source && !alignedReference(source, choice);
  return <>
    <label>
      <span>Reference alignment</span>
      <select disabled={disabled} value={value ? value.axis + value.mode : ''}
        onChange={(event) => {
          const choice = choices.find((item) => item.axis + item.mode === event.target.value);
          onChange(choice && { ...value, ...choice });
        }}>
        <option value="">As authored</option>
        {choices.map((choice) => (
          <option key={choice.axis + choice.mode} value={choice.axis + choice.mode}
            disabled={Boolean(upright(choice))}>
            {choice.axis.toUpperCase()} · {choice.mode === 'slope_matched' ? 'Match slope' : 'Straight down'}
            {upright(choice) ? ' (upright axis)' : ''}
          </option>
        ))}
      </select>
    </label>
    {value && <label>
      <span>Roll about {value.axis.toUpperCase()} (°)</span>
      <DraftTextInput type="number" step="any" disabled={disabled} value={String(value.roll_deg ?? 0)}
        validate={(text) => text.trim() && Number.isFinite(Number(text)) ? null : 'Enter a finite angle.'}
        onCommit={(text) => onChange({ ...value, roll_deg: Number(text) })} />
    </label>}
  </>;
}
