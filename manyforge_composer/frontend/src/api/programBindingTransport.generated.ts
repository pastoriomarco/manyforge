/* GENERATED FILE -- program_binding_transport.v4.json; DO NOT EDIT. */
import type {
  CatalogRecordKind, ProgramBindingDocument,
} from '../types/programBindingTransport.generated';

const DIGEST = /^sha256:[0-9a-f]{64}$/;
const IDENTITY = /^[A-Za-z0-9][A-Za-z0-9._-]*$/;
const KINDS = new Set<CatalogRecordKind>([
  'model_asset', 'runtime_profile', 'component_type',
  'control_interface_contract', 'controller_topology', 'provider_manifest',
  'command_schema', 'capability_definition', 'stop_evidence_policy',
]);
const FIELDS = {
  binding: ['api_version', 'program_binding_id', 'program_revision', 'retained_bundle_id', 'graph_revision', 'node_environment', 'component_bindings', 'target_bindings', 'frame_bindings', 'collision_body_bindings', 'signal_bindings', 'node_policies', 'collision_rule_bodies', 'provenance', 'collision_rule_spring_sliders', 'data_exchange_bindings'],
  node_environment: ['catalog_id', 'content_version', 'catalog_digest', 'environment_digest'],
  component: ['component_id', 'component_type_id', 'component_type_revision', 'model_bindings'],
  model: ['model_role_id', 'model_instance_id', 'model_revision'],
  target: ['target', 'frame_references', 'frame_associations', 'collision_body_references', 'signal_references', 'resource_role_bindings', 'capability_bindings', 'pneumatic_io', 'robot_tcps', 'default_tcp'],
  frame: ['reference', 'model_instance_id', 'model_revision', 'compiled_frame_name'],
  tcp_entry: ['target', 'frame'],
  robot_tcp: ['entry', 'frame', 'contact_body_role_ids', 'end_effector', 'component_default'],
  resource: ['resource_role_id', 'resource_ids', 'compiled_resource_names'],
  collision: ['reference', 'model_instance_id', 'model_revision', 'compiled_collision_body_names'],
  capability: ['capability_id', 'capability_definition_revision', 'control_binding', 'capability_provider_binding', 'command_schema'],
  node_policy: ['instance_id', 'recovery_policy', 'operator_stop_policy'],
  recovery_policy: ['allow_intervention', 'max_retries', 'intervention_stop_scope'],
  control: ['control_binding_id', 'control_binding_revision'],
  provider: ['capability_provider_binding_id', 'capability_provider_binding_revision'],
  command_schema: ['command_schema_id', 'command_schema_revision'],
  collision_rule_body: ['body', 'model_role_id', 'model_instance_id', 'model_revision', 'collision_body_ids'],
  collision_rule_spring_slider: ['body', 'axis', 'stroke_m', 'max_compression_step_m'],
  provenance: ['binding_compiler_contract_digest', 'source_records', 'resolved_output_records'],
  provenance_record: ['record_kind', 'record_id', 'revision'],
  signal: ['reference', 'target', 'runtime_unit_id', 'value_type', 'direction', 'transition_capability', 'signal_descriptor_digest'],
  pneumatic_io: ['outputs', 'inputs'],
  pneumatic_output: ['signal', 'open_value', 'close_value'],
  pneumatic_input: ['input', 'signal'],
  target_reference: ['component_id', 'command_target_id'],
  frame_reference: ['component_id', 'frame_id'],
  body_reference: ['component_id', 'collision_body_id'],
  signal_reference: ['component_id', 'signal_name'],
  data_exchange_binding: ['node_instance_id', 'component_id', 'operation', 'operation_index', 'cancellable', 'inputs', 'outputs', 'max_fields', 'max_text_bytes'],
  data_exchange_input: ['name', 'index', 'type'],
  data_exchange_output: ['index', 'key', 'type'],
  frame_association: ['frame', 'contact_body_role_ids'],
} as const;
const OPTIONAL_FIELDS = {'binding': ['collision_rule_spring_sliders', 'data_exchange_bindings'], 'recovery_policy': ['intervention_stop_scope'], 'target': ['pneumatic_io', 'robot_tcps', 'default_tcp']} as const;
const STOP_POLICIES = new Set(['inherit', 'hold', 'continue']);
const INTERVENTION_STOP_SCOPES = new Set(['all', 'own_groups']);
const COLLISION_BODY_ID = 'component/{controllable_component_id}/model/{model_instance_id}/body/{collision_body_role_id}/collision/{index}';
const MAX_ROWS = 4096;
const ROLE_MAX_ROWS = 4096;
const NODE_POLICY_MAX_ROWS = 100000;
const RETRY_MAX = 255;
const PROVENANCE_MAX_ROWS = 16384;
const TEXT_MAX_BYTES = 4096;
const IDENTITY_MAX_BYTES = 128;
const BINDING_API_VERSION = 'manyforge.program_binding.v4';
type Row = Record<string, unknown>;

