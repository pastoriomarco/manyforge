"""Generate the session's ROS configuration once, before ROS starts (OD-672).

The site's `ros` section (run_session.site_ros) chooses the middleware, the
domain and the discovery: `ros_default` (the shipped default; plain ROS: no
generated discovery profile, ROS_AUTOMATIC_DISCOVERY_RANGE=SUBNET),
`this_host` (generated, loopback only) or `listed_hosts` (generated, this host
plus the listed hosts over one interface).
ROS variables the operator set at start-up take precedence (discovery `manual`;
RMW_IMPLEMENTATION and ROS_DOMAIN_ID over the middleware and the domain).

The result is fixed for the session and given identically to the cell's own
processes, every component container (component-environment.json, read by the
container starter), the optional medkit sidecar (environment.json) and the
cell's Zenoh router (router.env); with `listed_hosts`, each listed host gets a
ready-to-use peer kit (peer-kits/<host>/).
"""
from __future__ import annotations

import ctypes
from dataclasses import dataclass
import ipaddress
import json
from pathlib import Path
import re
import select
import shlex
import socket
from typing import Mapping
from xml.etree import ElementTree as xml

from scripts.lib.export_retention import run_session

RosDiscoverySettingsError = run_session.RosDiscoverySettingsError

MANUAL_VARIABLES = (
    "ROS_AUTOMATIC_DISCOVERY_RANGE", "ROS_STATIC_PEERS",
    "FASTRTPS_DEFAULT_PROFILES_FILE", "FASTDDS_DEFAULT_PROFILES_FILE",
    "CYCLONEDDS_URI", "ZENOH_ROUTER_CONFIG_URI", "ZENOH_SESSION_CONFIG_URI",
    "ZENOH_CONFIG_OVERRIDE", "ROS_DISCOVERY_SERVER", "ROS_SUPER_CLIENT",
)
# Manual variables whose value is the setting itself (no file on this host):
# they reach the component containers unchanged.
MANUAL_VALUES = ("ROS_AUTOMATIC_DISCOVERY_RANGE", "ROS_STATIC_PEERS",
                 "ROS_DISCOVERY_SERVER", "ROS_SUPER_CLIENT", "ZENOH_CONFIG_OVERRIDE")
# The ROS settings a container gets; the container starter applies only these
# (manyforge_container_starter.starter.ROS_ENVIRONMENT, kept equal).
CONTAINER_VARIABLES = ("RMW_IMPLEMENTATION", "ROS_DOMAIN_ID", *MANUAL_VALUES,
                       "FASTDDS_DEFAULT_PROFILES_FILE", "CYCLONEDDS_URI")
# The container variables that name a file of the session's folder; a container mounts just those files (read-only)
# under MOUNT (manyforge_container_starter.starter.ROS_FILES, kept equal).
CONTAINER_FILES = ("FASTDDS_DEFAULT_PROFILES_FILE", "CYCLONEDDS_URI")
MOUNT = Path("/tmp/manyforge-discovery")
# The session's folder in the runtime state's current session (created by start preparation).
FOLDER = "ros-discovery"
FAST_DDS = run_session.ROS_MIDDLEWARES["fast_dds"]
LOOPBACK = {4: "127.0.0.1", 6: "::1"}
ZENOH_PORT = 7447
SOCKET_BUFFER = 4 * 1024 * 1024  # Fast DDS UDP socket buffers (bytes)
PEER_KITS = "peer-kits"
HOST_BUFFERS = "docs/operations/DEVELOPMENT_WORKBENCH.md#host-udp-buffers"


class _InterfaceAddress(ctypes.Structure):
    """Linux getifaddrs ABI. The sockaddr starts with sa_family_t."""
    pass


_InterfaceAddress._fields_ = [
    ("next", ctypes.POINTER(_InterfaceAddress)),
    ("name", ctypes.c_char_p),
    ("flags", ctypes.c_uint),
    ("address", ctypes.POINTER(ctypes.c_ushort)),
]


