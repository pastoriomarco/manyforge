import { checkValue, type Field } from '../api/deviceDescription.generated';
import type { BlackboardKeyDeclaration, JsonValue, ProgramTreeNode, ProgramValueSource } from '../types/api';
import { dataExchangeComponents, jsonObject, matchingExchangeKeys, type JsonObject } from '../utils/dataExchangeAuthoring';
import { valuePathWithin, withValueSource } from '../utils/valuePaths';
import { DraftTextarea, DraftTextInput } from './common/DraftInputs';

const text = (value: JsonValue | undefined) => typeof value === 'string' ? value : '';
const member = (record: JsonObject, key: string) => Object.hasOwn(record, key) ? record[key] : undefined;

function literalValue(field: Field, draft: string): JsonValue {
  if (field.type === 'string') return draft;
  return JSON.parse(draft) as JsonValue;
}

function LiteralInput({ field, value, disabled, onChange }: {
  field: Field;
  value: JsonValue | undefined;
  disabled: boolean;
  onChange: (value: JsonValue | undefined) => void;
}) {
  const options = field.type === 'bool' ? ['true', 'false'] : field.values;
  const formatted = value === undefined || value === null ? ''
    : field.type === 'string' ? text(value) : JSON.stringify(value);
  const validate = (draft: string) => {
    try {
      return checkValue(field, literalValue(field, draft))
        ? null : `Enter a value that satisfies the declared ${field.type} constraints.`;
    } catch {
      return `Enter a valid ${field.type}.`;
    }
  };
  return (
    <>
      {options === undefined ? (
        <label>
          <span>Literal</span>
          {field.type === 'stored_pose' ? (
            <DraftTextarea value={formatted} disabled={disabled}
              aria-label={`${field.key} literal`} validate={validate}
              onCommit={(draft) => onChange(literalValue(field, draft))} />
          ) : (
            <DraftTextInput value={formatted} disabled={disabled}
              aria-label={`${field.key} literal`} validate={validate}
              onCommit={(draft) => onChange(literalValue(field, draft))} />
          )}
        </label>
      ) : (
        <label>
          <span>Literal</span>
          <select aria-label={`${field.key} literal`}
            value={value === undefined || value === null || !options.includes(formatted) ? '' : JSON.stringify(formatted)}
            disabled={disabled} onChange={(event) => onChange(literalValue(field, JSON.parse(event.target.value) as string))}>
            <option value="" disabled>Choose a value</option>
            {options.map((option) => <option key={option} value={JSON.stringify(option)}>{option}</option>)}
          </select>
        </label>
      )}
      {field.type === 'string' && options === undefined && value !== '' && checkValue(field, '') && (
        <button type="button" disabled={disabled} onClick={() => onChange('')}>Set empty string</button>
      )}
      {field.presence === 'omittable' && value !== undefined && (
        <button type="button" disabled={disabled} onClick={() => onChange(undefined)}>Omit input</button>
      )}
    </>
  );
}

/** One mapping change, applied to the node as it is when the edit is sent. */
export type DataExchangeNodeEdit = (node: ProgramTreeNode) => {
  parameters: JsonObject;
  sources: Record<string, ProgramValueSource>;
};

