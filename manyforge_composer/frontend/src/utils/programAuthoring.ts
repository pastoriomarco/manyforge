import type {
  BlackboardKeyDeclaration,
  CatalogEntry,
  CatalogJsonSchema,
  JsonValue,
  ProgramAuthoringDocument,
  ProgramFormulaReferences,
  ProgramParameterDeclaration,
  ProgramTreeNode,
  ProgramValueSource,
} from '../types/api';
import {
  groupByNamespace,
  NODE_OUTCOME_NAMESPACE,
  NODE_OUTCOME_VALUES,
  INTERRUPT_NODE_OUTCOME_VALUES,
  INTERRUPT_STATE_NAMESPACE,
  INTERRUPT_STATE_VALUES,
  MOTION_GROUP_STATE_NAMESPACE,
  MOTION_GROUP_STATE_VALUES,
} from './blackboardNamespaces';
import { hasSourcesWithin } from './valuePaths';

/**
 * Motion nodes that retry automatically, and the parameters that tune it. The
 * parameters are literal-only. Mirrors the backend's
 * AUTOMATIC_RETRY_NODE_IDS and AUTOMATIC_RETRY_LITERAL_PARAMETERS.
 */
export const AUTOMATIC_RETRY = {
  nodeIds: ['motion.move_to_joint_target', 'motion.move_to_pose', 'motion.follow_cartesian_path'],
  parameterIds: ['automatic_retries', 'automatic_retry_delay_s'],
} as const;

/** The two motion nodes with a per-node interrupt rule. */
export const INTERRUPT_MOTION_NODE_IDS = ['motion.move_until_signal', 'motion.probe_search'] as const;

/**
 * The keys a Draft's nodes may read: its declared keys plus the system-owned
 * outcome key `node_outcome.<instance_id>` of every motion node (the plain
 * motion nodes and the two interrupt nodes) and the
 * read-only `interrupt_state.<rule_id>` key of every known global rule and
 * the read-only `motion_group_state.<group_id>` key of `all` and of every
 * execution group a node names. All are declared by the Program validator,
 * never authored.
 */
export function programBlackboardKeys(
  program: Pick<ProgramAuthoringDocument, 'blackboard' | 'forest'>,
  globalRuleIds: readonly string[] = [],
): BlackboardKeyDeclaration[] {
  const keys = [...(program.blackboard?.keys ?? [])];
  const motion: readonly string[] = AUTOMATIC_RETRY.nodeIds;
  const interrupt: readonly string[] = INTERRUPT_MOTION_NODE_IDS;
  const groups = new Set<string>(['all']);
  const pending = [...(program.forest ?? [])];
  for (let node = pending.pop(); node !== undefined; node = pending.pop()) {
    if (Array.isArray(node.execution_groups)) node.execution_groups.forEach((group) => groups.add(group));
    if (motion.includes(node.node_id) || interrupt.includes(node.node_id)) {
      const values = interrupt.includes(node.node_id)
        ? INTERRUPT_NODE_OUTCOME_VALUES : NODE_OUTCOME_VALUES;
      keys.push({
        key: `${NODE_OUTCOME_NAMESPACE}.${node.instance_id}`,
        type: 'string',
        access: 'read',
        persistence: 'run',
        description: `Last outcome of motion node ${node.instance_id}: ${values.join(' | ')}`,
      });
    }
    pending.push(...node.children);
  }
  for (const group of groups) {
    keys.push({
      key: `${MOTION_GROUP_STATE_NAMESPACE}.${group}`,
      type: 'string',
      access: 'read',
      persistence: 'run',
      description: `State of motion group ${group}: ${MOTION_GROUP_STATE_VALUES.join(' | ')} (ready = waiting for Run, held = stopped)`,
    });
  }
  for (const ruleId of new Set(globalRuleIds)) {
    keys.push({
      key: `${INTERRUPT_STATE_NAMESPACE}.${ruleId}`,
      type: 'string',
      access: 'read',
      persistence: 'persistent',
      description: `Current state of global interrupt rule ${ruleId}: ${INTERRUPT_STATE_VALUES.join(' | ')}`,
    });
  }
  return keys.sort((left, right) => (left.key < right.key ? -1 : left.key > right.key ? 1 : 0));
}

