import type { DeploymentLane, LaneReadinessProblem } from './deploymentLanes';
import type { ApplicationStartId } from '../api/applicationIdentity';
import type { ApplyResult, IoOutputWriteDetail, ProgramRunEnd, TypedError } from './components';
import type { ProgramBindingDocument } from './programBindingTransport.generated';
import type { Nanoseconds } from './nanoseconds';
import type { AuthoringWorkspaceIdentity } from './headless';
import type {
  MotionPreviewReceipt,
  RuntimeScaleControlSelector,
  RuntimeScaleControlStatus,
} from './robotControl';
export type { ProgramBindingDocument } from './programBindingTransport.generated';

export type ArtifactKind = 'program' | 'deployment' | 'mesh';
/**
 * What a folder browse lists: one artifact kind, a generated tool's meshes
 * (`tool_mesh`: .stl, .dae), or folders only (`scenario`).
 */
export type FileBrowseKind = ArtifactKind | 'tool_mesh' | 'scenario';

export interface RuntimeAvailability {
  code: string;
  message: string;
}

export interface HealthResponse {
  status: string;
  mode: 'structural_only' | 'headless_client';
  components: Record<string, string>;
  runtimeAvailability: RuntimeAvailability | null;
  headless: Record<string, unknown> | null;
  timestamp: number;
  /** The startup project was not opened; cleared by the next Load or New. */
  startupScenarioNotice?: StartupScenarioNotice | null;
  rosDiscovery?: RosDiscoveryStatus;
}

/** The session's effective ROS middleware, domain and discovery (fixed until a restart). */
export interface RosDiscoveryStatus {
  discovery: 'this_host' | 'listed_hosts' | 'ros_default' | 'manual';
  rmw: string;
  domainId: number;
  /** The listed hosts as written (discovery `listed_hosts`). */
  hosts: string[];
  /** Their resolved addresses. */
  peers: string[];
  interface: string | null;
  shm: 'off' | 'on' | 'unknown';
  duplicatesCollapsed: boolean;
  /** One peer kit folder per listed host. */
  peerKits: string[];
}

export interface StartupScenarioNotice {
  path: string;
  code: string;
  /** The typed reason token behind the code; null without one. */
  reason: string | null;
}

export interface CatalogJsonSchema {
  [keyword: string]: unknown;
  type?: string;
  description?: string;
  properties?: Record<string, CatalogJsonSchema>;
  required?: string[];
  additionalProperties?: boolean | CatalogJsonSchema;
  items?: CatalogJsonSchema;
  enum?: unknown[];
  oneOf?: CatalogJsonSchema[];
  anyOf?: CatalogJsonSchema[];
  allOf?: CatalogJsonSchema[];
  not?: CatalogJsonSchema;
  if?: CatalogJsonSchema;
  then?: CatalogJsonSchema;
  const?: unknown;
  minimum?: number;
  maximum?: number;
  exclusiveMinimum?: number;
  exclusiveMaximum?: number;
  minItems?: number;
  maxItems?: number;
  default?: unknown;
  'x-manyforge-semantic-type'?: string;
  'x-manyforge-semantic-scope-parameter'?: string;
  /** A `key_value` parameter: its type is the declared type of the key named by this parameter. */
  'x-manyforge-value-type-from-key'?: string;
}

export interface CatalogParameter {
  id: string;
  required: boolean;
  schema: CatalogJsonSchema;
  schemaHash: string;
  hasDefault: boolean;
  default?: unknown;
}

export interface CatalogCapabilityRequirement {
  capabilityId: string;
  scope: string;
  effectful: boolean;
  targetParameter?: string;
  /** With a list target parameter, the field of each item that is a target (OD-432). */
  targetItemField?: string;
  componentParameter?: string;
  whenParameter?: string;
  whenEquals?: unknown;
}

export interface CatalogBlackboardBinding {
  keyParameter: string;
  valueType: string;
  missingKey?: string;
}

export interface CatalogEntry {
  id: string;
  name: string;
  category: string;
  description: string;
  stability: string;
  kind: string;
  childrenMin: number;
  childrenMax: number;
  parameters: CatalogParameter[];
  requiredCapabilities: CatalogCapabilityRequirement[];
  execution: {
    awaitsResult: boolean;
    cancellable: boolean;
    ownerApi: string;
    /** The node `timing` values the kind accepts and its default; null accepts none. */
    timing: { accepted: ProgramNodeTiming[]; default: ProgramNodeTiming } | null;
    laterMotionsDepend: 'tool_or_scene' | 'end_position' | null;
  };
  runners: Record<string, string>;
  tags: string[];
  minProgramProfile: string | null;
  blackboard: {
    reads: CatalogBlackboardBinding[];
    writes: CatalogBlackboardBinding[];
  };
  ownerContext: {
    kind: string;
    required: boolean;
  } | null;
  outcomes: Record<string, unknown>;
  eventFamily: string | null;
}

export interface CatalogResponse {
  apiVersion: 'manyforge.node_catalog.v4';
  contentVersion: string;
  catalogId: string;
  entries: CatalogEntry[];
  catalogDigest: string;
  environmentDigest: string;
}

export interface FileBrowserEntry {
  name: string;
  path: string;
  entryType: 'directory' | 'file';
  selectable: boolean;
  /** A folder that is itself a Scenario project (`*.scenario`). */
  scenarioProject: boolean;
}

export interface FileBrowserResponse {
  currentPath: string;
  parentPath: string | null;
  roots: string[];
  projectRoots?: Array<{ hostPath: string; containerPath: string }>;
  entries: FileBrowserEntry[];
}

export type JsonValue =
  | null
  | boolean
  | number
  | string
  | JsonValue[]
  | { [key: string]: JsonValue };

export type ProgramSceneShape =
  | { type: 'box'; box_dimensions_m: Vector3Tuple }
  | { type: 'sphere'; sphere_radius_m: number }
  | {
      type: 'cylinder';
      cylinder_radius_m: number;
      cylinder_height_m: number;
    }
  | {
      type: 'mesh';
      mesh_resource_uri: string;
      mesh_scale?: Vector3Tuple;
    };

export interface ProgramTargetReference { component_id: string; command_target_id: string }
export interface ProgramSignalReference { component_id: string; signal_name: string }
export interface ProgramFrameReference { component_id: string; frame_id: string }
export interface ProgramCollisionBodyReference { component_id: string; collision_body_id: string }

export type ProgramSceneFrameRef =
  | { kind: 'cell_frame' }
  | {
      kind: 'component_frame';
      frame: ProgramFrameReference;
    };

export interface ProgramScenePose {
  frame_ref: ProgramSceneFrameRef;
  position_m: Vector3Tuple;
  orientation:
    | { xyzw: QuaternionXyzwTuple }
    | { rpy_deg: Vector3Tuple };
}

export interface ProgramSceneResource {
  scene_resource_id: string;
  shape: ProgramSceneShape;
  pose: ProgramScenePose;
  resource_roles?: string[];
  metadata?: Record<string, JsonValue>;
}

export interface ProgramViewerMetadata {
  frame_visibility?: { frame: ProgramFrameReference; visible: boolean }[];
  cell_frame_visible?: boolean;
  scene_resource_visibility?: Record<string, boolean>;
  frame_gizmo_size_m?: number;
  scene_resource_axes_visibility?: Record<string, boolean>;
  object_axes_gizmo_size_m?: number;
  /** Execution groups the Motion panel does not show (absent: default). */
  hidden_execution_groups?: string[];
  /** The Scenario's default 3D view (OD-355): Load and Reset camera go to it. */
  default_view?: ProgramViewerDefaultView;
}

export interface ProgramViewerDefaultView {
  position_m: [number, number, number];
  target_m: [number, number, number];
}

/**
 * Where one value of a node comes from, keyed in `value_sources` by the
 * value's path (`utils/valuePaths.ts`). The literal stays in `parameters`
 * and is restored when the source is removed.
 */
export type ProgramValueSource =
  | { kind: 'program_parameter' | 'blackboard_key'; reference: string }
  | { kind: 'blackboard_field'; reference: string; field: string }
  | { kind: 'expression'; expression: string };

export type ProgramOperatorStopPolicy = 'inherit' | 'hold' | 'continue';

/** A node's execution timing; omitted means the kind's catalog default. */
export type ProgramNodeTiming =
  | 'stop_here'
  | 'blocking'
  | 'in_flow'
  | 'decide_ahead'
  | 'confirm_at_blend';

/** Which motion groups stop while a run waits for the operator. */
export type ProgramInterventionStopScope = 'all' | 'own_groups';

/**
 * The captured failure-recovery policy of one node. `max_retries` 0 is
 * Unlimited, never "disabled"; intervention stays an explicit opt-in. The
 * stop scope is omitted when it is the default `all`.
 */
export interface ProgramNodeRecoveryPolicy {
  allow_intervention: boolean;
  max_retries: number;
  intervention_stop_scope?: 'own_groups';
}

export interface ProgramTreeNode {
  node_id: string;
  instance_id: string;
  parameters: Record<string, JsonValue>;
  value_sources?: Record<string, ProgramValueSource>;
  children: ProgramTreeNode[];
  metadata?: Record<string, JsonValue>;
  recovery_policy?: ProgramNodeRecoveryPolicy;
  operator_stop_policy?: ProgramOperatorStopPolicy;
  timing?: ProgramNodeTiming;
  execution_groups?: 'inherit' | 'all' | string[];
}

/** A declared execution group; its definition carries no members. */
export type ProgramExecutionGroupDefinition = Record<string, never>;

/** Program types that accept an authored parameter default or key initial value. */
export const PROGRAM_AUTHORED_VALUE_TYPES: ReadonlySet<string> = new Set([
  'bool',
  'float64',
  'int64',
  'scene_resource',
  'stored_pose',
  'string',
  'string_list',
]);

export interface ProgramParameterDeclaration {
  parameter_id: string;
  type: string;
  default: JsonValue;
  constraints?: Record<string, JsonValue>;
  description?: string;
}

export interface BlackboardNamespaceDeclaration {
  namespace_id: string;
  owner: 'program';
  description?: string;
}

export interface BlackboardFieldDeclaration {
  field: string;
  type: string;
}

