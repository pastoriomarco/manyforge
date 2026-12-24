import { Fragment, useEffect, useMemo, useRef, useState } from 'react';
import { DEPLOYMENT_LANES, LANE_LABELS } from '../types/deploymentLanes';
import { LaneAddressField, setLaneField } from './DeploymentLaneFields';
import { componentKindOf } from '../utils/componentManager';
import { ComponentStreamsSection } from './ComponentStreamsSection';
import { PoseSourceComponentSection } from './PoseSourceComponentForm';
import { AiModelComponentSection } from './AiModelComponentForm';
import { DataExchangeComponentSection } from './DataExchangeComponentForm';
import { AssistantComponentSection } from './AssistantComponentForm';
import { LifecycleBudgetField } from './LifecycleBudgetField';
import { effectiveField, useEffectiveValues } from '../hooks/useEffectiveValues';
import type { EffectiveValues } from '../types/components';
import { PneumaticIoEditor, pneumaticIoProblem } from './PneumaticIoEditor';
import { pneumaticGripperDrafts, type PneumaticGripperDraft } from '../utils/pneumaticGripperAuthoring';
import { generatedToolIds } from '../utils/generatedToolAuthoring';
import {
  graspConfirmationForm,
  graspConfirmationProblem,
  graspConfirmationValue,
  workpieceGraspedSignal,
  type GraspConfirmationForm,
} from '../utils/graspConfirmation';

import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import {
  IoSignalConfigurationSection,
  IoSignalInputFields,
  IoSignalOutputFields,
  type GeometricContactRobotOption,
} from './IoSignalConfigurationSection';
import {
  LIFECYCLE_TIMEOUT_HELP,
  IO_DEVICE_DEFAULT_OUTPUT_SERVICE_LOST_AFTER_S,
  declaredIoInputs,
  declaredIoOutputs,
  ioDeviceComponentValue,
  ioDeviceHasAcknowledgedOutput,
  ioDeviceHasGpioOutput,
  ioProviderDeviceTimeout,
  ioProviderDeviceValue,
  ioSignalsConfiguration,
  isIoProviderComponent,
  lifecycleTimeoutProblem,
  newIoDeviceDraft,
  outputServiceLostAfterProblem,
  validateIoDeviceDraft,
  withIoDirection,
  type IoDeviceDraft,
  type IoSignalInputDraft,
  type IoSignalOutputDraft,
} from '../utils/ioSignalConfiguration';
import type { StructuralResourceState } from '../state/structuralResource';
import {
  canonicalScope,
  globalRuleScopeGroups,
  globalRuleScopeKind,
  interruptKeyInitialProblem,
  GLOBAL_RULE_KEY_UNDECLARED,
  globalRuleChoices,
  globalRuleKeyNotes,
  GLOBAL_RULE_STATE_OPERAND_UNSUPPORTED,
  globalRuleProblem,
  commonDefaultStopEntryAccepted,
  commonStopStages,
  globalRulesOf,
  newGlobalRule,
  type TargetStopChain,
} from '../utils/interruptAuthoring';
import { DraftTextarea, DraftTextInput, useDraftInputResetSignal } from './common/DraftInputs';
import { CollisionRulesTable } from './CollisionRulesTable';
import { draftCollisionBodies, sourceModelCollisionChoices, type CollisionRuleChoices } from '../utils/collisionRules';
import type { ComponentProfileFacts } from '../types/componentCatalog';
import { InterruptConditionEditor } from './InterruptConditionEditor';
import { StopStagePicker } from './StopStagePicker';
import { StopFallbackSequence } from './StopFallbackSequence';
import { pruneFallbacks, recordedFallbacks } from '../utils/stopFallbackSequence';
import type {
  BlackboardKeyDeclaration,
  DeploymentControlledStopProfile,
  JsonValue,
  SourceModelProjection,
} from '../types/api';
import type {
  ManualControlGripperDescriptor,
  ManualControlMotionDescriptor,
} from '../types/robotControl';
import type { CarriedObjectLostSignalChoice } from '../utils/systemSignalAuthoring';
import {
  onOpenGlobalRulesRequest,
  takeOpenGlobalRulesRequest,
} from '../state/globalRulesNavigation';

/**
 * Which part of the editor renders: everything (the default), one
 * component's own settings (its Components page), or the cell-level settings
 * that belong to no single component (Deployment, Cell settings).
 */
export type FocusedEditorScope = 'all' | 'cell' | { componentId: string };

interface DeploymentFocusedEditorProps {
  controller: DeploymentWorkspaceController;
  scope?: FocusedEditorScope;
  sourceModel: StructuralResourceState<SourceModelProjection>;
  /** Component-type facts by profile id: the collision bodies a cell collision rule can select. */
  componentProfiles?: Readonly<Record<string, ComponentProfileFacts>>;
  motionDescriptors: ManualControlMotionDescriptor[];
  gripperDescriptors: ManualControlGripperDescriptor[];
  /** Keys a global rule may read: the Program Draft's declared and system keys; null without a Program. */
  programKeys?: readonly BlackboardKeyDeclaration[] | null;
  /** Published motion targets' qualified Stop chains. */
  stopChains?: readonly TargetStopChain[];
  /** The Applied Program's execution group ids; null when no Program is applied. */
  executionGroupIds?: readonly string[] | null;
  systemSignalChoices?: readonly CarriedObjectLostSignalChoice[];
  systemSignalsNeedApply?: boolean;
  /** Outputs holding a core-held `changed outside` signal (pushed I/O samples). */
  changedOutsideOutputs?: ReadonlySet<string>;
  /** The Program Draft's scene object ids; null without a Program. */
  programSceneIds?: readonly string[] | null;
  sceneResourceIds?: readonly string[];
}

const NO_PROGRAM_KEYS: readonly BlackboardKeyDeclaration[] = [];
const NO_COMPONENT_PROFILES: Readonly<Record<string, ComponentProfileFacts>> = {};
const NO_STOP_CHAINS: readonly TargetStopChain[] = [];

interface RuntimeConfiguration {
  index: number;
  runtimeUnitId: string;
  configuration: Record<string, JsonValue>;
  configurationPath: Array<string | number>;
  intentTargetSettings: Record<string, JsonValue> | null;
  framePrefix: string | null;
  /** The component's lane (`components[].lane`); null when it names none. */
  lane: string | null;
  /** A model-free I/O device (runtime_kind io_provider): I/O sections only. */
  ioProvider: boolean;
  /** A model-free pose source (runtime_kind pose_source): edited in its own section. */
  poseSource: boolean;
  /** A model-free AI model endpoint (runtime_kind ai_model): edited in its own section. */
  aiModel: boolean;
  dataExchange: boolean;
  /** A sensor (runtime_kind sensor, e.g. the point-cloud source): edited in its own section. */
  sensor: boolean;
  /** The AI assistant (runtime_kind assistant): edited in its own section. */
  assistant: boolean;
  /** The simulator (runtime_kind simulator, OD-427): no settings. */
  simulator: boolean;
}

const POSE_SOURCE_RUNTIME_KIND = 'pose_source';
const AI_MODEL_RUNTIME_KIND = 'ai_model';
const SENSOR_RUNTIME_KIND = 'sensor';
const ASSISTANT_RUNTIME_KIND = 'assistant';
const SIMULATOR_RUNTIME_KIND = 'simulator';
/** An absolute ROS topic name (the compiler checks it fully). */
const ROS_TOPIC = /^\/[A-Za-z0-9_/~{}]*$/;

interface MotionTargetLimit {
  runtimeIndex: number;
  rowIndex: number;
  componentId: string;
  targetId: string;
  value: number;
  settingsPath: Array<string | number>;
}

interface DirectControlJointLimitDraft {
  componentId: string;
  targetId: string;
  sourceJointName: string;
  maxVelocityRadS: number | null;
  maxAccelerationRadS2: number | null;
  maxJerkRadS3: number | null;
}

interface GripperTargetConfigurationDraft {
  runtimeIndex: number;
  rowIndex: number;
  componentId: string;
  targetId: string;
  description: string;
  actuationKind: 'position_commanded' | 'pneumatic';
  outputMode: 'commanded' | 'none';
  openStateRef: string;
  closedStateRef: string;
  commandDurationS: number;
  pneumaticIo?: JsonValue;
  // Opt-in grasp confirmation, kept verbatim; the owner validates it.
  graspConfirmation?: JsonValue;
  // Optional override of the component's Stop finish tolerance (position units).
  stopFinishTolerance?: number;
  mountFrame: string;
  attachFrame: string;
  tcpFrame: string;
  auxiliaryFrames: string[];
}

function objectValue(value: JsonValue | undefined): Record<string, JsonValue> | null {
  return value !== null && typeof value === 'object' && !Array.isArray(value)
    ? value
    : null;
}

function numberValue(value: JsonValue | undefined): number | null {
  return typeof value === 'number' && Number.isFinite(value) ? value : null;
}

function runtimeConfigurations(
  document: Record<string, JsonValue> | null,
): RuntimeConfiguration[] {
  if (document?.api_version === 'manyforge.deployment_intent.v4') {
    const components = document.components;
    if (!Array.isArray(components)) return [];
    return components.flatMap((value, index) => {
      const component = objectValue(value);
      const configuration = objectValue(component?.configuration);
      const targetSettings = objectValue(component?.target_settings);
      const componentId = component?.component_id;
      if (configuration === null || targetSettings === null || typeof componentId !== 'string') {
        return [];
      }
      const limits = Object.entries(targetSettings).flatMap(([targetId, setting]) => {
        const row = objectValue(setting);
        return row === null ? [] : [{
          ...row,
          controllable_component_id: componentId,
          command_target_id: targetId,
        }];
      });
      return [{
        index,
        runtimeUnitId: componentId,
        configuration: { ...configuration, motion_target_limits: limits },
        configurationPath: ['components', index, 'configuration'],
        intentTargetSettings: targetSettings,
        framePrefix: configuration.runtime_kind === 'ros2_control'
          ? (typeof component?.frame_prefix === 'string' ? component.frame_prefix : '')
          : null,
        lane: typeof component?.lane === 'string' ? component.lane : null,
        ioProvider: isIoProviderComponent(component ?? undefined),
        poseSource: configuration.runtime_kind === POSE_SOURCE_RUNTIME_KIND,
        aiModel: configuration.runtime_kind === AI_MODEL_RUNTIME_KIND,
        dataExchange: configuration.runtime_kind === 'data_exchange',
        sensor: configuration.runtime_kind === SENSOR_RUNTIME_KIND,
        assistant: configuration.runtime_kind === ASSISTANT_RUNTIME_KIND,
        simulator: configuration.runtime_kind === SIMULATOR_RUNTIME_KIND,
      }];
    });
  }
  const graph = objectValue(document?.graph);
  const runtimeUnits = graph?.runtime_units;
  if (!Array.isArray(runtimeUnits)) return [];
  return runtimeUnits.flatMap((value, index) => {
    const runtime = objectValue(value);
    const configuration = objectValue(runtime?.configuration);
    const runtimeUnitId = runtime?.runtime_unit_id;
    return configuration !== null && typeof runtimeUnitId === 'string'
      ? [{
        index,
        runtimeUnitId,
        configuration,
        configurationPath: ['graph', 'runtime_units', index, 'configuration'],
        intentTargetSettings: null,
        framePrefix: null,
        lane: null,
        ioProvider: false,
        poseSource: false,
        aiModel: false,
        dataExchange: false,
        sensor: false,
        assistant: false,
        simulator: false,
      }]
      : [];
  });
}

/**
 * An intent row is the component itself; a compiled runtime unit holds the
 * components its target rows name.
 */
function runtimeHoldsComponent(runtime: RuntimeConfiguration, componentId: string): boolean {
  if (runtime.intentTargetSettings !== null) return runtime.runtimeUnitId === componentId;
  return ['motion_target_limits', 'gripper_target_configurations', 'direct_control_joint_limits', 'io_signals']
    .some((key) => {
      const rows = runtime.configuration[key];
      return Array.isArray(rows) && rows.some((row) => objectValue(row)?.controllable_component_id === componentId);
    });
}

/** Motion robots offered to geometric-contact I/O authoring. */
export function geometricContactRobotOptions(
  motionDescriptors: readonly ManualControlMotionDescriptor[],
): GeometricContactRobotOption[] {
  return [...new Map(motionDescriptors.map((descriptor) => [
    descriptor.controllableComponentId,
    { componentId: descriptor.controllableComponentId },
  ])).values()].sort((left, right) => left.componentId.localeCompare(right.componentId));
}

function motionTargetLimits(runtimes: RuntimeConfiguration[]): MotionTargetLimit[] {
  return runtimes.flatMap((runtime) => {
    const rows = runtime.configuration.motion_target_limits;
    if (!Array.isArray(rows)) return [];
    return rows.flatMap((value, rowIndex) => {
      const row = objectValue(value);
      const componentId = row?.controllable_component_id;
      const targetId = row?.command_target_id;
      const limit = numberValue(row?.maximum_tcp_linear_speed_mps);
      return typeof componentId === 'string'
        && typeof targetId === 'string'
        && limit !== null
        ? [{
          runtimeIndex: runtime.index,
          rowIndex,
          componentId,
          targetId,
          value: limit,
          settingsPath: runtime.intentTargetSettings === null
            ? [...runtime.configurationPath, 'motion_target_limits', rowIndex]
            : ['components', runtime.index, 'target_settings', targetId],
        }]
        : [];
    });
  });
}

function directControlJointLimits(
  runtime: RuntimeConfiguration | undefined,
): DirectControlJointLimitDraft[] {
  const rows = runtime?.configuration.direct_control_joint_limits;
  if (!Array.isArray(rows)) return [];
  return rows.flatMap((value) => {
    const row = objectValue(value);
    const componentId = row?.controllable_component_id;
    const targetId = row?.command_target_id;
    const sourceJointName = row?.source_joint_name;
    if (
      typeof componentId !== 'string'
      || typeof targetId !== 'string'
      || typeof sourceJointName !== 'string'
    ) return [];
    return [{
      componentId,
      targetId,
      sourceJointName,
      maxVelocityRadS: numberValue(row?.max_velocity_rad_s),
      maxAccelerationRadS2: numberValue(row?.max_acceleration_rad_s2),
      maxJerkRadS3: numberValue(row?.max_jerk_rad_s3),
    }];
  });
}

/**
 * Where a runtime's settings live: a Scenario (intent) component nests them
 * under `runtime_configuration`, a compiled runtime unit holds them directly.
 * Returns the settings object and its document path.
 */
function runtimeSettingsAt(runtime: RuntimeConfiguration): {
  settings: Record<string, JsonValue>;
  path: Array<string | number>;
} {
  const nested = objectValue(runtime.configuration.runtime_configuration);
  return nested !== null
    ? { settings: nested, path: [...runtime.configurationPath, 'runtime_configuration'] }
    : { settings: runtime.configuration, path: runtime.configurationPath };
}

/** Where a runtime's gripper rows live, and their document path. */
function gripperRowsAt(runtime: RuntimeConfiguration): {
  rows: JsonValue | undefined;
  path: Array<string | number>;
} {
  const { settings, path } = runtimeSettingsAt(runtime);
  return { rows: settings.gripper_target_configurations, path: [...path, 'gripper_target_configurations'] };
}

function gripperTargetConfigurations(
  runtimes: RuntimeConfiguration[],
): GripperTargetConfigurationDraft[] {
  return runtimes.flatMap((runtime) => {
    const { rows } = gripperRowsAt(runtime);
    if (!Array.isArray(rows)) return [];
    return rows.flatMap((value, rowIndex) => {
      const row = objectValue(value);
      const componentId = row?.controllable_component_id;
      const targetId = row?.command_target_id;
      const description = row?.description;
      const actuationKind = row?.actuation_kind;
      const outputMode = row?.output_mode;
      const openStateRef = row?.open_state_ref;
      const closedStateRef = row?.closed_state_ref;
      const commandDurationS = numberValue(row?.command_duration_s);
      const pneumaticIo = row?.pneumatic_io;
      const graspConfirmation = row?.grasp_confirmation;
      const stopFinishTolerance = row?.stop_finish_tolerance;
      const mountFrame = row?.mount_frame;
      const attachFrame = row?.attach_frame;
      const tcpFrame = row?.tcp_frame;
      const auxiliaryFrames = row?.auxiliary_frames;
      if (
        typeof componentId !== 'string'
        || typeof targetId !== 'string'
        || typeof description !== 'string'
        || (actuationKind !== 'position_commanded' && actuationKind !== 'pneumatic')
        || (outputMode !== 'commanded' && outputMode !== 'none')
        || typeof openStateRef !== 'string'
        || typeof closedStateRef !== 'string'
        || commandDurationS === null
        || (stopFinishTolerance !== undefined
          && (actuationKind !== 'position_commanded'
            || typeof stopFinishTolerance !== 'number'
            || !Number.isFinite(stopFinishTolerance)
            || stopFinishTolerance < 0))
        || typeof mountFrame !== 'string'
        || typeof attachFrame !== 'string'
        || typeof tcpFrame !== 'string'
        || !Array.isArray(auxiliaryFrames)
        || auxiliaryFrames.some((item) => typeof item !== 'string')
      ) return [];
      return [{
        runtimeIndex: runtime.index,
        rowIndex,
        componentId,
        targetId,
        description,
        actuationKind,
        outputMode,
        openStateRef,
        closedStateRef,
        commandDurationS,
        ...(pneumaticIo === undefined ? {} : { pneumaticIo }),
        ...(graspConfirmation === undefined ? {} : { graspConfirmation }),
        ...(stopFinishTolerance === undefined ? {} : { stopFinishTolerance }),
        mountFrame,
        attachFrame,
        tcpFrame,
        auxiliaryFrames: auxiliaryFrames as string[],
      }];
    });
  });
}

function gripperConfigurationValue(
  draft: GripperTargetConfigurationDraft,
): JsonValue {
  return {
    controllable_component_id: draft.componentId,
    command_target_id: draft.targetId,
    description: draft.description.trim(),
    actuation_kind: draft.actuationKind,
    output_mode: draft.outputMode,
    open_state_ref: draft.openStateRef,
    closed_state_ref: draft.closedStateRef,
    command_duration_s: draft.commandDurationS,
    ...(draft.pneumaticIo === undefined ? {} : { pneumatic_io: draft.pneumaticIo }),
    ...(draft.graspConfirmation === undefined ? {} : { grasp_confirmation: draft.graspConfirmation }),
    ...(draft.actuationKind === 'position_commanded' && draft.stopFinishTolerance !== undefined
      ? { stop_finish_tolerance: draft.stopFinishTolerance } : {}),
    mount_frame: draft.mountFrame,
    attach_frame: draft.attachFrame,
    tcp_frame: draft.tcpFrame,
    auxiliary_frames: [...draft.auxiliaryFrames].sort(),
  };
}