const RELATIVE_RETRY_REASON = 'Not retried automatically: relative to the robot\'s own position.';

// Literal-only parameters: no value-source binding is offered.
const FORBIDDEN_DYNAMIC_PARAMETERS = new Set<string>([
  ...AUTOMATIC_RETRY.parameterIds,
  'preemption_priority',
  'preempted_result',
  // Collision rules are literal rows; only a Scene object selection reads a key.
  'collision_rules',
  'model_endpoint_alias',
  'prompt_template_id',
  // Interrupt rule fields of the two interrupt motion nodes.
  'interrupt_condition',
  'stop_mode',
  'activation_mode',
  'on_signal',
  'on_no_signal',
  'priority',
  'stop_entry_stage_id',
  'success_through_stage_id',
  // Node Mock simulation rows are literal-only.
  'mock_simulation',
  // The attach node's grasp-lost policy is a literal object.
  'on_grasp_lost',
]);

/** The attach node's key is set to true by the Runner when the object is lost. */
const EVENT_KEY_PARAMETERS: Readonly<Record<string, Readonly<Record<string, string>>>> = {
  'scene.attach_carried_object': { on_grasp_lost: 'bool' },
};

function eventKeyType(entry: CatalogEntry, parameterId: string): string | null {
  return EVENT_KEY_PARAMETERS[entry.id]?.[parameterId] ?? null;
}

export interface FlatProgramNode {
  node: ProgramTreeNode;
  parentId: string | null;
  index: number;
  depth: number;
}

export interface ProgramBindingCandidate {
  nodeId: string;
  nodeLabel: string;
  fieldName: string;
}

export interface ProgramParameterUsage {
  nodeId: string;
  nodeLabel: string;
  fieldName: string;
}

export interface BlackboardUsage extends ProgramParameterUsage {
  field: string | null;
}

/** One formula that reads a declaration: a node field's or a computed key's. */
export type FormulaUsage =
  | { kind: 'node'; nodeId: string; path: string }
  | { kind: 'computed_key'; key: string };

export interface FormulaUsages {
  /** By parameter ID. */
  parameters: Record<string, FormulaUsage[]>;
  /** By blackboard key. */
  keys: Record<string, FormulaUsage[]>;
}

export const PROGRAM_MOTION_FIELDS = [
  'velocity_scale',
  'acceleration_scale',
  'translation_tol_m',
  'blend_radius_m',
] as const;

export const PROGRAM_MOTION_CEILING_FIELDS = [
  'velocity_scale',
  'acceleration_scale',
] as const;

export type ProgramMotionField = typeof PROGRAM_MOTION_FIELDS[number];

export interface ProgramMotionValues {
  velocity_scale: number;
  acceleration_scale: number;
  translation_tol_m: number;
  blend_radius_m: number;
}

export interface ProgramMotionConfiguration {
  /**
   * The Program parameter each motion-default field inherits: the one of the
   * same name, when the Program declares it. An undeclared field has no
   * binding, and nodes use their own or the catalog value.
   */
  bindings: Partial<Record<ProgramMotionField, string>>;
  /** The declared finite numeric default of each bound field. */
  values: Partial<ProgramMotionValues>;
  /** Nodes whose field inherits the Program parameter. */
  usageCounts: Record<ProgramMotionField, number>;
  /** Nodes whose field reads another value source (checked when the move starts). */
  dynamicCounts: Record<ProgramMotionField, number>;
  /** Nodes that accept the field. */
  applicableCounts: Record<ProgramMotionField, number>;
}

export type ProgramMotionConfigurationResult =
  | { available: true; configuration: ProgramMotionConfiguration }
  | { available: false; reason: string };

export interface ProgramSemanticChoice {
  value: string;
  label: string;
  group?: string;
}

export type ProgramSemanticCreateTarget =
  | 'blackboard_key'
  | 'program_parameter'
  | 'scene_resource';

