"""Generate the runtime container's ROS discovery configuration before ROS starts."""
from __future__ import annotations

import ctypes
from dataclasses import dataclass
import ipaddress
import json
from pathlib import Path
import select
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
FAST_DDS = ("rmw_fastrtps_cpp", "rmw_fastrtps_dynamic_cpp")
LOOPBACK = {4: "127.0.0.1", 6: "::1"}
ZENOH_PORT = 7447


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
            f"unknown interface {interface!r}", path="ros_discovery.interface") from error
    libc = ctypes.CDLL(None, use_errno=True)
    records = ctypes.POINTER(_InterfaceAddress)()
    if libc.getifaddrs(ctypes.byref(records)) != 0:
        raise RosDiscoverySettingsError(
            f"cannot read addresses on interface {interface!r}", path="ros_discovery.interface")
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
            f"cannot resolve ROS peer {host!r}", path="ros_discovery.allowed_peers") from error
    return tuple(str(ipaddress.ip_address(row[4][0])) for row in matches)


def _version(address: str) -> int:
    return ipaddress.ip_address(address).version


def _address_scope(address: str) -> tuple[int, bool]:
    ip = ipaddress.ip_address(address)
    return ip.version, ip.is_link_local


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


def _fast_dds(local: tuple[str, ...], peers: tuple[str, ...]) -> xml.Element:
    root = xml.Element("profiles", xmlns="http://www.eprosima.com/XMLSchemas/fastRTPS_Profiles")
    transports = xml.SubElement(root, "transport_descriptors")
    participant = xml.SubElement(root, "participant", profile_name="manyforge", is_default_profile="true")
    rtps = xml.SubElement(participant, "rtps")
    users = xml.SubElement(rtps, "userTransports")
    for family in dict.fromkeys(map(_version, local)):
        descriptor = xml.SubElement(transports, "transport_descriptor")
        transport = f"manyforge_udp{family}"
        _element(descriptor, "transport_id", transport)
        _element(descriptor, "type", f"UDPv{family}")
        # Use the same probe range as rmw_fastrtps's local discovery transport.
        _element(descriptor, "maxInitialPeersRange", "32")
        allowed = xml.SubElement(descriptor, "interfaceWhiteList")
        for address in local:
            if _version(address) == family:
                _element(allowed, "address", address)
        _element(users, "transport_id", transport)
    _element(rtps, "useBuiltinTransports", "false")
    builtin = xml.SubElement(rtps, "builtin")
    for parent, key, addresses in (
        (rtps, "defaultUnicastLocatorList", local),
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
    discovery = xml.SubElement(domain, "Discovery")
    _element(discovery, "ParticipantIndex", "auto")
    initial = xml.SubElement(discovery, "Peers")
    for address in dict.fromkeys((*local, *peers)):
        xml.SubElement(initial, "Peer", Address=f"[{address}]" if family == 6 else address)
    return root


def _tcp(address: str, port: int, interface: str | None = None) -> str:
    if interface is not None and _version(address) == 6 and ipaddress.ip_address(address).is_link_local:
        address = f"{address}%{socket.if_nametoindex(interface)}"
    host = f"[{address}]" if _version(address) == 6 else address
    return f"tcp/{host}:{port}"


def router_exited(pidfd: int, timeout_ms: int = 0) -> bool:
    """Watch the same daemon even after its numeric PID is reused."""
    ready = select.poll()
    ready.register(pidfd, select.POLLIN)
    return bool(ready.poll(timeout_ms))


def router_listening(pid: int) -> bool:
    """Check that the cell's router owns the listener, even if the port is in use."""
    proc = Path("/proc") / str(pid)
    endpoint = f"0100007F:{ZENOH_PORT:04X}"
    try:
        rows = (proc / "net/tcp").read_text(encoding="ascii").splitlines()[1:]
        listening = {row[9] for line in rows if (row := line.split())[1] == endpoint and row[3] == "0A"}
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


def _zenoh(directory: Path, local: tuple[str, ...], peers: tuple[str, ...],
           interface: str | None) -> dict[str, str]:
    common = {
        "scouting": {"multicast": {"enabled": False}},
        "transport": {"shared_memory": {"enabled": False}},
    }
    configs = {
        "ZENOH_ROUTER_CONFIG_URI": {
            **common, "mode": "router",
            "listen": {"endpoints": [_tcp(address, ZENOH_PORT, interface) for address in local]},
            "connect": {"endpoints": [
                f"{_tcp(address, ZENOH_PORT, interface)}#iface={interface}" for address in peers
            ]},
        },
        "ZENOH_SESSION_CONFIG_URI": {
            **common, "mode": "client",
            "connect": {"endpoints": [_tcp(LOOPBACK[4], ZENOH_PORT)]},
        },
    }
    result = {}
    for key, config in configs.items():
        path = directory / f"{config['mode']}.json"
        path.write_text(json.dumps(config), encoding="utf-8")
        path.chmod(0o400)
        result[key] = str(path)
    return result


@dataclass(frozen=True)
class Discovery:
    status: dict[str, object]
    environment: dict[str, str]
    starts_router: bool = False

    def summary(self) -> str:
        status = self.status
        scope = {"loopback": "loopback", "manual": "manual"}.get(status["scope"])
        if scope is None:
            scope = "peers " + ", ".join(status["peers"]) + f" on {status['interface']}"
        duplicates = " (duplicate resolved addresses collapsed)" if status["duplicates_collapsed"] else ""
        return f"ROS discovery: {status['mode']} | rmw={status['rmw']} | scope={scope} | shm={status['shm']}{duplicates}"


def medkit_environment(discovery: Discovery, directory: Path, domain_id: str | None) -> dict[str, str]:
    """The generated ROS client settings at the sidecar's discovery mount."""
    if not discovery.environment or discovery.status["mode"] == "manual-env":
        return {}
    mount = Path("/tmp/manyforge-discovery")
    variables = {"RMW_IMPLEMENTATION": str(discovery.status["rmw"])}
    if domain_id is not None:
        variables["ROS_DOMAIN_ID"] = domain_id
    for name, value in discovery.environment.items():
        if name == "ZENOH_ROUTER_CONFIG_URI":
            continue
        if name in {"FASTDDS_DEFAULT_PROFILES_FILE", "ZENOH_SESSION_CONFIG_URI"}:
            value = str(mount / Path(value).relative_to(directory))
        elif name == "CYCLONEDDS_URI":
            value = (mount / "cyclonedds.xml").as_uri()
        variables[name] = value
    return variables


def configure(
    setting: tuple[tuple[str, ...], str | None],
    environment: Mapping[str, str],
    directory: Path,
    *,
    isaac_host: str | None = None,
) -> Discovery:
    names, interface = setting
    rmw = environment.get("RMW_IMPLEMENTATION") or FAST_DDS[0]
    status = {
        "mode": "site-setting" if names else "site-default",
        "rmw": rmw, "scope": "peers" if names else "loopback",
        "peers": [], "interface": interface if names else None, "shm": "off",
        "duplicates_collapsed": False,
    }
    if any(key in environment for key in MANUAL_VARIABLES):
        localhost = rmw in FAST_DDS and environment.get("ROS_AUTOMATIC_DISCOVERY_RANGE") == "LOCALHOST"
        variables = {}
        if rmw in FAST_DDS and not any(
            key in environment
            for key in ("FASTRTPS_DEFAULT_PROFILES_FILE", "FASTDDS_DEFAULT_PROFILES_FILE")
        ):
            # Manual discovery stays the user's; only the service reply wait is added.
            directory.mkdir(exist_ok=True)
            path = directory / "fastdds.xml"
            root = xml.Element("profiles", xmlns="http://www.eprosima.com/XMLSchemas/fastRTPS_Profiles")
            _service_reply_wait(root)
            xml.ElementTree(root).write(path, encoding="utf-8")
            path.chmod(0o400)
            variables["FASTDDS_DEFAULT_PROFILES_FILE"] = str(path)
        return Discovery({**status, "mode": "manual-env", "scope": "manual",
                          "interface": None, "shm": "on" if localhost else "unknown"}, variables)

    available = interface_addresses(interface) if names and interface is not None else ()
    resolved = [address for name in names for address in _resolve(name)]
    peers = tuple(dict.fromkeys(resolved))
    if isaac_host is not None and not set(_resolve(isaac_host)) & set(peers):
        raise RosDiscoverySettingsError(
            f"split-launch Isaac host {isaac_host!r} is missing from allowed_peers",
            path="ros_discovery.allowed_peers")
    families = tuple(sorted(set(map(_version, peers)))) or (4,)
    scopes = set(map(_address_scope, peers))
    scope_addresses = tuple(address for address in available if _address_scope(address) in scopes)
    if set(map(_address_scope, scope_addresses)) != scopes:
        raise RosDiscoverySettingsError(
            f"interface {interface!r} has no address for a configured peer address family or scope",
            path="ros_discovery.interface")

    status.update(peers=list(peers), duplicates_collapsed=len(peers) != len(resolved))
    loopback = tuple(LOOPBACK[family] for family in families)
    local = tuple(dict.fromkeys((*loopback, *scope_addresses)))
    seeds = tuple(dict.fromkeys((*loopback, *peers)))
    # The files live in the current workbench session, below its exclusive lock.
    directory.mkdir(exist_ok=True)
    variables = {"ROS_AUTOMATIC_DISCOVERY_RANGE": "SYSTEM_DEFAULT"}
    if rmw in FAST_DDS:
        path = directory / "fastdds.xml"
        xml.ElementTree(_fast_dds(local, seeds)).write(path, encoding="utf-8")
        path.chmod(0o400)
        variables["FASTDDS_DEFAULT_PROFILES_FILE"] = str(path)
    elif rmw == "rmw_cyclonedds_cpp":
        if len(families) > 1:
            raise RosDiscoverySettingsError(
                "Cyclone DDS cannot use both IPv4 and IPv6 in one discovery scope",
                path="ros_discovery.allowed_peers")
        path = directory / "cyclonedds.xml"
        # In peer mode, adding lo can route Cyclone's IPv6 replies onto lo.
        # The selected addresses also seed discovery between local processes.
        xml.ElementTree(_cyclone(scope_addresses or loopback, peers, families[0])).write(path, encoding="utf-8")
        path.chmod(0o400)
        variables["CYCLONEDDS_URI"] = path.as_uri()
    elif rmw == "rmw_zenoh_cpp":
        variables.update(_zenoh(directory, tuple(dict.fromkeys((LOOPBACK[4], *local))), peers, interface))
        return Discovery(status, variables, starts_router=True)
    else:
        raise RosDiscoverySettingsError(
            f"no generated discovery configuration for {rmw!r}", problem="unsupported")
    return Discovery(status, variables)
