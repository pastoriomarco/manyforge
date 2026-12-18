import type { LaneChange } from './deploymentLanes';
// Component model v2 wire types.
// Field names are the contract's, unchanged; the backend owns every value and
// the GUI only presents it.
import type { ErrorReference } from '../state/errorReference';

/**
 * The Composer's ApplyResult row error (apply_orchestration.py `run_apply`):
 * a catalogue code and the Composer's composed text. Every other wire error
 * is a TypedError (LinkError).
 */
export interface CodedError {
  code: string;
  message: string;
}

export const COMPONENT_LIFECYCLES = ['offline', 'not_prepared', 'prepared', 'enabled', 'fault'] as const;
export type ComponentLifecycle = typeof COMPONENT_LIFECYCLES[number];

export const COMPONENT_ACTIVITIES = ['idle', 'busy', 'unknown'] as const;
export type ComponentActivity = typeof COMPONENT_ACTIVITIES[number];

export const STREAM_FRESHNESS = ['fresh', 'stale', 'none'] as const;
export type StreamFreshness = typeof STREAM_FRESHNESS[number];

export const HANDEYE_ACTIONS = ['start_handeye_calibration', 'end_handeye_calibration'] as const;
export type HandeyeAction = typeof HANDEYE_ACTIONS[number];

/** The capabilities an adapter may declare. */
export const COMPONENT_CAPABILITIES = [
  'reset_position', 'power_off', 'reboot', 'io_manual_write', 'io_output_readback',
  // Simulator reset (Enable plays, Disable pauses).
  'sim_reset', ...HANDEYE_ACTIONS,
] as const;
export type ComponentCapability = typeof COMPONENT_CAPABILITIES[number];

/** The four lifecycle actions, offered on every component (Prepare not while enabled). */
export const LIFECYCLE_ACTIONS = ['prepare', 'enable', 'disable', 'recover'] as const;
export const COMPONENT_ACTIONS = [
  ...LIFECYCLE_ACTIONS, 'reset_position', 'power_off', 'reboot', 'sim_reset', ...HANDEYE_ACTIONS,
] as const;
export type ComponentAction = typeof COMPONENT_ACTIONS[number];

export const FAULT_OPERATOR_ACTIONS = ['enable', 'recover', 'none'] as const;
export type FaultOperatorAction = typeof FAULT_OPERATOR_ACTIONS[number];

/**
 * Text that entered ManyForge from outside (a controller's text, a process's
 * output tail): bounded, with its cut marked. The whole text is in the History
 * record of the error that carries it (its `reference`).
 */
export interface ExternalText {
  text: string;
  cut: boolean;
}

/** A state's or latch cause's reason: its typed code only; the catalogue renders the text. */
export interface ReasonCode {
  code: string;
}

/** The details of a `fault_process_exited` fault (the `component_fault` arm). */
export interface FaultProcessExitedDetails {
  component_id?: string;
  controllers_sha256?: string;
  core_dumped?: boolean;
  exit_status?: number;
  fault_code?: string;
  fault_reason?: string;
  missing_services?: string[];
  missing_topic_samples?: string[];
  pid?: number;
  robot_description_sha256?: string;
}

/** A typed cause one level down: the component's fault or stop behind an error. */
export interface TypedCause {
  code: string;
  reason?: string | null;
  producer: string;
  external_text?: ExternalText;
  /** The record that holds this error whole (LinkError.reference). */
  reference?: ErrorReference;
}

/** One typed error as the producer sends it: code, reason, typed details, producer and typed cause. */
export interface TypedError extends TypedCause {
  details: Record<string, unknown>;
  cause?: TypedCause;
}