def interface_addresses(interface: str) -> tuple[str, ...]:
    try:
        socket.if_nametoindex(interface)
    except OSError as error:
        raise RosDiscoverySettingsError(
            f"unknown interface {interface!r}", path="ros.interface") from error
    libc = ctypes.CDLL(None, use_errno=True)
    records = ctypes.POINTER(_InterfaceAddress)()
    if libc.getifaddrs(ctypes.byref(records)) != 0:
        raise RosDiscoverySettingsError(
            f"cannot read addresses on interface {interface!r}", path="ros.interface")
    addresses: dict[str, None] = {}
    try:
        row = records
        while row:
            entry = row.contents
            row = entry.next
            if entry.name != interface.encode() or not entry.address or not entry.flags & 1:
                continue
            family = entry.address[0]
            if family in (socket.AF_INET, socket.AF_INET6):
                offset, size = (4, 4) if family == socket.AF_INET else (8, 16)
                address = socket.inet_ntop(family, ctypes.string_at(ctypes.addressof(entry.address.contents) + offset, size))
                addresses[address] = None
    finally:
        libc.freeifaddrs(records)
    return tuple(addresses)


def _resolve(host: str) -> tuple[str, ...]:
    try:
        matches = socket.getaddrinfo(host, None, type=socket.SOCK_DGRAM)
    except OSError as error:
        raise RosDiscoverySettingsError(
            f"cannot resolve ROS peer {host!r}", path="ros.hosts") from error
    return tuple(str(ipaddress.ip_address(row[4][0])) for row in matches)


def _version(address: str) -> int:
    return ipaddress.ip_address(address).version


def _link_local(address: str) -> bool:
    ip = ipaddress.ip_address(address)
    return ip.version == 6 and ip.is_link_local


def _element(parent: xml.Element, name: str, text: str) -> None:
    xml.SubElement(parent, name).text = text


def _service_reply_wait(root: xml.Element) -> None:
    # Interim: remove once the ROS distribution's rmw_fastrtps waits for the
    # client's reply reader itself (upstream #956 / Enhanced Service Mapping).
    # rmw_fastrtps applies the data_writer profile "service" to every service
    # reply writer; its max_blocking_time is how long a reply waits for the
    # client's reader to match before being dropped (default 100 ms).
    qos = xml.SubElement(xml.SubElement(root, "data_writer", profile_name="service"), "qos")
    wait = xml.SubElement(xml.SubElement(qos, "reliability"), "max_blocking_time")
    _element(wait, "sec", "2")
    _element(wait, "nanosec", "0")


def _fast_dds(local: tuple[str, ...], peers: tuple[str, ...], *, shared_memory: bool = False) -> xml.Element:
    """`shared_memory`: also Fast DDS's SHM transport, for the component containers that share the host's IPC
    namespace (the camera driver and the perception graph keep shared memory between them, OD-345). Fast DDS
    advertises user data on every transport only while the default unicast locator list is empty, so that profile
    has none: SHM among those containers, UDP still only on the allowed interfaces. The cell's own processes stay
    UDP-only with explicit locators: a killed process leaves its SHM port behind (compose-dev.sh)."""
    root = xml.Element("profiles", xmlns="http://www.eprosima.com/XMLSchemas/fastRTPS_Profiles")
    transports = xml.SubElement(root, "transport_descriptors")
    participant = xml.SubElement(root, "participant", profile_name="manyforge", is_default_profile="true")
    rtps = xml.SubElement(participant, "rtps")
    users = xml.SubElement(rtps, "userTransports")
    if shared_memory:
        descriptor = xml.SubElement(transports, "transport_descriptor")
        _element(descriptor, "transport_id", "manyforge_shm")
        _element(descriptor, "type", "SHM")
        _element(users, "transport_id", "manyforge_shm")
    for family in dict.fromkeys(map(_version, local)):
        descriptor = xml.SubElement(transports, "transport_descriptor")
        transport = f"manyforge_udp{family}"
        _element(descriptor, "transport_id", transport)
        _element(descriptor, "type", f"UDPv{family}")
        # Use the same probe range as rmw_fastrtps's local discovery transport.
        _element(descriptor, "maxInitialPeersRange", "32")
        # A new participant receives every other participant's endpoint announcements at once; at the OS default
        # (net.core.rmem_default, ~208 KiB) that burst can overflow the socket, and a lost announcement waits for
        # the next endpoint-discovery heartbeat (1 s). The kernel caps these at net.core.rmem_max / wmem_max.
        _element(descriptor, "sendBufferSize", str(SOCKET_BUFFER))
        _element(descriptor, "receiveBufferSize", str(SOCKET_BUFFER))
        allowed = xml.SubElement(descriptor, "interfaceWhiteList")
        for address in local:
            if _version(address) == family:
                _element(allowed, "address", address)
        _element(users, "transport_id", transport)
    _element(rtps, "useBuiltinTransports", "false")
    builtin = xml.SubElement(rtps, "builtin")
    for parent, key, addresses in (
        *(() if shared_memory else ((rtps, "defaultUnicastLocatorList", local),)),
        (builtin, "metatrafficUnicastLocatorList", local),
        (builtin, "initialPeersList", peers),
    ):
        group = xml.SubElement(parent, key)
        for address in addresses:
            locator = xml.SubElement(xml.SubElement(group, "locator"), f"udpv{_version(address)}")
            _element(locator, "address", address)
    for kind in ("data_writer", "data_reader"):
        profile = xml.SubElement(root, kind, profile_name=f"manyforge_{kind}", is_default_profile="true")
        qos = xml.SubElement(profile, "qos")
        _element(xml.SubElement(qos, "data_sharing"), "kind", "OFF")
    _service_reply_wait(root)
    return root