export class ProgramBindingTransportError extends Error {}
const bad = (path: string, expected: string): never => {
  throw new ProgramBindingTransportError(`${path}: ${expected}`);
};
const record = (
  value: unknown, keys: readonly string[], path: string, optional: readonly string[] = [],
): Row => {
  if (value === null || typeof value !== 'object' || Array.isArray(value)) bad(path, 'closed record');
  const row = value as Row;
  const actual = Object.keys(row);
  if (actual.some((key) => !keys.includes(key))
      || keys.some((key) => !optional.includes(key) && !actual.includes(key))) bad(path, 'closed record');
  return row;
};
const array = (value: unknown, path: string, minimum = 0, maximum = MAX_ROWS): unknown[] => {
  if (!Array.isArray(value)) bad(path, 'bounded array');
  const result = value as unknown[];
  if (result.length < minimum || result.length > maximum) bad(path, 'bounded array');
  return result;
};
const text = (value: unknown, path: string, maximum = TEXT_MAX_BYTES): string => {
  if (typeof value !== 'string') bad(path, 'bounded non-empty string');
  const result = value as string;
  if (result.length < 1) bad(path, 'bounded non-empty string');
  try {
    encodeURIComponent(result);
  } catch {
    bad(path, 'valid Unicode text');
  }
  if (new TextEncoder().encode(result).length > maximum) bad(path, 'bounded non-empty string');
  return result;
};
const matchesExactly = (pattern: RegExp, value: string): boolean => (
  pattern.exec(value)?.[0] === value
);
const identity = (value: unknown, path: string): string => {
  const result = text(value, path, IDENTITY_MAX_BYTES);
  if (!matchesExactly(IDENTITY, result)) bad(path, 'portable identity');
  return result;
};
const digest = (value: unknown, path: string): string => {
  if (typeof value !== 'string') bad(path, 'lowercase SHA-256');
  const result = value as string;
  if (!matchesExactly(DIGEST, result)) bad(path, 'lowercase SHA-256');
  return result;
};
const sorted = <T>(rows: T[], key: (row: T) => string, path: string): void => {
  const keys = rows.map((row) => new TextEncoder().encode(key(row)));
  const compare = (left: Uint8Array, right: Uint8Array): number => {
    for (let i = 0; i < Math.min(left.length, right.length); i += 1) {
      if (left[i] !== right[i]) return left[i] - right[i];
    }
    return left.length - right.length;
  };
  if (keys.some((keyValue, i) => i > 0 && compare(keys[i - 1], keyValue) >= 0)) bad(path, 'canonical sorted unique keys');
};
const strings = (value: unknown, path: string, asText = false): string[] => {
  const result = array(value, path, 1).map((item, i) => (
    asText ? text(item, `${path}[${i}]`) : identity(item, `${path}[${i}]`)
  ));
  if (new Set(result).size !== result.length) bad(path, 'duplicate-free values');
  return result;
};