/** A pose frame a Program declares: the cell, a robot's frame role or a Scene object. */
export type ProgramPoseFrame =
  | { kind: 'cell_frame' }
  | { kind: 'target_frame'; frame: ProgramFrameReference }
  | { kind: 'scene_resource'; scene_resource_id: string };

export interface BlackboardKeyDeclaration {
  key: string;
  type: string;
  access: 'read' | 'write' | 'read_write';
  persistence: 'run' | 'persistent';
  /** Omitted for a key that is empty until written; never null. */
  initial?: Exclude<JsonValue, null>;
  /** A computed key's formula; never with `initial` or `persistent`. */
  expression?: string;
  /**
   * Pose keys only: the declared frames a value may be stated in, non-empty
   * and in canonical order; omitted allows every declared frame.
   */
  allowed_frames?: ProgramPoseFrame[];
  fields?: BlackboardFieldDeclaration[];
  description?: string;
}

export interface ProgramDocument {
  api_version: 'manyforge.program.v5';
  program_revision: string;
  program_profile: 'manyforge-cell-v1';
  catalog: {
    api_version: 'manyforge.node_catalog.v4';
    content_version: string;
  };
  viewer?: ProgramViewerMetadata;
  scene?: ProgramSceneResource[];
  parameters?: ProgramParameterDeclaration[];
  blackboard?: {
    namespaces: BlackboardNamespaceDeclaration[];
    keys: BlackboardKeyDeclaration[];
  };
  execution_groups?: Record<string, ProgramExecutionGroupDefinition>;
  /** Motions prepared ahead per robot and branch, 0..5; omitted means 2. */
  look_ahead_motions?: number;
  /** Shortest background cycle in seconds, 0.001..1.0; omitted means 0.01. */
  min_background_cycle_s?: number;
  tree: ProgramTreeNode;
}

export type ProgramAuthoringDocument = Omit<
  ProgramDocument,
  'program_revision' | 'tree'
> & {
  schema_version: 'manyforge.composer_authoring_forest.v2';
  forest: ProgramTreeNode[];
  positions: Record<string, { x: number; y: number }>;
};

export interface ProgramAuthoringDiagnostic {
  code: string;
  path: string;
  message: string;
}

/**
 * The `param.<id>` and `key.<key>` names each Draft formula reads, sorted, as
 * the backend's expression engine resolved them. A formula that does not
 * check is absent; its diagnostics say why.
 */
export interface ProgramFormulaReferences {
  /** Computed keys by key. */
  computedKeys: Record<string, string[]>;
  /** Node field formulas by node instance, then value path. */
  nodes: Record<string, Record<string, string[]>>;
}

export interface ProgramDraftProjection {
  draftId: string;
  draftRevision: number;
  programLoaded: boolean;
  authoring: ProgramAuthoringDocument | null;
  candidateAvailable: boolean;
  programRevision: string | null;
  program: ProgramDocument | null;
  diagnostics: ProgramAuthoringDiagnostic[];
  formulaReferences: ProgramFormulaReferences;
}

export interface ProgramDraftApplicability {
  applyReady: boolean;
  unavailableReason: RuntimeAvailability | null;
}

export interface ProgramWorkspaceResponse {
  schemaVersion: 'manyforge.composer_program_workspace.v2';
  authoringWorkspace: AuthoringWorkspaceIdentity;
  draft: ProgramDraftProjection;
  applicability: ProgramDraftApplicability;
  saved: {
    available: boolean;
    matchesDraft: boolean;
    path: string | null;
    programRevision: string | null;
  };
  applied: {
    available: boolean;
    matchesDraft: boolean | null;
    programRevision: string | null;
    unavailableReason: RuntimeAvailability | null;
  };
  hasUnsavedChanges: boolean;
  hasUnappliedChanges: boolean | null;
}

export type ScenarioDocumentDisplayStatus =
  | 'ready'
  | 'incomplete'
  | 'unknown'
  | 'changed'
  | 'version_changed'
  | 'unsupported';

export interface ScenarioDocumentEntry {
  sourceKind: 'saved';
  path: string;
  scenarioId: string | null;
  name: string;
  /** The project folder name without `.scenario`: the name the GUI shows. */
  folderName: string;
  /** Its parent folder relative to the allowed root, to tell same names apart. */
  location: string;
  description: string;
  savedManyforgeVersion: string | null;
  displayStatus: ScenarioDocumentDisplayStatus;
  statusDetail: string;
}

export interface ScenarioDocumentIndexResponse {
  apiVersion: 'manyforge.scenario_document_index.v1';
  directory: string;
  entries: ScenarioDocumentEntry[];
}

export interface ScenarioDocumentSaveResponse {
  status: 'saved';
  path: string;
  scenarioId: string;
  lastKnownStatus: 'ready' | 'incomplete' | 'unknown';
  workspace: ProgramWorkspaceResponse;
}

/** Save the Scenario as `<directory>/<name>.scenario`; the name is also its ID. */
export interface SaveScenarioDocumentInput {
  directory: string;
  name: string;
  description: string;
  confirmOverwrite: boolean;
  /**
   * Save writes the applied state (OD-365): with unapplied Draft edits the
   * server refuses unless the operator confirmed they are left out.
   */
  confirmUnappliedExcluded?: boolean;
}

/**
 * The retained Scenario project facts of the one shared authoring workspace.
 *
 * These are the facts an operator cannot re-derive from a Draft alone: the
 * selected project path, the Saved baseline identity, the source diagnostics and
 * the Program role assignment that was captured from the
 * document. They are read once per observed workspace identity, together with
 * both Draft projections, so no consumer has to combine two reads.
 */
export interface AuthoringWorkspaceProjectFacts {
  documentPath: string | null;
  /** The built-in Untitled Scenario: Save As only, never saved in place. */
  readOnly: boolean;
  documentId: string | null;
  documentName: string | null;
  documentDescription: string | null;
  sourceDiagnostics: ScenarioSourceDiagnostic[];
  sourceDocumentDigest: string | null;
  sourceProgramDigest: string | null;
  sourceDeploymentDigest: string | null;
}

export interface AuthoringWorkspaceProgramSaved {
  available: boolean;
  matchesDraft: boolean;
  path: string | null;
  programRevision: string | null;
}

export interface AuthoringWorkspaceDeploymentDraft {
  draftId: string;
  draftRevision: number;
  document: Record<string, JsonValue> | null;
  savedPath: string | null;
  savedDocument: Record<string, JsonValue> | null;
  differsFromSaved: boolean;
}

/**
 * One atomic composite authoring snapshot.
 *
 * The closed response of `GET /api/authoring/workspace`: the workspace identity,
 * the Program Draft and Saved projection, the Deployment Draft and Saved
 * projection, and the Scenario project facts, all captured at one revision.
 * Runtime, Applied and Manager truth is deliberately absent; those remain in
 * their existing owner projections.
 */
export interface AuthoringWorkspaceSnapshot {
  schemaVersion: 'manyforge.composer_authoring_workspace_snapshot.v3';
  workspaceEpoch: string;
  workspaceRevision: number;
  program: {
    draft: ProgramDraftProjection;
    saved: AuthoringWorkspaceProgramSaved;
  };
  deployment: AuthoringWorkspaceDeploymentDraft;
  project: AuthoringWorkspaceProjectFacts;
}

export interface ScenarioSourceDiagnostic {
  /** `edited_outside_manyforge`: a member's bytes differ from the manifest
   * Save wrote; the project still loads with its current content. */
  code: 'scenario_source_changed' | 'edited_outside_manyforge';
  sourceId: string;
  message: string;
}

export interface ScenarioDocumentExportResponse {
  status: 'exported';
  path: string;
}

/** One conversion of an older Scenario file format (OD-391). */
export type ScenarioUpgradeConversionKind =
  | 'collision_rules'
  | 'scenario_identity'
  | 'program_profile'
  | 'compatibility_labels'
  | 'lane_blocks'
  | 'execution_timing'
  | 'simulator_component';

export interface ScenarioUpgradeConversion {
  conversion: ScenarioUpgradeConversionKind;
  /** The converter's own lines, one per change. */
  changes: string[];
}

/**
 * `manyforge.scenario_upgrade.v1`: the check (`available` or `current`) or
 * the upgrade (`upgraded` or `current`) of one Scenario folder.
 */
export interface ScenarioUpgradeResponse {
  status: 'available' | 'current' | 'upgraded';
  path: string;
  conversions: ScenarioUpgradeConversion[];
  /** Where an upgrade keeps the original: the folder name, version and UTC time. */
  backupPattern: string;
  /** The backup the upgrade kept; null for a check or a current Scenario. */
  backupPath: string | null;
}

export interface DeploymentScenarioCandidate {
  scenarioId: string;
  sourceDocumentDigest: string;
  deploymentRevision: string;
  retainedBundleId: string;
  programRevision: string;
  programBindingId: string;
  description: string | null;
}

export interface DeploymentWorkspaceResponse {
  schemaVersion: 'manyforge.composer_deployment_workspace.v2';
  authoringWorkspace: AuthoringWorkspaceIdentity;
  /** The Apply-level command in progress and the last ended ones. */
  applyCommands: ApplyCommandRows;
  draft: {
    id: string;
    revision: number;
    document: Record<string, JsonValue> | null;
    deploymentRevision: string | null;
    graphRevision: string | null;
    differsFromSaved: boolean;
  };
  saved: {
    path: string | null;
    deploymentRevision: string | null;
    /** The server's Saved-vs-Applied comparison; null while either is unknown. */
    differsFromApplied: boolean | null;
  };
  laneReadiness: Partial<Record<DeploymentLane, LaneReadinessProblem[]>>;
  managerApplied: {
    lanes: DeploymentLane[];
    activationOrder: {
      retainedBundleId: string;
      graphRevision: string;
      componentIds: string[];
    } | null;
    deploymentRevision: string | null;
    scenarioId: string | null;
  };
  runAdmission: {
    ready: boolean;
    reason: string | null;
  };
  binding: ProgramBindingDocument | null;
  scenarioCandidates: DeploymentScenarioCandidate[];
  savedScenarioCandidates: DeploymentScenarioCandidate[];
  unavailableReasons: string[];
}

/**
 * Replace tool (OD-367): the Deployment workspace after the edit, and what
 * the rewritten references name that the new tool does not declare (null
 * when its declarations cannot be read).
 */
