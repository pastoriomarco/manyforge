import { useMemo, useState } from 'react';
import { DEPLOYMENT_LANES, LANE_LABELS } from '../types/deploymentLanes';
import { laneObject } from './DeploymentLaneFields';

import type { ComponentCatalogState } from '../hooks/useComponentCatalog';
import type { DeploymentWorkspaceController } from '../hooks/useDeploymentWorkspace';
import type { ApplicationStartId } from '../api/applicationIdentity';
import type { StructuralResourceState } from '../state/structuralResource';
import type { SourceModelProjection } from '../types/api';
import type { ComponentProfileFacts } from '../types/componentCatalog';
import type { CellState, ComponentState } from '../types/components';
import type {
  ManualControlGripperDescriptor,
  ManualControlMotionDescriptor,
} from '../types/robotControl';
import {
  COMPONENT_KIND_LABELS,
  componentFrameTargets,
  componentManagerRows,
  mountParents,
  componentSignals,
  draftComponents,
  draftGripperFrames,
  toolOnFlange,
  type ComponentManagerRow,
  type ComponentManagerTab,
  type ComponentSignal,
} from '../utils/componentManager';
import { toolsWithoutTcp, toolWithoutTcpWarning } from '../utils/componentTcpChoices';
import { AddComponentPanel } from './AddComponentPanel';
import { AddAiModelForm } from './AiModelComponentForm';
import { AddDataExchangeForm } from './DataExchangeComponentForm';
import { missingComponentStateText } from '../state/componentPresentation';
import { CellComponentsCard, ComponentStatePanel } from './ComponentStatePanel';
import { ComponentPlacementEditor } from './ComponentPlacementEditor';
import { ComponentTcpChoices } from './ComponentTcpChoices';
import { ComponentTcpsCard } from './ComponentTcpsCard';
import { CHANGE_LABELS, ComponentList } from './ComponentManager';
import { ComponentDetailsCard } from './ComponentDetailsCard';
import { RobotControllerCard } from './RobotControllerCard';
import {
  AddIoDeviceForm,
  DeploymentFocusedEditor,
  geometricContactRobotOptions,
} from './DeploymentFocusedEditor';
import { GeneratedToolEditor } from './GeneratedToolEditor';
import { JawGeometryEditor } from './JawGeometryEditor';
import { componentCollisionBodyIds } from '../utils/collisionRules';
import { GENERATED_TOOL_PROFILE_ID } from '../utils/generatedToolAuthoring';

/**
 * The Components section: the cell's components on the left (kind, mount,
 * state, Add component), and the selected component's page on the right
 * (state and actions, placement and lane, frames, I/O signals and settings).
 * Every state shown is the pushed `ComponentState`; edits go through the
 * Deployment Draft and the one Preview → Apply path. Jogging stays in Robot
 * Control (linked).
 */
export interface ComponentsWorkspaceProps {
  enabled: boolean;
  /** The current application start; recover-enable names it (null: unknown). */
  applicationStartId?: ApplicationStartId | null;
  controller: DeploymentWorkspaceController;
  /** The pushed component states. */
  cellState: CellState;
  catalog: ComponentCatalogState;
  sourceModel: StructuralResourceState<SourceModelProjection>;
  motionDescriptors: ManualControlMotionDescriptor[];
  gripperDescriptors: ManualControlGripperDescriptor[];
  /** The Program Draft's scene object ids; null without a Program. */
  programSceneIds?: readonly string[] | null;
  sceneResourceIds?: readonly string[];
  /** Components Robot Control addresses (a motion or gripper target). */
  robotControlIds: readonly string[];
  onOpenRobotControl: (componentId: string) => void;
  onHandeyeSession?: (cameraId: string, active: boolean) => void;
  onOpenDeployment: (tab: ComponentManagerTab) => void;
}

const NO_PROFILES: Readonly<Record<string, ComponentProfileFacts>> = {};

export function sceneResourceChoices(authored: readonly string[] | null, runtime: readonly string[]): string[] {
  return [...new Set([...(authored ?? []), ...runtime])].sort();
}