function motionFieldCounts(): Record<ProgramMotionField, number> {
  return Object.fromEntries(
    PROGRAM_MOTION_FIELDS.map((field) => [field, 0]),
  ) as Record<ProgramMotionField, number>;
}

/**
 * Resolve Program-wide motion defaults per field: a motion-default field
 * inherits the Program parameter of the same name, when the Program declares
 * one. Each field stands alone; an undeclared field leaves the others usable.
 */
export function deriveProgramMotionConfiguration(
  program: Pick<ProgramAuthoringDocument, 'parameters' | 'forest'>,
  entries: CatalogEntry[],
): ProgramMotionConfigurationResult {
  if (entries.length === 0) {
    return {
      available: false,
      reason: 'The node catalog is unavailable, so motion bindings cannot be identified.',
    };
  }
  const catalog = new Map(entries.map((entry) => [entry.id, entry]));
  const usageCounts = motionFieldCounts();
  const dynamicCounts = motionFieldCounts();
  const applicableCounts = motionFieldCounts();
  const unknownNodes = new Set<string>();
  const declarations = new Map(
    (program.parameters ?? []).map((parameter) => [parameter.parameter_id, parameter]),
  );

  for (const { node } of flattenProgramForest(program.forest)) {
    const entry = catalog.get(node.node_id);
    if (!entry) {
      unknownNodes.add(node.node_id);
      continue;
    }
    const fields = new Set(entry.parameters.map((parameter) => parameter.id));
    for (const field of PROGRAM_MOTION_FIELDS) {
      if (!fields.has(field)) continue;
      applicableCounts[field] += 1;
      const source = node.value_sources?.[field];
      if (source === undefined) continue;
      if (source.kind === 'program_parameter' && source.reference === field) {
        usageCounts[field] += 1;
      } else {
        dynamicCounts[field] += 1;
      }
    }
  }

  if (unknownNodes.size > 0) {
    return {
      available: false,
      reason: `Catalog definitions are missing for ${[...unknownNodes].sort().join(', ')}.`,
    };
  }

  const bindings: Partial<Record<ProgramMotionField, string>> = {};
  const values: Partial<ProgramMotionValues> = {};
  for (const field of PROGRAM_MOTION_FIELDS) {
    const declaration = declarations.get(field);
    if (declaration === undefined) continue;
    bindings[field] = field;
    if (
      ['float64', 'int64'].includes(declaration.type)
      && typeof declaration.default === 'number'
      && Number.isFinite(declaration.default)
    ) {
      values[field] = declaration.default;
    }
  }
  return {
    available: true,
    configuration: { bindings, values, usageCounts, dynamicCounts, applicableCounts },
  };
}

/** Program motion defaults that also seed manual Cartesian moves. */
export const PROGRAM_MANUAL_CARTESIAN_FIELDS: readonly ProgramMotionField[] = [
  'translation_tol_m',
];

/** What makes one Program parameter a Program motion default. */
export interface ProgramMotionDefaultRole {
  field: ProgramMotionField;
  /** Motion-node fields bound to it, out of all that accept this field. */
  bound: number;
  applicable: number;
  /** Velocity and acceleration: node values may not exceed it. */
  ceiling: boolean;
  /** Also the default for manual Cartesian moves. */
  manualDefault: boolean;
}

/**
 * Program parameters acting as Program motion defaults, by parameter ID,
 * from the same resolver as the Motion defaults settings and the manual
 * Cartesian defaults. Empty when that resolver cannot identify them.
 */
export function programMotionDefaultRoles(
  result: ProgramMotionConfigurationResult,
): Map<string, ProgramMotionDefaultRole> {
  const roles = new Map<string, ProgramMotionDefaultRole>();
  if (!result.available) return roles;
  const { bindings, usageCounts, applicableCounts } = result.configuration;
  for (const field of PROGRAM_MOTION_FIELDS) {
    const binding = bindings[field];
    if (binding === undefined) continue;
    roles.set(binding, {
      field,
      bound: usageCounts[field],
      applicable: applicableCounts[field],
      ceiling: (PROGRAM_MOTION_CEILING_FIELDS as readonly string[]).includes(field),
      manualDefault: PROGRAM_MANUAL_CARTESIAN_FIELDS.includes(field),
    });
  }
  return roles;
}

