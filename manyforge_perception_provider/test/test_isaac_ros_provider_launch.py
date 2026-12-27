# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
"""The Isaac ROS provider launch's graph, assembled from a Deployment configuration.

Pure: `graph()` builds the node descriptions; no ROS graph, no NVIDIA node runs.
"""

from __future__ import annotations

import copy
import importlib.util
import json
from pathlib import Path
from types import SimpleNamespace

import pytest

LAUNCH = Path(__file__).resolve().parents[1] / 'launch' / 'isaac_ros_provider.launch.py'
spec = importlib.util.spec_from_file_location('isaac_ros_provider_launch', LAUNCH)
launch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(launch)

NS = '/bin_camera'
CONFIGURATION = {
    'workpiece_model': {
        'model_id': 'markers', 'model_revision': 'r1',
        'class_names': ['red_capped', 'red_uncapped'],
        'meshes': [{
            'mesh_id': 'marker', 'mesh_resource_uri': '/models/marker.obj',
            # OD-477 N2: the captured bytes' digest (the compiler adds it).
            'content_digest': 'sha256:' + 'ab' * 32,
            'class_names': ['red_uncapped', 'red_capped'],
            'symmetry': {'continuous_axes': [],
                         'discrete_rotations_xyzw': [[0, 0, 0, 1], [1, 0, 0, 0]]},
            'flip_check': {'accept_score': 0.85, 'ambiguity': {
                'axis': [0, 0, 1], 'angle_deg': 180, 'point': [0.003, 0, 0]}},
        }],
    },
    'order_policy': 'best_score', 'max_instances': 16, 'failed_mark_match_tolerance_m': 0.01,
    'observe_time_limit_s': 120,
    # The referenced camera (OD-471 F5, compiled: id, optical frame, absolute topics).
    'camera': {'component_id': 'bin_rs', 'optical_frame': 'camera_color_optical_frame',
               'stream_budget_s': 1.25,
               'topics': {'color_image': '/rgb', 'color_camera_info': '/info',
                          'depth_image': '/depth', 'depth_camera_info': '/depth_info'}},
    'isaac_ros': {
        'settle_frames': 2,
        'detector': {'model_uri': '/models/rfdetr.onnx', 'fit': 'tiles', 'input_width': 720,
                     'input_height': 720, 'score_threshold': 0.5},
        'foundationpose': {'refine_model_uri': '/models/refine.onnx',
                           'score_model_uri': '/models/score.onnx', 'refine_iterations': 3},
    },
    # The lane row's engines (the adapter keeps them in the configuration).
    'engines': [{'id': 'detector'}, {'id': 'foundationpose_refine'},
                {'id': 'foundationpose_score'}],
}

# What the camera's stream says at start (read_camera_stream).
STREAM = {'width': 1280, 'height': 720, 'depth_encoding': '32FC1'}


@pytest.fixture(autouse=True)
def mesh_links(tmp_path, monkeypatch):
    """The meshes' links go to a test folder (the container's is /tmp/manyforge-meshes)."""
    monkeypatch.setattr(launch, 'MESH_LINKS', str(tmp_path / 'meshes'))
    return tmp_path / 'meshes'


def by_name(nodes):
    return {node['name']: node for node in nodes}


def test_tiles_give_one_detector_chain_per_tile_and_the_decoder_gathers_them():
    nodes = by_name(launch.graph(CONFIGURATION, NS, '/engines', STREAM))
    assert launch.tile_rects(1280, 720) == [(0, 0, 720, 720), (560, 0, 720, 720)]
    assert nodes['detector_1_crop']['parameters']['roi_top_left_x'] == 560
    assert nodes['detector_0_tensor_rt']['parameters']['engine_file_path'] == '/engines/detector.plan'
    decoder = nodes['rfdetr_seg_decoder']
    assert decoder['parameters']['num_classes'] == 2
    assert ('tensor_1', f'{NS}/detector_1/output') in decoder['remappings']
    assert ('instances', f'{NS}/native/detections') in decoder['remappings']
    # OD-477: the decoder reports a configuration defect to the sequencer.
    assert ('configuration_invalid', f'{NS}/native/configuration_invalid') in decoder['remappings']
    # ImageNet normalisation, as rfdetr's predict().
    assert nodes['detector_0_normalize']['parameters']['mean'] == launch.IMAGENET_MEAN


def test_stretch_has_no_crop():
    configuration = copy.deepcopy(CONFIGURATION)
    configuration['isaac_ros']['detector']['fit'] = 'stretch'
    nodes = by_name(launch.graph(configuration, NS, '/engines', STREAM))
    assert 'detector_0_crop' not in nodes and 'detector_1_resize' not in nodes