interface ControlledStopTarget {
  key: string;
  componentId: string;
  targetId: string;
  label: string;
  profile: DeploymentControlledStopProfile | null;
  derivedRows: number;
}

function controlledStopTargets(document: Record<string, JsonValue> | null): ControlledStopTarget[] {
  if (document?.api_version === 'manyforge.deployment_intent.v4') {
    return (Array.isArray(document.components) ? document.components : []).flatMap((componentValue) => {
      const component = objectValue(componentValue);
      const componentId = component?.component_id;
      const settings = objectValue(component?.target_settings);
      if (typeof componentId !== 'string' || settings === null) return [];
      return Object.entries(settings).flatMap(([targetId, settingValue]) => {
        const stop = objectValue(objectValue(settingValue)?.controlled_stop);
        const mode = stop?.stop_mode;
        const deceleration = numberValue(stop?.deceleration_time_s);
        const natural = stop?.allow_natural_completion_on_short_path;
        const jerkEnabled = stop?.jerk_limits_enabled;
        const limits = stop?.per_joint_limits;
        if ((mode !== 'soft_on_path' && mode !== 'spring_back_hold' && mode !== 'spring_back_fast')
          || deceleration === null || typeof natural !== 'boolean'
          || typeof jerkEnabled !== 'boolean' || !Array.isArray(limits)) return [];
        const normalizedLimits = limits.flatMap((limitValue) => {
          const limit = objectValue(limitValue);
          const sourceJoint = limit?.source_joint_name;
          const maximum = numberValue(limit?.max_deceleration_rad_s2);
          const threshold = numberValue(limit?.settle_velocity_threshold_rad_s);
          const jerk = limit?.max_jerk_rad_s3 === undefined
            ? null : numberValue(limit.max_jerk_rad_s3);
          if (typeof sourceJoint !== 'string' || maximum === null || threshold === null
            || (limit?.max_jerk_rad_s3 !== undefined && jerk === null)) return [];
          return [{
            resource_id: sourceJoint,
            max_deceleration: { coordinate_kind: 'angular_rad_s2', value: maximum },
            settle_velocity_threshold: { coordinate_kind: 'angular_rad_s', value: threshold },
            ...(jerk === null ? {} : {
              max_jerk: { coordinate_kind: 'angular_rad_s3', value: jerk },
            }),
          }];
        });
        if (normalizedLimits.length !== limits.length || normalizedLimits.length === 0) return [];
        const maxStopTime = stop?.max_stop_time_s === undefined
          ? undefined : numberValue(stop.max_stop_time_s);
        if (maxStopTime === null) return [];
        const fallbacks = recordedFallbacks(stop);
        if (fallbacks === null) return [];
        return [{
          key: JSON.stringify([componentId, targetId]),
          componentId,
          targetId,
          label: `${componentId} · ${targetId}`,
          profile: {
            stop_mode: mode,
            deceleration_time_s: deceleration,
            allow_natural_completion_on_short_path: natural,
            jerk_limits_enabled: jerkEnabled,
            per_resource_limits: normalizedLimits,
            ...(maxStopTime === undefined ? {} : { max_stop_time_s: maxStopTime }),
            fallback_stop_modes: pruneFallbacks(mode, fallbacks),
          },
          derivedRows: 1,
        } satisfies ControlledStopTarget];
      });
    });
  }
  const policies = objectValue(document?.policies);
  const rows = policies?.stop_stage_parameters;
  const graph = objectValue(document?.graph);
  if (!Array.isArray(rows) || !Array.isArray(graph?.control_bindings)) return [];
  const byBinding = new Map<string, JsonValue[]>();
  for (const value of rows) {
    const row = objectValue(value);
    if (typeof row?.control_binding_id !== 'string') continue;
    const group = byBinding.get(row.control_binding_id) ?? [];
    group.push(value);
    byBinding.set(row.control_binding_id, group);
  }
  const grouped = new Map<string, {
    componentId: string;
    targetId: string;
    rows: JsonValue[];
  }>();
  for (const value of graph.control_bindings) {
    const binding = objectValue(value);
    const id = binding?.control_binding_id;
    const revision = binding?.control_binding_revision;
    const targetRows = typeof id === 'string' ? byBinding.get(id) : undefined;
    const componentId = binding?.controllable_component_id;
    const targetId = binding?.command_target_id;
    if (!binding || typeof id !== 'string' || typeof revision !== 'string'
      || typeof componentId !== 'string' || typeof targetId !== 'string'
      || !targetRows?.length) continue;
    const key = JSON.stringify([componentId, targetId]);
    const group = grouped.get(key) ?? {
      componentId, targetId, rows: [],
    };
    group.rows.push(...targetRows.filter((rowValue) => {
      const row = objectValue(rowValue);
      return row?.stop_escalation_stage_id === 'motion_controlled_stop'
        && objectValue(row.provider_contract_ref)?.provider_contract_role_id === 'stop_contract';
    }));
    grouped.set(key, group);
  }
  return [...grouped.entries()].flatMap(([key, group]) => {
    const normalized = normalizedStopProfile(group.rows);
    if (group.rows.length === 0) return [];
    return [{
      key,
      componentId: group.componentId,
      targetId: group.targetId,
      label: `${group.componentId} · ${group.targetId}`,
      profile: normalized?.profile ?? null,
      derivedRows: normalized?.derivedRows ?? group.rows.length,
    }];
  });
}

function normalizedStopProfile(
  rows: JsonValue[],
): { profile: DeploymentControlledStopProfile; derivedRows: number } | null {
  const profiles = rows.flatMap((value) => {
    const row = objectValue(value);
    const provider = objectValue(row?.provider_contract_ref);
    if (
      row?.stop_escalation_stage_id !== 'motion_controlled_stop'
      || provider?.provider_contract_role_id !== 'stop_contract'
    ) return [];
    const parameters = objectValue(row.default_contract_parameters);
    const mode = parameters?.stop_mode;
    const deceleration = numberValue(parameters?.deceleration_time_s);
    const natural = parameters?.allow_natural_completion_on_short_path;
    const limits = parameters?.per_resource_limits;
    if (
      (mode !== 'soft_on_path' && mode !== 'spring_back_hold' && mode !== 'spring_back_fast')
      || deceleration === null
      || typeof natural !== 'boolean'
      || !Array.isArray(limits)
    ) return [];
    const normalizedLimits = limits.flatMap((limitValue) => {
      const limit = objectValue(limitValue);
      const maximum = objectValue(limit?.max_deceleration);
      const threshold = objectValue(limit?.settle_velocity_threshold);
      const jerk = objectValue(limit?.max_jerk);
      const jerkEntry = Object.entries(jerk ?? {}).find(
        ([key, candidate]) => key.startsWith('value_') && typeof candidate === 'number',
      );
      const maximumEntry = Object.entries(maximum ?? {}).find(
        ([key, candidate]) => key.startsWith('value_') && typeof candidate === 'number',
      );
      const thresholdEntry = Object.entries(threshold ?? {}).find(
        ([key, candidate]) => key.startsWith('value_') && typeof candidate === 'number',
      );
      return typeof limit?.resource_id === 'string'
        && typeof maximum?.coordinate_kind === 'string'
        && typeof threshold?.coordinate_kind === 'string'
        && maximumEntry !== undefined
        && thresholdEntry !== undefined
        ? [{
            resource_id: limit.resource_id,
            max_deceleration: {
              coordinate_kind: maximum.coordinate_kind,
              value: maximumEntry[1] as number,
            },
            settle_velocity_threshold: {
              coordinate_kind: threshold.coordinate_kind,
              value: thresholdEntry[1] as number,
            },
            ...(typeof jerk?.coordinate_kind === 'string' && jerkEntry !== undefined ? {
              max_jerk: { coordinate_kind: jerk.coordinate_kind, value: jerkEntry[1] as number },
            } : {}),
          }]
        : [];
    });
    if (normalizedLimits.length !== limits.length || normalizedLimits.length === 0) return [];
    const maxStopTime = parameters?.max_stop_time_s === undefined
      ? undefined : numberValue(parameters.max_stop_time_s);
    if (maxStopTime === null) return [];
    // A document carrying the deleted `recoverable_substitution_mode` is
    // refused (null), as Core and the backend refuse it.
    const fallbacks = recordedFallbacks(parameters);
    if (fallbacks === null) return [];
    return [{
      stop_mode: mode,
      deceleration_time_s: deceleration,
      allow_natural_completion_on_short_path: natural,
      jerk_limits_enabled: typeof parameters?.jerk_limits_enabled === 'boolean'
        ? parameters.jerk_limits_enabled : null,
      per_resource_limits: normalizedLimits,
      ...(maxStopTime === undefined ? {} : { max_stop_time_s: maxStopTime }),
      fallback_stop_modes: pruneFallbacks(mode, fallbacks),
    } satisfies DeploymentControlledStopProfile];
  });
  if (profiles.length === 0 || profiles.length !== rows.length) return null;
  const first = JSON.stringify(profiles[0]);
  if (profiles.some((profile) => JSON.stringify(profile) !== first)) return null;
  return { profile: profiles[0], derivedRows: profiles.length };
}

function format(value: number | null, digits = 3): string {
  if (value === null) return 'not declared';
  return Number(value.toFixed(digits)).toString();
}

function shortIdentity(value: string | null | undefined): string {
  if (!value) return 'not declared';
  return value.length > 38 ? `${value.slice(0, 34)}…` : value;
}

function FramePrefixDraft({ value, disabled, onCommit }: {
  value: string;
  disabled: boolean;
  onCommit: (value: string) => Promise<unknown> | unknown;
}) {
  const [draft, setDraft] = useState(value);
  useEffect(() => { setDraft(value); }, [value]);
  const formatInvalid = draft !== '' && (draft.startsWith('/') || !draft.endsWith('/')
    || /[^A-Za-z0-9_/]/.test(draft));
  // An owner refusal shows in the yellow Deployment notice row, not here.
  const commit = async () => {
    if (draft === value || formatInvalid) return;
    await onCommit(draft);
  };
  return (
    <label className={`deployment-focused-field${formatInvalid ? ' invalid' : ''}`}>
      <span>TF frame prefix</span>
      <input value={draft} disabled={disabled} aria-invalid={formatInvalid}
        onChange={(event) => { setDraft(event.target.value); }}
        onBlur={() => { void commit(); }}
        onKeyDown={(event) => {
          if (event.key === 'Enter') event.currentTarget.blur();
          if (event.key === 'Escape') setDraft(value);
        }} />
      <small>Empty keeps unprefixed frames. Applying a change restarts this robot holding.</small>
      {formatInvalid && <small className="deployment-field-error inline-message severity-error">
        {"Frame prefix must be empty or use only ASCII letters, digits, '_' and '/', without a leading '/' and with a trailing '/'."}
      </small>}
    </label>
  );
}

export function NumberDraft({
  label,
  title,
  value,
  unit,
  min,
  exclusiveMin,
  max,
  step,
  disabled,
  onCommit,
}: {
  label: string;
  title?: string;
  value: number;
  unit?: string;
  min?: number;
  /** The value must be greater than this (the backend's exclusive minimum). */
  exclusiveMin?: number;
  max?: number;
  step?: number;
  disabled: boolean;
  onCommit: (value: number) => Promise<unknown> | unknown;
}) {
  const [draft, setDraft] = useState(String(value));
  const [invalid, setInvalid] = useState(false);
  useEffect(() => {
    setDraft(String(value));
    setInvalid(false);
  }, [value]);
  const commit = async () => {
    const parsed = Number(draft);
    if (
      !Number.isFinite(parsed)
      || (min !== undefined && parsed < min)
      || (exclusiveMin !== undefined && !(parsed > exclusiveMin))
      || (max !== undefined && parsed > max)
    ) {
      setInvalid(true);
      return;
    }
    if (parsed === value) return;
    // An owner refusal shows in the yellow Deployment notice row, not here.
    await onCommit(parsed);
  };
  return (
    <label className={`deployment-focused-field${invalid ? ' invalid' : ''}`} title={title}>
      <span>{label}</span>
      <span className="deployment-number-with-unit">
        <input
          type="number"
          value={draft}
          min={min ?? exclusiveMin}
          max={max}
          step={step ?? 'any'}
          disabled={disabled}
          onChange={(event) => {
            setDraft(event.target.value);
            setInvalid(false);
          }}
          onBlur={() => { void commit(); }}
          onKeyDown={(event) => {
            if (event.key === 'Enter') event.currentTarget.blur();
            if (event.key === 'Escape') {
              setDraft(String(value));
              setInvalid(false);
              event.currentTarget.blur();
            }
          }}
        />
        {unit && <small>{unit}</small>}
      </span>
      {invalid && <small className="deployment-field-error inline-message severity-error">Enter a number within the allowed range.</small>}
    </label>
  );
}

// Bare number cell with the NumberDraft commit pattern: commits a valid value on
// Enter/blur only, Escape restores; for table rows that carry no field label.
function CommitNumberInput({
  value,
  min,
  disabled,
  ariaLabel,
  onCommit,
}: {
  value: number;
  min: number;
  disabled: boolean;
  ariaLabel: string;
  onCommit: (value: number) => Promise<unknown> | unknown;
}) {
  const [draft, setDraft] = useState(String(value));
  const [invalid, setInvalid] = useState(false);
  useEffect(() => {
    setDraft(String(value));
    setInvalid(false);
  }, [value]);
  const commit = async () => {
    const parsed = Number(draft);
    if (draft.trim() === '' || !Number.isFinite(parsed) || parsed < min) {
      setInvalid(true);
      return;
    }
    if (parsed === value) return;
    // An owner refusal shows in the yellow Deployment notice row, not here.
    await onCommit(parsed);
  };
  return (
    <input
      type="number"
      className={invalid ? 'draft-input-invalid' : undefined}
      value={draft}
      min={min}
      step="any"
      disabled={disabled}
      aria-label={ariaLabel}
      aria-invalid={invalid || undefined}
      title={invalid ? 'Enter a number within the allowed range.' : undefined}
      onChange={(event) => {
        setDraft(event.target.value);
        setInvalid(false);
      }}
      onBlur={() => { void commit(); }}
      onKeyDown={(event) => {
        if (event.key === 'Enter') event.currentTarget.blur();
        if (event.key === 'Escape') {
          setDraft(String(value));
          setInvalid(false);
          event.currentTarget.blur();
        }
      }}
    />
  );
}

function OptionalNumberDraft({
  label,
  value,
  unit,
  disabled,
  onCommit,
  maximum,
  minimum,
  placeholder = 'model only',
  ariaLabel,
}: {
  label: string;
  value: number | null;
  unit: string;
  disabled: boolean;
  onCommit: (value: number | null) => Promise<unknown> | unknown;
  maximum?: number;
  minimum?: number;
  placeholder?: string;
  ariaLabel?: string;
}) {
  const [draft, setDraft] = useState(value === null ? '' : String(value));
  const [invalid, setInvalid] = useState(false);
  useEffect(() => {
    setDraft(value === null ? '' : String(value));
    setInvalid(false);
  }, [value]);
  const commit = async () => {
    const parsed = draft.trim() === '' ? null : Number(draft);
    if (parsed !== null && (!Number.isFinite(parsed) || parsed <= 0
      || (maximum !== undefined && parsed > maximum)
      || (minimum !== undefined && parsed < minimum))) {
      setInvalid(true);
      return;
    }
    if (parsed === value) return;
    // A well-formed value the owner refused is not an input-format error: the
    // refusal shows in the yellow Deployment notice row, not here.
    setInvalid(false);
    await onCommit(parsed);
  };
  return (
    <label className={`deployment-focused-field${invalid ? ' invalid' : ''}`}>
      <span>{label}</span>
      <span className="deployment-number-with-unit">
        <input
          type="number"
          value={draft}
          min={minimum ?? 0.000001}
          max={maximum}
          step="any"
          placeholder={placeholder}
          aria-label={ariaLabel}
          disabled={disabled}
          onChange={(event) => {
            setDraft(event.target.value);
            setInvalid(false);
          }}
          onBlur={() => { void commit(); }}
          onKeyDown={(event) => {
            if (event.key === 'Enter') event.currentTarget.blur();
            if (event.key === 'Escape') {
              setDraft(value === null ? '' : String(value));
              setInvalid(false);
              event.currentTarget.blur();
            }
          }}
        />
        <small>{unit}</small>
      </span>
      {invalid && <small className="deployment-field-error inline-message severity-error">
        {maximum === 0 ? 'Enable ordinary jerk shaping first, or leave blank.'
          : minimum !== undefined ? `Use at least ${minimum}${maximum === undefined ? '' : ` and at most ${maximum}`}, or clear the manual jerk cap first.`
          : maximum === undefined ? 'Enter a positive value, or leave blank.'
            : `Enter a positive value at most ${maximum}, or leave blank.`}
      </small>}
    </label>
  );
}

function updatedDirectControlJointLimits(
  current: DirectControlJointLimitDraft[],
  identity: Pick<DirectControlJointLimitDraft, 'componentId' | 'targetId' | 'sourceJointName'>,
  field: 'maxVelocityRadS' | 'maxAccelerationRadS2' | 'maxJerkRadS3',
  value: number | null,
): JsonValue[] {
  const existing = current.find((row) => (
    row.componentId === identity.componentId
    && row.targetId === identity.targetId
    && row.sourceJointName === identity.sourceJointName
  ));
  const next = {
    ...identity,
    maxVelocityRadS: existing?.maxVelocityRadS ?? null,
    maxAccelerationRadS2: existing?.maxAccelerationRadS2 ?? null,
    maxJerkRadS3: existing?.maxJerkRadS3 ?? null,
    [field]: value,
  };
  return current
    .filter((row) => !(
      row.componentId === identity.componentId
      && row.targetId === identity.targetId
      && row.sourceJointName === identity.sourceJointName
    ))
    .concat(
      next.maxVelocityRadS === null
      && next.maxAccelerationRadS2 === null
      && next.maxJerkRadS3 === null
        ? []
        : [next],
    )
    .sort((left, right) => (
      `${left.componentId}\u0000${left.targetId}\u0000${left.sourceJointName}`
        .localeCompare(`${right.componentId}\u0000${right.targetId}\u0000${right.sourceJointName}`)
    ))
    .map((row) => ({
      controllable_component_id: row.componentId,
      command_target_id: row.targetId,
      source_joint_name: row.sourceJointName,
      ...(row.maxVelocityRadS === null ? {} : { max_velocity_rad_s: row.maxVelocityRadS }),
      ...(row.maxAccelerationRadS2 === null
        ? {}
        : { max_acceleration_rad_s2: row.maxAccelerationRadS2 }),
      ...(row.maxJerkRadS3 === null ? {} : { max_jerk_rad_s3: row.maxJerkRadS3 }),
    }));
}

