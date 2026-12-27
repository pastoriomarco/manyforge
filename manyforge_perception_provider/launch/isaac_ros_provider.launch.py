# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
"""Start the Isaac ROS provider (N1 graph) of one ManyForge perception component.

ros2 launch manyforge_perception_provider isaac_ros_provider.launch.py
    namespace:=<ns> component_id:=<id> configuration_file:=<file> engine_dir:=<dir>

The OD-344 container starter runs it in the perception container (the slim
Isaac ROS image) on the `isaac` and `real` lanes. Every graph value comes from
`configuration_file`, the component's compiled configuration (spec 430 §3.2,
its camera's settings included) as canonical JSON; the engines are the ones
Prepare built into `engine_dir`. No tuning argument exists. The camera's image size and
depth encoding are read from its stream at start (its first colour camera_info and
depth image), before the graph is composed (no configuration field holds them).

The detector is RF-DETR-Seg with the ManyForge instance-mask decoder (`kind:
instance_masks`, default) or a box detector (`kind: boxes`, YOLOv8 letterboxed;
each rectangle is the instance mask; OD-472 X2).

One component_container_mt, all nodes in <ns>, request-driven (BIN_PICKING_PHASE2_PLAN
§4.3): the sequencer publishes one camera frame per request into the detector
chain (crop/resize -> tensor -> normalise -> RF-DETR-Seg TensorRT, one chain per
placement of the image fit) -> the ManyForge decoder; then one masked frame per
instance into the FoundationPose node of the class's mesh (OD-469 P2-5), each
with its own refine/score TensorRT nodes. Between requests only the camera
subscription runs. FoundationPose's TF output stays inside the namespace: the
cell TF is ManyForge's.

"""

from __future__ import annotations

import json
import math
import os

from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, EmitEvent, OpaqueFunction
from launch.events import Shutdown
from launch.substitutions import LaunchConfiguration

# The container starter's command (OD-344, P2-E): the component's namespace, id,
# its configuration (canonical JSON, the Mock provider's file) and the engine
# folder Prepare filled (manyforge_build_engines: <engine_dir>/<engine id>.plan).
ARGUMENTS = ('namespace', 'component_id', 'configuration_file', 'engine_dir')
CONTAINER = 'perception_components'
SEQUENCER = 'instance_pose_sequencer'
PROVIDER = 'manyforge_perception_provider'
SEQUENCER_PLUGIN = 'manyforge::perception::InstancePoseSequencer'
IMAGENET_MEAN = [0.485, 0.456, 0.406]
IMAGENET_STD = [0.229, 0.224, 0.225]
IMAGE = 'nvidia::isaac_ros::image_proc::'
TENSOR = 'nvidia::isaac_ros::dnn_inference::'
# FoundationPose's refine and score networks (Isaac ROS 5.x node contract).
FP_INPUTS = ['input_tensor1', 'input_tensor2']
FP_BINDINGS = ['input1', 'input2']
FP_REFINE_BATCH = 42
FP_SCORE_BATCH = 252
# The tracking refiner (warm start, OD-477 N1) takes one seeded pose at a time.
FP_TRACK_REFINE_BATCH = 1
# The activation's raw artifact store, mounted read-only by the starter
# (OD-477 N2), and where its meshes are linked under their authored extension.
MESH_STORE = '/manyforge/meshes'
MESH_LINKS = '/tmp/manyforge-meshes'


def tile_rects(width: int, height: int, min_overlap: float = 0.1) -> list[tuple[int, int, int, int]]:
    """decode_rfdetr_seg.tile_rects, as the C++ decoder computes them."""
    side, length = min(width, height), max(width, height)
    if length == side:
        return [(0, 0, side, side)]
    overlap = int(math.ceil(min_overlap * side))
    count = max(2, int(math.ceil((length - overlap) / (side - overlap))))
    starts = [int(round(i * (length - side) / (count - 1))) for i in range(count)]
    return [(s, 0, side, side) if width >= height else (0, s, side, side) for s in starts]