function compatibleBlackboardKeys(
  entry: CatalogEntry,
  parameterId: string,
  keys: BlackboardKeyDeclaration[],
): BlackboardKeyDeclaration[] {
  const reads = entry.blackboard.reads.filter(
    (binding) => binding.keyParameter === parameterId,
  );
  const writes = entry.blackboard.writes.filter(
    (binding) => binding.keyParameter === parameterId,
  );
  const eventType = eventKeyType(entry, parameterId);
  if (eventType !== null) {
    return keys.filter((key) => key.type === eventType && key.access !== 'read'
      && key.expression === undefined);
  }
  const expectedTypes = new Set([...reads, ...writes].map((binding) => binding.valueType));
  return keys.filter((key) => (
    (expectedTypes.size === 0 || expectedTypes.has(key.type))
    && (reads.length === 0 || key.access !== 'write')
    && (writes.length === 0 || (key.access !== 'read' && key.expression === undefined))
  ));
}

/**
 * Project one semantic field's choices from the immutable catalog plus the
 * exact current authoring Draft. This is presentation data only; the backend
 * validates the submitted identity again under the Draft fence.
 */
export function programSemanticChoices(
  schema: CatalogJsonSchema,
  _node: ProgramTreeNode,
  entry: CatalogEntry,
  parameterId: string,
  program: ProgramAuthoringDocument,
  globalRuleIds: readonly string[] = [],
): ProgramSemanticChoice[] {
  const semanticType = schema['x-manyforge-semantic-type'];
  const choices: ProgramSemanticChoice[] = [];
  if (semanticType === 'parameter_ref') {
    for (const parameter of program.parameters ?? []) {
      choices.push({
        value: parameter.parameter_id,
        label: parameter.parameter_id,
        group: 'Program parameters',
      });
    }
  } else if (semanticType === 'blackboard_key') {
    const compatible = compatibleBlackboardKeys(entry, parameterId, programBlackboardKeys(program, globalRuleIds));
    for (const group of groupByNamespace(compatible, (key) => key.key)) {
      for (const key of group.items) {
        choices.push({ value: key.key, label: key.key, group: group.label });
      }
    }
  } else if (semanticType === 'scene_resource') {
    for (const resource of program.scene ?? []) {
      choices.push({
        value: resource.scene_resource_id,
        label: resource.scene_resource_id,
        group: 'Scene resources',
      });
    }
  }
  // Keys keep their namespace order: root first, node outcomes last.
  if (semanticType === 'blackboard_key') return choices;
  const unique = new Map(choices.map((choice) => [choice.value, choice]));
  return [...unique.values()].sort((left, right) =>
    (left.group ?? '').localeCompare(right.group ?? '')
      || left.label.localeCompare(right.label));
}

export function programSemanticCreateTarget(
  semanticType: string | undefined,
): ProgramSemanticCreateTarget | null {
  if (semanticType === 'blackboard_key') return 'blackboard_key';
  if (semanticType === 'parameter_ref') return 'program_parameter';
  if (semanticType === 'scene_resource') return 'scene_resource';
  return null;
}

export function programSemanticExpectedType(
  entry: CatalogEntry,
  parameterId: string,
  semanticType: string | undefined,
): string | null {
  if (semanticType === 'scene_resource') return 'scene_resource';
  if (semanticType !== 'blackboard_key') return null;
  const eventType = eventKeyType(entry, parameterId);
  if (eventType !== null) return eventType;
  const types = new Set([
    ...entry.blackboard.reads,
    ...entry.blackboard.writes,
  ].filter((binding) => binding.keyParameter === parameterId)
    .map((binding) => binding.valueType));
  return types.size === 1 ? [...types][0] as string : null;
}