function DirectControlJointLimitsEditor({
  controller,
  runtime,
  descriptor,
}: {
  controller: DeploymentWorkspaceController;
  runtime: RuntimeConfiguration;
  descriptor: ManualControlMotionDescriptor;
}) {
  const authored = directControlJointLimits(runtime);
  const targets = runtime.configuration.motion_target_limits;
  const target = Array.isArray(targets) ? targets.map(objectValue).find((row) => (
    row?.controllable_component_id === descriptor.controllableComponentId
    && row?.command_target_id === descriptor.commandTargetId
  )) : null;
  const ordinary = objectValue(target?.ordinary_motion_jerk);
  const ordinaryRows = Array.isArray(ordinary?.joint_limits) ? ordinary.joint_limits : [];
  const disabled = !controller.mutationAvailable || controller.busy;
  const commit = (
    sourceJointName: string,
    field: 'maxVelocityRadS' | 'maxAccelerationRadS2' | 'maxJerkRadS3',
    value: number | null,
  ) => controller.mutate(
    [
      ...runtime.configurationPath,
      'direct_control_joint_limits',
    ],
    'set',
    updatedDirectControlJointLimits(authored, {
      componentId: descriptor.controllableComponentId,
      targetId: descriptor.commandTargetId,
      sourceJointName,
    }, field, value),
  );
  return (
    <details className="deployment-joint-caps">
      <summary>Robot Control joint caps</summary>
      <div className="deployment-joint-cap-list">
        {descriptor.operationalJointLimits.map((limit) => {
          const draft = authored.find((row) => (
            row.componentId === descriptor.controllableComponentId
            && row.targetId === descriptor.commandTargetId
            && row.sourceJointName === limit.sourceJointName
          ));
          const ordinaryJoint = ordinaryRows.map(objectValue).find((row) => (
            row?.source_joint_name === limit.sourceJointName
          ));
          // Only explicit Draft caps are known here. Presets and final
          // consistency remain the activation owner's responsibility.
          const jerkMaximum = ordinary?.enabled !== true ? 0
            : numberValue(ordinaryJoint?.override_rad_s3) ?? undefined;
          return (
            <section className="deployment-joint-cap" key={limit.sourceJointName}>
              <header>
                <strong>{limit.sourceJointName}</strong>
                <small>
                  Model: {format(limit.modelMaxVelocityRadS)} rad/s · {' '}
                  {format(limit.modelMaxAccelerationRadS2)} rad/s²
                </small>
              </header>
              <div className="deployment-focused-form-grid">
                <OptionalNumberDraft
                  label="Maximum velocity"
                  value={draft?.maxVelocityRadS ?? null}
                  maximum={limit.modelMaxVelocityRadS}
                  unit="rad/s"
                  disabled={disabled}
                  onCommit={(value) => commit(limit.sourceJointName, 'maxVelocityRadS', value)}
                />
                <OptionalNumberDraft
                  label="Maximum acceleration"
                  value={draft?.maxAccelerationRadS2 ?? null}
                  maximum={limit.modelMaxAccelerationRadS2 ?? undefined}
                  unit="rad/s²"
                  disabled={disabled}
                  onCommit={(value) => commit(limit.sourceJointName, 'maxAccelerationRadS2', value)}
                />
                <OptionalNumberDraft
                  label="Maximum jerk"
                  value={draft?.maxJerkRadS3 ?? null}
                  maximum={jerkMaximum}
                  placeholder={ordinary?.enabled === true ? 'ordinary profile' : 'enable ordinary jerk first'}
                  unit="rad/s³"
                  disabled={disabled}
                  onCommit={(value) => commit(limit.sourceJointName, 'maxJerkRadS3', value)}
                />
              </div>
              <small className="deployment-joint-effective">
                Currently applied effective limit: {format(limit.effectiveMaxVelocityRadS)} rad/s · {' '}
                {format(limit.effectiveMaxAccelerationRadS2)} rad/s² · {' '}
                {format(limit.effectiveMaxJerkRadS3)} rad/s³
              </small>
            </section>
          );
        })}
      </div>
      <p className="field-help">
        Blank velocity and acceleration fields use the robot model. Manual jerk caps require ordinary jerk shaping and cannot exceed its limits. Clear manual jerk caps before switching ordinary shaping off. Draft changes become effective only after Deployment Apply.
      </p>
    </details>
  );
}

function OrdinaryMotionJerkEditor({ controller, runtime, limit, descriptor }: {
  controller: DeploymentWorkspaceController;
  runtime: RuntimeConfiguration;
  limit: MotionTargetLimit;
  descriptor: ManualControlMotionDescriptor | null;
}) {
  const rows = runtime.configuration.motion_target_limits;
  const target = Array.isArray(rows) ? objectValue(rows[limit.rowIndex]) : null;
  const settings = objectValue(target?.ordinary_motion_jerk) ?? {
    enabled: false, preset_reference_time_s: 1, joint_limits: [],
  };
  const applied = descriptor?.ordinaryJerk ?? null;
  const disabled = !controller.mutationAvailable || controller.busy || applied === null;
  const enabled = settings.enabled === true;
  const joints = Array.isArray(settings.joint_limits) ? settings.joint_limits : [];
  const manualCaps = directControlJointLimits(runtime).filter((row) => (
    row.componentId === limit.componentId && row.targetId === limit.targetId
    && row.maxJerkRadS3 !== null
  ));
  const commit = (changes: Record<string, JsonValue>) => controller.mutate(
    [...limit.settingsPath, 'ordinary_motion_jerk'],
    'set', { ...settings, ...changes },
  );
  const override = (sourceJointName: string, value: number | null) => {
    const existing = joints.map(objectValue).find((row) => row?.source_joint_name === sourceJointName);
    const next = { ...(existing ?? { source_joint_name: sourceJointName }) };
    if (value === null) delete next.override_rad_s3;
    else next.override_rad_s3 = value;
    return commit({ joint_limits: [
      ...joints.filter((row) => objectValue(row)?.source_joint_name !== sourceJointName),
      ...(value !== null ? [next] : []),
    ] });
  };
  return (
    <section className="deployment-joint-caps">
      <div className="deployment-focused-form-grid">
        <label className="deployment-focused-field"
          title={applied === null ? 'No qualified ordinary jerk capability is reported for this target.'
            : 'Applies to Program and manual trajectories. Controlled Stop has its own setting. Save and Apply to activate.'}>
          <span>Ordinary motion jerk</span>
          <select aria-label={`${limit.componentId} / ${limit.targetId} ordinary motion jerk`}
            disabled={disabled} value={enabled ? 'on' : 'off'}
            onChange={(event) => { void commit({ enabled: event.target.value === 'on' }); }}>
            <option value="off" disabled={manualCaps.length > 0}>Off</option>
            <option value="on">Enforce limits</option>
          </select>
        </label>
        <NumberDraft label="Preset reference time" unit="s" min={0.000001} max={1000}
          value={numberValue(settings.preset_reference_time_s) ?? 1} disabled={disabled || !enabled}
          onCommit={(value) => commit({ preset_reference_time_s: value })} />
      </div>
      {manualCaps.length > 0 && <p className="field-help">
        Clear this target's Robot Control jerk caps before switching ordinary shaping off.
      </p>}
      {applied !== null && <details>
        <summary>Ordinary joint jerk limits</summary>
        {applied.jointLimits.map((joint) => {
          const draft = joints.map(objectValue).find((row) => row?.source_joint_name === joint.sourceJointName);
          return <section className="deployment-joint-cap" key={joint.sourceJointName}>
            <OptionalNumberDraft label={joint.sourceJointName} unit="rad/s³"
              value={numberValue(draft?.override_rad_s3)} disabled={disabled || !enabled}
              minimum={manualCaps.find((row) => row.sourceJointName === joint.sourceJointName)?.maxJerkRadS3 ?? undefined}
              placeholder="ManyForge preset"
              onCommit={(value) => override(joint.sourceJointName, value)} />
            <small title="ManyForge preset uses the model acceleration and saved reference time; it is not manufacturer data.">
              Applied: {joint.maximumRadS3 === null ? 'off' : `${format(joint.maximumRadS3)} rad/s³ · ${joint.source}`}
              {' · '}Preset: {format(joint.presetRadS3)} rad/s³
            </small>
          </section>;
        })}
      </details>}
    </section>
  );
}

function ModelAndTargetSection({
  controller,
  sourceModel,
  motionDescriptors,
  limits,
  runtimes,
}: Pick<DeploymentFocusedEditorProps, 'controller' | 'sourceModel' | 'motionDescriptors'> & {
  limits: MotionTargetLimit[];
  runtimes: RuntimeConfiguration[];
}) {
  const source = sourceModel.status === 'ready' ? sourceModel.data : null;
  const [selectedTarget, setSelectedTarget] = useState('');
  const targetKey = (limit: MotionTargetLimit) => JSON.stringify([limit.componentId, limit.targetId]);
  const target = limits.find((limit) => targetKey(limit) === selectedTarget)
    ?? limits.find((limit) => motionDescriptors.some((descriptor) => (
      limit.componentId === descriptor.controllableComponentId
      && limit.targetId === descriptor.commandTargetId
    )))
    ?? limits[0];
  const selectedDescriptor = motionDescriptors.find((descriptor) => (
    target?.componentId === descriptor.controllableComponentId
    && target?.targetId === descriptor.commandTargetId
  )) ?? null;
  const modelTarget = source?.targets.find((item) => item.component_id === target?.componentId
    && item.target_id === target?.targetId);
  const occurrences = source?.occurrences.filter((item) => modelTarget?.model_groups.some(
    (group) => group.model_instance_id === item.model_instance_id,
  )) ?? [];
  const editingDisabled = !controller.mutationAvailable || controller.busy;
  return (
    <details className="dcard" open>
      <summary>Robot model and target limits</summary>
      <div className="deployment-focused-body">
        {limits.length > 1 && target && <label className="deployment-focused-field">
          <span>Target</span>
          <select aria-label="Motion limits target" value={targetKey(target)}
            disabled={controller.busy} onChange={(event) => setSelectedTarget(event.target.value)}>
            {limits.map((limit) => <option key={targetKey(limit)} value={targetKey(limit)}>
              {limit.componentId} / {limit.targetId}
            </option>)}
          </select>
        </label>}
        <div className="deployment-resolved-grid">
          <span><small>Robot source</small><strong>{occurrences.map((item) => item.source_robot_name).join(', ') || 'Unavailable'}</strong></span>
          <span><small>Model</small><strong>{occurrences.map((item) => item.source_model_name).join(', ') || 'Unavailable'}</strong></span>
          <span title={occurrences.map((item) => item.model_revision).join('\n')}><small>Model revision</small><strong>{occurrences.map((item) => shortIdentity(item.model_revision)).join(', ') || 'not declared'}</strong></span>
          <span><small>Planning groups</small><strong>{modelTarget?.model_groups.map((group) => group.source_group_name).join(', ') || 'not declared'}</strong></span>
        </div>
        {sourceModel.status !== 'ready' && (
          <p className="muted">
            {sourceModel.status === 'loading' ? 'Reading source-model facts.' : sourceModel.message}
          </p>
        )}
        {selectedDescriptor !== null && (
          <div className="deployment-limit-table" role="table" aria-label="Source model joint limits">
            <div className="deployment-limit-row heading" role="row">
              <span>Joint</span><span>Position</span><span>Velocity</span><span>Acceleration</span>
            </div>
            {selectedDescriptor.joints.map((joint) => (
              <div className="deployment-limit-row" role="row" key={joint.sourceJointName}>
                <strong>{joint.sourceJointName}</strong>
                <span>{format(joint.minPositionRad)} to {format(joint.maxPositionRad)} rad</span>
                <span>{format(joint.maxVelocityRadS)} rad/s</span>
                <span>{format(joint.maxAccelerationRadS2)} rad/s²</span>
              </div>
            ))}
          </div>
        )}
        <div className="deployment-target-limits">
          {limits.length === 0 && <p className="muted">No Deployment motion-target maximum is declared.</p>}
          {(target ? [target] : []).map((limit) => {
            const matching = selectedDescriptor?.operationalLimit ?? null;
            const runtime = runtimes.find((item) => item.index === limit.runtimeIndex);
            return (
              <div className="deployment-target-limit" key={`${limit.componentId}:${limit.targetId}`}>
                <header>
                  <strong>{limit.componentId} / {limit.targetId}</strong>
                  <small>Compiler-validated Deployment input</small>
                </header>
                {selectedDescriptor === null && <p className="muted">
                  No current motion descriptor for this target. Jerk activation and joint caps are unavailable.
                </p>}
                <NumberDraft
                  label="Maximum TCP linear speed"
                  value={limit.value}
                  unit="m/s"
                  min={0.000001}
                  max={1000}
                  disabled={editingDisabled}
                  onCommit={(value) => controller.updateMotionTargetLimit(
                    limit.componentId,
                    limit.targetId,
                    value,
                  )}
                />
                <p className="field-help">
                  Maximum TCP speed enforced at the active TCP for this target after Apply.
                  Individual motion nodes and manual commands may request a
                  slower speed.
                </p>
                {matching !== null
                  && matching.maximumTcpLinearSpeedMps !== limit.value && (
                  <p className="deployment-applied-comparison">
                    Currently applied: {format(matching.maximumTcpLinearSpeedMps)} m/s
                  </p>
                )}
                {runtime !== undefined && <OrdinaryMotionJerkEditor
                  controller={controller} runtime={runtime} limit={limit}
                  descriptor={selectedDescriptor} />}
                {/* Only a compiled runtime unit carries direct-control caps; the
                    ROS runtime of a Scenario component has no such field. */}
                {matching !== null && selectedDescriptor !== null && (
                  runtime !== undefined && runtime.intentTargetSettings === null && (
                    <DirectControlJointLimitsEditor
                      controller={controller}
                      runtime={runtime}
                      descriptor={selectedDescriptor}
                    />
                  )
                )}
              </div>
            );
          })}
        </div>
        <p className="field-help">
          Physical joint limits remain source-model facts. The Deployment value
          above is the configured TCP-speed maximum; individual motions may
          request a lower speed, and execution validates the measured result.
        </p>
      </div>
    </details>
  );
}

function PneumaticIoDraftFields({ controller, row, document }: {
  controller: DeploymentWorkspaceController;
  row: PneumaticGripperDraft;
  document: Record<string, JsonValue>;
}) {
  const [displayed, setDisplayed] = useState<JsonValue | undefined>(row.pneumaticIo);
  const [error, setError] = useState<string | null>(null);
  const sourceFingerprint = JSON.stringify(row.pneumaticIo);
  const previousSource = useRef(sourceFingerprint);
  useEffect(() => {
    if (sourceFingerprint === previousSource.current) return;
    previousSource.current = sourceFingerprint;
    setDisplayed(row.pneumaticIo);
    setError(null);
  }, [row.pneumaticIo, sourceFingerprint]);
  const disabled = !controller.mutationAvailable || controller.busy;
  const enabled = row.actuationKind === 'pneumatic' && row.outputMode === 'commanded';
  const change = async (
    value: JsonValue | undefined,
    path?: Array<string | number>,
    operation: 'set' | 'remove' = 'set',
  ) => {
    if (value === undefined) {
      setError(null);
      const response = await controller.mutate(row.path, 'remove');
      if (response !== null) setDisplayed(undefined);
      return response;
    }
    if (!enabled) {
      setError('Pneumatic I/O requires a commanded pneumatic gripper. Remove the mapping or restore that mode.');
      return null;
    }
    setError(null);
    if (path === undefined) {
      const problem = pneumaticIoProblem(value);
      if (problem !== null) { setError(problem); return null; }
      const response = await controller.mutate(row.path, 'set', value);
      if (response !== null) setDisplayed(value);
      return response;
    }
    let leaf: JsonValue | undefined = value;
    for (const part of path) {
      if (Array.isArray(leaf) && typeof part === 'number') leaf = leaf[part];
      else if (leaf !== null && typeof leaf === 'object' && !Array.isArray(leaf) && typeof part === 'string') leaf = leaf[part];
      else { leaf = undefined; break; }
    }
    const response = await controller.mutate([...row.path, ...path], operation, leaf);
    if (response !== null) setDisplayed(value);
    return response;
  };
  return (
    <div className="deployment-initial-joints">
      <strong>{row.componentId} / {row.targetId}</strong>
      {!enabled && row.pneumaticIo !== undefined && <p className="inline-message severity-error">Pneumatic I/O is retained but the gripper is not configured for commanded pneumatic output.</p>}
      <PneumaticIoEditor value={displayed} enabled={enabled} disabled={disabled}
        inputs={declaredIoInputs(document)} outputs={declaredIoOutputs(document)}
        onChange={(value, path, operation) => change(value, path, operation)} />
      {error !== null && <p className="inline-message severity-error" role="alert">{error}</p>}
    </div>
  );
}

/**
 * One Deployment field shown with its effective value and default:
 * writing it adds it to the Draft, Reset to default removes it. Not shown
 * until the backend reports the field.
 */
function EffectiveNumberDraft({ controller, effective, path, disabled, ...field }: {
  controller: DeploymentWorkspaceController;
  effective: EffectiveValues | null;
  path: Array<string | number>;
  label: string;
  title?: string;
  unit?: string;
  min?: number;
  exclusiveMin?: number;
  max?: number;
  step?: number;
  disabled: boolean;
}) {
  const row = effectiveField(effective, path);
  if (row === null || typeof row.value !== 'number') return null;
  return (
    <div className="deployment-effective-field">
      <NumberDraft {...field} value={row.value} disabled={disabled}
        onCommit={(value) => controller.mutate(path, 'set', value)} />
      <small>{row.set ? `Set · default ${String(row.default)}` : 'Default'}</small>
      <EffectiveReset controller={controller} effective={effective} path={path} label={field.label}
        disabled={disabled} />
    </div>
  );
}

/** A boolean Deployment field as a checkbox, with its effective value and default. */
function EffectiveCheckbox({ controller, effective, path, label, title, disabled }: {
  controller: DeploymentWorkspaceController;
  effective: EffectiveValues | null;
  path: Array<string | number>;
  label: string;
  title: string;
  disabled: boolean;
}) {
  const row = effectiveField(effective, path);
  if (row === null || typeof row.value !== 'boolean') return null;
  return (
    <div className="deployment-effective-field">
      <label className="toggle-control" title={title}>
        <input type="checkbox" aria-label={label} checked={row.value} disabled={disabled}
          onChange={(event) => { void controller.mutate(path, 'set', event.target.checked); }} />
        {label}
      </label>
      <small>{row.set ? `Set · default ${row.default === true ? 'on' : 'off'}` : 'Default'}</small>
      <EffectiveReset controller={controller} effective={effective} path={path} label={label}
        disabled={disabled} />
    </div>
  );
}