export interface ToolReplacementResponse {
  schemaVersion: 'manyforge.composer_tool_replacement.v1';
  workspace: DeploymentWorkspaceResponse;
  replacement: ToolReplacement;
}

export interface ToolReplacement {
  componentId: string;
  replacementComponentId: string;
  /** How many Program places named the old tool. */
  programReferences: number;
  lacks: { commandTargets: string[]; frames: string[]; collisionBodies: string[] } | null;
}

export interface PreparedActivationOrigin {
  kind: 'scenario'; scenarioId: string; sourceDocumentDigest: string;
  /** The Scenario project folder; it scopes persistent values. */
  projectPath: string;
}

/** One Program scene mesh the activation captured (OD-335). */
export interface PreparedSceneMesh {
  byteSize: number;
  contentDigest: string;
  resourceUri: string;
}

export interface PreparedActivationInput {
  schemaVersion: 'manyforge.prepared_activation_input.v8';
  preparedActivationId: string;
  origin: PreparedActivationOrigin;
  capturedInputDigest: string;
  deploymentRevision: string;
  retainedBundleId: string;
  graphRevision: string;
  programRevision: string | null;
  /** Null when no Program is selected or the preserved Program is non-executable in this
   * candidate; the named references are in the preview impact. */
  programBindingId: string | null;
  nodeEnvironmentDigest: string;
  assistantMode: 'required' | 'optional';
  /** The captured Program scene meshes, sorted by URI; empty with no mesh. */
  sceneMeshes: PreparedSceneMesh[];
}

export interface DeploymentControlledStopProfile {
  stop_mode: 'soft_on_path' | 'spring_back_hold' | 'spring_back_fast';
  deceleration_time_s: number;
  /** This profile's controlled-Stop deadline from the Stop
   * request, to start braking; absent uses the deceleration time + 0.5 s.
   * Once sent, the Stop trajectory finishes like a normal motion. */
  max_stop_time_s?: number;
  /** Ordered fallbacks after `stop_mode`, strictly below it in the fixed order
   * (utils/stopFallbackSequence.ts); hard deceleration always follows and is
   * never listed. Absent is []. */
  fallback_stop_modes?: Array<'spring_back_hold' | 'spring_back_fast'>;
  allow_natural_completion_on_short_path: boolean;
  /** null is an older Draft that still requires an explicit migration choice. */
  jerk_limits_enabled: boolean | null;
  per_resource_limits: Array<{
    resource_id: string;
    max_deceleration: {
      coordinate_kind: string;
      value: number;
    };
    settle_velocity_threshold: {
      coordinate_kind: string;
      value: number;
    };
    max_jerk?: { coordinate_kind: string; value: number };
  }>;
}

export interface DeploymentControlledStopUpdate {
  controllable_component_id: string;
  command_target_id: string;
  /** null keeps the selected target's profile unchanged (including non-motion targets). */
  profile: DeploymentControlledStopProfile | null;
}

export interface CurrentScenarioSelection {
  scenarioId: string;
  sourceDocumentDigest: string;
  deploymentRevision: string;
  retainedBundleId: string;
  graphRevision: string;
  programRevision: string;
  programBindingId: string;
}

export interface CurrentScenarioResponse {
  schemaVersion: 'manyforge.current_scenario.v1';
  ready: boolean;
  currentScenario: CurrentScenarioSelection | null;
  unavailableReasons: string[];
}

export interface AppliedProgramSelection {
  schemaVersion: 'manyforge.applied_program_selection.v5';
  scenarioId: string;
  /** The Applied Scenario project folder; it scopes persistent values. */
  projectPath: string;
  sourceDocumentDigest: string;
  programRevision: string;
  programBindingId: string;
  retainedBundleId: string;
  graphRevision: string;
  nodeEnvironmentDigest: string;
  recordDigest: string;
  sourceOwnerId: string;
  sourceGeneration: number;
  assistantProjection: Record<string, JsonValue> | null;
  ownerIdentities: ProgramRunCaptureOwnerIdentity[];
  program: ProgramDocument;
  programBinding: ProgramBindingDocument;
  programFrameFacts: {
    appliedRecordDigest: string;
    programBindingId: string;
    programRevision: string;
    retainedBundleId: string;
    graphRevision: string;
    components: string[];
    frames: Array<{ reference: { componentId: string; frameId: string }; matchCount: 1 | 2 }>;
  };
}

export type ProgramRunStateName =
  | 'running'
  | 'intervention_required'
  | 'halting'
  | 'halted'
  | 'stopping'
  | 'stopped'
  | 'succeeded'
  | 'failed';

/** Where a failure happened (spec error contract `origin`). */
export interface FailureOrigin {
  kind: 'program_node' | 'owner' | 'program_runner';
  nodeInstanceId: string | null;
  ownerApi: string | null;
}

/** Bounded failure details, including an optional qualified reference. */
export type FailureDetails = Record<string, string | number | boolean | null | Record<string, string>>;

/**
 * One failure as produced at its source: the stable code, the human message
 * and, when carried, its bounded details and origin. Run records and API
 * errors map into this one shape; it is for display only and never selects a
 * recovery action.
 */
export interface StructuredError {
  code: string;
  message: string;
  details: FailureDetails | null;
  origin: FailureOrigin | null;
  /** The owner that produced the error (`headless_api`, `component_manager`, ...), when reported. */
  producer?: string;
  /** The History key of the writer's whole record of this error, when it has a reference (OD-547). */
  historyReference?: string;
  /** The typed error behind this one (C18): its code, when the owner sent one. */
  cause?: { code: string };
}

/** The typed `{code, message, details}` carrier without run-origin context. */
export type ErrorDTO = Pick<StructuredError, 'code' | 'message' | 'details'>;

/** One owner a run captured: its role in one application start (1.2). */
export interface ProgramRunCaptureOwnerIdentity {
  role: string;
  applicationStartId: string;
}

export interface ProgramRunCapture {
  programRunId: number;
  appliedRecordDigest: string;
  scenarioId: string;
  sourceDocumentDigest: string;
  programRevision: string;
  programBindingId: string;
  retainedBundleId: string;
  graphRevision: string;
  nodeEnvironmentDigest: string;
  nodePolicies: JsonValue[];
  nodePolicyDigest: string;
  ownerIdentities: ProgramRunCaptureOwnerIdentity[];
}

/** Exact owner-published operation failure provenance; display/history data only. */
export interface ProgramRunOperationFailure {
  nodeInstanceId: string;
  nodeAttemptId: number;
  operatorFacingRunRevision: number;
  operation: { operationId: number; operationRevision: number };
  resourceIds: string[];
  failure: TypedError;
  recoveryClass: string;
  terminalFacts: Array<{ kind: string; effect: string }>;
}

/** The value a running wait node waits on, as the runner last read it. */
export type ProgramNodeWaitValue = {
  kind: 'key' | 'gripper';
  key?: string;
  /** A JSON scalar, or text of at most 256 bytes. */
  value?: string | number | boolean | null;
  componentId?: string;
  state?: string;
  /** UTC nanoseconds as decimal text. */
  observedAtUtcNs?: string;
} | {
  kind: 'data_exchange';
  componentId: string;
  operation: string;
  observedAtUtcNs: string;
};

/** Why a robot's look-ahead in one branch stops where it does. */
export type ProgramLookAheadStopCode =
  | 'blocking_node' | 'later_motion_depends' | 'parallel_boundary'
  | 'reaction_scope' | 'window_full' | 'end_of_branch';

/** Why a motion will stop exactly instead of blending (spec 400 §7.4.4). */
export type ProgramBlendReasonCode =
  | 'look_ahead_stopped' | 'tree_not_there_yet' | 'not_prepared_in_time'
  | 'joined_path_in_collision' | 'value_changed_too_late' | 'speed_changed_before_commit'
  | 'joined_path_unavailable' | 'controller_rejected'
  | 'scene_changed_before_send' | 'collision_monitoring_changed_before_send'
  | 'send_window_missed' | 'controller_state_unconfirmed'
  | 'motion_changed_before_send' | 'send_refused' | 'preparation_not_started'
  | 'goal_moved_before_send' | 'preparation_failed';

export interface ProgramBlendReason {
  code: ProgramBlendReasonCode;
  nodeInstanceId: string | null;
}

/** How far one robot's motions in one branch are prepared ahead, and why it stops there. */
export interface ProgramLookAheadEntry {
  robot: { componentId: string; commandTargetId: string };
  /** The node instance of the branch root. */
  branch: string;
  stopsAt: string;
  reason: {
    code: ProgramLookAheadStopCode;
    nodeKind: string | null;
    otherTimings: ProgramNodeTiming[] | null;
    dependsOn: 'tool_or_scene' | 'end_position' | 'value' | null;
  };
}

/** A motion's preparation and blend indications; display only. */
export interface ProgramMotionMark {
  prepared: boolean;
  blend:
    | { status: 'ready'; reason: null }
    | { status: 'will_stop_exactly'; reason: ProgramBlendReason }
    | null;
  /** This motion's last blend result in the run (OD-652). */
  lastBlend: ProgramBlendResult | null;
}

/**
 * One motion's last blend result; `misses` counts the run's misses at the node and never resets.
 * `errorReason`: the original typed refusal (an ErrorReason token) behind a miss's class, or null.
 * `error`: the joined path's typed refusal whole (its details name the failing check and its
 * numbers, `planning_failure` `join_*` members), or null.
 */
export type ProgramBlendResult =
  | { joined: true; reason: null; prepared: boolean; misses: number; errorReason: null; error: null }
  | {
    joined: false; reason: ProgramBlendReason; prepared: boolean; misses: number;
    errorReason: string | null; error: TypedError | null;
  };

export type ProgramNodeStatus =
  | 'idle' | 'running' | 'stopping' | 'held' | 'success' | 'failure' | 'interrupted' | 'suspended';

