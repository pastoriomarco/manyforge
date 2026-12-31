# Copyright 2026 Marco Pastorio
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""
The real sequencer's action with stand-ins for the decoder and FoundationPose.

The empty standard container is started first; the test answers the
construction read itself, then loads the real sequencer with LoadNode. The
stand-ins publish what the RF-DETR-Seg decoder and one FoundationPose node per
mesh publish; nothing here runs inference or the flip check (no GPU: every
mesh has the check off).
"""

from array import array
import struct
import time
import unittest

from action_msgs.msg import GoalStatus
from composition_interfaces.srv import ListNodes, LoadNode
from isaac_ros_tensor_msgs.msg import TensorList
from launch import LaunchDescription
from launch_ros.actions import ComposableNodeContainer
import launch_testing
from manyforge_perception_interfaces.action import EstimateInstances
from manyforge_perception_interfaces.msg import InstanceMask, InstanceMasks, ProviderStatus
import pytest
import rclpy
from rclpy.action import ActionClient
from rclpy.parameter import Parameter
from rclpy.qos import qos_profile_sensor_data, QoSDurabilityPolicy, QoSProfile
from sensor_msgs.msg import CameraInfo, Image
from std_msgs.msg import Bool, UInt32
# TensorList's element type since Isaac ROS 5.0 (no isaac_ros_tensor_msgs/Tensor).
from tensor_msgs.msg import ExperimentalTensor as Tensor
from vision_msgs.msg import Detection3D, Detection3DArray, ObjectHypothesisWithPose

NAMESPACE = '/bin_camera'
NODES = ['/bin_camera/instance_pose_sequencer', '/bin_camera/rfdetr_seg_decoder',
         '/bin_camera/foundationpose_0', '/bin_camera/foundationpose_1']


# As the provider launch derives them from the Deployment configuration.
VALUES = {
    'component_container': '/standin_construction', 'expected_nodes': NODES,
    'model_id': 'markers', 'model_revision': 'r1', 'settle_frames': 0, 'capture_wait_s': 2.0,
    'image_width': 4, 'image_height': 2, 'detector_kind': 'instance_masks', 'mesh_count': 2, 'class_mesh': [0, 1, 1],
    'mesh_files': ['capped.obj', 'cap.obj'], 'flip_check_enabled': [True, False],
    'flip_check_accept_scores': [0.0, 0.0], 'flip_check_ambiguities': [0.0] * 14}


@pytest.mark.launch_test
def generate_test_description():
    container = ComposableNodeContainer(
        name='action_fixture', namespace='', package='rclcpp_components',
        executable='component_container_mt', output='screen',
        composable_node_descriptions=[])
    # The sequencer's own plugin: a process that loaded the fixture, which links
    # the sequencer's library, cannot load that library as a plugin again.
    plugin_container = ComposableNodeContainer(
        name='plugin_container', namespace='', package='rclcpp_components',
        executable='component_container_mt', output='screen',
        composable_node_descriptions=[])
    return LaunchDescription([container, plugin_container, launch_testing.actions.ReadyToTest()])


class TestActionContract(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        rclpy.init()
        node = cls.node = rclpy.create_node('action_contract_fixture')
        cls.construction = node.create_service(
            ListNodes, '/standin_construction/_container/list_nodes', cls.list_nodes)
        cls.detect_requests = []
        node.create_subscription(Image, NAMESPACE + '/native/detect/image',
                                 cls.detect_requests.append, 10)
        cls.pose_requests = {0: [], 1: []}
        cls.masks = {0: [], 1: []}
        for mesh in (0, 1):
            prefix = f'{NAMESPACE}/native/mesh_{mesh}/'
            node.create_subscription(Image, prefix + 'image', cls.pose_requests[mesh].append, 10)
            node.create_subscription(Image, prefix + 'mask', cls.masks[mesh].append, 10)
        cls.pose_pubs = {m: node.create_publisher(
            Detection3DArray, f'{NAMESPACE}/native/mesh_{m}/pose', 10) for m in (0, 1)}
        cls.matrix_pubs = {m: node.create_publisher(
            TensorList, f'{NAMESPACE}/native/mesh_{m}/matrix', 10) for m in (0, 1)}
        cls.decoder_pub = node.create_publisher(InstanceMasks, NAMESPACE + '/native/detections', 10)
        latched = QoSProfile(depth=1, durability=QoSDurabilityPolicy.TRANSIENT_LOCAL)
        cls.enabled_pub = node.create_publisher(Bool, NAMESPACE + '/enabled', latched)
        cls.check_started = []
        cls.check_held = []
        node.create_subscription(UInt32, NAMESPACE + '/fixture/check_started',
                                 lambda message: cls.check_started.append(message.data), 10)
        node.create_subscription(Bool, NAMESPACE + '/fixture/check_held',
                                 lambda message: cls.check_held.append(message.data), 10)
        cls.hold_check_pub = node.create_publisher(Bool, NAMESPACE + '/fixture/hold_check', 10)
        # The status echo (OD-466 (8), OD-477): accepting, and every message.
        cls.accepting = []
        cls.statuses = []
        node.create_subscription(ProviderStatus, NAMESPACE + '/status', cls.on_status, latched)
        cls.decoder_report_pub = node.create_publisher(
            ProviderStatus, NAMESPACE + '/native/configuration_invalid', latched)
        cls.rgb_pub = node.create_publisher(Image, '/cam/image', qos_profile_sensor_data)
        cls.depth_pub = node.create_publisher(Image, '/cam/depth', qos_profile_sensor_data)
        cls.camera_pub = node.create_publisher(CameraInfo, '/cam/info', qos_profile_sensor_data)
        cls.loader = node.create_client(LoadNode, '/action_fixture/_container/load_node')
        if not cls.loader.wait_for_service(timeout_sec=10.0):
            raise AssertionError('standard fixture container did not appear')
        request = LoadNode.Request()
        request.package_name = 'manyforge_perception_provider'
        request.plugin_name = 'manyforge::perception::test::FixtureFlipSequencer'
        request.node_name = 'instance_pose_sequencer'
        request.node_namespace = NAMESPACE
        request.parameters = [Parameter(name, value=value).to_parameter_msg()
                              for name, value in VALUES.items()]
        request.remap_rules = ['camera/image:=/cam/image', 'camera/depth:=/cam/depth',
                               'camera/camera_info:=/cam/info']
        response = cls.wait(cls.loader.call_async(request))
        if not response.success:
            raise AssertionError(response.error_message)
        cls.action = ActionClient(node, EstimateInstances, NAMESPACE + '/estimate_instances')
        cls.until(lambda: cls.action.server_is_ready())
        cls.capture_counter = 0

    @classmethod
    def tearDownClass(cls):
        cls.action.destroy()
        cls.node.destroy_node()
        rclpy.shutdown()

    @classmethod
    def on_status(cls, message):
        cls.statuses.append(message)
        cls.accepting.append(message.state == ProviderStatus.ACCEPTING)

    @staticmethod
    def list_nodes(_, response):
        response.full_node_names = list(NODES)
        response.unique_ids = list(range(1, len(NODES) + 1))
        return response

    @classmethod
    def until(cls, predicate, timeout=10.0):
        deadline = time.monotonic() + timeout
        while not predicate():
            if time.monotonic() >= deadline:
                raise AssertionError('fixture condition did not arrive')
            rclpy.spin_once(cls.node, timeout_sec=0.02)

    @classmethod
    def wait(cls, future):
        cls.until(future.done)
        return future.result()

    def enable(self, enabled):
        count = len(self.accepting)
        self.enabled_pub.publish(Bool(data=enabled))
        self.until(lambda: len(self.accepting) > count and self.accepting[-1] == enabled)
        if enabled:
            self.until(lambda: all(pub.get_subscription_count() for pub in
                                   (self.rgb_pub, self.depth_pub, self.camera_pub)))

    def goal(self, name, max_posed=0, budget_s=0):
        message = EstimateInstances.Goal()
        message.request_id = name
        message.model_id = 'markers'
        message.model_revision = 'r1'
        message.capture_mode = EstimateInstances.Goal.CAPTURE_NEXT
        message.max_instances = 5
        message.max_posed = max_posed
        message.observation = 7
        message.work_budget.sec = budget_s
        return message

    def send(self, goal, feedback_callback=None):
        return self.wait(self.action.send_goal_async(goal, feedback_callback=feedback_callback))

    def hold_check(self, held):
        count = len(self.check_held)
        self.hold_check_pub.publish(Bool(data=held))
        self.until(lambda: len(self.check_held) > count)
        self.assertEqual(self.check_held[-1], held)

    def capture(self):
        type(self).capture_counter += 1
        rgb = Image()
        rgb.header.stamp.sec = 100 + self.capture_counter
        rgb.header.frame_id = 'camera_color_optical_frame'
        rgb.width, rgb.height, rgb.step, rgb.encoding = 4, 2, 12, 'rgb8'
        rgb.data = array('B', [128] * 24)
        depth = Image()
        depth.header = rgb.header
        depth.width, depth.height, depth.step, depth.encoding = 4, 2, 16, '32FC1'
        depth.data = array('B', struct.pack('<8f', *([1.0] * 8)))
        camera = CameraInfo()
        camera.header = rgb.header
        camera.width, camera.height = 4, 2
        camera.k = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]
        old_count = len(self.detect_requests)
        self.rgb_pub.publish(rgb)
        self.depth_pub.publish(depth)
        self.camera_pub.publish(camera)
        self.until(lambda: len(self.detect_requests) > old_count)
        return rgb.header, self.detect_requests[-1]

    def detections(self, request, instances, failure_reason=0):
        message = InstanceMasks()
        message.header = request.header
        message.width, message.height = 4, 2
        message.failure_reason = failure_reason
        for class_id, score, x in instances:
            instance = InstanceMask()
            instance.class_id = class_id
            instance.score = score
            instance.bbox = [float(x), 0.0, 1.0, 2.0]
            instance.mask_roi = [x, 0, 1, 2]
            instance.mask = array('B', [255, 255])
            message.instances.append(instance)
        self.decoder_pub.publish(message)

    def answer_pose(self, mesh, request):
        pose = Detection3DArray()
        pose.header = request.header
        detection = Detection3D()
        hypothesis = ObjectHypothesisWithPose()
        hypothesis.pose.pose.position.z = 0.5
        hypothesis.pose.pose.orientation.w = 1.0
        detection.results.append(hypothesis)
        pose.detections.append(detection)
        matrix = TensorList()
        matrix.header = request.header
        matrix.names = ['output']
        tensor = Tensor()
        tensor.dtype_code, tensor.dtype_bits, tensor.dtype_lanes = 2, 32, 1
        tensor.shape = [1, 4, 4]
        tensor.data = array('B', struct.pack('<16f', *[1.0 if i % 5 == 0 else 0.0
                                                       for i in range(16)]))
        matrix.tensors.append(tensor)
        self.pose_pubs[mesh].publish(pose)
        self.matrix_pubs[mesh].publish(matrix)

    def test_1_not_accepting_until_enabled(self):
        self.until(lambda: bool(self.accepting))
        self.assertFalse(self.accepting[-1])
        handle = self.send(self.goal('disabled'))
        self.assertFalse(handle.accepted)
        self.enable(True)

    def test_2_valid_empty_keeps_the_capture_header(self):
        progress = []
        handle = self.wait(self.action.send_goal_async(
            self.goal('empty'), feedback_callback=lambda message: progress.append(message.feedback)))
        self.assertTrue(handle.accepted)
        source, request = self.capture()
        self.assertNotEqual(source.stamp, request.header.stamp)
        self.until(lambda: bool(progress))
        captured = progress[0]
        self.assertEqual(captured.kind, EstimateInstances.Feedback.KIND_CAPTURE)
        self.assertEqual(captured.capture, source)
        self.detections(request, [])
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.status, GoalStatus.STATUS_SUCCEEDED)
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.VALID_EMPTY)
        self.assertEqual(terminal.result.capture, source)
        self.assertEqual(captured.capture_epoch, terminal.result.capture_epoch)
        self.assertEqual(captured.calibration_id, terminal.result.calibration_id)
        self.assertEqual(captured.provider_session, terminal.result.provider_session)
        self.assertEqual(captured.request_id, terminal.result.request_id)
        self.assertEqual(captured.attempt, terminal.result.attempt)

    def test_3_class_routes_to_its_mesh_and_max_posed_leaves_the_rest(self):
        handle = self.send(self.goal('posed', max_posed=1))
        self.assertTrue(handle.accepted)
        source, request = self.capture()
        count, masks = len(self.pose_requests[1]), len(self.masks[1])
        # class 2 -> mesh 1 (best score), class 0 -> mesh 0 (not posed: max_posed)
        self.detections(request, [(2, 0.9, 1), (0, 0.6, 3)])
        self.until(lambda: len(self.pose_requests[1]) > count and len(self.masks[1]) > masks)
        self.assertEqual(list(self.masks[1][-1].data), [0, 255, 0, 0, 0, 255, 0, 0])
        self.answer_pose(1, self.pose_requests[1][-1])
        terminal = self.wait(handle.get_result_async())
        result = terminal.result
        self.assertEqual(result.outcome, EstimateInstances.Result.COMPLETE)
        self.assertEqual([d.class_id for d in result.detections], [2, 0])
        posed, rest = result.instances
        self.assertEqual(posed.status, posed.POSED)
        # Poses in the capture's optical frame, stamped with the capture.
        self.assertEqual(posed.pose.header, source)
        self.assertAlmostEqual(posed.score, 0.9)
        self.assertEqual(rest.status, rest.NOT_ATTEMPTED)
        self.assertEqual(rest.score, 0.0)
        self.assertEqual(rest.reason, 'max_posed')

    def test_4_cancelled_frame_holds_the_next_estimate_on_its_node(self):
        old = self.send(self.goal('cancelled'))
        _, request = self.capture()
        count = len(self.pose_requests[1])
        self.detections(request, [(1, 0.9, 0)])
        self.until(lambda: len(self.pose_requests[1]) > count)
        stale = self.pose_requests[1][-1]
        self.assertTrue(self.wait(old.cancel_goal_async()).goals_canceling)
        self.assertEqual(self.wait(old.get_result_async()).status, GoalStatus.STATUS_CANCELED)
        handle = self.send(self.goal('next'))
        _, request = self.capture()
        count = len(self.pose_requests[1])
        self.detections(request, [(1, 0.9, 0)])
        deadline = time.monotonic() + 0.5
        while time.monotonic() < deadline:
            rclpy.spin_once(self.node, timeout_sec=0.02)
        self.assertEqual(len(self.pose_requests[1]), count)  # held: the node is busy
        self.answer_pose(1, stale)
        self.until(lambda: len(self.pose_requests[1]) > count)
        self.answer_pose(1, self.pose_requests[1][-1])
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.result.request_id, 'next')
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.COMPLETE)

    def cancel_during_flip(self, name):
        old = self.send(self.goal(name))
        self.assertTrue(old.accepted)
        _, request = self.capture()
        pose_count = len(self.pose_requests[0])
        self.detections(request, [(0, 0.9, 0)])
        self.until(lambda: len(self.pose_requests[0]) > pose_count)
        check_count = len(self.check_started)
        self.answer_pose(0, self.pose_requests[0][-1])
        self.until(lambda: len(self.check_started) > check_count)
        self.assertEqual(self.check_started[-1], 0)
        self.assertTrue(self.wait(old.cancel_goal_async()).goals_canceling)
        self.assertEqual(self.wait(old.get_result_async()).status, GoalStatus.STATUS_CANCELED)

    def test_4a_late_flip_failure_releases_same_mesh_for_replacement(self):
        self.hold_check(True)
        try:
            self.cancel_during_flip('old_flip')
            progress = []
            new = self.send(self.goal('same_mesh'),
                            lambda feedback: progress.append(feedback.feedback.kind))
            self.assertTrue(new.accepted)
            _, request = self.capture()
            pose_count = len(self.pose_requests[0])
            self.detections(request, [(0, 0.9, 1)])
            self.until(lambda: EstimateInstances.Feedback.KIND_DETECTIONS in progress)
            self.assertEqual(len(self.pose_requests[0]), pose_count)
        finally:
            self.hold_check(False)

        self.until(lambda: len(self.pose_requests[0]) > pose_count)
        self.answer_pose(0, self.pose_requests[0][-1])
        result = self.wait(new.get_result_async()).result
        self.assertEqual(result.request_id, 'same_mesh')
        self.assertEqual(result.outcome, EstimateInstances.Result.COMPLETE)
        self.assertAlmostEqual(result.instances[0].score, 0.625)

    def test_4b_pair_from_other_mesh_survives_late_flip_failure(self):
        self.hold_check(True)
        try:
            self.cancel_during_flip('old_flip_other_mesh')
            new = self.send(self.goal('other_mesh'))
            self.assertTrue(new.accepted)
            source, request = self.capture()
            pose_count = len(self.pose_requests[1])
            self.detections(request, [(1, 0.9, 1)])
            self.until(lambda: len(self.pose_requests[1]) > pose_count)
            self.answer_pose(1, self.pose_requests[1][-1])
            pending = new.get_result_async()
            # Give both native topic callbacks time on the executor. The new
            # pair cannot complete while the worker still owns the old check.
            deadline = time.monotonic() + 0.25
            while time.monotonic() < deadline and not pending.done():
                rclpy.spin_once(self.node, timeout_sec=0.02)
            self.assertFalse(pending.done())
        finally:
            self.hold_check(False)

        result = self.wait(pending).result
        self.assertEqual(result.request_id, 'other_mesh')
        self.assertEqual(result.outcome, EstimateInstances.Result.COMPLETE)
        self.assertEqual(result.instances[0].pose.header, source)
        self.assertAlmostEqual(result.instances[0].score, 0.9)

    def test_5_best_effort_budget_answers_partial(self):
        handle = self.send(self.goal('budget', budget_s=1))
        _, request = self.capture()
        count = len(self.pose_requests[0])
        self.detections(request, [(0, 0.9, 0)])
        self.until(lambda: len(self.pose_requests[0]) > count)
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.PARTIAL)
        self.assertEqual(terminal.result.instances[0].reason, 'work_budget')
        # Free mesh 0 for later goals: its late output is discarded.
        self.answer_pose(0, self.pose_requests[0][-1])

    def test_6_disabled_again_rejects(self):
        self.enable(False)
        self.assertFalse(self.send(self.goal('off')).accepted)
        self.enable(True)

    def test_6a_stalled_camera_settles_without_disabling_provider(self):
        handle = self.send(self.goal('no_capture'))
        self.assertTrue(handle.accepted)
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.status, GoalStatus.STATUS_ABORTED)
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.FAILED)
        self.assertEqual(terminal.result.reason, EstimateInstances.Result.REASON_NO_FRESH_CAPTURE)
        self.assertTrue(self.accepting[-1])
        handle = self.send(self.goal('stream_restored'))
        self.assertTrue(handle.accepted)
        _, request = self.capture()
        self.detections(request, [])
        self.assertEqual(self.wait(handle.get_result_async()).result.outcome,
                         EstimateInstances.Result.VALID_EMPTY)

    def test_6b_decoder_gpu_failure_fails_only_its_request(self):
        # OD-471 C1: the decoder could not read its outputs from GPU memory. The
        # matching request fails gpu_failure; nothing is latched.
        gpu_failure = EstimateInstances.Result.REASON_GPU_FAILURE
        handle = self.send(self.goal('gpu_failure'))
        self.assertTrue(handle.accepted)
        _, request = self.capture()
        self.detections(request, [], failure_reason=gpu_failure)
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.status, GoalStatus.STATUS_ABORTED)
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.FAILED)
        self.assertEqual(terminal.result.reason, gpu_failure)
        self.assertTrue(self.accepting[-1])
        self.assertNotEqual(self.statuses[-1].state, ProviderStatus.CONFIGURATION_INVALID)
        # The next request right after succeeds.
        handle = self.send(self.goal('after_gpu_failure'))
        self.assertTrue(handle.accepted)
        _, request = self.capture()
        self.detections(request, [])
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.VALID_EMPTY)

    def test_6c_stale_gpu_failure_after_cancellation_is_ignored(self):
        old = self.send(self.goal('cancelled_before_failure'))
        self.assertTrue(old.accepted)
        _, stale = self.capture()
        self.assertTrue(self.wait(old.cancel_goal_async()).goals_canceling)
        self.assertEqual(self.wait(old.get_result_async()).status, GoalStatus.STATUS_CANCELED)
        handle = self.send(self.goal('unaffected'))
        self.assertTrue(handle.accepted)
        _, request = self.capture()
        # The cancelled frame's late failure carries the old stamp: dropped.
        self.detections(stale, [], failure_reason=EstimateInstances.Result.REASON_GPU_FAILURE)
        pending = handle.get_result_async()
        deadline = time.monotonic() + 0.25
        while time.monotonic() < deadline and not pending.done():
            rclpy.spin_once(self.node, timeout_sec=0.02)
        self.assertFalse(pending.done())
        self.detections(request, [])
        terminal = self.wait(pending)
        self.assertEqual(terminal.result.request_id, 'unaffected')
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.VALID_EMPTY)

    def test_7_decoder_report_fails_the_request_and_reports_the_configuration(self):
        # OD-477: the decoder found the engine's outputs not fitting the configured
        # model: the request in flight fails, the status echo reports the reason,
        # later goals are rejected and the provider keeps running.
        handle = self.send(self.goal('misconfigured'))
        self.assertTrue(handle.accepted)
        self.capture()
        count = len(self.statuses)
        self.decoder_report_pub.publish(ProviderStatus(
            state=ProviderStatus.CONFIGURATION_INVALID, reason='outputs do not match the model'))
        terminal = self.wait(handle.get_result_async())
        self.assertEqual(terminal.status, GoalStatus.STATUS_ABORTED)
        self.assertEqual(terminal.result.outcome, EstimateInstances.Result.FAILED)
        self.assertEqual(terminal.result.reason,
                         EstimateInstances.Result.REASON_INVALID_NATIVE_DETECTION)
        self.until(lambda: len(self.statuses) > count)
        self.assertEqual(self.statuses[-1].state, ProviderStatus.CONFIGURATION_INVALID)
        self.assertEqual(self.statuses[-1].reason, 'outputs do not match the model')
        self.assertFalse(self.send(self.goal('after')).accepted)
        # An Enable is echoed with the same report (no camera subscribed again).
        count = len(self.statuses)
        self.enabled_pub.publish(Bool(data=True))
        self.until(lambda: len(self.statuses) > count)
        self.assertEqual(self.statuses[-1].state, ProviderStatus.CONFIGURATION_INVALID)
        self.assertTrue(self.action.server_is_ready())

    def test_8_a_configuration_the_constructor_refuses_is_reported(self):
        # A sequencer whose own configuration is invalid (here a class naming a
        # mesh outside mesh_count) loads, reports CONFIGURATION_INVALID with the
        # reason on its status echo, and offers no action (OD-477).
        statuses = []
        latched = QoSProfile(depth=1, durability=QoSDurabilityPolicy.TRANSIENT_LOCAL)
        self.node.create_subscription(ProviderStatus, '/bad_camera/status',
                                      statuses.append, latched)
        request = LoadNode.Request()
        request.package_name = 'manyforge_perception_provider'
        request.plugin_name = 'manyforge::perception::InstancePoseSequencer'
        request.node_name = 'instance_pose_sequencer'
        request.node_namespace = '/bad_camera'
        values = dict(VALUES, class_mesh=[0, 2])
        request.parameters = [Parameter(name, value=value).to_parameter_msg()
                              for name, value in values.items()]
        loader = self.node.create_client(LoadNode, '/plugin_container/_container/load_node')
        self.assertTrue(loader.wait_for_service(timeout_sec=10.0))
        self.assertTrue(self.wait(loader.call_async(request)).success)
        self.until(lambda: statuses)
        self.assertEqual(statuses[-1].state, ProviderStatus.CONFIGURATION_INVALID)
        self.assertEqual(statuses[-1].reason, 'class_mesh names a mesh outside mesh_count')
        # An Enable is echoed with the same report.
        enabled = self.node.create_publisher(Bool, '/bad_camera/enabled', latched)
        count = len(statuses)
        enabled.publish(Bool(data=True))
        self.until(lambda: len(statuses) > count)
        self.assertEqual(statuses[-1].state, ProviderStatus.CONFIGURATION_INVALID)
        bad = ActionClient(self.node, EstimateInstances, '/bad_camera/estimate_instances')
        self.assertFalse(bad.wait_for_server(timeout_sec=0.5))
        bad.destroy()
