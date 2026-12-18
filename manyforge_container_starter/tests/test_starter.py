"""The container starter (OD-344): template rules, caller-value refusals, exit as the fault, stop, engine build steps,
bounded tables, the socket protocol and its schema. No Docker needed: a fake Docker records every call. The opt-in
real check (STARTER_DOCKER_CHECK=1) runs harmless alpine containers through the Engine API."""
from __future__ import annotations

import json
import os
import pathlib
import socket
import threading

import pytest

from manyforge_container_starter import starter as S
from manyforge_container_starter.docker_api import DockerEngine, LogDemultiplexer
from manyforge_container_starter.server import encode, serve

ROOT = "/var/lib/manyforge/models"
PER_IMAGE = "isaac-ros-perception-slim:5.0"
CAM_IMAGE = "manyforge-realsense:2.59.2"
SERIAL = "130322270001"
LAUNCH = {"package": "manyforge_perception_provider", "launch_file": "isaac_perception.launch.py"}
PER_CONTAINER = {"template": "perception", "image": PER_IMAGE, "launch": LAUNCH}
CAM_CONTAINER = {"template": "realsense_driver", "image": CAM_IMAGE}
HANDEYE_CONTAINER = {"template": "handeye", "image": "manyforge-handeye:0.4.2"}
COLOR_IMAGE = "/manyforge/wrist_camera/camera/color/image_raw"
COLOR_INFO = "/manyforge/wrist_camera/camera/color/camera_info"
CONFIGURATION = '{"workpiece_model":{"model_id":"giotto_marker"}}'
NAMESPACE = "/manyforge/bin_camera"


# ---------------------------------------------------------------------------------------------------------------------
# Fakes
# ---------------------------------------------------------------------------------------------------------------------

class FakeDocker:
    """Records calls. `wait` blocks until `exit(name, code)` (a simulated container exit) unless `auto_exit` is set."""

    def __init__(self, *, image_present=True, create_error=None, auto_exit=None, build_exit=0):
        self.calls: list[tuple] = []
        self.bodies: dict[str, dict] = {}
        self.image_present_value = image_present
        self.create_error = create_error
        self.auto_exit = auto_exit
        self.build_exit = build_exit
        self.lock = threading.Lock()
        self._next_id = 1
        self.ids: dict[str, str] = {}
        self.owners: dict[str, tuple[str, str, str]] = {}
        self._exits: dict[str, tuple[threading.Event, list]] = {}

    def _slot(self, name):
        with self.lock:
            return self._exits.setdefault(name, (threading.Event(), []))

    def exit(self, name, code):
        with self.lock:
            event, box = self._exits.setdefault(self.ids.get(name, name), (threading.Event(), []))
        box.append(code)
        event.set()

    def _record(self, *call):
        with self.lock:
            self.calls.append(call)

    def image_present(self, reference):
        self._record("image_present", reference)
        return self.image_present_value

    def create(self, name, body):
        self._record("create", name)
        if self.create_error is not None:
            raise self.create_error
        with self.lock:
            self.bodies[name] = body
            container_id = f"{self._next_id:064x}"
            self._next_id += 1
            self.ids[name] = container_id
            self.owners[container_id] = (name, body["Labels"]["manyforge.component_id"],
                                         body["Labels"]["manyforge.template"])
            if name in self._exits:
                self._exits[container_id] = self._exits.pop(name)
        return container_id

    def start(self, name):
        self._record("start", name)

    def container_owner(self, container_id):
        self._record("container_owner", container_id)
        with self.lock:
            return self.owners.get(container_id)

    def wait(self, name):
        self._record("wait", name)
        if name.startswith("manyforge-engines-"):
            return self.build_exit
        if self.auto_exit is not None:
            return self.auto_exit
        event, box = self._slot(name)
        event.wait()
        return box[0]

    def logs_tail(self, name, lines):
        self._record("logs_tail", name, lines)
        return "last provider lines"

    def follow_logs(self, name, on_line):
        self._record("follow_logs", name)
        if self.owners.get(name, (None, None, None))[2] == "handeye":
            on_line(f"{S.HANDEYE_READY} 12345")
            return
        for line in ("building detector engine 1/2", "building refine engine 2/2"):
            on_line(line)

    def stop(self, name, grace_s):
        self._record("stop", name, grace_s)
        self.exit(name, 143)

    def remove(self, name):
        self._record("remove", name)
        with self.lock:
            self.owners.pop(name, None)


def fake_sysfs(tmp_path: pathlib.Path, serial=SERIAL, vendor="8086", bus=2, dev=7) -> str:
    base = tmp_path / "sys_usb"
    for name, values in {"2-1": {"idVendor": vendor, "serial": serial, "busnum": str(bus), "devnum": str(dev)},
                         "1-4": {"idVendor": "046d", "serial": "OTHER123", "busnum": "1", "devnum": "3"}}.items():
        (base / name).mkdir(parents=True)
        for key, value in values.items():
            (base / name / key).write_text(value + "\n")
    return str(base)


class Rig:
    def __init__(self, tmp_path, docker=None, inline=True, isdir=True, **config):
        self.docker = docker or FakeDocker(auto_exit=0 if inline else None)
        self.events: list[dict] = []
        self.made: list[str] = []
        self.written: dict[str, str] = {}
        self.config = S.StarterConfig(model_roots=(ROOT,), **config)
        self.starter = S.Starter(self.config, self.docker, spawn=(lambda fn: fn()) if inline else S._thread,
                                 sysfs_usb=fake_sysfs(tmp_path), makedirs=self.made.append,
                                 isdir=lambda p: isdir, write_file=self.written.__setitem__)

    def handle(self, request, emit=None):
        return self.starter.handle(request, emit or self.events.append)


def req(action, container, component_id="bin_camera", **values):
    return {"v": 1, "id": 7, "action": action, "component_id": component_id, "container": container,
            "values": values}


def per_start(**over):
    return req("start", PER_CONTAINER, **{"configuration": CONFIGURATION, "ros_namespace": NAMESPACE, **over})


def cam_start(**over):
    return req("start", CAM_CONTAINER, "wrist_camera",
               **{"camera_serial": SERIAL, "camera_model": "d405", "frame_prefix": "", "ros_namespace": NAMESPACE,
                  **over})