export function ComponentsWorkspace({
  enabled,
  controller,
  cellState,
  catalog,
  sourceModel,
  motionDescriptors,
  gripperDescriptors,
  programSceneIds = null,
  sceneResourceIds = [],
  robotControlIds,
  onOpenRobotControl,
  onHandeyeSession,
  onOpenDeployment,
  applicationStartId = null,
}: ComponentsWorkspaceProps) {
  const sceneChoices = useMemo(() => sceneResourceChoices(programSceneIds, sceneResourceIds),
    [programSceneIds, sceneResourceIds]);
  const document = controller.workspace?.draft.document ?? null;
  const appliedIds = controller.workspace?.managerApplied.activationOrder?.componentIds ?? null;
  const rows = useMemo(
    () => componentManagerRows(document, appliedIds, catalog.catalog?.componentProfiles),
    [appliedIds, catalog.catalog, document],
  );
  const mounts = useMemo(() => mountParents(document), [document]);
  const states = useMemo(() => Object.fromEntries((cellState.components ?? [])
    .map((state): [string, ComponentState] => [state.component_id, state])), [cellState.components]);
  const [selected, setSelected] = useState<string | null>(null);
  const row = rows.find((candidate) => candidate.componentId === selected) ?? rows[0] ?? null;
  const selectedId = row?.componentId ?? null;
  // A robot controller is one card: selecting its owner or a member shows it.
  const owner = row === null ? null : row.kind === 'robot_controller' ? row
    : rows.find((candidate) => candidate.componentId === row.owner && candidate.kind === 'robot_controller') ?? null;
  const members = owner === null ? [] : rows.filter((candidate) => candidate.owner === owner.componentId);
  const pageProps = (pageRow: ComponentManagerRow) => ({
    row: pageRow,
    enabled,
    applicationStartId,
    controller,
    state: states[pageRow.componentId] ?? null,
    states: cellState.components ?? [],
    statesKnown: cellState.components !== null,
    sourceModel,
    profileFacts: pageRow.profileId === null ? undefined : catalog.catalog?.componentProfiles[pageRow.profileId],
    profiles: catalog.catalog?.componentProfiles ?? NO_PROFILES,
    motionDescriptors,
    gripperDescriptors,
    programSceneIds,
    sceneResourceIds: sceneChoices,
    robotControl: robotControlIds.includes(pageRow.componentId),
    onOpenRobotControl,
    onHandeyeSession,
    onOpenDeployment,
    onRemoved: () => setSelected(null),
    onReplaced: setSelected,
  });

  return (
    <section className="panel dpanel components-workspace" aria-labelledby="components-workspace-title">
      <header className="panel-header">
        <div>
          <p className="eyebrow">Cell</p>
          <h2 id="components-workspace-title">Components</h2>
        </div>
        <button type="button" className="quiet-button" disabled={!enabled}
          onClick={() => { void controller.refresh(); catalog.reload(); }}>
          Refresh
        </button>
      </header>
      {controller.mutationUnavailableReason && (
        <div className="notice severity-info notice-strip">{controller.mutationUnavailableReason}</div>
      )}
      {controller.feedback && (
        <div className="program-feedback" role="status">
          {controller.feedback}
          <button type="button" className="quiet-button" onClick={controller.clearFeedback}>Dismiss</button>
        </div>
      )}
      <CellLaneSwitch controller={controller} />
      <div className="components-layout">
        <div className="components-column">
          {enabled && <CellComponentsCard states={cellState.components} enabled={enabled} mounts={mounts} />}
          <ComponentList rows={rows} states={states} selectedId={selectedId} onSelect={setSelected} />
          <AddComponentPanel
            controller={controller}
            catalog={catalog.catalog}
            catalogError={catalog.error}
            onAdded={setSelected}
          />
          <CustomComponentAdd controller={controller} sceneResourceIds={sceneChoices}
            geometricContactRobots={geometricContactRobotOptions(motionDescriptors)} />
        </div>
        <div className="components-column">
          {row === null ? (
            <p className="panel-state">Add a component, or open a Scenario, to see its page.</p>
          ) : owner !== null ? (
            <>
              <RobotControllerCard
                owner={owner}
                members={members}
                robotController={catalog.catalog?.robotControllers.find((model) => model.modelId === owner.profileId)}
                profiles={catalog.catalog?.componentProfiles ?? NO_PROFILES}
                controller={controller}
                states={cellState.components}
                enabled={enabled}
                applicationStartId={applicationStartId}
                selectedId={row.componentId}
                onSelect={setSelected}
                onRemoved={() => setSelected(null)}
              />
              {row !== owner && <ComponentPage key={row.componentId} {...pageProps(row)} member />}
            </>
          ) : (
            <ComponentPage key={row.componentId} {...pageProps(row)} />
          )}
        </div>
      </div>
    </section>
  );
}