/** Reset to default for a field the Draft sets; nothing when it is not set. */
function EffectiveReset({ controller, effective, path, label, disabled }: {
  controller: DeploymentWorkspaceController;
  effective: EffectiveValues | null;
  path: Array<string | number>;
  label: string;
  disabled: boolean;
}) {
  const row = effectiveField(effective, path);
  if (row === null || !row.set) return null;
  return (
    <button type="button" className="quiet-button" disabled={disabled}
      aria-label={`Reset ${label} to default`} title={`Default: ${String(row.default)}`}
      onClick={() => { void controller.mutate(path, 'remove'); }}>Reset to default</button>
  );
}

/**
 * The simulator (`kind: simulator` models, runtime_kind `simulator`, OD-427):
 * the Program's simulation nodes reach the simulator through it. It has no
 * settings; the page names its lane.
 */
function SimulatorSection({ runtimes }: { runtimes: RuntimeConfiguration[] }) {
  return (
    <details className="dcard" open>
      <summary>Simulator</summary>
      <div className="deployment-focused-body">
        {runtimes.map((runtime) => (
          <section className="deployment-runtime-unit" key={runtime.runtimeUnitId}
            aria-label={`${runtime.runtimeUnitId} simulator`}>
            <header><strong>{runtime.runtimeUnitId}</strong></header>
            <p className="muted">
              {`The Program's simulation nodes (reset, step, set state, entity poses) reach the simulator through this component${
                runtime.lane !== null ? ` on the ${runtime.lane} lane` : ''}. It has no settings.`}
            </p>
          </section>
        ))}
      </div>
    </details>
  );
}

/**
 * Sensor components (`kind: sensor` models, runtime_kind `sensor`): the
 * point-cloud source's topic and source frame (required, no default; a
 * sensor has no lane) and its limits, with their effective values.
 */
function SensorSection({ controller, runtimes, effective }: {
  controller: DeploymentWorkspaceController;
  runtimes: RuntimeConfiguration[];
  effective: EffectiveValues | null;
}) {
  const disabled = !controller.mutationAvailable || controller.busy;
  return (
    <details className="dcard" open>
      <summary>Point-cloud source</summary>
      <div className="deployment-focused-body">
        {runtimes.map((runtime) => {
          const { settings, path: prefix } = runtimeSettingsAt(runtime);
          const id = runtime.runtimeUnitId;
          return (
            <section className="deployment-runtime-unit" key={id} aria-label={`${id} sensor settings`}>
              <header><strong>{id}</strong></header>
              <div className="deployment-focused-form-grid">
                <label className="deployment-focused-field">
                  <span>Topic</span>
                  <DraftTextInput aria-label={`${id} topic`}
                    value={typeof settings.topic === 'string' ? settings.topic : ''} disabled={disabled}
                    validate={(value) => (ROS_TOPIC.test(value.trim()) ? null
                      : 'Enter an absolute ROS topic, e.g. /camera/points.')}
                    onCommit={(value) => { void controller.mutate([...prefix, 'topic'], 'set', value.trim()); }} />
                </label>
                <label className="deployment-focused-field">
                  <span>Source frame</span>
                  <DraftTextInput aria-label={`${id} source frame`}
                    value={typeof settings.source_frame_id === 'string' ? settings.source_frame_id : ''}
                    disabled={disabled} placeholder="frame the cloud is published in"
                    validate={(value) => (value.trim() !== '' ? null : 'Enter the frame the cloud is published in.')}
                    onCommit={(value) => { void controller.mutate([...prefix, 'source_frame_id'], 'set', value.trim()); }} />
                </label>
                <EffectiveNumberDraft controller={controller} effective={effective}
                  path={[...prefix, 'max_points']} label="Max points" min={1} max={200000} step={1}
                  disabled={disabled} />
                <EffectiveNumberDraft controller={controller} effective={effective}
                  path={[...prefix, 'minimum_period_s']} label="Minimum period" unit="s" min={0} max={10}
                  disabled={disabled} />
              </div>
              <p className="field-help">Shown in the 3D view while a viewer is open and the component is enabled; its <code>pointcloud</code> stream shows freshness only (none until something publishes the topic), never a fault.</p>
            </section>
          );
        })}
      </div>
    </details>
  );
}

/** The effective value of a Deployment field, or undefined until reported. */
function plannerOptimize(value: unknown): 'first' | 'rrt_star' | 'best_of_n' {
  return value === 'rrt_star' || value === 'best_of_n' ? value : 'first';
}

function effectiveValue(effective: EffectiveValues | null, path: Array<string | number>): unknown {
  return effectiveField(effective, path)?.value;
}

function ExecutionHostSection({
  controller,
  runtimes,
  document,
  effective,
}: {
  controller: DeploymentWorkspaceController;
  runtimes: RuntimeConfiguration[];
  document: Record<string, JsonValue>;
  effective: EffectiveValues | null;
}) {
  const disabled = !controller.mutationAvailable || controller.busy;
  // A Tool made from parameters is wired on its own Tool editor (OD-357).
  const generatedTools = generatedToolIds(document);
  const pneumaticRows = pneumaticGripperDrafts(document).filter((row) => (
    (row.actuationKind === 'pneumatic' || row.pneumaticIo !== undefined)
    && !generatedTools.has(row.componentId)
  ));
  return (
    <details className="dcard">
      <summary>Execution host configuration</summary>
      <div className="deployment-focused-body">
        {controller.error !== null && controller.errorCauseCode === 'pneumatic_io_presets_coincident' && (
          <p className="inline-message severity-error" role="alert">The gripper's Open and Close presets have the same position. Choose distinct preset positions before using pneumatic I/O.</p>
        )}
        {controller.error !== null && controller.errorCauseCode === 'pneumatic_io_unsupported_on_isaac' && (
          <p className="inline-message severity-error" role="alert">This pneumatic I/O mapping is not supported by Isaac. Use an unmapped Isaac gripper configuration.</p>
        )}
        {runtimes.length === 0 && <p className="muted">No execution host configuration is declared.</p>}
        {runtimes.map((runtime) => {
          const { settings, path: prefix } = runtimeSettingsAt(runtime);
          const positions = runtime.intentTargetSettings === null ? settings.initial_joint_positions_rad : undefined;
          return (
            <section className="deployment-runtime-unit" key={runtime.runtimeUnitId}>
              <header><strong>{runtime.runtimeUnitId}</strong><small>Named authored inputs</small></header>
              <div className="deployment-focused-form-grid">
                {runtime.framePrefix !== null && (
                  <FramePrefixDraft value={runtime.framePrefix} disabled={disabled}
                    onCommit={(value) => controller.mutate(['components', runtime.index, 'frame_prefix'], 'set', value)} />
                )}
                {runtime.intentTargetSettings !== null && (
                  <LifecycleBudgetField controller={controller} effective={effective} componentIndex={runtime.index}
                    componentId={runtime.runtimeUnitId} disabled={disabled} />
                )}
                <EffectiveNumberDraft controller={controller} effective={effective}
                  path={[...prefix, 'execution_tick_hz']} label="Execution cadence" unit="Hz"
                  min={1} max={10000} disabled={disabled} />
                <EffectiveNumberDraft controller={controller} effective={effective}
                  path={[...prefix, 'collision_monitor_period_ms']} label="Collision monitor period" unit="ms"
                  min={1} max={60000} disabled={disabled} />
                <EffectiveNumberDraft controller={controller} effective={effective}
                  path={[...prefix, 'planner_rng_seed']} label="Planner seed" min={0} disabled={disabled} />
                {effectiveField(effective, [...prefix, 'cartesian_timing']) !== null && (
                  <label className="deployment-focused-field"
                    title="How Cartesian paths are timed when a node does not choose. Constant TCP speed holds the tool speed along the path; Time-optimal moves as fast as the limits allow. The TCP speed limit holds either way.">
                    <span>Cartesian timing</span>
                    <select
                      aria-label="Cartesian timing"
                      value={effectiveValue(effective, [...prefix, 'cartesian_timing']) === 'time_optimal' ? 'time_optimal' : 'constant_speed'}
                      disabled={disabled}
                      onChange={(event) => {
                        void controller.mutate([...prefix, 'cartesian_timing'], 'set', event.target.value);
                      }}
                    >
                      <option value="constant_speed">Constant TCP speed</option>
                      <option value="time_optimal">Time-optimal</option>
                    </select>
                    <EffectiveReset controller={controller} effective={effective}
                      path={[...prefix, 'cartesian_timing']} label="Cartesian timing" disabled={disabled} />
                  </label>
                )}
                {runtime.configuration.runtime_kind === 'ros2_control' && (
                  <>
                    <EffectiveNumberDraft controller={controller} effective={effective}
                      path={[...prefix, 'collision_check_step_rad']} label="Collision check step"
                      title="Joint-space distance between the configurations the planner collision-checks. A replan after a refusal uses the finer of this and 0.01 rad. A motion's planner block can override it."
                      unit="rad" exclusiveMin={0} max={0.2} disabled={disabled} />
                    <EffectiveCheckbox controller={controller} effective={effective}
                      path={[...prefix, 'collision_check_fresh_plans']} label="Check fresh plans before dispatch"
                      title="Collision-checks every waypoint of a newly planned move before it starts (ManyForge's engine); a failing plan is replanned. Off: only the planner's own checks (Collision check step) run before the move; the runtime lookahead still stops a move about to collide."
                      disabled={disabled} />
                    {effectiveField(effective, [...prefix, 'planner_search']) !== null && (
                      <label className="deployment-focused-field"
                        title="How the planner searches for a joint path when a motion does not choose. RRT-Connect grows trees from start and goal and connects them; RRT grows one tree from the start.">
                        <span>Planner search</span>
                        <select
                          aria-label="Planner search"
                          value={effectiveValue(effective, [...prefix, 'planner_search']) === 'rrt' ? 'rrt' : 'rrt_connect'}
                          disabled={disabled}
                          onChange={(event) => {
                            void controller.mutate([...prefix, 'planner_search'], 'set', event.target.value);
                          }}
                        >
                          <option value="rrt_connect">RRT-Connect</option>
                          <option value="rrt">RRT</option>
                        </select>
                        <EffectiveReset controller={controller} effective={effective}
                          path={[...prefix, 'planner_search']} label="Planner search" disabled={disabled} />
                      </label>
                    )}
                    {effectiveField(effective, [...prefix, 'planner_optimize']) !== null && (
                      <label className="deployment-focused-field"
                        title="Which path the planner keeps when a motion does not choose. First path returns the first path found. RRT* rewires and spends the node and time budget on the shortest path. Best of N plans N times and keeps the shortest path.">
                        <span>Planner optimize</span>
                        <select
                          aria-label="Planner optimize"
                          value={plannerOptimize(effectiveValue(effective, [...prefix, 'planner_optimize']))}
                          disabled={disabled}
                          onChange={(event) => {
                            void controller.mutate([...prefix, 'planner_optimize'], 'set', event.target.value);
                          }}
                        >
                          <option value="first">First path</option>
                          <option value="rrt_star">RRT*</option>
                          <option value="best_of_n">Best of N</option>
                        </select>
                        <EffectiveReset controller={controller} effective={effective}
                          path={[...prefix, 'planner_optimize']} label="Planner optimize" disabled={disabled} />
                      </label>
                    )}
                    {plannerOptimize(effectiveValue(effective, [...prefix, 'planner_optimize'])) === 'best_of_n' && (
                      <EffectiveNumberDraft controller={controller} effective={effective}
                        path={[...prefix, 'planner_n']} label="Planner N"
                        title="How many paths Best of N plans; the shortest one is kept."
                        min={2} max={32} step={1} disabled={disabled} />
                    )}
                    <EffectiveNumberDraft controller={controller} effective={effective}
                      path={[...prefix, 'planner_max_nodes']} label="Planner node budget"
                      title="The most tree nodes one plan may sample before it gives up (RRT* stops here too)."
                      min={100} max={1000000} step={1} disabled={disabled} />
                    {effectiveField(effective, [...prefix, 'motion_timing']) !== null && (
                      <label className="deployment-focused-field"
                        title="How joint and pose moves are timed. Smooth times every move within the joint limits and then slows the whole move uniformly until the tool stays under its speed limit, giving gentle starts and stops. Fast keeps the tool near its speed limit with abrupt acceleration changes, so use it where cycle time matters and the arm and payload tolerate it. Cartesian paths follow Cartesian timing. The TCP speed limit holds either way.">
                        <span>Motion timing</span>
                        <select
                          aria-label="Motion timing"
                          value={effectiveValue(effective, [...prefix, 'motion_timing']) === 'fast' ? 'fast' : 'smooth'}
                          disabled={disabled}
                          onChange={(event) => {
                            void controller.mutate([...prefix, 'motion_timing'], 'set', event.target.value);
                          }}
                        >
                          <option value="smooth">Smooth (slower)</option>
                          <option value="fast">Fast (near the TCP speed limit)</option>
                        </select>
                        <EffectiveReset controller={controller} effective={effective}
                          path={[...prefix, 'motion_timing']} label="Motion timing" disabled={disabled} />
                      </label>
                    )}
                  </>
                )}
              </div>
              {pneumaticRows.filter((row) => runtime.configurationPath.every((part, index) => row.path[index] === part))
                .map((row) => <PneumaticIoDraftFields key={JSON.stringify([row.componentId, row.targetId])}
                  controller={controller} row={row} document={document} />)}
              {Array.isArray(positions) && (
                <fieldset className="deployment-initial-joints">
                  <legend>Initial joint state</legend>
                  {positions.map((position, index) => typeof position === 'number' && (
                    <NumberDraft
                      key={index}
                      label={`Joint ${index + 1}`}
                      value={position}
                      unit="rad"
                      disabled={disabled}
                      onCommit={(value) => controller.mutate(
                        [...prefix, 'initial_joint_positions_rad', index],
                        'set',
                        value,
                      )}
                    />
                  ))}
                </fieldset>
              )}
            </section>
          );
        })}
        <p className="field-help">Changes remain in the Deployment Draft until deliberately saved and applied while execution is Idle.</p>
      </div>
    </details>
  );
}

function RealArmFields({ controller, effective, prefix, block, disabled, set }: {
  controller: DeploymentWorkspaceController;
  effective: EffectiveValues | null;
  prefix: Array<string | number>;
  block: Record<string, JsonValue> | null;
  disabled: boolean;
  set: (field: string, value: JsonValue) => unknown;
}) {
  return (
    <div className="deployment-focused-form-grid">
      <label className="deployment-focused-field"
        title="Where a soft Stop's 0.1 s lead-in starts. Commanded position continues what the controller already commands. Measured position starts where the robot is measured; it trails the command, so the Stop can fall back to the hard stop.">
        <span>Stop lead-in start</span>
        <select
          aria-label="Stop lead-in start"
          value={(block?.stop_lead_in_anchor ?? effectiveValue(effective, [...prefix, 'stop_lead_in_anchor'])) === 'measured' ? 'measured' : 'commanded'}
          disabled={disabled}
          onChange={(event) => {
            void set('stop_lead_in_anchor', event.target.value);
          }}
        >
          <option value="commanded">Commanded position</option>
          <option value="measured">Measured position</option>
        </select>
        <EffectiveReset controller={controller} effective={effective}
          path={[...prefix, 'stop_lead_in_anchor']} label="Stop lead-in start" disabled={disabled} />
      </label>
      <label className="toggle-control"
        title="Selected: before a motion that needs another TCP, the robot's controller is sent that TCP offset, and the motion starts once the robot has settled. Unselected: the controller's TCP offset is kept at zero (the flange) and no TCP is ever sent; the payload is still sent. Save and Apply are required.">
        <input type="checkbox"
          aria-label="Send TCP offset to controller"
          checked={(block?.controller_tcp_offset_sync ?? effectiveValue(effective, [...prefix, 'controller_tcp_offset_sync'])) !== false}
          disabled={disabled}
          onChange={(event) => {
            void set('controller_tcp_offset_sync', event.target.checked);
          }} />
        Send TCP offset to controller
        <EffectiveReset controller={controller} effective={effective}
          path={[...prefix, 'controller_tcp_offset_sync']} label="Send TCP offset to controller"
          disabled={disabled} />
      </label>
    </div>
  );
}

function ComponentLaneSections({ controller, document, componentId, profiles, effective }: {
  controller: DeploymentWorkspaceController;
  document: Record<string, JsonValue>;
  componentId: string | null;
  profiles: Readonly<Record<string, ComponentProfileFacts>>;
  effective: EffectiveValues | null;
}) {
  if (!Array.isArray(document.components)) return null;
  const components = document.components.map(objectValue);
  const owners = new Map(components.flatMap((row) =>
    typeof row?.component_id === 'string' ? [[row.component_id, row] as const] : []));
  const ownedArms = new Map(components.flatMap((row) =>
    row?.role === 'arm' && typeof row.owner === 'string' ? [[row.owner, row] as const] : []));
  const disabled = !controller.mutationAvailable || controller.busy || controller.loading;
  return components.map((row, index) => {
    const id = row?.component_id;
    if (row === null || typeof id !== 'string' || ownedArms.has(id)
      || (componentId !== null && componentId !== id)) return null;
    const ownerId = typeof row.owner === 'string' ? row.owner : null;
    const owner = ownerId === null ? undefined : owners.get(ownerId);
    const active = owner?.lane ?? row.lane;
    const profile = typeof row.component_profile_id === 'string' ? profiles[row.component_profile_id] : undefined;
    const kind = componentKindOf(row, profile);
    const arm = row.role === 'arm' || (ownerId === null && objectValue(row.target_settings)?.arm !== undefined);
    const ownerlessIo = ownerId === null && kind === 'io_device' && !isIoProviderComponent(row);
    const offeredLanes = profile?.lanes;
    const blocks = objectValue(row.lanes);
    const sections = DEPLOYMENT_LANES.flatMap((lane) => {
      const block = objectValue(blocks?.[lane]);
      const offered = active === lane || offeredLanes?.includes(lane) === true;
      const realArm = lane === 'real' && arm && (offered || block !== null);
      const realAddress = lane === 'real' && (ownerlessIo || (ownerId === null && arm)) && (offered || block !== null);
      const positions = block?.initial_joint_positions_rad;
      const initialJoints = lane !== 'real' && arm && Array.isArray(positions) ? positions : null;
      if (!realArm && !realAddress && initialJoints === null) return [];
      const prefix = ['components', index, 'lanes', lane];
      const set = (field: string, value: JsonValue) => setLaneField(controller, index, blocks, lane, field, value);
      return [(
        <fieldset className="deployment-initial-joints" key={lane}>
          <legend>{LANE_LABELS[lane]}{lane === active ? ' (active in Draft)' : ''}</legend>
          {realArm && <RealArmFields controller={controller} effective={effective} prefix={prefix}
            block={block} disabled={disabled} set={set} />}
          {realAddress && <LaneAddressField controller={controller} componentId={id}
            index={index} blocks={blocks} disabled={disabled} />}
          {initialJoints !== null && (
            <div className="deployment-focused-form-grid">
              <strong>Initial joint positions</strong>
              {initialJoints.map((position, jointIndex) => typeof position === 'number' && (
                <NumberDraft key={jointIndex} label={`${LANE_LABELS[lane]} joint ${jointIndex + 1}`}
                  value={position} unit="rad" disabled={disabled}
                  onCommit={(value) => controller.mutate(
                    [...prefix, 'initial_joint_positions_rad', jointIndex], 'set', value,
                  )} />
              ))}
            </div>
          )}
        </fieldset>
      )];
    });
    return sections.length === 0 ? null : (
      <section className="dcard" key={id} aria-label={`${id} lane settings`}>
        <h4>{componentId === null ? `${id} lane settings` : 'Lane settings'}</h4>
        {sections}
      </section>
    );
  });
}