def all_bodies(tmp_path) -> list[dict]:
    """Every create body the templates can produce, both USB modes."""
    out = []
    for usb in ("device_node", "usb_class"):
        cfg = S.StarterConfig(model_roots=(ROOT,), usb_access=usb)
        node = S.find_camera_node(SERIAL, fake_sysfs(tmp_path / usb)) if usb == "device_node" else None
        for model in ("d405", "d435"):
            out.append(S.realsense_start_body(cfg, "cam1", CAM_IMAGE, SERIAL, model, NAMESPACE, "left/", node))
    cfg = S.StarterConfig(model_roots=(ROOT,))
    out.append(S.perception_start_body(cfg, "perc1", PER_IMAGE, LAUNCH, NAMESPACE))
    out.append(S.build_engines_body(cfg, "perc1", PER_IMAGE))
    out.append(S.handeye_start_body(cfg, "cam1", HANDEYE_CONTAINER["image"], COLOR_IMAGE, COLOR_INFO))
    return out


# ---------------------------------------------------------------------------------------------------------------------
# The template never grants more than stated
# ---------------------------------------------------------------------------------------------------------------------

ALLOWED_HOST_CONFIG = {"SecurityOpt", "LogConfig", "NetworkMode", "IpcMode", "Mounts", "DeviceRequests", "Runtime",
                       "Devices", "DeviceCgroupRules", "ReadonlyRootfs", "Tmpfs"}


def test_never_privileged_no_socket_no_extra_capabilities(tmp_path):
    for body in all_bodies(tmp_path):
        host = body["HostConfig"]
        assert set(host) <= ALLOWED_HOST_CONFIG, set(host) - ALLOWED_HOST_CONFIG
        assert host["SecurityOpt"] == ["no-new-privileges:true"]
        assert "docker.sock" not in json.dumps(body)
        assert set(body) == {"Image", "Cmd", "Env", "User", "Labels", "HostConfig"}


def test_logs_are_capped(tmp_path):
    for body in all_bodies(tmp_path):
        assert body["HostConfig"]["LogConfig"] == {"Type": "json-file", "Config": {"max-size": "10m", "max-file": "2"}}


def test_handeye_uses_only_the_color_stream_and_cpu(tmp_path):
    rig = Rig(tmp_path, isdir=False)
    assert rig.handle(req("image_present", HANDEYE_CONTAINER))["result"] == {"present": True}
    request = req("start", HANDEYE_CONTAINER, "wrist_camera",
                  image_topic=COLOR_IMAGE, camera_info_topic=COLOR_INFO)
    assert rig.handle(request)["outcome"] == "accepted"
    assert [event["event"] for event in rig.events] == ["started", "handeye_ready", "exited"]
    assert rig.events[1]["service_port"] == 12345
    body = rig.docker.bodies["manyforge-handeye"]
    assert body["Image"] == "manyforge-handeye:0.4.2"
    assert body["Cmd"] == ["python3", "-m", "manyforge_handeye", "--ros-args",
                           "-p", f"image_topic:={COLOR_IMAGE}", "-p", f"camera_info_topic:={COLOR_INFO}"]
    host = body["HostConfig"]
    assert host["NetworkMode"] == host["IpcMode"] == "host"
    assert host["Runtime"] == "runc" and "NVIDIA_VISIBLE_DEVICES=void" in body["Env"]
    assert "MANYFORGE_HANDEYE_PORT=0" in body["Env"]
    assert host["ReadonlyRootfs"] and set(host["Tmpfs"]) == {"/tmp"}
    assert not {"Mounts", "Devices", "DeviceCgroupRules", "DeviceRequests", "Privileged"} & host.keys()
    assert rig.written == {} and rig.made == []
    container_id = rig.events[0]["container_id"]
    assert rig.handle(req("stop", HANDEYE_CONTAINER, "wrist_camera", container_id=container_id))[
        "outcome"] == "accepted"
    assert ("remove", container_id) in rig.docker.calls
    assert rig.events[-1]["event"] == "stopped"


def test_handeye_cannot_use_the_camera_driver_image(tmp_path):
    rig = Rig(tmp_path)
    row = HANDEYE_CONTAINER | {"image": CAM_IMAGE}
    reply = rig.handle(req("start", row, image_topic=COLOR_IMAGE, camera_info_topic=COLOR_INFO))
    assert reply["error"]["code"] == "starter_image_not_allowed"
    assert rig.docker.calls == []


@pytest.mark.parametrize("action, values, code", [
    ("start", {"image_topic": "/color/image"}, "starter_value_missing"),
    ("start", {"image_topic": "color/image", "camera_info_topic": COLOR_INFO}, "starter_value_invalid"),
    ("start", {"image_topic": COLOR_IMAGE, "camera_info_topic": "//color/info"}, "starter_value_invalid"),
    ("start", {"image_topic": COLOR_IMAGE, "camera_info_topic": COLOR_INFO, "camera_serial": SERIAL},
     "starter_value_unexpected"),
    ("stop", {}, "starter_value_missing"),
    ("build_engines", {}, "starter_action_not_offered"),
])
def test_handeye_refuses_values_outside_the_closed_template(tmp_path, action, values, code):
    rig = Rig(tmp_path)
    assert rig.handle(req(action, HANDEYE_CONTAINER, "wrist_camera", **values))["error"]["code"] == code
    assert rig.docker.calls == []


def test_handeye_calls_are_closed_in_the_wire_schema():
    jsonschema = pytest.importorskip("jsonschema")
    validator = jsonschema.Draft202012Validator(SCHEMA)
    rows = {"image_topic": COLOR_IMAGE, "camera_info_topic": COLOR_INFO}
    assert validator.is_valid(req("start", HANDEYE_CONTAINER, "wrist_camera", **rows))
    assert validator.is_valid(req("stop", HANDEYE_CONTAINER, "wrist_camera", container_id="a" * 64))
    assert not validator.is_valid(req("stop", HANDEYE_CONTAINER, "wrist_camera"))
    assert not validator.is_valid(req("start", HANDEYE_CONTAINER, "wrist_camera"))
    assert not validator.is_valid(req("stop", HANDEYE_CONTAINER, "wrist_camera", **rows))
    assert not validator.is_valid(req("build_engines", HANDEYE_CONTAINER, "wrist_camera"))
    ready = {"v": 1, "event": "handeye_ready", "component_id": "wrist_camera", "service_port": 43210}
    status = {"v": 1, "event": "handeye_status", "component_id": "wrist_camera", "status": "capture"}
    assert validator.is_valid(ready) and validator.is_valid(status)
    assert not validator.is_valid(ready | {"service_port": 0})
    assert not validator.is_valid(status | {"status": "unknown"})