def _cyclone(local: tuple[str, ...], peers: tuple[str, ...], family: int) -> xml.Element:
    root = xml.Element("CycloneDDS", xmlns="https://cdds.io/config")
    domain = xml.SubElement(root, "Domain", Id="any")
    general = xml.SubElement(domain, "General")
    _element(general, "Transport", "udp6" if family == 6 else "udp")
    _element(general, "AllowMulticast", "false")
    interfaces = xml.SubElement(general, "Interfaces")
    for address in local:
        xml.SubElement(interfaces, "NetworkInterface", address=address, multicast="false")
    # Request the larger receive buffer for the discovery burst of a joining participant (see _fast_dds). `max` is
    # the size asked for: the kernel caps it at net.core.rmem_max and Cyclone accepts what it gets (`min` would
    # refuse to start). CycloneDDS/Domain/Internal/SocketReceiveBufferSize, Cyclone's configuration reference.
    xml.SubElement(xml.SubElement(domain, "Internal"), "SocketReceiveBufferSize", max=f"{SOCKET_BUFFER // 1024}KiB")
    discovery = xml.SubElement(domain, "Discovery")
    _element(discovery, "ParticipantIndex", "auto")
    initial = xml.SubElement(discovery, "Peers")
    for address in dict.fromkeys((*local, *peers)):
        xml.SubElement(initial, "Peer", Address=f"[{address}]" if family == 6 else address)
    return root


def _tcp(address: str, port: int) -> str:
    host = f"[{address}]" if _version(address) == 6 else address
    return f"tcp/{host}:{port}"


def router_exited(pidfd: int, timeout_ms: int = 0) -> bool:
    """Watch the same daemon even after its numeric PID is reused."""
    ready = select.poll()
    ready.register(pidfd, select.POLLIN)
    return bool(ready.poll(timeout_ms))


# The router's listener as /proc/<pid>/net/tcp{,6} shows it: the generated
# configuration listens on 127.0.0.1, rmw_zenoh's default one (ros_default) on
# [::] (which also takes IPv4 connections to loopback).
_ROUTER_LISTENERS = {
    "tcp": {f"0100007F:{ZENOH_PORT:04X}", f"00000000:{ZENOH_PORT:04X}"},
    "tcp6": {f"{'0' * 32}:{ZENOH_PORT:04X}"},
}


def router_listening(pid: int) -> bool:
    """Check that the cell's router owns the listener, even if the port is in use."""
    proc = Path("/proc") / str(pid)
    listening = set()
    for table, endpoints in _ROUTER_LISTENERS.items():
        try:
            rows = (proc / "net" / table).read_text(encoding="ascii").splitlines()[1:]
        except FileNotFoundError:
            continue  # The router exited, or this host has no IPv6.
        listening |= {row[9] for line in rows if (row := line.split())[1] in endpoints and row[3] == "0A"}
    try:
        if not listening:
            return False
        for descriptor in (proc / "fd").iterdir():
            try:
                target = str(descriptor.readlink())
            except FileNotFoundError:
                continue  # The router closed this descriptor while it started.
            if target.startswith("socket:[") and target[8:-1] in listening:
                return True
    except FileNotFoundError:
        return False
    return False