function ControlledStopSection({
  controller,
  targets,
}: {
  controller: DeploymentWorkspaceController;
  targets: ControlledStopTarget[];
}) {
  const [selectedId, setSelectedId] = useState('');
  const target = targets.find((row) => row.key === selectedId) ?? targets[0];
  return (
    <details className="dcard">
      <summary>Stop settings</summary>
      <div className="deployment-focused-body">
        {target ? <>
          <label className="deployment-focused-field">
            <span>Target</span>
            <select aria-label="Controlled Stop target" value={target.key}
              disabled={controller.busy} onChange={(event) => setSelectedId(event.target.value)}>
              {targets.map((row) => <option key={row.key} value={row.key}>{row.label}</option>)}
            </select>
          </label>
          <ControlledStopEditor key={target.key}
            controller={controller} target={target} />
        </> : <p className="muted">No editable Stop contract is declared.</p>}
      </div>
    </details>
  );
}

function ControlledStopEditor({ controller, target }: {
  controller: DeploymentWorkspaceController;
  target: ControlledStopTarget;
}) {
  // Each edit commits the full profile straight to the Deployment Draft, like
  // the other Deployment fields; number inputs keep only their uncommitted text.
  const draft = target.profile;
  const disabled = !controller.mutationAvailable || controller.busy
    || target.profile?.jerk_limits_enabled == null;
  const requiresMigration = target.profile?.jerk_limits_enabled == null;
  const commit = (profile: DeploymentControlledStopProfile) => (requiresMigration ? null
    : controller.updateControlledStop({
      controllable_component_id: target.componentId,
      command_target_id: target.targetId,
      profile,
    }));
  const updateLimit = (
    index: number,
    field: 'max_deceleration' | 'settle_velocity_threshold',
    value: number,
  ) => {
    if (draft === null) return null;
    const next = structuredClone(draft);
    next.per_resource_limits[index][field].value = value;
    return commit(next);
  };
  return (
    <>
        <div className="deployment-focused-form-grid deployment-stop-form">
          {draft && <>
          <label className="deployment-focused-field">
            <span>Stop mode</span>
            <select
              value={draft.stop_mode}
              disabled={disabled}
              onChange={(event) => { void commit({
                ...draft,
                stop_mode: event.target.value as DeploymentControlledStopProfile['stop_mode'],
                allow_natural_completion_on_short_path: event.target.value === 'soft_on_path',
                // Only modes below the new primary stay fallbacks.
                fallback_stop_modes: pruneFallbacks(event.target.value, draft.fallback_stop_modes ?? []),
              }); }}
            >
              <option value="soft_on_path">Soft on path</option>
              <option value="spring_back_hold">Spring-back on path</option>
              <option value="spring_back_fast">Spring-back fast</option>
            </select>
          </label>
          {draft.stop_mode === 'spring_back_fast' && (
            <p className="field-help">
              Sent at once, with no planning or checks: the robot brakes, overshoots and returns to the
              stop-trigger position within the Stop time. Speed, acceleration and collision of that move are
              not checked, so the robot&apos;s own safety controller may trip. Meant for searches and probes
              stopped by an interrupt.
            </p>
          )}
          <StopFallbackSequence primary={draft.stop_mode} value={draft.fallback_stop_modes ?? []}
            disabled={disabled}
            onChange={(fallbacks) => { void commit({ ...draft, fallback_stop_modes: fallbacks }); }} />
          <NumberDraft
            label={draft.stop_mode === 'soft_on_path' ? 'Deceleration time' : 'Brake + return time'}
            value={draft.deceleration_time_s}
            unit="s"
            min={0.001}
            max={2}
            disabled={disabled}
            onCommit={(value) => {
              // As `main`: an explicit maximum Stop time never stays below the
              // deceleration time.
              return commit({
                ...draft,
                deceleration_time_s: value,
                ...(draft.max_stop_time_s !== undefined && draft.max_stop_time_s < value
                  ? { max_stop_time_s: value } : {}),
              });
            }}
          />
          <label className="toggle-control" title="Unselected: this robot's controlled Stop must start braking within its deceleration time plus 0.5 s. Once started, it finishes like a normal motion: when the controller reports it stopped (or stopped outside its arrival tolerance), with at least 10 s before a missing report brings the hard stop. Selecting sets an explicit time to start braking for this profile (never below the deceleration time); Save and Apply are still required.">
            <input type="checkbox" checked={draft.max_stop_time_s !== undefined} disabled={disabled}
              onChange={(event) => {
                const next = { ...draft };
                if (event.target.checked) next.max_stop_time_s = draft.deceleration_time_s + 0.5;
                else delete next.max_stop_time_s;
                void commit(next);
              }} />
            Explicit maximum Stop time
          </label>
          {draft.max_stop_time_s === undefined
            ? <p className="field-help">{`Automatic: ${Number((draft.deceleration_time_s + 0.5).toFixed(3))} s (deceleration time + 0.5 s) to start braking; the Stop then finishes like a normal motion, when the controller reports it.`}</p>
            : <NumberDraft label="Max Stop time" value={draft.max_stop_time_s}
              title="This robot's controlled Stop must start braking within this time from the Stop request; it then finishes like a normal motion, on the controller's report. On overrun, or with no report within a normal motion's bound (at least 10 s), its hard stop follows: a brake that also finishes like a normal motion, or the controller cancel within the lane's stop-completion timeout."
              unit="s" min={0.001} max={9_007_199} disabled={disabled}
              onCommit={(value) => commit({
                ...draft, max_stop_time_s: Math.max(draft.deceleration_time_s, value),
              })} />}
          </>}
          {draft && <>
          <label className="toggle-control" title={draft.stop_mode !== 'soft_on_path'
            ? 'Off by default: brake and return to the stop-trigger position. Enabling permits a short remaining move to finish at its endpoint instead; that is not a precision return.'
            : 'On by default: a sufficiently short remaining move may finish at its endpoint, with rest confirmed within the Stop deadline.'}>
            <input
              type="checkbox"
              checked={draft.allow_natural_completion_on_short_path}
              disabled={disabled}
              onChange={(event) => { void commit({
                ...draft,
                allow_natural_completion_on_short_path: event.target.checked,
              }); }}
            />
            Allow natural completion on a short remaining path
          </label>
          <label className="deployment-focused-field" title="Constrains the controlled attempt only, not ordinary moves or hard containment. Missing per-joint values use the explicit ManyForge preset at preparation.">
            <span>Controlled Stop jerk</span>
            <select
              aria-label="Controlled Stop jerk limits"
              value={draft.jerk_limits_enabled === null ? '' : draft.jerk_limits_enabled ? 'on' : 'off'}
              disabled={disabled || requiresMigration}
              onChange={(event) => { void commit({ ...draft, jerk_limits_enabled: event.target.value === 'on' }); }}
            >
              <option value="" disabled>Review required: choose</option>
              <option value="off">Off</option>
              <option value="on">Enforce jerk limits</option>
            </select>
          </label>
          </>}
        </div>
        {requiresMigration && <p className="field-help">This older Stop contract needs explicit migration before editing. Runtime Stop remains unchanged.</p>}
        {draft && <div className="deployment-stop-limits">
          <div className="deployment-stop-limit heading">
            <span>Resource</span><span>Maximum deceleration</span><span>Settled below</span>
          </div>
          {draft.per_resource_limits.map((limit, index) => (
            <div className="deployment-stop-limit" key={limit.resource_id}>
              <strong title={limit.resource_id}>{limit.resource_id.split('.').at(-1)}</strong>
              <CommitNumberInput
                min={0.000001}
                value={limit.max_deceleration.value}
                disabled={disabled}
                ariaLabel={`${limit.resource_id} maximum deceleration`}
                onCommit={(value) => updateLimit(index, 'max_deceleration', value)}
              />
              <CommitNumberInput
                min={0}
                value={limit.settle_velocity_threshold.value}
                disabled={disabled}
                ariaLabel={`${limit.resource_id} settle velocity threshold`}
                onCommit={(value) => updateLimit(index, 'settle_velocity_threshold', value)}
              />
            </div>
          ))}
        </div>}
        {draft?.jerk_limits_enabled === true && (
          <details title="Empty uses the ManyForge acceleration/ramp preset. Explicit values are saved with this Deployment.">
            <summary>Joint jerk limits</summary>
            {draft.per_resource_limits.map((limit, index) => (
              <OptionalNumberDraft key={limit.resource_id}
                label={limit.resource_id.split('.').at(-1) ?? limit.resource_id}
                unit={limit.max_deceleration.coordinate_kind === 'angular_rad_s2' ? 'rad/s³' : 'm/s³'}
                ariaLabel={`${limit.resource_id} maximum jerk`}
                placeholder="ManyForge preset" value={limit.max_jerk?.value ?? null}
                disabled={disabled}
                onCommit={(value) => {
                  const next = structuredClone(draft);
                  if (value === null) delete next.per_resource_limits[index].max_jerk;
                  else next.per_resource_limits[index].max_jerk = {
                    coordinate_kind: limit.max_deceleration.coordinate_kind === 'angular_rad_s2' ? 'angular_rad_s3' : 'linear_m_s3',
                    value,
                  };
                  return commit(next);
                }}
              />
            ))}
          </details>
        )}
        <p className="field-help" title={`Preparation expands this target profile to ${target.derivedRows} current route row(s). Each robot's controlled Stop is bounded by its own maximum Stop time; on overrun or nominal failure its hard stop follows.`}>
          Save records these choices; Apply activates them.
        </p>
    </>
  );
}

/** Where one authored gripper row sits in the Draft. */
function gripperRowPath(
  runtimes: RuntimeConfiguration[],
  row: GripperTargetConfigurationDraft,
): Array<string | number> {
  return [
    ...gripperRowsAt(runtimes.find((runtime) => runtime.index === row.runtimeIndex)!).path,
    row.rowIndex,
  ];
}

/**
 * A position gripper's Stop finish tolerance override: a Stop that finds the
 * fingers this close to the commanded target lets the command finish instead
 * of cancelling it. Writes on Enter or blur; blank removes the override (the
 * component's default); Escape restores the Draft value.
 */
function StopFinishToleranceField({ controller, row, path, descriptor }: {
  controller: DeploymentWorkspaceController;
  row: GripperTargetConfigurationDraft;
  path: Array<string | number>;
  descriptor: ManualControlGripperDescriptor | null;
}) {
  const { scenarioResetKey, scopedResetKey } = useDraftInputResetSignal();
  const source = row.stopFinishTolerance === undefined ? '' : String(row.stopFinishTolerance);
  const [value, setValue] = useState(source);
  const [valueSource, setValueSource] = useState(source);
  const [error, setError] = useState<string | null>(null);
  const appliedReset = useRef<{
    scenarioKey: typeof scenarioResetKey;
    scopedKey: typeof scopedResetKey;
  } | null>(null);
  if (valueSource !== source) {
    setValueSource(source);
    setValue(source);
    setError(null);
  }
  useEffect(() => {
    if (appliedReset.current !== null
      && appliedReset.current.scenarioKey === scenarioResetKey
      && appliedReset.current.scopedKey === scopedResetKey) return;
    appliedReset.current = { scenarioKey: scenarioResetKey, scopedKey: scopedResetKey };
    setValue(source);
    setValueSource(source);
    setError(null);
  }, [scenarioResetKey, scopedResetKey, source]);
  if (row.actuationKind !== 'position_commanded') return null;
  const disabled = !controller.mutationAvailable || controller.busy;
  const commit = async () => {
    const text = value.trim();
    if (text === source) return;
    if (text === '') {
      setError(null);
      await controller.mutate([...path, 'stop_finish_tolerance'], 'remove');
      return;
    }
    const parsed = Number(text);
    if (!Number.isFinite(parsed) || parsed < 0) {
      setError('Stop finish tolerance must be a number of 0 or more.');
      return;
    }
    setError(null);
    await controller.mutate([...path, 'stop_finish_tolerance'], 'set', parsed);
  };
  return (
    <label className="deployment-focused-field">
      <span>Stop finish tolerance</span>
      <span className="deployment-number-with-unit">
        <input
          type="number"
          step="any"
          min={0}
          value={value}
          placeholder="Component default"
          disabled={disabled}
          aria-invalid={error !== null}
          onChange={(event) => { setValue(event.target.value); setError(null); }}
          onBlur={() => { void commit(); }}
          onKeyDown={(event) => {
            if (event.key === 'Enter') event.currentTarget.blur();
            if (event.key === 'Escape') { setValue(source); setError(null); }
          }}
        />
        <small>{descriptor?.unit ?? ''}</small>
      </span>
      <small className="field-help">A Stop this close to the target lets the command finish instead of cancelling it. Blank keeps the component default; 0 always cancels.</small>
      {error !== null && <span className="deployment-field-error inline-message severity-error" role="alert">{error}</span>}
    </label>
  );
}

/**
 * The row's opt-in grasp confirmation. Like the other fields here, it writes
 * itself into the Draft once complete: the select on change, the stall window
 * on Enter or blur; Escape restores the Draft value. An incomplete or invalid
 * setting shows its local validation and writes nothing. Each write is one
 * Draft edit of this field only, so it never carries unsaved gripper edits.
 * Off without a stall window removes the field (the default).
 */
function GraspConfirmationFields({ controller, row, path, descriptor }: {
  controller: DeploymentWorkspaceController;
  row: GripperTargetConfigurationDraft;
  path: Array<string | number>;
  descriptor: ManualControlGripperDescriptor | null;
}) {
  const { scenarioResetKey, scopedResetKey } = useDraftInputResetSignal();
  const position = row.actuationKind === 'position_commanded';
  const sourceKey = JSON.stringify(row.graspConfirmation ?? null);
  const [form, setForm] = useState<GraspConfirmationForm>(() => graspConfirmationForm(row.graspConfirmation));
  const [formSource, setFormSource] = useState(sourceKey);
  const [error, setError] = useState<string | null>(null);
  const appliedReset = useRef<{
    scenarioKey: typeof scenarioResetKey;
    scopedKey: typeof scopedResetKey;
  } | null>(null);
  if (formSource !== sourceKey) {
    // The Draft row changed (this write or another one): show it.
    setFormSource(sourceKey);
    setForm(graspConfirmationForm(row.graspConfirmation));
    setError(null);
  }
  useEffect(() => {
    if (appliedReset.current !== null
      && appliedReset.current.scenarioKey === scenarioResetKey
      && appliedReset.current.scopedKey === scopedResetKey) return;
    appliedReset.current = { scenarioKey: scenarioResetKey, scopedKey: scopedResetKey };
    setFormSource(sourceKey);
    setForm(graspConfirmationForm(row.graspConfirmation));
    setError(null);
  }, [scenarioResetKey, scopedResetKey, sourceKey, row.graspConfirmation]);
  const grasped = position ? null : workpieceGraspedSignal(row.pneumaticIo);
  const disabled = !controller.mutationAvailable || controller.busy;
  const range = descriptor !== null && descriptor.minPosition !== null && descriptor.maxPosition !== null
    ? ` (gripper range ${format(descriptor.minPosition)} to ${format(descriptor.maxPosition)} ${descriptor.unit})` : '';
  const commit = async (next: GraspConfirmationForm) => {
    const problem = graspConfirmationProblem(next, position);
    setError(problem);
    if (problem !== null) return;
    const value = graspConfirmationValue(next, position);
    if (JSON.stringify(value ?? null)
      === JSON.stringify(graspConfirmationValue(graspConfirmationForm(row.graspConfirmation), position) ?? null)) return;
    // A refusal shows once, in the yellow Deployment notice row.
    if (value === undefined) await controller.mutate([...path, 'grasp_confirmation'], 'remove');
    else await controller.mutate([...path, 'grasp_confirmation'], 'set', value);
  };
  return (
    <fieldset className="deployment-gripper-editor">
      <legend>{`Grasp confirmation · ${row.componentId} / ${row.targetId}`}</legend>
      <div className="deployment-focused-form-grid">
        <label className="deployment-focused-field">
          <span>Grasp confirmation</span>
          <select
            value={form.policy}
            disabled={disabled}
            onChange={(event) => {
              let next = { ...form, policy: event.target.value as GraspConfirmationForm['policy'] };
              // Off always writes: it keeps a complete, valid window and drops
              // an incomplete or invalid one.
              if (next.policy === 'not_required' && graspConfirmationProblem(next, position) !== null) {
                next = { ...next, minPosition: '', maxPosition: '' };
              }
              setForm(next);
              void commit(next);
            }}
          >
            <option value="not_required">Off</option>
            <option value="required">Required</option>
          </select>
        </label>
        {position && ([
          ['Stall window min', 'minPosition'],
          ['Stall window max', 'maxPosition'],
        ] as const).map(([label, field]) => (
          <label className="deployment-focused-field" key={field}>
            <span>{label}</span>
            <span className="deployment-number-with-unit">
              <input
                type="number"
                step="any"
                value={form[field]}
                disabled={disabled}
                aria-invalid={error !== null}
                onChange={(event) => { setForm({ ...form, [field]: event.target.value }); setError(null); }}
                onBlur={() => { void commit(form); }}
                onKeyDown={(event) => {
                  if (event.key === 'Enter') event.currentTarget.blur();
                  if (event.key === 'Escape') {
                    setForm(graspConfirmationForm(row.graspConfirmation));
                    setError(null);
                  }
                }}
              />
              <small>{descriptor?.unit ?? ''}</small>
            </span>
          </label>
        ))}
      </div>
      <p className="field-help">
        {position
          ? `Controlled gripper: a Close counts as a grasp when the fingers finish inside the stall window${range}. `
          : `Pneumatic gripper: the evidence is the Workpiece grasped input, ${grasped === null ? 'not mapped' : `${grasped.componentId} · ${grasped.signalName}`}. `}
        Required: a Program Close without this evidence fails its node.
      </p>
      {!position && form.policy === 'required' && grasped === null && (
        <p className="inline-message severity-warning" role="status">
          Required needs a mapped Workpiece grasped input on this pneumatic gripper. Map it in this gripper's pneumatic I/O under Execution host configuration; until then the Deployment refuses this setting.
        </p>
      )}
      {error !== null && <p className="deployment-field-error inline-message severity-error" role="alert">{error}</p>}
    </fieldset>
  );
}