def test_sequencer_takes_everything_from_the_configuration(mesh_links):
    nodes = launch.graph(CONFIGURATION, NS, '/engines', STREAM)
    sequencer = by_name(nodes)['instance_pose_sequencer']['parameters']
    assert sequencer['model_id'] == 'markers'
    assert sequencer['class_mesh'] == [0, 0]
    # OD-477 N2: the captured mesh, by digest, linked under its authored extension.
    assert sequencer['mesh_files'] == [str(mesh_links / 'marker.obj')]
    assert by_name(nodes)['foundationpose_0']['parameters']['mesh_file_path'] == str(
        mesh_links / 'marker.obj')
    assert str((mesh_links / 'marker.obj').readlink()) == f"{launch.MESH_STORE}/{'ab' * 32}.blob"
    # No reuse policy: no warm start, no tracking node.
    assert sequencer['warm_start'] is False
    assert not any(name.endswith('_track') for name in by_name(nodes))
    assert sequencer['settle_frames'] == 2
    assert sequencer['capture_wait_s'] == 1.25
    assert sequencer['flip_check_enabled'] == [True]
    assert sequencer['flip_check_ambiguities'] == [0.0, 0.0, 1.0, 180.0, 0.003, 0.0, 0.0]
    assert sequencer['component_container'] == f'{NS}/perception_components'
    assert sequencer['expected_nodes'] == sorted(f"{NS}/{node['name']}" for node in nodes)
    fp = by_name(nodes)['foundationpose_0']
    assert fp['parameters']['symmetry_axes'] == ['x_180']
    # FoundationPose's TF stays out of the cell TF.
    assert ('/tf', f'{NS}/foundationpose_0/tf') in fp['remappings']


def test_several_meshes_route_classes_in_order(mesh_links):
    configuration = copy.deepcopy(CONFIGURATION)
    model = configuration['workpiece_model']
    # The cap's class is listed between the marker's: the mesh comes from the
    # class's mesh, not from the position.
    model['class_names'] = ['red_capped', 'cap', 'red_uncapped']
    cap = copy.deepcopy(model['meshes'][0])
    cap.update(mesh_id='cap', mesh_resource_uri='/models/cap.obj', class_names=['cap'],
               content_digest='sha256:' + 'cd' * 32)
    del cap['flip_check']
    model['meshes'].append(cap)
    nodes = by_name(launch.graph(configuration, NS, '/engines', STREAM))
    sequencer = nodes['instance_pose_sequencer']['parameters']
    assert sequencer['class_mesh'] == [0, 1, 0]
    assert sequencer['mesh_count'] == 2
    assert sequencer['flip_check_enabled'] == [True, False]
    assert len(sequencer['flip_check_ambiguities']) == 14
    assert nodes['foundationpose_1']['parameters']['mesh_file_path'] == str(mesh_links / 'cap.obj')
    assert 'foundationpose_1_refine' in nodes and 'foundationpose_1_score' in nodes


def test_millimetre_depth_goes_to_the_sequencer_unconverted():
    # The sequencer converts millimetres once per request: no graph node runs
    # on the camera stream between requests.
    for encoding in ('16UC1', '32FC1'):
        nodes = by_name(launch.graph(CONFIGURATION, NS, '/engines',
                                     dict(STREAM, depth_encoding=encoding)))
        assert 'convert_metric' not in nodes
        assert not any(entry['package'] == 'isaac_ros_depth_image_proc'
                       for entry in nodes.values())
        assert ('camera/depth', '/depth') in nodes['instance_pose_sequencer']['remappings']


def test_symmetry_tokens_and_refusals():
    assert launch.symmetry_axes({'continuous_axes': ['z', 'x'],
                                 'discrete_rotations_xyzw': [[0, 0, 0, 1]]}) == ['x_full', 'z_full']
    half = 2 ** -0.5
    assert launch.symmetry_axes({'discrete_rotations_xyzw': [[0, half, 0, half]]}) == ['y_90']
    with pytest.raises(ValueError):
        launch.symmetry_axes({'discrete_rotations_xyzw': [[half, half, 0, 0]]})
    with pytest.raises(ValueError):
        launch.graph(CONFIGURATION, 'relative', '/engines', STREAM)


def test_the_image_size_and_depth_encoding_come_from_the_stream():
    # OD-471 F5: no configuration field holds them; the stream sizes the graph.
    nodes = by_name(launch.graph(CONFIGURATION, NS, '/engines',
                                 dict(STREAM, width=640, height=480)))
    assert nodes['rfdetr_seg_decoder']['parameters']['image_width'] == 640
    assert nodes['instance_pose_sequencer']['parameters']['image_height'] == 480
    assert 'convert_metric' not in nodes
    with pytest.raises(ValueError):
        launch.graph(CONFIGURATION, NS, '/engines', dict(STREAM, depth_encoding='mono8'))


