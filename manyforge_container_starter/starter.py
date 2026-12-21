"""The container starter (OD-344, OD-469 P2-4; spec 100 §6.7): the only ManyForge process with the Docker socket.

It offers the execution host's adapters four fixed actions over a local Unix socket (`image_present`, `start`,
`stop`, `build_engines`) and builds every container's settings itself from a fixed template per `template` id
(`perception`, `realsense_driver`, `handeye`) and its own launch configuration (StarterConfig), never from a request. A request
names the component, the lane row's `container` object and the few instance values its template takes; each is
validated and placed in one field of the Docker Engine API body (no shell, no command line).

A started container's exit, seen through Docker's `wait` (no polling, no time limit), is reported as the event
`exited`; with `requested: false` it is the component's `fault_process_exited`, and the starter, the container's
owner, removes that exact exited container (after reading its log tail) before it releases the name (OD-653 (C)).
Not here by design (OD-344, OD-116, OD-214): heartbeats, time limits on a container, a stop when a client disconnects,
a clean-up of leftover containers at start-up, a remove-and-retry on a name conflict (a leftover, e.g. from a starter
restart, makes `start` fail with `starter_container_name_in_use`). Every table is bounded (C3):
`max_containers` running or building containers; a full table refuses `starter_capacity_exceeded`.

Lifecycle only, never on a timing path (OD-469 P2-4). Stdlib only.
"""
from __future__ import annotations

import json
import os
import posixpath
import re
import threading
import unicodedata
from dataclasses import dataclass, field
from typing import Callable, Protocol

PROTOCOL_VERSION = 1

# ---------------------------------------------------------------------------------------------------------------------
# Typed errors (the starter's codes; the host carries them as `vendor_code` of `component_process_start_failed`)
# ---------------------------------------------------------------------------------------------------------------------

ERROR_CODES = frozenset({
    "starter_request_invalid",          # not an object, bad version, missing id, unknown fields, oversized line
    "starter_action_unknown",
    "starter_template_unknown",
    "starter_action_not_offered",       # e.g. build_engines for the camera driver
    "starter_component_id_invalid",
    "starter_container_invalid",        # the lane row's `container` object has a missing or unexpected member
    "starter_value_missing",
    "starter_value_unexpected",         # a value the action does not take (no free-form settings)
    "starter_value_invalid",
    "starter_image_reference_invalid",
    "starter_image_not_allowed",
    "starter_camera_not_found",         # no supported RealSense device (with that serial, when one is given)
    "starter_camera_ambiguous",         # several supported RealSense devices and no serial to choose one
    "starter_image_absent",
    "starter_engines_absent",           # perception start before build_engines made the component's engine folder
    "starter_container_name_in_use",    # a container of this component already exists (e.g. left by a crash)
    "starter_container_remove_failed",  # an exited container (or the camera probe) could not be removed
    "starter_capacity_exceeded",        # max_containers running or building
    "starter_docker_failed",            # Docker answered an error not mapped above
    "starter_ros_environment_unavailable",  # the session's ROS settings (component-environment.json) unreadable
})


class StarterError(Exception):
    def __init__(self, code: str, detail: str = "", output_tail: str = ""):
        if code not in ERROR_CODES:
            raise ValueError(code)
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail
        self.output_tail = output_tail


# ---------------------------------------------------------------------------------------------------------------------
# Configuration: the starter's own, from its launch (machine facts); never from a request
# ---------------------------------------------------------------------------------------------------------------------

TEMPLATES = ("perception", "realsense_driver", "handeye")
ACTIONS = ("image_present", "start", "stop", "build_engines")
OFFERED = {
    "perception": ("image_present", "start", "stop", "build_engines"),
    "realsense_driver": ("image_present", "start", "stop"),
    "handeye": ("image_present", "start", "stop"),
}
# The members of the lane row's `container` object, per template.
CONTAINER_MEMBERS = {
    "perception": ("image", "launch", "template"),
    "realsense_driver": ("image", "template"),
    "handeye": ("image", "template"),
}
# The instance values each action takes, per template.
VALUES = {
    ("perception", "start"): ("configuration", "ros_namespace"),
    ("perception", "stop"): ("container_id",),
    ("perception", "build_engines"): ("configuration",),
    ("realsense_driver", "start"): ("camera_model", "frame_prefix", "ros_namespace"),
    ("realsense_driver", "stop"): ("container_id",),
    ("handeye", "start"): ("image_topic", "camera_info_topic"),
    ("handeye", "stop"): ("container_id",),
}
# The instance values an action may take besides VALUES. The camera serial (the label/SDK serial) chooses one of
# several cameras; without it the only supported RealSense device is used (OD-653 (A)).
OPTIONAL_VALUES = {
    ("realsense_driver", "start"): ("camera_serial",),
}
# The ROS settings a started container gets: the session's own (OD-672), which the workbench writes once at start-up
# to <ros_discovery>/component-environment.json (scripts/lib/ros_discovery.py, CONTAINER_VARIABLES); only these names
# are applied. A variable of ROS_FILES names a file of that folder: the container mounts just that file read-only, under
# ROS_DISCOVERY_IN_CONTAINER.
# FASTDDS_BUILTIN_TRANSPORTS is not passed: the camera driver and the perception graph keep Fast DDS shared memory
# between them (OD-345; the generated component profile adds the SHM transport).
ROS_ENVIRONMENT = ("RMW_IMPLEMENTATION", "ROS_DOMAIN_ID", "ROS_AUTOMATIC_DISCOVERY_RANGE", "ROS_STATIC_PEERS",
                   "ROS_DISCOVERY_SERVER", "ROS_SUPER_CLIENT", "FASTDDS_DEFAULT_PROFILES_FILE", "CYCLONEDDS_URI",
                   "ZENOH_SESSION_CONFIG_URI")
ROS_FILES = ("FASTDDS_DEFAULT_PROFILES_FILE", "CYCLONEDDS_URI", "ZENOH_SESSION_CONFIG_URI")
ROS_ENVIRONMENT_FILE = "component-environment.json"
ROS_DISCOVERY_IN_CONTAINER = "/tmp/manyforge-discovery"