function ValidatedTextDraftField({ label, value, disabled, validate, onCommit, type = 'text', min, max, step, unit }: {
  label: string;
  value: string | number;
  disabled: boolean;
  validate: (value: string) => string | null;
  onCommit: (value: string) => void;
  type?: 'text' | 'number';
  min?: number;
  max?: number;
  step?: number | 'any';
  unit?: string;
}) {
  const [error, setError] = useState<string | null>(null);
  const input = <DraftTextInput aria-label={label} type={type} min={min} max={max} step={step}
    value={value} disabled={disabled} validate={validate} onInvalidChange={setError} onCommit={onCommit} />;
  return <label className="deployment-focused-field">
    <span>{label}</span>
    {unit === undefined ? input : <span className="deployment-number-with-unit">{input}<small>{unit}</small></span>}
    {error !== null && <span className="deployment-field-error inline-message severity-error" role="alert">{error}</span>}
  </label>;
}

function GripperListDraftField({ label, value, disabled, validate, onCommit }: {
  label: string;
  value: readonly string[];
  disabled: boolean;
  validate: (value: string) => string | null;
  onCommit: (value: string) => void;
}) {
  const [error, setError] = useState<string | null>(null);
  return <label className="deployment-focused-field wide">
    <span>{label}</span>
    <DraftTextarea aria-label={label} value={value.join(', ')} disabled={disabled}
      validate={validate} onInvalidChange={setError} onCommit={onCommit} />
    {error !== null && <span className="deployment-field-error inline-message severity-error" role="alert">{error}</span>}
  </label>;
}

function GripperSection({
  controller,
  descriptors,
  runtimes,
  componentId,
}: {
  controller: DeploymentWorkspaceController;
  descriptors: ManualControlGripperDescriptor[];
  runtimes: RuntimeConfiguration[];
  /** One component's page; null for every component. */
  componentId: string | null;
}) {
  const authored = useMemo(() => gripperTargetConfigurations(runtimes), [runtimes]);
  const [selectedTarget, setSelectedTarget] = useState('');
  const descriptorKey = (descriptor: ManualControlGripperDescriptor) => JSON.stringify([
    descriptor.controllableComponentId, descriptor.commandTargetId,
  ]);
  const descriptor = descriptors.find((candidate) => descriptorKey(candidate) === selectedTarget)
    ?? descriptors.find((candidate) => authored.some((row) => (
      row.componentId === candidate.controllableComponentId
      && row.targetId === candidate.commandTargetId
    )))
    ?? descriptors[0]
    ?? null;
  const source = descriptor === null ? null : authored.find((row) => (
    row.componentId === descriptor.controllableComponentId
    && row.targetId === descriptor.commandTargetId
  )) ?? null;
  const [error, setError] = useState<string | null>(null);
  const path = source === null ? null : gripperRowPath(runtimes, source);
  const disabled = !controller.mutationAvailable || controller.busy;
  const listValue = (value: string) => Array.from(new Set(
    value.split(/[\n,]/).map((item) => item.trim()).filter(Boolean),
  ));
  const validate = (value: GripperTargetConfigurationDraft): string | null => {
    if (value.outputMode !== 'commanded' && value.outputMode !== 'none') {
      return 'Choose Send command or No output.';
    }
    if (value.outputMode === 'none' && value.actuationKind !== 'pneumatic') {
      return 'No output is available only for pneumatic grippers.';
    }
    if (
      value.description.trim() === ''
      || value.openStateRef === ''
      || value.closedStateRef === ''
      || !Number.isFinite(value.commandDurationS)
      || value.commandDurationS < 0
      || (value.actuationKind !== 'pneumatic' && value.commandDurationS === 0)
      || value.commandDurationS > 60
      || value.mountFrame === ''
      || value.attachFrame === ''
      || value.tcpFrame === ''
    ) return value.actuationKind === 'pneumatic'
      ? 'Complete every required field and use a motion time from 0 to 60 s.'
      : 'Complete every required field and use a motion time above 0 and at most 60 s.';
    if (
      descriptor !== null
      && (!descriptor.namedPresets.some((preset) => preset.name === value.openStateRef)
        || !descriptor.namedPresets.some((preset) => preset.name === value.closedStateRef))
    ) return 'Open and closed references must name discovered SRDF presets.';
    return null;
  };
  const commitField = async (
    field: keyof GripperTargetConfigurationDraft,
    value: string | number | string[],
    rowReplacement = false,
  ) => {
    if (source === null || path === null) return;
    const candidate = { ...source, [field]: value } as GripperTargetConfigurationDraft;
    const validation = validate(candidate);
    if (validation !== null) {
      setError(validation);
      return;
    }
    setError(null);
    // A refusal shows once, in the yellow Deployment notice row.
    if (rowReplacement) await controller.mutate(path, 'set', gripperConfigurationValue(candidate));
    else {
      const names: Partial<Record<keyof GripperTargetConfigurationDraft, string>> = {
        description: 'description', actuationKind: 'actuation_kind', outputMode: 'output_mode',
        openStateRef: 'open_state_ref', closedStateRef: 'closed_state_ref',
        commandDurationS: 'command_duration_s',
        mountFrame: 'mount_frame', attachFrame: 'attach_frame', tcpFrame: 'tcp_frame',
        auxiliaryFrames: 'auxiliary_frames',
      };
      const name = names[field];
      if (name !== undefined) await controller.mutate([...path, name], 'set', value);
    }
  };
  const textProblem = (field: 'description' | 'mountFrame' | 'attachFrame' | 'tcpFrame', value: string) => (
    source === null ? null : validate({ ...source, [field]: value })
  );
  const listProblem = (field: 'auxiliaryFrames', value: string) => (
    source === null ? null : validate({ ...source, [field]: listValue(value) })
  );
  const durationProblem = (value: string) => {
    if (source === null || value.trim() === '') return 'Enter a valid motion time.';
    const parsed = Number(value);
    return Number.isFinite(parsed) ? validate({ ...source, commandDurationS: parsed })
      : 'Enter a valid motion time.';
  };
  return (
    <details className="dcard">
      <summary>Current gripper configuration</summary>
      <div className="deployment-focused-body">
        {descriptor === null ? (
          <>
            <p className="muted">No current addressed gripper descriptor is available.</p>
            {authored.filter((row) => componentId === null || row.componentId === componentId).map((row) => (
              <Fragment key={JSON.stringify([row.componentId, row.targetId])}>
                <GraspConfirmationFields controller={controller}
                  row={row} path={gripperRowPath(runtimes, row)} descriptor={null} />
                <StopFinishToleranceField controller={controller}
                  row={row} path={gripperRowPath(runtimes, row)} descriptor={null} />
              </Fragment>
            ))}
          </>
        ) : (
          <>
            {descriptors.length > 1 && <label className="deployment-focused-field">
              <span>Target</span>
              <select aria-label="Gripper target" value={descriptorKey(descriptor)}
                disabled={controller.busy} onChange={(event) => setSelectedTarget(event.target.value)}>
                {descriptors.map((candidate) => (
                  <option key={descriptorKey(candidate)} value={descriptorKey(candidate)}>
                    {candidate.controllableComponentId} / {candidate.commandTargetId}
                  </option>
                ))}
              </select>
            </label>}
            <div className="deployment-resolved-grid">
              <span><small>Target</small><strong>{descriptor.controllableComponentId} / {descriptor.commandTargetId}</strong></span>
              <span><small>Group / command joint</small><strong>{descriptor.sourceGroupName ?? 'not declared'} / {descriptor.sourceCoordinateName}</strong></span>
              <span><small>Range</small><strong>{format(descriptor.minPosition)} to {format(descriptor.maxPosition)} {descriptor.unit}</strong></span>
              <span><small>Command / actuation</small><strong>{descriptor.commandKind.replaceAll('_', ' ')} / {descriptor.actuationKind?.replaceAll('_', ' ') ?? 'not configured'}</strong></span>
              <span><small>Output</small><strong>{descriptor.outputMode === 'commanded' ? 'Send command' : descriptor.outputMode === 'none' ? 'No output' : 'not configured'}</strong></span>
              <span><small>Transport</small><strong>{descriptor.transportKind.replaceAll('_', ' ')} · {descriptor.controlInterfaceContractId ?? 'no resolved interface'}</strong></span>
              <span><small>State authority</small><strong>{descriptor.stateAuthorityClass ?? 'unavailable'} · {descriptor.stateAuthorityId ?? descriptor.sourceKind.replaceAll('_', ' ')}</strong></span>
              <span><small>Completion policy</small><strong>{descriptor.completionPolicy.replaceAll('_', ' ')}</strong></span>
              <span><small>Grasp feedback policy</small><strong>{descriptor.graspConfirmationPolicy.replaceAll('_', ' ')}</strong></span>
              <span><small>Grasp confirmation (Applied)</small><strong>{descriptor.graspConfirmation === 'required' ? 'Required' : 'Off'}</strong></span>
              <span><small>Command capability / schema</small><strong>{descriptor.contracts.operationCapabilityId} · {shortIdentity(descriptor.contracts.commandSchema?.commandSchemaId)}</strong></span>
              <span><small>Presets</small><strong>{descriptor.namedPresets.map((preset) => preset.name).join(', ') || 'not declared'}</strong></span>
              <span><small>Mimic followers</small><strong>{descriptor.mimicFollowers.length}</strong></span>
              <span><small>Grip body links (component type)</small><strong>{descriptor.gripBodyLinks.join(', ') || 'not declared'}</strong></span>
            </div>
            {source === null ? (
              <p className="muted">This addressed gripper has no Deployment-owned configuration row to edit.</p>
            ) : (
              <fieldset className="deployment-gripper-editor" key={`${descriptorKey(descriptor)}-${source.runtimeIndex}-${source.rowIndex}`}>
                <legend>Deployment-owned tool inputs</legend>
                <div className="deployment-focused-form-grid">
                  <ValidatedTextDraftField label="Description" value={source.description} disabled={disabled}
                    validate={(value) => textProblem('description', value)}
                    onCommit={(value) => { void commitField('description', value.trim()); }} />
                  <label className="deployment-focused-field">
                    <span>Actuation kind</span>
                    <select
                      value={source.actuationKind}
                      disabled={disabled}
                      aria-invalid={error !== null}
                      onChange={(event) => { void commitField(
                        'actuationKind', event.target.value as GripperTargetConfigurationDraft['actuationKind'], true,
                      ); }}
                    >
                      <option value="position_commanded">Position commanded</option>
                      <option value="pneumatic">Pneumatic</option>
                    </select>
                  </label>
                  <label className="deployment-focused-field">
                    <span>Output</span>
                    <select
                      value={source.outputMode}
                      disabled={disabled}
                      aria-invalid={error !== null}
                      onChange={(event) => { void commitField(
                        'outputMode', event.target.value as GripperTargetConfigurationDraft['outputMode'],
                      ); }}
                    >
                      <option value="commanded">Send command</option>
                      {(source.actuationKind === 'pneumatic' || source.outputMode === 'none') && (
                        <option value="none" disabled={source.actuationKind !== 'pneumatic'}>No output</option>
                      )}
                    </select>
                  </label>
                  <label className="deployment-focused-field">
                    <span>Open state</span>
                    <select
                      value={source.openStateRef}
                      disabled={disabled}
                      aria-invalid={error !== null}
                      onChange={(event) => { void commitField('openStateRef', event.target.value); }}
                    >
                      {descriptor.namedPresets.map((preset) => (
                        <option key={preset.name} value={preset.name}>{preset.name}</option>
                      ))}
                    </select>
                  </label>
                  <label className="deployment-focused-field">
                    <span>Closed state</span>
                    <select
                      value={source.closedStateRef}
                      disabled={disabled}
                      aria-invalid={error !== null}
                      onChange={(event) => { void commitField('closedStateRef', event.target.value); }}
                    >
                      {descriptor.namedPresets.map((preset) => (
                        <option key={preset.name} value={preset.name}>{preset.name}</option>
                      ))}
                    </select>
                  </label>
                  <ValidatedTextDraftField label={source.actuationKind === 'pneumatic' ? 'Program dwell' : 'Motion time'}
                    type="number" min={source.actuationKind === 'pneumatic' ? 0 : 0.000001} max={60} step="any"
                    unit="s" value={source.commandDurationS} disabled={disabled} validate={durationProblem}
                    onCommit={(value) => { void commitField('commandDurationS', Number(value)); }} />
                  {([
                    ['Mount frame', 'mountFrame'],
                    ['Attach frame', 'attachFrame'],
                    ['TCP frame', 'tcpFrame'],
                  ] as const).map(([label, field]) => (
                    <ValidatedTextDraftField key={field} label={label} value={source[field]} disabled={disabled}
                      validate={(value) => textProblem(field, value)}
                      onCommit={(value) => { void commitField(field, value); }} />
                  ))}
                  <GripperListDraftField label="Auxiliary frames" value={source.auxiliaryFrames} disabled={disabled}
                    validate={(value) => listProblem('auxiliaryFrames', value)}
                    onCommit={(value) => { void commitField('auxiliaryFrames', listValue(value)); }} />
                </div>
                {error !== null && <p className="deployment-field-error inline-message severity-error" role="alert">{error}</p>}
              </fieldset>
            )}
            {source !== null && (
              <>
                <GraspConfirmationFields key={descriptorKey(descriptor)} controller={controller}
                  row={source} path={gripperRowPath(runtimes, source)} descriptor={descriptor} />
                <StopFinishToleranceField key={`stop-finish-${descriptorKey(descriptor)}`} controller={controller}
                  row={source} path={gripperRowPath(runtimes, source)} descriptor={descriptor} />
              </>
            )}
            <p className="field-help">The Deployment owns tool geometry, presets, motion time, grasp confirmation, and the Stop finish tolerance. Transport, state authority, completion, and the grasp feedback policy above are exact addressed-owner facts and remain read-only.</p>
          </>
        )}
      </div>
    </details>
  );
}

export function DeploymentFocusedEditor({
  controller,
  scope = 'all',
  sourceModel,
  componentProfiles = NO_COMPONENT_PROFILES,
  motionDescriptors,
  gripperDescriptors,
  programKeys = NO_PROGRAM_KEYS,
  stopChains = NO_STOP_CHAINS,
  executionGroupIds = null,
  programSceneIds = null,
  sceneResourceIds = [],
  systemSignalChoices = [],
  systemSignalsNeedApply = false,
  changedOutsideOutputs,
}: DeploymentFocusedEditorProps) {
  const document = controller.workspace?.draft.document ?? null;
  const componentId = typeof scope === 'object' ? scope.componentId : null;
  const geometricContactRobots = useMemo(
    () => geometricContactRobotOptions(motionDescriptors),
    [motionDescriptors],
  );
  const runtimes = useMemo(() => runtimeConfigurations(document).filter((runtime) => (
    componentId === null || runtimeHoldsComponent(runtime, componentId)
  )), [componentId, document]);
  // Model-free components (I/O devices, pose sources, AI models, the AI
  // assistant), sensors and the simulator have no robot model, motion,
  // gripper, frame or Stop inputs.
  const motionRuntimes = useMemo(
    () => runtimes.filter((runtime) => (
      !runtime.ioProvider && !runtime.poseSource && !runtime.aiModel && !runtime.sensor && !runtime.assistant
      && !runtime.simulator && !runtime.dataExchange)),
    [runtimes]);
  const sensorRuntimes = useMemo(() => runtimes.filter((runtime) => runtime.sensor), [runtimes]);
  const simulatorRuntimes = useMemo(() => runtimes.filter((runtime) => runtime.simulator), [runtimes]);
  const limits = useMemo(() => motionTargetLimits(motionRuntimes)
    .filter((limit) => componentId === null || limit.componentId === componentId), [componentId, motionRuntimes]);
  const controlledStop = useMemo(() => controlledStopTargets(document)
    .filter((target) => componentId === null || target.componentId === componentId), [componentId, document]);
  const ownMotionDescriptors = useMemo(() => motionDescriptors.filter((descriptor) => (
    componentId === null || descriptor.controllableComponentId === componentId
  )), [componentId, motionDescriptors]);
  // A Tool made from parameters has its gripper rows (its wiring) on its own
  // Tool editor (OD-357), not here.
  const ownGripperDescriptors = useMemo(() => {
    const generatedTools = generatedToolIds(document);
    return gripperDescriptors.filter((descriptor) => (
      (componentId === null || descriptor.controllableComponentId === componentId)
      && !generatedTools.has(descriptor.controllableComponentId)
    ));
  }, [componentId, document, gripperDescriptors]);
  const effective = useEffectiveValues(controller);
  const ioRuntimes = useMemo(() => runtimes.filter((runtime) => (
    !runtime.poseSource && !runtime.aiModel && !runtime.sensor && !runtime.assistant
    && !runtime.simulator && !runtime.dataExchange)).map((runtime) => ({
    index: runtime.index,
    runtimeUnitId: runtime.runtimeUnitId,
    configuration: runtime.configuration,
    configurationPath: runtime.configurationPath,
    intentComponent: runtime.intentTargetSettings !== null,
    ioProvider: runtime.ioProvider,
  })), [runtimes]);
  if (document === null) {
    return <div className="panel-state">Open a Deployment artifact to edit its Draft.</div>;
  }
  const intent = document.api_version === 'manyforge.deployment_intent.v4';
  const all = scope === 'all';
  const cell = scope === 'all' || scope === 'cell';
  // One component's page shows only the sections that have its rows.
  const shown = {
    model: all || (componentId !== null && (limits.length > 0 || ownMotionDescriptors.length > 0)),
    native: all || (componentId !== null && motionRuntimes.length > 0),
    stop: all || (componentId !== null && controlledStop.length > 0),
    gripper: all || (componentId !== null
      && (ownGripperDescriptors.length > 0 || gripperTargetConfigurations(motionRuntimes).length > 0)),
    ioSignals: all || (componentId !== null && ioRuntimes.some((runtime) => runtime.ioProvider
      || Array.isArray(ioSignalsConfiguration(runtime.configuration, runtime.configurationPath).configuration.io_signals))),
  };
  return (
    <section className="deployment-focused-editor" aria-labelledby="deployment-focused-title">
      <header className="scene-authoring-heading">
        <div>
          <p className="eyebrow">Focused compiler inputs</p>
          <h3 id="deployment-focused-title">{componentId !== null ? `${componentId} settings`
            : scope === 'cell' ? 'Cell settings' : 'Robot and runtime configuration'}</h3>
        </div>
      </header>
      {shown.model && <ModelAndTargetSection
        controller={controller}
        sourceModel={sourceModel}
        motionDescriptors={ownMotionDescriptors}
        limits={limits}
        runtimes={motionRuntimes}
      />}
      {shown.native && <ExecutionHostSection controller={controller} runtimes={motionRuntimes} document={document}
        effective={effective} />}
      {shown.stop && <ControlledStopSection controller={controller} targets={controlledStop} />}
      {shown.gripper && <GripperSection controller={controller} descriptors={ownGripperDescriptors} runtimes={motionRuntimes}
        componentId={componentId} />}
      {intent && scope !== 'cell' && (
        <IoDeviceSection controller={controller} document={document} componentId={componentId}
          geometricContactRobots={geometricContactRobots} sceneResourceIds={sceneResourceIds} />
      )}
      {shown.ioSignals && <IoSignalConfigurationSection controller={controller} runtimes={ioRuntimes}
        geometricContactRobots={geometricContactRobots} sceneResourceIds={sceneResourceIds} />}
      <PoseSourceComponentSection controller={controller} effective={effective} programSceneIds={programSceneIds}
        scope={scope} />
      <AiModelComponentSection controller={controller} effective={effective} scope={scope} />
      <DataExchangeComponentSection controller={controller} scope={scope} />
      <AssistantComponentSection controller={controller} effective={effective} scope={scope} />
      {simulatorRuntimes.length > 0 && scope !== 'cell' && <SimulatorSection runtimes={simulatorRuntimes} />}
      {sensorRuntimes.length > 0 && scope !== 'cell' && (
        <SensorSection controller={controller} runtimes={sensorRuntimes} effective={effective} />
      )}
      <ComponentStreamsSection controller={controller} scope={scope} />
      {intent && scope !== 'cell' && <ComponentLaneSections controller={controller} document={document}
        componentId={componentId} profiles={componentProfiles} effective={effective} />}
      {intent && cell && (
        <CollisionRulesSection controller={controller} document={document} sourceModel={sourceModel}
          componentProfiles={componentProfiles} />
      )}
      {intent && cell && (
        <MotionTakeoverSection controller={controller} document={document} effective={effective} />
      )}
      {intent && cell && (
        <GlobalInterruptRulesSection controller={controller} document={document} programKeys={programKeys}
          stopChains={stopChains} executionGroupIds={executionGroupIds}
          systemSignalChoices={systemSignalChoices} systemSignalsNeedApply={systemSignalsNeedApply}
          changedOutsideOutputs={changedOutsideOutputs} effective={effective} />
      )}
    </section>
  );
}