def test_a_box_detector_is_letterboxed_into_yolov8_and_the_sequencer_takes_boxes():
    # OD-472 X2: kind boxes (fit letterbox, square input).
    configuration = copy.deepcopy(CONFIGURATION)
    configuration['isaac_ros']['detector'].update(kind='boxes', fit='letterbox',
                                                  input_width=640, input_height=640)
    nodes = by_name(launch.graph(configuration, NS, '/engines', STREAM))
    assert 'rfdetr_seg_decoder' not in nodes and 'detector_0_crop' not in nodes
    assert nodes['detector_0_resize']['parameters']['keep_aspect_ratio'] is True
    assert nodes['detector_0_resize']['parameters']['output_width'] == 640
    assert nodes['detector_0_tensor_rt']['parameters']['input_binding_names'] == ['images']
    decoder = nodes['yolov8_decoder']
    assert decoder['parameters']['num_classes'] == 2
    assert decoder['parameters']['confidence_threshold'] == 0.5
    assert ('detections_output', f'{NS}/native/detections') in decoder['remappings']
    sequencer = nodes['instance_pose_sequencer']['parameters']
    assert sequencer['detector_kind'] == 'boxes'
    assert sequencer['detector_input_side'] == 640
    assert sequencer['expected_nodes'] == sorted(f'{NS}/{name}' for name in nodes)


def test_the_instance_mask_detector_is_the_default():
    sequencer = by_name(launch.graph(CONFIGURATION, NS, '/engines', STREAM))[
        'instance_pose_sequencer']['parameters']
    assert sequencer['detector_kind'] == 'instance_masks'


# OD-477 N1: the warm-start thresholds of the component (with a reuse policy).
WARM = {'crop_side': 64, 'max_reuse': 3, 'prior_age_enabled': True, 'prior_max_age_s': 30,
        'prior_iou': 0.85, 'prior_center_px': 4, 'prior_size_ratio': 0.05,
        'unchanged_tol_m': 0.002, 'unchanged_max_fraction': 0.02,
        'small_change_max_fraction': 0.2, 'small_change_max_m': 0.005, 'colour_tol': 0.1,
        'colour_unchanged_max_fraction': 0.02, 'colour_small_change_max_fraction': 0.2,
        'refine_max_translation_m': 0.01, 'refine_max_rotation_deg': 10}


def test_a_reuse_policy_adds_one_tracking_node_per_mesh_and_the_warm_settings(mesh_links):
    configuration = copy.deepcopy(CONFIGURATION)
    configuration['reuse_policy'] = 'refine'
    configuration['warm_start'] = WARM
    cap = copy.deepcopy(configuration['workpiece_model']['meshes'][0])
    cap.update(mesh_id='cap', mesh_resource_uri='/models/cap.obj', class_names=['cap'],
               content_digest='sha256:' + 'cd' * 32,
               symmetry={'continuous_axes': ['x'], 'discrete_rotations_xyzw': [[0, 0, 0, 1]]})
    configuration['workpiece_model']['class_names'].append('cap')
    configuration['workpiece_model']['meshes'].append(cap)
    nodes = by_name(launch.graph(configuration, NS, '/engines', STREAM))
    for m, name in enumerate(('marker', 'cap')):
        track = nodes[f'foundationpose_{m}_track']
        assert track['plugin'] == 'nvidia::isaac_ros::foundationpose::FoundationPoseTrackingNode'
        assert track['parameters']['mesh_file_path'] == str(mesh_links / f'{name}.obj')
        assert ('tracking/pose_input', f'{NS}/native/mesh_{m}/track/seed') in track['remappings']
        assert ('tracking/output', f'{NS}/native/mesh_{m}/track/pose') in track['remappings']
        refine = nodes[f'foundationpose_{m}_track_refine']['parameters']
        assert refine['engine_file_path'] == '/engines/foundationpose_refine.plan'
        assert refine['max_batch_size'] == 1
    sequencer = nodes['instance_pose_sequencer']['parameters']
    assert sequencer['warm_start'] is True
    assert sequencer['prior_iou'] == 0.85 and sequencer['crop_side'] == 64
    assert sequencer['refine_max_rotation_rad'] == pytest.approx(0.17453292519943295)
    # Per mesh: continuous axes (3 flags each) and the discrete rotations by count.
    assert sequencer['refine_continuous_axes'] == [False, False, False, True, False, False]
    assert sequencer['refine_discrete_counts'] == [2, 1]
    assert sequencer['refine_discrete_rotations'] == [0.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0, 0.0,
                                                      0.0, 0.0, 0.0, 1.0]
    assert f'{NS}/foundationpose_1_track' in sequencer['expected_nodes']