INTEL_USB_VENDOR = "8086"
# The RealSense camera product ids of Intel's vendor id: the device rules of librealsense v2.59.2 (the driver image's
# version), config/99-realsense-libusb.rules, without its recovery (DFU) and Movidius/T265 rows.
REALSENSE_USB_PRODUCTS = frozenset({
    "04b4", "0a66", "0a80", "0aa2", "0aa3", "0aa5", "0abf", "0acb", "0ad0", "0ad1", "0ad2", "0ad3", "0ad4", "0ad5",
    "0ad6", "0af2", "0af6", "0afe", "0aff", "0b00", "0b01", "0b03", "0b07", "0b0c", "0b0d", "0b3a", "0b3d", "0b48",
    "0b49", "0b4b", "0b4d", "0b52", "0b56", "0b5b", "0b5c", "0b64", "0b68", "0b6a", "0b6b", "1155", "1156"})
# The camera probe (a serial given): librealsense's own enumeration in the driver image, one line per camera info.
CAMERA_PROBE_COMMAND = ("rs-enumerate-devices", "-S")
CAMERA_PROBE_OUTPUT_LINES = 400
USB_DEVICE_MAJOR = 189              # Linux usb_device character major (/dev/bus/usb/BBB/DDD)
CONFIGURATION_MAX_BYTES = 1024 * 1024
OUTPUT_TAIL_LINES = 40
OUTPUT_TAIL_BYTES = 4000
PROGRESS_LINE_BYTES = 400
DETAIL_BYTES = 400
HANDEYE_READY = "manyforge_handeye ready"
HANDEYE_STATUS = "manyforge_handeye status"
HANDEYE_STATES = frozenset({"capture", "solving", "done", "failed", "idle"})

CONFIGURATION_IN_CONTAINER = "/manyforge/configuration.json"
ENGINES_IN_CONTAINER = "/engines"
# OD-477 N2: the activation's raw artifact store (`<hex>.blob` per digest), where the provider reads the captured
# workpiece meshes by their digest.
MESHES_IN_CONTAINER = "/manyforge/meshes"


@dataclass(frozen=True)
class StarterConfig:
    # repository (with registry when there is one) -> allowed, per template
    allowed_repositories: dict = field(default_factory=lambda: {
        "perception": ("isaac-ros-perception-slim", "ghcr.io/pastoriomarco/isaac-ros-perception-slim"),
        "realsense_driver": ("manyforge-realsense", "ghcr.io/pastoriomarco/manyforge-realsense"),
        "handeye": ("manyforge-handeye", "ghcr.io/pastoriomarco/manyforge-handeye"),
    })
    # Site model folders: mounted read-only at the same path into perception containers.
    model_roots: tuple = ()
    # Host path of the activation's raw artifact store (<activation root>/raw-artifacts/sha256), mounted read-only
    # at MESHES_IN_CONTAINER into perception containers (OD-477 N2); empty: not mounted.
    mesh_store: str = ""
    # One hand-eye container per workbench, stable across starter restarts.
    handeye_scope: str = ""
    # <engine_root>/<component_id>: written only by the engine build, read-only at runtime.
    engine_root: str = "/var/lib/manyforge/engines"
    # <configuration_root>/<component_id>/configuration.json: the provider's configuration, read-only in its container.
    configuration_root: str = "/var/lib/manyforge/container-configuration"
    # The session's ROS folder (scripts/lib/ros_discovery.py), the same path on the host and in the starter
    # (read-only); empty: the containers get no ROS settings.
    ros_discovery: str = ""
    # The user every container runs as ("uid:gid"; empty = the image's), the same as the execution host's so that
    # shared-memory files and engine files stay readable to all of them.
    container_user: str = ""
    # Thor and Orin: Docker's default runtime is nvidia; a CPU-only container asks for runc explicitly.
    default_runtime_is_nvidia: bool = True
    # "device_node": only the camera's own /dev/bus/usb node, resolved at each driver start (without a serial: the
    #                only supported RealSense camera; with one: the camera probe); a re-plug needs Recover
    # "usb_class":   every USB device node (cgroup rule c 189:* + /dev/bus/usb bind), as tested in rs-camera
    usb_access: str = "device_node"
    log_max_size: str = "10m"
    log_max_files: int = 2
    stop_grace_s: int = 10          # docker stop: SIGTERM, then SIGKILL after this grace (as the host's supervisor)
    gpu: bool = True
    max_containers: int = 16
    engine_builder: tuple = ("manyforge_build_engines",)


# ---------------------------------------------------------------------------------------------------------------------
# Validation of caller values
# ---------------------------------------------------------------------------------------------------------------------

# A ManyForge portable id that is also one ROS name token and part of a container name.
_COMPONENT_ID = re.compile(r"^[a-z][a-z0-9_]{0,62}$")
_REPOSITORY = re.compile(
    r"^(?:[a-z0-9][a-z0-9.-]*(?::[0-9]{1,5})?/)?[a-z0-9]+(?:[._-][a-z0-9]+)*(?:/[a-z0-9]+(?:[._-][a-z0-9]+)*)*$")
_TAG = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$")
_DIGEST = re.compile(r"^sha256:[0-9a-f]{64}$")
_CONTAINER_ID = re.compile(r"[0-9a-f]{64}")
_SERIAL = re.compile(r"^[0-9A-Za-z]{6,32}$")
# The models whose driver parameters file the camera image carries
# (realsense_d405/vendor/Dockerfile: /opt/manyforge/realsense/<model>.params.yaml).
_CAMERA_MODELS = ("d405", "d435")
# The camera component's frame prefix: empty, or relative and ending in '/' (as the Deployment compiler checks it).
_FRAME_PREFIX = re.compile(r"^(?:[A-Za-z0-9_][A-Za-z0-9_/]{0,126}/)?$")
_ROS_NAMESPACE = re.compile(r"^(?:/[A-Za-z_][A-Za-z0-9_]{0,62}){1,8}$")
_ROS_ABSOLUTE_TOPIC = re.compile(r"(?:/[A-Za-z_][A-Za-z0-9_]*)+")
_ROS_PACKAGE = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
_LAUNCH_FILE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,126}\.launch\.(?:py|xml|yaml)$")