def _zenoh(local: tuple[str, ...], peers: tuple[str, ...], interface: str | None) -> tuple[str, str]:
    """ZENOH_CONFIG_OVERRIDE for the router and for the sessions: only these keys change rmw_zenoh's own default
    configurations, which keep what ROS needs (timestamping for transient_local, query timeouts). The router
    listens on IPv4 loopback (where the clients connect) and on `local`'s other addresses."""
    common = {"scouting/multicast/enabled": False, "transport/shared_memory/enabled": False}
    router = {
        **common, "mode": "router",
        "listen/endpoints": [_tcp(address, ZENOH_PORT) for address in dict.fromkeys((LOOPBACK[4], *local))],
        "connect/endpoints": [_tcp(address, ZENOH_PORT) + (f"#iface={interface}" if interface else "")
                              for address in peers],
    }
    session = {**common, "mode": "client", "connect/endpoints": [_tcp(LOOPBACK[4], ZENOH_PORT)]}
    return tuple(";".join(f"{key}={json.dumps(value, separators=(',', ':'))}" for key, value in config.items())
                 for config in (router, session))


def _write(path: Path, text: str) -> str:
    path.write_text(text, encoding="utf-8")
    path.chmod(0o400)
    return str(path)


def _write_xml(path: Path, root: xml.Element) -> str:
    xml.ElementTree(root).write(path, encoding="utf-8")
    path.chmod(0o400)
    return str(path)


def _service_wait_profile(directory: Path) -> dict[str, str]:
    """Fast DDS without a generated discovery profile: only the service reply wait is added."""
    root = xml.Element("profiles", xmlns="http://www.eprosima.com/XMLSchemas/fastRTPS_Profiles")
    # Socket sizes only (the built-in transports keep their defaults): without a requested size the sockets get
    # net.core.rmem_default, so raising net.core.rmem_max alone would not help (see _fast_dds).
    rtps = xml.SubElement(xml.SubElement(root, "participant", profile_name="manyforge", is_default_profile="true"), "rtps")
    _element(rtps, "sendSocketBufferSize", str(SOCKET_BUFFER))
    _element(rtps, "listenSocketBufferSize", str(SOCKET_BUFFER))
    _service_reply_wait(root)
    return {"FASTDDS_DEFAULT_PROFILES_FILE": _write_xml(directory / "fastdds.xml", root)}


@dataclass(frozen=True)
class Discovery:
    """The session's effective ROS configuration.

    `status`: what the start-up line, status.json and the GUI badge show.
    `environment`: the ROS variables of the cell's own processes; they win over
    anything a ROS setup script sets later. `starts_router`: the cell runs its
    Zenoh router. The session's files are in `directory`. `shipped_default`:
    plain ROS because the site file names no discovery.
    """

    status: dict[str, object]
    environment: dict[str, str]
    directory: Path
    starts_router: bool = False
    shipped_default: bool = False
    host_note: str = ""
    router_override: str = ""

    def summary(self) -> str:
        status = self.status
        scope = {
            "this_host": "this host only",
            # rmw_zenoh's default router configuration: no multicast scouting; other machines connect to it.
            "ros_default": ("ROS default (router listens on all interfaces; no multicast scouting)"
                            if status["rmw"] == "rmw_zenoh_cpp" else "whole subnet (ROS default)"),
            "manual": "manual (ROS variables set at start-up)",
        }.get(status["discovery"])
        if scope is None:
            scope = "listed hosts " + ", ".join(status["hosts"]) + f" on {status['interface']}"
        notes = ""
        if status["duplicates_collapsed"]:
            notes += " (duplicate resolved addresses collapsed)"
        if self.shipped_default:
            notes += (" (default: unrestricted; restrict for production, see docs/operations/"
                      "DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network)")
        notes += self.host_note
        if status["discovery"] == "manual" and status["shm"] == "on":
            notes += " (ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST enables Fast DDS shared memory)"
        line = (f"ROS: rmw={status['rmw']} | domain={status['domain_id']} | discovery={scope}"
                f" | shm={status['shm']}{notes}")
        if status["peer_kits"]:
            line += " | peer kits: " + ", ".join(f"{PEER_KITS}/{kit}" for kit in status["peer_kits"])
        return line


