import { useState } from 'react';

import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import type { ComponentProfileFacts } from '../types/componentCatalog';
import { list, object, withValue, type JsonObject } from '../utils/generatedToolAuthoring';
import { MeshPath, Pose, Vector, type Edit } from './GeneratedToolEditor';

const meshes = ['visual', 'collision'] as const;

function JawPart({ label, part, value, disabled, meshFolder, change }: {
  label: string;
  part: 'finger' | 'pad';
  value: JsonObject | null;
  disabled: boolean;
  meshFolder: string | null;
  change: (next: JsonObject | undefined) => void;
}) {
  // A new part needs both meshes in a single Draft edit. Never infer a
  // collision mesh from the visual or send a partially populated part.
  const [adding, setAdding] = useState<JsonObject | null>(null);
  const removed = value?.removed === true;
  if (removed) value = null;
  const parameters = value ?? adding;
  if (parameters === null) {
    return (
      <div className="button-row">
        <button type="button" disabled={disabled} onClick={() => setAdding({})}>
          {part === 'finger' ? 'Replace finger' : 'Replace pad'}
        </button>
        {part === 'pad' && (
          <button type="button" disabled={disabled} onClick={() => change(removed ? undefined : { removed: true })}>
            {removed ? 'Restore stock pad' : 'Remove pad'}
          </button>
        )}
      </div>
    );
  }
  const edit: Edit = {
    parameters, disabled, meshFolder, refusal: null,
    set: (path, next) => {
      if (disabled) return;
      const updated = withValue(parameters, path, next) as JsonObject;
      if (value === null) setAdding(updated);
      else change(updated);
    },
  };
  const complete = meshes.every((kind) => object(object(parameters[kind])?.mesh)?.path);
  return (
    <fieldset className="deployment-initial-joints">
      <legend>{label}</legend>
      {meshes.map((kind) => {
        const scale = object(object(parameters[kind])?.mesh)?.scale;
        const path = [kind, 'mesh', 'scale'];
        return (
          <div key={kind}>
            <MeshPath edit={edit} label={`${label} ${kind} mesh`} path={[kind, 'mesh', 'path']} />
            {value !== null && (
              <Vector edit={edit} label={`${label} ${kind} scale`} unit="" exclusiveMin={0}
                path={path} values={scale === undefined ? [1, 1, 1] : list(scale).map(Number)}
                onCommit={(next) => edit.set(path, next.every((axis) => axis === 1) ? undefined : next)} />
            )}
          </div>
        );
      })}
      {part === 'pad' && value !== null && <Pose edit={edit} label={label} path={['pose']} />}
      <div className="button-row">
        {value === null ? (
          <>
            <button type="button" disabled={disabled || !complete}
              onClick={() => change(parameters)}>Use both meshes</button>
            <button type="button" onClick={() => setAdding(null)}>Cancel</button>
          </>
        ) : (
          <button type="button" disabled={disabled} onClick={() => change(undefined)}>
            {part === 'finger' ? 'Restore stock finger' : 'Restore stock pad'}
          </button>
        )}
        {part === 'pad' && value !== null && (
          <button type="button" disabled={disabled} onClick={() => change({ removed: true })}>Remove pad</button>
        )}
      </div>
    </fieldset>
  );
}

export function JawGeometryEditor({ controller, componentId, slots }: {
  controller: DeploymentWorkspaceController;
  componentId: string;
  slots: NonNullable<ComponentProfileFacts['jawSlots']>;
}) {
  const workspace = controller.workspace;
  const rows = list(workspace?.draft.document?.components);
  const index = rows.findIndex((entry) => object(entry)?.component_id === componentId);
  const row = object(rows[index]);
  if (!row || !Object.keys(slots).length) return null;
  const geometry = object(object(row.model_source)?.jaw_geometry) ?? {};
  const meshFolder = workspace?.saved.path?.replace(/\/deployment\.yaml$/, '') ?? null;
  const path = ['components', index, 'model_source', 'jaw_geometry'];
  return (
    <section className="dcard" aria-labelledby="jaw-geometry-title">
      <h4 id="jaw-geometry-title">Jaw geometry</h4>
      <p className="field-help">
        Replace each finger and pad independently. Remove the pad for a one-piece jaw. Meshes use the corresponding jaw frame.
        Set the pad position in metres and rotation in degrees. Apply loads the Draft.
      </p>
      {Object.entries(slots).map(([side, links]) => {
        const jaw = object(geometry[side]) ?? {};
        const title = side.charAt(0).toUpperCase() + side.slice(1);
        return (
          <fieldset key={side} className="deployment-initial-joints">
            <legend>{title} jaw</legend>
            <p className="field-help">Finger frame <code>{links.finger}</code> · Pad link <code>{links.pad}</code></p>
            {(['finger', 'pad'] as const).map((part) => (
              <JawPart key={`${part}-${part in jaw}-${object(jaw[part])?.removed === true}`} label={`${title} ${part}`} part={part}
                value={object(jaw[part])} meshFolder={meshFolder}
                disabled={!controller.mutationAvailable || controller.busy}
                change={(next) => {
                  const updated = withValue(jaw, [part], next) as JsonObject;
                  const result = withValue(geometry, [side],
                    Object.keys(updated).length ? updated : undefined) as JsonObject;
                  if (Object.keys(result).length) void controller.mutate(path, 'set', result);
                  else void controller.mutate(path, 'remove');
                }} />
            ))}
          </fieldset>
        );
      })}
      <p className="field-help">
        The TCP stays in place. Use gripper_pads for pads or gripper_fingers for rigid fingers. Check TCP and Attach selections.
        Check mechanical clearance across the full stroke. Match the Isaac Sim USD visuals and colliders.
      </p>
    </section>
  );
}