export function programSemanticExpectedAccess(
  entry: CatalogEntry,
  parameterId: string,
): 'read' | 'write' | 'read_write' | null {
  // The Program reads the key it lets the Runner write.
  if (eventKeyType(entry, parameterId) !== null) return 'read_write';
  const reads = entry.blackboard.reads.some(
    (binding) => binding.keyParameter === parameterId,
  );
  const writes = entry.blackboard.writes.some(
    (binding) => binding.keyParameter === parameterId,
  );
  if (reads && writes) return 'read_write';
  if (reads) return 'read';
  if (writes) return 'write';
  return null;
}

export function flattenProgramTree(root: ProgramTreeNode): FlatProgramNode[] {
  return flattenProgramForest([root]);
}

/** Text of a validation location: the node's display label (its instance id,
 *  as the tree and inspector show it) with the path as tooltip; the path alone
 *  when no node exists. */
export function programLocationText(
  location: { node_instance_id: string | null; path: string },
): { text: string; title: string | undefined } {
  return location.node_instance_id === null
    ? { text: location.path, title: undefined }
    : { text: location.node_instance_id, title: location.path };
}

export function flattenProgramForest(roots: ProgramTreeNode[]): FlatProgramNode[] {
  const result: FlatProgramNode[] = [];
  const visit = (
    node: ProgramTreeNode,
    parentId: string | null,
    index: number,
    depth: number,
  ) => {
    result.push({ node, parentId, index, depth });
    node.children.forEach((child, childIndex) =>
      visit(child, node.instance_id, childIndex, depth + 1),
    );
  };
  roots.forEach((root, index) => visit(root, null, index, 0));
  return result;
}

/** Draft-only inheritance preview; runtime uses the backend's captured selection. */
export function inheritedProgramExecutionGroups(
  roots: ProgramTreeNode[],
  instanceId: string | null,
): string[] {
  if (instanceId === null) return [];
  const visit = (node: ProgramTreeNode, inherited: string[]): string[] | null => {
    if (node.instance_id === instanceId) return inherited;
    const groups = Array.isArray(node.execution_groups) ? node.execution_groups
      : node.execution_groups === 'all' ? [] : inherited;
    for (const child of node.children) {
      const found = visit(child, groups);
      if (found !== null) return found;
    }
    return null;
  };
  for (const root of roots) {
    const found = visit(root, []);
    if (found !== null) return found;
  }
  return [];
}

/** Resolve one backend diagnostic path to its retained node, without deriving validity. */
export function programDiagnosticNodeId(
  roots: ProgramTreeNode[],
  path: string,
): string | null {
  const rootMatch = /^forest\[(\d+)]/.exec(path);
  if (!rootMatch) return null;
  let node = roots[Number(rootMatch[1])];
  if (!node) return null;
  let remainder = path.slice(rootMatch[0].length);
  while (remainder.startsWith('.children[')) {
    const childMatch = /^\.children\[(\d+)]/.exec(remainder);
    if (!childMatch) return null;
    node = node.children[Number(childMatch[1])];
    if (!node) return null;
    remainder = remainder.slice(childMatch[0].length);
  }
  return node.instance_id;
}

function flattenProgramSource(
  source: ProgramTreeNode | ProgramTreeNode[],
): FlatProgramNode[] {
  return Array.isArray(source)
    ? flattenProgramForest(source)
    : flattenProgramTree(source);
}

export function nextProgramInstanceId(
  nodeId: string,
  existingIds: Iterable<string>,
): string {
  const stem = nodeId
    .toLocaleLowerCase()
    .replace(/[^a-z0-9_.-]+/g, '_')
    .replace(/^[^a-z]+/, '')
    .replace(/_+$/g, '') || 'node';
  const existing = new Set(existingIds);
  if (!existing.has(stem)) return stem;
  let suffix = 2;
  while (existing.has(`${stem}_${suffix}`)) suffix += 1;
  return `${stem}_${suffix}`;
}

export function catalogDefaultParameters(entry: CatalogEntry): Record<string, JsonValue> {
  return Object.fromEntries(
    entry.parameters
      .filter((parameter) => parameter.hasDefault)
      .map((parameter) => [parameter.id, parameter.default as JsonValue]),
  );
}