/**
 * The cell's collision rules (top-level `collision_rules`): the first rule's
 * clearance of every robot from the Scene objects, then one row per rule.
 * Collision bodies are offered from the component catalog (the Draft's
 * components) and the applied source model; a component neither describes
 * takes a typed body id. Links and model groups are offered from the applied
 * source model; a component it does not list takes a typed name.
 */
function CollisionRulesSection({ controller, document, sourceModel, componentProfiles }: {
  controller: DeploymentWorkspaceController;
  document: Record<string, JsonValue>;
  sourceModel: StructuralResourceState<SourceModelProjection>;
  componentProfiles: Readonly<Record<string, ComponentProfileFacts>>;
}) {
  // A refusal of a written list shows once, in the yellow Deployment notice row.
  const disabled = !controller.mutationAvailable || controller.busy;
  const choices = useMemo<CollisionRuleChoices>(() => {
    const componentIds = (Array.isArray(document.components) ? document.components : []).flatMap((value) => {
      const id = objectValue(value)?.component_id;
      return typeof id === 'string' ? [id] : [];
    }).sort();
    const bodies = draftCollisionBodies(document, componentProfiles);
    const seen = new Set(bodies.map((body) => JSON.stringify([body.component_id, body.collision_body_id])));
    for (const target of sourceModel.status === 'ready' ? sourceModel.data.targets : []) {
      for (const body of target.collision_bodies) {
        const key = JSON.stringify([target.component_id, body.collision_body_role_id]);
        if (seen.has(key)) continue;
        seen.add(key);
        bodies.push({ component_id: target.component_id, collision_body_id: body.collision_body_role_id });
      }
    }
    return {
      componentIds,
      bodies,
      ...sourceModelCollisionChoices(sourceModel.status === 'ready' ? sourceModel.data : null),
    };
  }, [componentProfiles, document, sourceModel]);
  return (
    <details className="dcard" open>
      <summary>Collision rules</summary>
      <div className="deployment-focused-body">
        <CollisionRulesTable value={document.collision_rules} scope="deployment" choices={choices}
          disabled={disabled}
          onCommit={(rows) => { void controller.mutate(['collision_rules'], 'set', rows); }} />
        <p className="field-help">Outside these rules: pairs the models never check (disabled pairs of a robot model, collision exclusions of an attachment), pairs of fixed Scene objects, and a carried object against the touch bodies of its attach node. A motion node&apos;s own rules replace these values for its pairs.</p>
      </div>
    </details>
  );
}

const TAKEOVER_TOTAL_KEY = 'motion_takeover_preparation_budget_s';
const TAKEOVER_PLANNING_KEY = 'motion_takeover_planning_budget_s';

/**
 * Moving takeover timing in `policies`: the total preparation time (the
 * handoff horizon; absent = no takeover) and an optional planning budget
 * strictly below it (absent = derived, 80% of the total). The difference is
 * left for validation, the join and controller delivery.
 */
function MotionTakeoverSection({ controller, document, effective }: {
  controller: DeploymentWorkspaceController;
  document: Record<string, JsonValue>;
  /** `GET /api/deployment/effective`: the planning budget's derived default. */
  effective: EffectiveValues | null;
}) {
  const policies = objectValue(document.policies);
  const total = numberValue(policies?.[TAKEOVER_TOTAL_KEY]);
  const planning = numberValue(policies?.[TAKEOVER_PLANNING_KEY]);
  const reported = effectiveValue(effective, ['policies', TAKEOVER_PLANNING_KEY]);
  const effectivePlanning = planning ?? (total !== null && typeof reported === 'number' ? reported : null);
  const [error, setError] = useState<string | null>(null);
  const disabled = !controller.mutationAvailable || controller.busy;
  const commit = async (key: string, value: number | null) => {
    const nextTotal = key === TAKEOVER_TOTAL_KEY ? value : total;
    const nextPlanning = key === TAKEOVER_PLANNING_KEY ? value : planning;
    if (nextPlanning !== null && nextTotal === null) {
      setError('Clear the planning budget before turning takeover off.');
      return null;
    }
    if (nextPlanning !== null && nextTotal !== null && nextPlanning >= nextTotal) {
      setError('The planning budget must be below the total preparation time.');
      return null;
    }
    const result = value === null
      ? await controller.mutate(['policies', key], 'remove')
      : policies === null
        ? await controller.mutate(['policies'], 'set', { [key]: value })
        : await controller.mutate(['policies', key], 'set', value);
    // A refusal shows once, in the yellow Deployment notice row.
    setError(null);
    return result;
  };
  return (
    <details className="dcard" open={total !== null}>
      <summary>Motion takeover timing</summary>
      <div className="deployment-focused-body">
        <p className="field-help">A moving takeover replaces the running motion with a newly accepted one without stopping first; if preparation does not finish in time, the takeover fallback applies. Both times count from the start of takeover preparation. The planning budget caps planning of the new motion (left empty, it is 80% of the total); the time left after it stays available for checking the result, joining it to the running motion and sending it to the controller, but does not guarantee delivery in time.</p>
        <OptionalNumberDraft label="Total preparation time (handoff horizon)" value={total} unit="s"
          placeholder="takeover off" ariaLabel="Takeover total preparation time" disabled={disabled}
          onCommit={(value) => commit(TAKEOVER_TOTAL_KEY, value)} />
        <OptionalNumberDraft label="Planning budget" value={planning} unit="s"
          placeholder={total === null ? 'takeover off' : effectivePlanning === null ? 'default' : `default ${format(effectivePlanning)}`}
          ariaLabel="Takeover planning budget" disabled={disabled || total === null}
          onCommit={(value) => commit(TAKEOVER_PLANNING_KEY, value)} />
        {total === null && <p className="muted">Takeover is off: a motion requested while another one runs is refused as busy.</p>}
        {total !== null && effectivePlanning !== null && (
          <p className="muted">
            {planning === null ? `Default planning budget: ${format(effectivePlanning)} s (80% of the total). ` : ''}
            Reserved after planning: {format(total - effectivePlanning)} s.
          </p>
        )}
        {error && <p className="deployment-field-error inline-message severity-error">{error}</p>}
      </div>
    </details>
  );
}

interface IoDeviceRow {
  index: number;
  componentId: string;
  runtimeConfiguration: Record<string, JsonValue> | null;
}

/**
 * Model-free I/O device components (io_device_v0 / runtime_kind io_provider):
 * add one (a single `components` append), edit its lifecycle command time
 * limit, or remove it. Its signals are edited in the I/O signals section. An
 * I/O device is not drawn in the 3D scene. With `componentId`, only that
 * device (its Components page; the add form is under Add component there).
 */
function IoDeviceSection({ controller, document, geometricContactRobots, sceneResourceIds = [], componentId = null }: {
  controller: DeploymentWorkspaceController;
  document: Record<string, JsonValue>;
  geometricContactRobots: readonly GeometricContactRobotOption[];
  sceneResourceIds?: readonly string[];
  componentId?: string | null;
}) {
  const components = Array.isArray(document.components) ? document.components : [];
  const devices: IoDeviceRow[] = components.flatMap((value, index) => {
    const component = objectValue(value);
    const id = component?.component_id;
    return isIoProviderComponent(value) && typeof id === 'string' && (componentId === null || id === componentId) ? [{
      index,
      componentId: id,
      runtimeConfiguration: objectValue(objectValue(component?.configuration)?.runtime_configuration),
    }] : [];
  });
  const [adding, setAdding] = useState(false);
  const disabled = !controller.mutationAvailable || controller.busy;
  if (componentId !== null && devices.length === 0) return null;
  return (
    <details className="dcard" open={devices.length > 0 || adding}>
      <summary>I/O devices</summary>
      <div className="deployment-focused-body">
        {devices.length === 0 && !adding && <p className="muted">No I/O device is declared.</p>}
        {devices.map((device) => (
          <IoDeviceEditor key={device.componentId} controller={controller} device={device} disabled={disabled} />
        ))}
        {componentId === null && (adding ? (
          <AddIoDeviceForm controller={controller} document={document}
            geometricContactRobots={geometricContactRobots} sceneResourceIds={sceneResourceIds} onDone={() => setAdding(false)} />
        ) : (
          <div className="button-row">
            <button type="button" disabled={disabled} onClick={() => setAdding(true)}>Add I/O device</button>
          </div>
        ))}
        <p className="field-help">An I/O device is a model-free component whose connection to its I/O (subscription or service client) is its own control domain: own Enable/Disable, time limit and re-sync recovery. Sources: Mock, generic ROS Bool / SetBool and ros2_control GPIO. A robot controller's own I/O banks are not declared here: they are its I/O members. It has no model, pose, frames or Stop settings and is not drawn in the 3D scene.</p>
      </div>
    </details>
  );
}

/** A new I/O device with its first signal: one `components` append. */
export function AddIoDeviceForm({ controller, document, geometricContactRobots, sceneResourceIds = [], onDone }: {
  controller: DeploymentWorkspaceController;
  document: Record<string, JsonValue>;
  geometricContactRobots: readonly GeometricContactRobotOption[];
  sceneResourceIds?: readonly string[];
  onDone: () => void;
}) {
  const componentIds = (Array.isArray(document.components) ? document.components : []).flatMap((value) => {
    const id = objectValue(value)?.component_id;
    return typeof id === 'string' ? [id] : [];
  });
  const [draft, setDraft] = useState<IoDeviceDraft>(() => newIoDeviceDraft(componentIds));
  // Local validation (red) or a neutral pointer to the owner's refusal in the notices.
  const [error, setError] = useState<{ message: string; refused: boolean } | null>(null);
  const disabled = !controller.mutationAvailable || controller.busy;
  const update = (next: IoDeviceDraft) => {
    setDraft(next);
    setError(null);
  };
  const create = async () => {
    const problem = validateIoDeviceDraft(draft, componentIds);
    if (problem !== null) {
      setError({ message: problem, refused: false });
      return;
    }
    const result = await controller.mutate(['components'], 'append', ioDeviceComponentValue(draft));
    if (result === null) {
      setError({ message: 'The Deployment owner did not add this I/O device; its reason is shown in the notices.', refused: true });
    }
    else onDone();
  };
  const signal = draft.signal;
  return (
    <fieldset className="deployment-gripper-editor">
      <legend>New I/O device</legend>
      <div className="deployment-focused-form-grid">
        <label className="deployment-focused-field">
          <span>Component id</span>
          <input aria-label="I/O device component id" value={draft.componentId} disabled={disabled}
            onChange={(event) => update({
              ...draft,
              componentId: event.target.value,
              signal: { ...draft.signal, draft: { ...draft.signal.draft, componentId: event.target.value } } as IoDeviceDraft['signal'],
            })} />
        </label>
        <label className="deployment-focused-field">
          <span>Lifecycle command time limit</span>
          <span className="deployment-number-with-unit">
            <input aria-label="I/O device lifecycle command time limit" inputMode="decimal"
              value={draft.lifecycleTimeoutS} disabled={disabled}
              title={LIFECYCLE_TIMEOUT_HELP}
              onChange={(event) => update({ ...draft, lifecycleTimeoutS: event.target.value })} />
            <small>s</small>
          </span>
        </label>
      </div>
      <p className="field-help">First signal (an I/O device needs at least one). Leave Resource role blank to use the signal name, and Source blank to use {draft.componentId}_source.</p>
      {signal.kind === 'input' ? (
        <IoSignalInputFields index={0} draft={signal.draft} disabled={disabled} ioProvider addDevice
          geometricContactRobots={geometricContactRobots} sceneResourceIds={sceneResourceIds}
          onChange={(patch: Partial<IoSignalInputDraft>) => update({ ...draft, signal: { kind: 'input', draft: { ...signal.draft, ...patch } } })}
          onDirection={(direction) => update({ ...draft, signal: withIoDirection(signal, direction) as IoDeviceDraft['signal'] })} />
      ) : (
        <IoSignalOutputFields index={0} draft={signal.draft} disabled={disabled} ioProvider addDevice
          onChange={(patch: Partial<IoSignalOutputDraft>) => update({ ...draft, signal: { kind: 'output', draft: { ...signal.draft, ...patch } } })}
          onDirection={(direction) => update({ ...draft, signal: withIoDirection(signal, direction) as IoDeviceDraft['signal'] })} />
      )}
      {error !== null && (error.refused
        ? <p className="inline-message severity-info" role="status">{error.message}</p>
        : <p className="deployment-field-error inline-message severity-error" role="alert">{error.message}</p>)}
      <div className="button-row">
        <button type="button" className="primary-action" disabled={disabled}
          onClick={() => { void create(); }}>Create I/O device</button>
        <button type="button" disabled={controller.busy} onClick={onDone}>Cancel</button>
      </div>
    </fieldset>
  );
}

function IoDeviceEditor({ controller, device, disabled }: {
  controller: DeploymentWorkspaceController;
  device: IoDeviceRow;
  disabled: boolean;
}) {
  const current = ioProviderDeviceTimeout(device.runtimeConfiguration, device.componentId);
  const rosOutputs = ioDeviceHasAcknowledgedOutput(device.runtimeConfiguration);
  const gpioOutputs = ioDeviceHasGpioOutput(device.runtimeConfiguration);
  const shownAck = current.outputServiceLostAfterS ?? IO_DEVICE_DEFAULT_OUTPUT_SERVICE_LOST_AFTER_S;
  const [text, setText] = useState(String(current.timeoutS));
  const [ackText, setAckText] = useState(String(shownAck));
  const [error, setError] = useState<string | null>(null);
  useEffect(() => {
    setText(String(current.timeoutS));
    setError(null);
  }, [current.timeoutS]);
  useEffect(() => {
    setAckText(String(shownAck));
    setError(null);
  }, [shownAck]);
  // Writes the device's one row; the output service lost-after time is kept
  // only while the device has ROS SetBool outputs.
  const commitRow = async (timeoutS: number, ackS: number | null) => {
    setError(null);
    // A refusal shows once, in the yellow Deployment notice row.
    await controller.mutate(
      ['components', device.index, 'configuration', 'runtime_configuration', 'io_provider_devices'],
      'set',
      [ioProviderDeviceValue(device.componentId, timeoutS, rosOutputs && ackS !== null ? ackS : undefined)],
    );
  };
  const commit = async () => {
    const problem = lifecycleTimeoutProblem(text);
    if (problem !== null) {
      setError(problem);
      return;
    }
    const value = Number(text.trim());
    if (current.exact && current.authored && value === current.timeoutS) return;
    await commitRow(value, current.outputServiceLostAfterS);
  };
  const commitAck = async () => {
    const problem = outputServiceLostAfterProblem(ackText);
    if (problem !== null) {
      setError(problem);
      return;
    }
    const value = Number(ackText.trim());
    if (current.exact && current.outputServiceLostAfterS === value) return;
    if (current.outputServiceLostAfterS === null && value === IO_DEVICE_DEFAULT_OUTPUT_SERVICE_LOST_AFTER_S) return;
    await commitRow(current.timeoutS, value);
  };
  return (
    <section className="deployment-runtime-unit">
      <header><strong>{device.componentId}</strong><small>I/O device</small></header>
      {device.runtimeConfiguration === null ? (
        <p className="muted">This I/O device has no runtime configuration; its time limit cannot be edited here.</p>
      ) : (
        <div className="deployment-focused-form-grid">
          <label className={`deployment-focused-field${error !== null ? ' invalid' : ''}`}>
            <span>Lifecycle command time limit</span>
            <span className="deployment-number-with-unit">
              <input aria-label={`${device.componentId} lifecycle command time limit`} inputMode="decimal"
                value={text} disabled={disabled} title={LIFECYCLE_TIMEOUT_HELP}
                onChange={(event) => { setText(event.target.value); setError(null); }}
                onBlur={() => { void commit(); }}
                onKeyDown={(event) => { if (event.key === 'Enter') event.currentTarget.blur(); }} />
              <small>s</small>
            </span>
          </label>
          {rosOutputs && (
            <label className="deployment-focused-field">
              <span>Output service lost after</span>
              <span className="deployment-number-with-unit">
                <input aria-label={`${device.componentId} output service lost after`} inputMode="decimal"
                  value={ackText} disabled={disabled}
                  title="How long a sent ROS SetBool output write may stay unanswered before its service counts as lost. The write then ends unknown and the output stays blocked until the device is re-synced."
                  onChange={(event) => { setAckText(event.target.value); setError(null); }}
                  onBlur={() => { void commitAck(); }}
                  onKeyDown={(event) => { if (event.key === 'Enter') event.currentTarget.blur(); }} />
                <small>s</small>
              </span>
            </label>
          )}
        </div>
      )}
      {!current.authored && device.runtimeConfiguration !== null && (
        <p className="field-help">Not authored: the default {current.timeoutS} s applies.</p>
      )}
      {rosOutputs && current.outputServiceLostAfterS === null && device.runtimeConfiguration !== null && (
        <p className="field-help">Output service: lost after the default {IO_DEVICE_DEFAULT_OUTPUT_SERVICE_LOST_AFTER_S} s without an answer; Mock outputs are immediate.</p>
      )}
      {gpioOutputs && device.runtimeConfiguration !== null && (
        <p className="field-help">ros2_control GPIO outputs are submitted only: the gpio command controller gives no acknowledgement, so they have no output service time.</p>
      )}
      {error !== null && <p className="deployment-field-error inline-message severity-error" role="alert">{error}</p>}
      <div className="button-row">
        <button type="button" disabled={disabled}
          onClick={() => { void controller.mutate(['components', device.index], 'remove'); }}>Remove I/O device</button>
      </div>
    </section>
  );
}

