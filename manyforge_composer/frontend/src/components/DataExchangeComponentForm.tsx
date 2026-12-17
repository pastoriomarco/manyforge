import { useState } from 'react';
import { api } from '../api/client';
import { checkDescription, checkMockResults, type DeviceDescription } from '../api/deviceDescription.generated';
import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import { DEPLOYMENT_LANES, LANE_LABELS, type DeploymentLane } from '../types/deploymentLanes';
import { dataExchangeComponents, jsonObject, type JsonObject } from '../utils/dataExchangeAuthoring';
import type { FocusedEditorScope } from './DeploymentFocusedEditor';

type Description = DeviceDescription & JsonObject;

function DescriptionFile({ disabled, onImport }: {
  disabled: boolean;
  onImport: (description: Description) => void | Promise<void>;
}) {
  const [reading, setReading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const read = async (file: File) => {
    setReading(true);
    setError(null);
    try {
      const text = new TextDecoder('utf-8', { fatal: true }).decode(await file.arrayBuffer());
      const value = await api.deploymentWorkspace.parseDataExchangeDescription(text);
      if (!checkDescription(value)) {
        setError('The file does not match the data exchange device description schema.');
        return;
      }
      await onImport(value as Description);
    } catch (error) {
      setError(error instanceof Error ? error.message : 'The device description could not be read.');
    } finally {
      setReading(false);
    }
  };
  return (
    <label className="deployment-focused-field">
      <span>Import device description</span>
      <input type="file" accept=".yaml,.yml,.json" disabled={disabled || reading}
        onChange={(event) => {
          const file = event.currentTarget.files?.[0];
          event.currentTarget.value = '';
          if (file !== undefined) void read(file);
        }} />
      {error !== null && <small className="deployment-field-error" role="alert">{error}</small>}
    </label>
  );
}

function LanePeerFields({ lane, block, description, disabled, submitLabel, onSubmit }: {
  lane: DeploymentLane;
  block: JsonObject;
  description: Description;
  disabled: boolean;
  submitLabel: string;
  onSubmit: (block: JsonObject) => void;
}) {
  const [simulated, setSimulated] = useState(Object.hasOwn(block, 'mock_results'));
  const [namespace, setNamespace] = useState(typeof block.ros_namespace === 'string' ? block.ros_namespace : '');
  const [script, setScript] = useState(JSON.stringify(block.mock_results ?? {}, null, 2));
  const [error, setError] = useState<string | null>(null);
  const mock = lane === 'mock' || (lane === 'isaac' && simulated);

  const submit = () => {
    setError(null);
    if (!mock) {
      const value = namespace.trim();
      if (!/^\/(?:[A-Za-z_][A-Za-z0-9_]*(?:\/[A-Za-z_][A-Za-z0-9_]*)*)?$/.test(value)) {
        setError('Enter an absolute ROS namespace.');
        return;
      }
      onSubmit({ ros_namespace: value });
      return;
    }
    let value: unknown;
    try {
      value = JSON.parse(script);
    } catch {
      setError('Enter the result script as a JSON object.');
      return;
    }
    if (!checkMockResults(description, value)) {
      setError('The script must provide declared outcomes and values for the device operations.');
      return;
    }
    onSubmit({ mock_results: value as JsonObject });
  };
  return (
    <fieldset disabled={disabled}>
      <legend>{LANE_LABELS[lane]} peer</legend>
      {lane === 'isaac' && (
        <label className="deployment-focused-field">
          <span>Peer</span>
          <select value={simulated ? 'mock' : 'ros'} onChange={(event) => {
            setSimulated(event.target.value === 'mock');
            setError(null);
          }}>
            <option value="ros">ROS adapter</option>
            <option value="mock">Scripted stand-in</option>
          </select>
        </label>
      )}
      {mock ? (
        <label className="deployment-focused-field">
          <span>Scripted results (JSON)</span>
          <textarea value={script} aria-invalid={error !== null} onChange={(event) => {
            setScript(event.target.value);
            setError(null);
          }} />
        </label>
      ) : (
        <label className="deployment-focused-field">
          <span>ROS namespace</span>
          <input value={namespace} aria-invalid={error !== null} onChange={(event) => {
            setNamespace(event.target.value);
            setError(null);
          }} />
        </label>
      )}
      {error !== null && <p className="deployment-field-error" role="alert">{error}</p>}
      <button type="button" onClick={submit}>{submitLabel}</button>
    </fieldset>
  );
}

function DescriptionSummary({ description }: { description: Description }) {
  return <p>{description.device.vendor} {description.device.model} · {description.operations.map((entry) => entry.name).join(', ')}</p>;
}

export function AddDataExchangeForm({ controller, existing, onDone }: {
  controller: DeploymentWorkspaceController;
  existing: readonly string[];
  onDone: () => void;
}) {
  const [id, setId] = useState('');
  const [lane, setLane] = useState<DeploymentLane>('mock');
  const [description, setDescription] = useState<Description | null>(null);
  const [error, setError] = useState<string | null>(null);
  const disabled = !controller.mutationAvailable || controller.busy || controller.loading;

  const create = async (block: JsonObject) => {
    if (description === null) return;
    if (!/^[a-z][a-z0-9._-]{0,127}$/.test(id) || existing.includes(id)) {
      setError('Enter a unique component ID starting with a lowercase letter.');
      return;
    }
    setError(null);
    const result = await controller.mutate(['components'], 'append', {
      component_id: id,
      component_profile_id: 'data_exchange_v0',
      lane,
      target_settings: {},
      configuration: { runtime_kind: 'data_exchange', runtime_configuration: { description } },
      lanes: { [lane]: block },
    });
    if (result !== null) onDone();
  };
  return (
    <section className="deployment-pose-source" aria-label="New data exchange device">
      <label className="deployment-focused-field">
        <span>Component ID</span>
        <input value={id} disabled={disabled} aria-invalid={error !== null}
          onChange={(event) => { setId(event.target.value); setError(null); }} />
        {error !== null && <small className="deployment-field-error" role="alert">{error}</small>}
      </label>
      <DescriptionFile disabled={disabled} onImport={setDescription} />
      {description !== null && (
        <>
          <DescriptionSummary description={description} />
          <label className="deployment-focused-field">
            <span>Initial lane</span>
            <select value={lane} disabled={disabled} onChange={(event) => setLane(event.target.value as DeploymentLane)}>
              {DEPLOYMENT_LANES.map((option) => <option key={option} value={option}>{LANE_LABELS[option]}</option>)}
            </select>
          </label>
          <LanePeerFields key={lane} lane={lane} block={{}} description={description}
            disabled={disabled} submitLabel="Add data exchange device" onSubmit={(block) => { void create(block); }} />
        </>
      )}
      <button type="button" className="quiet-button" onClick={onDone}>Cancel</button>
    </section>
  );
}

export function DataExchangeComponentSection({ controller, scope }: {
  controller: DeploymentWorkspaceController;
  scope: FocusedEditorScope;
}) {
  if (scope === 'cell') return null;
  const components = dataExchangeComponents(controller.workspace?.draft.document ?? null);
  const disabled = !controller.mutationAvailable || controller.busy || controller.loading;
  return components.filter((component) => scope === 'all' || component.id === scope.componentId)
    .map(({ id, index, row, description }) => {
      const path = ['components', index] as const;
      const lanes = jsonObject(row.lanes);
      return (
        <details key={id} className="dcard" open>
          <summary>Data exchange device</summary>
          <div className="deployment-focused-body">
            <DescriptionFile disabled={disabled} onImport={async (value) => {
              await controller.mutate([...path, 'configuration', 'runtime_configuration', 'description'], 'set', value);
            }} />
            {description === null ? (
              <p className="deployment-field-error" role="alert">Import a valid device description.</p>
            ) : (
              <>
                <DescriptionSummary description={description} />
                {DEPLOYMENT_LANES.map((lane) => (
                  <LanePeerFields key={lane} lane={lane} block={jsonObject(lanes[lane])} description={description}
                    disabled={disabled} submitLabel={`Save ${LANE_LABELS[lane]} peer`}
                    onSubmit={(block) => { void controller.mutate([...path, 'lanes'], 'set', { ...lanes, [lane]: block }); }} />
                ))}
              </>
            )}
          </div>
        </details>
      );
    });
}