export function schemaAcceptsProgramType(
  schema: CatalogJsonSchema,
  programType: string,
): boolean {
  const semanticType = schema['x-manyforge-semantic-type'];
  if (semanticType === 'scene_resource') return programType === 'scene_resource';
  if (semanticType) return false;
  // A value of one of several Program types (a prompt-template variable);
  // a key-typed value is narrowed to its key's type before it gets here.
  if (schema.anyOf !== undefined && schema['x-manyforge-value-type-from-key'] === undefined) {
    return schema.anyOf.some((branch) => schemaAcceptsProgramType(branch, programType));
  }
  if (programType === 'float64') return schema.type === 'number';
  if (programType === 'int64') return schema.type === 'integer';
  if (programType === 'bool') return schema.type === 'boolean';
  if (programType === 'string') return schema.type === 'string';
  if (programType === 'string_list') {
    return schema.type === 'array' && schema.items?.type === 'string';
  }
  if (programType === 'cartesian_path') {
    return schema.type === 'array'
      && schema.items?.type === 'object'
      && schema.items.properties?.position_m !== undefined
      && schema.items.properties?.orientation !== undefined;
  }
  if (programType === 'coordinate_position') {
    return schema.type === 'object'
      && schema.properties?.kind !== undefined
      && schema.properties?.value_m !== undefined
      && schema.properties?.value_rad !== undefined;
  }
  if (programType === 'stored_pose') {
    return schema.type === 'object'
      && schema.properties?.position_m !== undefined
      && schema.properties?.orientation !== undefined;
  }
  return false;
}

function selectorParameterIds(entry: CatalogEntry): Set<string> {
  return new Set(entry.requiredCapabilities.flatMap((requirement) => [
    requirement.targetParameter,
    requirement.componentParameter,
    requirement.whenParameter,
  ].filter((value): value is string => value !== undefined)));
}

/** Whether any value of this parameter may come from a parameter, a key or a formula; effect selectors never do. */
export function catalogParameterSourceable(entry: CatalogEntry, parameterId: string): boolean {
  return entry.parameters.some((field) => field.id === parameterId)
    && !FORBIDDEN_DYNAMIC_PARAMETERS.has(parameterId)
    && !selectorParameterIds(entry).has(parameterId);
}

export function collectProgramBindingCandidates(
  root: ProgramTreeNode | ProgramTreeNode[],
  entries: CatalogEntry[],
  parameter: ProgramParameterDeclaration,
): ProgramBindingCandidate[] {
  const catalog = new Map(entries.map((entry) => [entry.id, entry]));
  const candidates: ProgramBindingCandidate[] = [];
  for (const { node } of flattenProgramSource(root)) {
    const entry = catalog.get(node.node_id);
    if (!entry) continue;
    for (const field of entry.parameters) {
      if (
        hasSourcesWithin(node.value_sources, field.id)
        || !catalogParameterSourceable(entry, field.id)
        || !schemaAcceptsProgramType(field.schema, parameter.type)
      ) {
        continue;
      }
      candidates.push({
        nodeId: node.instance_id,
        nodeLabel: node.instance_id,
        fieldName: field.id,
      });
    }
  }
  return candidates.sort((left, right) =>
    left.nodeLabel === right.nodeLabel
      ? left.fieldName.localeCompare(right.fieldName)
      : left.nodeLabel.localeCompare(right.nodeLabel),
  );
}

export function collectProgramParameterUsages(
  root: ProgramTreeNode | ProgramTreeNode[],
): Record<string, ProgramParameterUsage[]> {
  const usages = new Map<string, ProgramParameterUsage[]>();
  for (const { node } of flattenProgramSource(root)) {
    for (const [fieldName, source] of Object.entries(node.value_sources ?? {})) {
      if (source.kind !== 'program_parameter') continue;
      usages.set(source.reference, [
        ...(usages.get(source.reference) ?? []),
        {
          nodeId: node.instance_id,
          nodeLabel: node.instance_id,
          fieldName,
        },
      ]);
    }
  }
  return Object.fromEntries(
    [...usages.entries()].map(([parameterId, rows]) => [
      parameterId,
      rows.sort((left, right) =>
        left.nodeLabel === right.nodeLabel
          ? left.fieldName.localeCompare(right.fieldName)
          : left.nodeLabel.localeCompare(right.nodeLabel),
      ),
    ]),
  );
}