def test_a_mesh_without_a_digest_is_refused():
    configuration = copy.deepcopy(CONFIGURATION)
    del configuration['workpiece_model']['meshes'][0]['content_digest']
    with pytest.raises(KeyError):
        launch.graph(configuration, NS, '/engines', STREAM)


def test_invalid_configuration_starts_only_the_status_sequencer(tmp_path):
    settings = tmp_path / 'settings.json'
    settings.write_text('{invalid', encoding='utf-8')
    nodes = launch.configured_graph(str(settings), NS, '/engines')
    assert [entry['name'] for entry in nodes] == ['instance_pose_sequencer']
    assert nodes[0]['parameters']['configuration_error']


def test_stream_initialization_failure_reaches_the_status_sequencer(tmp_path, monkeypatch):
    settings = tmp_path / 'settings.json'
    settings.write_text(json.dumps(CONFIGURATION), encoding='utf-8')

    def fail_read(topics, namespace):
        assert topics == CONFIGURATION['camera']['topics']
        assert namespace == NS
        raise RuntimeError('camera stream context failed')

    monkeypatch.setattr(launch, 'read_camera_stream', fail_read)
    nodes = launch.configured_graph(str(settings), NS, '/engines')
    assert [entry['name'] for entry in nodes] == ['instance_pose_sequencer']
    assert nodes[0]['parameters']['configuration_error'] == 'camera stream context failed'


def test_stream_read_reports_awaiting_camera_before_waiting_for_both_inputs(monkeypatch):
    import rclpy
    import rclpy.executors
    from manyforge_perception_interfaces.msg import ProviderStatus
    from rclpy.qos import DurabilityPolicy

    events = []
    callbacks = {}
    context = SimpleNamespace(ok=lambda: True)
    topics = CONFIGURATION['camera']['topics']

    class Node:
        def create_publisher(self, message_type, topic, qos):
            assert message_type is ProviderStatus
            assert topic == 'status'
            assert qos.durability == DurabilityPolicy.TRANSIENT_LOCAL
            return SimpleNamespace(publish=lambda status: events.append(('status', status.state)))

        def create_subscription(self, _message_type, topic, callback, _qos):
            callbacks[topic] = callback

        def destroy_node(self):
            events.append('destroy_node')

    node = Node()
    captures = iter([
        (topics['color_camera_info'], SimpleNamespace(width=640, height=480)),
        (topics['depth_image'], SimpleNamespace(encoding='32FC1')),
    ])

    class Executor:
        def __init__(self, *, context):
            assert context.ok()

        def add_node(self, attached):
            assert attached is node

        def spin_once(self):
            topic, message = next(captures)
            events.append(topic)
            callbacks[topic](message)

        def shutdown(self):
            events.append('shutdown_executor')

    def create_node(_name, *, namespace, context):
        assert namespace == NS
        assert context.ok()
        return node

    monkeypatch.setattr(rclpy.context, 'Context', lambda: context)
    monkeypatch.setattr(rclpy, 'init', lambda **_kwargs: None)
    monkeypatch.setattr(rclpy, 'create_node', create_node)
    monkeypatch.setattr(rclpy, 'try_shutdown', lambda **_kwargs: events.append('shutdown_context'))
    monkeypatch.setattr(rclpy.executors, 'SingleThreadedExecutor', Executor)

    assert launch.read_camera_stream(topics, NS) == {
        'width': 640, 'height': 480, 'depth_encoding': '32FC1',
    }
    assert events == [
        ('status', ProviderStatus.AWAITING_CAMERA), topics['color_camera_info'], topics['depth_image'],
        'shutdown_executor', 'destroy_node', 'shutdown_context',
    ]


def test_unknown_detector_kind_is_refused():
    configuration = copy.deepcopy(CONFIGURATION)
    configuration['isaac_ros']['detector']['kind'] = 'unknown'
    with pytest.raises(ValueError, match='unknown detector kind'):
        launch.graph(configuration, NS, '/engines', STREAM)


def test_a_mesh_without_symmetry_passes_no_empty_list_to_the_launch(mesh_links):
    configuration = copy.deepcopy(CONFIGURATION)
    configuration['workpiece_model']['meshes'][0]['symmetry'] = {}
    nodes = by_name(launch.graph(configuration, NS, '/engines', STREAM))
    parameters = nodes['foundationpose_0']['parameters']
    assert parameters['symmetry_axes'] == []
    passed = launch.launch_parameters(parameters)
    assert parameters.keys() - passed.keys() == {'symmetry_axes'}