export interface ProgramRunStatus {
  /** v10: a motion mark's last blend result (OD-652). */
  schemaVersion: 'manyforge.program_run_status.v11';
  ownerId: string;
  runRevision: number;
  state: ProgramRunStateName;
  capture: ProgramRunCapture;
  treeStatus: 'invalid' | 'running' | 'success' | 'failure';
  nodeStatusRevision: number;
  nodeStatuses: Record<string, ProgramNodeStatus>;
  nodeIoWriteDetails: Record<string, IoOutputWriteDetail[]>;
  /** The run's Program values revision: raised on every value change (OD-470 (ao), W13). */
  valuesRevision: number;
  activeOperationCount: number | null;
  operationFailures: ProgramRunOperationFailure[];
  /** The node's or the owner's failure, its typed error whole; null when there is none. */
  error: TypedError | null;
  /** A hold's outcome code alone: set only when `error` is null. */
  reasonCode: string | null;
  /** Where the failure came from; null when the run names no failure. */
  origin: FailureOrigin | null;
  /** Why the run ended; null while it has not. */
  runEnd: ProgramRunEnd | null;
  /**
   * The Stop that froze the run (its kind and source label), while it is
   * halting or halted; null otherwise. Kinds are kept as text.
   */
  halt: { kind: string; sourceLabel: string | null } | null;
  /** When each running node started, UTC nanoseconds as decimal text; absent from older owners. */
  nodeRunningSinceUtcNs?: Record<string, string>;
  /** The waited value of running wait nodes the runner holds; absent from older owners. */
  nodeWaitValues?: Record<string, ProgramNodeWaitValue>;
  /** Where each robot's look-ahead stops, per branch. */
  lookAhead: ProgramLookAheadEntry[];
  /** The prepared motions by node instance. */
  motionMarks: Record<string, ProgramMotionMark>;
}

/** The immutable selectors accepted with one Program Reset intent. */
export interface ProgramResetSelection {
  reloadInitialScene: boolean;
  resetRobotPosition: boolean;
  resetStoredValues: boolean;
}

export interface ProgramResetRobotPositionAvailability {
  available: boolean;
  reason: string | null;
}

/** How a command ended (PLCopen Done, Error, CommandAborted). */
export type CommandOutcome = 'succeeded' | 'refused' | 'failed' | 'unknown' | 'interrupted';

/**
 * How a command ended, for every kind of row: its typed error whole, null
 * exactly when it succeeded. Text comes from the error catalogue.
 */
export interface CommandEnd {
  outcome: CommandOutcome;
  error: TypedError | null;
  /** Wall clock, ns since the epoch, exact as sent. */
  finishedAtNs: Nanoseconds;
}

/**
 * One command from the moment it takes its owner's slot until its end: the
 * same shape for the runner's commands, the Apply-level commands and the
 * activation preparation. Text comes from the error catalogue at presentation.
 */
export interface CommandRow<Kind extends string = string> {
  kind: Kind;
  /** The key the request carried (32 hex): how a client finds its own row. */
  requestKey: string;
  /** The stage it is in, or the last one it reached; null before acceptance. */
  step: string | null;
  /** Wall clock ns, exact as sent; null while being admitted and on a refusal before acceptance. */
  acceptedAtNs: Nanoseconds | null;
  /** Null while the command runs. */
  end: CommandEnd | null;
}

/** The command in progress and the last ended ones, newest first (at most 8). */
export interface CommandRows<
  Kind extends string = string,
  Row extends CommandRow<Kind> = CommandRow<Kind>,
> {
  inProgress: Row | null;
  ended: Row[];
}

export type RunnerCommandRowKind =
  | 'start' | 'reset' | 'scene_preparation' | 'runtime_blackboard_write'
  | 'manual_result_stage' | 'recovery_action' | 'resume_halt' | 'start_motion'
  | 'resume_motion' | 'prepare_manual_handover' | 'persistent_value_set'
  | 'persistent_value_reset' | 'persistent_values_clear';

export type RunnerCommandRow = CommandRow<RunnerCommandRowKind>;

export type ApplyCommandRowKind =
  | 'deployment_apply' | 'deployment_revert' | 'scenario_load' | 'scenario_new'
  | 'program_apply' | 'program_revert';

/** The status that carries an Apply step's own detail; the row does not copy it. */
export type ApplyStepSource =
  | { status: 'runner_command'; kind: 'reset'; requestKey: string }
  | { status: 'activation_preparation'; capturedInputDigest: string }
  | { status: 'component_action'; componentId: string }
  | { status: 'manager_apply' | 'scene_clear'; applyId: number; applyGeneration: number };

export interface ApplyCommandRow extends CommandRow<ApplyCommandRowKind> {
  stepSource: ApplyStepSource | null;
  /** The Apply's component rows (at most 256), also when it failed; null when none. */
  components: ApplyResult['components'] | null;
}

export type ApplyCommandRows = CommandRows<ApplyCommandRowKind, ApplyCommandRow>;

export interface ActivationPreparationRow extends CommandRow<'activation_preparation'> {
  capturedInputDigest: string;
}

/** One failure hold an operator command released (OD-457). */
export interface ProgramFailureRelease {
  programRunId: number;
  /** The held node attempt; null: a Reset released every hold of the run. */
  nodeInstanceId: string | null;
  nodeAttemptId: number | null;
  requestKey: string;
}

export interface ProgramCycleStatus {
  cycleGeneration: number;
  state: 'idle_after_reset' | 'starting' | 'running'
    | 'resetting' | 'terminal_awaiting_reset';
  programRunId: number | null;
  cycleClaimGeneration: number | null;
  terminalOrSettlementReference: string | null;
  runRevision: number | null;
  nodeStatusRevision: number | null;
  runtimeControlRevision: number | null;
  executionControlRevision: number;
  /** Key of the command that last changed the cycle (32 hex), when known. */
  causalRequestKey: string | null;
  /** Headless's display of that key (1.16.2), null without a key. */
  causalDisplay: string | null;
  currentCommandKind: string | null;
  /**
   * The Program runner's command in progress (OD-144: at most one; another
   * runner command is refused while it is set) and its last ended commands.
   */
  runnerCommands: CommandRows<RunnerCommandRowKind>;
  failure: Record<string, JsonValue> | null;
  /**
   * The failure holds operator commands released, newest first (OD-457):
   * Headless acknowledges each released hold's alarm by that command's caller.
   */
  failureReleases: ProgramFailureRelease[];
  /** Why the cycle's last run ended (also on `run`). */
  runEnd?: ProgramRunEnd | null;
  resetPhase: string | null;
  resetOptions: ProgramResetSelection | null;
  resetRobotPosition: ProgramResetRobotPositionAvailability;
  allowedCommands: Array<{
    commandKind: string;
    semanticTarget: Record<string, JsonValue>;
    allowed: boolean;
    disabledReason: string | null;
  }>;
  run: ProgramRunStatus | null;
  runtimeControls: ProgramRuntimeControlProjection | null;
}

/** The value types a formula can produce (docs/authoring/EXPRESSIONS.md §3). */
export type ExpressionValueType = 'bool' | 'int64' | 'float64' | 'string';

export interface ExpressionCheckRequest {
  expression: string;
  destination_type: ExpressionValueType;
  /** The computed key being edited, so its own formula is not a cycle. */
  exclude_computed_key: string | null;
}

/** One backend finding; position and length count Unicode code points. */
export interface ExpressionDiagnostic {
  code: string;
  message: string;
  position: number | null;
  length: number | null;
  name: string | null;
}

export interface ExpressionCheckResult {
  resultType: ExpressionValueType | null;
  diagnostics: ExpressionDiagnostic[];
  /** Computed from parameter defaults and key `initial:` values, never a runtime value. */
  preview: { value: Exclude<JsonValue, null> } | { unavailableReason: string };
  /** `param.` and `key.` names a formula may use, with their types. */
  names: Array<{ name: string; type: string }>;
}

/** One declared persistent key of the Applied Program and its stored value. */
export interface PersistentKeyValue {
  key: string;
  type: string;
  access: BlackboardKeyDeclaration['access'];
  /** Undefined for a key without `initial:`; it then starts empty. */
  initial: Exclude<JsonValue, null> | undefined;
  /** Whether the Program runner holds a stored value for the key. */
  stored: boolean;
  value: JsonValue;
  sequence: number | null;
}

/**
 * One attributed change: an operator request, a write from a run's node, or a
 * value dropped because the committed Program no longer keeps it.
 */
export interface PersistentKeyValueEdit {
  sequence: number;
  /** Null when a change covers every key of the Scenario. */
  key: string | null;
  action: 'set' | 'reset' | 'clear' | 'dropped';
  /**
   * The application start that wrote the change: run and attempt numbers
   * restart with every start, so they are read with it.
   */
  applicationStartId: ApplicationStartId;
  requestKey: string | null;
  sourceLabel: string;
  programRunId: number | null;
  nodeInstanceId: string | null;
  nodeAttemptId: number | null;
  /** Why a value was dropped. */
  reason: string | null;
  detail: string | null;
}

/** Stored persistent values of one Scenario, owned by the Program runner. */
/**
 * One declared key of a run with its current value. `omitted`: the value is
 * beyond the display bounds (for example a long model response); `no_value`:
 * the key has no value (or its formula cannot be evaluated now).
 */
export type ProgramRunKeyValue =
  | { key: string; type: string; valueState: 'value'; value: JsonValue }
  | { key: string; type: string; valueState: 'no_value' | 'omitted' };

/** A run's declared keys with their current values (read-only). */
export interface ProgramRunKeyValues {
  programRunId: number;
  runRevision: number;
  nodeStatusRevision: number;
  keys: ProgramRunKeyValue[];
}

export interface PersistentKeyValues {
  scenarioId: string;
  /** The Applied Scenario project folder the values belong to. */
  projectPath: string;
  programRevision: string;
  /** The live run that currently holds the values, if any. */
  programRunId: number | null;
  /** Register sequence when read: advances with every stored-value change. */
  sequence: number;
  keys: PersistentKeyValue[];
  edits: PersistentKeyValueEdit[];
}

/** One rejected configuration in compiled joint order, for display only. */
export interface RejectedPose {
  gripperJoints?: { jointNames: string[]; positionsSi: number[] };
  componentId: string;
  joints: { jointNames: string[]; positionsRad: number[] };
  candidateIndex?: number;
  stage?: string;
}

/** One failed motion attempt, including the retry it triggered, if any. */
export interface MotionFailedAuditFacts {
  nodeInstanceId: string;
  nodeAttemptId: number;
  sceneResourceId: string | null;
  error: TypedError;
  /** Both absent (null) or both present, counting retries from one. */
  retryNumber: number | null;
  retryLimit: number | null;
  rejectedPose?: RejectedPose;
}

