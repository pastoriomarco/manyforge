import { useEffect, useState } from 'react';
import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import type { JsonValue } from '../types/api';
import type { DeploymentLane } from '../types/deploymentLanes';

export function laneObject(value: JsonValue | undefined): Record<string, JsonValue> | null {
  return value !== null && typeof value === 'object' && !Array.isArray(value) ? value : null;
}

/** Write the nearest existing parent when a lane block has yet to be authored. */
export function setLaneField(
  controller: DeploymentWorkspaceController,
  index: number,
  blocks: Record<string, JsonValue> | null,
  lane: DeploymentLane,
  field: string,
  value: JsonValue,
) {
  const path = ['components', index, 'lanes'];
  if (blocks === null) return controller.mutate(path, 'set', { [lane]: { [field]: value } });
  if (laneObject(blocks[lane]) === null) return controller.mutate([...path, lane], 'set', { [field]: value });
  return controller.mutate([...path, lane, field], 'set', value);
}

/** A site-settings device_addresses key, the machine address stays in the site file. */
export function LaneAddressField({ controller, componentId, index, blocks, disabled, help }: {
  controller: DeploymentWorkspaceController;
  componentId: string;
  index: number;
  blocks: Record<string, JsonValue> | null;
  disabled: boolean;
  help?: string;
}) {
  const rawAddress = laneObject(blocks?.real)?.device_address_ref;
  const address = typeof rawAddress === 'string' ? rawAddress : '';
  const [text, setText] = useState(address);
  useEffect(() => { setText(address); }, [address]);
  const trimmed = text.trim();
  const valid = trimmed === '' || /^[a-z][a-z0-9._-]{0,127}$/.test(trimmed);
  return (
    <label className={`deployment-focused-field stacked${valid ? '' : ' invalid'}`}>
      <span>Address (site settings key)</span>
      <input aria-label={`${componentId} address`} value={text} disabled={disabled}
        placeholder="device_addresses key, e.g. lite6_main" aria-invalid={!valid}
        onChange={(event) => setText(event.target.value)}
        onBlur={() => {
          if (!valid || trimmed === address) return;
          if (trimmed === '') {
            void controller.mutate(['components', index, 'lanes', 'real', 'device_address_ref'], 'remove');
          } else {
            void setLaneField(controller, index, blocks, 'real', 'device_address_ref', trimmed);
          }
        }} />
      {valid
        ? help && <small>{help}</small>
        : <small className="deployment-field-error" role="alert">
          Enter a site settings key using lower-case letters, digits, ".", "_" or "-". Start with a letter.
        </small>}
    </label>
  );
}