def placements(fit: str, width: int, height: int) -> list[tuple[int, int, int, int]]:
    if fit == 'stretch':
        return [(0, 0, width, height)]
    if fit == 'center_crop':
        side = min(width, height)
        return [((width - side) // 2, (height - side) // 2, side, side)]
    if fit == 'tiles':
        return tile_rects(width, height)
    raise ValueError(f'unknown detector fit {fit!r}')


def symmetry_axes(symmetry: dict) -> list[str]:
    """The workpiece symmetry as FoundationPose `symmetry_axes` tokens ("x_full", "z_180").

    Continuous axes map to `<axis>_full`; a discrete rotation must be the identity
    or a rotation by 360/n degrees about x, y or z (FoundationPose's only form).
    """
    tokens = [f'{axis}_full' for axis in sorted(symmetry.get('continuous_axes', []))]
    for x, y, z, w in symmetry.get('discrete_rotations_xyzw', []):
        norm = math.sqrt(x * x + y * y + z * z + w * w)
        x, y, z, w = x / norm, y / norm, z / norm, w / norm
        if abs(abs(w) - 1.0) < 1e-9:
            continue
        axis = [name for name, value in zip('xyz', (x, y, z)) if abs(value) > 1e-9]
        if len(axis) != 1:
            raise ValueError('a discrete symmetry must rotate about x, y or z')
        degrees = math.degrees(2.0 * math.acos(min(1.0, abs(w))))
        if abs(360.0 / degrees - round(360.0 / degrees)) > 1e-6:
            raise ValueError('a discrete symmetry must be a rotation by 360/n degrees')
        tokens.append(f'{axis[0]}_{int(round(degrees))}')
    return sorted(set(tokens))


def mesh_file(entry: dict, mesh_store: str, links: str) -> str:
    """The workpiece mesh the activation captured, by its content digest (OD-477 N2).

    The starter mounts the activation's raw artifact store read-only at
    `mesh_store` (`<hex>.blob` per digest); the mesh is read from there, never
    from `mesh_resource_uri` (a project path the container does not see), so a
    mesh changed behind the same name is another digest. The readers
    (FoundationPose, the flip check) take the format from the file name, so a
    link in `links` gives the blob the authored file's extension.
    """
    algorithm, _, hex_digest = entry['content_digest'].partition(':')
    if algorithm != 'sha256' or len(hex_digest) != 64:
        raise ValueError(f"mesh {entry['mesh_id']!r} has no sha256 content digest")
    extension = os.path.splitext(entry['mesh_resource_uri'])[1].lower()
    link = os.path.join(links, f"{entry['mesh_id']}{extension}")
    os.makedirs(links, exist_ok=True)
    if os.path.lexists(link):
        os.remove(link)
    os.symlink(f'{mesh_store}/{hex_digest}.blob', link)
    return link


def workpiece_meshes(configuration: dict, mesh_store: str | None = None,
                     links: str | None = None) -> tuple[str, str, int, list[dict]]:
    """(model_id, model_revision, class count, meshes) of the workpiece model.

    Shape owned by slice P2-D (OD-469 P2-5): `workpiece_model.class_names` is
    the detector's class list (Detection.class_id indexes it); `meshes` is
    ordered, one FoundationPose node per entry (mesh index = position), and
    every class is listed by exactly one mesh (the compiler checks it). Each
    mesh file is the captured one, by digest (`mesh_file`).
    """
    model = configuration['workpiece_model']
    names = model['class_names']
    meshes = []
    for entry in model['meshes']:
        meshes.append({
            'path': mesh_file(entry, mesh_store or MESH_STORE, links or MESH_LINKS),
            'symmetry': entry['symmetry'],
            'classes': sorted(names.index(name) for name in entry['class_names']),
            'symmetry_axes': symmetry_axes(entry['symmetry']),
            'flip_check': entry.get('flip_check'),
        })
    return model['model_id'], model['model_revision'], len(names), meshes


def warm_parameters(warm: dict | None, meshes: list[dict]) -> dict:
    """The sequencer's warm-start parameters (OD-472 X1, OD-477 N1): `warm_start` false
    without a reuse policy; else the component's thresholds and, per mesh (the
    refinement is accepted symmetry-aware near its own prior), the continuous symmetry
    axes (3 flags per mesh) and the discrete rotations (xyzw, `refine_discrete_counts`
    per mesh)."""
    if warm is None:
        return {'warm_start': False}
    axes, rotations, counts = [], [], []
    for mesh in meshes:
        continuous = mesh['symmetry'].get('continuous_axes', [])
        axes += [name in continuous for name in 'xyz']
        listed = mesh['symmetry'].get('discrete_rotations_xyzw', [])
        rotations += [float(value) for rotation in listed for value in rotation]
        counts.append(len(listed))
    return {
        'warm_start': True,
        'crop_side': int(warm['crop_side']), 'max_reuse': int(warm['max_reuse']),
        'prior_age_enabled': bool(warm['prior_age_enabled']),
        'prior_max_age_s': float(warm['prior_max_age_s']),
        'prior_iou': float(warm['prior_iou']), 'prior_center_px': float(warm['prior_center_px']),
        'prior_size_ratio': float(warm['prior_size_ratio']),
        'unchanged_tol_m': float(warm['unchanged_tol_m']),
        'unchanged_max_fraction': float(warm['unchanged_max_fraction']),
        'small_change_max_fraction': float(warm['small_change_max_fraction']),
        'small_change_max_m': float(warm['small_change_max_m']),
        'colour_tol': float(warm['colour_tol']),
        'colour_unchanged_max_fraction': float(warm['colour_unchanged_max_fraction']),
        'colour_small_change_max_fraction': float(warm['colour_small_change_max_fraction']),
        'refine_max_translation_m': float(warm['refine_max_translation_m']),
        'refine_max_rotation_rad': math.radians(float(warm['refine_max_rotation_deg'])),
        'refine_continuous_axes': axes, 'refine_discrete_rotations': rotations,
        'refine_discrete_counts': counts,
    }


def camera_settings(configuration: dict, stream: dict) -> dict:
    """The referenced camera component's topics (OD-471 F5, slice P2-F) with what its
    stream says (`stream`: `width` and `height` of its colour camera_info, the depth
    image's `encoding`: 16UC1 millimetres or 32FC1 metres; read once at start by
    `read_camera_stream`).

    The one place that reads the camera shape from the compiled configuration
    (`camera = {component_id, optical_frame, topics}`; the host made the topics
    absolute).
    """
    topics = configuration['camera']['topics']
    if stream['depth_encoding'] not in ('16UC1', '32FC1'):
        raise ValueError(f"unsupported depth encoding {stream['depth_encoding']!r}")
    return {'image_topic': topics['color_image'], 'camera_info_topic': topics['color_camera_info'],
            'depth_topic': topics['depth_image'], 'width': int(stream['width']),
            'height': int(stream['height']), 'depth_encoding': stream['depth_encoding']}


def read_camera_stream(topics: dict, namespace: str) -> dict:
    """The camera's image size and depth encoding, from its first colour camera_info
    and depth image (no configuration field holds them, OD-471 F5).

    Startup only, before the graph is composed: the decoder, the crop nodes and
    the flip check are sized from them. Prepare observes AWAITING_CAMERA
    until the sequencer publishes its status, or the container is stopped.
    """
    import rclpy
    from manyforge_perception_interfaces.msg import ProviderStatus
    from rclpy.context import Context
    from rclpy.executors import ExternalShutdownException, SingleThreadedExecutor
    from rclpy.qos import DurabilityPolicy, QoSProfile, ReliabilityPolicy, qos_profile_sensor_data
    from rclpy.signals import SignalHandlerOptions
    from sensor_msgs.msg import CameraInfo, Image

    context = Context()
    rclpy.init(args=[], context=context, signal_handler_options=SignalHandlerOptions.ALL)
    node = None
    executor = None
    try:
        node = rclpy.create_node('perception_camera_stream_read', namespace=namespace, context=context)
        executor = SingleThreadedExecutor(context=context)
        executor.add_node(node)
        latched = QoSProfile(depth=1, reliability=ReliabilityPolicy.RELIABLE,
                             durability=DurabilityPolicy.TRANSIENT_LOCAL)
        status = node.create_publisher(ProviderStatus, 'status', latched)
        status.publish(ProviderStatus(state=ProviderStatus.AWAITING_CAMERA))
        seen = {}
        node.create_subscription(
            CameraInfo, topics['color_camera_info'],
            lambda message: seen.setdefault('info', (message.width, message.height)),
            qos_profile_sensor_data)
        node.create_subscription(
            Image, topics['depth_image'],
            lambda message: seen.setdefault('encoding', message.encoding),
            qos_profile_sensor_data)
        try:
            while context.ok() and len(seen) < 2:
                executor.spin_once()
        except ExternalShutdownException:
            pass
        if len(seen) < 2:
            raise RuntimeError('stopped before the camera streamed')
        width, height = seen['info']
        return {'width': width, 'height': height, 'depth_encoding': seen['encoding']}
    finally:
        if executor is not None:
            executor.shutdown()
        if node is not None:
            node.destroy_node()
        rclpy.try_shutdown(context=context)


def launch_parameters(parameters: dict) -> dict:
    """The parameters a launch can pass: it refuses an empty list, which every node here has as its default."""
    return {name: value for name, value in parameters.items() if value != []}


def node(name, package, plugin, parameters, remappings=()):
    return {'name': name, 'package': package, 'plugin': plugin,
            'parameters': parameters, 'remappings': list(remappings)}


def trt(name, engine, inputs, input_bindings, outputs, output_bindings, source, sink, batch=None):
    parameters = {'engine_file_path': engine, 'input_tensor_names': inputs,
                  'input_binding_names': input_bindings, 'output_tensor_names': outputs,
                  'output_binding_names': output_bindings, 'force_engine_update': False,
                  'verbose': False}
    if batch is not None:
        parameters['max_batch_size'] = batch
    return node(name, 'isaac_ros_tensor_rt', TENSOR + 'TensorRTNode', parameters,
                [('tensor_pub', source), ('tensor_sub', sink)])


def mask_detector(detector: dict, engine: str, width: int, height: int, class_count: int,
                  topic) -> list[dict]:
    """RF-DETR-Seg (`kind: instance_masks`): one encoder chain and one TensorRT node per
    placement of the image fit, then the ManyForge decoder (instance masks)."""
    net_w, net_h = detector['input_width'], detector['input_height']
    nodes = []
    rects = placements(detector['fit'], width, height)
    for t, (x, y, w, h) in enumerate(rects):
        p = f'detector_{t}'
        image, info = topic('native/detect/image'), topic('native/detect/camera_info')
        if (x, y, w, h) != (0, 0, width, height):
            nodes.append(node(f'{p}_crop', 'isaac_ros_image_proc', IMAGE + 'CropNode', {
                'input_width': width, 'input_height': height, 'crop_width': w,
                'crop_height': h, 'roi_top_left_x': x, 'roi_top_left_y': y,
                'crop_mode': 'BBOX'},
                [('image', image), ('camera_info', info), ('crop/image', topic(f'{p}/crop/image')),
                 ('crop/camera_info', topic(f'{p}/crop/camera_info'))]))
            image, info = topic(f'{p}/crop/image'), topic(f'{p}/crop/camera_info')
        nodes += [
            node(f'{p}_resize', 'isaac_ros_image_proc', IMAGE + 'ResizeNode', {
                'output_width': net_w, 'output_height': net_h, 'keep_aspect_ratio': False,
                'disable_padding': False},
                [('image', image), ('camera_info', info),
                 ('resize/image', topic(f'{p}/resize/image')),
                 ('resize/camera_info', topic(f'{p}/resize/camera_info'))]),
            *tensor_chain(p, net_w, net_h, IMAGENET_MEAN, IMAGENET_STD, topic),
            trt(f'{p}_tensor_rt', engine, ['input'], ['input'],
                ['dets', 'labels', 'masks'], ['dets', 'labels', 'masks'],
                topic(f'{p}/input'), topic(f'{p}/output')),
        ]
    nodes.append(node('rfdetr_seg_decoder', 'manyforge_perception_provider',
                      'manyforge::perception::RfDetrSegDecoderNode', {
                          'image_width': width, 'image_height': height,
                          'input_width': net_w, 'input_height': net_h,
                          'num_classes': class_count, 'fit': detector['fit'],
                          'score_threshold': float(detector['score_threshold'])},
                      [(f'tensor_{t}', topic(f'detector_{t}/output')) for t in range(len(rects))]
                      + [('instances', topic('native/detections')),
                         ('configuration_invalid', topic('native/configuration_invalid'))]))
    return nodes


def box_detector(detector: dict, engine: str, class_count: int, topic) -> list[dict]:
    """A box detector (`kind: boxes`, OD-472 X2; YOLOv8, as NVIDIA's
    isaac_ros_dnn_image_encoder): the image letterboxed into the square input (the
    compiler requires `fit: letterbox` and a square input), one TensorRT node, the
    YOLOv8 decoder (boxes, Detection2DArray). The sequencer maps the boxes back
    (SourceBox) and uses each rectangle as the instance mask."""
    side = detector['input_width']
    p = 'detector_0'
    return [
        node(f'{p}_resize', 'isaac_ros_image_proc', IMAGE + 'ResizeNode', {
            'output_width': side, 'output_height': side, 'keep_aspect_ratio': True,
            'disable_padding': False},
            [('image', topic('native/detect/image')),
             ('camera_info', topic('native/detect/camera_info')),
             ('resize/image', topic(f'{p}/resize/image')),
             ('resize/camera_info', topic(f'{p}/resize/camera_info'))]),
        *tensor_chain(p, side, side, [0.0, 0.0, 0.0], [1.0, 1.0, 1.0], topic),
        trt(f'{p}_tensor_rt', engine, ['input'], ['images'], ['output_tensor'], ['output0'],
            topic(f'{p}/input'), topic(f'{p}/output')),
        node('yolov8_decoder', 'isaac_ros_yolov8', 'nvidia::isaac_ros::yolov8::YoloV8DecoderNode',
             {'confidence_threshold': float(detector['score_threshold']), 'nms_threshold': 0.45,
              'num_classes': class_count},
             [('tensor_sub', topic(f'{p}/output')),
              ('detections_output', topic('native/detections'))]),
    ]


def tensor_chain(p: str, net_w: int, net_h: int, mean, stddev, topic) -> list[dict]:
    """Resized image -> rgb8 -> normalised NCHW tensor `input` (both detector kinds)."""
    return [
        node(f'{p}_format', 'isaac_ros_image_proc', IMAGE + 'ImageFormatConverterNode', {
            'image_width': net_w, 'image_height': net_h, 'encoding_desired': 'rgb8'},
            [('image_raw', topic(f'{p}/resize/image')), ('image', topic(f'{p}/rgb'))]),
        node(f'{p}_to_tensor', 'isaac_ros_tensor_proc', TENSOR + 'ImageToTensorNode',
             {'scale': True, 'tensor_name': 'image'},
             [('image', topic(f'{p}/rgb')), ('tensor', topic(f'{p}/image_tensor'))]),
        node(f'{p}_normalize', 'isaac_ros_tensor_proc', TENSOR + 'ImageTensorNormalizeNode',
             {'mean': mean, 'stddev': stddev, 'input_tensor_name': 'image',
              'output_tensor_name': 'image'},
             [('tensor', topic(f'{p}/image_tensor')),
              ('normalized_tensor', topic(f'{p}/normalized_tensor'))]),
        node(f'{p}_planar', 'isaac_ros_tensor_proc', TENSOR + 'InterleavedToPlanarNode',
             {'input_tensor_shape': [net_h, net_w, 3]},
             [('interleaved_tensor', topic(f'{p}/normalized_tensor')),
              ('planar_tensor', topic(f'{p}/planar_tensor'))]),
        node(f'{p}_reshape', 'isaac_ros_tensor_proc', TENSOR + 'ReshapeNode', {
            'output_tensor_name': 'input', 'input_tensor_layout': 'CHW',
            'output_tensor_layout': 'NCHW', 'input_tensor_shape': [3, net_h, net_w],
            'output_tensor_shape': [1, 3, net_h, net_w]},
            [('tensor', topic(f'{p}/planar_tensor')),
             ('reshaped_tensor', topic(f'{p}/input'))]),
    ]


def graph(configuration: dict, namespace: str, engine_dir: str, stream: dict,
          mesh_store: str | None = None, links: str | None = None) -> list[dict]:
    """The N1 graph's composable nodes (name, plugin, parameters, remappings) in <namespace>;
    `stream` is what the camera's stream says (read_camera_stream); the meshes are the
    captured ones in `mesh_store`, linked in `links` (workpiece_meshes)."""
    if not namespace.startswith('/'):
        raise ValueError('namespace must be an absolute ROS name')
    isaac = configuration['isaac_ros']
    camera = camera_settings(configuration, stream)
    detector, fp = isaac['detector'], isaac['foundationpose']
    engines = {entry['id']: f"{engine_dir}/{entry['id']}.plan" for entry in configuration['engines']}
    width, height = camera['width'], camera['height']
    model_id, model_revision, class_count, meshes = workpiece_meshes(configuration, mesh_store,
                                                                     links)
    # OD-472 X1, OD-477 N1: the warm-start thresholds, only with a reuse policy (the
    # compiler requires them then); without, no cache and no tracking nodes.
    warm = (configuration['warm_start'] if configuration.get('reuse_policy', 'none') != 'none'
            else None)

    def topic(name):
        return f'{namespace}/{name}'

    nodes = []
    # Depth goes to the sequencer as the camera publishes it (RealSense 16UC1
    # millimetres, Isaac Sim 32FC1 metres); the sequencer converts it to metres
    # once per request, so between requests no node of this graph runs.

    # Detector (OD-472 X2): RF-DETR-Seg instance masks (default) or a box detector.
    detector_kind = detector.get('kind', 'instance_masks')
    if detector_kind == 'boxes':
        nodes += box_detector(detector, engines['detector'], class_count, topic)
    elif detector_kind == 'instance_masks':
        nodes += mask_detector(detector, engines['detector'], width, height, class_count, topic)
    else:
        raise ValueError(f'unknown detector kind {detector_kind!r}')

    # One FoundationPose node per mesh, each with its refine and score engines.
    for m, mesh in enumerate(meshes):
        p = f'foundationpose_{m}'
        nodes += [
            trt(f'{p}_refine', engines['foundationpose_refine'], FP_INPUTS, FP_BINDINGS,
                ['output_tensor1', 'output_tensor2'], ['output1', 'output2'],
                topic(f'{p}/refine/tensor_pub'), topic(f'{p}/refine/tensor_sub'), FP_REFINE_BATCH),
            trt(f'{p}_score', engines['foundationpose_score'], FP_INPUTS, FP_BINDINGS,
                ['output_tensor'], ['output1'],
                topic(f'{p}/score/tensor_pub'), topic(f'{p}/score/tensor_sub'), FP_SCORE_BATCH),
            node(p, 'isaac_ros_foundationpose',
                 'nvidia::isaac_ros::foundationpose::FoundationPoseNode', {
                     'mesh_file_path': mesh['path'], 'symmetry_axes': mesh['symmetry_axes'],
                     'refine_iterations': fp['refine_iterations'],
                     'refine_input_tensor_names': FP_INPUTS,
                     'score_input_tensor_names': FP_INPUTS},
                 [('pose_estimation/image', topic(f'native/mesh_{m}/image')),
                  ('pose_estimation/depth_image', topic(f'native/mesh_{m}/depth')),
                  ('pose_estimation/camera_info', topic(f'native/mesh_{m}/camera_info')),
                  ('pose_estimation/segmentation', topic(f'native/mesh_{m}/mask')),
                  ('pose_estimation/output', topic(f'native/mesh_{m}/pose')),
                  ('pose_estimation/pose_matrix_output', topic(f'native/mesh_{m}/matrix')),
                  ('refine/tensor_pub', topic(f'{p}/refine/tensor_pub')),
                  ('refine/tensor_sub', topic(f'{p}/refine/tensor_sub')),
                  ('score/tensor_pub', topic(f'{p}/score/tensor_pub')),
                  ('score/tensor_sub', topic(f'{p}/score/tensor_sub')),
                  ('/tf', topic(f'{p}/tf'))]),
        ]
        # Warm start (OD-472 X1, OD-477 N1): only with a reuse policy, one
        # FoundationPose tracking node per mesh refines a pose seeded with the
        # instance's prior (`tracking/pose_input`, the prior's pose matrix), with
        # its own single-batch refine engine (as the phase-1 graph).
        if warm is not None:
            nodes += [
                trt(f'{p}_track_refine', engines['foundationpose_refine'], FP_INPUTS,
                    FP_BINDINGS, ['output_tensor1', 'output_tensor2'], ['output1', 'output2'],
                    topic(f'{p}/track_refine/tensor_pub'), topic(f'{p}/track_refine/tensor_sub'),
                    FP_TRACK_REFINE_BATCH),
                node(f'{p}_track', 'isaac_ros_foundationpose',
                     'nvidia::isaac_ros::foundationpose::FoundationPoseTrackingNode', {
                         'mesh_file_path': mesh['path'],
                         'refine_input_tensor_names': FP_INPUTS},
                     [('tracking/image', topic(f'native/mesh_{m}/track/image')),
                      ('tracking/depth_image', topic(f'native/mesh_{m}/track/depth')),
                      ('tracking/camera_info', topic(f'native/mesh_{m}/track/camera_info')),
                      ('tracking/pose_input', topic(f'native/mesh_{m}/track/seed')),
                      ('tracking/output', topic(f'native/mesh_{m}/track/pose')),
                      ('tracking/pose_matrix_output', topic(f'native/mesh_{m}/track/matrix')),
                      ('tracking_refine/tensor_pub', topic(f'{p}/track_refine/tensor_pub')),
                      ('tracking_refine/tensor_sub', topic(f'{p}/track_refine/tensor_sub')),
                      ('/tf', topic(f'{p}_track/tf'))]),
            ]

    class_mesh = [0] * class_count
    for m, mesh in enumerate(meshes):
        for class_id in mesh['classes']:
            class_mesh[class_id] = m
    ambiguities, enabled, accept = [], [], []
    for mesh in meshes:
        check = mesh['flip_check']
        enabled.append(check is not None)
        accept.append(float(check['accept_score']) if check else 0.0)
        ambiguity = (check or {}).get('ambiguity')
        ambiguities += ([float(v) for v in ambiguity['axis']] + [float(ambiguity['angle_deg'])]
                        + [float(v) for v in ambiguity['point']]) if ambiguity else [0.0] * 7
    sequencer = node(SEQUENCER, PROVIDER, SEQUENCER_PLUGIN, {
                         'component_container': topic(CONTAINER),
                         'model_id': model_id, 'model_revision': model_revision,
                         'settle_frames': isaac.get('settle_frames', 0),
                         'capture_wait_s': float(configuration['camera']['stream_budget_s']),
                         'image_width': width, 'image_height': height,
                         'detector_kind': detector_kind,
                         'detector_input_side': detector['input_width'],
                         'mesh_count': len(meshes), 'class_mesh': class_mesh,
                         'mesh_files': [mesh['path'] for mesh in meshes],
                         'flip_check_enabled': enabled, 'flip_check_accept_scores': accept,
                         'flip_check_ambiguities': ambiguities,
                         'flip_check_depth_tolerance_m': float(
                             isaac.get('flip_check_depth_tolerance_m', 0.002))},
                     [('camera/image', camera['image_topic']),
                      ('camera/depth', camera['depth_topic']),
                      ('camera/camera_info', camera['camera_info_topic'])])
    sequencer['parameters'].update(warm_parameters(warm, meshes))
    nodes.append(sequencer)
    sequencer['parameters']['expected_nodes'] = sorted(
        f"{namespace}/{entry['name']}" for entry in nodes)
    return nodes


def configured_graph(configuration_file: str, namespace: str, engine_dir: str) -> list[dict]:
    try:
        with open(configuration_file, encoding='utf-8') as handle:
            configuration = json.load(handle)
        stream = read_camera_stream(configuration['camera']['topics'], namespace)
        return graph(configuration, namespace, engine_dir, stream)
    except (OSError, KeyError, TypeError, ValueError, ZeroDivisionError, RuntimeError) as error:
        # OD-477: the sequencer publishes the typed status and remains available to Prepare.
        return [node(SEQUENCER, PROVIDER, SEQUENCER_PLUGIN, {
            'configuration_error': str(error),
        })]


def launch_setup(context, *args, **kwargs):
    from launch_ros.actions import ComposableNodeContainer
    from launch_ros.descriptions import ComposableNode

    values = {name: LaunchConfiguration(name).perform(context) for name in ARGUMENTS}
    namespace = values['namespace']
    descriptions = [
        ComposableNode(name=entry['name'], namespace=namespace, package=entry['package'],
                       plugin=entry['plugin'], parameters=[launch_parameters(entry['parameters'])],
                       remappings=entry['remappings'],
                       extra_arguments=[{'use_intra_process_comms': True}])
        for entry in configured_graph(values['configuration_file'], namespace, values['engine_dir'])]
    return [ComposableNodeContainer(
        name=CONTAINER, namespace=namespace, package='rclcpp_components',
        executable='component_container_mt', composable_node_descriptions=descriptions,
        output='screen',
        on_exit=EmitEvent(event=Shutdown(reason='perception_components exited')))]


def generate_launch_description() -> LaunchDescription:
    return LaunchDescription([
        *(DeclareLaunchArgument(name) for name in ARGUMENTS),
        OpaqueFunction(function=launch_setup),
    ])