export interface MotionFailedAuditEvent {
  eventRevision: number;
  kind: 'program_motion_failed';
  facts: MotionFailedAuditFacts;
}

/**
 * A motion takeover that did not complete as a moving replacement: the
 * newcomer node's Kernel decision, parsed strictly from its audit event.
 */
export interface TakeoverFallbackAuditFacts {
  /** The newcomer node whose takeover fell back. */
  nodeInstanceId: string;
  incumbentOperationId: number;
  path: 'spring_back_hold' | 'ordinary_containment';
  /** The Kernel's reason; null when it named none. */
  code: string | null;
  message: string | null;
  /** The stage where the preparation time ran out; null when not named. */
  failureStage: string | null;
  preparationMs: number;
  budgetMs: number;
  /** The planning cap that applied: the deadline a planning timeout trips. */
  planningCapMs: number;
}

export interface TakeoverFallbackAuditEvent {
  eventRevision: number;
  kind: 'program_node_takeover_fallback';
  facts: TakeoverFallbackAuditFacts;
}

/** Every other runtime-control event: its facts are kept as the owner sent them. */
export interface GenericRuntimeControlAuditEvent {
  eventRevision: number;
  kind: string;
  facts: Record<string, JsonValue>;
}

export type RuntimeControlAuditEvent =
  | MotionFailedAuditEvent
  | TakeoverFallbackAuditEvent
  | GenericRuntimeControlAuditEvent;

export interface ProgramRuntimeControlsSnapshot {
  schemaVersion: 'manyforge.program_runtime_controls.v4';
  programRunId: number;
  runtimeControlRevision: number;
  recoveryFences: {
    programGeneration: number;
    deploymentGeneration: number;
    sceneAdmissionEpoch: number;
    poseSourceApplyGeneration: number;
  };
  audit: RuntimeControlAuditEvent[];
}

export type CycleRecoveryActionId =
  | 'retry_motion_from_current_state'
  | 'acknowledge_and_continue'
  | 'retry_after_scene_repair'
  | 'replan_from_stopped_state'
  | 'retry_runtime_step'
  | 'continue_with_failure'
  | 'reset_cycle';

export interface CycleRecoveryAction {
  actionId: CycleRecoveryActionId;
  requiresConfirmation: boolean;
  performsBackendReset: boolean;
  enabled: boolean;
  disabledReasonCode: string | null;
}

export interface CycleRecoveryOffer {
  schemaVersion: 'manyforge.cycle_recovery_offer.v7';
  offerId: string;
  offerRevision: number;
  generatedAtNs: Nanoseconds;
  kernelAssessmentRevision: number;
  controlCommandEpoch: number;
  operationId: number | null;
  operationRevision: number | null;
  programRunId: number;
  programBindingId: string;
  nodeInstanceId: string;
  nodeAttemptId: number;
  participants: JsonValue[];
  graphRevision: string;
  retainedBundleId: string;
  cycleGeneration: number;
  programGeneration: number;
  deploymentGeneration: number;
  sceneAdmissionEpoch: number;
  poseSourceApplyGeneration: number;
  status: string;
  recoveryClass: string;
  actions: CycleRecoveryAction[];
  manualResult: {
    enabled: boolean;
    disabledReasonCode: string | null;
  };
  /**
   * The held node's own failure (or the Stop that holds it). Several nodes can
   * be held at once (see `recoveryHolds`), so each offer carries its full reason:
   * the code, its reason token, the typed details (null for an operator Stop) and the origin.
   */
  reason: {
    code: string;
    reason?: string;
    details: Record<string, JsonValue> | null;
    origin: FailureOrigin | null;
  };
  evidenceRefs: string[];
  /** The captured node policy; `maxRetries` 0 is Unlimited. */
  policy: {
    allowIntervention: boolean;
    maxRetries: number;
    interventionStopScope?: 'own_groups';
  };
  /** Explicit failure retries of this node already used in the run. */
  retriesUsed: number;
}

export interface ProgramExecutionSelectionControls {
  holdRevision: number;
  /** Owner proof that every effectful node is held, with no Stop pending or faulted. */
  motionHeld: boolean;
  groups: Array<{
    groupId: string;
    nodeCount: number;
    heldNodeCount: number;
    /** Known ordinary held nodes, excluding never-started Ready nodes. */
    ordinaryHeldNodeCount?: number | null;
    state: 'ready' | 'running' | 'held' | 'mixed' | 'stopping' | 'faulted' | 'unavailable';
    stopAllowed: boolean;
    startAllowed: boolean;
    startUnavailableReason: string | null;
    resumeAllowed: boolean;
    resumeUnavailableReason: string | null;
    /** Exact captured motion scope used by the runtime-scale owner. */
    runtimeScaleSelector: RuntimeScaleControlSelector | null;
    runtimeScaleUnavailableReason: string | null;
    /** Exact resources the Kernel reserves to release this selection. */
    resourceIds: string[];
    /** `'program'` while a Program node's Stop holds this group (it waits for Run). */
    stoppedBy: 'program' | null;
    stoppedByNodeInstanceId: string | null;
  }>;
}

export interface ProgramGroupRuntimeScaleState {
  selector: RuntimeScaleControlSelector | null;
  status: RuntimeScaleControlStatus | null;
  draft: number;
  pending: boolean;
  error: string | null;
}

/** One active failure hold: the held node's own motion groups and its offer. */
export interface ProgramRecoveryHold {
  /** The groups this hold owns; `['all']` for a node in no named group. */
  motionGroupIds: string[];
  interventionStopScope: ProgramInterventionStopScope;
  offer: CycleRecoveryOffer;
}

export type ProgramOperatorQuestionSeverity = 'info' | 'warning' | 'fault';

export interface ProgramOperatorQuestionOption {
  optionId: string;
  label: string;
  result: 'success' | 'failure';
}

/** One open question a Program node asks the operator; answered as a recovery action. */
export interface ProgramOperatorQuestion {
  schemaVersion: 'manyforge.program_operator_question.v1';
  offerId: string;
  offerRevision: number;
  programRunId: number;
  nodeInstanceId: string;
  nodeAttemptId: number;
  message: string;
  severity: ProgramOperatorQuestionSeverity;
  options: ProgramOperatorQuestionOption[];
  /** Groups the node stopped at its start; they wait for Run after the answer. */
  holdMotionGroupIds: string[];
}

export interface ProgramRuntimeControlProjection {
  schemaVersion: 'manyforge.program_runtime_control_projection.v11';
  ownerId: string;
  programRunId: number;
  runRevision: number;
  runtimeControls: ProgramRuntimeControlsSnapshot;
  /** The focused offer (also covers an operator Stop); Retry/Continue use `recoveryHolds`. */
  recoveryOffer: CycleRecoveryOffer | null;
  /** Every active failure hold, in arrival order. */
  recoveryHolds: ProgramRecoveryHold[];
  /** Open operator questions, ordered by node instance ID. */
  operatorQuestions: ProgramOperatorQuestion[];
  executionSelections: ProgramExecutionSelectionControls;
}

export type ProgramWorkspaceTransitionStatus =
  | 'accepted'
  | 'applied'
  | 'loaded'
  | 'reverted';

export interface NodeImplementationAvailability {
  nodeId: string;
  engineId: string;
  implementationId: string;
  executablePackageId: string;
  authoringAvailable: boolean;
  executionAvailable: boolean;
  reasons: ErrorDTO[];
  reasonCodes: string[];
}

export interface NodeEnvironmentResponse {
  environmentDigest: string;
  implementations: NodeImplementationAvailability[];
  portableAuthoringAvailable: boolean;
  executionAvailable: boolean;
  reasonCodes: string[];
  active: {
    retainedBundleId: string;
    graphRevision: string;
  } | null;
}

export interface SourceModelProjectionSource {
  available: true;
  freshness: 'fresh';
  known_gaps: [];
  projection_generation: number;
  receiver_age_ns: number;
  selection_projection_generation: number;
  selection_source_content_digest: string;
  selection_source_generation: number;
  selection_source_owner_id: string;
  source_content_digest: string;
  source_generation: number;
  source_owner_id: string;
  source_owner_kind: 'source_model_projection';
}

export interface SourceModelCoordinate {
  coordinate_kind: string;
  joint_type: string;
  mimic: {
    multiplier: number;
    offset: number;
    source_joint_name: string;
  } | null;
  source_child_link_name: string;
  source_joint_index: number;
  source_joint_name: string;
  source_parent_link_name: string;
  unit: string;
  viewer_child_link_name: string;
  viewer_joint_name: string;
  viewer_parent_link_name: string;
}

export interface SourceModelSrdfGroup {
  chains: Array<{
    source_base_link_name: string;
    source_tip_link_name: string;
  }>;
  source_group_name: string;
  source_joint_names: string[];
  source_link_names: string[];
  source_subgroup_names: string[];
}

export interface SourceModelOccurrence {
  collision_bodies: Array<{ collision_body_role_id: string; source_link_names: string[] }>;
  component_id: string | null;
  coordinates: SourceModelCoordinate[];
  links: Array<{
    source_link_name: string;
    viewer_link_name: string;
  }>;
  model_asset_id: string;
  model_instance_id: string;
  model_revision: string;
  model_role_id: string | null;
  source_model_name: string;
  source_robot_name: string;
  srdf_end_effectors: Array<{
    source_end_effector_name: string;
    source_group_name: string;
    source_parent_group_name: string | null;
    source_parent_link_name: string;
  }>;
  srdf_group_states: Array<{
    source_group_name: string;
    source_group_state_name: string;
    source_joint_names: string[];
  }>;
  srdf_groups: SourceModelSrdfGroup[];
}

export interface SourceModelTarget {
  collision_bodies: Array<{
    collision_body_role_id: string;
    model_instance_id: string;
    source_link_names: string[];
  }>;
  component_id: string;
  frames: Array<{
    frame_kind: 'cell_frame' | 'component_model_frame' | 'passive_model_frame';
    frame_role_id: string;
    model_instance_id: string | null;
    source_link_name: string | null;
  }>;
  model_groups: Array<{
    commandable_source_joint_names: string[];
    model_group_role_id: string;
    model_instance_id: string;
    source_group_name: string;
    source_joint_names: string[];
    source_link_names: string[];
  }>;
  target_id: string;
}