function CellLaneSwitch({ controller }: { controller: DeploymentWorkspaceController }) {
  const workspace = controller.workspace;
  const readiness = workspace?.laneReadiness;
  const rawRows = workspace?.draft.document?.components;
  if (readiness === undefined || !Array.isArray(rawRows) || Object.keys(readiness).length === 0) return null;
  const disabled = !controller.mutationAvailable || controller.busy || controller.loading;
  const hasSimulator = rawRows.some((value) =>
    laneObject(laneObject(value)?.configuration)?.runtime_kind === 'simulator');
  const isaacSources = hasSimulator ? rawRows.flatMap((value) => {
    const row = laneObject(value);
    const configuration = laneObject(row?.configuration);
    const settings = laneObject(configuration?.runtime_configuration);
    return configuration?.runtime_kind === 'pose_source'
      && (settings?.simulation !== undefined || settings?.robot_overlay !== undefined)
      && typeof row?.component_id === 'string' ? [row.component_id] : [];
  }) : [];
  return (
    <section className="dcard" aria-labelledby="cell-lane-title">
      <h3 id="cell-lane-title">All machines</h3>
      <p className="field-help">Choose a lane in the Draft, then Preview and Apply the changes.</p>
      <div className="cell-lane-options">
        {DEPLOYMENT_LANES.map((lane) => {
          const problems = readiness[lane];
          const skipped = new Set(problems?.filter((problem) => problem.reason === 'lane_not_offered')
            .map((problem) => problem.details.component_id));
          let changed = false;
          const rows = rawRows.map((value) => {
            const row = laneObject(value);
            if (row === null || typeof row.component_id !== 'string' || typeof row.lane !== 'string'
              || row.lane === lane || skipped.has(row.component_id)) return value;
            changed = true;
            return { ...row, lane };
          });
          return (
            <div key={lane}>
              <button type="button" disabled={disabled || problems === undefined || !changed}
                onClick={() => { void controller.mutate(['components'], 'set', rows); }}>
                {LANE_LABELS[lane]}
              </button>
              {problems !== undefined && problems.length > 0 && (
                <ul aria-label={`${LANE_LABELS[lane]} readiness`}>
                  {problems.map(({ details, message }) => (
                    <li key={`${details.component_id}:${details.field}`}>{message}</li>
                  ))}
                </ul>
              )}
            </div>
          );
        })}
      </div>
      {isaacSources.length > 0 && (
        <p className="field-help">Isaac pose sources stay explicitly configured: {isaacSources.join(', ')}.</p>
      )}
    </section>
  );
}

/**
 * One component: what it is, its live status, frames, I/O and settings. A
 * robot controller member's page follows its robot controller card, which shows its status.
 */