export function collectBlackboardUsages(
  root: ProgramTreeNode | ProgramTreeNode[],
): Record<string, BlackboardUsage[]> {
  const usages = new Map<string, BlackboardUsage[]>();
  for (const { node } of flattenProgramSource(root)) {
    for (const [fieldName, source] of Object.entries(node.value_sources ?? {})) {
      if (source.kind !== 'blackboard_key' && source.kind !== 'blackboard_field') {
        continue;
      }
      usages.set(source.reference, [
        ...(usages.get(source.reference) ?? []),
        {
          nodeId: node.instance_id,
          nodeLabel: node.instance_id,
          fieldName,
          field: source.kind === 'blackboard_field' ? source.field ?? null : null,
        },
      ]);
    }
  }
  return Object.fromEntries(
    [...usages.entries()].map(([key, rows]) => [
      key,
      rows.sort((left, right) =>
        left.nodeLabel === right.nodeLabel
          ? left.fieldName.localeCompare(right.fieldName)
          : left.nodeLabel.localeCompare(right.nodeLabel),
      ),
    ]),
  );
}

/** The title of a Remove button guarded by its usages: the usages it would break, or the plain action when free. */
export function removeGuardTitle(usages: readonly string[], freeTitle: string): string {
  return usages.length > 0 ? usages.join(', ') : freeTitle;
}

/**
 * Why a motion node's automatic-retry field is locked, or null.
 * A literal relative joint move is never retried; a relative pose or
 * path is not retried unless it names a target_reference, literal or bound. A
 * bound target_mode is resolved per attempt by the runner, so nothing locks.
 */
export function automaticRetryLockReason(
  nodeId: string,
  node: Pick<ProgramTreeNode, 'parameters' | 'value_sources'>,
  parameterId: string,
): string | null {
  if (!(AUTOMATIC_RETRY.parameterIds as readonly string[]).includes(parameterId)) return null;
  if (!(AUTOMATIC_RETRY.nodeIds as readonly string[]).includes(nodeId)) return null;
  if (node.value_sources?.target_mode !== undefined) return null;
  if (node.parameters.target_mode !== 'relative') return null;
  const hasReference = (node.parameters.target_reference ?? node.value_sources?.target_reference ?? null) !== null;
  return nodeId === 'motion.move_to_joint_target' || !hasReference ? RELATIVE_RETRY_REASON : null;
}

/** Group the backend's per-formula names by the declaration each one reads. */
export function collectFormulaUsages(references: ProgramFormulaReferences): FormulaUsages {
  const usages: FormulaUsages = { parameters: {}, keys: {} };
  const add = (names: string[], usage: FormulaUsage) => {
    for (const name of names) {
      const separator = name.indexOf('.');
      const group = name.slice(0, separator) === 'param' ? usages.parameters : usages.keys;
      const id = name.slice(separator + 1);
      group[id] = [...(group[id] ?? []), usage];
    }
  };
  for (const [key, names] of Object.entries(references.computedKeys)) {
    add(names, { kind: 'computed_key', key });
  }
  for (const [nodeId, formulas] of Object.entries(references.nodes)) {
    for (const [path, names] of Object.entries(formulas)) {
      add(names, { kind: 'node', nodeId, path });
    }
  }
  return usages;
}

export function formulaUsageLabel(usage: FormulaUsage): string {
  return usage.kind === 'node'
    ? `formula in ${usage.nodeId} at ${usage.path}`
    : `formula of key ${usage.key}`;
}

export function resolveProgramParameterLiteralValue(
  source: ProgramValueSource | undefined,
  currentLiteral: JsonValue | undefined,
  catalogDefault: JsonValue | undefined,
  programParameters: ProgramParameterDeclaration[],
): JsonValue | undefined {
  if (source?.kind !== 'program_parameter') {
    return currentLiteral ?? catalogDefault;
  }
  const declaration = programParameters.find(
    (parameter) => parameter.parameter_id === source.reference,
  );
  return declaration?.default ?? catalogDefault;
}