/** One applied component and the parent interface it is mounted on. */
export interface SourceModelComponent {
  component_id: string;
  mounted_on: {
    component_id: string;
    interface_id: string;
  } | null;
}

export interface SourceModelProjection {
  schema_version: 'manyforge.source_model_projection.v5';
  cell_id: string;
  retained_bundle_id: string;
  graph_revision: string;
  model_map_contract: {
    contract_id: string;
    contract_revision: string;
  } | null;
  model_map_product_id: string | null;
  /** Sorted by `component_id`. */
  components: SourceModelComponent[];
  occurrences: SourceModelOccurrence[];
  targets: SourceModelTarget[];
  source: SourceModelProjectionSource;
}

export interface SceneRevision {
  scene_id: string;
  revision_id: number;
  content_hash: string;
}

export interface ProjectionRevision {
  retained_bundle_id: string;
  graph_revision: string;
  scene_revision: SceneRevision;
}

export interface LogicalScenePose {
  position_m: { x: number; y: number; z: number };
  orientation_xyzw: QuaternionXyzwTuple;
}

export type LogicalSceneShape =
  | { type: 'box'; dimensions_m: { x: number; y: number; z: number } }
  | { type: 'sphere'; radius_m: number }
  | { type: 'cylinder'; radius_m: number; height_m: number }
  | { type: 'mesh'; resource_uri: string; scale: { x: number; y: number; z: number } };

export interface SceneMeshAssetMetadata {
  schema_version: 'manyforge.scene_mesh_asset.v2';
  asset_hash: string;
  mesh_asset_url: string;
  mesh_asset_status: 'pending' | 'ok' | 'parse_failed';
  last_error: string | null;
}

export interface ProgramDraftMeshAssetMetadata {
  schema_version: 'manyforge.program_draft_mesh_asset.v1';
  asset_hash: string;
  mesh_asset_url: string;
  mesh_asset_status: 'pending' | 'ok' | 'parse_failed';
  draft_id: string;
  draft_revision: number;
  last_error: string | null;
}

export type LogicalScenePlacement =
  | {
      kind: 'cell_fixed';
      cell_id: string;
      pose_in_cell: LogicalScenePose;
    }
  | {
      kind: 'carried';
      carried_object_attachment_id: string;
      carried_object_attachment_revision: string;
    };

export interface LogicalSceneObject {
  scene_resource_id: string;
  collision_shapes: LogicalSceneShape[];
  placement: LogicalScenePlacement;
  provider_evidence: Record<string, JsonValue> | null;
  /** Present only when positive (kg). */
  mass_kg?: number;
  /** Present only on a part a perception component observed and nobody has picked yet. */
  observed_set?: ObservedSetMembership;
}

export interface ObservedSetMembership {
  perception_component_id: string;
  /** Index into the workpiece meshes. Omitted for mesh zero. */
  mesh_index?: number;
}

export interface CarriedObjectAttachment {
  carried_object_attachment_id: string;
  carried_object_attachment_revision: string;
  scene_resource_id: string;
  controllable_component_id: string;
  command_target_id: string;
  carrier_frame_ref: {
    kind: 'component';
    controllable_component_id: string;
    model_instance_id: string;
    frame_role_id: string;
  };
  pose_in_carrier_frame: {
    position_m: { x: number; y: number; z: number };
    orientation_xyzw: QuaternionXyzwTuple;
  };
  touch_body_roles: string[];
}

export interface LogicalSceneProjection {
  api_version: 'manyforge.logical_scene_source.v1';
  access: {
    active_projection: ProjectionRevision | null;
    phase: string;
    projection_leases_open: boolean;
    scene_writes_open: boolean;
  };
  snapshot: {
    carried_object_attachments: CarriedObjectAttachment[];
    cell_id: string;
    configured_collision_policy: Record<string, JsonValue>;
    objects: LogicalSceneObject[];
    policy_epoch: number;
    revision: SceneRevision;
    topology_epoch: number;
    transaction_sequence: number;
  } | null;
}

export interface SceneRuntimeObservationPose {
  frame_id: string;
  frame_kind: 'cell_frame';
  orientation_xyzw: QuaternionXyzwTuple;
  position_m: Vector3Tuple;
  source_stamp_ns: Nanoseconds | null;
}

export interface SceneRuntimeObservationReference {
  controllable_component_id: string;
  command_target_id: string;
  gripper_link: string;
  entity: string;
  link: string;
  source_header_frame_id: string;
  coherent: boolean;
  pose_in_reference: {
    orientation_xyzw: QuaternionXyzwTuple;
    position_m: Vector3Tuple;
  } | null;
}

export type SceneRuntimeGoodObservationPayload =
  | {
      api_version: 'manyforge.ros_pose_observation.v2';
      joint_names: string[];
      kind: 'joint_state';
      positions: number[];
      source_stamp_ns: Nanoseconds | null;
      topic: string;
    }
  | {
      api_version: 'manyforge.ros_pose_observation.v2';
      kind: 'simulation_entity_pose';
      pose: SceneRuntimeObservationPose;
      source: { entity: string };
    }
  | {
      api_version: 'manyforge.ros_pose_observation.v2';
      kind: 'simulation_entity_pose_with_references.v1';
      pose: SceneRuntimeObservationPose;
      /** Gripper-relative samples, keyed by component and command target. */
      references: SceneRuntimeObservationReference[];
      source: { entity: string };
    }
  | {
      api_version: 'manyforge.ros_pose_observation.v2';
      kind: 'detection3d_pose';
      pose: SceneRuntimeObservationPose;
      source: {
        class_id: string;
        confidence: number;
        detection_id: string;
        max_position_variance_m2: number;
        topic: string;
      };
    };

export interface SceneRuntimeUnknownObservationPayload {
  api_version: 'manyforge.ros_pose_observation.v2';
  kind:
    | 'joint_state'
    | 'simulation_entity_pose'
    | 'simulation_entity_pose_with_references.v1'
    | 'detection3d_pose';
  source_error: {
    code: string;
    detail: string;
    source_key: string;
  };
}

export interface SceneRuntimeAttachedPoseReference {
  holder: {
    controllable_component_id: string;
    command_target_id: string;
    gripper_link: string;
  };
  measured_against: {
    entity: string;
    link: string;
  };
  /** Present only when this differs from the carrier frame's source link name. */
  source_header_frame_id?: string;
  /** The attachment carrier frame after the Manager's fixed transform. */
  frame: {
    kind: 'component';
    controllable_component_id: string;
    model_instance_id: string;
    frame_role_id: string;
  };
  current_offset: {
    position_m: { x: number; y: number; z: number };
    orientation_xyzw: QuaternionXyzwTuple;
  };
  /** Omitted until the existing grasp-lost check has established a baseline. */
  baseline_offset?: {
    position_m: { x: number; y: number; z: number };
    orientation_xyzw: QuaternionXyzwTuple;
  };
  /** Omitted with `baseline_offset`. */
  drift?: {
    translation_m: number;
    rotation_rad: number;
  };
}

export interface SceneRuntimeCellPoseMeasurement {
  measured_against: 'cell frame';
  /** The carrier frame used by the existing grasp-loss measurement. */
  frame: SceneRuntimeAttachedPoseReference['frame'];
  current_offset: SceneRuntimeAttachedPoseReference['current_offset'];
  baseline_offset?: SceneRuntimeAttachedPoseReference['baseline_offset'];
  drift?: SceneRuntimeAttachedPoseReference['drift'];
}

export type SceneRuntimePoseMeasurement =
  | SceneRuntimeAttachedPoseReference
  | SceneRuntimeCellPoseMeasurement;

export type SceneRuntimePoseMeasurementFields = Omit<
  Partial<SceneRuntimeAttachedPoseReference>,
  'measured_against'
> & {
  measured_against?: SceneRuntimeAttachedPoseReference['measured_against']
    | SceneRuntimeCellPoseMeasurement['measured_against'];
};

type SceneRuntimePoseSourceBase = SceneRuntimePoseMeasurementFields & {
  buffered: boolean;
  expires_at_ns: Nanoseconds;
  object_id: string;
  observed_at_ns: Nanoseconds;
  policy_id: string;
  source_epoch: string;
  source_epoch_order: number;
  source_id: string;
  source_sequence: number;
}

export type SceneRuntimePoseSource =
  | (SceneRuntimePoseSourceBase & {
      eligible: boolean;
      fresh: boolean;
      payload: SceneRuntimeGoodObservationPayload;
      payload_quality: 'good';
    })
  | (SceneRuntimePoseSourceBase & {
      buffered: false;
      eligible: false;
      fresh: false;
      payload: SceneRuntimeUnknownObservationPayload;
      payload_quality: 'unknown';
    });

/** One configured Isaac/pose-source JointState binding from the active bundle. */
export interface SceneRuntimeConfiguredJointState {
  source_id: string;
  object_id: string;
  policy_id: string;
  topic: string;
}

/** One `scene.carried_object_lost` event projected with its attachment policy. */
export interface SceneRuntimeCarriedObjectLoss {
  carried_object_attachment_id: string;
  code: 'scene.carried_object_lost';
  command_target_id: string;
  controllable_component_id: string;
  event_id: string;
  error: TypedError;
  on_grasp_lost: {
    detach: boolean;
    raise_alarm: boolean;
    set_key: string | null;
    stop_motion: boolean;
  };
  scene_resource_id: string;
  /**
   * The gripper signal's answer (OD-499 (53) W2-2): `sent` until the host
   * answers; absent when no signal was sent.
   */
  signal?: 'sent' | 'published' | 'not_applicable' | 'failed';
  /** The non-empty publication error code, present only when signal publication failed. */
  signal_error?: string;
  /** A carrier Stop that never reached the Kernel: its typed error code (W2-1). */
  stop_error?: string;
}