def parse_image(reference: object) -> tuple[str, str | None, str | None]:
    """`repository[:tag][@sha256:...]` -> (repository, tag, digest). A tag or a digest is required; `latest` is
    refused (the reference must name a version)."""
    if not isinstance(reference, str) or not 1 <= len(reference) <= 255:
        raise StarterError("starter_image_reference_invalid", "not a bounded string")
    rest, digest = reference, None
    if "@" in rest:
        rest, digest = rest.split("@", 1)
        if not _DIGEST.fullmatch(digest):
            raise StarterError("starter_image_reference_invalid", "digest must be sha256:<64 hex>")
    tag = None
    if ":" in rest.rsplit("/", 1)[-1]:
        rest, tag = rest.rsplit(":", 1)
        if not _TAG.fullmatch(tag) or tag == "latest":
            raise StarterError("starter_image_reference_invalid", "tag must name a version (not latest)")
    if not _REPOSITORY.fullmatch(rest):
        raise StarterError("starter_image_reference_invalid", "repository")
    if tag is None and digest is None:
        raise StarterError("starter_image_reference_invalid", "a tag or a digest is required")
    return rest, tag, digest


def allowed_image(config: StarterConfig, template: str, reference: object) -> str:
    repository, _tag, _digest = parse_image(reference)
    if repository not in config.allowed_repositories.get(template, ()):
        raise StarterError("starter_image_not_allowed", repository)
    return str(reference)


def _read_sysfs(path: str) -> str | None:
    try:
        with open(path, encoding="ascii") as handle:
            return handle.read().strip()
    except (OSError, UnicodeDecodeError):
        return None


def realsense_nodes(sysfs_usb: str = "/sys/bus/usb/devices") -> list[str]:
    """The /dev/bus/usb nodes of the supported RealSense cameras connected (one per physical USB device: sysfs
    entries without ':' are devices, those with one their interfaces), sorted."""
    try:
        entries = sorted(os.listdir(sysfs_usb))
    except OSError:
        entries = []
    nodes = []
    for entry in entries:
        if ":" in entry:
            continue
        base = os.path.join(sysfs_usb, entry)
        if (_read_sysfs(os.path.join(base, "idVendor")) != INTEL_USB_VENDOR
                or _read_sysfs(os.path.join(base, "idProduct")) not in REALSENSE_USB_PRODUCTS):
            continue
        bus, dev = _read_sysfs(os.path.join(base, "busnum")), _read_sysfs(os.path.join(base, "devnum"))
        if bus and dev and bus.isdigit() and dev.isdigit():
            nodes.append(f"/dev/bus/usb/{int(bus):03d}/{int(dev):03d}")
    return sorted(nodes)


def sole_camera_node(sysfs_usb: str = "/sys/bus/usb/devices") -> str:
    """No serial given: the node of the only supported RealSense camera connected; typed refusal on none or several."""
    nodes = realsense_nodes(sysfs_usb)
    if not nodes:
        raise StarterError("starter_camera_not_found", "no supported RealSense camera is connected")
    if len(nodes) > 1:
        raise StarterError("starter_camera_ambiguous",
                           f"{len(nodes)} RealSense cameras are connected; give the camera's serial")
    return nodes[0]


# librealsense's physical port of a USB camera (RSUSB backend): <bus>-<port path>-<device address>.
_USB_PORT = re.compile(r"^([0-9]{1,3})-[0-9]{1,3}(?:\.[0-9]{1,3}){0,6}-([0-9]{1,3})$")


def probed_camera_node(output: str, serial: str, sysfs_usb: str = "/sys/bus/usb/devices") -> str:
    """The node of the camera whose label/SDK serial is `serial`, from the camera probe's output (its `Device info`
    blocks: `Serial Number` and `Physical Port`); the node must be a supported RealSense camera connected now."""
    ports: list[str] = []
    current_serial = current_port = None
    for line in [*output.splitlines(), "Device info:"]:
        if line.strip().startswith("Device info"):
            if current_serial == serial and current_port is not None:
                ports.append(current_port)
            current_serial = current_port = None
            continue
        key, separator, value = line.partition(":")
        if separator and key.strip() == "Serial Number":
            current_serial = value.strip()
        elif separator and key.strip() == "Physical Port":
            current_port = value.strip()
    if len(ports) > 1:
        raise StarterError("starter_camera_ambiguous", f"several cameras report serial {serial}")
    match = _USB_PORT.fullmatch(ports[0]) if ports else None
    node = f"/dev/bus/usb/{int(match.group(1)):03d}/{int(match.group(2)):03d}" if match else None
    if node is None or node not in realsense_nodes(sysfs_usb):
        raise StarterError("starter_camera_not_found", serial)
    return node


def text(value: str, limit: int) -> str:
    """Output text as the protocol carries it: valid NFC UTF-8 (the host parses canonical JSON), at most `limit`
    characters from the end."""
    return unicodedata.normalize("NFC", value)[-limit:]


# ---------------------------------------------------------------------------------------------------------------------
# Template: Docker Engine API create bodies
# ---------------------------------------------------------------------------------------------------------------------

def container_name(template: str, component_id: str, building: bool = False, *, handeye_scope: str = "") -> str:
    if building:
        return f"manyforge-engines-{component_id}"
    return {"perception": f"manyforge-perception-{component_id}",
            "realsense_driver": f"manyforge-camera-{component_id}",
            "handeye": f"manyforge-handeye-{handeye_scope}" if handeye_scope else "manyforge-handeye"}[template]


def probe_container_name(component_id: str) -> str:
    return f"manyforge-camera-probe-{component_id}"


def engine_folder(config: StarterConfig, component_id: str) -> str:
    return posixpath.join(config.engine_root, component_id)