def test_handeye_can_stop_its_exact_container_before_it_is_ready(tmp_path):
    following, finish_logs, exited, stopped = (threading.Event() for _ in range(4))

    class HeldStartup(FakeDocker):
        def follow_logs(self, name, on_line):
            on_line("starting ROS")
            following.set()
            finish_logs.wait()

        def stop(self, name, grace_s):
            super().stop(name, grace_s)
            finish_logs.set()

    rig = Rig(tmp_path, docker=HeldStartup(), inline=False, handeye_scope="workbench-a")

    def report(event):
        rig.events.append(event)
        if event["event"] == "exited":
            exited.set()
        if event["event"] == "stopped":
            stopped.set()

    request = req("start", HANDEYE_CONTAINER, "wrist_camera",
                  image_topic=COLOR_IMAGE, camera_info_topic=COLOR_INFO)
    try:
        assert rig.handle(request, report)["outcome"] == "accepted"
        assert following.wait(2.0)
        assert [event["event"] for event in rig.events] == ["started"]
        container_id = rig.events[0]["container_id"]
        assert container_id == rig.docker.ids["manyforge-handeye-workbench-a"]
        another_camera = request | {"component_id": "other_camera"}
        assert rig.handle(another_camera)["error"]["code"] == "starter_container_name_in_use"
        assert rig.handle(req("stop", HANDEYE_CONTAINER, "wrist_camera", container_id=container_id),
                          report)["outcome"] == "accepted"
        assert stopped.wait(2.0) and exited.wait(2.0)
    finally:
        finish_logs.set()
    assert sorted(event["event"] for event in rig.events) == ["exited", "started", "stopped"]
    assert ("stop", container_id, 10) in rig.docker.calls
    assert ("remove", container_id) in rig.docker.calls


def test_handeye_forwards_bound_port_and_each_progress_update(tmp_path):
    class Progress(FakeDocker):
        def follow_logs(self, name, on_line):
            for line in (f"{S.HANDEYE_STATUS} capture", f"{S.HANDEYE_READY} 65536", f"{S.HANDEYE_READY} 43821",
                         f"{S.HANDEYE_STATUS} capture", f"{S.HANDEYE_STATUS} capture",
                         f"{S.HANDEYE_STATUS} invalid", f"{S.HANDEYE_STATUS} solving", f"{S.HANDEYE_STATUS} done"):
                on_line(line)

    rig = Rig(tmp_path, docker=Progress(auto_exit=0))
    request = req("start", HANDEYE_CONTAINER, "wrist_camera", image_topic=COLOR_IMAGE, camera_info_topic=COLOR_INFO)
    assert rig.handle(request)["outcome"] == "accepted"
    assert [event["event"] for event in rig.events] == [
        "started", "handeye_ready", "handeye_status", "handeye_status", "handeye_status", "handeye_status", "exited"]
    assert rig.events[1]["service_port"] == 43821
    assert [event["status"] for event in rig.events[2:-1]] == ["capture", "capture", "solving", "done"]


@pytest.mark.parametrize("lost_logs", [False, True])
def test_handeye_reports_pre_ready_exit_without_retiring_the_owned_container(tmp_path, lost_logs):
    class FailedReadiness(FakeDocker):
        def follow_logs(self, name, on_line):
            if lost_logs:
                raise OSError("log stream lost")

    rig = Rig(tmp_path, docker=FailedReadiness(auto_exit=2))
    request = req("start", HANDEYE_CONTAINER, "wrist_camera", image_topic=COLOR_IMAGE, camera_info_topic=COLOR_INFO)
    assert rig.handle(request)["outcome"] == "accepted"
    assert [event["event"] for event in rig.events] == ["started", *(["start_failed"] if lost_logs else []), "exited"]
    assert rig.events[-1]["output_tail"] == "last provider lines"
    assert not any(call[0] in ("stop", "remove") for call in rig.docker.calls)


@pytest.mark.parametrize("cleanup_failed", [False, True])
def test_handeye_start_failure_retires_the_exact_occurrence(tmp_path, cleanup_failed):
    class FailedStartup(FakeDocker):
        def start(self, name):
            raise OSError("cannot start")

        def remove(self, name):
            super().remove(name)
            if cleanup_failed:
                raise OSError("remove failed")

    rig = Rig(tmp_path, docker=FailedStartup())
    request = req("start", HANDEYE_CONTAINER, "wrist_camera",
                  image_topic=COLOR_IMAGE, camera_info_topic=COLOR_INFO)
    assert rig.handle(request)["outcome"] == "accepted"
    assert [event["event"] for event in rig.events] == ["start_failed"]
    failure = rig.events[0]
    assert failure["error"]["code"] == "starter_docker_failed"
    assert "cannot start" in failure["error"]["detail"]
    assert ("could not retire" in failure["error"]["detail"]) == cleanup_failed
    assert failure["output_tail"] == "last provider lines"
    container_id = rig.docker.ids["manyforge-handeye"]
    assert ("stop", container_id, 10) in rig.docker.calls
    assert ("remove", container_id) in rig.docker.calls


def test_only_allowed_mount_sources_and_read_only_where_stated(tmp_path):
    cfg = S.StarterConfig(model_roots=(ROOT,))
    for body in all_bodies(tmp_path):
        for mount in body["HostConfig"].get("Mounts", []):
            assert mount["Type"] == "bind"
            source = mount["Source"]
            assert (source == ROOT or source.startswith(cfg.engine_root + "/")
                    or source.startswith(cfg.configuration_root + "/") or source == "/dev/bus/usb"), mount
            if source == ROOT or source.startswith(cfg.configuration_root):
                assert mount["ReadOnly"] is True          # models and the configuration always read-only
            if source.startswith(cfg.engine_root):
                assert source == cfg.engine_root + "/perc1"
    run = S.perception_start_body(cfg, "perc1", PER_IMAGE, LAUNCH, NAMESPACE)
    assert all(m["ReadOnly"] for m in run["HostConfig"]["Mounts"])      # at runtime everything is read-only
    build = S.build_engines_body(cfg, "perc1", PER_IMAGE)
    writable = [m for m in build["HostConfig"]["Mounts"] if not m["ReadOnly"]]
    assert writable == [{"Type": "bind", "Source": cfg.engine_root + "/perc1", "Target": "/engines",
                         "ReadOnly": False}]