function ComponentPage({
  row, enabled, applicationStartId, controller, state, states, statesKnown, sourceModel, profileFacts, profiles, motionDescriptors,
  gripperDescriptors, programSceneIds, sceneResourceIds, robotControl, onOpenRobotControl, onOpenDeployment, onRemoved,
  onReplaced, onHandeyeSession, member = false,
}: {
  row: ComponentManagerRow;
  enabled: boolean;
  applicationStartId: ApplicationStartId | null;
  controller: DeploymentWorkspaceController;
  /** Its pushed state; null while it is not in the cell. */
  state: ComponentState | null;
  /** The cell's pushed states. */
  states: readonly ComponentState[];
  /** False while the cell's states can't be read (shown as unavailable). */
  statesKnown: boolean;
  member?: boolean;
  sourceModel: StructuralResourceState<SourceModelProjection>;
  /** The component type's catalog facts; undefined until the catalog is read. */
  profileFacts: ComponentProfileFacts | undefined;
  /** Every profile's catalog facts (empty until the catalog is read). */
  profiles: Readonly<Record<string, ComponentProfileFacts>>;
  motionDescriptors: ManualControlMotionDescriptor[];
  gripperDescriptors: ManualControlGripperDescriptor[];
  programSceneIds: readonly string[] | null;
  sceneResourceIds: readonly string[];
  robotControl: boolean;
  onOpenRobotControl: (componentId: string) => void;
  onHandeyeSession?: (cameraId: string, active: boolean) => void;
  onOpenDeployment: (tab: ComponentManagerTab) => void;
  onRemoved: () => void;
  /** Shows the replacement's page after Replace tool. */
  onReplaced: (componentId: string) => void;
}) {
  const id = row.componentId;
  const document = controller.workspace?.draft.document ?? null;
  const mountedTool = toolOnFlange(document, id, profiles);
  const frames = componentFrameTargets(sourceModel.status === 'ready' ? sourceModel.data.targets : null, document, id, profiles);
  // A custom TCP's contact-body choices: the component type's bodies (Draft) and the Applied model's.
  const collisionBodies = [...new Set(componentCollisionBodyIds(
    profileFacts, draftComponents(document).find((component) => component.component_id === id),
    (sourceModel.status === 'ready' ? sourceModel.data.targets : [])
      .filter((target) => target.component_id === id)
      .flatMap((target) => target.collision_bodies.map((body) => body.collision_body_role_id)),
  ))].sort();
  const gripperFrames = draftGripperFrames(document, id);
  const signals = componentSignals(document, id);
  // B-run-1: a robot without an end-effector TCP, on its page and its tool's.
  const withoutTcp = toolsWithoutTcp(document, profiles)
    .filter((item) => item.robotId === id || item.toolId === id);
  return (
    <>
      <section className="dcard" aria-labelledby="component-page-title">
        <header>
          <h3 id="component-page-title">{row.mount === null ? id : `${id} → ${row.mount}`}</h3>
          <span className="dcard-meta">{row.kind === null ? 'Component' : COMPONENT_KIND_LABELS[row.kind]}</span>
        </header>
        <dl>
          <div><dt>Profile</dt><dd>{row.profileId ?? 'not in the Draft'}</dd></div>
          {row.owner !== null && <div><dt>Robot controller</dt><dd>{row.owner} · {row.role ?? 'member'}{row.active ? '' : ' · deactivated'}</dd></div>}
          {row.mount !== null && <div><dt>Mounted on</dt><dd>{row.mount}</dd></div>}
          {mountedTool !== null && <div><dt>Tool on its flange</dt><dd>{mountedTool}</dd></div>}
          <div><dt>Deployment</dt><dd>{CHANGE_LABELS[row.change]}</dd></div>
        </dl>
        {withoutTcp.map((item) => (
          <p className="inline-message severity-warning" role="status" key={`${item.robotId}:${item.toolId}`}>
            {toolWithoutTcpWarning(item)}
          </p>
        ))}
        <div className="dactions">
          {robotControl && (
            <button type="button" title="Jog, move or command this component in the viewer's Robot Control."
              onClick={() => onOpenRobotControl(id)}>Open in Robot Control</button>
          )}
          {row.change !== 'applied' && (
            <button type="button" onClick={() => onOpenDeployment('changes')}>Review in Deployment Changes</button>
          )}
        </div>
      </section>

      {member ? null : state === null ? (
        <section className="dcard" aria-label={`${id} status`}>
          <h4>Status</h4>
          <p className="muted">{missingComponentStateText(statesKnown)}</p>
        </section>
      ) : (
        <>
          <ComponentStatePanel state={state} enabled={enabled} states={states} applicationStartId={applicationStartId}
            onHandeyeSession={onHandeyeSession} />
          <ComponentDetailsCard state={state} />
        </>
      )}
      {row.change !== 'removed' && (
        <ComponentPlacementEditor row={row} controller={controller} profiles={profiles} onRemoved={onRemoved}
          onReplaced={onReplaced} />
      )}

      {profileFacts?.jawSlots && row.change !== 'removed' && !controller.loading && (
        <JawGeometryEditor key={controller.workspace?.draft.id} controller={controller} componentId={id}
          slots={profileFacts.jawSlots} />
      )}
      <ComponentTcpsCard componentId={id} controller={controller} frames={frames}
        collisionBodies={collisionBodies} gripperFrames={gripperFrames} motionDescriptors={motionDescriptors} />
      <ComponentTcpChoices componentId={id} controller={controller} profiles={profiles} />

      {row.profileId === GENERATED_TOOL_PROFILE_ID && row.change !== 'removed' && !controller.loading && (
        <GeneratedToolEditor controller={controller} componentId={id} />
      )}

      {row.kind === 'tool' && profileFacts !== undefined && row.profileId !== GENERATED_TOOL_PROFILE_ID && (
        <section className="dcard" aria-labelledby="component-payload-title">
          <h4 id="component-payload-title">Payload</h4>
          <dl aria-label={`${id} payload`}>
            {profileFacts.lanes?.length === 0 ? (
              <div><dt>Mass</dt><dd>From the inertials of this component&apos;s URDF (0 kg without one)</dd></div>
            ) : (
              <div><dt>Mass</dt><dd>{profileFacts.payload === undefined
                ? '0 kg (the model defines none)'
                : `${profileFacts.payload.massKg} kg`}</dd></div>
            )}
            {profileFacts.lanes?.length !== 0 && profileFacts.payload !== undefined && (
              <div><dt>Centre of mass</dt><dd>{profileFacts.payload.centerOfMassM.join(', ')} m (in the tool's mount)</dd></div>
            )}
          </dl>
          <p className="field-help">{profileFacts.lanes?.length === 0
            ? "A passive tool's mass and centre of mass are read at Load from the <inertial> elements of the URDF its model source names; the robot's payload adds them, and the mass of an attached object, while this tool is mounted."
            : "Defined by the component's model. It is package data, not editable here; the robot's payload adds it, and the mass of an attached object, while this tool is mounted."}</p>
        </section>
      )}

      {(signals.owned.length + signals.uses.length + signals.usedBy.length) > 0 && (
        <section className="dcard" aria-labelledby="component-signals-title">
          <h4 id="component-signals-title">I/O signals</h4>
          <SignalRows title="Declared by this component" signals={signals.owned} own />
          <SignalRows title="Uses" signals={signals.uses} />
          <SignalRows title="Used by" signals={signals.usedBy} />
          <p className="field-help">Live values are in the viewer's Tool &amp; I/O panel; declarations are edited under I/O signals below.</p>
        </section>
      )}

      {row.change === 'removed' ? (
        <p className="panel-state">Removed in the Deployment Draft: it has no settings to edit; it stops at the next Apply.</p>
      ) : controller.loading ? (
        <div className="panel-state" role="status">Reading Deployment Draft…</div>
      ) : (
        <DeploymentFocusedEditor
          controller={controller}
          scope={{ componentId: id }}
          sourceModel={sourceModel}
          componentProfiles={profiles}
          motionDescriptors={motionDescriptors}
          gripperDescriptors={gripperDescriptors}
          programSceneIds={programSceneIds}
          sceneResourceIds={sceneResourceIds}
        />
      )}
    </>
  );
}

function SignalRows({ title, signals, own = false }: {
  title: string;
  signals: readonly ComponentSignal[];
  own?: boolean;
}) {
  if (signals.length === 0) return null;
  return (
    <dl aria-label={title}>
      <div><dt><strong>{title}</strong></dt><dd>{signals.length}</dd></div>
      {signals.map((signal) => (
        <div key={`${signal.componentId}:${signal.signalName}:${signal.detail}`}>
          <dt>{own ? signal.signalName : `${signal.componentId} · ${signal.signalName}`} ({signal.direction})</dt>
          <dd>{signal.detail}</dd>
        </div>
      ))}
    </dl>
  );
}

/** Devices and endpoints that have no catalog entry. */
function CustomComponentAdd({ controller, geometricContactRobots, sceneResourceIds }: {
  controller: DeploymentWorkspaceController;
  geometricContactRobots: ReturnType<typeof geometricContactRobotOptions>;
  sceneResourceIds: readonly string[];
}) {
  const [form, setForm] = useState<'io_device' | 'ai_model' | 'data_exchange' | null>(null);
  const document = controller.workspace?.draft.document ?? null;
  if (document === null) return null;
  const disabled = !controller.mutationAvailable || controller.busy || controller.loading;
  const intent = document.api_version === 'manyforge.deployment_intent.v4';
  return (
    <details className="dcard" open={form !== null}>
      <summary>Custom component</summary>
      {form === null && (
        <div className="dactions">
          {intent && <button type="button" disabled={disabled} onClick={() => setForm('io_device')}>Add I/O device</button>}
          <button type="button" disabled={disabled} onClick={() => setForm('ai_model')}>Add AI model</button>
          <button type="button" disabled={disabled} onClick={() => setForm('data_exchange')}>Add data exchange device</button>
        </div>
      )}
      {form === 'io_device' && (
        <AddIoDeviceForm controller={controller} document={document}
          geometricContactRobots={geometricContactRobots} sceneResourceIds={sceneResourceIds} onDone={() => setForm(null)} />
      )}
      {form === 'ai_model' && (
        <AddAiModelForm controller={controller}
          existing={draftComponents(document).map((row) => row.component_id as string)}
          onDone={() => setForm(null)} />
      )}
      {form === 'data_exchange' && (
        <AddDataExchangeForm controller={controller}
          existing={draftComponents(document).map((row) => row.component_id as string)}
          onDone={() => setForm(null)} />
      )}
      <p className="field-help">For a device or endpoint that no example Scenario has. It is added to the Deployment Draft only; nothing runs until Apply.</p>
    </details>
  );
}