export interface Fault {
  code: string;
  /** The ErrorReason token behind the code. */
  reason?: string;
  clearable: boolean;
  operator_action: FaultOperatorAction;
  vendor_code?: string;
  /** The controller's text, or a launch's process output tail. */
  external_text?: ExternalText;
  /** On an owner's fault, the members it concerns. */
  concerns?: string[];
  since_ns: number;
  /** The UTC time of the same instant, nanoseconds as decimal text. */
  since_utc_ns?: string;
  /** Only `fault_process_exited` carries details. */
  details?: FaultProcessExitedDetails;
  /** The ManyForge typed error behind the fault, one level (e.g. `fault_ros_transport_failed`
   * whose executor callback threw `ros_graph_watch_failed`). */
  cause?: TypedCause;
}

/** An emergency stop the component reports (a stop, not a fault). */
export interface ComponentStop {
  code: 'estop';
  since_ns: number;
  /** The UTC time of the same instant, nanoseconds as decimal text. */
  since_utc_ns?: string;
  vendor_code?: string;
  external_text?: ExternalText;
}

export const ACTION_OUTCOMES = ['succeeded', 'failed', 'unknown'] as const;
export type ActionOutcome = typeof ACTION_OUTCOMES[number];

export interface ActionError {
  code: string;
  reason?: string;
  vendor_code?: string;
  external_text?: ExternalText;
  cause?: TypedCause;
}

/** One step of a Recover-and-enable action, in order. */
export interface ActionPhase {
  component_id: string;
  action: 'recover' | 'enable';
  outcome: ActionOutcome;
  error?: ActionError;
}

export interface ActionResult {
  action: ComponentAction;
  outcome: ActionOutcome;
  error?: ActionError;
  started_at_ns: number;
  finished_at_ns: number;
  /** Present on a Recover-and-enable action. */
  phases?: ActionPhase[];
}

export interface ComponentStream {
  stream_id: string;
  freshness: StreamFreshness;
  age_ns?: number;
}

/** The one view of a component. */
export interface ComponentState {
  component_id: string;
  launch_restart_required?: boolean;
  /** The robot controller (owner component) this component is a member of. */
  owner_id?: string;
  /** Its member slot (arm, controller_io, tool_io, ...). */
  role?: string;
  lifecycle: ComponentLifecycle;
  fault?: Fault;
  stop?: ComponentStop;
  reason?: ReasonCode;
  activity: ComponentActivity;
  streams: ComponentStream[];
  capabilities: ComponentCapability[];
  action?: { action: ComponentAction; started_at_ns: number };
  last_action?: ActionResult;
  /** The adapter's read-only status lines (e.g. xArm mode, state, error codes); display only. */
  details?: ComponentDetail[];
  /** The endpoints it serves while enabled (e.g. the assistant's `assistant_request` URL). */
  endpoints?: ComponentEndpoint[];
  observed_at_ns: number;
}

/** One read-only status line an adapter reports. */
export interface ComponentDetail {
  name: string;
  value: string;
}

/** One endpoint a component serves, by its provider role. */
export interface ComponentEndpoint {
  role_id: string;
  url: string;
}

/** A member's reason while its owner isn't usable. */
export const OWNER_UNAVAILABLE = 'owner_unavailable';
/** A member action refused while its owner isn't prepared. */
export const OWNER_NOT_PREPARED = 'owner_not_prepared';
/** A member's reason while its robot controller reports an e-stop. */
export const STOPPED_BY_ESTOP = 'stopped_by_estop';

export const LATCH_CAUSE_KINDS = ['fault', 'offline', 'activity_unknown', 'stop'] as const;
export type LatchCauseKind = typeof LATCH_CAUSE_KINDS[number];

export interface CellLatch {
  latched: boolean;
  causes: {
    component_id: string;
    kind: LatchCauseKind;
    fault?: Fault;
    stop?: ComponentStop;
    /** Why its activity is unknown, e.g. `stop_unconfirmed` after a Stop that ended uncontained. */
    reason?: ReasonCode;
  }[];
}

export const RECOVERY_ELIGIBILITIES = ['ready', 'recover', 'blocked', 'unknown', 'excluded'] as const;
export type RecoveryEligibility = typeof RECOVERY_ELIGIBILITIES[number];