def test_only_allowed_device_rules(tmp_path):
    node = S.find_camera_node(SERIAL, fake_sysfs(tmp_path))
    assert node == "/dev/bus/usb/002/007"
    cam = S.realsense_start_body(S.StarterConfig(), "cam1", CAM_IMAGE, SERIAL, "d405", NAMESPACE, "", node)
    assert cam["HostConfig"]["Devices"] == [{"PathOnHost": node, "PathInContainer": node, "CgroupPermissions": "rwm"}]
    assert "DeviceCgroupRules" not in cam["HostConfig"] and "Mounts" not in cam["HostConfig"]
    cam_class = S.realsense_start_body(S.StarterConfig(usb_access="usb_class"), "cam1", CAM_IMAGE, SERIAL, "d405",
                                       NAMESPACE, "", None)
    assert cam_class["HostConfig"]["DeviceCgroupRules"] == ["c 189:* rmw"]
    for body in (S.perception_start_body(S.StarterConfig(), "perc1", PER_IMAGE, LAUNCH, NAMESPACE),
                 S.build_engines_body(S.StarterConfig(), "perc1", PER_IMAGE)):
        assert "Devices" not in body["HostConfig"] and "DeviceCgroupRules" not in body["HostConfig"]


def test_network_ipc_runtime_gpu_per_template():
    cam = S.realsense_start_body(S.StarterConfig(usb_access="usb_class"), "cam1", CAM_IMAGE, SERIAL, "d405",
                                 NAMESPACE, "left/", None)
    host = cam["HostConfig"]
    assert host["NetworkMode"] == "host" and host["IpcMode"] == "host" and host["Runtime"] == "runc"
    assert "NVIDIA_VISIBLE_DEVICES=void" in cam["Env"] and "DeviceRequests" not in host
    # The model's parameters file holds profile, TF off and global time; the starter adds only instance values.
    assert cam["Cmd"] == ["ros2", "run", "realsense2_camera", "realsense2_camera_node", "--ros-args",
                          "--params-file", "/opt/manyforge/realsense/d405.params.yaml",
                          "-r", f"__ns:={NAMESPACE}", "-p", "serial_no:=_" + SERIAL, "-p", "camera_name:=camera",
                          "-p", "tf_prefix:=left/"]
    unprefixed = S.realsense_start_body(S.StarterConfig(usb_access="usb_class"), "cam1", CAM_IMAGE, SERIAL, "d405",
                                        NAMESPACE, "", None)
    assert not any(arg.startswith("tf_prefix:=") for arg in unprefixed["Cmd"])
    # OD-474: the D435 runs with its own parameters file.
    d435 = S.realsense_start_body(S.StarterConfig(usb_access="usb_class"), "cam1", CAM_IMAGE, SERIAL, "d435",
                                  NAMESPACE, "", None)
    assert d435["Cmd"][5:7] == ["--params-file", "/opt/manyforge/realsense/d435.params.yaml"]
    per = S.perception_start_body(S.StarterConfig(), "perc1", PER_IMAGE, LAUNCH, NAMESPACE)
    assert per["HostConfig"]["NetworkMode"] == "host" and per["HostConfig"]["IpcMode"] == "host"
    assert per["HostConfig"]["DeviceRequests"] == [{"Driver": "", "Count": -1, "Capabilities": [["gpu"]]}]
    assert "Runtime" not in per["HostConfig"]
    assert per["Cmd"] == ["ros2", "launch", "manyforge_perception_provider", "isaac_perception.launch.py",
                          f"namespace:={NAMESPACE}", "component_id:=perc1",
                          "configuration_file:=/manyforge/configuration.json", "engine_dir:=/engines"]
    build = S.build_engines_body(S.StarterConfig(), "perc1", PER_IMAGE)
    assert build["HostConfig"]["NetworkMode"] == "none" and "IpcMode" not in build["HostConfig"]


def test_ros_environment_and_user_from_the_starter_configuration():
    cfg = S.StarterConfig(ros_environment={"ROS_DOMAIN_ID": "7", "RMW_IMPLEMENTATION": "rmw_fastrtps_cpp"},
                          container_user="1000:1000")
    body = S.perception_start_body(cfg, "perc1", PER_IMAGE, LAUNCH, NAMESPACE)
    assert body["Env"] == ["ROS_DOMAIN_ID=7", "RMW_IMPLEMENTATION=rmw_fastrtps_cpp"]
    assert body["User"] == "1000:1000"
    assert body["Labels"] == {"manyforge.component_id": "perc1", "manyforge.template": "perception"}


# ---------------------------------------------------------------------------------------------------------------------
# Images: repository allow-list + version rule
# ---------------------------------------------------------------------------------------------------------------------

@pytest.mark.parametrize("ref", [
    "manyforge-realsense:2.59.2",
    "ghcr.io/pastoriomarco/manyforge-realsense:0.3.1",
    "manyforge-realsense@sha256:" + "a" * 64,
    "ghcr.io/pastoriomarco/manyforge-realsense:0.3.1@sha256:" + "0" * 64,
])
def test_allowed_images(ref):
    assert S.allowed_image(S.StarterConfig(), "realsense_driver", ref) == ref


@pytest.mark.parametrize("ref,code", [
    ("manyforge-realsense", "starter_image_reference_invalid"),               # no version
    ("manyforge-realsense:latest", "starter_image_reference_invalid"),
    ("alpine:3", "starter_image_not_allowed"),
    ("isaac-ros-perception-slim:5.0", "starter_image_not_allowed"),           # other template's image
    ("evil.io/manyforge-realsense:2.59.2", "starter_image_not_allowed"),      # same name, other registry
    ("manyforge-realsense:2.59.2 --privileged", "starter_image_reference_invalid"),
    ("manyforge-realsense:2.59.2;reboot", "starter_image_reference_invalid"),
    ("--privileged", "starter_image_reference_invalid"),
    ("Manyforge-Realsense:1", "starter_image_reference_invalid"),
    ("manyforge-realsense@sha256:short", "starter_image_reference_invalid"),
    ("manyforge-realsense:$(id)", "starter_image_reference_invalid"),
    (42, "starter_image_reference_invalid"),
])
def test_refused_images(ref, code):
    with pytest.raises(S.StarterError) as error:
        S.allowed_image(S.StarterConfig(), "realsense_driver", ref)
    assert error.value.code == code