export interface SceneRuntimeProjection {
  api_version: 'manyforge.scene_runtime_source.v1';
  cell_id: string;
  /** Omitted by older owners; treated as empty. */
  configured_joint_states?: SceneRuntimeConfiguredJointState[];
  state: {
    api_version: 'manyforge.scene_runtime_state.v2';
    active_replay_id: number | null;
    carried_object_losses?: SceneRuntimeCarriedObjectLoss[];
    counters: Record<string, number>;
    deferred: boolean;
    error: string | null;
    initialization_generation: number;
    initialization_token: string | null;
    pose_sources: SceneRuntimePoseSource[];
    reason: string;
    runtime_identity: {
      deployment_generation: number;
      graph_revision: string;
      program_generation: number;
      retained_bundle_id: string;
      runtime_generation: number;
    } | null;
    started_at_ns: Nanoseconds;
    state: 'open' | 'closed' | 'resetting' | 'seeding' | 'replaying' | 'failed' | 'retired';
    updated_at_ns: Nanoseconds;
  };
}

export interface ScenePoseRequest {
  position_m: { x_m: number; y_m: number; z_m: number };
  orientation: { x: number; y: number; z: number; w: number };
}

export type SceneShapeRequest =
  | {
      type: 'box';
      box_dimensions_m: { x_m: number; y_m: number; z_m: number };
    }
  | { type: 'sphere'; sphere_radius_m: number }
  | {
      type: 'cylinder';
      cylinder_radius_m: number;
      cylinder_height_m: number;
    }
  | {
      type: 'mesh';
      mesh_resource_uri: string;
      mesh_scale: { x_m: number; y_m: number; z_m: number };
    };

export type SceneTransactionFrameRequest =
  | { kind: 'cell_frame'; cell_id: string }
  | {
      kind: 'component_frame';
      controllable_component_id: string;
      model_instance_id: string;
      frame_role_id: string;
    }
  | {
      kind: 'passive_model_frame';
      model_instance_id: string;
      frame_role_id: string;
    }
  | { kind: 'scene_resource'; scene_resource_id: string };

export type SceneTransactionOperation =
  | {
      kind: 'add_object' | 'upsert_object';
      scene_resource_id: string;
      shape: SceneShapeRequest;
      pose: ScenePoseRequest;
      frame_ref: SceneTransactionFrameRequest;
    }
  | { kind: 'remove_object'; scene_resource_id: string }
  | {
      kind: 'set_collision_policy';
      configured_policy: Record<string, JsonValue>;
      expected_configured_policy_revision: { revision_id: number; content_hash: string };
    }
  | {
      kind: 'update_object_pose';
      scene_resource_id: string;
      pose: ScenePoseRequest;
      frame_ref: SceneTransactionFrameRequest;
      provider_evidence: null;
      expected_attached: false;
    }
  | {
      kind: 'attach_carried_object';
      carried_object_attachment_id: string;
      scene_resource_id: string;
      controllable_component_id: string;
      command_target_id: string;
      frame_role_id: string;
      touch_body_roles: string[];
      expected_component_attachment_revisions: string[];
    }
  | {
      kind: 'detach_carried_object_at_current_pose';
      carried_object_attachment_id: string;
      expected_carried_object_attachment_revision: string;
      expected_scene_resource_id: string;
      expected_controllable_component_id: string;
      expected_command_target_id: string;
    };

interface SceneTransactionRequestBase {
  /** Opt-in composite fence for Close's carried-object detach. */
  expected_authoring_workspace?: AuthoringWorkspaceIdentity;
  /** The application start the Scene projection belongs to (`A`, 16 hex). */
  application_start_id: ApplicationStartId;
  request_context: {
    request_key: string;
    source_label: 'composer_ui';
  };
  expected_projection_revision: ProjectionRevision;
}

type RuntimeOwnedSceneOperation = Extract<
  SceneTransactionOperation,
  { kind: 'attach_carried_object' | 'detach_carried_object_at_current_pose' }
>;
type AuthoredSceneOperation = Exclude<
  SceneTransactionOperation,
  RuntimeOwnedSceneOperation
>;

export type SceneTransactionRequest = SceneTransactionRequestBase & (
  | {
      expected_admission_generation: number;
      expected_draft_id: string;
      expected_draft_revision: number;
      operation: AuthoredSceneOperation;
    }
  | {
      expected_admission_generation?: never;
      expected_draft_id?: never;
      expected_draft_revision?: never;
      operation: RuntimeOwnedSceneOperation;
    }
);

export interface SceneTransactionResponse {
  api_version: 'manyforge.manager_command_response.v3';
  committed_projection_revision: ProjectionRevision;
  error: null;
  ok: true;
  projection_status: string;
  replay_status: string;
  request_key: string;
  transaction_sequence: number;
  update_status: string;
}

export interface DraftFenceRequest {
  draftId: string;
  expectedDraftRevision: number;
  expectedAdmissionGeneration: number;
  applicationStartId: ApplicationStartId;
  requestKey: string;
}

/**
 * The fence every migrated ordinary authoring request sends.
 *
 * The composite workspace epoch/revision is mandatory, not optional: the
 * backend rechecks it atomically with the Draft fence, so a request that
 * omitted it would either be rejected or would leave a stale edit unguarded.
 * Apply, Revert, runtime Scenario activation and Deployment candidate
 * Preview/Apply/Revert stay on the external path and keep the plain
 * `DraftFenceRequest` shape.
 */
export interface LocalWorkspaceFenceRequest extends DraftFenceRequest {
  expectedWorkspaceEpoch: string;
  expectedWorkspaceRevision: number;
}

export interface ScenarioDocumentFenceRequest extends LocalWorkspaceFenceRequest {
  deploymentDraftId: string;
  expectedDeploymentDraftRevision: number;
}

export interface ManagerDeploymentCandidateReceipt {
  schema_version: 'manyforge.manager_deployment_candidate_receipt.v3';
  deployment_revision: string;
  prepared_activation_id: string;
  candidate_retained_bundle_id: string;
  candidate_graph_revision: string;
  expected_current: {
    graph_revision: string;
    retained_bundle_id: string;
  };
  expected_admission_generation: number;
  /** Digest of the Manager's authoritative impact; destructive changes or
   * required component bring-up are accepted only by echoing it. */
  impact_digest: string;
  destructive_impact: boolean;
  receipt_digest: string;
}

/** One component's runtime decision in a Deployment Apply. */
export interface ManagerDeploymentImpactComponent {
  controllable_component_id: string;
  disposition: 'retain' | 'add' | 'remove' | 'replace';
  /** The component spec sections that changed: `adapter`, `address`,
   * `bindings`, `controllers`, `description`, `launch`, `owner`, `providers`. */
  replacement_reasons: string[];
}

/** One authored Program target that no longer resolves in the candidate. */
export interface ProgramUnresolvedReference {
  target: ProgramTargetReference;
  reason: string;
  detail: string;
}

/** The Applied Program's derived status. A non-executable Program is
 * preserved as authored; the backend refuses Execute by these references. */
export interface AppliedProgramStatus {
  deploymentRevision: string;
  executable: boolean;
  programRevision: string | null;
  origin: PreparedActivationOrigin;
  message: string | null;
  unresolvedReferences: ProgramUnresolvedReference[];
  affectedNodes: string[];
  affectedExecutionGroups: string[];
}

/** Derived, never stored: the Manager's one authoritative Apply impact. */
export interface ManagerDeploymentImpact {
  destructive: boolean;
  components: ManagerDeploymentImpactComponent[];
  attachmentChangedComponents: string[];
  /** Kept in the cell, detached at their authored root pose. */
  detachedComponents: string[];
  sharedSceneProjectionChanged: boolean;
  componentDeltaDigest: string;
  program: {
    executable: boolean;
    programRevision: string | null;
    unresolvedReferences: ProgramUnresolvedReference[];
    affectedNodes: string[];
    affectedExecutionGroups: string[];
  };
}

export interface ManagerDeploymentRecordDiff {
  added: string[];
  changed: string[];
  removed: string[];
}

export interface ManagerDeploymentCandidatePreviewResponse {
  apiVersion: 'manyforge.manager_command_response.v3';
  candidateReceipt: ManagerDeploymentCandidateReceipt;
  converged: boolean;
  diff: Record<string, ManagerDeploymentRecordDiff>;
  impact: ManagerDeploymentImpact;
}

export interface ManagerSourceMetadata {
  projectionGeneration: number;
  available: boolean;
  freshness: 'fresh' | 'stale' | 'unavailable';
  knownGaps: string[];
  receiverAgeNs: number | null;
  sourceGeneration: number | null;
  sourceOwnerId: string | null;
  sourceContentDigest: string | null;
}

export interface ManagerActiveProjection {
  canonicalEmpty: boolean;
  cellGraph: Record<string, JsonValue>;
  graphRevision: string;
  retainedBundleId: string;
  publication: Record<string, JsonValue>;
}

export type ManagerApplyPhase =
  | 'intent_persisted'
  | 'scope_persisted'
  | 'fence_acquire_pending'
  | 'fence_held'
  | 'runtime_convergence_pending'
  | 'runtime_staged_ready'
  | 'scene_stage_pending'
  | 'scene_staged'
  | 'activation_selected'
  | 'scene_activated'
  | 'private_materialized'
  | 'command_surfaces_retired'
  | 'active_bundle_published'
  | 'scene_finalized'
  | 'fence_release_pending'
  | 'fence_released'
  | 'terminal';

export interface ManagerApplyRecord {
  sceneInitialization: 'preserve' | 'initialize';
  applyGeneration: number;
  applyId: number;
  candidateGraphRevision: string;
  candidateRetainedBundleId: string;
  committed: boolean;
  expectedActiveProjectionRevision: ProjectionRevision;
  fence: {
    acceptanceDigest: string | null;
    configurationFenceGeneration: number | null;
    configurationFenceId: string | null;
    fenceAttemptDigest: string | null;
    scope: Record<string, JsonValue> | null;
    state:
      | 'not_requested'
      | 'scope_persisted'
      | 'acquire_pending'
      | 'held'
      | 'release_pending'
      | 'released';
  };
  incomplete: boolean;
  intentDigest: string;
  phase: ManagerApplyPhase;
  request: {
    requestKey: string;
    sourceLabel: string;
  };
  terminalState: 'succeeded' | 'failed' | 'unknown_effect' | null;
}

export interface ManagerApplyAvailability {
  mutationAvailable: boolean;
  records: ManagerApplyRecord[];
  unavailableReasonCode: string | null;
}

