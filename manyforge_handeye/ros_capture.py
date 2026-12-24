# SPDX-License-Identifier: Apache-2.0
"""ROS node feeding the current session: the camera's colour image and camera_info
(topics fixed for the container), and the robot pose from the cell TF at each
image's stamp.

ROS image and camera-info callbacks only publish the latest references.
A capture worker wakes on image arrival, evaluates at the configured rate
and looks up the robot pose at the source stamp without waiting for TF.
Only fixed transforms are read at their latest value.
"""

from __future__ import annotations

import sys
import threading

import cv2
import numpy as np
import rclpy
from rclpy.duration import Duration
from rclpy.node import Node
from rclpy.qos import qos_profile_sensor_data
from rclpy.time import Time
from sensor_msgs.msg import CameraInfo, Image
from tf2_ros import Buffer, TransformException, TransformListener

from .board import annotate, evaluate
from .geometry import R_from_quat, make_T
from .session import Registry, StaticFrames, View

_CHANNELS = {"rgb8": 3, "bgr8": 3, "rgba8": 4, "bgra8": 4, "mono8": 1}


def decode_image(msg: Image) -> tuple[np.ndarray, np.ndarray]:
    """sensor_msgs/Image (8-bit) to (grey, BGR) without cv_bridge."""
    enc = msg.encoding.lower()
    c = _CHANNELS[enc]
    img = np.frombuffer(bytes(msg.data), dtype=np.uint8).reshape(msg.height, msg.step)[:, :msg.width * c]
    img = img.reshape(msg.height, msg.width, c)
    if c == 1:
        gray = img[:, :, 0].copy()
        return gray, cv2.cvtColor(gray, cv2.COLOR_GRAY2BGR)
    code = {"rgb8": cv2.COLOR_RGB2BGR, "rgba8": cv2.COLOR_RGBA2BGR, "bgra8": cv2.COLOR_BGRA2BGR}.get(enc)
    bgr = img.copy() if code is None else cv2.cvtColor(img, code)
    return cv2.cvtColor(bgr, cv2.COLOR_BGR2GRAY), bgr


def _T(transform) -> np.ndarray:
    t, q = transform.transform.translation, transform.transform.rotation
    return make_T(R_from_quat([q.x, q.y, q.z, q.w]), [t.x, t.y, t.z])


class CaptureNode(Node):
    def __init__(self, registry: Registry) -> None:
        super().__init__("manyforge_handeye_capture")
        self._registry = registry
        image_topic = self.declare_parameter("image_topic", "/camera/color/image_raw").value
        info_topic = self.declare_parameter("camera_info_topic", "/camera/color/camera_info").value
        rate_hz = float(self.declare_parameter("evaluation_rate_hz", 5.0).value)
        if not np.isfinite(rate_hz) or rate_hz <= 0.0:
            raise ValueError("evaluation_rate_hz must be positive")
        self._period_ns = max(1, int(1e9 / rate_hz))
        self._preview_every = max(1, int(round(rate_hz)))   # about one preview per second
        self._buffer = Buffer(cache_time=Duration(seconds=10.0))
        self._listener = TransformListener(self._buffer, self, spin_thread=False)
        self._latest: Image | None = None
        self._latest_lock = threading.Lock()   # leaf: one reference swap
        self._info: CameraInfo | None = None
        self._wake = threading.Event()
        self._stopping = False
        self._count = 0
        self._worker = threading.Thread(target=self._capture, name="handeye-capture")
        self.create_subscription(Image, image_topic, self._on_image, qos_profile_sensor_data)
        self.create_subscription(CameraInfo, info_topic, self._on_info, qos_profile_sensor_data)
        self._worker.start()

    def _on_image(self, msg: Image) -> None:
        with self._latest_lock:
            self._latest = msg
        self._wake.set()

    def _on_info(self, msg: CameraInfo) -> None:
        with self._latest_lock:
            self._info = msg

    def stop_capture(self) -> None:
        with self._latest_lock:
            self._stopping = True
        self._wake.set()
        self._worker.join()

    def _capture(self) -> None:
        last_session = None
        last_stamp = None
        while True:
            self._wake.wait()
            with self._latest_lock:
                if self._stopping:
                    return
                msg, self._latest = self._latest, None
                info = self._info
                self._wake.clear()
            session = self._registry.current()
            if session is None or msg is None:
                continue
            stamp = Time.from_msg(msg.header.stamp)
            if session is not last_session:
                last_session, last_stamp = session, None
            if last_stamp is not None and last_stamp <= stamp.nanoseconds < last_stamp + self._period_ns:
                continue
            last_stamp = stamp.nanoseconds
            self._evaluate(session, msg, info, stamp)

    def _lookup(self, target: str, source: str, stamp: Time) -> np.ndarray | None:
        try:
            return _T(self._buffer.lookup_transform(target, source, stamp))
        except TransformException:
            return None

    def _static_frames(self, session) -> StaticFrames | None:
        r, c = session.request.robot, session.request.camera
        latest = Time()
        robot_frame = r.flange_frame if session.request.setup == "eye_in_hand" else r.base_frame
        prior = self._lookup(robot_frame, c.optical_frame, latest)
        parent_T_robot = self._lookup(c.mount_parent_frame, robot_frame, latest)
        mount_T_optical = self._lookup(c.mount_frame, c.optical_frame, latest)
        if prior is None or parent_T_robot is None or mount_T_optical is None:
            return None
        return StaticFrames(prior, parent_T_robot, mount_T_optical)

    def _evaluate(self, session, msg: Image, info: CameraInfo | None, stamp: Time) -> None:
        camera = session.camera()
        if camera is None:
            if info is None:
                return
            session.set_camera(np.array(info.k).reshape(3, 3), np.array(info.d), (info.width, info.height))
            camera = session.camera()
        if not session.frames_known():
            frames = self._static_frames(session)
            if frames is not None:
                session.set_frames(frames)
        K, D, _size = camera
        r, cap = session.request.robot, session.request.capture
        # tf2 treats zero as latest. An unstamped capture has no matching arm pose.
        base_T_flange = (self._lookup(r.base_frame, r.flange_frame, stamp)
                         if stamp.nanoseconds != 0 else None)
        if msg.encoding.lower() not in _CHANNELS:
            session.consider(View(stamp.nanoseconds, base_T_flange, None, None, "image_encoding_unsupported"))
            return
        try:
            gray, bgr = decode_image(msg)
            det, pose, reason = evaluate(gray, session.board, K, D, cap.min_corners, cap.max_board_reprojection_px)
        except (ValueError, cv2.error):
            session.consider(View(stamp.nanoseconds, base_T_flange, None, None, "image_invalid"))
            return
        if reason is None and base_T_flange is None:
            reason = "robot_pose_unavailable"
        session.consider(View(stamp.nanoseconds, base_T_flange, det, pose, reason))
        self._count += 1
        if self._count % self._preview_every == 0:
            ok, jpeg = cv2.imencode(".jpg", annotate(bgr, det, pose, session.board, K, D),
                                     [cv2.IMWRITE_JPEG_QUALITY, 80])
            if ok:
                session.set_preview(jpeg.tobytes())


def spin_in_thread(registry: Registry) -> tuple[CaptureNode, threading.Thread]:
    rclpy.init(args=sys.argv)
    node = CaptureNode(registry)
    thread = threading.Thread(target=rclpy.spin, args=(node,), name="handeye-ros", daemon=True)
    thread.start()
    return node, thread


__all__ = ["CaptureNode", "decode_image", "spin_in_thread"]