# ---------------------------------------------------------------------------------------------------------------------
# Caller values: refused before Docker is touched
# ---------------------------------------------------------------------------------------------------------------------

@pytest.mark.parametrize("request_,code", [
    (per_start() | {"component_id": "cam;1"}, "starter_component_id_invalid"),
    (per_start() | {"component_id": "-rf"}, "starter_component_id_invalid"),
    (per_start() | {"component_id": "../x"}, "starter_component_id_invalid"),
    (per_start() | {"component_id": "a" * 64}, "starter_component_id_invalid"),
    (cam_start(camera_serial="1303 2227"), "starter_value_invalid"),
    (cam_start(camera_serial="$(reboot)"), "starter_value_invalid"),
    (cam_start(camera_serial="123456\n-p x:=y"), "starter_value_invalid"),
    (cam_start(camera_serial=130322270001), "starter_value_invalid"),
    (cam_start(camera_model="d405 --privileged"), "starter_value_invalid"),
    # Only the models whose parameters file the image carries (d405, d435).
    (cam_start(camera_model="d435i"), "starter_value_invalid"),
    (cam_start(camera_model="d455"), "starter_value_invalid"),
    (cam_start(frame_prefix="/left/"), "starter_value_invalid"),
    (cam_start(frame_prefix="left"), "starter_value_invalid"),
    (cam_start(frame_prefix="left/ -p x:=y/"), "starter_value_invalid"),
    (cam_start(frame_prefix=None), "starter_value_invalid"),
    (req("start", CAM_CONTAINER, "wrist_camera", camera_serial=SERIAL, camera_model="d405",
         ros_namespace=NAMESPACE), "starter_value_missing"),
    (cam_start(ros_namespace="manyforge/cam"), "starter_value_invalid"),
    (cam_start(ros_namespace="/a b"), "starter_value_invalid"),
    (cam_start(extra_args="--privileged"), "starter_value_unexpected"),
    (cam_start(devices="/dev/mem"), "starter_value_unexpected"),
    (per_start(configuration="x" * (S.CONFIGURATION_MAX_BYTES + 1)), "starter_value_invalid"),
    (per_start(configuration={"not": "text"}), "starter_value_invalid"),
    (per_start(gpus="none"), "starter_value_unexpected"),
    (per_start(model_folder="/etc"), "starter_value_unexpected"),
    (req("start", PER_CONTAINER, configuration=CONFIGURATION), "starter_value_missing"),
    (req("start", PER_CONTAINER | {"image": "alpine:3"}, configuration=CONFIGURATION, ros_namespace=NAMESPACE),
     "starter_image_not_allowed"),
    (req("start", PER_CONTAINER | {"binds": ["/:/host"]}, configuration=CONFIGURATION, ros_namespace=NAMESPACE),
     "starter_container_invalid"),
    (req("start", PER_CONTAINER | {"launch": {"package": "p", "launch_file": "x.py"}},
         configuration=CONFIGURATION, ros_namespace=NAMESPACE), "starter_container_invalid"),
    (req("start", PER_CONTAINER | {"launch": {"package": "p;rm", "launch_file": "a.launch.py"}},
         configuration=CONFIGURATION, ros_namespace=NAMESPACE), "starter_container_invalid"),
    (req("start", {"template": "perception", "image": PER_IMAGE}, configuration=CONFIGURATION,
         ros_namespace=NAMESPACE), "starter_container_invalid"),
    (req("build_engines", CAM_CONTAINER), "starter_action_not_offered"),
    (req("exec", PER_CONTAINER), "starter_action_unknown"),
    (req("start", {"template": "other", "image": PER_IMAGE}), "starter_template_unknown"),
    (req("stop", "perception"), "starter_container_invalid"),
    (per_start() | {"argv": ["sh"]}, "starter_request_invalid"),
    (per_start() | {"id": "1"}, "starter_request_invalid"),
    ({"v": 2, "id": 1}, "starter_request_invalid"),
    ("not an object", "starter_request_invalid"),
])
def test_refused_requests_touch_no_docker(tmp_path, request_, code):
    rig = Rig(tmp_path)
    reply = rig.handle(request_)
    assert reply["outcome"] == "failed" and reply["error"]["code"] == code
    assert rig.docker.calls == [] and rig.events == [] and rig.written == {}


def test_camera_not_found_and_other_vendor_ignored(tmp_path):
    rig = Rig(tmp_path)
    reply = rig.handle(cam_start(camera_serial="OTHER123"))   # a Logitech device has it
    assert reply["error"]["code"] == "starter_camera_not_found"
    assert rig.docker.calls == []


def test_perception_start_before_engines_refused(tmp_path):
    rig = Rig(tmp_path, isdir=False)
    assert rig.handle(per_start())["error"]["code"] == "starter_engines_absent"
    assert rig.docker.calls == []


# ---------------------------------------------------------------------------------------------------------------------
# Start, exit as the component fault (Docker wait), stop, no clean-up, no stop on disconnect
# ---------------------------------------------------------------------------------------------------------------------

def test_no_docker_call_at_construction(tmp_path):
    rig = Rig(tmp_path)
    assert rig.docker.calls == []          # OD-116: no start-up clean-up of leftover containers


def test_perception_start_writes_its_configuration_then_starts(tmp_path):
    rig = Rig(tmp_path)
    reply = rig.handle(per_start())
    assert reply == {"v": 1, "id": 7, "outcome": "accepted"}
    assert rig.written == {rig.config.configuration_root + "/bin_camera/configuration.json": CONFIGURATION}
    name = "manyforge-perception-bin_camera"
    assert [c[0] for c in rig.docker.calls[:3]] == ["create", "start", "wait"]
    assert rig.docker.bodies[name]["Image"] == PER_IMAGE
    assert [e["event"] for e in rig.events] == ["started", "exited"]