def host_buffer_note(rmw: str, limits: Path = Path("/proc/sys/net/core")) -> str:
    """A start-up note when the host's UDP socket buffer limits are below SOCKET_BUFFER (DDS only; Cyclone: receive limit only)."""
    if rmw == "rmw_zenoh_cpp":
        return ""
    small = []
    # Cyclone sets only a receive buffer; Fast DDS sets both.
    for name in ("rmem_max",) if rmw == "rmw_cyclonedds_cpp" else ("rmem_max", "wmem_max"):
        try:
            value = int((limits / name).read_text(encoding="ascii"))
        except (OSError, ValueError):
            continue  # Not Linux, or not readable: nothing to report.
        if value < SOCKET_BUFFER:
            small.append(f"net.core.{name}={value}")
    if not small:
        return ""
    return (f" (Host UDP buffers are small ({', '.join(small)}): ROS discovery can stall for a second when "
            f"components start. Raise them: see {HOST_BUFFERS})")


def container_environment(environment: Mapping[str, str], directory: Path) -> dict[str, str]:
    """The ROS variables of a container that mounts the files they name read-only under MOUNT."""
    variables = {}
    for name in CONTAINER_VARIABLES:
        if name not in environment:
            continue
        value = environment[name]
        if name == "CYCLONEDDS_URI":
            value = (MOUNT / Path(value.removeprefix("file://")).relative_to(directory)).as_uri()
        elif name in CONTAINER_FILES:
            value = str(MOUNT / Path(value).relative_to(directory))
        variables[name] = value
    return variables


def _kit_name(host: str) -> str:
    return re.sub(r"[^A-Za-z0-9._-]", "_", host)


_KIT_UNSET = " ".join(name for name in (*MANUAL_VARIABLES, "FASTDDS_BUILTIN_TRANSPORTS")
                      if name not in {"ROS_AUTOMATIC_DISCOVERY_RANGE"})


def _peer_kit(directory: Path, host: str, rmw: str, domain: str, own: tuple[str, ...],
              seeds: tuple[str, ...]) -> None:
    """The folder another machine copies to join this cell: the same builders, roles mirrored (its own
    addresses are local, this host's and the other listed hosts' addresses are its peers)."""
    directory.mkdir(parents=True)
    family = _version(own[0])
    files: dict[str, str] = {}
    if rmw == FAST_DDS:
        _write_xml(directory / "fastdds.xml",
                   _fast_dds((LOOPBACK[family], *own), tuple(dict.fromkeys((LOOPBACK[family], *seeds)))))
        # Fast DDS 2 (Jazzy, Isaac Sim's bundled ROS) reads the older name.
        files.update(FASTDDS_DEFAULT_PROFILES_FILE="fastdds.xml", FASTRTPS_DEFAULT_PROFILES_FILE="fastdds.xml")
        router = ""
    elif rmw == "rmw_cyclonedds_cpp":
        _write_xml(directory / "cyclonedds.xml", _cyclone(own, seeds, family))
        files["CYCLONEDDS_URI"] = "cyclonedds.xml"
        router = ""
    else:
        router_override, session_override = _zenoh(own, seeds, None)
        router = ("# Zenoh: run this machine's router once (it connects to the cell's router):\n"
                  f"#   ZENOH_CONFIG_OVERRIDE={shlex.quote(router_override)} ros2 run rmw_zenoh_cpp rmw_zenohd\n")
    lines = [
        f"# ManyForge ROS peer kit for {host}, written when the cell started.",
        "# Copy this folder to that machine and, in every ROS shell there, after the ROS setup:",
        "#   source <folder>/ros.env.sh",
        "# It is valid until the cell restarts with another middleware, domain or host list.",
        router.rstrip("\n"),
        'kit=$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)',
        f"unset {_KIT_UNSET}",
        f"export RMW_IMPLEMENTATION={rmw}",
        f"export ROS_DOMAIN_ID={domain}",
        "export ROS_AUTOMATIC_DISCOVERY_RANGE=SYSTEM_DEFAULT",
        *([f"export ZENOH_CONFIG_OVERRIDE={shlex.quote(session_override)}"] if rmw == "rmw_zenoh_cpp" else []),
        *(f'export {name}="{"file://" if name == "CYCLONEDDS_URI" else ""}$kit/{file}"'
          for name, file in files.items()),
        "unset kit",
    ]
    _write(directory / "ros.env.sh", "\n".join(line for line in lines if line) + "\n")