def configuration_file(config: StarterConfig, component_id: str) -> str:
    return posixpath.join(config.configuration_root, component_id, "configuration.json")


def _bind(source: str, target: str, read_only: bool) -> dict:
    return {"Type": "bind", "Source": source, "Target": target, "ReadOnly": read_only}


def ros_environment(config: StarterConfig) -> tuple[list[str], list[dict]]:
    """The session's ROS settings for a container (fixed for the session, written before any component starts) and
    the read-only mounts of the files they name."""
    if not config.ros_discovery:
        return [], []
    try:
        with open(posixpath.join(config.ros_discovery, ROS_ENVIRONMENT_FILE), encoding="utf-8") as source:
            variables = json.load(source)
    except (OSError, ValueError) as error:
        raise StarterError("starter_ros_environment_unavailable", str(error)) from error
    if not isinstance(variables, dict):
        raise StarterError("starter_ros_environment_unavailable", "not a JSON object")
    variables = {name: variables[name] for name in ROS_ENVIRONMENT if isinstance(variables.get(name), str)}
    files = sorted({posixpath.basename(variables[name]) for name in ROS_FILES if name in variables})
    mounts = [_bind(posixpath.join(config.ros_discovery, file), posixpath.join(ROS_DISCOVERY_IN_CONTAINER, file), True)
              for file in files]
    return [f"{name}={value}" for name, value in variables.items()], mounts


def _body(config: StarterConfig, template: str, component_id: str, image: str, cmd: list[str],
          host: dict) -> dict:
    environment, mounts = ros_environment(config)
    if mounts:
        host.setdefault("Mounts", []).extend(mounts)
    return {
        "Image": image,
        "Cmd": cmd,
        "Env": environment,
        "User": config.container_user,
        "Labels": {"manyforge.component_id": component_id, "manyforge.template": template},
        "HostConfig": {
            "SecurityOpt": ["no-new-privileges:true"],
            "LogConfig": {"Type": "json-file",
                          "Config": {"max-size": config.log_max_size, "max-file": str(config.log_max_files)}},
            **host,
        },
    }


def _gpu(config: StarterConfig) -> dict:
    return ({"DeviceRequests": [{"Driver": "", "Count": -1, "Capabilities": [["gpu"]]}]} if config.gpu else {})


def perception_start_body(config: StarterConfig, component_id: str, image: str, launch: dict,
                          ros_namespace: str) -> dict:
    mounts = [_bind(root, root, True) for root in config.model_roots]
    if config.mesh_store:
        mounts.append(_bind(config.mesh_store, MESHES_IN_CONTAINER, True))
    mounts += [_bind(configuration_file(config, component_id), CONFIGURATION_IN_CONTAINER, True),
               _bind(engine_folder(config, component_id), ENGINES_IN_CONTAINER, True)]
    cmd = ["ros2", "launch", launch["package"], launch["launch_file"],
           f"namespace:={ros_namespace}", f"component_id:={component_id}",
           f"configuration_file:={CONFIGURATION_IN_CONTAINER}", f"engine_dir:={ENGINES_IN_CONTAINER}"]
    return _body(config, "perception", component_id, image, cmd,
                 {"NetworkMode": "host", "IpcMode": "host", "Mounts": mounts, **_gpu(config)})


def build_engines_body(config: StarterConfig, component_id: str, image: str) -> dict:
    mounts = [_bind(root, root, True) for root in config.model_roots]
    mounts += [_bind(configuration_file(config, component_id), CONFIGURATION_IN_CONTAINER, True),
               # the only writable mount the starter ever makes: this component's engine folder
               _bind(engine_folder(config, component_id), ENGINES_IN_CONTAINER, False)]
    cmd = [*config.engine_builder, CONFIGURATION_IN_CONTAINER, ENGINES_IN_CONTAINER]
    return _body(config, "perception", component_id, image, cmd,
                 {"NetworkMode": "none", "Mounts": mounts, **_gpu(config)})


def _every_usb_device(host: dict) -> None:
    host["DeviceCgroupRules"] = [f"c {USB_DEVICE_MAJOR}:* rmw"]
    host["Mounts"] = [_bind("/dev/bus/usb", "/dev/bus/usb", False)]


def realsense_start_body(config: StarterConfig, component_id: str, image: str, serial: str | None,
                         camera_model: str, ros_namespace: str, frame_prefix: str, camera_node: str | None) -> dict:
    """`camera_node`: the camera's /dev/bus/usb node, the only USB device the container gets ("device_node"; None with
    "usb_class"). `serial`: the label/SDK serial the driver also selects by; None: the driver takes the one camera
    it sees."""
    host: dict = {"NetworkMode": "host", "IpcMode": "host"}     # Fast DDS shared memory to perception (OD-345)
    if config.default_runtime_is_nvidia:
        host["Runtime"] = "runc"
    if config.usb_access == "device_node":
        if camera_node is None:
            raise StarterError("starter_camera_not_found", serial or "")
        host["Devices"] = [{"PathOnHost": camera_node, "PathInContainer": camera_node, "CgroupPermissions": "rwm"}]
    else:
        _every_usb_device(host)
    # Profile, alignment, TF off and global time are the camera model's parameters file in the image
    # (/opt/manyforge/realsense/<camera_model>.params.yaml); the starter adds the instance values only. The node is
    # `camera` (frame ids camera_*, the model's links); the frame prefix names the component's frames.
    cmd = ["ros2", "run", "realsense2_camera", "realsense2_camera_node", "--ros-args",
           "--params-file", f"/opt/manyforge/realsense/{camera_model}.params.yaml",
           "-r", f"__ns:={ros_namespace}"]
    if serial is not None:
        cmd += ["-p", f"serial_no:=_{serial}"]              # leading '_' keeps a numeric serial a string
    cmd += ["-p", "camera_name:=camera"]
    if frame_prefix:                                       # empty: the driver's default, no prefix
        cmd += ["-p", f"tf_prefix:={frame_prefix}"]
    body = _body(config, "realsense_driver", component_id, image, cmd, host)
    # The container user has no home: ROS logs go to /tmp, as the hand-eye container's.
    body["Env"].append("ROS_LOG_DIR=/tmp/ros-log")
    if config.default_runtime_is_nvidia:
        body["Env"].append("NVIDIA_VISIBLE_DEVICES=void")
    return body