def test_exit_reported_once_through_docker_wait_without_polling(tmp_path):
    rig = Rig(tmp_path, inline=False)
    got = threading.Event()

    def emit(e):
        rig.events.append(e)
        if e["event"] == "exited":
            got.set()
    assert rig.handle(cam_start(), emit)["outcome"] == "accepted"
    name = "manyforge-camera-wrist_camera"
    for _ in range(400):                              # until the waiter is blocked in Docker's wait
        if any(call[0] == "wait" for call in rig.docker.calls):
            break
        threading.Event().wait(0.005)
    before = len(rig.docker.calls)
    threading.Event().wait(0.2)                        # the starter does nothing while the container runs
    assert len(rig.docker.calls) == before
    rig.docker.exit(name, 137)                         # the container dies (driver crash, USB loss)
    assert got.wait(2.0)
    assert [e["event"] for e in rig.events] == ["started", "exited"]
    exited = rig.events[-1]
    assert exited["exit_code"] == 137 and exited["requested"] is False
    assert exited["output_tail"] == "last provider lines"
    assert sum(1 for c in rig.docker.calls if c[0] == "wait") == 1


def test_requested_stop_is_not_a_fault_and_removes_the_container(tmp_path):
    rig = Rig(tmp_path, inline=False)
    done = threading.Event()
    started = threading.Event()

    def emit(e):
        rig.events.append(e)
        if e["event"] == "started":
            started.set()
        if {x["event"] for x in rig.events} >= {"exited", "stopped"}:
            done.set()
    rig.handle(cam_start(), emit)
    assert started.wait(2.0)
    container_id = rig.events[0]["container_id"]
    assert rig.handle(req("stop", CAM_CONTAINER, "wrist_camera", container_id=container_id), emit)["outcome"] == "accepted"
    assert done.wait(2.0)
    exited = next(e for e in rig.events if e["event"] == "exited")
    assert exited["requested"] is True
    assert ("stop", container_id, 10) in rig.docker.calls and ("remove", container_id) in rig.docker.calls


def test_stop_of_an_absent_or_exited_container_still_answers_stopped(tmp_path):
    rig = Rig(tmp_path)
    assert rig.handle(req("stop", PER_CONTAINER, container_id="a" * 64))["outcome"] == "accepted"
    assert [e["event"] for e in rig.events] == ["stopped"]


def test_stop_and_remove_use_a_worker_drained_at_starter_exit():
    done = threading.Event()
    events = []
    phases = []

    class ShutdownDocker(FakeDocker):
        def stop(self, name, grace_s):
            phases.append(("stop", threading.current_thread().daemon))
            super().stop(name, grace_s)

        def remove(self, name):
            phases.append(("remove", threading.current_thread().daemon))
            super().remove(name)

    def emit(event):
        events.append(event)
        done.set()

    docker = ShutdownDocker()
    container_id = docker.create("manyforge-perception-bin_camera", {
        "Labels": {"manyforge.component_id": "bin_camera", "manyforge.template": "perception"}})
    starter = S.Starter(S.StarterConfig(), docker)
    assert starter.handle(req("stop", PER_CONTAINER, container_id=container_id), emit)["outcome"] == "accepted"
    assert done.wait(2.0)
    assert phases == [("stop", False), ("remove", False)]
    assert [event["event"] for event in events] == ["stopped"]


def test_stop_refuses_an_id_owned_by_another_component(tmp_path):
    rig = Rig(tmp_path)
    rig.handle(cam_start())
    camera_id = rig.events[0]["container_id"]
    assert rig.handle(req("stop", PER_CONTAINER, container_id=camera_id))["outcome"] == "accepted"
    assert rig.events[-1]["event"] == "stop_failed"
    assert rig.events[-1]["error"]["code"] == "starter_value_invalid"
    assert not any(call[0] in ("stop", "remove") for call in rig.docker.calls)


def test_stopped_releases_only_the_old_occurrence_before_a_restart(tmp_path):
    old_tail = threading.Event()
    release_old_tail = threading.Event()

    class HeldTail(FakeDocker):
        def logs_tail(self, container_id, lines):
            if container_id == f"{1:064x}":
                old_tail.set()
                release_old_tail.wait()
            return super().logs_tail(container_id, lines)

    rig = Rig(tmp_path, docker=HeldTail(), inline=False)
    first_started, old_stopped, old_exited, second_started = (threading.Event() for _ in range(4))
    first, second = [], []

    def emit_first(event):
        first.append(event)
        {"started": first_started, "stopped": old_stopped, "exited": old_exited}[event["event"]].set()

    def emit_second(event):
        second.append(event)
        if event["event"] == "started":
            second_started.set()

    assert rig.handle(cam_start(), emit_first)["outcome"] == "accepted"
    assert first_started.wait(2.0)
    old_id = first[0]["container_id"]
    stop_old = req("stop", CAM_CONTAINER, "wrist_camera", container_id=old_id)
    try:
        assert rig.handle(stop_old, emit_first)["outcome"] == "accepted"
        assert old_stopped.wait(2.0) and old_tail.wait(2.0)
        assert rig.handle(cam_start(), emit_second)["outcome"] == "accepted"
        assert second_started.wait(2.0)
    finally:
        release_old_tail.set()
    assert old_exited.wait(2.0)
    assert rig.handle(cam_start())["error"]["code"] == "starter_container_name_in_use"
    stale_stopped = threading.Event()
    assert rig.handle(stop_old, lambda event: stale_stopped.set() if event["event"] == "stopped" else None)[
        "outcome"] == "accepted"
    assert stale_stopped.wait(2.0)
    assert ("stop", second[0]["container_id"], 10) not in rig.docker.calls
    rig.docker.exit(second[0]["container_id"], 0)


def test_leftover_container_refused_with_typed_code(tmp_path):
    docker = FakeDocker(create_error=S.DockerError(409, 'Conflict. The container name is already in use'))
    rig = Rig(tmp_path, docker=docker)
    assert rig.handle(per_start())["outcome"] == "accepted"
    assert rig.events[0]["event"] == "start_failed"
    assert rig.events[0]["error"]["code"] == "starter_container_name_in_use"
    assert not any(c[0] in ("remove", "stop") for c in docker.calls)     # nothing removed automatically