def _session_files(discovery: Discovery) -> None:
    """status.json, the cell's own variables as a shell file, and the environments of the medkit sidecar, the
    component containers and the router."""
    directory, environment = discovery.directory, discovery.environment
    _write(directory / "status.json", json.dumps(discovery.status, sort_keys=True))
    # For a ROS shell in the workbench container (diagnosis): the cell's own variables.
    _write(directory / "cell.env.sh", "".join(f"export {name}={shlex.quote(value)}\n"
                                              for name, value in environment.items()))
    generated = discovery.status["discovery"] != "manual"
    client = container_environment(environment, directory)
    # medkit joins only a configuration this session wrote (ROS2_MEDKIT.md).
    _write(directory / "environment.json", json.dumps(client if generated else {}, sort_keys=True))
    components = dict(client)
    if (directory / "fastdds-components.xml").exists():
        components["FASTDDS_DEFAULT_PROFILES_FILE"] = str(MOUNT / "fastdds-components.xml")
    _write(directory / "component-environment.json", json.dumps(components, sort_keys=True))
    if discovery.starts_router:
        router = {name: environment[name] for name in
                  ("RMW_IMPLEMENTATION", "ROS_DOMAIN_ID", "ROS_AUTOMATIC_DISCOVERY_RANGE") if name in environment}
        if discovery.router_override:
            router["ZENOH_CONFIG_OVERRIDE"] = discovery.router_override
        _write(directory / "router.env", "".join(f"{name}={value}\n" for name, value in router.items()))


def _operator_choice(environment: Mapping[str, str]) -> tuple[str | None, str | None]:
    """RMW_IMPLEMENTATION and ROS_DOMAIN_ID as the operator set them (empty: unset, as in ROS), checked once;
    the domain as its canonical decimal."""
    rmw = environment.get("RMW_IMPLEMENTATION") or None
    if rmw is not None and rmw not in run_session.ROS_MIDDLEWARES.values():
        raise RosDiscoverySettingsError(
            f"RMW_IMPLEMENTATION={rmw!r} is not one of {', '.join(run_session.ROS_MIDDLEWARES.values())}",
            path="RMW_IMPLEMENTATION")
    domain = environment.get("ROS_DOMAIN_ID") or None
    if domain is not None:
        if re.fullmatch(r"[0-9]+", domain) is None or int(domain) > run_session.ROS_DOMAIN_MAX:
            raise RosDiscoverySettingsError(
                f"ROS_DOMAIN_ID={domain!r} is not an integer from 0 to {run_session.ROS_DOMAIN_MAX}",
                path="ROS_DOMAIN_ID", problem="out_of_range")
        domain = str(int(domain))
    return rmw, domain