const reference = (value: unknown, kind: 'target_reference' | 'frame_reference' | 'body_reference' | 'signal_reference', path: string): Row => {
  const row = record(value, FIELDS[kind], path);
  identity(row.component_id, `${path}.component_id`);
  const name = kind === 'target_reference' ? 'command_target_id'
    : kind === 'frame_reference' ? 'frame_id'
      : kind === 'body_reference' ? 'collision_body_id' : 'signal_name';
  if (kind === 'signal_reference') {
    const signal = text(row[name], `${path}.${name}`, 512);
    if (signal.includes('\0')) bad(`${path}.${name}`, 'signal name without NUL');
  } else identity(row[name], `${path}.${name}`);
  return row;
};
const targetReference = (value: unknown, path: string): Row => reference(value, 'target_reference', path);
const frameReference = (value: unknown, path: string): Row => reference(value, 'frame_reference', path);
const bodyReference = (value: unknown, path: string): Row => reference(value, 'body_reference', path);
const signalReference = (value: unknown, path: string): Row => reference(value, 'signal_reference', path);
const targetKey = (row: Row): string => `${row.component_id as string}\0${row.command_target_id as string}`;
const frameKey = (row: Row): string => `${row.component_id as string}\0${row.frame_id as string}`;
const bodyKey = (row: Row): string => `${row.component_id as string}\0${row.collision_body_id as string}`;
const signalKey = (row: Row): string => `${row.component_id as string}\0${row.signal_name as string}`;
const tcpKey = (row: Row): string => `${targetKey(row.target as Row)}\0${frameKey(row.frame as Row)}`;
const tcpEntry = (value: unknown, path: string): Row => {
  const row = record(value, FIELDS.tcp_entry, path);
  targetReference(row.target, `${path}.target`);
  frameReference(row.frame, `${path}.frame`);
  return row;
};

const policyId = (value: unknown, path: string): string => {
  const result = identity(value, path);
  if (!/^[a-z][a-z0-9_.-]*$/.test(result)) bad(path, 'portable lower-case ID');
  return result;
};

const dataExchangeBindings = (value: unknown, path: string): void => {
  const index = (value: unknown, path: string): number => {
    if (typeof value !== 'number' || !Number.isInteger(value) || value < 0 || value > 0xffffffff) {
      return bad(path, 'unsigned 32-bit index');
    }
    return value;
  };
  const bindings = array(value, path, 1, NODE_POLICY_MAX_ROWS).map((item, i) => {
    const bp = `${path}[${i}]`;
    const row = record(item, FIELDS.data_exchange_binding, bp);
    const node = identity(row.node_instance_id, `${bp}.node_instance_id`);
    identity(row.component_id, `${bp}.component_id`);
    text(row.operation, `${bp}.operation`, IDENTITY_MAX_BYTES);
    index(row.operation_index, `${bp}.operation_index`);
    index(row.max_fields, `${bp}.max_fields`);
    index(row.max_text_bytes, `${bp}.max_text_bytes`);
    if (typeof row.cancellable !== 'boolean') bad(`${bp}.cancellable`, 'boolean');
    for (const [field, name, kind] of [
      ['inputs', 'name', 'data_exchange_input'],
      ['outputs', 'key', 'data_exchange_output'],
    ] as const) {
      const pp = `${bp}.${field}`;
      const names = new Set<string>();
      const indices = array(row[field], pp, 0, NODE_POLICY_MAX_ROWS).map((item, j) => {
        const rp = `${pp}[${j}]`;
        const port = record(item, FIELDS[kind], rp);
        const selected = text(port[name], `${rp}.${name}`, IDENTITY_MAX_BYTES);
        if (names.has(selected)) bad(`${rp}.${name}`, 'distinct name');
        names.add(selected);
        if (port.type !== 'bool' && port.type !== 'int64' && port.type !== 'float64'
          && port.type !== 'string' && port.type !== 'stored_pose') {
          bad(`${rp}.type`, 'data exchange value type');
        }
        return index(port.index, `${rp}.index`);
      });
      if (indices.some((current, i) => i > 0 && indices[i - 1] >= current)) {
        bad(pp, 'canonical sorted unique indexes');
      }
    }
    return node;
  });
  sorted(bindings, (node) => node, path);
};
const nodePolicy = (value: unknown, path: string): Row => {
  const row = record(value, FIELDS.node_policy, path);
  policyId(row.instance_id, `${path}.instance_id`);
  const recovery = record(row.recovery_policy, FIELDS.recovery_policy,
    `${path}.recovery_policy`, OPTIONAL_FIELDS.recovery_policy);
  if (typeof recovery.allow_intervention !== 'boolean') {
    bad(`${path}.recovery_policy.allow_intervention`, 'boolean');
  }
  const retries = recovery.max_retries;
  if (typeof retries !== 'number' || !Number.isInteger(retries)
      || retries < 0 || retries > RETRY_MAX) {
    bad(`${path}.recovery_policy.max_retries`, 'bounded integer');
  }
  const scope = Object.hasOwn(recovery, 'intervention_stop_scope')
    ? recovery.intervention_stop_scope : 'all';
  if (typeof scope !== 'string' || !INTERVENTION_STOP_SCOPES.has(scope)) {
    bad(`${path}.recovery_policy.intervention_stop_scope`, 'closed enum');
  }
  if (!STOP_POLICIES.has(row.operator_stop_policy as string)) {
    bad(`${path}.operator_stop_policy`, 'closed enum');
  }
  if (recovery.allow_intervention === false && retries === 0
      && scope === 'all'
      && row.operator_stop_policy === 'inherit') {
    bad(path, 'default node-policy rows must be omitted');
  }
  return row;
};