export function DataExchangeNodeEditor({ node, deployment, blackboardKeys, disabled, onCommit }: {
  node: ProgramTreeNode;
  deployment: JsonObject | null;
  blackboardKeys: readonly BlackboardKeyDeclaration[];
  disabled: boolean;
  /** Built at send time, so an edit queued behind another keeps that one's change. */
  onCommit: (edit: DataExchangeNodeEdit) => void;
}) {
  const devices = dataExchangeComponents(deployment);
  const target = text(node.parameters.target);
  const operationName = text(node.parameters.operation);
  const device = devices.find((candidate) => candidate.id === target && candidate.active);
  const operations = device?.description?.operations ?? [];
  const operation = operations.find((candidate) => candidate.name === operationName);
  const inputs = jsonObject(node.parameters.inputs);
  const outputs = jsonObject(node.parameters.outputs);
  const sources = node.value_sources ?? {};

  const setSelection = (nextTarget: string, nextOperation: string) => onCommit((current) => ({
    parameters: { ...current.parameters, target: nextTarget, operation: nextOperation, inputs: {}, outputs: {} },
    sources: Object.fromEntries(Object.entries(current.value_sources ?? {}).filter(([path]) =>
      !['target', 'operation', 'inputs', 'outputs'].some((parameter) => valuePathWithin(path, parameter)))),
  }));
  const changeLiteral = (side: 'inputs' | 'outputs', key: string, value: JsonValue | undefined) => onCommit((current) => {
    const next = { ...jsonObject(current.parameters[side]) };
    if (value === undefined) delete next[key];
    else next[key] = value;
    return { parameters: { ...current.parameters, [side]: next }, sources: current.value_sources ?? {} };
  });
  const removeSource = (path: string) => onCommit((current) => {
    const nextSources = { ...(current.value_sources ?? {}) };
    delete nextSources[path];
    return { parameters: current.parameters, sources: nextSources };
  });
  const changeSource = (field: string, key: string) => {
    const path = `inputs.${field}`;
    if (key === '') {
      removeSource(path);
      return;
    }
    onCommit((current) => {
      const nextInputs = { ...jsonObject(current.parameters.inputs) };
      delete nextInputs[field];
      return {
        parameters: { ...current.parameters, inputs: nextInputs },
        sources: withValueSource(current.value_sources ?? {}, path, {
          kind: 'blackboard_key', reference: key,
        }),
      };
    });
  };
  const unknownInputs = operation === undefined ? [] : Object.keys(inputs)
    .filter((name) => !operation.inputs.some((field) => field.key === name));
  const unknownInputSources = operation === undefined ? [] : Object.keys(sources)
    .filter((path) => valuePathWithin(path, 'inputs')
      && !operation.inputs.some((field) => path === `inputs.${field.key}`));
  const unknownOutputs = operation === undefined ? [] : Object.keys(outputs)
    .filter((name) => !operation.outputs.some((field) => field.key === name));
  return (
    <div className="program-property">
      <label>
        <span>Data exchange device</span>
        <select value={target} disabled={disabled} aria-invalid={!device?.description}
          onChange={(event) => setSelection(event.target.value, '')}>
          <option value="" disabled>Choose a device</option>
          {target !== '' && !device && <option value={target} disabled>{target} (unavailable)</option>}
          {devices.filter((candidate) => candidate.active).map((candidate) => (
            <option key={candidate.id} value={candidate.id} disabled={candidate.description === null}>{candidate.id}</option>
          ))}
        </select>
      </label>
      <label>
        <span>Operation</span>
        <select value={operationName} disabled={disabled || operations.length === 0} aria-invalid={!operation}
          onChange={(event) => setSelection(target, event.target.value)}>
          <option value="" disabled>Choose an operation</option>
          {operationName !== '' && !operation && <option value={operationName} disabled>{operationName} (undeclared)</option>}
          {operations.map((candidate) => <option key={candidate.name} value={candidate.name}>{candidate.name}</option>)}
        </select>
      </label>
      {!device?.description && <p className="program-form-hint">Choose a device with an imported description in the Deployment Draft.</p>}
      {operation !== undefined && operation.inputs.length > 0 && (
        <fieldset>
          <legend>Inputs</legend>
          {operation.inputs.map((field) => {
            const path = `inputs.${field.key}`;
            const source = sources[path];
            const choices = matchingExchangeKeys(blackboardKeys, field, 'read');
            const key = source?.kind === 'blackboard_key' ? source.reference : '';
            const value = member(inputs, field.key);
            const problem = source !== undefined && value !== undefined
              ? 'This input has both a literal and a Blackboard source. Choose one.'
              : source !== undefined
                ? (choices.some((candidate) => candidate.key === key) ? null : 'Choose a readable key of the declared type.')
                : value === undefined
                  ? (field.presence === 'omittable' ? null : 'A value or key is required.')
                  : checkValue(field, value) ? null : 'The literal does not satisfy this input’s declaration.';
            return (
              <div key={field.key} className="program-property">
                <label>
                  <span>{field.key} ({field.type})</span>
                  <select aria-label={`${field.key} input source`} value={source !== undefined && key === '' ? '!unsupported' : key}
                    disabled={disabled} aria-invalid={problem !== null}
                    onChange={(event) => changeSource(field.key, event.target.value)}>
                    <option value="">Literal</option>
                    {source !== undefined && key === '' && <option value="!unsupported" disabled>Unsupported source</option>}
                    {key !== '' && !choices.some((candidate) => candidate.key === key) && (
                      <option value={key} disabled>{key} (unavailable)</option>
                    )}
                    {choices.map((candidate) => <option key={candidate.key} value={candidate.key}>{candidate.key}</option>)}
                  </select>
                </label>
                {source === undefined && <LiteralInput field={field} value={value} disabled={disabled}
                  onChange={(next) => changeLiteral('inputs', field.key, next)} />}
                {problem !== null && <small className="deployment-field-error" role="alert">{problem}</small>}
              </div>
            );
          })}
        </fieldset>
      )}
      {operation !== undefined && operation.outputs.length > 0 && (
        <fieldset>
          <legend>Outputs</legend>
          {operation.outputs.map((field) => {
            const key = text(member(outputs, field.key));
            const occupied = new Set(Object.entries(outputs).filter(([name]) => name !== field.key).map(([, value]) => value));
            const canMap = field.type !== 'int64'
              || (Number.isSafeInteger(field.min) && Number.isSafeInteger(field.max));
            const choices = canMap
              ? matchingExchangeKeys(blackboardKeys, field, 'write').filter((choice) => !occupied.has(choice.key))
              : [];
            const invalid = key !== '' && !choices.some((candidate) => candidate.key === key);
            return (
              <label key={field.key} className="program-property">
                <span>{field.key} ({field.type})</span>
                <select aria-label={`${field.key} output key`} value={key} disabled={disabled} aria-invalid={invalid}
                  onChange={(event) => changeLiteral('outputs', field.key, event.target.value || undefined)}>
                  <option value="">Unmapped</option>
                  {invalid && <option value={key} disabled>{key} (unavailable)</option>}
                  {choices.map((candidate) => <option key={candidate.key} value={candidate.key}>{candidate.key}</option>)}
                </select>
                {!canMap ? (
                  <small className={invalid ? 'deployment-field-error' : 'program-form-hint'} role={invalid ? 'alert' : undefined}>
                    Mapping this output requires declared minimum and maximum values within the Program’s exact integer range.
                  </small>
                ) : invalid && (
                  <small className="deployment-field-error" role="alert">Choose an unused writable key of the declared type.</small>
                )}
              </label>
            );
          })}
        </fieldset>
      )}
      {unknownInputs.map((key) => (
        <button key={key} type="button" disabled={disabled} onClick={() => changeLiteral('inputs', key, undefined)}>
          Remove undeclared input {key}
        </button>
      ))}
      {unknownOutputs.map((key) => (
        <button key={key} type="button" disabled={disabled} onClick={() => changeLiteral('outputs', key, undefined)}>
          Remove undeclared output {key}
        </button>
      ))}
      {unknownInputSources.map((path) => (
        <button key={path} type="button" disabled={disabled} onClick={() => removeSource(path)}>
          Remove undeclared input source {path}
        </button>
      ))}
    </div>
  );
}
