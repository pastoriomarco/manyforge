import { useEffect, useState } from 'react';
import { calibrationRobot, handeye, previewHandeyePose,
  type HandeyeMethod, type HandeyeRecord, type HandeyeSessionRequest, type HandeyeStatus,
  type PlannedHandeyePose, type Vector3 } from '../api/handeye';
import { readTouchPosition } from '../api/calibrationTouch';
import { selectedTcpOf } from '../state/robotControl';
import { errorMessage } from '../state/structuralResource';
import { parentFolder, scenarioProjectPath } from '../state/newScenario';
import type { ComponentState } from '../types/components';
import type { JsonValue } from '../types/api';
import type { ExecutionOwnerStatus } from '../types/robotControl';

interface Props {
  cameraId: string;
  cameraState: ComponentState | null;
  projectPath: string | null;
  programRunId: number | null;
  programBindingId: string | null;
  ownerStatus: ExecutionOwnerStatus | null;
  deploymentDraft: Record<string, JsonValue> | null;
  stageAttachment: (index: number, value: Record<string, JsonValue>) => Promise<boolean>;
  onClose: () => void;
}

const EYE_METHODS = ['tsai', 'park', 'horaud', 'andreff', 'daniilidis', 'poseloop', 'reproj'] as const;
const FIXED_METHODS = ['shah', 'li', 'poseloop', 'reproj'] as const;

function object(value: JsonValue | undefined): Record<string, JsonValue> | null {
  return value !== undefined && value !== null && typeof value === 'object' && !Array.isArray(value) ? value : null;
}

function cameraAttachment(draft: Props['deploymentDraft'], cameraId: string) {
  const rows = Array.isArray(draft?.attachments) ? draft.attachments : [];
  const matches = rows.flatMap((candidate, index) => {
    const row = object(candidate);
    return row && object(row.child)?.component_id === cameraId ? [{ index, row }] : [];
  });
  return matches.length === 1 ? matches[0] : null;
}

export function withCalibration(
  row: Record<string, JsonValue>, record: HandeyeRecord, residuals: Readonly<Record<number, Vector3>>,
): Record<string, JsonValue> {
  const touch_points = record.touch_points.map((point) => residuals[point.corner_id] === undefined
    ? point : { ...point, tcp_residual_m: residuals[point.corner_id] });
  return { ...row, pose: record.mount_pose, calibration: { ...record, touch_points } };
}

function initialRequest(): HandeyeSessionRequest {
  return {
    setup: 'eye_in_hand',
    board: { squares_x: 0, squares_y: 0, square_length_m: 0, marker_length_m: 0, dictionary: 'DICT_5X5_100' },
    camera: { optical_frame: '', mount_frame: '', mount_parent_frame: '' },
    robot: { component_id: '', command_target_id: '', base_frame: '', flange_frame: '' },
  };
}

function requestComplete(request: HandeyeSessionRequest) {
  const { squares_x, squares_y, square_length_m, marker_length_m, dictionary } = request.board;
  return Number.isInteger(squares_x) && squares_x >= 3 && squares_x <= 32
    && Number.isInteger(squares_y) && squares_y >= 3 && squares_y <= 31
    && square_length_m <= 0.5 && marker_length_m > 0 && marker_length_m < square_length_m
    && /^DICT_[0-9A-Z_]+$/.test(dictionary)
    && [...Object.values(request.camera), ...Object.values(request.robot)].every((text) => text.trim() !== '');
}