export function parseProgramBindingTransport(value: unknown, path: string): ProgramBindingDocument {
  const root = record(value, FIELDS.binding, path, OPTIONAL_FIELDS.binding);
  if (root.api_version !== BINDING_API_VERSION) bad(`${path}.api_version`, BINDING_API_VERSION);
  digest(root.program_binding_id, `${path}.program_binding_id`);
  ['program_revision', 'retained_bundle_id', 'graph_revision'].forEach(
    (field) => digest(root[field], `${path}.${field}`),
  );
  const env = record(root.node_environment,
    FIELDS.node_environment,
    `${path}.node_environment`);
  identity(env.catalog_id, `${path}.node_environment.catalog_id`);
  text(env.content_version, `${path}.node_environment.content_version`, IDENTITY_MAX_BYTES);
  digest(env.catalog_digest, `${path}.node_environment.catalog_digest`);
  digest(env.environment_digest, `${path}.node_environment.environment_digest`);

  const components = array(root.component_bindings, `${path}.component_bindings`, 0, ROLE_MAX_ROWS).map((item, i) => {
    const cp = `${path}.component_bindings[${i}]`;
    const component = record(item, FIELDS.component, cp);
    identity(component.component_id, `${cp}.component_id`);
    identity(component.component_type_id, `${cp}.component_type_id`);
    digest(component.component_type_revision, `${cp}.component_type_revision`);
    const models = array(component.model_bindings, `${cp}.model_bindings`).map((item2, j) => {
      const mp = `${cp}.model_bindings[${j}]`;
      const model = record(item2, FIELDS.model, mp);
      identity(model.model_role_id, `${mp}.model_role_id`);
      identity(model.model_instance_id, `${mp}.model_instance_id`);
      digest(model.model_revision, `${mp}.model_revision`);
      return model;
    });
    sorted(models, (row) => row.model_role_id as string, `${cp}.model_bindings`);
    return component;
  });
  sorted(components, (row) => row.component_id as string, `${path}.component_bindings`);
  const componentById = new Map(components.map((row) => [row.component_id as string, row]));

  const frames = array(root.frame_bindings, `${path}.frame_bindings`).map((item, i) => {
    const fp = `${path}.frame_bindings[${i}]`;
    const frame = record(item, FIELDS.frame, fp);
    frameReference(frame.reference, `${fp}.reference`);
    identity(frame.model_instance_id, `${fp}.model_instance_id`);
    digest(frame.model_revision, `${fp}.model_revision`);
    text(frame.compiled_frame_name, `${fp}.compiled_frame_name`);
    return frame;
  });
  sorted(frames, (row) => frameKey(row.reference as Row), `${path}.frame_bindings`);
  const frameByRef = new Map(frames.map((row) => [frameKey(row.reference as Row), row]));

  const bodies = array(root.collision_body_bindings, `${path}.collision_body_bindings`).map((item, i) => {
    const bp = `${path}.collision_body_bindings[${i}]`;
    const body = record(item, FIELDS.collision, bp);
    bodyReference(body.reference, `${bp}.reference`);
    identity(body.model_instance_id, `${bp}.model_instance_id`);
    digest(body.model_revision, `${bp}.model_revision`);
    strings(body.compiled_collision_body_names, `${bp}.compiled_collision_body_names`, true);
    return body;
  });
  sorted(bodies, (row) => bodyKey(row.reference as Row), `${path}.collision_body_bindings`);
  const bodyByRef = new Map(bodies.map((row) => [bodyKey(row.reference as Row), row]));

  const signals = array(root.signal_bindings, `${path}.signal_bindings`).map((item, i) => {
    const sp = `${path}.signal_bindings[${i}]`;
    const signal = record(item, FIELDS.signal, sp);
    const ref = signalReference(signal.reference, `${sp}.reference`);
    const target = targetReference(signal.target, `${sp}.target`);
    identity(signal.runtime_unit_id, `${sp}.runtime_unit_id`);
    digest(signal.signal_descriptor_digest, `${sp}.signal_descriptor_digest`);
    if (ref.component_id !== target.component_id || signal.value_type !== 'bool'
      || !['input', 'output'].includes(signal.direction as string)
      || !['sampled_only', 'captured'].includes(signal.transition_capability as string)) {
      bad(sp, 'supported exact signal contract');
    }
    return signal;
  });
  sorted(signals, (row) => signalKey(row.reference as Row), `${path}.signal_bindings`);
  const signalByRef = new Map(signals.map((row) => [signalKey(row.reference as Row), row]));

  const targets = array(root.target_bindings, `${path}.target_bindings`, 0, ROLE_MAX_ROWS).map((item, i) => {
    const tp = `${path}.target_bindings[${i}]`;
    const target = record(item, FIELDS.target, tp, OPTIONAL_FIELDS.target);
    const targetRef = targetReference(target.target, `${tp}.target`);
    if (!componentById.has(targetRef.component_id as string)) bad(tp, 'exact component binding');
    const references = [
      ['frame_references', frameReference, frameKey, frameByRef],
      ['collision_body_references', bodyReference, bodyKey, bodyByRef],
      ['signal_references', signalReference, signalKey, signalByRef],
    ] as const;
    for (const [field, parse, key, index] of references) {
      const rp = `${tp}.${field}`;
      const refs = array(target[field], rp).map((entry, j) => parse(entry, `${rp}[${j}]`));
      sorted(refs, key, rp);
      for (const ref of refs) {
        const resolved = index.get(key(ref));
        if (!resolved || (field === 'signal_references'
            && targetKey(resolved.target as Row) !== targetKey(targetRef))) bad(rp, 'exact referenced binding');
      }
    }
    const associations = array(target.frame_associations, `${tp}.frame_associations`).map((item2, j) => {
      const ap = `${tp}.frame_associations[${j}]`;
      const association = record(item2, FIELDS.frame_association, ap);
      const ref = frameReference(association.frame, `${ap}.frame`);
      const frame = frameByRef.get(frameKey(ref));
      if (!frame) bad(ap, 'exact frame binding');
      const roles = array(association.contact_body_role_ids, `${ap}.contact_body_role_ids`)
        .map((role, k) => identity(role, `${ap}.contact_body_role_ids[${k}]`));
      sorted(roles, (role) => role, `${ap}.contact_body_role_ids`);
      for (const role of roles) {
        const body = bodyByRef.get(bodyKey({component_id: ref.component_id, collision_body_id: role}));
        if (!body || body.model_instance_id !== frame!.model_instance_id
          || body.model_revision !== frame!.model_revision) bad(ap, 'same-owner exact model contact body');
      }
      return association;
    });
    sorted(associations, (row) => frameKey(row.frame as Row), `${tp}.frame_associations`);
    const frameRefs = target.frame_references as Row[];
    if (associations.length !== frameRefs.length || associations.some((row, i) =>
      frameKey(row.frame as Row) !== frameKey(frameRefs[i]))) bad(tp, 'exact frame association coverage');
    const resources = array(target.resource_role_bindings, `${tp}.resource_role_bindings`).map((item2, j) => {
      const rp = `${tp}.resource_role_bindings[${j}]`;
      const resource = record(item2, FIELDS.resource, rp);
      identity(resource.resource_role_id, `${rp}.resource_role_id`);
      const ids = strings(resource.resource_ids, `${rp}.resource_ids`);
      const names = strings(resource.compiled_resource_names, `${rp}.compiled_resource_names`, true);
      if (ids.length !== names.length) bad(rp, 'equal correspondence vectors');
      return resource;
    });
    sorted(resources, (row) => row.resource_role_id as string, `${tp}.resource_role_bindings`);
    const capabilities = array(target.capability_bindings, `${tp}.capability_bindings`).map((item2, j) => {
      const cp = `${tp}.capability_bindings[${j}]`;
      const capability = record(item2, FIELDS.capability, cp);
      identity(capability.capability_id, `${cp}.capability_id`);
      digest(capability.capability_definition_revision, `${cp}.capability_definition_revision`);
      type ReferenceRecord = 'control' | 'provider' | 'command_schema';
      const refs: [string, ReferenceRecord][] = [['control_binding', 'control'],
        ['capability_provider_binding', 'provider'], ['command_schema', 'command_schema']];
      refs.forEach(([field, kind]) => {
        if (capability[field] !== null) {
          const [id, revision] = FIELDS[kind];
          const ref = record(capability[field], FIELDS[kind], `${cp}.${field}`);
          identity(ref[id], `${cp}.${field}.${id}`);
          digest(ref[revision], `${cp}.${field}.${revision}`);
        }
      });
      if (capability.control_binding === null && capability.capability_provider_binding === null) bad(cp, 'control or provider resolution');
      return capability;
    });
    sorted(capabilities, (row) => row.capability_id as string, `${tp}.capability_bindings`);
    if ('default_tcp' in target) tcpEntry(target.default_tcp, `${tp}.default_tcp`);
    if ('robot_tcps' in target) {
      const tcpPath = `${tp}.robot_tcps`;
      const tcps = array(target.robot_tcps, tcpPath).map((item2, j) => {
        const rp = `${tcpPath}[${j}]`;
        const tcp = record(item2, FIELDS.robot_tcp, rp);
        const entry = tcpEntry(tcp.entry, `${rp}.entry`);
        const frame = record(tcp.frame, FIELDS.frame, `${rp}.frame`);
        const ref = frameReference(frame.reference, `${rp}.frame.reference`);
        identity(frame.model_instance_id, `${rp}.frame.model_instance_id`);
        digest(frame.model_revision, `${rp}.frame.model_revision`);
        text(frame.compiled_frame_name, `${rp}.frame.compiled_frame_name`);
        if (frameKey(entry.frame as Row) !== frameKey(ref)) bad(rp, 'TCP entry/frame correspondence');
        const roles = array(tcp.contact_body_role_ids, `${rp}.contact_body_role_ids`)
          .map((role, k) => identity(role, `${rp}.contact_body_role_ids[${k}]`));
        sorted(roles, (role) => role, `${rp}.contact_body_role_ids`);
        if (typeof tcp.end_effector !== 'boolean' || typeof tcp.component_default !== 'boolean') bad(rp, 'TCP boolean marks');
        return tcp;
      });
      sorted(tcps, (row) => tcpKey(row.entry as Row), tcpPath);
    }
    return target;
  });
  sorted(targets, (row) => targetKey(row.target as Row), `${path}.target_bindings`);
  const targetByRef = new Map(targets.map((row) => [targetKey(row.target as Row), row]));
  targets.forEach((target, index) => {
    if (!('pneumatic_io' in target)) return;
    const pp = `${path}.target_bindings[${index}].pneumatic_io`;
    const route = record(target.pneumatic_io, FIELDS.pneumatic_io, pp);
    if (!(target.capability_bindings as Row[]).some((item) => item.capability_id === 'tool.gripper.command')) bad(pp, 'gripper command target');
    const outputs = array(route.outputs, `${pp}.outputs`, 1, 2).map((item, i) => record(item, FIELDS.pneumatic_output, `${pp}.outputs[${i}]`));
    const inputs = array(route.inputs, `${pp}.inputs`, 0, 4).map((item, i) => record(item, FIELDS.pneumatic_input, `${pp}.inputs[${i}]`));
    for (const [rows, kind] of [[outputs, 'output'], [inputs, 'input']] as const) {
      rows.forEach((row, i) => {
        const rp = `${pp}.${kind}s[${i}]`;
        const ref = signalReference(row.signal, `${rp}.signal`);
        if (kind === 'output') {
          if (typeof row.open_value !== 'boolean' || typeof row.close_value !== 'boolean') bad(rp, 'boolean output levels');
        } else if (!['open', 'closed', 'pressure', 'workpiece_grasped'].includes(row.input as string)) bad(rp, 'known pneumatic input');
        const signal = signalByRef.get(signalKey(ref));
        const selected = signal && targetByRef.get(targetKey(signal.target as Row));
        const selectedSignals = selected?.signal_references as Row[] | undefined;
        const selectedCapabilities = selected?.capability_bindings as Row[] | undefined;
        const required = kind === 'output' ? 'io.gpio.set_output' : 'io.gpio.get_input';
        if (!signal || signal.direction !== kind || !selected
          || !selectedSignals?.some((item) => signalKey(item) === signalKey(ref))
          || !selectedCapabilities?.some((item) => item.capability_id === required)) bad(rp, 'exact bound I/O signal and capability');
      });
    }
    sorted(outputs, (row) => signalKey(row.signal as Row), `${pp}.outputs`);
    sorted(inputs, (row) => row.input as string, `${pp}.inputs`);
  });

  const nodePolicies = array(root.node_policies, `${path}.node_policies`, 0, NODE_POLICY_MAX_ROWS)
    .map((item, i) => nodePolicy(item, `${path}.node_policies[${i}]`));
  sorted(nodePolicies, (row) => row.instance_id as string, `${path}.node_policies`);

  const ruleBodies = array(root.collision_rule_bodies, `${path}.collision_rule_bodies`, 0, ROLE_MAX_ROWS).map((item, i) => {
    const bp = `${path}.collision_rule_bodies[${i}]`;
    const body = record(item, FIELDS.collision_rule_body, bp);
    const ref = bodyReference(body.body, `${bp}.body`);
    if (body.model_role_id !== null) identity(body.model_role_id, `${bp}.model_role_id`);
    identity(body.model_instance_id, `${bp}.model_instance_id`);
    digest(body.model_revision, `${bp}.model_revision`);
    const ids = strings(body.collision_body_ids, `${bp}.collision_body_ids`, true);
    const expected = ids.map((_, k) => COLLISION_BODY_ID
      .replace('{controllable_component_id}', ref.component_id as string)
      .replace('{model_instance_id}', body.model_instance_id as string)
      .replace('{collision_body_role_id}', ref.collision_body_id as string)
      .replace('{index}', String(k)));
    if (ids.some((id, k) => id !== expected[k])) bad(bp, 'generated collision body IDs');
    const collision = bodyByRef.get(bodyKey(ref));
    if (!collision || collision.model_instance_id !== body.model_instance_id
        || collision.model_revision !== body.model_revision
        || (collision.compiled_collision_body_names as unknown[]).length !== ids.length) bad(bp, 'collision correspondence');
    if (body.model_role_id !== null) {
      const component = componentById.get(ref.component_id as string);
      const models = component?.model_bindings as Row[] | undefined;
      if (!models || models.filter((row) => row.model_role_id === body.model_role_id
        && row.model_instance_id === body.model_instance_id && row.model_revision === body.model_revision).length !== 1) bad(bp, 'model correspondence');
    }
    return body;
  });
  sorted(ruleBodies, (row) => bodyKey(row.body as Row), `${path}.collision_rule_bodies`);
  // Present only when non-empty; every slider is a collision rule body.
  if ('collision_rule_spring_sliders' in root) {
    const ruleBodyKeys = new Set(ruleBodies.map((row) => bodyKey(row.body as Row)));
    const sliders = array(root.collision_rule_spring_sliders, `${path}.collision_rule_spring_sliders`, 1, ROLE_MAX_ROWS).map((item, i) => {
      const sp = `${path}.collision_rule_spring_sliders[${i}]`;
      const slider = record(item, FIELDS.collision_rule_spring_slider, sp);
      if (!ruleBodyKeys.has(bodyKey(bodyReference(slider.body, `${sp}.body`)))) bad(sp, 'collision rule body');
      const axis = array(slider.axis, `${sp}.axis`, 3, 3);
      const numbers = [...axis, slider.stroke_m, slider.max_compression_step_m];
      if (numbers.some((x) => typeof x !== 'number' || !Number.isFinite(x))) bad(sp, 'finite numbers');
      if (!(Math.abs(Math.hypot(...(axis as number[])) - 1) <= 1e-9)
        || !((slider.stroke_m as number) > 0) || !((slider.max_compression_step_m as number) > 0)) bad(sp, 'unit axis, stroke and step above 0');
      return slider;
    });
    sorted(sliders, (row) => bodyKey(row.body as Row), `${path}.collision_rule_spring_sliders`);
  }
  if ('data_exchange_bindings' in root) {
    dataExchangeBindings(root.data_exchange_bindings, `${path}.data_exchange_bindings`);
  }
  const provenance = record(root.provenance, FIELDS.provenance, `${path}.provenance`);
  ['binding_compiler_contract_digest']
    .forEach((field) => digest(provenance[field], `${path}.provenance.${field}`));
  ['source_records', 'resolved_output_records'].forEach((field) => {
    const records = array(provenance[field], `${path}.provenance.${field}`, 0, PROVENANCE_MAX_ROWS).map((item, i) => {
      const rp = `${path}.provenance.${field}[${i}]`;
      const source = record(item, FIELDS.provenance_record, rp);
      if (typeof source.record_kind !== 'string' || !KINDS.has(source.record_kind as CatalogRecordKind)) bad(`${rp}.record_kind`, 'CatalogRecordKind');
      identity(source.record_id, `${rp}.record_id`); digest(source.revision, `${rp}.revision`);
      return source;
    });
    sorted(records, (row) => `${row.record_kind}\u0000${row.record_id}\u0000${row.revision}`, `${path}.provenance.${field}`);
  });
  // Deliberately no browser hash: Headless and HeadlessHttpClient verify the
  // exact owner-issued document before forwarding; this synchronous parser is
  // on the 500-ms polling path and enforces every self-contained wire rule.
  return value as ProgramBindingDocument;
}