def realsense_probe_body(config: StarterConfig, component_id: str, image: str) -> dict:
    """The camera probe: librealsense's enumeration (CAMERA_PROBE_COMMAND) in the driver image, run once at a
    driver start that names a serial. It sees every USB device to find that camera, has no network and exits."""
    host: dict = {"NetworkMode": "none"}
    if config.default_runtime_is_nvidia:
        host["Runtime"] = "runc"
    _every_usb_device(host)
    body = _body(config, "realsense_driver", component_id, image, list(CAMERA_PROBE_COMMAND), host)
    if config.default_runtime_is_nvidia:
        body["Env"].append("NVIDIA_VISIBLE_DEVICES=void")
    return body


def handeye_start_body(config: StarterConfig, component_id: str, image: str,
                       image_topic: str, camera_info_topic: str) -> dict:
    # The camera driver owns the hardware. Calibration reads its ROS topics
    # and serves its session on the image's configured localhost endpoint.
    host = {"NetworkMode": "host", "IpcMode": "host", "ReadonlyRootfs": True,
            "Tmpfs": {"/tmp": "rw,nosuid,nodev,mode=1777"}}
    if config.default_runtime_is_nvidia:
        host["Runtime"] = "runc"
    cmd = ["python3", "-m", "manyforge_handeye", "--ros-args",
           "-p", f"image_topic:={image_topic}", "-p", f"camera_info_topic:={camera_info_topic}"]
    body = _body(config, "handeye", component_id, image, cmd, host)
    body["Env"].append("ROS_LOG_DIR=/tmp/ros-log")
    body["Env"].append("MANYFORGE_HANDEYE_PORT=0")
    if config.default_runtime_is_nvidia:
        body["Env"].append("NVIDIA_VISIBLE_DEVICES=void")
    return body


# ---------------------------------------------------------------------------------------------------------------------
# Docker seam (production: docker_api.DockerEngine)
# ---------------------------------------------------------------------------------------------------------------------

class DockerError(Exception):
    """A Docker Engine API error answer: its HTTP status and message."""

    def __init__(self, status: int, message: str):
        super().__init__(f"{status}: {message}")
        self.status = status
        self.message = message


class Docker(Protocol):
    def image_present(self, reference: str) -> bool: ...
    def create(self, name: str, body: dict) -> str: ...
    def start(self, name: str) -> None: ...
    def container_owner(self, container_id: str) -> tuple[str, str, str] | None: ...
    def wait(self, name: str) -> int | None: ...
    def logs_tail(self, name: str, lines: int) -> str: ...
    def follow_logs(self, name: str, on_line: Callable[[str], None]) -> None: ...
    def stop(self, name: str, grace_s: int) -> None: ...
    def remove(self, name: str) -> None: ...


Emit = Callable[[dict], None]


def _thread(fn: Callable[[], None], *, daemon: bool = True) -> None:
    threading.Thread(target=fn, daemon=daemon).start()


def _write_file(path: str, content: str) -> None:
    """Written whole, then renamed into place: a container only ever reads a complete file."""
    os.makedirs(posixpath.dirname(path), exist_ok=True)
    staged = path + ".staged"
    with open(staged, "w", encoding="utf-8") as handle:
        handle.write(content)
    os.replace(staged, path)


@dataclass
class _EngineBuild:
    inputs: tuple[str, str]
    subscribers: list[Emit]


@dataclass
class _Entry:
    stopping: bool = False
    container_id: str | None = None
    build: _EngineBuild | None = None