/** What stands between a component and Enable, as the operator confirms it. */
export interface RecoveryCause {
  code: string;
  clearable: boolean;
  operator_action: FaultOperatorAction;
  concerns: string[];
  vendor_code?: string;
  external_text?: ExternalText;
}

export interface RecoveryComponent {
  component_id: string;
  owner_id: string | null;
  cause: RecoveryCause | null;
  stop: ComponentStop | null;
  eligibility: RecoveryEligibility;
}

/** `GET /api/components/{id}/recover-enable/preflight`: the owner first when it is involved. */
export interface RecoveryPreflight {
  snapshot_id: string;
  components: RecoveryComponent[];
}

export interface ConfirmedRecoveryComponent {
  component_id: string;
  cause_code: string | null;
  vendor_code: string | null;
  stop_code: string | null;
  stop_vendor_code: string | null;
  eligibility: RecoveryEligibility;
}

/** The facts the operator confirmed, sent back unchanged. */
export interface RecoveryConfirmation {
  snapshot_id: string;
  confirmed: ConfirmedRecoveryComponent[];
}

export const SIGNAL_SOURCES = ['device', 'manyforge_write', 'outside', 'not_readable'] as const;
export type SignalSource = typeof SIGNAL_SOURCES[number];

/**
 * `controller_owned` is a per-output flag; it is
 * present on outputs only.
 */
export interface SignalSample {
  signal_id: string;
  value: boolean | number | null;
  source: SignalSource;
  age_ns: number;
  fresh: boolean;
  controller_owned?: boolean;
}

export type IoOutputWriteDetail = 'superseded' | 'effect_not_observed';

export const IO_OUTPUT_WRITE_DETAIL_TEXT: Record<IoOutputWriteDetail, string> = {
  superseded: 'A later write replaced a value before it was sent.',
  effect_not_observed: 'The device provides no read-back for a value that was sent.',
};

export interface SetOutputResult {
  outcome: ActionOutcome;
  error?: TypedError;
  details?: IoOutputWriteDetail[];
}

/** The core-held signal derived for every eligible output. */
export const CHANGED_OUTSIDE_SUFFIX = '.changed_outside';

/**
 * The wire `signal_id` of a Deployment signal (core `IoSignalId`
 * {controllable_component_id, name}). The only place the GUI spells it.
 */
export function ioSignalId(controllableComponentId: string, signalName: string): string {
  return `${controllableComponentId}/${signalName}`;
}

export interface RunBlockedReason {
  code: string;
  component_id?: string;
  rule_id?: string;
  signal_id?: string;
  /** `rule_holds`: the hold's scope: everything, all_motion or execution_groups. */
  scope?: string;
  /** `rule_holds` with scope execution_groups: the components it holds. */
  component_ids?: string[];
  /** `component_unhealthy` / `cell_latched`: the component's fault or stop behind it. */
  cause?: TypedCause;
}

export interface RunReadiness {
  can_execute: boolean;
  can_resume: boolean;
  /** Motion may start or continue (a group's Run/Resume): no blocking reason, whatever the run state. */
  motion_clear: boolean;
  blocked_reasons: RunBlockedReason[];
}

export const RUN_END_REASONS = ['completed', 'failed', 'stopped', 'cell_fault'] as const;
export type RunEndReason = typeof RUN_END_REASONS[number];

export interface ProgramRunEnd {
  end_reason: RunEndReason;
  details: {
    node_instance_id?: string;
    error?: TypedError;
    stopped_by?: 'operator' | 'rule';
    rule_id?: string;
    component_id?: string;
  };
}

export const APPLY_DISPOSITIONS = ['add', 'remove', 'replace', 'retain'] as const;
export type ApplyDisposition = typeof APPLY_DISPOSITIONS[number];