/**
 * What the Manager waits for now, as information only (OD-296 (a), OD-298 (a)):
 * an exchange with the execution host or the Program Runner still outstanding
 * at the Manager's next status tick. `sinceNs` is on the clock of the
 * section's `observed_at_ns`.
 */
export interface ManagerOutstandingExchange {
  peer: 'execution_host' | 'program_runner';
  channel: string;
  exchange: string;
  sinceNs: number;
}

export interface ManagerRuntimeProjection {
  converged: boolean;
  desiredUnits: JsonValue[];
  observedUnits: JsonValue[];
  /** Absent when nothing is outstanding. */
  outstandingExchanges?: ManagerOutstandingExchange[];
}

export interface ManagerStatusProjection {
  schemaVersion: 'manyforge.manager_status_projection.v2';
  source: ManagerSourceMetadata;
  status: {
    apiVersion: 'manyforge.manager_source.v3';
    active: ManagerActiveProjection;
    apply: ManagerApplyAvailability;
    cellId: string;
    managerReady: boolean;
    runtime: ManagerRuntimeProjection;
    /** OD-529: absent unless the Manager raised its own fault. */
    fault?: ManagerFault;
  };
}

/** The Manager's typed error (C19): its code and the limit's reason. */
export interface ManagerFault {
  code: string;
  reason: string;
}

export interface ManagerGraphProjection {
  schemaVersion: 'manyforge.manager_graph_projection.v2';
  source: ManagerSourceMetadata;
  graphRevision: string;
  retainedBundleId: string;
  cellGraph: Record<string, JsonValue>;
}

export interface ManagerDiffProjection {
  schemaVersion: 'manyforge.manager_diff_projection.v2';
  source: ManagerSourceMetadata;
  converged: boolean;
  desiredUnits: JsonValue[];
  observedUnits: JsonValue[];
}

export type ManagerApplyReplayStatus = 'accepted_new' | 'replayed_exact';

export type ManagerApplyLifecyclePhase =
  | 'accepted'
  | 'fence_acquired'
  | 'fence_accepted'
  | 'runtime_converged'
  | 'scene_staged'
  | 'scene_activated'
  | 'composed'
  | 'published'
  | 'settled';

export interface ManagerApplyPreparedActivation {
  capturedInputDigest: string;
  deploymentRevision: string;
  /** Null exactly when the Apply left the preserved Program non-executable;
   * reported separately from the runtime outcome in `state`. */
  programBindingId: string | null;
  preparedActivationId: string;
}

export interface ManagerApplyFailure {
  /** The failed Apply step's typed error (its `cause`, when present, is the innermost). */
  error: TypedError;
  phase: ManagerApplyLifecyclePhase;
  effectDisposition: 'known' | 'unknown';
  /**
   * Stated by the source. `before_effect`: the Apply made no configuration,
   * runtime, component or Scene change; an admission claim, a Kernel fence and
   * fail-closed readiness may still exist. Not an operator "no effect" claim.
   */
  effectBoundary: 'before_effect' | 'unknown';
}

export interface ManagerApplyStatus {
  sceneInitialization: 'preserve' | 'initialize';
  apiVersion: 'manyforge.manager_command_response.v3';
  applyGeneration: number;
  applyId: number;
  candidateProjectionRevision: ProjectionRevision | null;
  error: null;
  failure: ManagerApplyFailure | null;
  lastProgress: {
    phase: ManagerApplyLifecyclePhase;
    recordDigest: string;
  };
  ok: true;
  phase: ManagerApplyLifecyclePhase;
  preparedActivation: ManagerApplyPreparedActivation;
  requestKey: string;
  state: 'pending' | 'succeeded' | 'failed' | 'unknown_effect';
  failureAcknowledgement: 'available' | 'acknowledged' | 'unavailable';
}

/** Audit attribution for one operator-triggered failed-Apply acknowledgement. */
export interface ManagerApplyAcknowledgementContext {
  request_key: string;
  source_label: string;
}

export interface ManagerApplyPendingResponse {
  apiVersion: 'manyforge.manager_command_response.v3';
  applyGeneration: number;
  applyId: number;
  candidateProjectionRevision: null;
  error: null;
  ok: true;
  replayStatus: ManagerApplyReplayStatus;
  requestKey: string;
  state: 'pending';
}

export interface ManagerApplySucceededResponse {
  apiVersion: 'manyforge.manager_command_response.v3';
  applyGeneration: number;
  applyId: number;
  candidateProjectionRevision: ProjectionRevision;
  error: null;
  ok: true;
  replayStatus: ManagerApplyReplayStatus;
  requestKey: string;
  state: 'succeeded';
}

export interface ManagerApplyTerminalFailureResponse {
  apiVersion: 'manyforge.manager_command_response.v3';
  applyGeneration: number;
  applyId: number;
  candidateProjectionRevision: null;
  error: null;
  ok: true;
  replayStatus: ManagerApplyReplayStatus;
  requestKey: string;
  state: 'failed' | 'unknown_effect';
}

export type ManagerApplyResponse =
  | ManagerApplyPendingResponse
  | ManagerApplySucceededResponse
  | ManagerApplyTerminalFailureResponse;

/** One proposed value at one parameter value path of the held node. */
export interface ProposedNodeInput {
  path: string;
  value: JsonValue;
}

export interface ProgramNodeCorrectionPreviewRequest {
  schema_version: 'manyforge.program_node_correction_preview_request.v2';
  request_key: string;
  /** The application start the run belongs to (`A`, 16 hex). */
  application_start_id: ApplicationStartId;
  program_run_id: number;
  program_revision: string;
  program_binding_id: string;
  node_instance_id: string;
  /** The held attempt the proposal corrects. */
  node_attempt_id: number;
  proposed_inputs: ProposedNodeInput[];
}

/**
 * Advisory, effect-free preview of one held motion node with proposed inputs.
 * It grants no Retry, Reset, Draft or Apply authority (D4).
 */
export interface ProgramNodeCorrectionPreview {
  schemaVersion: 'manyforge.program_node_correction_preview.v3';
  requestKey: string;
  applicationStartId: ApplicationStartId;
  programRunId: number;
  programRevision: string;
  programBindingId: string;
  nodeInstanceId: string;
  nodeAttemptId: number;
  runRevision: number;
  retainedBundleId: string;
  graphRevision: string;
  nodeId: string | null;
  proposedPaths: string[];
  parametersDigest: string | null;
  target: {
    componentId: string;
    commandTargetId: string;
  } | null;
  unavailableReason: TypedError | null;
  previewCheck: 'trajectory_planned_and_collision_validated' | null;
  /** The unchanged native motion-preview result, when one was requested. */
  preview:
    | { ok: true; receipt: MotionPreviewReceipt }
    | { ok: false; error: StructuredError }
    | null;
}

/** Composer's bounded log record of one confirmed Apply after Reset. */
export interface ResetApplyContext {
  schemaVersion: 'manyforge.composer_reset_apply_context.v2';
  correlationId: string;
  document: 'program' | 'deployment';
  /** The Reset is followed by an Apply of the Draft or a Revert to Saved. */
  action: 'apply' | 'revert';
  programRunId: number;
  cycleGeneration: number;
  draftId: string;
  draftRevision: number;
  /** The Program revision or Deployment revision of the confirmed Draft. */
  draftContentRevision: string | null;
  appliedRevision: string | null;
}

export interface DraftMutationResponse {
  mutation: string;
  details: Record<string, JsonValue>;
  workspace: ProgramWorkspaceResponse;
  authoringWorkspace: AuthoringWorkspaceSnapshot;
}

export type Vector3Tuple = [number, number, number];
export type QuaternionXyzwTuple = [number, number, number, number];

export type SceneUrdfPrimitive =
  | { type: 'box'; size_m: Vector3Tuple }
  | { type: 'cylinder'; radius_m: number; length_m: number }
  | { type: 'sphere'; radius_m: number };

export interface SceneUrdfOrigin {
  position_m: Vector3Tuple;
  orientation_rpy_rad: Vector3Tuple;
  orientation_xyzw: QuaternionXyzwTuple;
}

export interface SceneUrdfVisual {
  index: number;
  mesh_url: string | null;
  primitive: SceneUrdfPrimitive | null;
  visual_origin: SceneUrdfOrigin;
}

export interface SceneUrdfCollision {
  index: number;
  mesh_url: string | null;
  primitive: SceneUrdfPrimitive | null;
  collision_origin: SceneUrdfOrigin;
}

export interface RetainedNeutralTransform {
  relative_to: string;
  position_m: Vector3Tuple;
  orientation_xyzw: QuaternionXyzwTuple;
}

export interface SceneUrdfLink {
  name: string;
  neutral_transform: RetainedNeutralTransform;
  visuals: SceneUrdfVisual[];
  collisions: SceneUrdfCollision[];
}

export type SceneUrdfJointType =
  | 'revolute'
  | 'prismatic'
  | 'continuous'
  | 'fixed'
  | 'floating'
  | 'planar';

export interface SceneUrdfJoint {
  name: string;
  type: SceneUrdfJointType | string;
  axis: Vector3Tuple;
  parent_link: string;
  child_link: string;
  origin: SceneUrdfOrigin & { relative_to: string };
  coordinate_unit: 'rad' | 'm' | null;
  neutral_position: number | null;
  limit_lower: number | null;
  limit_upper: number | null;
  effort_limit: number | null;
  velocity_limit: number | null;
  mimic: {
    master: string;
    multiplier: number;
    offset: number;
  } | null;
  is_mimic_master: boolean;
}

export interface RetainedNeutralProjection {
  kind: 'retained_neutral';
  source: 'active_retained_viewer_model';
  root_frame: string;
  position_unit: 'm';
  angle_unit: 'rad';
  quaternion_order: 'xyzw';
  joint_coordinate_policy: 'zero_independent_with_retained_mimic';
  operational_validity: 'not_asserted';
  runtime_state_used: false;
}

export interface SceneUrdfManifest {
  cell_id: string;
  graph_revision: string;
  retained_bundle_id: string;
  viewer_model_revision: string;
  model_key: string;
  root_link: string;
  projection: RetainedNeutralProjection;
  links: SceneUrdfLink[];
  joints: SceneUrdfJoint[];
}