class Starter:
    """One per starter process. `handle` validates and answers at once (`succeeded`, `accepted` or a typed
    `failed`); Docker work runs on `spawn` (a thread by default) and reports through `emit`: started | start_failed |
    exited | stopped | stop_failed | progress | engines_built | engines_failed."""

    def __init__(self, config: StarterConfig, docker: Docker, *,
                 spawn: Callable[[Callable[[], None]], None] | None = None,
                 sysfs_usb: str = "/sys/bus/usb/devices",
                 makedirs: Callable[[str], None] = lambda path: os.makedirs(path, exist_ok=True),
                 isdir: Callable[[str], bool] = os.path.isdir,
                 write_file: Callable[[str, str], None] = _write_file):
        self.config = config
        self.docker = docker
        self.spawn = _thread if spawn is None else spawn
        # Python drains already accepted Stop workers on orderly exit. Other
        # workers may be observing running containers and do not hold it open.
        self.spawn_stop = (lambda work: _thread(work, daemon=False)) if spawn is None else spawn
        self.sysfs_usb = sysfs_usb
        self.makedirs = makedirs        # the engine root is mounted read-write into the starter for this only
        self.isdir = isdir
        self.write_file = write_file
        # Running or building containers by name (C3: at most max_containers). Its lock guards the table only.
        self._entries: dict[str, _Entry] = {}
        self._lock = threading.Lock()
        # Nothing touches Docker here: no start-up clean-up (OD-116).

    # -- request handling -------------------------------------------------------------------------------------------
    def handle(self, request: object, emit: Emit) -> dict:
        request_id = request.get("id") if isinstance(request, dict) else None
        if not isinstance(request_id, int) or isinstance(request_id, bool):
            request_id = None
        try:
            action, template, component_id, container, values = self._validate(request)
            result = getattr(self, f"_{action}")(template, component_id, container, values, emit)
            return {"v": PROTOCOL_VERSION, "id": request_id, **result}
        except StarterError as error:
            return {"v": PROTOCOL_VERSION, "id": request_id, "outcome": "failed",
                    "error": {"code": error.code, "detail": text(error.detail, DETAIL_BYTES)}}

    def _validate(self, request: object) -> tuple[str, str, str, dict, dict]:
        if (not isinstance(request, dict) or request.get("v") != PROTOCOL_VERSION
                or not isinstance(request.get("id"), int) or isinstance(request.get("id"), bool)):
            raise StarterError("starter_request_invalid",
                               "expected {v: 1, id, action, component_id, container, values}")
        unknown = set(request) - {"v", "id", "action", "component_id", "container", "values"}
        if unknown:
            raise StarterError("starter_request_invalid", f"unknown fields {sorted(unknown)}")
        action = request.get("action")
        if action not in ACTIONS:
            raise StarterError("starter_action_unknown", str(action)[:80])
        container = request.get("container")
        if not isinstance(container, dict):
            raise StarterError("starter_container_invalid", "container must be an object")
        template = container.get("template")
        if template not in TEMPLATES:
            raise StarterError("starter_template_unknown", str(template)[:80])
        if action not in OFFERED[template]:
            raise StarterError("starter_action_not_offered", f"{template}/{action}")
        component_id = request.get("component_id")
        if not isinstance(component_id, str) or not _COMPONENT_ID.fullmatch(component_id):
            raise StarterError("starter_component_id_invalid", repr(component_id)[:80])
        if sorted(container) != list(CONTAINER_MEMBERS[template]):
            raise StarterError("starter_container_invalid",
                               f"{template} takes exactly {', '.join(CONTAINER_MEMBERS[template])}")
        checked_container = {"image": allowed_image(self.config, template, container["image"])}
        if "launch" in container:
            launch = container["launch"]
            if (not isinstance(launch, dict) or sorted(launch) != ["launch_file", "package"]
                    or not isinstance(launch["package"], str) or not _ROS_PACKAGE.fullmatch(launch["package"])
                    or not isinstance(launch["launch_file"], str)
                    or not _LAUNCH_FILE.fullmatch(launch["launch_file"])):
                raise StarterError("starter_container_invalid", "launch must be {package, launch_file}")
            checked_container["launch"] = launch
        values = request.get("values", {})
        if not isinstance(values, dict):
            raise StarterError("starter_request_invalid", "values must be an object")
        wanted = VALUES.get((template, action), ())
        extra = set(values) - set(wanted) - set(OPTIONAL_VALUES.get((template, action), ()))
        if extra:
            raise StarterError("starter_value_unexpected", ",".join(sorted(extra)))
        for key in wanted:
            if key not in values:
                raise StarterError("starter_value_missing", key)
        checked: dict = {}
        for key in ("image_topic", "camera_info_topic"):
            if key in values:
                topic = values[key]
                if not isinstance(topic, str) or not _ROS_ABSOLUTE_TOPIC.fullmatch(topic):
                    raise StarterError("starter_value_invalid", key)
                checked[key] = topic
        if "container_id" in values:
            container_id = values["container_id"]
            if not isinstance(container_id, str) or not _CONTAINER_ID.fullmatch(container_id):
                raise StarterError("starter_value_invalid", "container_id")
            checked["container_id"] = container_id
        if "ros_namespace" in values:
            if not isinstance(values["ros_namespace"], str) or not _ROS_NAMESPACE.fullmatch(values["ros_namespace"]):
                raise StarterError("starter_value_invalid", "ros_namespace")
            checked["ros_namespace"] = values["ros_namespace"]
        if "configuration" in values:
            configuration = values["configuration"]
            if (not isinstance(configuration, str)
                    or len(configuration.encode("utf-8")) > CONFIGURATION_MAX_BYTES):
                raise StarterError("starter_value_invalid", "configuration")
            checked["configuration"] = configuration
        if "camera_serial" in values:
            serial = values["camera_serial"]
            if not isinstance(serial, str) or not _SERIAL.fullmatch(serial):
                raise StarterError("starter_value_invalid", "camera_serial")
            checked["camera_serial"] = serial
        if "camera_model" in values:
            if values["camera_model"] not in _CAMERA_MODELS:
                raise StarterError("starter_value_invalid", "camera_model")
            checked["camera_model"] = values["camera_model"]
        if "frame_prefix" in values:
            if not isinstance(values["frame_prefix"], str) or not _FRAME_PREFIX.fullmatch(values["frame_prefix"]):
                raise StarterError("starter_value_invalid", "frame_prefix")
            checked["frame_prefix"] = values["frame_prefix"]
        return action, template, component_id, checked_container, checked

    # -- the table ---------------------------------------------------------------------------------------------------
    def _claim(self, name: str) -> _Entry:
        entry = _Entry()
        with self._lock:
            self._claim_locked(name, entry)
        return entry

    def _claim_locked(self, name: str, entry: _Entry) -> None:
        if name in self._entries:
            raise StarterError("starter_container_name_in_use", name)
        if len(self._entries) >= self.config.max_containers:
            raise StarterError("starter_capacity_exceeded", str(self.config.max_containers))
        self._entries[name] = entry

    def _release(self, name: str, entry: _Entry) -> None:
        with self._lock:
            if self._entries.get(name) is entry:
                del self._entries[name]

    def detach(self, emit: Emit) -> None:
        """The connection ended. Its wait ends, but any engine build continues."""
        with self._lock:
            for entry in self._entries.values():
                if entry.build is not None and emit in entry.build.subscribers:
                    entry.build.subscribers.remove(emit)

    # -- actions -----------------------------------------------------------------------------------------------------
    def _image_present(self, template: str, component_id: str, container: dict, values: dict, emit: Emit) -> dict:
        try:
            present = self.docker.image_present(container["image"])
        except (DockerError, OSError) as error:
            raise StarterError("starter_docker_failed", str(error)) from error
        return {"outcome": "succeeded", "result": {"present": present}}

    def _start(self, template: str, component_id: str, container: dict, values: dict, emit: Emit) -> dict:
        image = container["image"]
        if template == "realsense_driver":
            serial = values.get("camera_serial")

            def body() -> dict:
                # Resolved once per start (Prepare, Recover), never while the driver runs (OD-653 (A)).
                return realsense_start_body(self.config, component_id, image, serial, values["camera_model"],
                                            values["ros_namespace"], values["frame_prefix"],
                                            self._camera_node(component_id, image, serial))
            configuration = None
        elif template == "handeye":
            fixed = handeye_start_body(self.config, component_id, image,
                                       values["image_topic"], values["camera_info_topic"])
            body = lambda: fixed    # noqa: E731
            configuration = None
        else:
            if not self.isdir(engine_folder(self.config, component_id)):
                raise StarterError("starter_engines_absent", engine_folder(self.config, component_id))
            fixed = perception_start_body(self.config, component_id, image, container["launch"],
                                          values["ros_namespace"])
            body = lambda: fixed    # noqa: E731
            configuration = values["configuration"]
        name = container_name(template, component_id, handeye_scope=self.config.handeye_scope)
        entry = self._claim(name)
        self.spawn(lambda: self._run_and_wait(component_id, name, entry, body, configuration, emit,
                                               handeye=template == "handeye"))
        return {"outcome": "accepted"}

    def _camera_node(self, component_id: str, image: str, serial: str | None) -> str | None:
        """The camera's node for "device_node" (None for "usb_class"). Without a serial, the only supported
        RealSense camera (sysfs); with one, the camera the probe reports with that label/SDK serial."""
        if serial is None:
            node = sole_camera_node(self.sysfs_usb)
            return node if self.config.usb_access == "device_node" else None
        if self.config.usb_access != "device_node":
            return None         # the driver sees every USB device and selects by serial itself
        return probed_camera_node(self._probe_cameras(component_id, image), serial, self.sysfs_usb)

    def _probe_cameras(self, component_id: str, image: str) -> str:
        """Runs the camera probe and returns its output; its exact container is always removed. The probe runs
        under the component's claimed name, so one component never probes twice at once."""
        name = probe_container_name(component_id)
        try:
            probe_id = self.docker.create(name, realsense_probe_body(self.config, component_id, image))
        except DockerError as error:
            if error.status == 409:
                raise StarterError("starter_container_name_in_use", error.message) from error
            if error.status == 404:
                raise StarterError("starter_image_absent", image) from error
            raise StarterError("starter_docker_failed", str(error)) from error
        except OSError as error:
            raise StarterError("starter_docker_failed", str(error)) from error
        failure, exited, output = None, False, ""
        try:
            self.docker.start(probe_id)
            self.docker.wait(probe_id)
            exited = True
            output = self.docker.logs_tail(probe_id, CAMERA_PROBE_OUTPUT_LINES)
        except (DockerError, OSError) as error:
            failure = StarterError("starter_docker_failed", f"camera probe: {error}")
        try:
            if not exited:          # never inferred from a failed wait: stopped explicitly
                self.docker.stop(probe_id, self.config.stop_grace_s)
            self.docker.remove(probe_id)
        except (DockerError, OSError) as error:
            raise StarterError("starter_container_remove_failed", f"{name}: {error}") from error
        if failure is not None:
            raise failure
        return output

    def _create_and_start(self, name: str, body: dict, *, handeye: bool = False) -> str:
        """Creates and starts the container; its id. Typed failures."""
        try:
            container_id = self.docker.create(name, body)
        except DockerError as error:
            if error.status == 409:
                raise StarterError("starter_container_name_in_use", error.message) from error
            if error.status == 404:
                raise StarterError("starter_image_absent", body["Image"]) from error
            raise StarterError("starter_docker_failed", str(error)) from error
        except OSError as error:
            raise StarterError("starter_docker_failed", str(error)) from error
        try:
            self.docker.start(container_id if handeye else name)
        except (DockerError, OSError) as error:
            if handeye:
                raise self._failed_handeye_start(container_id, str(error)) from error
            raise StarterError("starter_docker_failed", str(error)) from error
        return container_id

    def _failed_handeye_start(self, container_id: str, detail: str) -> StarterError:
        # No process handle was delivered. Retire only the occurrence this
        # Start created, whether it exited or a log/launch failure hid its state.
        try:
            tail = self.docker.logs_tail(container_id, OUTPUT_TAIL_LINES)
        except (DockerError, OSError):
            tail = ""
        try:
            self.docker.stop(container_id, self.config.stop_grace_s)
            self.docker.remove(container_id)
        except (DockerError, OSError) as error:
            detail += f"; could not retire hand-eye container: {error}"
        return StarterError("starter_docker_failed", detail, text(tail, OUTPUT_TAIL_BYTES))

    def _follow_handeye(self, component_id: str, name: str, container_id: str, entry: _Entry, emit: Emit) -> None:
        service_port = None
        ready_prefix = HANDEYE_READY + " "
        status_prefix = HANDEYE_STATUS + " "

        def line(value: str) -> None:
            nonlocal service_port
            if service_port is None and value.startswith(ready_prefix):
                port = value.removeprefix(ready_prefix)
                if re.fullmatch(r"[0-9]{1,5}", port) and 1 <= int(port) <= 65535:
                    service_port = int(port)
                    emit(_event("handeye_ready", component_id, container=name, service_port=service_port))
            elif service_port is not None and value.startswith(status_prefix):
                status = value.removeprefix(status_prefix)
                if status in HANDEYE_STATES:
                    emit(_event("handeye_status", component_id, container=name, status=status))

        try:
            self.docker.follow_logs(container_id, line)
        except (DockerError, OSError) as error:
            with self._lock:
                stopping = entry.stopping
            if service_port is None and not stopping:
                # The caller already owns the exact ID and can retire it.
                emit(_event("start_failed", component_id, container=name,
                            error={"code": "starter_docker_failed", "detail": text(str(error), DETAIL_BYTES)}))

    def _run_and_wait(self, component_id: str, name: str, entry: _Entry, body: Callable[[], dict],
                      configuration: str | None, emit: Emit, *, handeye: bool) -> None:
        try:
            if configuration is not None:
                self.write_file(configuration_file(self.config, component_id), configuration)
            container_id = self._create_and_start(name, body(), handeye=handeye)
        except StarterError as error:
            self._release(name, entry)
            logs = {"output_tail": error.output_tail} if error.output_tail else {}
            emit(_event("start_failed", component_id, container=name,
                        error={"code": error.code, "detail": text(error.detail, DETAIL_BYTES)}, **logs))
            return
        except OSError as error:    # the configuration file
            self._release(name, entry)
            emit(_event("start_failed", component_id, container=name,
                        error={"code": "starter_docker_failed", "detail": text(str(error), DETAIL_BYTES)}))
            return
        with self._lock:
            entry.container_id = container_id
        emit(_event("started", component_id, container=name, container_id=container_id))
        if handeye:
            self._follow_handeye(component_id, name, container_id, entry, emit)
        # Docker's wait blocks until the container exits: the exit is the fault signal. No polling, no time limit.
        try:
            exit_code, confirmed = self.docker.wait(container_id), True
        except (DockerError, OSError):
            exit_code, confirmed = None, False
        try:
            tail = self.docker.logs_tail(container_id, OUTPUT_TAIL_LINES)
        except (DockerError, OSError):
            tail = ""
        with self._lock:
            requested = entry.stopping
        removal: dict = {}
        if confirmed and not requested:
            # OD-653 (C): an unrequested exit. The owner removes that exact exited container (Docker outside the
            # lock) before it releases the name, so a later start, also after a restart of the execution host, is
            # not refused by a leftover. A Stop meanwhile (same id) removes it too: both removals are idempotent.
            # A failed wait proves no exit: then nothing is removed; the caller's exact-id stop retires it.
            try:
                self.docker.remove(container_id)
            except (DockerError, OSError) as error:
                removal = {"error": {"code": "starter_container_remove_failed",
                                     "detail": text(str(error), DETAIL_BYTES)}}
        if not requested:
            self._release(name, entry)
        emit(_event("exited", component_id, container=name, exit_code=exit_code, requested=requested,
                    output_tail=text(tail, OUTPUT_TAIL_BYTES), **removal))

    def _stop(self, template: str, component_id: str, container: dict, values: dict, emit: Emit) -> dict:
        name = container_name(template, component_id, handeye_scope=self.config.handeye_scope)
        container_id = values["container_id"]
        with self._lock:
            entry = self._entries.get(name)
            if entry is not None and entry.container_id == container_id:
                entry.stopping = True
            else:
                entry = None

        def work() -> None:
            try:
                # The ID stays exact across a reconnect or a same-name Start.
                owner = self.docker.container_owner(container_id)
                if owner is not None and owner != (name, component_id, template):
                    raise StarterError("starter_value_invalid", "container_id does not belong to this component")
                if owner is not None:
                    self.docker.stop(container_id, self.config.stop_grace_s)
                    self.docker.remove(container_id)
            except StarterError as error:
                emit(_event("stop_failed", component_id, container=name,
                            error={"code": error.code, "detail": text(error.detail, DETAIL_BYTES)}))
                return
            except (DockerError, OSError) as error:
                emit(_event("stop_failed", component_id, container=name,
                            error={"code": "starter_docker_failed", "detail": text(str(error), DETAIL_BYTES)}))
                return
            if entry is not None:
                self._release(name, entry)
            emit(_event("stopped", component_id, container=name))
        self.spawn_stop(work)
        return {"outcome": "accepted"}

    def _build_engines(self, template: str, component_id: str, container: dict, values: dict, emit: Emit) -> dict:
        name = container_name(template, component_id, building=True)
        image, configuration = container["image"], values["configuration"]
        inputs = (image, configuration)
        body = build_engines_body(self.config, component_id, image)
        with self._lock:
            existing = self._entries.get(name)
            if existing is not None and existing.build is not None and existing.build.inputs == inputs:
                if emit not in existing.build.subscribers:
                    existing.build.subscribers.append(emit)
                return {"outcome": "accepted"}
            build = _EngineBuild(inputs, [emit])
            entry = _Entry(build=build)
            self._claim_locked(name, entry)

        def publish(event: dict, *, complete: bool = False) -> None:
            with self._lock:
                subscribers = tuple(build.subscribers)
                if complete and self._entries.get(name) is entry:
                    del self._entries[name]
            for subscriber in subscribers:
                subscriber(event)

        def work() -> None:
            try:
                self.makedirs(engine_folder(self.config, component_id))
                self.write_file(configuration_file(self.config, component_id), configuration)
                self._create_and_start(name, body)
            except StarterError as error:
                publish(_event("engines_failed", component_id, exit_code=None,
                               error={"code": error.code, "detail": text(error.detail, DETAIL_BYTES)}), complete=True)
                return
            except OSError as error:
                publish(_event("engines_failed", component_id, exit_code=None,
                               error={"code": "starter_docker_failed", "detail": text(str(error), DETAIL_BYTES)}),
                        complete=True)
                return
            # The builder's own lines are the action's steps (OD-214: observable, no time limit).
            try:
                self.docker.follow_logs(name, lambda line: publish(
                    _event("progress", component_id, line=text(line, PROGRESS_LINE_BYTES))))
                exit_code = self.docker.wait(name)
            except (DockerError, OSError):
                exit_code = None
            tail = ""
            if exit_code != 0:
                try:
                    tail = self.docker.logs_tail(name, OUTPUT_TAIL_LINES)
                except (DockerError, OSError):
                    pass
            try:
                self.docker.remove(name)
            except (DockerError, OSError):
                pass        # a leftover build container refuses the next build with name_in_use; nothing hidden
            if exit_code == 0:
                publish(_event("engines_built", component_id), complete=True)
            else:
                publish(_event("engines_failed", component_id, exit_code=exit_code,
                               output_tail=text(tail, OUTPUT_TAIL_BYTES),
                               error={"code": "starter_docker_failed",
                                      "detail": f"the engine builder exited with {exit_code}"}), complete=True)
        self.spawn(work)
        return {"outcome": "accepted"}


def _event(event: str, component_id: str, **fields) -> dict:
    return {"v": PROTOCOL_VERSION, "event": event, "component_id": component_id, **fields}