def test_absent_image_fails_start(tmp_path):
    rig = Rig(tmp_path, docker=FakeDocker(create_error=S.DockerError(404, "No such image")))
    rig.handle(per_start())
    assert rig.events == [{"v": 1, "event": "start_failed", "component_id": "bin_camera",
                           "container": "manyforge-perception-bin_camera",
                           "error": {"code": "starter_image_absent", "detail": PER_IMAGE}}]


def test_a_second_start_of_a_running_component_is_refused_at_once(tmp_path):
    rig = Rig(tmp_path, inline=False)
    assert rig.handle(per_start(), lambda e: None)["outcome"] == "accepted"
    reply = rig.handle(per_start(), lambda e: None)
    assert reply["error"]["code"] == "starter_container_name_in_use"
    rig.docker.exit("manyforge-perception-bin_camera", 0)


def test_the_container_table_is_bounded(tmp_path):
    rig = Rig(tmp_path, inline=False, max_containers=2)
    for index in range(2):
        assert rig.handle(per_start() | {"component_id": f"p{index}"}, lambda e: None)["outcome"] == "accepted"
    reply = rig.handle(per_start() | {"component_id": "p2"}, lambda e: None)
    assert reply["error"]["code"] == "starter_capacity_exceeded"
    for index in range(2):
        rig.docker.exit(f"manyforge-perception-p{index}", 0)


def test_image_present_action(tmp_path):
    rig = Rig(tmp_path, docker=FakeDocker(image_present=False))
    reply = rig.handle(req("image_present", PER_CONTAINER))
    assert reply == {"v": 1, "id": 7, "outcome": "succeeded", "result": {"present": False}}
    assert rig.docker.calls == [("image_present", PER_IMAGE)]


def test_build_engines_progress_visible(tmp_path):
    rig = Rig(tmp_path)
    reply = rig.handle(req("build_engines", PER_CONTAINER, "perc1", configuration=CONFIGURATION))
    assert reply["outcome"] == "accepted"
    assert rig.made == ["/var/lib/manyforge/engines/perc1"]
    assert [e["event"] for e in rig.events] == ["progress", "progress", "engines_built"]
    assert rig.events[0]["line"] == "building detector engine 1/2"
    assert ("remove", "manyforge-engines-perc1") in rig.docker.calls


def test_build_engines_failure_is_typed(tmp_path):
    rig = Rig(tmp_path, docker=FakeDocker(build_exit=2))
    rig.handle(req("build_engines", PER_CONTAINER, "perc1", configuration=CONFIGURATION))
    assert rig.events[-1]["event"] == "engines_failed" and rig.events[-1]["exit_code"] == 2
    assert rig.events[-1]["error"]["code"] == "starter_docker_failed"
    assert rig.events[-1]["output_tail"] == "last provider lines"
    assert rig.docker.calls.index(("logs_tail", "manyforge-engines-perc1", S.OUTPUT_TAIL_LINES)) < \
        rig.docker.calls.index(("remove", "manyforge-engines-perc1"))


@pytest.mark.parametrize("exit_code, terminal", [(0, "engines_built"), (2, "engines_failed")])
def test_recover_attaches_only_to_an_identical_in_flight_build(tmp_path, exit_code, terminal):
    release = threading.Event()
    composing = threading.Event()
    finished = threading.Event()
    original_events = []
    recovered_events = []

    class HeldBuild(FakeDocker):
        def follow_logs(self, name, on_line):
            on_line("first engine")
            composing.set()
            release.wait()
            on_line("second engine")

    def original(event):
        original_events.append(event)

    def recovered(event):
        recovered_events.append(event)
        if event["event"] == terminal:
            finished.set()

    docker = HeldBuild(build_exit=exit_code)
    rig = Rig(tmp_path, docker=docker, inline=False)
    build = req("build_engines", PER_CONTAINER, "perc1", configuration=CONFIGURATION)
    try:
        assert rig.handle(build, original)["outcome"] == "accepted"
        assert composing.wait(2.0)
        rig.starter.detach(original)  # Stop closed its wait, leaving the Docker job running.

        mismatched_config = build | {"values": {"configuration": "{}"}}
        mismatched_image = build | {"container": PER_CONTAINER | {"image": "isaac-ros-perception-slim:5.1"}}
        for request in (mismatched_config, mismatched_image):
            assert rig.handle(request)["error"]["code"] == "starter_container_name_in_use"
        assert rig.handle(build, recovered)["outcome"] == "accepted"
    finally:
        release.set()
    assert finished.wait(2.0)
    assert [event["line"] for event in original_events] == ["first engine"]
    assert [(event["event"], event.get("line")) for event in recovered_events] == [
        ("progress", "second engine"), (terminal, None)]
    assert not rig.events
    name = "manyforge-engines-perc1"
    assert docker.calls.count(("create", name)) == 1
    assert docker.calls.count(("remove", name)) == 1


def test_no_timers_heartbeats_or_sleeps_in_the_starter():
    package = pathlib.Path(S.__file__).parent
    for module in ("starter.py", "docker_api.py", "server.py"):
        source = (package / module).read_text()
        for needle in ("Timer(", "sleep(", "timeout=", "settimeout(", "heartbeat(", "--health"):
            assert needle not in source, (module, needle)


def test_docker_log_follow_keeps_events_after_readiness_until_exit(monkeypatch):
    def frame(line):
        payload = (line + "\n").encode()
        return b"\x01\x00\x00\x00" + len(payload).to_bytes(4, "big") + payload

    class Connection:
        status = 200
        closed = False
        lines = [f"{S.HANDEYE_READY} 43821", f"{S.HANDEYE_STATUS} solving"]
        frames = iter(map(frame, lines))

        def request(self, method, path):
            assert method == "GET" and "follow=1" in path

        def getresponse(self):
            return self

        def read1(self, size):
            return next(self.frames, b"")

        def close(self):
            self.closed = True

    connection = Connection()
    monkeypatch.setattr("manyforge_container_starter.docker_api._UnixConnection", lambda _path: connection)
    prior = []
    DockerEngine().follow_logs("handeye", prior.append)
    assert prior == connection.lines and connection.closed