const ON_TRIP_HELP = 'Stop: a trip issues the same Stop as the operator\'s Stop on the rule\'s scope; then, while the condition holds, Execute, Resume and manual motion in the scope are held and show the rule as the reason. They are available again by themselves when it clears. Notify: a trip only updates the rule state for the Program to read; motion is not affected. Any active rule that can\'t watch its signals holds its scope until it can watch again. A rule trip is never a fault and never latches the cell.';
const AFTER_STOP_HELP = 'Stop only. Hold (default): the run is held where it was stopped; the operator Resumes once the rule clears. Fail the stopped node: it fails with interrupt_fault and the tree handles it (Fallback, Retry); the run keeps going, and while the condition holds a new motion in the scope fails at once.';
// Short option labels; the selected option's full meaning shows under its field.
const ON_TRIP_OPTIONS = {
  stop: { label: 'Stop and hold', hint: 'Stop, then hold the scope while the condition holds.' },
  notify: { label: 'Notify only', hint: 'Notify: the Program reads the state; no Stop.' },
} as const;
const AFTER_STOP_OPTIONS = {
  hold: { label: 'Hold the run', hint: 'Hold: Resume from where it stopped.' },
  fail_node: { label: 'Fail the node', hint: 'Fail the stopped node; the run continues.' },
} as const;
const ACTIVE_AT_START_HELP = 'Where the rule starts at every run and at Load. An inactive rule doesn\'t watch, trip, stop or hold; the Program node "Set rule active" changes it during a run.';

/**
 * Global (Deployment) interrupt rules, `policies.interrupt_rules`:
 * each with its condition, scope, priority, on-trip reaction (stop or
 * notify), what happens after the Stop, its Stop entry stage and whether it
 * is active at start. A rule publishes the read-only key
 * `interrupt_state.<rule_id>`. The whole list is committed per change.
 */
export function GlobalInterruptRulesSection({
  controller, document, programKeys, stopChains = NO_STOP_CHAINS, executionGroupIds = null,
  systemSignalChoices = [], systemSignalsNeedApply = false, changedOutsideOutputs, effective = null,
}: {
  controller: DeploymentWorkspaceController;
  document: Record<string, JsonValue>;
  /** `GET /api/deployment/effective`: `after_stop` and `active_at_start` defaults. */
  effective?: EffectiveValues | null;
  /** Null when there is no Program: its user-key operands then wait for one. */
  programKeys: readonly BlackboardKeyDeclaration[] | null;
  /** A global rule's entry stage must be qualified by every published robot chain. */
  stopChains?: readonly TargetStopChain[];
  /** The Applied Program's execution group ids; null when no Program is applied. */
  executionGroupIds?: readonly string[] | null;
  systemSignalChoices?: readonly CarriedObjectLostSignalChoice[];
  systemSignalsNeedApply?: boolean;
  /** Outputs holding a core-held `changed outside` signal (pushed I/O samples). */
  changedOutsideOutputs?: ReadonlySet<string>;
}) {
  const rows = globalRulesOf(document);
  const stopStages = useMemo(() => commonStopStages(stopChains), [stopChains]);
  const stopDefaultAccepted = useMemo(() => commonDefaultStopEntryAccepted(stopChains), [stopChains]);
  // Operands of a new rule; each rule's own list adds the keys it reads that no Program declares.
  const choices = useMemo(
    () => globalRuleChoices(document, programKeys, undefined, systemSignalChoices, changedOutsideOutputs),
    [changedOutsideOutputs, document, programKeys, systemSignalChoices],
  );
  const [error, setError] = useState<string | null>(null);
  const section = useRef<HTMLDetailsElement>(null);
  // An "Open global rules" link opens and shows this section.
  useEffect(() => {
    const reveal = () => {
      if (!takeOpenGlobalRulesRequest() || section.current === null) return;
      section.current.open = true;
      section.current.scrollIntoView?.({ block: 'start' });
    };
    reveal();
    return onOpenGlobalRulesRequest(reveal);
  }, []);
  const disabled = !controller.mutationAvailable || controller.busy;
  if (rows === null) {
    return (
      <details className="dcard">
        <summary>Global interrupt rules</summary>
        <p className="deployment-field-error inline-message severity-error">policies.interrupt_rules is not a list; it is kept unchanged and cannot be edited here.</p>
      </details>
    );
  }
  const ids = rows.map((row) => objectValue(row)?.rule_id);
  const commit = async (next: JsonValue[], index: number | null) => {
    if (index !== null) {
      const others = next.flatMap((row, at) => {
        const id = objectValue(row)?.rule_id;
        return at !== index && typeof id === 'string' ? [id] : [];
      });
      const problem = globalRuleProblem(next[index], others,
        globalRuleChoices(document, programKeys, objectValue(next[index])?.condition, systemSignalChoices,
          changedOutsideOutputs));
      if (problem !== null) {
        setError(problem);
        return;
      }
    }
    setError(null);
    // A refusal shows once, in the yellow Deployment notice row.
    if (next.length === 0) await controller.mutate(['policies', 'interrupt_rules'], 'remove');
    else await controller.mutate(['policies', 'interrupt_rules'], 'set', next);
  };
  const update = (index: number, patch: Record<string, JsonValue | undefined>) => {
    const current = objectValue(rows[index]) ?? {};
    const merged: Record<string, JsonValue> = { ...current };
    for (const [key, value] of Object.entries(patch)) {
      if (value === undefined) delete merged[key];
      else merged[key] = value;
    }
    // on_trip is required; a row without it is shown as stop.
    if (merged.on_trip === undefined) merged.on_trip = 'stop';
    void commit(rows.map((row, at) => (at === index ? merged : row)), index);
  };
  return (
    <details ref={section} className="dcard" open={rows.length > 0}>
      <summary>Global interrupt rules</summary>
      <div className="deployment-focused-body">
        <p className="field-help">A global rule publishes the read-only key <code>interrupt_state.&lt;rule id&gt;</code> (inactive, clear or tripped); Program nodes read a rule only through that key. Stop stops motion in its scope and holds it while the condition holds; Notify only updates the key. An active rule that can't watch its signals shows "can't watch" with the reason and holds its scope until it can watch again. A signal that is published only on change cannot be detected as stale.</p>
        {systemSignalsNeedApply && (
          <p className="field-help">Qualified Draft system signals are unavailable.</p>
        )}
        {rows.length === 0 && <p className="muted">No global interrupt rule is declared.</p>}
        {rows.map((row, index) => {
          const rule = objectValue(row) ?? {};
          const scopeKind = globalRuleScopeKind(rule.scope);
          const groups = globalRuleScopeGroups(rule.scope);
          // Applied groups first, then any stored id the Applied Program lacks (Apply refuses it).
          const groupChoices = [...new Set([...(executionGroupIds ?? []), ...groups])].sort();
          const groupsAvailable = executionGroupIds !== null && executionGroupIds.length > 0;
          const ruleId = typeof rule.rule_id === 'string' ? rule.rule_id : `rule ${index + 1}`;
          const ruleChoices = globalRuleChoices(document, programKeys, rule.condition, systemSignalChoices,
            changedOutsideOutputs);
          const keyNotes = globalRuleKeyNotes(rule.condition, programKeys);
          const stops = rule.on_trip !== 'notify';
          const afterStop = String(effectiveValue(effective, ['policies', 'interrupt_rules', index, 'after_stop'])
            ?? rule.after_stop ?? '');
          const notifyHasDisallowedFields = !stops && (
            rule.after_stop !== undefined || rule.stop_entry_stage_id !== undefined
          );
          const notifyProblem = notifyHasDisallowedFields
            ? globalRuleProblem(
              row,
              ids.flatMap((id, at) => at !== index && typeof id === 'string' ? [id] : []),
              ruleChoices,
            )
            : null;
          return (
            <fieldset className="deployment-gripper-editor" key={`${index}:${ruleId}`} aria-label={`Global rule ${ruleId}`}>
              <legend>{ruleId}</legend>
              <div className="deployment-focused-form-grid">
                <label className="deployment-focused-field">
                  <span>Rule id</span>
                  <DraftTextInput aria-label={`${ruleId} rule id`} value={typeof rule.rule_id === 'string' ? rule.rule_id : ''}
                    disabled={disabled}
                    validate={(text) => (/^[a-z][a-z0-9_.-]*$/.test(text.trim()) ? null : 'Use a portable lower-case id.')}
                    onCommit={(text) => update(index, { rule_id: text.trim() })} />
                </label>
                <label className="deployment-focused-field">
                  <span>Priority (0–100)</span>
                  <DraftTextInput aria-label={`${ruleId} priority`} inputMode="numeric"
                    value={typeof rule.priority === 'number' ? rule.priority : 0} disabled={disabled}
                    validate={(text) => (/^\d+$/.test(text.trim()) && Number(text) <= 100 ? null : 'Priority is an integer from 0 to 100.')}
                    onCommit={(text) => update(index, { priority: Number(text.trim()) })} />
                </label>
                <label className="deployment-focused-field">
                  <span>Scope</span>
                  <select aria-label={`${ruleId} scope`} value={scopeKind ?? ''} disabled={disabled}
                    onChange={(event) => {
                      const kind = event.target.value;
                      if (kind === 'execution_groups') {
                        const initial = groups.length > 0 ? groups : groupChoices.slice(0, 1);
                        if (initial.length > 0) update(index, { scope: canonicalScope(initial) as JsonValue });
                      } else if (kind === 'all_motion' || kind === 'everything') {
                        update(index, { scope: kind });
                      }
                    }}>
                    {scopeKind === null && <option value="">Unrecognized scope (kept)</option>}
                    <option value="all_motion">All motion</option>
                    <option value="execution_groups" disabled={!groupsAvailable && scopeKind !== 'execution_groups'}>
                      Execution groups{groupsAvailable ? '' : ' (apply a Program first)'}
                    </option>
                    <option value="everything">Everything</option>
                  </select>
                </label>
                {scopeKind === 'execution_groups' && (
                  <fieldset className="deployment-focused-field" aria-label={`${ruleId} execution groups`}>
                    <legend>Execution groups (Applied Program)</legend>
                    {groupChoices.map((group) => {
                      const selected = groups.includes(group);
                      const known = executionGroupIds?.includes(group) ?? false;
                      return (
                        <label key={group}>
                          <input type="checkbox" aria-label={`${ruleId} group ${group}`} checked={selected}
                            disabled={disabled || (selected && groups.length === 1)}
                            onChange={() => update(index, {
                              scope: canonicalScope(selected
                                ? groups.filter((item) => item !== group) : [...groups, group]) as JsonValue,
                            })} />
                          {' '}{group}{known ? '' : ' (not in the Applied Program)'}
                        </label>
                      );
                    })}
                  </fieldset>
                )}
                <label className="deployment-focused-field" title={ON_TRIP_HELP}>
                  <span>On trip</span>
                  <select aria-label={`${ruleId} on trip`} value={stops ? 'stop' : 'notify'}
                    disabled={disabled}
                    onChange={(event) => update(index, event.target.value === 'notify'
                      // After the Stop and the entry stage apply to stop only.
                      ? { on_trip: 'notify', after_stop: undefined, stop_entry_stage_id: undefined }
                      : { on_trip: 'stop' })}>
                    <option value="stop">{ON_TRIP_OPTIONS.stop.label}</option>
                    <option value="notify">{ON_TRIP_OPTIONS.notify.label}</option>
                  </select>
                  <small>{ON_TRIP_OPTIONS[stops ? 'stop' : 'notify'].hint}</small>
                </label>
                {stops && (
                  <label className="deployment-focused-field" title={AFTER_STOP_HELP}>
                    <span>After the Stop</span>
                    <select aria-label={`${ruleId} after stop`}
                      value={afterStop} disabled={disabled}
                      onChange={(event) => update(index, { after_stop: event.target.value })}>
                      {effectiveField(effective, ['policies', 'interrupt_rules', index, 'after_stop']) === null
                        && rule.after_stop === undefined && <option value="">default</option>}
                      <option value="hold">{AFTER_STOP_OPTIONS.hold.label}</option>
                      <option value="fail_node">{AFTER_STOP_OPTIONS.fail_node.label}</option>
                    </select>
                    {(afterStop === 'hold' || afterStop === 'fail_node')
                      && <small>{AFTER_STOP_OPTIONS[afterStop].hint}</small>}
                    <EffectiveReset controller={controller} effective={effective}
                      path={['policies', 'interrupt_rules', index, 'after_stop']} label={`${ruleId} after stop`}
                      disabled={disabled} />
                  </label>
                )}
                <label className="deployment-focused-field" title={ACTIVE_AT_START_HELP}>
                  <span>Active at start</span>
                  <input type="checkbox" aria-label={`${ruleId} active at start`}
                    checked={(effectiveValue(effective, ['policies', 'interrupt_rules', index, 'active_at_start'])
                      ?? rule.active_at_start) === true} disabled={disabled}
                    onChange={(event) => update(index, { active_at_start: event.target.checked })} />
                  <EffectiveReset controller={controller} effective={effective}
                    path={['policies', 'interrupt_rules', index, 'active_at_start']} label={`${ruleId} active at start`}
                    disabled={disabled} />
                </label>
                {notifyProblem !== null && (
                  <p className="deployment-field-error inline-message severity-error" role="alert"
                    aria-label={`${ruleId} notify settings`}>{notifyProblem}</p>
                )}
              </div>
              <div className="deployment-focused-field">
                <span>Condition</span>
                <InterruptConditionEditor label={`${ruleId} condition`} value={rule.condition} choices={ruleChoices}
                  disabled={disabled} onCommit={(condition) => update(index, { condition })} />
                {keyNotes.waiting.length > 0 && (
                  <p className="field-help" aria-label={`${ruleId} key waiting`}>
                    Waiting for a Program that declares {keyNotes.waiting.join(', ')}: the whole rule is inactive until then.
                  </p>
                )}
                {keyNotes.mixed && (
                  <p className="field-help" aria-label={`${ruleId} mixed operands`}>
                    This rule reads signals and keys, so it doesn&apos;t act while no Program is applied; use a separate signal-only rule if it must always act.
                  </p>
                )}
                {keyNotes.undeclared.length > 0 && (
                  <p className="deployment-field-error inline-message severity-error" aria-label={`${ruleId} key undeclared`}>
                    {GLOBAL_RULE_KEY_UNDECLARED}: the Program does not declare {keyNotes.undeclared.join(', ')}; Apply is refused until it does.
                  </p>
                )}
                {keyNotes.stateOperands.length > 0 && (
                  <p className="deployment-field-error inline-message severity-error" aria-label={`${ruleId} state operand`}>
                    {GLOBAL_RULE_STATE_OPERAND_UNSUPPORTED}: a global rule cannot read {keyNotes.stateOperands.join(', ')}; read rule states in the Program instead.
                  </p>
                )}
                {(() => {
                  const problem = interruptKeyInitialProblem(rule.condition, programKeys ?? []);
                  return problem === null ? null : (
                    <p className="deployment-field-error inline-message severity-error" aria-label={`${ruleId} key initial`}>{problem}</p>
                  );
                })()}
              </div>
              {stops && <div className="deployment-focused-field">
                <span>Stop entry stage</span>
                <StopStagePicker label={`${ruleId} stop entry stage`}
                  value={typeof rule.stop_entry_stage_id === 'string' ? rule.stop_entry_stage_id : undefined}
                  stages={stopStages} omittedLabel="First stage (default)"
                  defaultAccepted={stopDefaultAccepted} disabled={disabled}
                  onChange={(next) => update(index, { stop_entry_stage_id: next })} />
              </div>}
              <div className="button-row">
                <button type="button" disabled={disabled}
                  onClick={() => { void commit(rows.filter((_, at) => at !== index), null); }}>Remove rule</button>
              </div>
            </fieldset>
          );
        })}
        {error !== null && <p className="deployment-field-error inline-message severity-error" role="alert">{error}</p>}
        <div className="button-row">
          <button type="button" disabled={disabled || choices.length === 0}
            title={choices.length === 0 ? 'Declare an input signal or a Program key first.' : undefined}
            onClick={() => {
              const rule = newGlobalRule(ids.filter((id): id is string => typeof id === 'string'), choices[0]);
              void commit([...rows, rule as unknown as JsonValue], rows.length);
            }}>Add global rule</button>
        </div>
      </div>
    </details>
  );
}