/** A direct Program target the previewed Deployment no longer resolves. */
export interface ApplyUnresolvedReference {
  target: { component_id: string; command_target_id: string };
  reason: 'component_missing' | 'component_incompatible' | 'target_missing'
    | 'target_incompatible' | 'capability_unavailable';
  detail: string;
}

/** `POST /api/deployment/preview` (and the Revert preview). */
export interface ApplyPreview {
  components: {
    component_id: string;
    disposition: ApplyDisposition;
    reasons: string[];
    restarts: boolean;
    lane?: LaneChange;
  }[];
  /** What the Preview was computed from; sent back verbatim with its Apply. */
  scope: Record<string, unknown>;
  /** Whether the Program stays executable after this Apply; a non-executable
   * Program always names at least one unresolved reference. */
  program: {
    executable: boolean;
    unresolved_references: ApplyUnresolvedReference[];
    affected_nodes: string[];
    affected_execution_groups: string[];
  };
  attachment_changed_components: string[];
  /** Kept in the cell, detached at their authored position. */
  detached_components: string[];
  /** The cell collision rules this Apply adds, removes or changes; confirming the Preview confirms them. */
  collision_rules: ApplyCollisionRuleChange[];
  /** Depth rules and trip depths that select a mesh that is not closed; a report, not a confirmation. */
  mesh_depth_reports: ApplyMeshDepthReport[];
}

/**
 * A cell rule with a depth (`collision_rule_id`) or a Mock input with a trip
 * depth (`signal_id`) that selects a mesh that is not closed: its depth
 * cannot be measured.
 */
export interface ApplyMeshDepthReport {
  code: 'mesh_not_closed';
  collision_rule_id?: string;
  signal_id?: string;
  member:
    | { kind: 'link'; component_id: string; link: string }
    | { kind: 'scene_object'; scene_resource_id: string };
  mesh_uri: string;
}

/** One member of a rule side, resolved against the cell model. */
export type ApplyCollisionRuleMember =
  | { kind: 'link'; component_id: string; link: string }
  | { kind: 'attached_object'; component_id: string }
  | { kind: 'scene_objects' };

/** A rule's authored row and its resolved members, before or after the Apply. */
export interface ApplyCollisionRuleState {
  rule: Record<string, unknown>;
  a: ApplyCollisionRuleMember[];
  b: ApplyCollisionRuleMember[];
}

export interface ApplyCollisionRuleChange {
  rule_id: string;
  change: 'added' | 'removed' | 'changed';
  now: ApplyCollisionRuleState | null;
  was: ApplyCollisionRuleState | null;
}

/** Apply, Load and New. */
export interface ApplyResult {
  outcome: 'succeeded' | 'failed';
  components: {
    component_id: string;
    disposition: ApplyDisposition;
    lane?: LaneChange;
    /** Absent for a removed component. */
    lifecycle_after?: ComponentLifecycle;
    /** This component's failed step; the Apply continued with the others. */
    error?: CodedError;
  }[];
  /** The first failure. */
  error?: CodedError;
}

/** One Deployment field's effective value. */
export interface EffectiveField {
  value: unknown;
  default: unknown;
  set: boolean;
}

export interface EffectiveValues {
  fields: Record<string, EffectiveField>;
}

export const RULE_ON_TRIP = ['stop', 'notify'] as const;
export type RuleOnTrip = typeof RULE_ON_TRIP[number];
export const RULE_AFTER_STOP = ['hold', 'fail_node'] as const;
export type RuleAfterStop = typeof RULE_AFTER_STOP[number];
export const RULE_STATES = ['inactive', 'clear', 'tripped'] as const;
export type RuleState = typeof RULE_STATES[number];

/** The pushed cell facts of `/ws/control`; null: not read yet. */
export interface CellState {
  components: readonly ComponentState[] | null;
  latch: CellLatch | null;
  io: readonly SignalSample[] | null;
  readiness: RunReadiness | null;
}
