import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';
import type { HandeyeRecord } from '../api/handeye';
import { HandeyeCalibrationPanel, withCalibration } from './HandeyeCalibrationPanel';

const combined = {
  parent: { component_id: 'bracket', interface: 'camera_seat' },
  child: { component_id: 'camera', interface: 'mount' },
  collision_exclusions: [{ a: 'bracket_link', b: 'camera_link' }],
};

const record: HandeyeRecord = {
  calibration_id: 'b'.repeat(32),
  accepted: true,
  reasons: [],
  mount_pose: { position_m: [0.1, 0.2, 0.3], orientation_xyzw: [0, 0, 0, 1] },
  validation: { sample_count: 3, translation_max_mm: 0.5, rotation_max_deg: 0.7, reprojection_rms_px: 0.8 },
  methods: [],
  touch_points: [
    { corner_id: 3, position_m: [0.2, 0.3, 0.4] },
    { corner_id: 10, position_m: [0.5, 0.6, 0.7] },
  ],
};

describe('HandeyeCalibrationPanel', () => {
  it('starts with explicit board, camera and robot TF fields alongside ordinary controls', () => {
    const html = renderToStaticMarkup(<HandeyeCalibrationPanel cameraId="camera" cameraState={null}
      projectPath="/projects/bin.scenario" programRunId={null} programBindingId={null}
      ownerStatus={null} deploymentDraft={{ attachments: [combined] }}
      stageAttachment={vi.fn()} onClose={vi.fn()} />);
    for (const label of ['ChArUco board', 'Optical', 'Mount parent', 'Motion target ID', 'Base TF frame', 'Flange TF frame']) {
      expect(html).toContain(label);
    }
    expect(html).toMatch(/<button[^>]+disabled=""[^>]*>Create session<\/button>/);
  });

  it('renders pushed solve progress without a manual refresh', () => {
    const html = renderToStaticMarkup(<HandeyeCalibrationPanel cameraId="camera"
      cameraState={{
        component_id: 'camera', lifecycle: 'enabled', activity: 'idle', streams: [],
        capabilities: ['start_handeye_calibration', 'end_handeye_calibration'], observed_at_ns: 1,
        details: [
          { name: 'handeye_session', value: 'running' },
          { name: 'handeye_status', value: 'solving' },
          { name: 'handeye_revision', value: '4' },
        ],
        endpoints: [{ role_id: 'handeye', url: '/handeye' }],
      }}
      projectPath="/projects/bin.scenario" programRunId={null} programBindingId={null}
      ownerStatus={null} deploymentDraft={{ attachments: [combined] }}
      stageAttachment={vi.fn()} onClose={vi.fn()} />);
    expect(html).toContain('Solving calibration…');
    expect(html).not.toContain('Refresh calibration');
  });

  it('pairs the mount pose and record in one camera attachment write', () => {
    expect(withCalibration(combined, record, { 10: [0, -0.003, 0.001] })).toEqual({
      ...combined,
      pose: record.mount_pose,
      calibration: {
        ...record,
        touch_points: [record.touch_points[0], {
          ...record.touch_points[1], tcp_residual_m: [0, -0.003, 0.001],
        }],
      },
    });
    expect(record.touch_points[1]).not.toHaveProperty('tcp_residual_m');
    expect(combined).not.toHaveProperty('calibration');
  });
});