def configure(
    setting: "run_session.RosSetting",
    environment: Mapping[str, str],
    directory: Path,
    *,
    isaac_host: str | None = None,
    host_limits: Path = Path("/proc/sys/net/core"),
) -> Discovery:
    """Generate the session's ROS configuration in `directory` (the session's own folder; start preparation
    creates it, compose-dev.sh mounts it into the container starter)."""
    rmw, domain = _operator_choice(environment)
    rmw = rmw or run_session.ROS_MIDDLEWARES[setting.middleware]
    domain = domain or str(setting.domain_id)
    host_note = host_buffer_note(rmw, host_limits)
    variables = {"RMW_IMPLEMENTATION": rmw, "ROS_DOMAIN_ID": domain}
    status = {
        "discovery": setting.discovery, "rmw": rmw, "domain_id": int(domain),
        "hosts": list(setting.hosts), "peers": [], "interface": setting.interface,
        "shm": "off", "duplicates_collapsed": False, "peer_kits": [],
    }
    directory.mkdir(exist_ok=True)
    if any(key in environment for key in MANUAL_VARIABLES):
        # The operator's own discovery: their values are kept exactly, also
        # over a ROS setup script sourced later.
        localhost = rmw == FAST_DDS and environment.get("ROS_AUTOMATIC_DISCOVERY_RANGE") == "LOCALHOST"
        variables.update({name: environment[name] for name in MANUAL_VALUES if name in environment})
        if rmw == FAST_DDS and not any(
            key in environment for key in ("FASTRTPS_DEFAULT_PROFILES_FILE", "FASTDDS_DEFAULT_PROFILES_FILE")
        ):
            variables.update(_service_wait_profile(directory))
        status.update(discovery="manual", hosts=[], interface=None, shm="on" if localhost else "unknown")
        discovery = Discovery(status, variables, directory, host_note=host_note)
        _session_files(discovery)
        return discovery

    if isaac_host is not None and setting.discovery == "this_host":
        raise RosDiscoverySettingsError(
            f"split-launch Isaac host {isaac_host!r} needs discovery listed_hosts with it among hosts",
            path="ros.hosts")
    if setting.discovery == "ros_default":
        variables["ROS_AUTOMATIC_DISCOVERY_RANGE"] = "SUBNET"
        if rmw == FAST_DDS:
            variables.update(_service_wait_profile(directory))
            builtin = environment.get("FASTDDS_BUILTIN_TRANSPORTS", "DEFAULT")
            status["shm"] = "off" if builtin in ("UDPv4", "UDPv6") else "on"
        # rmw_zenoh needs a router: the cell runs it with rmw_zenoh's own default configuration.
        discovery = Discovery(status, variables, directory, starts_router=rmw == "rmw_zenoh_cpp",
                              shipped_default=not setting.discovery_written,
                              host_note=host_note)
        _session_files(discovery)
        return discovery

    names, interface = setting.hosts, setting.interface
    # One address family: IPv4 when every listed host has an IPv4 address, otherwise global IPv6.
    found = [(name, _resolve(name)) for name in names]
    family = 4 if all(any(_version(address) == 4 for address in addresses) for _, addresses in found) else 6
    found = [(name, [address for address in addresses if _version(address) == family and not _link_local(address)])
             for name, addresses in found]
    if not all(addresses for _, addresses in found):
        raise RosDiscoverySettingsError(
            "ros.hosts must all resolve to IPv4 addresses, or all to global IPv6 addresses", path="ros.hosts")
    resolved = {name: tuple(dict.fromkeys(addresses)) for name, addresses in found}
    peers = tuple(dict.fromkeys(address for addresses in resolved.values() for address in addresses))
    if isaac_host is not None and not set(_resolve(isaac_host)) & set(peers):
        raise RosDiscoverySettingsError(
            f"split-launch Isaac host {isaac_host!r} is missing from hosts", path="ros.hosts")
    own = tuple(address for address in (interface_addresses(interface) if names else ())
                if _version(address) == family and not _link_local(address))
    if names and not own:
        raise RosDiscoverySettingsError(
            f"interface {interface!r} has no {'IPv6 global' if family == 6 else 'IPv4'} address",
            path="ros.interface")

    status.update(peers=list(peers),
                  duplicates_collapsed=len(peers) != sum(len(addresses) for _, addresses in found))
    loopback = LOOPBACK[family]
    local = (loopback, *own)
    seeds = (loopback, *peers)
    variables["ROS_AUTOMATIC_DISCOVERY_RANGE"] = "SYSTEM_DEFAULT"
    starts_router = False
    router_override = ""
    if rmw == FAST_DDS:
        variables["FASTDDS_DEFAULT_PROFILES_FILE"] = _write_xml(directory / "fastdds.xml", _fast_dds(local, seeds))
        _write_xml(directory / "fastdds-components.xml", _fast_dds(local, seeds, shared_memory=True))
    elif rmw == "rmw_cyclonedds_cpp":
        # With listed hosts, adding lo can route Cyclone's IPv6 replies onto lo.
        # The selected addresses also seed discovery between local processes.
        path = directory / "cyclonedds.xml"
        _write_xml(path, _cyclone(own or (loopback,), peers, family))
        variables["CYCLONEDDS_URI"] = path.as_uri()
    else:
        router_override, variables["ZENOH_CONFIG_OVERRIDE"] = _zenoh(own, peers, interface)
        starts_router = True
    for name, addresses in resolved.items():
        others = tuple(address for address in peers if address not in addresses)
        kit = _kit_name(name)
        _peer_kit(directory / PEER_KITS / kit, name, rmw, domain, addresses, (*own, *others))
        status["peer_kits"].append(kit)
    discovery = Discovery(status, variables, directory, starts_router=starts_router, host_note=host_note,
                          router_override=router_override)
    _session_files(discovery)
    return discovery