def test_output_text_is_nfc_and_bounded():
    decomposed = "e\u0301" * 10
    assert S.text(decomposed, 400) == "\u00e9" * 10
    assert len(S.text("x" * 5000, 400)) == 400


def test_log_demultiplexer_splits_frames_and_lines():
    lines: list[str] = []
    demux = LogDemultiplexer(lines.append)
    frame = lambda stream, payload: bytes([stream, 0, 0, 0]) + len(payload).to_bytes(4, "big") + payload
    data = frame(1, b"step 1\nstep") + frame(2, b" 2\r\n") + frame(1, b"tail")
    demux.feed(data[:5])
    demux.feed(data[5:])
    demux.close()
    assert lines == ["step 1", "step 2", "tail"]


# ---------------------------------------------------------------------------------------------------------------------
# The socket protocol and its schema
# ---------------------------------------------------------------------------------------------------------------------

SCHEMA = json.loads((pathlib.Path(S.__file__).parent / "protocol.schema.json").read_text())


def test_schema_lists_exactly_the_starter_error_codes():
    assert set(SCHEMA["$defs"]["error"]["properties"]["code"]["enum"]) == S.ERROR_CODES


def test_lines_are_canonical_json():
    line = encode({"v": 1, "event": "progress", "component_id": "p", "line": "\u00e9 \u001b[0m"})
    assert line == '{"component_id":"p","event":"progress","line":"\u00e9 \\u001b[0m","v":1}\n'.encode()


def _connect(path):
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.connect(path)
    return client, client.makefile("rwb")


def test_socket_protocol_and_no_stop_on_disconnect(tmp_path):
    rig = Rig(tmp_path, inline=False)
    path = str(tmp_path / "starter.sock")
    server = serve(path, rig.starter)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    validator = None
    try:
        jsonschema = pytest.importorskip("jsonschema")
        validator = jsonschema.Draft202012Validator(SCHEMA)
    except pytest.skip.Exception:
        pass
    try:
        client, stream = _connect(path)
        request = cam_start()
        if validator:
            validator.validate(request)
        stream.write(encode(request))
        stream.flush()
        lines = [json.loads(stream.readline()), json.loads(stream.readline())]
        assert any(x.get("outcome") == "accepted" and x["id"] == 7 for x in lines)
        assert any(x.get("event") == "started" for x in lines)
        # malformed line -> typed failure, the connection stays usable
        stream.write(b"{not json\n")
        stream.flush()
        failed = json.loads(stream.readline())
        assert failed["error"]["code"] == "starter_request_invalid"
        for message in (*lines, failed):
            if validator:
                validator.validate(message)
        client.close()                                   # the adapter goes away
        threading.Event().wait(0.2)
        assert not any(c[0] in ("stop", "remove") for c in rig.docker.calls)   # nothing stopped on disconnect
        rig.docker.exit("manyforge-camera-wrist_camera", 0)   # the waiter still ends cleanly (event dropped)
    finally:
        server.shutdown()
        server.server_close()


def test_connections_are_bounded(tmp_path):
    rig = Rig(tmp_path)
    path = str(tmp_path / "starter.sock")
    server = serve(path, rig.starter, max_connections=1)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        first, first_stream = _connect(path)
        first_stream.write(encode(req("image_present", PER_CONTAINER)))
        first_stream.flush()
        assert json.loads(first_stream.readline())["outcome"] == "succeeded"   # the first holds its slot
        second, second_stream = _connect(path)
        assert second_stream.readline() == b""          # closed at once
        first.close()
        second.close()
    finally:
        server.shutdown()
        server.server_close()


# ---------------------------------------------------------------------------------------------------------------------
# Opt-in real Docker check (harmless: alpine, no GPU, no USB device, no camera)
# ---------------------------------------------------------------------------------------------------------------------

@pytest.mark.skipif(os.environ.get("STARTER_DOCKER_CHECK") != "1", reason="set STARTER_DOCKER_CHECK=1")
def test_real_docker_engine_api(tmp_path):
    models = tmp_path / "models"
    models.mkdir()
    cfg = S.StarterConfig(
        allowed_repositories={"perception": ("alpine",), "realsense_driver": ("alpine",)},
        model_roots=(str(models),), engine_root=str(tmp_path / "engines"),
        configuration_root=str(tmp_path / "configuration"), gpu=False,
        engine_builder=("sh", "-c", 'echo step1; touch "$2"/e.plan && echo step2', "builder"),
        usb_access="usb_class", default_runtime_is_nvidia=False)
    events: list[dict] = []
    starter = S.Starter(cfg, DockerEngine(), spawn=lambda fn: fn())
    container = {"template": "perception", "image": "alpine:3",
                 "launch": {"package": "mfcheck", "launch_file": "check.launch.py"}}
    request = {"v": 1, "id": 1, "action": "build_engines", "component_id": "mfcheck", "container": container,
               "values": {"configuration": "{}"}}
    assert starter.handle(request, events.append)["outcome"] == "accepted"
    assert events[-1]["event"] == "engines_built", events
    assert (tmp_path / "engines" / "mfcheck" / "e.plan").exists()
    assert [e["line"] for e in events if e["event"] == "progress"] == ["step1", "step2"]


def test_the_activations_mesh_store_is_mounted_read_only_into_perception_only():
    """OD-477 N2: the provider reads the captured workpiece meshes by digest from the activation's raw artifact
    store, mounted read-only; the engine build and the camera driver do not get it."""
    store = "/var/lib/manyforge/runtime/current/artifacts/raw-artifacts/sha256"
    cfg = S.StarterConfig(model_roots=(ROOT,), mesh_store=store)
    run = S.perception_start_body(cfg, "perc1", PER_IMAGE, LAUNCH, NAMESPACE)
    assert {"Type": "bind", "Source": store, "Target": S.MESHES_IN_CONTAINER, "ReadOnly": True} in \
        run["HostConfig"]["Mounts"]
    build = S.build_engines_body(cfg, "perc1", PER_IMAGE)
    assert all(mount["Source"] != store for mount in build["HostConfig"]["Mounts"])
    cam = S.realsense_start_body(S.StarterConfig(usb_access="usb_class", mesh_store=store), "cam1", CAM_IMAGE,
                                 SERIAL, "d405", NAMESPACE, "", None)
    assert all(mount["Source"] != store for mount in cam["HostConfig"].get("Mounts", []))