export function HandeyeCalibrationPanel({
  cameraId, cameraState, projectPath, programRunId, programBindingId, ownerStatus, deploymentDraft, stageAttachment, onClose,
}: Props) {
  const [request, setRequest] = useState(initialRequest);
  const [status, setStatus] = useState<HandeyeStatus | null>(null);
  const [poses, setPoses] = useState<PlannedHandeyePose[]>([]);
  const [kept, setKept] = useState<number[]>([]);
  const [previewNotes, setPreviewNotes] = useState<Record<number, { scope: string; error: string | null }>>({});
  const [origin, setOrigin] = useState<string | null>(null);
  const [mount, setMount] = useState<ReturnType<typeof cameraAttachment>>(null);
  const [destination, setDestination] = useState('');
  const [derivedPath, setDerivedPath] = useState<string | null>(null);
  const [method, setMethod] = useState<HandeyeMethod>('park');
  const [record, setRecord] = useState<HandeyeRecord | null>(null);
  const [touchResults, setTouchResults] = useState<{
    calibrationId: string; residuals: Record<number, Vector3>;
  } | null>(null);
  const [stagedId, setStagedId] = useState<string | null>(null);
  const [pending, setPending] = useState<string | null>(null);
  const [failure, setFailure] = useState<string | null>(null);
  const [readRevision, setReadRevision] = useState<string | null>(null);
  const [readFailure, setReadFailure] = useState<string | null>(null);
  const [expanded, setExpanded] = useState(true);
  const sessionState = cameraState?.details?.find((item) => item.name === 'handeye_session')?.value;
  const progress = cameraState?.details?.find((item) => item.name === 'handeye_status')?.value;
  const revision = cameraState?.details?.find((item) => item.name === 'handeye_revision')?.value ?? null;
  const running = sessionState === 'running'
    && cameraState?.endpoints?.some(({ role_id }) => role_id === 'handeye') === true;
  const sessionId = status?.session_id ?? null;
  useEffect(() => {
    if (!running || sessionId === null || revision === null) return;
    const controller = new AbortController();
    const read = async () => {
      try {
        const updated = await handeye.status(sessionId, controller.signal);
        const result = updated.solve.state === 'done' ? await handeye.result(sessionId, controller.signal) : null;
        if (controller.signal.aborted) return;
        setStatus(updated);
        setRecord(result);
        setReadFailure(null);
        setReadRevision(revision);
      } catch (reason) {
        if (!controller.signal.aborted) setReadFailure(errorMessage(reason, 'Calibration status is unavailable.'));
      }
    };
    void read();
    return () => controller.abort();
  }, [revision, running, sessionId]);

  const perform = async (label: string, operation: () => Promise<void>) => {
    if (pending !== null) return;
    setPending(label);
    setFailure(null);
    try { await operation(); } catch (reason) { setFailure(errorMessage(reason, 'Calibration request failed.')); }
    finally { setPending(null); }
  };

  const attachment = cameraAttachment(deploymentDraft, cameraId);
  const sameMount = mount !== null && attachment !== null
    && JSON.stringify(attachment.row.parent) === JSON.stringify(mount.row.parent)
    && JSON.stringify(attachment.row.child) === JSON.stringify(mount.row.child);
  const touches: Readonly<Record<number, Vector3>> = touchResults !== null && touchResults.calibrationId === record?.calibration_id
    ? touchResults.residuals : {};
  const staged = stagedId !== null && stagedId === record?.calibration_id;
  const canStage = record?.accepted === true && !staged && origin !== null && projectPath === origin
    && sameMount;
  const canLink = derivedPath !== null && projectPath === derivedPath && programRunId !== null
    && (status?.run == null || status.run.end_reason !== null || status.run.observation_lost);
  const busy = pending !== null || !running || (sessionId !== null && readRevision !== revision);
  const action = (label: string, operation: () => Promise<void>, disabled = false) => (
    <button type="button" className="quiet-button" disabled={busy || disabled}
      onClick={() => { void perform(label, operation); }}>{label}</button>
  );
  const motionTarget = calibrationRobot(ownerStatus, request.robot)?.directControl ?? null;
  const previewScope = ownerStatus === null || motionTarget === null ? null : JSON.stringify([
    ownerStatus.applicationStartId, ownerStatus.activePublicationGeneration,
    ownerStatus.graphRevision, ownerStatus.retainedBundleId, motionTarget.programBindingId,
  ]);
  const previewChecked = (index: number) => previewScope !== null
    && previewNotes[index]?.scope === previewScope && previewNotes[index]?.error === null;
  const checkedAndKept = kept.filter(previewChecked);
  const activeTcp = motionTarget === null ? null : selectedTcpOf(motionTarget);
  const gripperTcp = activeTcp?.mountedHere
    && activeTcp.entry.componentId === motionTarget?.targetDescriptor.endEffectorComponentId ? activeTcp : null;
  const recordTouch = async (cornerId: number, expected: Vector3) => {
    if (programBindingId === null || motionTarget === null || gripperTcp === null || record === null) return;
    const position = await readTouchPosition(programBindingId, motionTarget, gripperTcp.entry);
    if (!position.every(Number.isFinite)) throw new Error('The reported robot TCP position is unavailable.');
    const residual: Vector3 = [position[0] - expected[0], position[1] - expected[1], position[2] - expected[2]];
    setTouchResults({ calibrationId: record.calibration_id, residuals: { ...touches, [cornerId]: residual } });
  };

  return (
    <aside className="panel handeye-panel" aria-label={`Hand-eye calibration for ${cameraId}`}>
      <header className="panel-header">
        <h2>Hand-eye calibration · {cameraId}</h2>
        <button type="button" className="quiet-button" aria-expanded={expanded}
          onClick={() => setExpanded(!expanded)}>{expanded ? 'Collapse' : 'Expand'}</button>
      </header>
      <div className="handeye-body" hidden={!expanded}>
        {pending !== null && <p role="status">{pending}…</p>}
        {failure !== null && <p role="alert">{failure}</p>}
        {readFailure !== null && <p role="alert">{readFailure}</p>}
        {progress === 'solving' && <p role="status">Solving calibration…</p>}
        {!running && <p role="status">{sessionState === 'starting' ? 'Starting calibration service…'
          : 'Calibration service is unavailable.'}</p>}
        {status === null ? (
          <section aria-label="Calibration setup">
            <label>Setup <select value={request.setup} onChange={(event) => {
              const setup = event.target.value === 'fixed_camera' ? 'fixed_camera' : 'eye_in_hand';
              setRequest({ ...request, setup });
              setMethod(setup === 'fixed_camera' ? 'shah' : 'park');
            }}>
              <option value="eye_in_hand">Eye in hand</option>
              <option value="fixed_camera">Fixed camera</option>
            </select></label>
            <fieldset>
              <legend>ChArUco board</legend>
              {([
                ['squares_x', 'Squares across', '1'], ['squares_y', 'Squares down', '1'],
                ['square_length_m', 'Square length (m)', 'any'], ['marker_length_m', 'Marker length (m)', 'any'],
              ] as const).map(([field, label, step]) => (
                <label key={field}>{label} <input type="number" step={step} value={request.board[field] || ''}
                  onChange={(event) => setRequest({ ...request, board: { ...request.board, [field]: Number(event.target.value) } })} /></label>
              ))}
              <label>Dictionary <input value={request.board.dictionary}
                onChange={(event) => setRequest({ ...request, board: { ...request.board, dictionary: event.target.value } })} /></label>
            </fieldset>
            <fieldset>
              <legend>Camera TF frames</legend>
              {([
                ['optical_frame', 'Optical'], ['mount_frame', 'Mount'], ['mount_parent_frame', 'Mount parent'],
              ] as const).map(([field, label]) => (
                <label key={field}>{label} <input value={request.camera[field]}
                  onChange={(event) => setRequest({ ...request, camera: { ...request.camera, [field]: event.target.value } })} /></label>
              ))}
            </fieldset>
            <fieldset>
              <legend>Robot</legend>
              {([
                ['component_id', 'Component ID'], ['command_target_id', 'Motion target ID'],
                ['base_frame', 'Base TF frame'], ['flange_frame', 'Flange TF frame'],
              ] as const).map(([field, label]) => (
                <label key={field}>{label} <input value={request.robot[field]}
                  onChange={(event) => setRequest({ ...request, robot: { ...request.robot, [field]: event.target.value } })} /></label>
              ))}
            </fieldset>
            {attachment === null && <p>The camera must have one attachment in the Deployment Draft.</p>}
            {action('Create session', async () => {
              if (projectPath === null || attachment === null) return;
              const created = await handeye.create(request);
              setOrigin(projectPath);
              setMount(attachment);
              setDestination(scenarioProjectPath(parentFolder(projectPath), `handeye-${created.session_id}`));
              setStatus(created);
            }, !requestComplete(request) || projectPath === null || attachment === null)}
            <button type="button" className="quiet-button" disabled={pending !== null} onClick={onClose}>Close panel</button>
          </section>
        ) : (
          <>
            <section aria-label="Board view">
              {running && readRevision !== null && status.camera_known
                && <img src={handeye.preview(status.session_id, readRevision)} alt="ChArUco board preview" />}
              <p>{status.frames_known ? 'TF frames available' : 'Waiting for TF frames'} · {status.live.corner_count} corners
                {' · '}{status.live.still_s.toFixed(1)} s still
                {status.live.reason && ` · ${status.live.reason.replaceAll('_', ' ')}`}</p>
              {action('Plan board views', async () => {
                const plan = await handeye.plan(status.session_id);
                setPoses(plan.poses);
                setKept([]);
                setPreviewNotes({});
                setDerivedPath(null);
              }, status.run !== null || !status.camera_known || !status.frames_known || status.samples.every((row) => row.excluded))}
            </section>
            {poses.length > 0 && (
              <section aria-label="Flange motion previews">
                <h3>Flange motion previews</h3>
                {motionTarget === null && <p>The specified base and flange TF frames must match the applied robot.</p>}
                <ol className="handeye-poses">
                  {poses.map((pose) => <li key={pose.index}>
                    <label><input type="checkbox" checked={checkedAndKept.includes(pose.index)}
                      disabled={busy || status.run !== null || !previewChecked(pose.index)}
                      onChange={(event) => {
                        setKept(event.target.checked ? [...kept, pose.index] : kept.filter((item) => item !== pose.index));
                        setDerivedPath(null);
                      }} />View {pose.index + 1} · {pose.role}</label>
                    {action(`Preview view ${pose.index + 1}`, async () => {
                      if (previewScope === null) return;
                      try {
                        await previewHandeyePose(ownerStatus, request.robot, pose);
                        setPreviewNotes({ ...previewNotes, [pose.index]: { scope: previewScope, error: null } });
                        if (!kept.includes(pose.index)) setKept([...kept, pose.index]);
                      } catch (reason) {
                        setPreviewNotes({ ...previewNotes, [pose.index]: {
                          scope: previewScope, error: errorMessage(reason, 'Motion preview failed.'),
                        } });
                        setKept(kept.filter((item) => item !== pose.index));
                      }
                      setDerivedPath(null);
                    }, status.run !== null || previewScope === null || projectPath !== origin)}
                    {previewChecked(pose.index) ? <span>Checked</span>
                      : previewNotes[pose.index]?.scope === previewScope && <span>{previewNotes[pose.index]?.error}</span>}
                    <details>
                      <summary>Flange pose in robot base</summary>
                      <p>Position {pose.flange_pose_in_base.position_m.map((value) => value.toFixed(4)).join(', ')} m</p>
                      <p>Quaternion x, y, z, w {pose.flange_pose_in_base.orientation_xyzw
                        .map((value) => value.toFixed(4)).join(', ')}</p>
                    </details>
                  </li>)}
                </ol>
                <label>Calibration Scenario path <input value={destination} disabled={busy || status.run !== null}
                  onChange={(event) => { setDestination(event.target.value); setDerivedPath(null); }} /></label>
                {action('Derive calibration Scenario', async () => {
                  const { subtree } = await handeye.program(status.session_id, checkedAndKept);
                  const derived = await handeye.derive(destination.trim(), subtree);
                  setDerivedPath(derived.path);
                }, checkedAndKept.length === 0 || !destination.trim() || status.run !== null || projectPath !== origin)}
              </section>
            )}
            {derivedPath !== null && (
              <section aria-label="Calibration run">
                <p>Load <strong>{derivedPath}</strong> using Scenario Load. Execute the Program to create its run.
                  Link the run here before using Start.</p>
                {action(programRunId === null ? 'Link calibration run' : `Link run ${programRunId}`, async () => {
                  if (programRunId !== null) {
                    const linked = await handeye.linkRun(status.session_id, programRunId);
                    setStatus((current) => current?.run?.program_run_id === programRunId
                      && current.run.observation_lost === false ? current : linked);
                  }
                }, !canLink)}
                {status.run !== null && <p role="status">Run {status.run.program_run_id}
                  {' · '}{status.run.observation_lost ? 'observation lost' : status.run.end_reason ?? 'linked'}
                  {status.run.dwell_index === null ? '' : ` · Dwell ${status.run.dwell_index + 1}`}</p>}
              </section>
            )}
            <section aria-label="Samples and solve">
              <h3>Samples</h3>
              <ul>
                {status.samples.map((sample) => <li key={sample.sample_id}>
                  <label><input type="checkbox" checked={sample.excluded}
                    disabled={busy || status.solve.state === 'running'}
                    onChange={(event) => { const excluded = event.target.checked;
                      void perform('Update sample', async () => {
                        setStatus(await handeye.exclude(status.session_id, sample.sample_id, excluded));
                        setRecord(null);
                      });
                    }} />Exclude {sample.role} sample {sample.sample_id} · {sample.corner_count} corners</label>
                </li>)}
              </ul>
              <label>Method <select value={method} onChange={(event) => setMethod(event.target.value as HandeyeMethod)}>
                {(request.setup === 'eye_in_hand' ? EYE_METHODS : FIXED_METHODS)
                  .map((item) => <option key={item} value={item}>{item}</option>)}
              </select></label>
              {action('Solve calibration', async () => {
                await handeye.solve(status.session_id, method);
              }, progress === 'solving' || status.solve.state === 'running' || status.run?.end_reason == null)}
              {status.solve.code && <p role="alert">{status.solve.code.replaceAll('_', ' ')}</p>}
            </section>
            {record !== null && (
              <section aria-label="Held-out validation">
                <h3>Held-out validation · {record.accepted ? 'Accepted' : 'Refused'}</h3>
                {record.reasons.length > 0 && <p>{record.reasons.map((reason) => reason.replaceAll('_', ' ')).join(', ')}</p>}
                <p>{record.validation.sample_count} samples · {record.validation.translation_max_mm.toFixed(2)} mm translation
                  {' · '}{record.validation.rotation_max_deg.toFixed(2)}° rotation
                  {' · '}{record.validation.reprojection_rms_px.toFixed(2)} px reprojection RMS</p>
                <ul>{record.methods.map((row) => <li key={row.method}>{row.method}
                  {' · '}{row.failed ? 'failed' : row.validation
                    ? `${row.validation.translation_max_mm.toFixed(2)} mm · ${row.validation.rotation_max_deg.toFixed(2)}° · ${row.validation.reprojection_rms_px.toFixed(2)} px`
                    : 'no validation result'}</li>)}</ul>
                {record.touch_points.length > 0 && (
                  <section aria-label="TCP touch test">
                    <h4>TCP touch test</h4>
                    <p>Jog the gripper TCP onto each listed board corner in Robot Control, then record its reported position. Touch results are stored as evidence with the calibration.</p>
                    {gripperTcp === null ? <p>Select the mounted gripper TCP in Robot Control.</p>
                      : <p>Selected TCP: {gripperTcp.qualifiedName}</p>}
                    <ul>{record.touch_points.map((point) => <li key={point.corner_id}>
                      Corner {point.corner_id} · {point.position_m.map((coordinate) => coordinate.toFixed(4)).join(', ')} m
                      {action(`Record touch ${point.corner_id}`,
                        () => recordTouch(point.corner_id, point.position_m),
                        !record.accepted || staged || programBindingId === null || gripperTcp === null)}
                      {touches[point.corner_id] && <span>Residual {touches[point.corner_id]
                        .map((coordinate) => (coordinate * 1000).toFixed(2)).join(', ')} mm</span>}
                    </li>)}</ul>
                  </section>
                )}
                {projectPath !== origin && <p>Load {origin} before staging this calibration.</p>}
                {projectPath === origin && !sameMount && <p>The camera attachment has changed since session creation.</p>}
                {action('Stage calibration in Draft', async () => {
                  if (!canStage || attachment === null || record === null) return;
                  if (!await stageAttachment(attachment.index, withCalibration(attachment.row, record, touches))) {
                    throw new Error('The Deployment Draft mutation was refused.');
                  }
                  setStagedId(record.calibration_id);
                }, !canStage)}
                {staged && <p role="status">Calibration staged. Review and Apply the Deployment Draft.</p>}
              </section>
            )}
            <button type="button" className="quiet-button" disabled={pending !== null} onClick={() => {
              if (!running) { onClose(); return; }
              void perform('Close calibration panel', async () => {
                await handeye.close(status.session_id);
                onClose();
              });
            }}>Close calibration panel</button>
          </>
        )}
      </div>
    </aside>
  );
}
